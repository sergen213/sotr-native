#include "light.hpp"
#include "memory.hpp"
#include "menu.hpp"
#include "probe_light.hpp"
#include "profile.hpp"
#include "sync.hpp"
#include "world.hpp"
#include "world_bounds.comp.h"
#include "world_gather.comp.h"
#include "world_keep.comp.h"
#include "light_trace.comp.h"
#include "light_mirror.comp.h"
#include "light_history.comp.h"
#include "light_history_mirror.comp.h"
#include "light_blur.comp.h"
#include "light_blur_mirror.comp.h"
#include "light_resolve.comp.h"
#include "light_store.comp.h"
#include "world_bounds_flagged.comp.h"
#include "world_gather_flagged.comp.h"
#include "world_keep_flagged.comp.h"
#include "light_trace_flagged.comp.h"
#include "light_mirror_flagged.comp.h"
#include "light_history_flagged.comp.h"
#include "light_history_mirror_flagged.comp.h"
#include "light_blur_flagged.comp.h"
#include "light_blur_mirror_flagged.comp.h"
#include "light_resolve_flagged.comp.h"
#include "light_store_flagged.comp.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace sotr {
namespace {
enum Pass : unsigned { Bounds, Gather, Keep, Trace, Mirror, History, MirrorHistory, Blur, MirrorBlur, Resolve, Store, passCount };
constexpr uint32_t bindingCount = 28, blurSteps = 5, mirrorSteps = 4;
// Mirrored in light.glsl, world.glsl and light_cache.glsl.
constexpr VkDescriptorType bindings[bindingCount] = {
    VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR,
    VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
    VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
    VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
    VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
    VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
    VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
    VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE};
static_assert(bounceBinding == 24 && leavingBinding == 25 && mirrorBinding == 27);
constexpr uint32_t traceMatt = 1, traceMirror = 2, traceTurns = 4;
struct FrameData {
    int32_t size[2], half[2];
    uint32_t epoch, instances, serial, history;
    float reach;
    uint32_t features, reserved[2];
};
static_assert(sizeof(FrameData) == 48);
constexpr VkDeviceSize cacheBytes = (1ull << 20) * 16, eyeStride = 5 * 16, eyeBytes = 256;

// One variant of the game's pass.
struct Variant {
    VkDescriptorSetLayout set{};
    std::vector<VkPushConstantRange> ranges;
    std::vector<uint32_t> code;
    VkPipelineLayout layout{};
    VkPipeline passes[passCount]{}, apply{};
    std::atomic<bool> known{}, ready{}, failed{};
};
Variant variants[2];
struct Light {
    VkDevice device{};
    VkDescriptorSetLayout set{};
    FrameArena arena;
    Block lasting, work; // The cache and the last camera; everything that follows the picture's size.
    Picture bounce, leaving, mirror;
    VkExtent2D size{};
    uint32_t serial{}, history{}, lastEpoch{}, half{}, features{};
    bool fresh{}, broken{};
};
Light light;
std::mutex keeping;
std::jthread compiler;
std::atomic<bool> compiling{};

VkExtent2D halfOf(VkExtent2D size) { return {(size.width + 1) / 2, (size.height + 1) / 2}; }
// Offsets of the parts of the work block.
struct Parts {
    VkDeviceSize pixels, guide, past, lit, signals, blurred, history[2], mirrored, mirrorHistory[2], total;
    explicit Parts(VkExtent2D size) {
        const auto half = halfOf(size);
        pixels = VkDeviceSize(half.width) * half.height;
        VkDeviceSize at = 0;
        const auto next = [&](VkDeviceSize bytes) { return std::exchange(at, (at + pixels * bytes + 255) & ~255ull); };
        guide = next(8);
        past = next(8);
        lit = next(4);
        signals = next(16);
        blurred = next(16);
        for (auto& part : history) part = next(16);
        mirrored = next(16);
        for (auto& part : mirrorHistory) part = next(16);
        total = at;
    }
};

VkResult compile(VkPipelineLayout layout, const uint32_t* code, size_t bytes, VkPipeline& out) {
    VkShaderModuleCreateInfo module{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    module.codeSize = bytes;
    module.pCode = code;
    VkComputePipelineCreateInfo info{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    info.layout = layout;
    info.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    info.stage.pName = "main";
    auto status = vkCreateShaderModule(light.device, &module, nullptr, &info.stage.module);
    if (status != VK_SUCCESS) return status;
    status = vkCreateComputePipelines(light.device, VK_NULL_HANDLE, 1, &info, nullptr, &out);
    vkDestroyShaderModule(light.device, info.stage.module, nullptr);
    return status;
}
VkResult compile(Variant& v, bool flagged) {
    const VkDescriptorSetLayout sets[]{v.set, light.set};
    VkPipelineLayoutCreateInfo info{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    info.setLayoutCount = 2;
    info.pSetLayouts = sets;
    // The same ranges as the game's layout keep its descriptor set valid for ours.
    info.pushConstantRangeCount = uint32_t(v.ranges.size());
    info.pPushConstantRanges = v.ranges.data();
    auto status = vkCreatePipelineLayout(light.device, &info, nullptr, &v.layout);
    const auto add = [&](const auto& plain, const auto& other, VkPipeline& out) {
        if (status == VK_SUCCESS) status = flagged ? compile(v.layout, other, sizeof(other), out) : compile(v.layout, plain, sizeof(plain), out);
    };
    add(world_bounds, world_bounds_flagged, v.passes[Bounds]);
    add(world_gather, world_gather_flagged, v.passes[Gather]);
    add(world_keep, world_keep_flagged, v.passes[Keep]);
    add(light_trace, light_trace_flagged, v.passes[Trace]);
    add(light_mirror, light_mirror_flagged, v.passes[Mirror]);
    add(light_history, light_history_flagged, v.passes[History]);
    add(light_history_mirror, light_history_mirror_flagged, v.passes[MirrorHistory]);
    add(light_blur, light_blur_flagged, v.passes[Blur]);
    add(light_blur_mirror, light_blur_mirror_flagged, v.passes[MirrorBlur]);
    add(light_resolve, light_resolve_flagged, v.passes[Resolve]);
    add(light_store, light_store_flagged, v.passes[Store]);
    return status == VK_SUCCESS ? compile(v.layout, v.code.data(), v.code.size() * sizeof(uint32_t), v.apply) : status;
}
bool open(const Device& d) {
    if (light.device) return !light.broken;
    light.device = d.device;
    VkDescriptorSetLayoutBinding slots[bindingCount]{};
    for (uint32_t i = 0; i < bindingCount; ++i) slots[i] = {i, bindings[i], 1, VK_SHADER_STAGE_COMPUTE_BIT};
    VkDescriptorSetLayoutCreateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    info.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
    info.bindingCount = bindingCount;
    info.pBindings = slots;
    light.broken = vkCreateDescriptorSetLayout(d.device, &info, nullptr, &light.set) != VK_SUCCESS || !openWorld(d) ||
                   !light.arena.open(d, 4096, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT) ||
                   !createBlock(d, cacheBytes + eyeBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, light.lasting);
    light.fresh = true;
    return !light.broken;
}
// Follows the resolution of the game's picture. The old memory stays until its last frame is done.
bool resize(const Device& d, VkExtent2D size) {
    if (light.size.width == size.width && light.size.height == size.height) return light.work.buffer != VK_NULL_HANDLE;
    retire(d, light.work);
    retire(d, light.bounce);
    retire(d, light.leaving);
    retire(d, light.mirror);
    light.size = size;
    light.history = 0;
    const Parts parts(size);
    const bool made = createBlock(d, parts.total, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, light.work) &&
                      createPicture(d, size, VK_FORMAT_R16G16B16A16_SFLOAT, light.bounce) &&
                      createPicture(d, size, VK_FORMAT_R16G16B16A16_SFLOAT, light.mirror) &&
                      createPicture(d, size, VK_FORMAT_B10G11R11_UFLOAT_PACK32, light.leaving);
    std::fprintf(stderr, "[SOTR] Traced light: %ux%u, %.0f MiB%s\n", size.width, size.height,
                 double(parts.total + VkDeviceSize(size.width) * size.height * 20) / (1 << 20), made ? "" : " not available");
    if (!made) retire(d, light.work);
    light.fresh = true;
    return made;
}
} // namespace

void keepApplyPass(uint64_t shader, VkDescriptorSetLayout set, std::span<const VkPushConstantRange> ranges, std::span<const uint32_t> code) {
    std::lock_guard lock(keeping);
    auto& v = variants[shader == flaggedApplyPass];
    if (v.known) return;
    v.code = traceIndirectLight(code, shader);
    if (v.code.empty()) return;
    v.set = set;
    v.ranges.assign(ranges.begin(), ranges.end());
    v.known = true;
}
void prepareLight(const Device& d) {
    const auto waits = [](const Variant& v) { return v.known && !v.ready && !v.failed; };
    if ((!waits(variants[0]) && !waits(variants[1])) || compiling.exchange(true)) return;
    compiler = std::jthread([=](std::stop_token stop) {
        const auto start = std::chrono::steady_clock::now();
        const bool opened = open(d);
        for (int flagged = 0; flagged < 2; ++flagged) {
            auto& v = variants[flagged];
            if (stop.stop_requested()) return;
            if (!waits(v)) continue;
            const auto status = opened ? compile(v, flagged) : VK_ERROR_OUT_OF_DEVICE_MEMORY;
            if (status != VK_SUCCESS) std::fprintf(stderr, "[SOTR] Traced light failed (%d); the game's light probes stay\n", status);
            (status == VK_SUCCESS ? v.ready : v.failed).store(true, std::memory_order_release);
        }
        std::fprintf(stderr, "[SOTR] Traced light prepared in %.0f ms\n",
                     std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
        compiling = false;
    });
}

bool applyTracedLight(const Device& d, VkCommandBuffer cb, const ApplyFrame& frame) {
    auto& v = variants[frame.shader == flaggedApplyPass];
    if (!v.ready.load(std::memory_order_acquire) || !frame.motion || light.device != d.device) return false;
    uint32_t features = (selected(IndirectLight) ? traceMatt : 0) | (selected(Reflections) ? traceMirror : 0);
    if (!features) return false;
    const auto quality = lightQuality();
    if (quality < 3) features |= traceTurns;
    if (!light.arena.next() || !resize(d, frame.size)) return false;
    WorldFrame world;
    if (!beginWorld(d, cb, world)) return false;
    const auto half = halfOf(frame.size);
    const Parts parts(frame.size);
    // One frame without us breaks the chain of motion vectors.
    if (world.epoch - light.lastEpoch > 2) light.history = 0;
    if (features != light.features) light.history = 0;
    light.features = features;
    light.lastEpoch = world.epoch;
    ++light.serial;
    light.half ^= 1;
    FrameData data{{int(frame.size.width), int(frame.size.height)}, {int(half.width), int(half.height)},
                   world.epoch, world.built, light.serial, light.history, quality == 1 ? 1200.f : 3000.f, features, {}};
    const auto params = light.arena.take(sizeof(data));
    FrameArena::Slice steps[blurSteps];
    for (auto& step : steps) step = light.arena.take(sizeof(int32_t));
    if (!params.data || !steps[blurSteps - 1].data) return false;
    std::memcpy(params.data, &data, sizeof(data));
    for (uint32_t i = 0; i < blurSteps; ++i) {
        const int32_t spread = 1 << i;
        std::memcpy(steps[i].data, &spread, sizeof(spread));
    }
    ++light.history;

    if (light.fresh) {
        const VkImageMemoryBarrier2 images[]{
            imageBarrier(light.bounce.image.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, untouched, computeRead | computeWrite),
            imageBarrier(light.leaving.image.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, untouched, computeRead | computeWrite),
            imageBarrier(light.mirror.image.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, untouched, computeRead | computeWrite)};
        barrier(cb, {}, images);
        barrier(cb, computeWrite, transferWrite);
        vkCmdFillBuffer(cb, light.lasting.buffer, 0, VK_WHOLE_SIZE, 0);
        barrier(cb, transferWrite, computeRead | computeWrite);
        light.fresh = false;
    }
    // Buffers of the last frame.
    barrier(cb, computeWrite, computeRead | computeWrite);
    // The next frame looks up where things were in this one. The game's constants can be gone by then.
    const VkBufferCopy camera[]{{frame.camera.offset + 79 * 16, cacheBytes + (light.serial & 1) * eyeStride, 4 * 16},
                                {frame.camera.offset + 17 * 16, cacheBytes + (light.serial & 1) * eyeStride + 4 * 16, 16}};
    barrier(cb, computeRead, transferWrite);
    vkCmdCopyBuffer(cb, frame.camera.buffer, light.lasting.buffer, 2, camera);
    barrier(cb, transferWrite, computeRead);

    const auto part = [&](VkDeviceSize at, VkDeviceSize bytes) { return VkDescriptorBufferInfo{light.work.buffer, at, parts.pixels * bytes}; };
    const VkDescriptorBufferInfo arena{light.arena.buffer(), params.offset, sizeof(data)};
    VkDescriptorBufferInfo buffers[bindingCount]{};
    buffers[0] = arena;
    buffers[2] = world.notes;
    buffers[3] = world.meshes;
    buffers[4] = world.keys[0];
    buffers[5] = world.places[0];
    buffers[6] = world.keys[1];
    buffers[7] = world.places[1];
    buffers[8] = world.instances;
    buffers[9] = world.counters;
    buffers[10] = world.jobs;
    buffers[11] = part(parts.signals, 16);
    buffers[12] = part(parts.blurred, 16);
    buffers[13] = part(parts.history[light.half], 16);
    buffers[14] = part(parts.history[light.half ^ 1], 16);
    buffers[15] = part(parts.guide, 8);
    buffers[16] = part(parts.past, 8);
    buffers[17] = part(parts.lit, 4);
    buffers[18] = {light.lasting.buffer, 0, cacheBytes};
    buffers[19] = {light.lasting.buffer, cacheBytes, eyeBytes};
    buffers[21] = {light.arena.buffer(), steps[0].offset, sizeof(int32_t)};
    VkDescriptorImageInfo images[bindingCount]{};
    images[20] = {VK_NULL_HANDLE, frame.motion, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    images[22] = images[24] = {VK_NULL_HANDLE, light.bounce.image.view, VK_IMAGE_LAYOUT_GENERAL};
    images[23] = images[25] = {VK_NULL_HANDLE, light.leaving.image.view, VK_IMAGE_LAYOUT_GENERAL};
    images[26] = images[27] = {VK_NULL_HANDLE, light.mirror.image.view, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSetAccelerationStructureKHR scene{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
    scene.accelerationStructureCount = 1;
    scene.pAccelerationStructures = &world.scene;
    VkWriteDescriptorSet writes[bindingCount]{};
    for (uint32_t i = 0; i < bindingCount; ++i) {
        writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, {}, i, 0, 1, bindings[i], &images[i], &buffers[i], nullptr};
        if (bindings[i] == VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR) writes[i].pNext = &scene;
    }
    vkCmdPushDescriptorSetKHR(cb, VK_PIPELINE_BIND_POINT_COMPUTE, v.layout, 1, bindingCount, writes);
    const auto run = [&](Pass pass, uint32_t x, uint32_t y, const char* name) {
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, v.passes[pass]);
        vkCmdDispatch(cb, x, y, 1);
        if (profileLevel()) profileEffect(cb, name);
    };
    const auto settle = [&] { barrier(cb, computeWrite, computeRead | computeWrite); };
    if (world.jobGroups) run(Bounds, world.jobGroups, 1, "companion: level bounds");
    run(Gather, maxNotes / 32, 1, "companion: level gather");
    settle();
    run(Keep, maxPlaces / 64, 1, "companion: level keep");
    finishWorld(cb, world);

    const uint32_t x = (half.width + 7) / 8, y = (half.height + 7) / 8, rays = features & traceTurns ? (half.width + 15) / 16 : x;
    // Bind consecutive storage buffers.
    const auto bind = [&](uint32_t first, std::initializer_list<VkDescriptorBufferInfo> list) {
        const VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, {}, first, 0, uint32_t(list.size()),
                                         VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, list.begin(), nullptr};
        vkCmdPushDescriptorSetKHR(cb, VK_PIPELINE_BIND_POINT_COMPUTE, v.layout, 1, 1, &write);
    };
    // Each step reads what the last one wrote. Returns the buffer with the result.
    const auto blur = [&](Pass pass, uint32_t count, VkDescriptorBufferInfo from, VkDescriptorBufferInfo to, const char* name) {
        for (uint32_t i = 0; i < count; ++i) {
            settle();
            bind(11, {from, to});
            bind(21, {{light.arena.buffer(), steps[i].offset, sizeof(int32_t)}});
            run(pass, x, y, name);
            std::swap(from, to);
        }
        return from;
    };
    auto matt = buffers[11], mirrored = part(parts.mirrored, 16), spare = buffers[12];
    run(Trace, rays, y, "companion: indirect light rays");
    if (features & traceMatt) {
        settle();
        run(History, x, y, "companion: indirect light history");
        const auto result = blur(Blur, blurSteps, matt, spare, "companion: indirect light blur");
        if (result.offset == spare.offset) std::swap(matt, spare);
    }
    if (features & traceMirror) {
        settle();
        bind(11, {mirrored});
        bind(13, {part(parts.mirrorHistory[light.half], 16), part(parts.mirrorHistory[light.half ^ 1], 16)});
        run(Mirror, rays, y, "companion: reflection rays");
        settle();
        run(MirrorHistory, x, y, "companion: reflection history");
        static_assert(mirrorSteps % 2 == 0);
        blur(MirrorBlur, mirrorSteps, mirrored, spare, "companion: reflection blur");
    }
    settle();
    bind(11, {matt, mirrored});
    run(Resolve, (frame.size.width + 7) / 8, (frame.size.height + 7) / 8, "companion: indirect light resolve");
    settle();
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, v.apply);
    vkCmdDispatch(cb, frame.groupsX, frame.groupsY, 1);
    if (profileLevel()) profileEffect(cb, "game: apply indirect light, changed");
    settle();
    run(Store, x, y, "companion: indirect light store");
    return true;
}

void destroyLight() {
    compiler = {};
    compiling = false;
    destroyWorld();
    if (!light.device) return;
    for (auto& v : variants) {
        for (auto& pass : v.passes) vkDestroyPipeline(light.device, std::exchange(pass, {}), nullptr);
        vkDestroyPipeline(light.device, std::exchange(v.apply, {}), nullptr);
        vkDestroyPipelineLayout(light.device, std::exchange(v.layout, {}), nullptr);
        v.known = v.ready = v.failed = false;
    }
    vkDestroyDescriptorSetLayout(light.device, light.set, nullptr);
    light.arena.close();
    if (light.lasting.buffer) destroyBlock(light.device, light.lasting);
    if (light.work.buffer) destroyBlock(light.device, light.work);
    destroyPicture(light.device, light.bounce);
    destroyPicture(light.device, light.leaving);
    destroyPicture(light.device, light.mirror);
    light = {};
}
} // namespace sotr
