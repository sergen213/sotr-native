#include "casters.hpp"
#include "memory.hpp"
#include "menu.hpp"
#include "profile.hpp"
#include "sync.hpp"
#include "shadow_trace.comp.h"
#include "shadow_cutout.comp.h"
#include "local_trace.comp.h"
#include "local_cutout.comp.h"
#include "shadow_filter.comp.h"
#include "shadow_refine.comp.h"
#include "shadow_refine_cutout.comp.h"
#include "shadow_refine_list.comp.h"
#include "shadow_refine_cutout_list.comp.h"
#include "shadow_refine_tiles.comp.h"
#include "shadow_refine_cutout_tiles.comp.h"
#include "shadow_extra.comp.h"
#include "shadow_extra_cutout.comp.h"
#include "shadow_gather.comp.h"
#include "shadow_gather_cutout.comp.h"
#include "local_trace_list.comp.h"
#include "local_cutout_list.comp.h"
#include "local_overflow.comp.h"
#include "local_overflow_cutout.comp.h"
#include "local_disk.comp.h"
#include "local_disk_cutout.comp.h"
#include "local_gather.comp.h"
#include "local_gather_cutout.comp.h"
#include "moving_mask.comp.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <iterator>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>

namespace sotr {
namespace {
struct Capture {
    int32_t rays, spacing;
    uint32_t layers, complete, drawCount, offsets[shadowCascades];
    float lightZ;
    int32_t stage, history;
    uint32_t adaptive;
};
static_assert(sizeof(Capture) == 52);
constexpr VkDescriptorType bindings[] = {
    VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
    VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
    VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
    VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
    VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
    // Ray lists: indirect arguments, then three kinds of records.
    VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
    VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
    VK_DESCRIPTOR_TYPE_STORAGE_BUFFER
};
constexpr uint32_t historySlot = 8, listSlot = 9, listParts = 4, movingSlot = 13; // Sun, both, lamps.
struct ShadowPass {
    VkDevice device{};
    VkDescriptorSetLayout set{};
    VkPipelineLayout layout{};
    VkPipeline pipeline{}, filter{}; // For lamps, the second one marks what moves.
    VkPipeline refine{}; // Second half of the sun's first dispatch.
    VkPipeline rays{}, overflow{}, gather{}; // Only with ray lists.
    std::atomic<bool> ready{}, disabled{}; // Set by the compiler thread.
    uint64_t recorded{}, previous{};
    VkExtent2D size{};
    uint32_t quality{};
};
// Tracing in place, then with ray lists. The first entry also holds the history state.
ShadowPass sunPass[2], cutoutPass[2], spotPass[2], spotCutoutPass[2];
// A few long rays would hold up their whole wave and, one after another in the
// same lane, the whole pass. The first dispatch of a light lists them instead.
// They live in memory that the scene lends for one light at a time.
struct RayLists {
    VkDevice device{};
    bool supported{};
    VkDeviceSize most{}; // Entries that one dispatch can cover.
    VkDescriptorBufferInfo parts[listParts]{};
};
RayLists lists;
bool prepareLists(const Device& d, const ShadowFrame& frame) {
    if (lists.device != d.device) {
        VkPhysicalDevicePushDescriptorPropertiesKHR push{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PUSH_DESCRIPTOR_PROPERTIES_KHR};
        VkPhysicalDeviceProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &push};
        vkGetPhysicalDeviceProperties2(d.physical, &props);
        const auto& limits = props.properties.limits;
        // No pass has both the history and the marks.
        lists = {d.device, push.maxPushDescriptors >= std::size(bindings) - 1 && limits.maxPerStageDescriptorStorageBuffers >= 8 &&
                               limits.maxDescriptorSetStorageBuffers >= 8,
                 VkDeviceSize(limits.maxComputeWorkGroupCount[0]) * 64};
        if (!lists.supported) std::fprintf(stderr, "[sotr] No ray lists; tracing every shadow ray in place\n");
    }
    const auto& room = frame.lists;
    const auto pixels = VkDeviceSize(frame.mask.size.width) * frame.mask.size.height;
    // Bytes per pixel that fit every captured scene. Tiles beyond the end trace in place.
    constexpr VkDeviceSize share[listParts]{4, 15, 8, 5};
    const auto fixed = 64 + pixels * share[0] + 4 * 256;
    if (!lists.supported || !room.buffer || room.range <= fixed) return false;
    const auto scale = std::min<VkDeviceSize>(256, 256 * (room.range - fixed) / (28 * pixels));
    if (scale < 16) return false;
    auto offset = room.offset;
    for (uint32_t i = 0; i < listParts; ++i) {
        const auto bytes = ((i ? pixels * share[i] * scale / 256 : 64 + pixels * share[i]) + 255) / 256 * 256;
        lists.parts[i] = {room.buffer, offset, bytes};
        offset += bytes;
    }
    // The rays of a lamp. Those of the sun are larger and take the last two parts.
    lists.parts[3].range = std::min(lists.parts[3].range, lists.most * 4);
    return true;
}
Capture captureFor(const ShadowFrame& frame, int rays) {
    Capture result{rays, int32_t(frame.meshStep), frame.tracedLayers, frame.completeLayers};
    result.adaptive = selected(AdaptiveRays) && !abOff();
    if (frame.materials) {
        result.drawCount = frame.materials->drawCount;
        std::copy_n(frame.materials->offsets, shadowCascades, result.offsets);
    }
    return result;
}
std::mutex shadowMutex;
// One bit per pixel of the picture, see moving_mask.comp.
struct Moving {
    Block bits;
    VkExtent2D size{};
} moving;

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
        vkDestroyPipeline(pass.device, pass.refine, nullptr);
        vkDestroyPipeline(pass.device, pass.rays, nullptr);
        vkDestroyPipeline(pass.device, pass.overflow, nullptr);
        vkDestroyPipeline(pass.device, pass.gather, nullptr);
        vkDestroyPipelineLayout(pass.device, pass.layout, nullptr);
        vkDestroyDescriptorSetLayout(pass.device, pass.set, nullptr);
    }
    std::destroy_at(&pass);
    std::construct_at(&pass);
}

