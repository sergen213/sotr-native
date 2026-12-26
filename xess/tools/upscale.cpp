// Judges an upscaler without the game and without a window: renders a moving scene at low resolution,
// upscales it, and compares the result with the same frame rendered large with 64 samples per pixel.
//
// What an upscaler gets is what the layer gives to FSR after prepare.comp:
//   colour  B10G11R11 float, linear and not limited to 1. One sample per pixel, aliased.
//   jitter  In input pixels within -0.5..0.5. It moves the picture right and down: what belongs at p
//           is found at p + jitter. Equals projection[2][0] += 2*x/width, [2][1] -= 2*y/height of Intel's
//           and AMD's guides.
//   depth   R32 float, 0 at the near plane and 1 at infinity, not reversed.
//   motion  R16G16 float, from where a point is now to where it was in the previous frame, in units of the
//           image: x to the right, y down, 1 for the whole width or height. Without the jitter, for the
//           sample that the pixel shows, not dilated. Times the input size it is in pixels, which XeSS wants.
#include "../super_resolution.hpp"
#include "../../sync.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

using namespace sotr;
namespace {
#include "scene.h"
#include "reference.h"
#include "bilinear.h"
#include "temporal.h"
#include "display.h"

#define NEED(x) do { if (!(x)) { std::fprintf(stderr, "skipped: %s\n", #x); std::exit(77); } } while (0)
void check(VkResult result, const char* what) {
    if (result == VK_SUCCESS) return;
    std::fprintf(stderr, "%s failed (%d)\n", what, result);
    std::exit(1);
}

struct Options {
    VkExtent2D output{1920, 1080}, input{};
    float scale = 2, speed = 1, brightness = 1;
    int frames = 96;
    VkFormat from = VK_FORMAT_B10G11R11_UFLOAT_PACK32, to = from; // Colour, before and after.
    bool sizes = false; // Only show what the settings want.
    bool queues = false, wait = false;
    std::string upscaler = "temporal", save, dll;
    float flip[4]{1, 1, 1, 1}; // Jitter x and y, motion x and y.
};

struct Buffer {
    VkBuffer buffer{};
    uint32_t* data{};
};

// With --queues: which calls the DLL makes that the layer has to share with the game and its presenter.
const char* phase = "creation";
const auto firstThread = std::this_thread::get_id();
template <auto* function> struct Watched;
template <class R, class... A, R (VKAPI_PTR** function)(A...)> struct Watched<function> {
    static inline const char* name;
    static R VKAPI_PTR call(A... args) {
        std::printf("%s during %s, on %s\n", name, phase, std::this_thread::get_id() == firstThread ? "the caller's thread" : "a thread of its own");
        return (*function)(args...);
    }
};
PFN_vkVoidFunction VKAPI_PTR watchQueues(VkDevice device, const char* name) {
#define WATCH(function) if (!std::strcmp(name, #function)) return Watched<&function>::name = #function, reinterpret_cast<PFN_vkVoidFunction>(&Watched<&function>::call);
    WATCH(vkGetDeviceQueue) WATCH(vkGetDeviceQueue2) WATCH(vkQueueSubmit) WATCH(vkQueueSubmit2) WATCH(vkQueueSubmit2KHR)
    WATCH(vkQueueWaitIdle) WATCH(vkDeviceWaitIdle) WATCH(vkQueueBindSparse) WATCH(vkWaitForFences) WATCH(vkWaitSemaphores)
#undef WATCH
    return vkGetDeviceProcAddr(device, name);
}

void feature(const VkBaseInStructure* f) {
    const bool core = f->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    size_t count = 1;
    if (core) count = sizeof(VkPhysicalDeviceFeatures) / 4;
    if (f->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES) count = 12;
    if (f->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES) count = 47;
    if (f->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES) count = 15;
    std::printf(", features %d:", f->sType);
    const auto* bits = reinterpret_cast<const VkBool32*>(f + 1);
    for (size_t i = 0; i < count; ++i) if (bits[i]) std::printf(" #%zu", i);
}

// Everything lives until the process ends.
struct Gpu {
    Device layer{}; // As the layer would hand it over.
    VkInstance& instance = layer.instance;
    VkPhysicalDevice& physical = layer.physical;
    VkDevice& device = layer.device;
    VkQueue queue{};
    float tick{};
    Xess::Needs needs{};
    VkCommandPool pool{};
    struct Slot { // One frame that the GPU may still be working on.
        VkCommandBuffer cmd{};
        VkFence fence{};
        VkQueryPool queries{};
        bool busy{}, timed{};
    };
    std::array<Slot, 3> slots;
    uint32_t current{};
    VkCommandBuffer cmd{}; // Of the current slot.
    double milliseconds{};
    int timed{};
    VkSampler sampler{};
    VkPhysicalDeviceMemoryProperties memory{};

