#include "casters.hpp"
#include <spirv/unified1/spirv.h>
#include <spirv/unified1/GLSL.std.450.h>
#include <algorithm>
#include <cstring>
#include <memory>
#include <mutex>
#include <span>
#include <unordered_map>
#include <vector>

namespace sotr {
namespace {
using Words = std::span<const uint32_t>;
constexpr size_t headerWords = 5;

Words nextInstruction(Words& words) {
    if (words.empty()) return {};
    const auto count = words.front() >> SpvWordCountShift;
    if (!count || count > words.size()) return {};
    auto instruction = words.first(count);
    words = words.subspan(count);
    return instruction;
}

bool isVertex(Words code) {
    if (code.size() <= headerWords || code[0] != SpvMagicNumber) return false;
    auto words = code.subspan(headerWords);
    while (!words.empty()) {
        auto inst = nextInstruction(words);
        if (inst.empty()) return false;
        if ((inst[0] & SpvOpCodeMask) == SpvOpEntryPoint)
            return inst.size() >= 4 && inst[1] == SpvExecutionModelVertex;
    }
    return false;
}

// Feral clamps the light-facing end of the shadow volume with min(r.z, 1).
// Keep the input to that instruction only when it dominates the final store.
struct DepthTap {
    uint32_t position{}, z{};
    size_t at{};
};
DepthTap depthTap(Words code, size_t body, uint32_t entry, uint32_t output, uint32_t vecPointer,
                  uint32_t glsl, uint32_t two, uint32_t one) {
    auto words = code.subspan(body);
    bool main = false;
    DepthTap tap;
    uint32_t component = 0, value = 0, depth = 0;
    while (!words.empty()) {
        const auto start = code.size() - words.size();
        auto inst = nextInstruction(words);
        if (inst.empty()) return {};
        const auto op = inst[0] & SpvOpCodeMask;
        if (op == SpvOpFunction) main = inst[2] == entry;
        if (!main) continue;
        if (op == SpvOpLabel) {
            tap = {};
        } else if (op == SpvOpAccessChain && inst.size() == 5 && inst[3] == output && inst[1] == vecPointer) {
            tap.position = inst[2];
        } else if (op == SpvOpExtInst && inst.size() == 7 && inst[3] == glsl && inst[4] == GLSLstd450FMin &&
                   inst[5] == depth && inst[6] == one) {
            tap.z = depth;
        } else if (op == SpvOpReturn) {
            tap.at = start;
            return tap;
        } else if (op == SpvOpFunctionEnd) break;
        depth = op == SpvOpBitcast && inst[3] == value ? inst[2] : 0;
        value = op == SpvOpLoad && inst[3] == component ? inst[2] : 0;
        component = op == SpvOpAccessChain && inst.size() == 5 && inst[4] == two ? inst[2] : 0;
    }
    return {};
}

std::vector<uint32_t> capturePosition(Words code, unsigned uvLocation) {
    const bool cutout = uvLocation != 0;
    // Feral emits one entry point per module. For gl_PerVertex, follow the
    // decorated struct through its Output pointer to the interface variable.
    auto words = code.subspan(headerWords);
    Words interfaces;
    size_t entryStart = 0, entryEnd = 0, decoration = 0, body = 0;
    uint32_t entry = 0, target = 0, member = 0, pointer = 0, output = 0;
    uint32_t uv = 0, scalar = 0, vec4 = 0, vecPointer = 0;
    uint32_t glsl = 0, boolean = 0, uintType = 0, two = 0, one = 0, nextLocation = 0;
    uint32_t locations[2]{};
    bool block = false;
    while (!words.empty()) {
        const auto start = code.size() - words.size();
        const auto inst = nextInstruction(words);
        if (inst.empty()) return {};
        const auto op = inst[0] & SpvOpCodeMask;
        if (op == SpvOpFunction) {
            body = start;
            break;
        }
        if (op == SpvOpExtInstImport && inst.size() == 6 && !std::memcmp(&inst[2], "GLSL.std.450", 13))
            glsl = inst[1];
        if (op == SpvOpDecorate && inst.size() == 4 && inst[2] == SpvDecorationLocation)
            nextLocation = std::max(nextLocation, inst[3] + 1);
        if (op == SpvOpCapability && inst.size() == 2 && inst[1] == SpvCapabilityTransformFeedback) return {};
        if (op == SpvOpEntryPoint) {
            if (entry || inst.size() < 4 || inst[1] != SpvExecutionModelVertex) return {};
            entry = inst[2];
            entryStart = start;
            entryEnd = code.size() - words.size();
            // The NUL-terminated name is padded to a whole word.
            size_t i = 3;
            while (i < inst.size() && (inst[i] >> 24)) ++i;
            if (i == inst.size()) return {};
            interfaces = inst.subspan(i + 1);
        } else if (cutout && op == SpvOpDecorate && inst.size() == 4 &&
                   inst[2] == SpvDecorationLocation && inst[3] == uvLocation) {
            // An input and output may legally have the same location.
            if (locations[1]) return {};
            locations[locations[0] != 0] = inst[1];
        } else if (op == SpvOpTypeBool) {
            boolean = inst[1];
        } else if (op == SpvOpTypeInt && inst[2] == 32 && !inst[3]) {
            uintType = inst[1];
        } else if (op == SpvOpTypeFloat && inst[2] == 32) {
            scalar = inst[1];
        } else if (op == SpvOpConstant && inst.size() == 4 && inst[1] == scalar && inst[3] == 0x3f800000) {
            one = inst[2];
        } else if (op == SpvOpConstant && inst.size() == 4 && inst[1] == uintType && inst[3] == 2) {
            two = inst[2];
        } else if (op == SpvOpTypeVector && inst[2] == scalar && inst[3] == 4) {
            vec4 = inst[1];
        } else if (op == SpvOpTypePointer && inst[2] == SpvStorageClassOutput && inst[3] == vec4) {
            vecPointer = inst[1];
        } else if (cutout && op == SpvOpVariable && inst[1] == vecPointer &&
                   (inst[2] == locations[0] || inst[2] == locations[1])) {
            if (uv || std::ranges::find(interfaces, inst[2]) == interfaces.end()) return {};
            uv = inst[2];
        } else if (op == SpvOpDecorate || op == SpvOpMemberDecorate) {
            const size_t kind = op == SpvOpMemberDecorate ? 3 : 2;
            if (inst.size() != kind + 2 || inst[kind] != SpvDecorationBuiltIn || inst[kind + 1] != SpvBuiltInPosition) continue;
            if (target || !entry) return {};
            decoration = start;
            target = inst[1];
            block = op == SpvOpMemberDecorate;
            if (block) member = inst[2];
        } else if (op == SpvOpTypePointer && inst.size() == 4 && block &&
                   inst[2] == SpvStorageClassOutput && inst[3] == target) {
            pointer = inst[1];
        } else if (op == SpvOpVariable && inst.size() >= 4 && inst[3] == SpvStorageClassOutput &&
                   (block ? inst[1] == pointer : inst[2] == target) && std::ranges::find(interfaces, inst[2]) != interfaces.end()) {
            if (output) return {};
            output = inst[2];
        }
    }
    if (!output || !body || (cutout && !uv)) return {};

    const auto tap = depthTap(code, body, entry, output, vecPointer, glsl, two, one);
    const bool restore = block && !member && boolean && tap.position && tap.z && nextLocation < 16;
    const uint32_t pos = restore ? code[3] : output;
    // Keep all original instructions in order, including the raster position.
    std::vector<uint32_t> result;
    result.reserve(code.size() + (restore ? 55 : 18) + (cutout ? 12 : 0));
    size_t cursor = 0;
    auto copyTo = [&](size_t end) {
        result.insert(result.end(), code.begin() + cursor, code.begin() + end);
        cursor = end;
    };
    copyTo(headerWords);
    result.insert(result.end(), {2u << SpvWordCountShift | SpvOpCapability, SpvCapabilityTransformFeedback});
    copyTo(entryEnd);
    if (restore) {
        result[3] += 6;
        result[entryStart + 2] += 1u << SpvWordCountShift;
        result.push_back(pos);
    }
    result.insert(result.end(), {3u << SpvWordCountShift | SpvOpExecutionMode, entry, SpvExecutionModeXfb});
    copyTo(decoration);
    constexpr uint32_t decorate = 4u << SpvWordCountShift | SpvOpDecorate;
    result.insert(result.end(), {decorate, pos, SpvDecorationXfbBuffer, 0,
                                 decorate, pos, SpvDecorationXfbStride, cutout ? 32u : 16u});
    if (cutout)
        result.insert(result.end(), {decorate, uv, SpvDecorationXfbBuffer, 0,
                                     decorate, uv, SpvDecorationXfbStride, 32,
                                     decorate, uv, SpvDecorationOffset, 16});
    if (restore) {
        result.insert(result.end(), {decorate, pos, SpvDecorationOffset, 0,
                                     decorate, pos, SpvDecorationLocation, nextLocation});
        copyTo(body);
        result.insert(result.end(), {4u << SpvWordCountShift | SpvOpVariable, vecPointer, pos, SpvStorageClassOutput});
        copyTo(tap.at);
        // Only substitute the saturated depth. Keep perspective lights and
        // the game's own raster and depth-test outputs untouched.
        result.insert(result.end(), {
            4u << SpvWordCountShift | SpvOpLoad, vec4, pos+1, tap.position,
            5u << SpvWordCountShift | SpvOpCompositeExtract, scalar, pos+2, pos+1, 2,
            5u << SpvWordCountShift | SpvOpFOrdEqual, boolean, pos+3, pos+2, one,
            6u << SpvWordCountShift | SpvOpSelect, scalar, pos+4, pos+3, tap.z, pos+2,
            6u << SpvWordCountShift | SpvOpCompositeInsert, vec4, pos+5, pos+4, pos+1, 2,
            3u << SpvWordCountShift | SpvOpStore, pos, pos+5});
    } else if (block) {
        result.insert(result.end(), {5u << SpvWordCountShift | SpvOpMemberDecorate, target, member, SpvDecorationOffset, 0});
    } else {
        result.insert(result.end(), {decorate, output, SpvDecorationOffset, 0});
    }
    copyTo(code.size());
    return result;
}

struct Vertex {
    explicit Vertex(Words code) : source(code.begin(), code.end()) {}
    ~Vertex() {
        for (auto module : modules) if (module) vkDestroyShaderModule(device, module, nullptr);
    }