VkResult initialize(ShadowPass& pass, VkDevice device, bool local, uint32_t textureLimit, bool listed) {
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
    slots[set.bindingCount++] = slots[local ? movingSlot : historySlot];
    if (listed) for (uint32_t i = 0; i < listParts; ++i) slots[set.bindingCount++] = slots[listSlot + i];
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
    auto choose = [&](const auto& textured, const auto& solid, VkPipeline& pipeline) {
        return cutouts ? compile(textured, pipeline) : compile(solid, pipeline);
    };
    if (listed) {
        result = local ? choose(local_disk_cutout, local_disk, pass.rays) : choose(shadow_extra_cutout, shadow_extra, pass.rays);
        if (result == VK_SUCCESS)
            result = local ? choose(local_gather_cutout, local_gather, pass.gather) : choose(shadow_gather_cutout, shadow_gather, pass.gather);
        if (result == VK_SUCCESS)
            result = local ? choose(local_overflow_cutout, local_overflow, pass.overflow) : choose(shadow_refine_cutout_tiles, shadow_refine_tiles, pass.overflow);
        if (result != VK_SUCCESS) return result;
    }
    if (local) {
        result = listed ? choose(local_cutout_list, local_trace_list, pass.pipeline) : choose(local_cutout, local_trace, pass.pipeline);
        return result == VK_SUCCESS && !listed && !cutouts ? compile(moving_mask, pass.filter) : result;
    }
    result = listed ? choose(shadow_refine_cutout_list, shadow_refine_list, pass.refine) : choose(shadow_refine_cutout, shadow_refine, pass.refine);
    if (result == VK_SUCCESS) result = choose(shadow_cutout, shadow_trace, pass.pipeline);
    return result == VK_SUCCESS ? compile(shadow_filter, pass.filter) : result;
}

