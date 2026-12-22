#include "casters.hpp"
#include <spirv/unified1/spirv.h>
#include <spirv/unified1/GLSL.std.450.h>
#include <algorithm>
#include <cstring>
#include <memory>
#include <mutex>
#include <span>
#include <string_view>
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

// What a pass-through geometry shader must forward from a vertex shader.
struct Interface {
    struct Varying { uint32_t location; char kind; };
    std::vector<Varying> varyings;
    uint32_t position{}, instance{}, uv{}; // Zero: gl_Position, first instance, no UV.
};
constexpr uint32_t word(uint32_t count, uint32_t op) { return count << SpvWordCountShift | op; }

// Store triangle N of instance I at address + (I * perInstance + N) * stride,
// the same tightly packed layout as transform feedback, in any order.
std::vector<uint32_t> captureGeometry(const Interface& io, uint32_t pushOffset) {
    std::vector<uint32_t> head{SpvMagicNumber, 0x10500, 0, 0, 0}, marks, types, body;
    uint32_t bound = 1;
    auto emit = [](std::vector<uint32_t>& out, uint32_t op, std::initializer_list<uint32_t> args) {
        out.push_back(word(uint32_t(args.size()) + 1, op));
        out.insert(out.end(), args);
    };
    auto declare = [&](uint32_t op, std::initializer_list<uint32_t> args) {
        const auto id = bound++;
        types.push_back(word(uint32_t(args.size()) + 2, op));
        types.push_back(id);
        types.insert(types.end(), args);
        return id;
    };
    auto constant = [&](uint32_t type, uint32_t value) {
        const auto id = bound++;
        emit(types, SpvOpConstant, {type, id, value});
        return id;
    };
    std::vector<uint32_t> interfaces;
    auto variable = [&](uint32_t type, SpvStorageClass storage) {
        const auto pointer = declare(SpvOpTypePointer, {uint32_t(storage), type}), id = bound++;
        emit(types, SpvOpVariable, {pointer, id, uint32_t(storage)});
        interfaces.push_back(id);
        return id;
    };
    auto value = [&](uint32_t op, uint32_t type, std::initializer_list<uint32_t> args) {
        const auto id = bound++;
        body.push_back(word(uint32_t(args.size()) + 3, op));
        body.insert(body.end(), {type, id});
        body.insert(body.end(), args);
        return id;
    };
    const auto none = declare(SpvOpTypeVoid, {}), signature = declare(SpvOpTypeFunction, {none});
    const auto boolean = declare(SpvOpTypeBool, {}), f32 = declare(SpvOpTypeFloat, {32});
    const auto u32 = declare(SpvOpTypeInt, {32, 0}), i32 = declare(SpvOpTypeInt, {32, 1});
    const auto vec4 = declare(SpvOpTypeVector, {f32, 4});
    const auto uvec4 = declare(SpvOpTypeVector, {u32, 4}), ivec4 = declare(SpvOpTypeVector, {i32, 4});
    uint32_t number[7];
    for (uint32_t i = 0; i < std::size(number); ++i) number[i] = constant(u32, i);
    const auto bvec4 = declare(SpvOpTypeVector, {boolean, 4});
    auto splat = [&](uint32_t bits) {
        const auto x = constant(f32, bits), id = bound++;
        emit(types, SpvOpConstantComposite, {vec4, id, x, x, x, x});
        return id;
    };
    const auto limit = splat(0x40800000), minus = splat(0xc0800000), inactive = splat(0x7fc00000);
    const auto rows = declare(SpvOpTypeRuntimeArray, {vec4}), buffer = declare(SpvOpTypeStruct, {rows});
    const auto address = declare(SpvOpTypePointer, {SpvStorageClassPhysicalStorageBuffer, buffer});
    const auto row = declare(SpvOpTypePointer, {SpvStorageClassPhysicalStorageBuffer, vec4});
    emit(marks, SpvOpDecorate, {rows, SpvDecorationArrayStride, 16});
    emit(marks, SpvOpDecorate, {buffer, SpvDecorationBlock});
    emit(marks, SpvOpMemberDecorate, {buffer, 0, SpvDecorationOffset, 0});
    const auto block = declare(SpvOpTypeStruct, {address, u32, u32, u32});
    emit(marks, SpvOpDecorate, {block, SpvDecorationBlock});
    const uint32_t offsets[] = {offsetof(CapturePush, address), offsetof(CapturePush, perInstance),
                                offsetof(CapturePush, firstInstance), offsetof(CapturePush, whole)};
    for (uint32_t i = 0; i < std::size(offsets); ++i)
        emit(marks, SpvOpMemberDecorate, {block, i, SpvDecorationOffset, pushOffset + offsets[i]});
    const auto push = variable(block, SpvStorageClassPushConstant);
    const auto pushAddress = declare(SpvOpTypePointer, {SpvStorageClassPushConstant, address});
    const auto pushWord = declare(SpvOpTypePointer, {SpvStorageClassPushConstant, u32});
    const auto inVec4 = declare(SpvOpTypePointer, {SpvStorageClassInput, vec4});
    const auto outVec4 = declare(SpvOpTypePointer, {SpvStorageClassOutput, vec4});

    auto perVertex = [&] {
        const auto type = declare(SpvOpTypeStruct, {vec4});
        emit(marks, SpvOpDecorate, {type, SpvDecorationBlock});
        emit(marks, SpvOpMemberDecorate, {type, 0, SpvDecorationBuiltIn, SpvBuiltInPosition});
        return type;
    };
    auto located = [&](uint32_t type, SpvStorageClass storage, uint32_t location, bool flat) {
        const auto id = variable(type, storage);
        emit(marks, SpvOpDecorate, {id, SpvDecorationLocation, location});
        if (flat) emit(marks, SpvOpDecorate, {id, SpvDecorationFlat});
        return id;
    };
    const auto glIn = variable(declare(SpvOpTypeArray, {perVertex(), number[3]}), SpvStorageClassInput);
    const auto glOut = variable(perVertex(), SpvStorageClassOutput);
    const auto primitive = variable(i32, SpvStorageClassInput);
    emit(marks, SpvOpDecorate, {primitive, SpvDecorationBuiltIn, SpvBuiltInPrimitiveId});
    const auto vec4s = declare(SpvOpTypeArray, {vec4, number[3]});
    const auto position = io.position ? located(vec4s, SpvStorageClassInput, io.position, false) : 0;
    const auto instance = io.instance
        ? located(declare(SpvOpTypeArray, {i32, number[3]}), SpvStorageClassInput, io.instance, false) : 0;
    const auto inInt = declare(SpvOpTypePointer, {SpvStorageClassInput, i32});
    struct Pass { uint32_t type, pointer, in, out; };
    std::vector<Pass> passes;
    uint32_t uv = 0;
    for (const auto& v : io.varyings) {
        const auto type = v.kind == 'f' ? vec4 : v.kind == 'i' ? ivec4 : uvec4;
        const auto array = v.kind == 'f' ? vec4s : declare(SpvOpTypeArray, {type, number[3]});
        const auto pointer = v.kind == 'f' ? inVec4 : declare(SpvOpTypePointer, {SpvStorageClassInput, type});
        passes.push_back({type, pointer, located(array, SpvStorageClassInput, v.location, false),
                          located(type, SpvStorageClassOutput, v.location, v.kind != 'f')});
        if (v.location == io.uv) uv = passes.back().in;
    }

    const auto main = bound++;
    emit(body, SpvOpFunction, {none, main, SpvFunctionControlMaskNone, signature});
    emit(body, SpvOpLabel, {bound++});
    auto pushed = [&](uint32_t member) {
        return value(SpvOpLoad, u32, {value(SpvOpAccessChain, pushWord, {push, number[member]})});
    };
    const auto perInstance = pushed(1);
    const auto captured = value(SpvOpINotEqual, boolean, {perInstance, number[0]});
    const auto store = bound++, raster = bound++;
    emit(body, SpvOpSelectionMerge, {raster, SpvSelectionControlMaskNone});
    emit(body, SpvOpBranchConditional, {captured, store, raster});
    emit(body, SpvOpLabel, {store});
    auto triangle = value(SpvOpBitcast, u32, {value(SpvOpLoad, i32, {primitive})});
    if (instance) {
        const auto index = value(SpvOpBitcast, u32,
            {value(SpvOpLoad, i32, {value(SpvOpAccessChain, inInt, {instance, number[0]})})});
        const auto relative = value(SpvOpISub, u32, {index, pushed(2)});
        triangle = value(SpvOpIAdd, u32, {value(SpvOpIMul, u32, {relative, perInstance}), triangle});
    }
    const auto first = value(SpvOpIMul, u32, {triangle, number[uv ? 6 : 3]});
    const auto target = value(SpvOpLoad, address, {value(SpvOpAccessChain, pushAddress, {push, number[0]})});
    auto loadPosition = [&](uint32_t i) {
        return value(SpvOpLoad, vec4, {value(SpvOpAccessChain, inVec4, {glIn, number[i], number[0]})});
    };
    auto write = [&](uint32_t offset, uint32_t data) {
        const auto index = value(SpvOpIAdd, u32, {first, number[offset]});
        const auto pointer = value(SpvOpAccessChain, row, {target, number[0], index});
        emit(body, SpvOpStore, {pointer, data, SpvMemoryAccessAlignedMask, 16});
    };
    // The cascade spans -1 to 1. Lamp rays never leave it and sun rays lean by
    // 0.7 degrees at most, so nothing beyond 4 can be hit. A few such triangles
    // stretch the whole structure until its sort cannot tell near ones apart.
    uint32_t corners[3], above = 0, below = 0;
    for (uint32_t i = 0; i < 3; ++i) {
        corners[i] = position ? value(SpvOpLoad, vec4, {value(SpvOpAccessChain, inVec4, {position, number[i]})}) : loadPosition(i);
        const auto more = value(SpvOpFOrdGreaterThan, bvec4, {corners[i], limit}), less = value(SpvOpFOrdLessThan, bvec4, {corners[i], minus});
        above = above ? value(SpvOpLogicalAnd, bvec4, {above, more}) : more;
        below = below ? value(SpvOpLogicalAnd, bvec4, {below, less}) : less;
    }
    const auto outside = value(SpvOpLogicalOr, bvec4, {above, below});
    const auto beyond = value(SpvOpLogicalOr, boolean, {value(SpvOpCompositeExtract, boolean, {outside, 0}),
                                                        value(SpvOpCompositeExtract, boolean, {outside, 1})});
    const auto partial = value(SpvOpIEqual, boolean, {pushed(3), number[0]});
    corners[0] = value(SpvOpSelect, vec4, {value(SpvOpLogicalAnd, boolean, {beyond, partial}), inactive, corners[0]});
    for (uint32_t i = 0; i < 3; ++i) {
        write(uv ? 2 * i : i, corners[i]);
        if (uv) write(2 * i + 1, value(SpvOpLoad, vec4, {value(SpvOpAccessChain, inVec4, {uv, number[i]})}));
    }
    emit(body, SpvOpBranch, {raster});
    emit(body, SpvOpLabel, {raster});
    for (uint32_t i = 0; i < 3; ++i) {
        const auto clip = loadPosition(i);
        const auto pointer = value(SpvOpAccessChain, outVec4, {glOut, number[0]});
        emit(body, SpvOpStore, {pointer, clip});
        for (const auto& p : passes) {
            const auto data = value(SpvOpLoad, p.type, {value(SpvOpAccessChain, p.pointer, {p.in, number[i]})});
            emit(body, SpvOpStore, {p.out, data});
        }
        emit(body, SpvOpEmitVertex, {});
    }
    emit(body, SpvOpReturn, {});
    emit(body, SpvOpFunctionEnd, {});

    head[3] = bound;
    emit(head, SpvOpCapability, {SpvCapabilityGeometry});
    emit(head, SpvOpCapability, {SpvCapabilityPhysicalStorageBufferAddresses});
    emit(head, SpvOpMemoryModel, {SpvAddressingModelPhysicalStorageBuffer64, SpvMemoryModelGLSL450});
    head.insert(head.end(), {word(uint32_t(interfaces.size()) + 5, SpvOpEntryPoint), SpvExecutionModelGeometry, main,
                             0x6e69616d, 0}); // "main"
    head.insert(head.end(), interfaces.begin(), interfaces.end());
    for (auto mode : {SpvExecutionModeTriangles, SpvExecutionModeOutputTriangleStrip})
        emit(head, SpvOpExecutionMode, {main, uint32_t(mode)});
    emit(head, SpvOpExecutionMode, {main, SpvExecutionModeInvocations, 1});
    emit(head, SpvOpExecutionMode, {main, SpvExecutionModeOutputVertices, 3});
    for (const auto* part : {&marks, &types, &body}) head.insert(head.end(), part->begin(), part->end());
    return head;
}

