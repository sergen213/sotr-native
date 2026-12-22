#include "casters.hpp"
#include "menu.hpp"
#include "profile.hpp"
#include "shadow_trace.comp.h"
#include "shadow_cutout.comp.h"
#include "local_trace.comp.h"
#include "local_cutout.comp.h"
#include "shadow_filter.comp.h"

#include <algorithm>

#include <cstdio>
#include <iterator>
#include <mutex>
#include <unordered_map>
#include <utility>

namespace sotr {
namespace {
struct Capture {
    int32_t rays, spacing;
    uint32_t layers, complete, drawCount, offsets[shadowCascades];
    float lightZ;
    int32_t stage, history;
};
static_assert(sizeof(Capture) == 48);
constexpr VkDescriptorType bindings[] = {
    VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
    VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
    VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
    VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
    VK_DESCRIPTOR_TYPE_STORAGE_BUFFER
};
struct ShadowPass {
    VkDevice device{};
    VkDescriptorSetLayout set{};
    VkPipelineLayout layout{};
    VkPipeline pipeline{}, filter{};
    bool disabled{};
    uint64_t recorded{}, previous{};
    VkExtent2D size{};
    uint32_t quality{};
};
ShadowPass sunPass, cutoutPass, spotPass, spotCutoutPass;
Capture captureFor(const ShadowFrame& frame, int rays) {
    Capture result{rays, int32_t(frame.meshStep), frame.tracedLayers, frame.completeLayers};
    if (frame.materials) {
        result.drawCount = frame.materials->drawCount;
        std::copy_n(frame.materials->offsets, shadowCascades, result.offsets);
    }
    return result;
}
std::mutex shadowMutex;

struct TextureTable {
    VkCommandPool commandPool;
    VkDescriptorSet set;
    uint64_t recording{};
};
struct TextureCache {
    VkDevice device{};
    VkDescriptorSetLayout layout{};
    VkDescriptorPool pool{};
    std::unordered_map<VkCommandBuffer, TextureTable> tables;
    bool warned{};
} textures;

VkResult initializeTextures(VkDevice device, uint32_t limit) {
    if (textures.device) return textures.device == device ? VK_SUCCESS : VK_ERROR_INITIALIZATION_FAILED;
    constexpr uint32_t maxTables = 256;
    const VkDescriptorSetLayoutBinding binding{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                               limit, VK_SHADER_STAGE_COMPUTE_BIT};
    VkDescriptorSetLayoutCreateInfo layout{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    layout.bindingCount = 1;
    layout.pBindings = &binding;
    VkDescriptorSetLayout setLayout{};
    auto result = vkCreateDescriptorSetLayout(device, &layout, nullptr, &setLayout);
    if (result != VK_SUCCESS) return result;
    const VkDescriptorPoolSize size{binding.descriptorType, maxTables * limit};
    VkDescriptorPoolCreateInfo pool{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pool.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    pool.maxSets = maxTables;
    pool.poolSizeCount = 1;
    pool.pPoolSizes = &size;
    VkDescriptorPool descriptorPool{};
    result = vkCreateDescriptorPool(device, &pool, nullptr, &descriptorPool);
    if (result != VK_SUCCESS) {
        vkDestroyDescriptorSetLayout(device, setLayout, nullptr);
        return result;
    }
    textures.device = device;
    textures.layout = setLayout;
    textures.pool = descriptorPool;
    return VK_SUCCESS;
}

VkDescriptorSet textureSet(VkCommandBuffer cmd, const ShadowFrame& frame) {
    if (!frame.commandPool || !frame.recording) return VK_NULL_HANDLE;
    auto it = textures.tables.find(cmd);
    if (it == textures.tables.end()) {
        VkDescriptorSetAllocateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        info.descriptorPool = textures.pool;
        info.descriptorSetCount = 1;
        info.pSetLayouts = &textures.layout;
        VkDescriptorSet set{};
        auto result = vkAllocateDescriptorSets(textures.device, &info, &set);
        if (result != VK_SUCCESS) {
            if (!textures.warned)
                std::fprintf(stderr, "[sotr] Cutout texture table allocation failed (%d); retaining native shadows\n", result);
            textures.warned = true;
            return VK_NULL_HANDLE;
        }
        it = textures.tables.emplace(cmd, TextureTable{frame.commandPool, set}).first;
    }
    auto& table = it->second;
    // A new recording retires this buffer's earlier uses. Never rewrite a set
    // already referenced by the sun or another light in this recording.
    if (table.recording != frame.recording) {
        VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        write.dstSet = table.set;
        write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        write.descriptorCount = frame.materials->textureLimit;
        write.pImageInfo = frame.materials->textures;
        vkUpdateDescriptorSets(textures.device, 1, &write, 0, nullptr);
        table.recording = frame.recording;
    }
    return table.set;
}

void release(ShadowPass& pass) {
    if (pass.device) {
        vkDestroyPipeline(pass.device, pass.pipeline, nullptr);
        vkDestroyPipeline(pass.device, pass.filter, nullptr);
        vkDestroyPipelineLayout(pass.device, pass.layout, nullptr);
        vkDestroyDescriptorSetLayout(pass.device, pass.set, nullptr);
    }
    pass = {};
}

VkResult initialize(ShadowPass& pass, VkDevice device, bool local, uint32_t textureLimit) {
    if (!vkCmdPushDescriptorSetKHR) return VK_ERROR_EXTENSION_NOT_PRESENT;
    pass.device = device;
    VkDescriptorSetLayoutBinding slots[std::size(bindings)]{};
    for (uint32_t i = 0; i < std::size(slots); ++i) slots[i] = {i, bindings[i], 1, VK_SHADER_STAGE_COMPUTE_BIT};
    VkDescriptorSetLayoutCreateInfo set{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    set.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
    const bool cutouts = textureLimit != 0;
    if (cutouts) {
        auto result = initializeTextures(device, textureLimit);
        if (result != VK_SUCCESS) return result;
    }
    set.bindingCount = cutouts ? 8 : 6;
    if (!local) slots[set.bindingCount++] = slots[8];
    set.pBindings = slots;
    auto result = vkCreateDescriptorSetLayout(device, &set, nullptr, &pass.set);
    if (result != VK_SUCCESS) return result;
    const VkPushConstantRange constants{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Capture)};
    VkPipelineLayoutCreateInfo layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    const VkDescriptorSetLayout sets[]{pass.set, textures.layout};
    layout.setLayoutCount = cutouts ? 2 : 1;
    layout.pSetLayouts = sets;
    layout.pushConstantRangeCount = 1;
    layout.pPushConstantRanges = &constants;
    result = vkCreatePipelineLayout(device, &layout, nullptr, &pass.layout);
    if (result != VK_SUCCESS) return result;
    auto compile = [&](const auto& code, VkPipeline& pipeline) {
        VkShaderModuleCreateInfo module{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        module.codeSize = sizeof(code);
        module.pCode = code;
        VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        ci.layout = pass.layout;
        ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        ci.stage.pName = "main";
        const VkSpecializationMapEntry entry{0, 0, sizeof(textureLimit)};
        const VkSpecializationInfo spec{1, &entry, sizeof(textureLimit), &textureLimit};
        if (cutouts) ci.stage.pSpecializationInfo = &spec;
        auto status = vkCreateShaderModule(device, &module, nullptr, &ci.stage.module);
        if (status != VK_SUCCESS) return status;
        status = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &ci, nullptr, &pipeline);
        vkDestroyShaderModule(device, ci.stage.module, nullptr);
        return status;
    };
    if (local) return cutouts ? compile(local_cutout, pass.pipeline) : compile(local_trace, pass.pipeline);
    result = cutouts ? compile(shadow_cutout, pass.pipeline) : compile(shadow_trace, pass.pipeline);
    return result == VK_SUCCESS ? compile(shadow_filter, pass.filter) : result;
}

bool prepare(ShadowPass& pass, VkDevice device, bool local, const ShadowFrame& frame) {
    if (pass.disabled) return false;
    if (pass.device) return pass.device == device;
    auto result = initialize(pass, device, local, frame.materials ? frame.materials->textureLimit : 0);
    if (result == VK_SUCCESS) return true;
    release(pass);
    pass.disabled = true;
    std::fprintf(stderr, "[sotr] %s ray-query pipeline failed (%d); retaining native shadows\n",
                 local ? "Spot" : "Sun", result);
    return false;
}

bool bind(ShadowPass& pass, VkDevice device, VkCommandBuffer cmd, const ShadowFrame &frame,
          const VkDescriptorBufferInfo* records = nullptr) {
    if (!prepare(pass, device, records != nullptr, frame)) return false;
    const VkDescriptorImageInfo depth{VK_NULL_HANDLE, frame.depth.view,
                                      records ? frame.depth.layout : VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL};
    const VkDescriptorImageInfo mask{VK_NULL_HANDLE, frame.mask.view, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSetAccelerationStructureKHR scene{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
    scene.accelerationStructureCount = 1;
    scene.pAccelerationStructures = &frame.scene;
    VkWriteDescriptorSet writes[std::size(bindings)]{};
    for (uint32_t i = 0; i < std::size(bindings); ++i) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = bindings[i];
    }
    writes[0].pBufferInfo = &frame.constants[0];
    writes[1].pBufferInfo = &frame.constants[1];
    writes[2].pImageInfo = &depth;
    writes[3].pImageInfo = &mask;
    writes[4].pNext = &scene;
    writes[5].pBufferInfo = records ? records : &frame.filter;
    VkDescriptorSet table{};
    if (frame.materials) {
        table = textureSet(cmd, frame);
        if (!table) return false;
        writes[6].pBufferInfo = &frame.materials->vertices;
        writes[7].pBufferInfo = &frame.materials->draws;
    }
    uint32_t count = frame.materials ? 8 : 6;
    if (!records) {
        writes[count].dstBinding = 8;
        writes[count++].pBufferInfo = &frame.history;
    }
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pass.pipeline);
    vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pass.layout, 0, count, writes);
    if (table) vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pass.layout, 1, 1, &table, 0, nullptr);
    return true;
}

void transition(VkCommandBuffer cmd, const ShadowFrame &frame, bool restore) {
    // Use the actual final layouts of both attachments, not a subsequent light's descriptor.
    VkImageMemoryBarrier barriers[2]{};
    auto& mask = barriers[0];
    mask.image = frame.mask.image;
    mask.oldLayout = frame.mask.layout;
    mask.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    mask.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, frame.maskLayer, 1};
    auto& depth = barriers[1];
    depth.image = frame.depth.image;
    depth.oldLayout = frame.depth.layout;
    depth.newLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
    depth.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
    if (frame.depth.format == VK_FORMAT_D32_SFLOAT_S8_UINT)
        depth.subresourceRange.aspectMask |= VK_IMAGE_ASPECT_STENCIL_BIT;
    mask.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    depth.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    for (auto& b : barriers) {
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        if (restore) {
            std::swap(b.oldLayout, b.newLayout);
            b.srcAccessMask = b.dstAccessMask;
            b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        }
    }
    vkCmdPipelineBarrier(cmd, restore ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         restore ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         0, 0, nullptr, 0, nullptr, std::size(barriers), barriers);
}
} // namespace