// A driver needs up to 50 ms for one of these. Never compile on the thread that
// records a frame; the native masks stay until the pipelines are there.
std::jthread compiler;
void compile(VkDevice device, uint32_t textureLimit) {
    compiler = std::jthread([=](std::stop_token stop) {
        const auto start = std::chrono::steady_clock::now();
        // What the current settings use first, then the fallbacks.
        for (const bool listed : {true, false}) for (const bool cutouts : {true, false}) for (const bool local : {false, true}) {
            if (stop.stop_requested()) return;
            if (cutouts && !textureLimit) continue;
            auto& pass = (local ? cutouts ? spotCutoutPass : spotPass : cutouts ? cutoutPass : sunPass)[listed];
            const auto result = initialize(pass, device, local, cutouts ? textureLimit : 0, listed);
            if (result == VK_SUCCESS) {
                pass.ready.store(true, std::memory_order_release);
                continue;
            }
            pass.disabled = true;
            std::fprintf(stderr, "[sotr] %s ray-query pipeline failed (%d); %s\n", local ? "Spot" : "Sun", result,
                         listed ? "tracing in place" : "retaining native shadows");
        }
        std::fprintf(stderr, "[sotr] Shadow ray pipelines compiled in %.0f ms\n",
                     std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
    });
}

bool bind(ShadowPass& pass, VkDevice device, VkCommandBuffer cmd, const ShadowFrame &frame, bool listed,
          const VkDescriptorBufferInfo* records = nullptr) {
    if (!pass.ready.load(std::memory_order_acquire) || pass.device != device) return false;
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
    const VkDescriptorBufferInfo marks{moving.bits.buffer, 0, VK_WHOLE_SIZE};
    const bool marked = marks.buffer && moving.size.width == frame.mask.size.width && moving.size.height == frame.mask.size.height;
    if (records && frame.meshStep && !marked) return false;
    // Only rays on the camera's depth look at the marks. The others get any buffer.
    writes[count].dstBinding = records ? movingSlot : historySlot;
    writes[count++].pBufferInfo = !records ? &frame.history : marked ? &marks : records;
    // The sun has two kinds of records. Its rays use the space of the last two parts.
    VkDescriptorBufferInfo sunRays = lists.parts[2];
    sunRays.range = std::min(sunRays.range + lists.parts[3].range, lists.most * 32);
    if (listed) {
        for (uint32_t i = 0; i < listParts; ++i) {
            writes[count].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            writes[count].dstBinding = listSlot + i;
            writes[count++].pBufferInfo = i == 2 && !records ? &sunRays : &lists.parts[i];
        }
        // An earlier light may still read its arguments and records.
        // What traces in place: for a lamp the whole screen or nothing, for the sun rows of 256 listed tiles.
        const uint32_t arguments[16]{0, 1, 1, 0, 0, 1, 1, 0, 0, 0, 0, 0,
                                     records ? 0u : 256u, records ? (frame.mask.size.height + 7) / 8 : 0u, 1, 0};
        barrier(cmd, computeWrite | indirectRead, transferWrite);
        vkCmdUpdateBuffer(cmd, lists.parts[0].buffer, lists.parts[0].offset, sizeof(arguments), arguments);
    }
    // A light's rays go into the array its game pass just wrote. Both use GENERAL.
    if (listed || records) barrier(cmd, listed ? computeWrite | transferWrite : computeWrite, computeRead | computeWrite);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pass.pipeline);
    vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pass.layout, 0, count, writes);
    if (table) vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pass.layout, 1, 1, &table, 0, nullptr);
    return true;
}

// The shadow passes share one layout. Descriptors and push constants stay bound.
void nextPass(VkCommandBuffer cmd, VkPipeline pipeline, bool indirect = false) {
    const Use passes = computeRead | computeWrite;
    barrier(cmd, computeWrite, indirect ? passes | indirectRead : passes);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
}
void dispatchList(VkCommandBuffer cmd, uint32_t argument) {
    vkCmdDispatchIndirect(cmd, lists.parts[0].buffer, lists.parts[0].offset + argument * sizeof(uint32_t));
}
void traceLists(VkCommandBuffer cmd, const ShadowPass& pass, const char* raysName, const char* gatherName) {
    nextPass(cmd, pass.rays, true);
    dispatchList(cmd, 0);
    // What did not fit writes other pixels than the lists.
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pass.overflow);
    dispatchList(cmd, 12);
    if (profileLevel()) profileEffect(cmd, raysName);
    nextPass(cmd, pass.gather);
    dispatchList(cmd, 4);
    if (profileLevel()) profileEffect(cmd, gatherName);
}