// The instructions of main before its first real one are all variables.
size_t mainStart(Words code, size_t body, uint32_t entry) {
    auto words = code.subspan(body);
    bool main = false, label = false;
    while (!words.empty()) {
        const auto start = code.size() - words.size();
        const auto inst = nextInstruction(words);
        if (inst.empty()) return 0;
        const auto op = inst[0] & SpvOpCodeMask;
        if (op == SpvOpFunction) main = inst[2] == entry;
        else if (main && op == SpvOpLabel) label = true;
        else if (main && label && op != SpvOpVariable) return start;
    }
    return 0;
}

// With an interface, leave the outputs for a geometry shader to store.
// Otherwise capture them with transform feedback.
std::vector<uint32_t> capturePosition(Words code, unsigned uvLocation, Interface* io = nullptr) {
    const bool cutout = uvLocation != 0;
    struct Output { uint32_t id, type; };
    std::unordered_map<uint32_t, uint32_t> located;
    std::unordered_map<uint32_t, char> vectors, outputs;
    std::vector<Output> written;
    uint32_t intType = 0, instance = 0, instanceType = 0, inputInt = 0, members = 0;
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
        if (op == SpvOpDecorate && inst.size() == 4 && inst[2] == SpvDecorationLocation) {
            nextLocation = std::max(nextLocation, inst[3] + 1);
            located[inst[1]] = inst[3];
        }
        if (io) {
            if (op == SpvOpDecorate && inst.size() >= 3 && inst[2] == SpvDecorationComponent) return {};
            if (op == SpvOpDecorate && inst.size() == 4 && inst[2] == SpvDecorationBuiltIn &&
                inst[3] == SpvBuiltInInstanceIndex) instance = inst[1];
            if (op == SpvOpTypeInt && inst[2] == 32 && inst[3]) intType = inst[1];
            if (op == SpvOpTypeStruct && inst[1] == target) members = uint32_t(inst.size()) - 2;
            if (op == SpvOpTypeVector && inst[3] == 4)
                vectors[inst[1]] = inst[2] == scalar ? 'f' : inst[2] == intType ? 'i' : inst[2] == uintType ? 'u' : 0;
            if (op == SpvOpTypePointer && inst[2] == SpvStorageClassOutput) {
                auto kind = vectors.find(inst[3]);
                if (kind != vectors.end()) outputs[inst[1]] = kind->second;
            }
            if (op == SpvOpTypePointer && inst[2] == SpvStorageClassInput && inst[3] == intType) inputInt = inst[1];
            if (op == SpvOpVariable && inst[2] == instance) instanceType = inst[1];
            if (op == SpvOpVariable && inst[3] == SpvStorageClassOutput) written.push_back({inst[2], inst[1]});
        }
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
    size_t start = 0;
    if (io) {
        if (!block || members != 1 || nextLocation + 2 > 16) return {};
        for (const auto& o : written) {
            if (o.id == output) continue;
            const auto location = located.find(o.id);
            const auto kind = outputs.find(o.type);
            if (location == located.end() || kind == outputs.end() || !kind->second) return {};
            io->varyings.push_back({location->second, kind->second});
        }
        if (instance) {
            start = mainStart(code, body, entry);
            if (!start || !inputInt || instanceType != inputInt) return {};
            io->instance = std::max(nextLocation, 1u) + restore;
        }
        // Zero means gl_Position, so a restored position never uses location 0.
        nextLocation = std::max(nextLocation, 1u);
        if (restore) io->position = nextLocation;
        io->uv = uvLocation;
    }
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
    const size_t entryAt = entryStart + (io ? 0 : 2);
    if (!io) result.insert(result.end(), {2u << SpvWordCountShift | SpvOpCapability, SpvCapabilityTransformFeedback});
    copyTo(entryEnd);
    if (restore) {
        result[3] += 6;
        result[entryAt] += 1u << SpvWordCountShift;
        result.push_back(pos);
    }
    const uint32_t instanceOut = result[3];
    if (io && instance) {
        result[3] += 3;
        result[entryAt] += 1u << SpvWordCountShift;
        result.push_back(instanceOut);
    }
    if (!io) result.insert(result.end(), {3u << SpvWordCountShift | SpvOpExecutionMode, entry, SpvExecutionModeXfb});
    copyTo(decoration);
    constexpr uint32_t decorate = 4u << SpvWordCountShift | SpvOpDecorate;
    if (io) {
        if (restore) result.insert(result.end(), {decorate, pos, SpvDecorationLocation, nextLocation});
        if (instance) result.insert(result.end(), {decorate, instanceOut, SpvDecorationLocation, io->instance});
        copyTo(body);
        if (restore)
            result.insert(result.end(), {4u << SpvWordCountShift | SpvOpVariable, vecPointer, pos, SpvStorageClassOutput});
        if (instance) {
            result.insert(result.end(), {word(4, SpvOpTypePointer), instanceOut+1, SpvStorageClassOutput, intType,
                                         word(4, SpvOpVariable), instanceOut+1, instanceOut, SpvStorageClassOutput});
            copyTo(start);
            result.insert(result.end(), {word(4, SpvOpLoad), intType, instanceOut+2, instance,
                                         word(3, SpvOpStore), instanceOut, instanceOut+2});
        }
    } else result.insert(result.end(), {decorate, pos, SpvDecorationXfbBuffer, 0,
                                        decorate, pos, SpvDecorationXfbStride, cutout ? 32u : 16u});
    if (cutout && !io)
        result.insert(result.end(), {decorate, uv, SpvDecorationXfbBuffer, 0,
                                     decorate, uv, SpvDecorationXfbStride, 32,
                                     decorate, uv, SpvDecorationOffset, 16});
    if (restore) {
        if (!io) {
            result.insert(result.end(), {decorate, pos, SpvDecorationOffset, 0,
                                         decorate, pos, SpvDecorationLocation, nextLocation});
            copyTo(body);
            result.insert(result.end(), {4u << SpvWordCountShift | SpvOpVariable, vecPointer, pos, SpvStorageClassOutput});
        }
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
    } else if (io) {
        // The geometry shader reads gl_Position itself.
    } else if (block) {
        result.insert(result.end(), {5u << SpvWordCountShift | SpvOpMemberDecorate, target, member, SpvDecorationOffset, 0});
    } else {
        result.insert(result.end(), {decorate, output, SpvDecorationOffset, 0});
    }
    copyTo(code.size());
    return result;
}