    VkShaderModule variant(CasterMaterial material) {
        const unsigned location = material == CasterMaterial::LayeredDetail || material == CasterMaterial::LayeredTerrain
                                  ? 2 : unsigned(textured(material));
        auto& module = modules[location];
        std::call_once(init[location], [&] {
            auto patched = capturePosition(source, location);
            if (patched.empty()) return;
            VkShaderModuleCreateInfo info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
            info.codeSize = patched.size() * sizeof(uint32_t);
            info.pCode = patched.data();
            if (vkCreateShaderModule(device, &info, nullptr, &module) != VK_SUCCESS) module = {};
        });
        return module;
    }
    std::once_flag init[3];
    std::vector<uint32_t> source;
    VkDevice device{};
    VkShaderModule modules[3]{};
};

struct Caster { VkDevice device; CasterPipeline feedback; };
std::mutex mutex;
std::unordered_map<VkShaderModule, std::shared_ptr<Vertex>> vertices;
std::unordered_map<VkShaderModule, CasterMaterial> fragments;
std::unordered_map<VkPipeline, Caster> casters;

bool eligible(const VkGraphicsPipelineCreateInfo& info) {
    if (!info.renderPass || (info.stageCount != 1 && info.stageCount != 2) ||
        !info.pInputAssemblyState || !info.pRasterizationState || !info.pDepthStencilState ||
        (info.flags & (VK_PIPELINE_CREATE_LIBRARY_BIT_KHR | VK_PIPELINE_CREATE_INDIRECT_BINDABLE_BIT_NV))) return false;
    // Capture offsets are computed from the draw count. Do not infer assembly
    // or depth writes from ignored static fields when the draw controls them.
    if (auto dynamic = info.pDynamicState) {
        for (uint32_t i = 0; i < dynamic->dynamicStateCount; ++i) {
            switch (dynamic->pDynamicStates[i]) {
                case VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY:
                case VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE:
                case VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE:
                case VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE:
                case VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE: return false;
                default: break;
            }
        }
    }
    const auto topology = info.pInputAssemblyState->topology;
    return (topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST || topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP) &&
           !info.pRasterizationState->rasterizerDiscardEnable &&
           info.pDepthStencilState->depthTestEnable && info.pDepthStencilState->depthWriteEnable &&
           (!info.pColorBlendState || !info.pColorBlendState->attachmentCount);
}
} // namespace

void rememberCasterShader(VkShaderModule module, const VkShaderModuleCreateInfo& info, uint64_t hash) {
    if (!module || !info.pCode || info.codeSize % sizeof(uint32_t)) return;
    Words code(info.pCode, info.codeSize / sizeof(uint32_t));
    if (!isVertex(code)) {
        // Only translated fragment programs with known discard equations.
        CasterMaterial material;
        switch (hash) {
            case 0x1db85747f032e440: material = CasterMaterial::Alpha; break;
            case 0xcc2236705a8809db: material = CasterMaterial::Red; break;
            case 0x381254595d03c7b3: material = CasterMaterial::InstanceAlpha; break;
            case 0xae4db5158e4156fe:
            case 0x06081b2a67c04789: material = CasterMaterial::ScaledAlpha; break;
            case 0x692112f5d78441cb: material = CasterMaterial::SelectAlpha; break;
            case 0x68a912b520df3960: material = CasterMaterial::Fade; break;
            case 0x64b919e62584821d: material = CasterMaterial::FadeAlpha; break;
            case 0xfec116f536a42067: material = CasterMaterial::FadeScaledAlpha; break;
            case 0xfc3cf5eb24510187: material = CasterMaterial::MaskedAlpha; break;
            case 0x3c6c56bff16d85f6: material = CasterMaterial::Layered; break;
            case 0xd72e9357cf878dff: material = CasterMaterial::LayeredDetail; break;
            case 0x0301d39cce46ea58: material = CasterMaterial::LayeredTerrain; break;
            default: return;
        }
        std::lock_guard guard(mutex);
        fragments.emplace(module, material);
        return;
    }
    auto vertex = std::make_shared<Vertex>(code);
    std::lock_guard guard(mutex);
    vertices.emplace(module, std::move(vertex));
}

void forgetCasterShader(VkShaderModule module) {
    std::lock_guard guard(mutex);
    if (!vertices.erase(module)) fragments.erase(module);
}

void trackCasterPipeline(const Device& gpu, VkPipeline original, const VkGraphicsPipelineCreateInfo& info) {
    if (!original || !eligible(info)) return;
    auto variant = info;
    // Never write our compilation feedback into the application's outputs or
    // use an index into its original batch when compiling a single pipeline.
    auto next = static_cast<const VkBaseInStructure*>(info.pNext);
    if (next && next->sType == VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO) next = next->pNext;
    if (next) return;
    variant.pNext = nullptr;
    variant.flags &= ~(VK_PIPELINE_CREATE_DERIVATIVE_BIT | VK_PIPELINE_CREATE_ALLOW_DERIVATIVES_BIT |
                       VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT | VK_PIPELINE_CREATE_EARLY_RETURN_ON_FAILURE_BIT);
    variant.basePipelineIndex = -1;
    variant.basePipelineHandle = {};

    // Hold the shader alive, not the cache lock, during driver compilation.
    const unsigned vs = info.pStages[0].stage == VK_SHADER_STAGE_VERTEX_BIT ? 0 : 1;
    if (vs >= info.stageCount || info.pStages[vs].stage != VK_SHADER_STAGE_VERTEX_BIT) return;
    auto stage = info.pStages[vs];
    CasterMaterial material = CasterMaterial::Opaque;
    std::shared_ptr<Vertex> vertex;
    {
        std::lock_guard guard(mutex);
        if (info.stageCount == 2) {
            const auto& fs = info.pStages[1 - vs];
            if (fs.stage != VK_SHADER_STAGE_FRAGMENT_BIT) return;
            auto fragment = fragments.find(fs.module);
            if (fragment == fragments.end()) return;
            material = fragment->second;
        }
        auto it = vertices.find(stage.module);
        if (it == vertices.end()) return;
        vertex = it->second;
        if (!vertex->device) vertex->device = gpu.device;
    }
    const bool restart = info.pInputAssemblyState->primitiveRestartEnable;
    // Only solid streams have a fixed 48-byte triangle and no UV ranges.
    if (restart && (material != CasterMaterial::Opaque ||
                    info.pInputAssemblyState->topology != VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP)) return;
    stage.module = vertex->variant(material);
    if (!stage.module) return;
    // Capture the assembled vertices during the original shadow draw.
    // Retain its fragment shader (including alpha discard), depth and culling.
    VkPipelineShaderStageCreateInfo stages[2];
    std::copy_n(info.pStages, info.stageCount, stages);
    stages[vs] = stage;
    variant.pStages = stages;
    VkPipeline pipeline{};
    if (vkCreateGraphicsPipelines(gpu.device, VK_NULL_HANDLE, 1, &variant, nullptr, &pipeline) != VK_SUCCESS) return;
    std::lock_guard guard(mutex);
    const bool strip = info.pInputAssemblyState->topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    casters.emplace(original, Caster{gpu.device, {pipeline, material, strip, restart}});
}

CasterPipeline casterPipeline(VkPipeline original) {
    std::lock_guard guard(mutex);
    auto it = casters.find(original);
    return it == casters.end() ? CasterPipeline{} : it->second.feedback;
}

void forgetCasterPipeline(VkPipeline original) {
    Caster caster;
    {
        std::lock_guard guard(mutex);
        auto it = casters.find(original);
        if (it == casters.end()) return;
        caster = it->second;
        casters.erase(it);
    }
    vkDestroyPipeline(caster.device, caster.feedback.pipeline, nullptr);
}

void destroyCasters() {
    std::lock_guard guard(mutex);
    for (const auto& [original, caster] : casters)
        vkDestroyPipeline(caster.device, caster.feedback.pipeline, nullptr);
    casters.clear();
    vertices.clear();
    fragments.clear();
}
} // namespace sotr