void transition(VkCommandBuffer cmd, const ShadowFrame &frame, bool restore) {
    // Use the actual final layouts of both attachments, not a subsequent light's descriptor.
    VkImageAspectFlags aspect = VK_IMAGE_ASPECT_DEPTH_BIT;
    if (frame.depth.format == VK_FORMAT_D32_SFLOAT_S8_UINT) aspect |= VK_IMAGE_ASPECT_STENCIL_BIT;
    // The game's later barriers wait for the render pass we follow, and may sample its depth before that.
    const auto change = [restore](const Image& image, VkImageLayout ours, Use game, Use rays, VkImageSubresourceRange range) {
        return restore ? imageBarrier(image.image, ours, image.layout, rays, game, range)
                       : imageBarrier(image.image, image.layout, ours, game, rays, range);
    };
    const VkImageMemoryBarrier2 both[]{
        change(frame.mask, VK_IMAGE_LAYOUT_GENERAL, colorTarget, computeRead | computeWrite,
               {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, frame.maskLayer, 1}),
        change(frame.depth, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, depthTarget, computeRead, {aspect, 0, 1, 0, 1})};
    barrier(cmd, {}, both);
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
    auto& passes = frame.materials ? cutoutPass : sunPass;
    // One ray per pixel leaves too little for the lists to pay off.
    const bool listed = quality == 3 && !passes[1].disabled && prepareLists(dev, frame);
    auto& pass = passes[listed];
    auto& state = passes[0];
    if (!bind(pass, dev.device, cmd, frame, listed)) {
        transition(cmd, frame, true);
        return;
    }
    auto capture = captureFor(frame, quality == 3 ? 3 : 1);
    capture.lightZ = reversed ? 1.0f : -1.0f;
    const auto size = frame.mask.size;
    // Adaptive rays also save the history. It removes little of what the blur leaves.
    if (!capture.adaptive && uint64_t(size.width) * size.height <= (frame.history.range - 80) / 8) {
        const bool continuous = state.previous + 1 == serial && state.quality == quality &&
                                state.size.width == size.width && state.size.height == size.height;
        capture.history = continuous ? 2 : 1;
        state.previous = serial;
        state.size = size;
        state.quality = quality;
    }
    static constexpr const char* passNames[] = {"companion: sun rays", "companion: shadow filter reduce",
        "companion: shadow filter blur", "companion: shadow filter resolve", "companion: shadow filter history"};
    // Commit only after all workgroups have finished reading the previous frame.
    const int lastStage = capture.history ? 4 : 3;
    for (capture.stage = 0; capture.stage <= lastStage; ++capture.stage) {
        if (capture.stage) nextPass(cmd, pass.filter);
        const unsigned group = capture.stage == 1 || capture.stage == 2 ? 16 : 8;
        vkCmdPushConstants(cmd, pass.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(capture), &capture);
        vkCmdDispatch(cmd, (frame.mask.size.width + group - 1) / group, (frame.mask.size.height + group - 1) / group, 1);
        if (profileLevel()) profileEffect(cmd, passNames[capture.stage]);
        if (capture.stage) continue;
        nextPass(cmd, pass.refine);
        vkCmdDispatch(cmd, (size.width + 7) / 8, (size.height + 7) / 8, 1);
        if (profileLevel()) profileEffect(cmd, "companion: sun refine");
        if (listed) traceLists(cmd, pass, "companion: sun extra rays", "companion: sun gather");
    }
    transition(cmd, frame, true);
    if (++state.recorded == 1 || state.recorded % 600 == 0)
        std::fprintf(stderr, "[SOTR] sun shadow passes %lu, ray budget %d\n", state.recorded, capture.rays);
    if (state.recorded == 1) {
        std::fprintf(stderr, "[sotr] Sun ray queries: cascades 0x%x, %u alpha draws, mask %ux%u\n",
                     capture.layers, capture.drawCount, frame.mask.size.width, frame.mask.size.height);
    }
}