// Feral keeps the D3D slot names. Accept only shaders that cannot see anything
// but vertices, WorldBuffer (b0), the camera row of SceneBuffer (b2) and the
// stream scales (b3): no palettes, time, textures or material constants.
RigidShader rigidShader(Words code) {
    RigidShader result;
    std::unordered_map<uint32_t, std::string_view> names;
    std::unordered_map<uint32_t, uint32_t> sets, bindings, constants, pointees;
    std::unordered_map<uint32_t, uint32_t> blocks;
    bool placed = false;
    auto words = code.subspan(headerWords);
    while (!words.empty()) {
        const auto inst = nextInstruction(words);
        if (inst.empty()) return {};
        const auto op = inst[0] & SpvOpCodeMask;
        if (op == SpvOpName) names[inst[1]] = reinterpret_cast<const char*>(&inst[2]);
        else if (op == SpvOpDecorate && inst[2] == SpvDecorationDescriptorSet) sets[inst[1]] = inst[3];
        else if (op == SpvOpDecorate && inst[2] == SpvDecorationBinding) bindings[inst[1]] = inst[3];
        else if (op == SpvOpConstant) constants[inst[2]] = inst[3];
        else if (op == SpvOpTypePointer) pointees[inst[1]] = inst[3];
        else if (op == SpvOpVariable && (inst[3] == SpvStorageClassUniformConstant || inst[3] == SpvStorageClassUniform ||
                                         inst[3] == SpvStorageClassStorageBuffer)) {
            const auto name = names[pointees[inst[1]]];
            const RigidShader::Slot slot{sets[inst[2]], bindings[inst[2]]};
            if (name == "cb_vs0" && !slot.set) result.world = slot.binding;
            else if (name == "cb_vs2" && !slot.set) result.view = slot.binding;
            else if (name.size() == 10 && name.starts_with("vertex") && name.ends_with("_vs") && name[6] >= '0' && name[6] <= '2')
                result.vertices[name[6] - '0'] = slot;
            else if (name != "cb_vs3") return {}; // Texture coordinate scales.
            blocks[inst[2]] = name == "cb_vs0" ? 0 : name == "cb_vs2" ? 2 : 3;
        } else if (const auto block = inst.size() > 3 && (op == SpvOpAccessChain || op == SpvOpInBoundsAccessChain || op == SpvOpLoad)
                       ? blocks.find(inst[3]) : blocks.end(); block != blocks.end()) {
            if (op == SpvOpLoad || inst.size() < 6) return {};
            const auto row = constants.find(inst[5]);
            if (block->second == 0) {
                // Rows 0-3 are the light's matrix. World is indexed by instance.
                if (row == constants.end()) placed = true;
                else if (row->second > 3) return {};
            } else if (block->second == 2 && (row == constants.end() || (row->second != 63 && row->second != 93))) return {};
        }
    }
    if (!placed || result.view == RigidShader::none || result.vertices[0].set == RigidShader::none) return {};
    return result;
}