void shadows(const Device &dev, VkCommandBuffer cmd, uint64_t serial, uint32_t cascades, ShadowFrame &frame) {
    const auto quality = shadowQuality();
    // The near mesh reads the just-finished depth attachment before the AS build.
    // Medium builds only the caster scene shared with local lights.
    if (quality >= 2) transition(cmd, frame, false);
    const bool ready = buildScene(dev, cmd, serial, cascades, frame);
    if (quality < 2) return;
    if (!ready || !frame.filter.buffer) {
        transition(cmd, frame, true);
        return;
    }
    const bool reversed = frame.compare == VK_COMPARE_OP_GREATER || frame.compare == VK_COMPARE_OP_GREATER_OR_EQUAL;
    std::lock_guard guard(shadowMutex);
    auto& pass = frame.materials ? cutoutPass : sunPass;
    if (!bind(pass, dev.device, cmd, frame)) {
        transition(cmd, frame, true);
        return;
    }
    auto capture = captureFor(frame, quality == 3 ? 3 : 1);
    capture.lightZ = reversed ? 1.0f : -1.0f;
    const auto size = frame.mask.size;
    if (uint64_t(size.width) * size.height <= (frame.history.range - 80) / 8) {
        const bool continuous = pass.previous + 1 == serial && pass.quality == quality &&
                                pass.size.width == size.width && pass.size.height == size.height;
        capture.history = continuous ? 2 : 1;
    }
    pass.previous = serial;
    pass.size = size;
    pass.quality = quality;
    static constexpr const char* passNames[] = {"companion: sun rays", "companion: shadow filter reduce",
        "companion: shadow filter blur", "companion: shadow filter resolve", "companion: shadow filter history"};
    // Commit only after all workgroups have finished reading the previous frame.
    const int lastStage = capture.history ? 4 : 3;
    for (capture.stage = 0; capture.stage <= lastStage; ++capture.stage) {
        if (capture.stage) {
            const VkMemoryBarrier samples{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_SHADER_WRITE_BIT,
                                          VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT};
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                 0, 1, &samples, 0, nullptr, 0, nullptr);
            if (capture.stage == 1) vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pass.filter);
        }
        const unsigned group = capture.stage == 1 || capture.stage == 2 ? 16 : 8;
        vkCmdPushConstants(cmd, pass.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(capture), &capture);
        vkCmdDispatch(cmd, (frame.mask.size.width + group - 1) / group, (frame.mask.size.height + group - 1) / group, 1);
        if (profileLevel()) profileEffect(cmd, passNames[capture.stage]);
    }
    transition(cmd, frame, true);
    if (++pass.recorded == 1 || pass.recorded % 600 == 0)
        std::fprintf(stderr, "[SOTR] sun shadow passes %lu, ray budget %d\n", pass.recorded, capture.rays);
    if (pass.recorded == 1) {
        // Compile the matching spot shader with the sun pass, not mid-turn
        // when the first local light comes into view.
        prepare(frame.materials ? spotCutoutPass : spotPass, dev.device, true, frame);
        std::fprintf(stderr, "[sotr] Sun ray queries: cascades 0x%x, %u alpha draws, mask %ux%u\n",
                     capture.layers, capture.drawCount, frame.mask.size.width, frame.mask.size.height);
    }
}