void localShadows(const Device& dev, VkCommandBuffer cmd, const ShadowFrame& frame,
                  const VkDescriptorBufferInfo& records) {
    std::lock_guard guard(shadowMutex);
    auto& passes = frame.materials ? spotCutoutPass : spotPass;
    const auto quality = shadowQuality();
    const bool listed = (quality == 3 || (quality == 2 && frame.meshStep)) && !passes[1].disabled && prepareLists(dev, frame);
    auto& pass = passes[listed];
    if (!bind(pass, dev.device, cmd, frame, listed, &records)) return;
    const auto params = captureFor(frame, quality == 3 ? 13 : quality == 2 ? 5 : 1);
    vkCmdPushConstants(cmd, pass.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(params), &params);
    vkCmdDispatch(cmd, (frame.mask.size.width + 7) / 8, (frame.mask.size.height + 7) / 8, 1);
    if (profileLevel()) profileEffect(cmd, "companion: local light rays");
    if (listed) traceLists(cmd, pass, "companion: local disk rays", "companion: local gather");
    // The game's next barrier waits for its own pass, which is compute too.
    barrier(cmd, computeWrite, computeRead | computeWrite);
    if (++pass.recorded == 1 || pass.recorded % 2400 == 0)
        std::fprintf(stderr, "[SOTR] local shadow passes %lu, ray budget %d, %u alpha draws\n",
                     pass.recorded, params.rays, params.drawCount);
}

bool markMoving(const Device& dev, VkCommandBuffer cmd, const Image& stencil) {
    std::lock_guard guard(shadowMutex);
    auto& pass = spotPass[0];
    if (!pass.ready.load(std::memory_order_acquire) || pass.device != dev.device) return false;
    const auto row = (stencil.size.width + 31) / 32;
    if (moving.size.width != stencil.size.width || moving.size.height != stencil.size.height) {
        retire(dev, moving.bits);
        moving.size = stencil.size;
        createBlock(dev, VkDeviceSize(row) * stencil.size.height * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, moving.bits);
    }
    if (!moving.bits.buffer) return false;
    const VkDescriptorImageInfo source{VK_NULL_HANDLE, stencil.view, stencil.layout};
    const VkDescriptorBufferInfo bits{moving.bits.buffer, 0, VK_WHOLE_SIZE};
    const VkWriteDescriptorSet writes[]{
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, {}, 2, 0, 1, bindings[2], &source, nullptr, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, {}, movingSlot, 0, 1, bindings[movingSlot], nullptr, &bits, nullptr}};
    barrier(cmd, computeRead, computeWrite);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pass.filter);
    vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pass.layout, 0, uint32_t(std::size(writes)), writes);
    vkCmdDispatch(cmd, (row + 7) / 8, (stencil.size.height + 7) / 8, 1);
    if (profileLevel()) profileEffect(cmd, "companion: moving things");
    barrier(cmd, computeWrite, computeRead);
    return true;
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

void prepareShadows(const Device& dev) {
    if (!compiler.joinable()) compile(dev.device, dev.cutouts);
}

void destroyShadows() {
    compiler = {}; // Stops after the pipeline in progress.
    std::lock_guard guard(shadowMutex);
    if (moving.bits.buffer) destroyBlock(spotPass[0].device, moving.bits);
    moving = {};
    for (auto* passes : {sunPass, cutoutPass, spotPass, spotCutoutPass})
        for (int i = 0; i < 2; ++i) release(passes[i]);
    lists = {};
    if (textures.device) {
        vkDestroyDescriptorPool(textures.device, textures.pool, nullptr);
        vkDestroyDescriptorSetLayout(textures.device, textures.layout, nullptr);
        textures = {};
    }
}
} // namespace sotr