struct Vertex {
    Vertex(Words code, uint64_t hash) : source(code.begin(), code.end()), rigid(rigidShader(code)) { rigid.hash = hash; }
    ~Vertex() {
        for (auto module : modules) if (module) vkDestroyShaderModule(device, module, nullptr);
        for (auto module : directModules) if (module) vkDestroyShaderModule(device, module, nullptr);
    }

    static unsigned uvLocation(CasterMaterial material) {
        return material == CasterMaterial::LayeredDetail || material == CasterMaterial::LayeredTerrain
               ? 2 : unsigned(textured(material));
    }
    static VkShaderModule compile(VkDevice device, const std::vector<uint32_t>& code) {
        if (code.empty()) return {};
        VkShaderModuleCreateInfo info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        info.codeSize = code.size() * sizeof(uint32_t);
        info.pCode = code.data();
        VkShaderModule module{};
        return vkCreateShaderModule(device, &info, nullptr, &module) == VK_SUCCESS ? module : VkShaderModule{};
    }
    VkShaderModule variant(CasterMaterial material) {
        const unsigned location = uvLocation(material);
        std::call_once(init[location], [&] { modules[location] = compile(device, capturePosition(source, location)); });
        return modules[location];
    }
    // Null when the shader has outputs that the geometry shader cannot forward.
    const Interface* directVariant(CasterMaterial material, VkShaderModule& module) {
        const unsigned location = uvLocation(material);
        std::call_once(directInit[location], [&] {
            directModules[location] = compile(device, capturePosition(source, location, &interfaces[location]));
        });
        module = directModules[location];
        return module ? &interfaces[location] : nullptr;
    }
    std::once_flag init[3], directInit[3];
    std::vector<uint32_t> source;
    RigidShader rigid;
    VkDevice device{};
    VkShaderModule modules[3]{}, directModules[3]{};
    Interface interfaces[3];
};