    explicit Gpu(const Options& options) {
        NEED(volkInitialize() == VK_SUCCESS);
        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.apiVersion = VK_API_VERSION_1_3;
        VkInstanceCreateInfo create{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        create.pApplicationInfo = &app;
        NEED(vkCreateInstance(&create, nullptr, &instance) == VK_SUCCESS);
        volkLoadInstance(instance);
        uint32_t count = 1;
        NEED(vkEnumeratePhysicalDevices(instance, &count, &physical) >= 0 && count);
        VkPhysicalDeviceProperties properties;
        vkGetPhysicalDeviceProperties(physical, &properties);
        NEED(properties.apiVersion >= VK_API_VERSION_1_3);
        VkQueueFamilyProperties family;
        vkGetPhysicalDeviceQueueFamilyProperties(physical, &(count = 1), &family);
        NEED(count && family.queueFlags & VK_QUEUE_COMPUTE_BIT);
        VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        vkGetPhysicalDeviceFeatures2(physical, &features);
        NEED(features.features.shaderStorageImageWriteWithoutFormat);
        for (auto format : {VK_FORMAT_B10G11R11_UFLOAT_PACK32, VK_FORMAT_R32_SFLOAT, VK_FORMAT_R16G16_SFLOAT}) {
            VkFormatProperties support;
            vkGetPhysicalDeviceFormatProperties(physical, format, &support);
            NEED(support.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT);
        }
        const float priority = 1;
        layer.instanceProc = vkGetInstanceProcAddr;
        layer.deviceProc = options.queues ? watchQueues : vkGetDeviceProcAddr;
        std::vector<const char*> extensions{VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME};
        if (!options.dll.empty()) {
            NEED(Xess::load(options.dll.c_str()));
            const int result = Xess::needs(layer, needs);
            std::printf("XeSS %s: %d, needs Vulkan %u.%u", Xess::version(), result, VK_API_VERSION_MAJOR(needs.apiVersion), VK_API_VERSION_MINOR(needs.apiVersion));
            for (auto* name : needs.instanceExtensions) std::printf(", instance %s", name);
            for (auto* name : needs.deviceExtensions) std::printf(", device %s", name), extensions.push_back(name);
            for (auto* f = static_cast<const VkBaseInStructure*>(needs.features); f; f = f->pNext) feature(f);
            std::puts("");
            NEED(result >= 0);
        }
        // Ours go into the DLL's structures where it has them: each may be there only once.
        VkPhysicalDeviceVulkan13Features own13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
        VkPhysicalDeviceFeatures2 own2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        auto* chain = static_cast<VkBaseOutStructure*>(const_cast<void*>(needs.features));
        const auto merged = [&](auto& own) {
            auto* f = chain;
            while (f && f->sType != own.sType) f = f->pNext;
            if (f) return reinterpret_cast<decltype(&own)>(f);
            own.pNext = chain;
            chain = reinterpret_cast<VkBaseOutStructure*>(&own);
            return &own;
        };
        merged(own13)->synchronization2 = true;
        merged(own2)->features.shaderStorageImageWriteWithoutFormat = true;
        VkDeviceQueueCreateInfo queues{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, 0, 1, &priority};
        VkDeviceCreateInfo config{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, chain, 0, 1, &queues, 0, nullptr, uint32_t(extensions.size()), extensions.data()};
        NEED(vkCreateDevice(physical, &config, nullptr, &device) == VK_SUCCESS);
        volkLoadDevice(device);
        pipelineBarrier2 = vkCmdPipelineBarrier2;
        tick = properties.limits.timestampPeriod / 1e6f;
        vkGetDeviceQueue(device, 0, 0, &queue);
        vkGetPhysicalDeviceMemoryProperties(physical, &memory);
        VkCommandPoolCreateInfo pools{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, 0};
        check(vkCreateCommandPool(device, &pools, nullptr, &pool), "vkCreateCommandPool");
        VkCommandBufferAllocateInfo one{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        VkQueryPoolCreateInfo times{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, nullptr, 0, VK_QUERY_TYPE_TIMESTAMP, 2};
        VkFenceCreateInfo fence{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        for (auto& slot : slots) {
            check(vkAllocateCommandBuffers(device, &one, &slot.cmd), "vkAllocateCommandBuffers");
            check(vkCreateFence(device, &fence, nullptr, &slot.fence), "vkCreateFence");
            check(vkCreateQueryPool(device, &times, nullptr, &slot.queries), "vkCreateQueryPool");
        }
        VkSamplerCreateInfo linear{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        linear.magFilter = linear.minFilter = VK_FILTER_LINEAR;
        linear.addressModeU = linear.addressModeV = linear.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        check(vkCreateSampler(device, &linear, nullptr, &sampler), "vkCreateSampler");
        std::printf("%s\n", properties.deviceName);
    }

    VkDeviceMemory allocate(const VkMemoryRequirements& needs, VkMemoryPropertyFlags wanted) {
        uint32_t type = 0;
        while (type < memory.memoryTypeCount &&
               !(needs.memoryTypeBits >> type & 1 && (memory.memoryTypes[type].propertyFlags & wanted) == wanted)) ++type;
        VkMemoryAllocateInfo info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, needs.size, type};
        VkDeviceMemory result{};
        check(type < memory.memoryTypeCount ? vkAllocateMemory(device, &info, nullptr, &result) : VK_ERROR_UNKNOWN, "vkAllocateMemory");
        return result;
    }
    Image image(VkExtent2D size, VkFormat format) {
        Image out;
        out.size = size, out.format = format;
        VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = format;
        info.extent = {size.width, size.height, 1};
        info.mipLevels = info.arrayLayers = 1;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        check(vkCreateImage(device, &info, nullptr, &out.image), "vkCreateImage");
        VkMemoryRequirements needs;
        vkGetImageMemoryRequirements(device, out.image, &needs);
        check(vkBindImageMemory(device, out.image, allocate(needs, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT), 0), "vkBindImageMemory");
        VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, nullptr, 0, out.image, VK_IMAGE_VIEW_TYPE_2D, format, {}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        check(vkCreateImageView(device, &view, nullptr, &out.view), "vkCreateImageView");
        return out;
    }
    Buffer buffer(VkDeviceSize size) {
        Buffer out;
        VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT};
        check(vkCreateBuffer(device, &info, nullptr, &out.buffer), "vkCreateBuffer");
        VkMemoryRequirements needs;
        vkGetBufferMemoryRequirements(device, out.buffer, &needs);
        const auto mapped = allocate(needs, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
        check(vkBindBufferMemory(device, out.buffer, mapped, 0), "vkBindBufferMemory");
        check(vkMapMemory(device, mapped, 0, size, 0, reinterpret_cast<void**>(&out.data)), "vkMapMemory");
        return out;
    }

    void wait(Slot& slot) {
        if (!slot.busy) return;
        check(vkWaitForFences(device, 1, &slot.fence, true, UINT64_MAX), "vkWaitForFences");
        check(vkResetFences(device, 1, &slot.fence), "vkResetFences");
        slot.busy = false;
        uint64_t times[2]{};
        if (!slot.timed || vkGetQueryPoolResults(device, slot.queries, 0, 2, sizeof(times), times, 8, VK_QUERY_RESULT_64_BIT)) return;
        milliseconds += double(times[1] - times[0]) * tick, ++timed;
    }
    void begin() {
        current = (current + 1) % slots.size();
        wait(slots[current]);
        slots[current].timed = false;
        cmd = slots[current].cmd;
        VkCommandBufferBeginInfo info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        check(vkBeginCommandBuffer(cmd, &info), "vkBeginCommandBuffer");
    }
    void finish(bool idle) {
        check(vkEndCommandBuffer(cmd), "vkEndCommandBuffer");
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &cmd;
        check(vkQueueSubmit(queue, 1, &submit, slots[current].fence), "vkQueueSubmit");
        slots[current].busy = true;
        if (idle) for (auto& slot : slots) wait(slot);
    }
    void stamp(uint32_t which) {
        if (!which) vkCmdResetQueryPool(cmd, slots[current].queries, 0, 2);
        vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, slots[current].queries, which);
    }
    // Compute only: everything written so far becomes visible to the next pass and to the CPU.
    void barrier() {
        VkMemoryBarrier2 all{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                             VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_HOST_BIT,
                             VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_HOST_READ_BIT};
        VkDependencyInfo info{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        info.memoryBarrierCount = 1;
        info.pMemoryBarriers = &all;
        vkCmdPipelineBarrier2(cmd, &info);
    }
    void transition(Image& image, VkImageLayout to) {
        VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, nullptr, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT, image.layout, to,
                                VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, image.image, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        VkDependencyInfo info{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        info.imageMemoryBarrierCount = 1;
        info.pImageMemoryBarriers = &b;
        vkCmdPipelineBarrier2(cmd, &info);
        image.layout = to;
    }
};

struct Pass {
    Gpu& gpu;
    std::vector<VkDescriptorType> types;
    VkDescriptorSetLayout set{};
    VkPipelineLayout layout{};
    VkPipeline pipeline{};

    template <size_t N>
    Pass(Gpu& g, const uint32_t (&code)[N], std::vector<VkDescriptorType> bindings, uint32_t constants) : gpu(g), types(std::move(bindings)) {
        std::vector<VkDescriptorSetLayoutBinding> list;
        for (auto type : types) list.push_back({uint32_t(list.size()), type, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
        VkDescriptorSetLayoutCreateInfo sets{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr,
                                             VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR, uint32_t(list.size()), list.data()};
        check(vkCreateDescriptorSetLayout(gpu.device, &sets, nullptr, &set), "vkCreateDescriptorSetLayout");
        VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, constants};
        VkPipelineLayoutCreateInfo layouts{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &set, 1, &range};
        check(vkCreatePipelineLayout(gpu.device, &layouts, nullptr, &layout), "vkCreatePipelineLayout");
        VkShaderModuleCreateInfo module{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, sizeof(code), code};
        VkComputePipelineCreateInfo info{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        info.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, {}, "main"};
        info.layout = layout;
        check(vkCreateShaderModule(gpu.device, &module, nullptr, &info.stage.module), "vkCreateShaderModule");
        check(vkCreateComputePipelines(gpu.device, {}, 1, &info, nullptr, &pipeline), "vkCreateComputePipelines");
        vkDestroyShaderModule(gpu.device, info.stage.module, nullptr);
    }
    // One image per binding, null for those that this shader does not have.
    template <class Push>
    void run(const Push& push, VkExtent2D size, std::initializer_list<const Image*> images, const Buffer* buffer = nullptr) {
        std::array<VkDescriptorImageInfo, 8> views{};
        std::vector<VkWriteDescriptorSet> writes;
        VkDescriptorBufferInfo whole{buffer ? buffer->buffer : VkBuffer{}, 0, VK_WHOLE_SIZE};
        uint32_t binding = 0;
        for (auto* image : images) {
            const auto type = types[binding];
            if (image) {
                views[binding] = {gpu.sampler, image->view, image->layout};
                writes.push_back({VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, {}, binding, 0, 1, type, &views[binding]});
            }
            ++binding;
        }
        if (buffer) writes.push_back({VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, {}, binding, 0, 1, types[binding], nullptr, &whole});
        vkCmdBindPipeline(gpu.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
        vkCmdPushDescriptorSetKHR(gpu.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, uint32_t(writes.size()), writes.data());
        vkCmdPushConstants(gpu.cmd, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
        vkCmdDispatch(gpu.cmd, (size.width + 7) / 8, (size.height + 7) / 8, 1);
        gpu.barrier();
    }
};

// As in the shaders.
struct ScenePush {
    float size[2], jitter[2], time, elapsed, detail, brightness, motionScale[2], aspect;
    int32_t samples;
};
struct ResolvePush {
    float size[2], jitter[2], brightness;
    uint32_t mode;
};

float halton(int index, int base) {
    float result = 0, part = 1;
    for (; index; index /= base) result += float(index % base) * (part /= float(base));
    return result;
}

struct Score {
    double psnr{}, ssim{}, milliseconds{};
};
// Both on the picture as a screen would show it, 8 bits per channel. SSIM on luma, in windows of 8x8.
Score compare(const uint32_t* a, const uint32_t* b, VkExtent2D size) {
    const auto channel = [](uint32_t p, int c) { return double(p >> 8 * c & 255); };
    const auto luma = [&](uint32_t p) { return 0.299 * channel(p, 0) + 0.587 * channel(p, 1) + 0.114 * channel(p, 2); };
    double error = 0, sum = 0;
    size_t windows = 0;
    for (size_t i = 0; i < size_t(size.width) * size.height; ++i)
        for (int c = 0; c < 3; ++c) error += std::pow(channel(a[i], c) - channel(b[i], c), 2);
    for (uint32_t y = 0; y + 8 <= size.height; y += 4)
        for (uint32_t x = 0; x + 8 <= size.width; x += 4, ++windows) {
            double ma = 0, mb = 0, aa = 0, bb = 0, ab = 0;
            for (uint32_t i = 0; i < 64; ++i) {
                const size_t at = size_t(y + i / 8) * size.width + x + i % 8;
                const double va = luma(a[at]), vb = luma(b[at]);
                ma += va / 64, mb += vb / 64, aa += va * va / 64, bb += vb * vb / 64, ab += va * vb / 64;
            }
            constexpr double c1 = 6.5025, c2 = 58.5225;
            sum += (2 * ma * mb + c1) * (2 * (ab - ma * mb) + c2) / ((ma * ma + mb * mb + c1) * (aa - ma * ma + bb - mb * mb + c2));
        }
    error /= 3.0 * size.width * size.height;
    return {10 * std::log10(255 * 255 / std::max(error, 1e-9)), sum / double(std::max<size_t>(windows, 1))};
}

void write(const std::string& path, const uint32_t* pixels, VkExtent2D size) {
    auto* f = std::fopen(path.c_str(), "wb");
    if (!f) return std::perror(path.c_str());
    std::fprintf(f, "P6\n%u %u\n255\n", size.width, size.height);
    std::vector<uint8_t> rgb;
    for (size_t i = 0; i < size_t(size.width) * size.height; ++i)
        for (int c = 0; c < 3; ++c) rgb.push_back(uint8_t(pixels[i] >> 8 * c));
    std::fwrite(rgb.data(), 1, rgb.size(), f);
    std::fclose(f);
}

Score run(Gpu& gpu, const Options& options) {
    constexpr auto texture = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, storage = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    const std::vector resolve{texture, texture, texture, texture, storage, storage, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER};
    static Pass scene{gpu, scene_spv, {storage, storage, storage}, sizeof(ScenePush)}, reference{gpu, reference_spv, {storage}, sizeof(ScenePush)},
        bilinear{gpu, bilinear_spv, resolve, sizeof(ResolvePush)}, temporal{gpu, temporal_spv, resolve, sizeof(ResolvePush)},
        display{gpu, display_spv, resolve, sizeof(ResolvePush)};

    const auto output = options.output;
    const VkExtent2D render = options.input.width ? options.input : VkExtent2D{uint32_t(std::lround(float(output.width) / options.scale)), uint32_t(std::lround(float(output.height) / options.scale))};
    auto color = gpu.image(render, options.from), depth = gpu.image(render, VK_FORMAT_R32_SFLOAT),
         motion = gpu.image(render, VK_FORMAT_R16G16_SFLOAT), upscaled = gpu.image(output, options.to),
         truth = gpu.image(output, VK_FORMAT_R16G16B16A16_SFLOAT);
    Image history[2]{gpu.image(output, VK_FORMAT_R16G16B16A16_SFLOAT), gpu.image(output, VK_FORMAT_R16G16B16A16_SFLOAT)};
    const VkDeviceSize bytes = VkDeviceSize(output.width) * output.height * 4;
    const Buffer result = gpu.buffer(bytes), expected = gpu.buffer(bytes);
    constexpr auto readable = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, general = VK_IMAGE_LAYOUT_GENERAL;
    Image* const inputs[]{&color, &depth, &motion};

    const bool xess = options.upscaler == "xess";
    Xess scaler;
    if (xess) {
        const auto start = std::chrono::steady_clock::now();
        const auto passed = [&] { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count(); };
        if (options.sizes) {
            const char* names[]{"Ultra Performance", "Performance", "Balanced", "Quality", "Ultra Quality", "Ultra Quality Plus", "Native AA"};
            scaler.open(gpu.layer);
            for (int i = 0; i < 7; ++i) {
                Xess::Sizes s;
                const int result = scaler.sizes(output, Xess::Quality(100 + i), s);
                std::printf("%-20s %ux%u, from %ux%u to %ux%u (%d)\n", names[i], s.best.width, s.best.height, s.smallest.width, s.smallest.height,
                            s.largest.width, s.largest.height, result);
            }
            return {};
        }
        phase = "create()";
        int result = scaler.create(gpu.layer, render, output);
        phase = "ready()";
        const auto created = passed();
        double asked = 0;
        while (result >= 0 && (asked = passed(), !(result = scaler.ready())) && passed() < 10000) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        std::printf("XeSS %ux%u -> %ux%u: %d, created in %.1f ms, ready after %.1f ms, the last %.1f of them in ready()\n", render.width, render.height, output.width, output.height, result, created, passed(), passed() - asked);
        if (result <= 0) return {};
    }
    gpu.milliseconds = gpu.timed = 0;
    double recording = 0;

    // Intel asks for at least this many different offsets.
    const int sequence = std::max(8, int(std::ceil(8.0f * output.height / render.height * output.height / render.height)));
    const float aspect = float(output.width) / float(output.height);
    Score total;
    int scored = 0;
    for (int frame = 0; frame < options.frames; ++frame) {
        const float jitter[2]{halton(frame % sequence + 1, 2) - 0.5f, halton(frame % sequence + 1, 3) - 0.5f};
        const float elapsed = options.speed / 60, time = float(frame) * elapsed;
        const ScenePush view{{float(render.width), float(render.height)}, {jitter[0], jitter[1]}, time, elapsed, float(output.height), options.brightness,
                             {options.flip[2], options.flip[3]}, aspect, 1};
        const ResolvePush up{{float(output.width), float(output.height)}, {jitter[0] * options.flip[0], jitter[1] * options.flip[1]}, options.brightness,
                             frame == 0 ? 1u : elapsed == 0 ? 2u : 0u};
        gpu.begin();
        if (!frame) for (auto* image : {&upscaled, &truth, &history[0], &history[1]}) gpu.transition(*image, general);
        for (auto* image : inputs) gpu.transition(*image, general);
        scene.run(view, render, {&color, &depth, &motion});
        gpu.transition(color, readable); // The others stay as they are, like those of prepare.comp.

        gpu.stamp(0);
        if (xess) {
            TemporalFrame info{};
            info.camera.jitterX = up.jitter[0];
            info.camera.jitterY = up.jitter[1];
            // The game records on whichever thread is free.
            int result = 0;
            phase = "dispatch()";
            const auto record = [&] {
                const auto start = std::chrono::steady_clock::now();
                result = scaler.dispatch(gpu.cmd, info, color, depth, motion, upscaled, frame == 0);
                recording += std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count();
            };
            if (frame & 1) std::thread(record).join();
            else record();
            if (result) std::printf("frame %d: %d\n", frame, result);
            gpu.barrier();
        } else if (options.upscaler == "bilinear") {
            bilinear.run(up, output, {&color, nullptr, nullptr, nullptr, &upscaled});
        } else {
            temporal.run(up, output, {&color, &depth, &motion, &history[~frame & 1], &upscaled, &history[frame & 1]});
        }

        gpu.stamp(1);
        gpu.slots[gpu.current].timed = frame >= options.frames / 2;

        // Late frames only, when the past is complete.
        const bool last = frame == options.frames - 1;
        const bool judge = last || (frame >= options.frames / 2 && (frame - options.frames / 2) % 8 == 0);
        const ResolvePush show{{float(output.width), float(output.height)}, {}, options.brightness, 0};
        if (judge) {
            const ScenePush large{{float(output.width), float(output.height)}, {}, time, elapsed, float(output.height), options.brightness, {}, aspect, 8};
            reference.run(large, output, {&truth});
            display.run(show, output, {&upscaled, nullptr, nullptr, nullptr, nullptr, nullptr}, &result);
            display.run(show, output, {&truth, nullptr, nullptr, nullptr, nullptr, nullptr}, &expected);
        }
        gpu.finish(judge || options.wait);
        if (!judge) continue;
        const auto score = compare(result.data, expected.data, output);
        total.psnr += score.psnr, total.ssim += score.ssim, ++scored;
        if (!last || options.save.empty()) continue;
        write(options.save + "/" + options.upscaler + ".ppm", result.data, output);
        write(options.save + "/reference.ppm", expected.data, output);
        const char* names[]{"input", "depth", "motion"};
        for (uint32_t i = 0; i < 3; ++i) {
            gpu.begin();
            const ResolvePush small{{float(render.width), float(render.height)}, {}, options.brightness, i};
            display.run(small, render, {inputs[i], nullptr, nullptr, nullptr, nullptr, nullptr}, &result);
            gpu.finish(true);
            write(options.save + "/" + names[i] + ".ppm", result.data, render);
        }
    }
    phase = "destruction";
    if (xess) std::printf("recording took %.0f us of CPU time per frame\n", recording / options.frames);
    return {total.psnr / scored, total.ssim / scored, gpu.milliseconds / gpu.timed};
}

int usage() {
    std::puts("xess_upscale [--output 1920x1080] [--scale 2] [--frames 96] [--speed 1, 0 stands still]\n"
              "             [--upscaler bilinear|temporal|xess] [--dll folder of libxess.dll] [--input 1130x636 instead of --scale]\n"
              "             [--brightness 1] [--flip jx|jy|mx|my]... [--from and --to r11g11b10|rgba8|rgba16]\n"
              "             [--save folder for .ppm pictures] [--queues shows XeSS's queue calls]\n"
              "             [--wait for the GPU after every frame instead of having three in flight]\n"
              "xess_upscale --sizes [--output 1920x1080]   the input size of every XeSS setting\n"
              "xess_upscale --check [--upscaler xess]   proves on a small picture that colour, jitter, depth and motion fit together");
    return 2;
}
} // namespace

int main(int argc, char** argv) {
    Options options;
    bool checking = false;
    for (int i = 1; i < argc; ++i) {
        const std::string name = argv[i];
        if (name == "--check") { checking = true; continue; }
        if (name == "--wait") { options.wait = true; continue; }
        if (name == "--queues") { options.queues = true; continue; }
        if (name == "--sizes") { options.sizes = true; options.upscaler = "xess"; continue; }
        if (++i == argc) return usage();
        const char* value = argv[i];
        if (name == "--output") { if (std::sscanf(value, "%ux%u", &options.output.width, &options.output.height) != 2) return usage(); }
        else if (name == "--input") { if (std::sscanf(value, "%ux%u", &options.input.width, &options.input.height) != 2) return usage(); }
        else if (name == "--scale") options.scale = float(std::atof(value));
        else if (name == "--from" || name == "--to") {
            const char* names[]{"r11g11b10", "rgba8", "rgba16"};
            constexpr VkFormat formats[]{VK_FORMAT_B10G11R11_UFLOAT_PACK32, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R16G16B16A16_SFLOAT};
            const auto found = std::find(names, names + 3, std::string(value)) - names;
            if (found == 3) return usage();
            (name == "--from" ? options.from : options.to) = formats[found];
        } else if (name == "--brightness") options.brightness = float(std::atof(value));
        else if (name == "--frames") options.frames = std::atoi(value);
        else if (name == "--speed") options.speed = float(std::atof(value));
        else if (name == "--dll") options.dll = value;
        else if (name == "--upscaler") options.upscaler = value;
        else if (name == "--save") options.save = value;
        else if (name == "--flip") {
            const char* axes[]{"jx", "jy", "mx", "my"};
            const auto axis = std::find(axes, axes + 4, std::string(value)) - axes;
            if (axis == 4) return usage();
            options.flip[axis] = -1;
        } else return usage();
    }
    if (options.scale < 1 || options.frames < 1 || !options.output.width || !options.output.height ||
        (options.upscaler != "bilinear" && options.upscaler != "temporal" && options.upscaler != "xess")) return usage();
    if (options.upscaler == "xess" && options.dll.empty()) options.dll = XESS_DLLS;
    if (!options.save.empty()) std::filesystem::create_directories(options.save);

    Gpu gpu(options);
    const auto show = [&](const char* name, const Options& o) {
        const auto score = run(gpu, o);
        std::printf("%-24s PSNR %6.2f dB  SSIM %.4f  GPU %.2f ms\n", name, score.psnr, score.ssim, score.milliseconds);
        return score.psnr;
    };
    if (!checking) return show(options.upscaler.c_str(), options) <= 0 && !options.sizes;

    // Standing still shows whether the jitter is right, moving whether the motion is.
    options.output = {640, 360};
    options.frames = 64;
    const auto judged = options.upscaler;
    bool good = true;
    for (const bool moving : {false, true}) {
        options.speed = moving;
        options.upscaler = "bilinear";
        const auto plain = show(moving ? "moving, bilinear" : "still, bilinear", options);
        options.upscaler = judged;
        const auto right = show((std::string(moving ? "moving, " : "still, ") + judged).c_str(), options);
        good &= right > plain + (moving ? 0.2 : 4);
        for (int axis = moving ? 2 : 0; axis < (moving ? 4 : 2); ++axis) {
            const char* names[]{"still, wrong jitter x", "still, wrong jitter y", "moving, wrong motion x", "moving, wrong motion y"};
            auto wrong = options;
            wrong.flip[axis] = -1;
            good &= show(names[axis], wrong) < right - (moving ? 1 : 3);
        }
    }
    return !good;
}