void localShadows(const Device& dev, VkCommandBuffer cmd, const ShadowFrame& frame,
                  const VkDescriptorBufferInfo& records) {
    std::lock_guard guard(shadowMutex);
    auto& pass = frame.materials ? spotCutoutPass : spotPass;
    if (!bind(pass, dev.device, cmd, frame, &records)) return;
    // Both the native resolve and the ray pass access the same array in GENERAL.
    const VkMemoryBarrier visibility{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_SHADER_WRITE_BIT,
                                     VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         0, 1, &visibility, 0, nullptr, 0, nullptr);
    const auto quality = shadowQuality();
    const auto params = captureFor(frame, quality == 3 ? 13 : quality == 2 ? 5 : 1);
    vkCmdPushConstants(cmd, pass.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(params), &params);
    vkCmdDispatch(cmd, (frame.mask.size.width + 7) / 8, (frame.mask.size.height + 7) / 8, 1);
    if (profileLevel()) profileEffect(cmd, "companion: local light rays");
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         0, 1, &visibility, 0, nullptr, 0, nullptr);
    if (++pass.recorded == 1 || pass.recorded % 2400 == 0)
        std::fprintf(stderr, "[SOTR] local shadow passes %lu, ray budget %d, %u alpha draws\n",
                     pass.recorded, params.rays, params.drawCount);
}

void releaseShadowTextures(VkCommandPool pool, uint32_t count, const VkCommandBuffer* buffers) {
    std::lock_guard guard(shadowMutex);
    auto releaseTable = [](const TextureTable& table) {
        vkFreeDescriptorSets(textures.device, textures.pool, 1, &table.set);
    };
    if (count) {
        for (uint32_t i = 0; i < count; ++i) {
            auto node = textures.tables.extract(buffers[i]);
            if (node) releaseTable(node.mapped());
        }
    } else {
        std::erase_if(textures.tables, [&](const auto& entry) {
            if (entry.second.commandPool != pool) return false;
            releaseTable(entry.second);
            return true;
        });
    }
}

void destroyShadows() {
    std::lock_guard guard(shadowMutex);
    release(sunPass);
    release(cutoutPass);
    release(spotPass);
    release(spotCutoutPass);
    if (textures.device) {
        vkDestroyDescriptorPool(textures.device, textures.pool, nullptr);
        vkDestroyDescriptorSetLayout(textures.device, textures.layout, nullptr);
        textures = {};
    }
}
} // namespace sotr