struct Caster { VkDevice device; CasterPipeline feedback; };
std::mutex mutex;
std::unordered_map<VkShaderModule, std::shared_ptr<Vertex>> vertices;
std::unordered_map<VkShaderModule, CasterMaterial> fragments;
std::unordered_map<VkPipeline, Caster> casters;
std::unordered_map<VkPipelineLayout, VkPushConstantRange> layouts;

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

void rememberCasterLayout(VkPipelineLayout layout, const VkPushConstantRange& range) {
    std::lock_guard guard(mutex);
    layouts[layout] = range;
}

void forgetCasterLayout(VkPipelineLayout layout) {
    std::lock_guard guard(mutex);
    layouts.erase(layout);
}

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
    auto vertex = std::make_shared<Vertex>(code, hash);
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
    CasterPipeline feedback;
    {
        std::lock_guard guard(mutex);
        if (auto layout = layouts.find(info.layout); layout != layouts.end()) {
            feedback.direct = layout->first;
            feedback.range = layout->second;
        }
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
    // Capture the assembled vertices during the original shadow draw.
    // Retain its fragment shader (including alpha discard), depth and culling.
    VkPipelineShaderStageCreateInfo stages[3];
    std::copy_n(info.pStages, info.stageCount, stages);
    variant.pStages = stages;
    feedback.material = material;
    feedback.strip = info.pInputAssemblyState->topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    feedback.restart = restart;
    // Only feedback counts the triangles that a restarted strip leaves out.
    const auto* io = feedback.direct && !restart ? vertex->directVariant(material, stages[vs].module) : nullptr;
    if (io) {
        auto& gs = stages[variant.stageCount++];
        gs = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        gs.stage = VK_SHADER_STAGE_GEOMETRY_BIT;
        gs.module = Vertex::compile(gpu.device, captureGeometry(*io, feedback.range.offset));
        gs.pName = "main";
        feedback.instanced = io->instance != 0;
        // A saturated light-facing depth has lost the plane it came from.
        if (io->position && feedback.instanced) feedback.rigid = vertex->rigid;
        const bool built = gs.module && vkCreateGraphicsPipelines(gpu.device, VK_NULL_HANDLE, 1, &variant, nullptr,
                                                                  &feedback.pipeline) == VK_SUCCESS;
        vkDestroyShaderModule(gpu.device, gs.module, nullptr);
        if (!built) feedback.pipeline = {};
        variant.stageCount = info.stageCount;
    }
    if (!feedback.pipeline) {
        feedback.direct = {};
        stages[vs].module = vertex->variant(material);
        if (!stages[vs].module || vkCreateGraphicsPipelines(gpu.device, VK_NULL_HANDLE, 1, &variant, nullptr,
                                                            &feedback.pipeline) != VK_SUCCESS) return;
    }
    std::lock_guard guard(mutex);
    casters.emplace(original, Caster{gpu.device, feedback});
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
    layouts.clear();
    vertices.clear();
    fragments.clear();
}
} // namespace sotr
