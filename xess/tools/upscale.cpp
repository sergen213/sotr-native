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
#include <map>
#include <mutex>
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
    float scale = 2, brightness = 1;
    bool camera = true, objects = true; // What moves.
    int frames = 96;
    int cut = 0; // From this frame on another view.
    bool reset = true; // Tell the upscaler about it.
    bool judge = true; // Compare with the reference. Without, only the GPU time counts.
    VkFormat from = VK_FORMAT_B10G11R11_UFLOAT_PACK32, to = from; // Colour, before and after.
    bool queues = false, wait = false;
    std::string upscaler = "temporal", save, dll;
    float flip[4]{1, 1, 1, 1}; // Jitter x and y, motion x and y.
};

constexpr const char* settingNames[]{"Ultra Performance", "Performance", "Balanced", "Quality", "Ultra Quality", "Ultra Quality Plus", "Native AA"};

struct Buffer {
    VkBuffer buffer{};
    uint32_t* data{};
};

// What the DLL does with the device, seen from the functions that it gets from us.
bool showQueues = false;
const char* phase = "creation";
std::thread::id caller; // Of the call into the DLL.
template <auto* function> struct Watched;
template <class R, class... A, R (VKAPI_PTR** function)(A...)> struct Watched<function> {
    static inline const char* name;
    static R VKAPI_PTR call(A... args) {
        if (showQueues) std::printf("%s during %s, on %s\n", name, phase, std::this_thread::get_id() == caller ? "the caller's thread" : "a thread of its own");
        return (*function)(args...);
    }
};
struct Memory {
    std::mutex lock;
    std::map<VkDeviceMemory, VkDeviceSize> blocks;
    VkDeviceSize bytes() {
        std::lock_guard guard(lock);
        VkDeviceSize sum = 0;
        for (auto& block : blocks) sum += block.second;
        return sum;
    }
} allocated;
VkResult VKAPI_PTR countAllocation(VkDevice device, const VkMemoryAllocateInfo* info, const VkAllocationCallbacks* callbacks, VkDeviceMemory* out) {
    const auto result = vkAllocateMemory(device, info, callbacks, out);
    std::lock_guard guard(allocated.lock);
    if (result == VK_SUCCESS) allocated.blocks[*out] = info->allocationSize;
    return result;
}
void VKAPI_PTR countFree(VkDevice device, VkDeviceMemory memory, const VkAllocationCallbacks* callbacks) {
    {
        std::lock_guard guard(allocated.lock);
        allocated.blocks.erase(memory);
    }
    vkFreeMemory(device, memory, callbacks);
}
PFN_vkVoidFunction VKAPI_PTR watch(VkDevice device, const char* name) {
#define WATCH(function) if (!std::strcmp(name, #function)) return Watched<&function>::name = #function, reinterpret_cast<PFN_vkVoidFunction>(&Watched<&function>::call);
    WATCH(vkGetDeviceQueue) WATCH(vkGetDeviceQueue2) WATCH(vkQueueSubmit) WATCH(vkQueueSubmit2) WATCH(vkQueueSubmit2KHR)
    WATCH(vkQueueWaitIdle) WATCH(vkDeviceWaitIdle) WATCH(vkQueueBindSparse) WATCH(vkWaitForFences) WATCH(vkWaitSemaphores)
#undef WATCH
    if (!std::strcmp(name, "vkAllocateMemory")) return reinterpret_cast<PFN_vkVoidFunction>(countAllocation);
    if (!std::strcmp(name, "vkFreeMemory")) return reinterpret_cast<PFN_vkVoidFunction>(countFree);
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

// Images and buffers live for one run(), the rest until the process ends.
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
    std::vector<double> milliseconds; // Of the timed frames.
    VkSampler sampler{};
    VkPhysicalDeviceMemoryProperties memory{};
    std::vector<VkImage> images; // What release() destroys, with the next three.
    std::vector<VkImageView> views;
    std::vector<VkBuffer> buffers;
    std::vector<VkDeviceMemory> memories;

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
        layer.deviceProc = watch;
        showQueues = options.queues;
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
        memories.push_back(result);
        return result;
    }
    void release() {
        for (auto view : views) vkDestroyImageView(device, view, nullptr);
        for (auto image : images) vkDestroyImage(device, image, nullptr);
        for (auto buffer : buffers) vkDestroyBuffer(device, buffer, nullptr);
        for (auto block : memories) vkFreeMemory(device, block, nullptr);
        views.clear(), images.clear(), buffers.clear(), memories.clear();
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
        images.push_back(out.image), views.push_back(out.view);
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
        buffers.push_back(out.buffer);
        return out;
    }

    void wait(Slot& slot) {
        if (!slot.busy) return;
        check(vkWaitForFences(device, 1, &slot.fence, true, UINT64_MAX), "vkWaitForFences");
        check(vkResetFences(device, 1, &slot.fence), "vkResetFences");
        slot.busy = false;
        uint64_t times[2]{};
        if (!slot.timed || vkGetQueryPoolResults(device, slot.queries, 0, 2, sizeof(times), times, 8, VK_QUERY_RESULT_64_BIT)) return;
        milliseconds.push_back(double(times[1] - times[0]) * tick);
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
        if (idle) finishAll();
    }
    void finishAll() {
        for (auto& slot : slots) wait(slot);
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
    float size[2], jitter[2], camera[2], objects[2], motionScale[2], detail, brightness, aspect;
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
    double psnr{}, ssim{};
    double flicker{}; // How much the error changes from one frame to the next, of 255. Zero for a perfectly stable picture.
    double milliseconds{};  // Of the GPU, median.
    VkDeviceSize memory{};  // That the DLL has allocated.
    uint64_t picture{};     // A hash of the last one.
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

// PNG without compression, which needs no library.
void write(const std::string& path, const uint32_t* pixels, VkExtent2D size) {
    std::vector<uint8_t> rows, file{0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'}, data{0x78, 1};
    for (uint32_t y = 0; y < size.height; ++y) {
        rows.push_back(0);
        for (uint32_t x = 0; x < size.width; ++x)
            for (int c = 0; c < 3; ++c) rows.push_back(uint8_t(pixels[size_t(y) * size.width + x] >> 8 * c));
    }
    const auto big = [](std::vector<uint8_t>& out, uint32_t v) { for (int shift = 24; shift >= 0; shift -= 8) out.push_back(uint8_t(v >> shift)); };
    uint32_t a = 1, b = 0;
    for (auto byte : rows) a = (a + byte) % 65521, b = (b + a) % 65521;
    for (size_t at = 0; at < rows.size(); at += 65535) {
        const auto n = uint16_t(std::min<size_t>(rows.size() - at, 65535));
        data.insert(data.end(), {uint8_t(at + n == rows.size()), uint8_t(n), uint8_t(n >> 8), uint8_t(~n), uint8_t(~n >> 8)});
        data.insert(data.end(), rows.begin() + ptrdiff_t(at), rows.begin() + ptrdiff_t(at + n));
    }
    big(data, b << 16 | a);
    const auto chunk = [&](const char* name, const std::vector<uint8_t>& content) {
        big(file, uint32_t(content.size()));
        const size_t from = file.size();
        file.insert(file.end(), name, name + 4);
        file.insert(file.end(), content.begin(), content.end());
        uint32_t crc = ~0u;
        for (size_t i = from; i < file.size(); ++i) {
            crc ^= file[i];
            for (int bit = 0; bit < 8; ++bit) crc = crc >> 1 ^ (crc & 1 ? 0xedb88320u : 0);
        }
        big(file, ~crc);
    };
    std::vector<uint8_t> header;
    big(header, size.width), big(header, size.height);
    header.insert(header.end(), {8, 2, 0, 0, 0}); // 8 bits, RGB.
    chunk("IHDR", header), chunk("IDAT", data), chunk("IEND", {});
    auto* f = std::fopen(path.c_str(), "wb");
    if (!f || std::fwrite(file.data(), 1, file.size(), f) != file.size()) std::perror(path.c_str());
    if (f) std::fclose(f);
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
        // Create on one thread, ask on another, record on a third: the game's layer promises no particular one.
        int result = 0;
        phase = "create()";
        std::thread([&] { caller = std::this_thread::get_id(), result = scaler.create(gpu.layer, render, output); }).join();
        phase = "ready()";
        caller = std::this_thread::get_id();
        const auto created = passed();
        double asked = 0;
        while (result >= 0 && (asked = passed(), !(result = scaler.ready())) && passed() < 10000) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        std::printf("XeSS %ux%u -> %ux%u: %d, created in %.1f ms, ready after %.1f ms, the last %.1f of them in ready()\n", render.width, render.height, output.width, output.height, result, created, passed(), passed() - asked);
        if (result <= 0) return gpu.release(), Score{};
    }
    gpu.milliseconds.clear();
    std::vector<int16_t> error(options.judge ? bytes : 0); // Of the last judged frame.
    double recording = 0;

    // Intel asks for at least this many different offsets.
    const int sequence = std::max(8, int(std::ceil(8.0f * output.height / render.height * output.height / render.height)));
    const float aspect = float(output.width) / float(output.height);
    Score total;
    total.memory = allocated.bytes();
    int scored = 0, pairs = 0, judged = -9;
    for (int frame = 0; frame < options.frames; ++frame) {
        const float jitter[2]{halton(frame % sequence + 1, 2) - 0.5f, halton(frame % sequence + 1, 3) - 0.5f};
        const float elapsed = 1 / 60.f, time = float(frame) * elapsed + (options.cut && frame >= options.cut ? 3.f : 0.f);
        const bool still = !options.camera && !options.objects, forget = !frame || (frame == options.cut && options.reset);
        const float moving = options.camera ? time : 0, own = options.objects ? time : 0;
        const ScenePush view{{float(render.width), float(render.height)}, {jitter[0], jitter[1]}, {moving, options.camera ? elapsed : 0}, {own, options.objects ? elapsed : 0},
                             {options.flip[2], options.flip[3]}, float(output.height), options.brightness, aspect, 1};
        const ResolvePush up{{float(output.width), float(output.height)}, {jitter[0] * options.flip[0], jitter[1] * options.flip[1]}, options.brightness,
                             forget ? 1u : still ? 2u : 0u};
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
                caller = std::this_thread::get_id();
                const auto start = std::chrono::steady_clock::now();
                result = scaler.dispatch(gpu.cmd, info, color, depth, motion, upscaled, forget);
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

        // Pairs of late frames, when the past is complete. Around a cut all of them.
        const bool last = frame == options.frames - 1;
        const bool judge = options.judge && (options.cut ? frame >= options.cut - 2 : last || (frame >= options.frames / 2 && (options.frames - frame + 7) % 8 <= 1));
        const ResolvePush show{{float(output.width), float(output.height)}, {}, options.brightness, 0};
        if (judge) {
            const ScenePush large{{float(output.width), float(output.height)}, {}, {moving}, {own}, {}, float(output.height), options.brightness, aspect, 8};
            reference.run(large, output, {&truth});
            display.run(show, output, {&upscaled, nullptr, nullptr, nullptr, nullptr, nullptr}, &result);
            display.run(show, output, {&truth, nullptr, nullptr, nullptr, nullptr, nullptr}, &expected);
        }
        gpu.finish(judge || options.wait);
        if (!judge) continue;
        const auto score = compare(result.data, expected.data, output);
        total.psnr += score.psnr, total.ssim += score.ssim, ++scored;
        double change = 0;
        const auto* have = reinterpret_cast<const uint8_t*>(result.data);
        const auto* want = reinterpret_cast<const uint8_t*>(expected.data);
        for (size_t i = 0; i < bytes; ++i) {
            const auto now = int16_t(have[i] - want[i]);
            change += std::pow(now - error[i], 2);
            error[i] = now;
        }
        change = std::sqrt(change / (double(bytes) * 3 / 4)); // Alpha never differs.
        if (judged == frame - 1) total.flicker += change, ++pairs;
        judged = frame;
        if (options.cut) std::printf("frame %d%s PSNR %6.2f dB  SSIM %.4f\n", frame - options.cut, forget ? " (reset)" : "", score.psnr, score.ssim);
        if (last) {
            total.picture = 14695981039346656037u;
            for (size_t i = 0; i < bytes / 4; ++i) total.picture = (total.picture ^ result.data[i]) * 1099511628211u;
        }
        if (!last || options.save.empty()) continue;
        write(options.save + "/" + options.upscaler + ".png", result.data, output);
        write(options.save + "/reference.png", expected.data, output);
        const char* names[]{"input", "depth", "motion"};
        for (uint32_t i = 0; i < 3; ++i) {
            gpu.begin();
            const ResolvePush small{{float(render.width), float(render.height)}, {}, options.brightness, i};
            display.run(small, render, {inputs[i], nullptr, nullptr, nullptr, nullptr, nullptr}, &result);
            gpu.finish(true);
            write(options.save + "/" + names[i] + ".png", result.data, render);
        }
    }
    phase = "destruction";
    caller = std::this_thread::get_id();
    if (xess && showQueues) std::printf("recording took %.0f us of CPU time per frame\n", recording / options.frames);
    gpu.finishAll();
    gpu.release();
    auto& times = gpu.milliseconds;
    std::ranges::sort(times);
    total.milliseconds = times.empty() ? 0 : times[times.size() / 2];
    total.psnr /= std::max(scored, 1), total.ssim /= std::max(scored, 1), total.flicker /= std::max(pairs, 1);
    return total;
}

int usage() {
    std::puts("xess_upscale [--upscaler bilinear|temporal|xess] [--output 1920x1080] [--scale 2 or --input 1130x636] [--frames 96]\n"
              "             [--still camera|objects|all] [--cut 48: another view from this frame on] [--keep: without telling the upscaler]\n"
              "             [--flip jx|jy|mx|my]... [--brightness 1] [--from and --to r11g11b10|rgba8|rgba16]\n"
              "             [--save folder for .png pictures] [--dll folder of libxess.dll] [--queues shows XeSS's queue calls]\n"
              "             [--wait for the GPU after every frame instead of having three in flight]\n"
              "             [--time: no comparison, whose pauses let the GPU clock down and make every pass look slower]\n"
              "xess_upscale --check [--upscaler xess]     proves on a small picture that colour, jitter, depth and motion fit together\n"
              "xess_upscale --table [--output 3840x2160]  quality, GPU time and memory of every XeSS setting\n"
              "xess_upscale --lives                       one XeSS context after another, in several sizes");
    return 2;
}

double show(const std::string& name, const Score& s) {
    std::printf("%-24s PSNR %6.2f dB  SSIM %.4f  flicker %5.2f  GPU %.2f ms", name.c_str(), s.psnr, s.ssim, s.flicker, s.milliseconds);
    if (s.memory) std::printf("  %.0f MB", double(s.memory) / (1 << 20));
    std::puts("");
    return s.psnr;
}

// Standing still shows whether the jitter is right, moving whether the motion is.
bool conventions(Gpu& gpu, Options options) {
    options.output = {640, 360};
    options.frames = 64;
    const auto judged = options.upscaler;
    bool good = true;
    for (const bool moving : {false, true}) {
        const std::string how = moving ? "moving, " : "still, ";
        options.camera = options.objects = moving;
        options.upscaler = "bilinear";
        const auto plain = show(how + options.upscaler, run(gpu, options));
        options.upscaler = judged;
        const auto right = show(how + judged, run(gpu, options));
        good &= right > plain + (moving ? 0.2 : 4);
        for (int axis = moving ? 2 : 0; axis < (moving ? 4 : 2); ++axis) {
            const char* names[]{"wrong jitter x", "wrong jitter y", "wrong motion x", "wrong motion y"};
            auto wrong = options;
            wrong.flip[axis] = -1;
            good &= show(how + names[axis], run(gpu, wrong)) < right - (moving ? 1 : 3);
        }
    }
    return good;
}

bool table(Gpu& gpu, Options options) {
    Xess scaler;
    bool good = scaler.open(gpu.layer) >= 0;
    std::puts("| Setting | Input | GPU ms | Memory MB | PSNR | SSIM | Flicker | Bilinear PSNR | SSIM | Flicker |\n|---|---|---|---|---|---|---|---|---|---|");
    for (int i = 0; good && i < 7; ++i) {
        Xess::Sizes sizes;
        good = scaler.sizes(options.output, Xess::Quality(int(Xess::Quality::UltraPerformance) + i), sizes) >= 0;
        options.input = sizes.best;
        options.upscaler = "bilinear";
        const auto plain = run(gpu, options);
        options.upscaler = "xess";
        const auto score = run(gpu, options);
        auto quick = options; // Nothing in between lets the GPU slow down.
        quick.judge = false;
        quick.frames = 400;
        const auto timing = run(gpu, quick);
        std::printf("| %s | %ux%u | %.2f | %.0f | %.2f | %.4f | %.2f | %.2f | %.4f | %.2f |\n", settingNames[i], sizes.best.width, sizes.best.height,
                    timing.milliseconds, double(score.memory) / (1 << 20), score.psnr, score.ssim, score.flicker, plain.psnr, plain.ssim, plain.flicker);
        std::fflush(stdout);
        good &= score.psnr > 0;
    }
    return good;
}

// Nothing of a context may survive it, and nothing of an earlier one may change the picture of a later one.
bool lives(Gpu& gpu, Options options) {
    options.upscaler = "xess";
    options.frames = 24;
    bool good = true;
    uint64_t pictures[2]{};
    constexpr VkExtent2D sizes[]{{1920, 1080}, {2560, 1440}};
    for (int life = 0; life < 6; ++life) {
        const auto which = life % 2;
        options.output = sizes[which];
        const auto score = run(gpu, options);
        show(std::to_string(options.output.width) + "x" + std::to_string(options.output.height), score);
        good &= score.psnr > 0 && score.memory && !allocated.bytes() && (life < 2 || score.picture == pictures[which]);
        pictures[which] = score.picture;
    }
    std::puts(good ? "every life gave the same picture and returned all its memory" : "the lives differ");
    return good;
}
} // namespace

int main(int argc, char** argv) {
    Options options;
    std::string job;
    for (int i = 1; i < argc; ++i) {
        const std::string name = argv[i];
        if (name == "--check" || name == "--table" || name == "--lives") { job = name; continue; }
        if (name == "--queues") { options.queues = true; continue; }
        if (name == "--wait") { options.wait = true; continue; }
        if (name == "--keep") { options.reset = false; continue; }
        if (name == "--time") { options.judge = false; continue; }
        if (++i == argc) return usage();
        const std::string value = argv[i];
        const auto size = [&](VkExtent2D& out) { return std::sscanf(value.c_str(), "%ux%u", &out.width, &out.height) == 2; };
        const auto among = [&](auto& names) { return std::find(std::begin(names), std::end(names), value) - std::begin(names); };
        if (name == "--output") { if (!size(options.output)) return usage(); }
        else if (name == "--input") { if (!size(options.input)) return usage(); }
        else if (name == "--scale") options.scale = float(std::atof(value.c_str()));
        else if (name == "--brightness") options.brightness = float(std::atof(value.c_str()));
        else if (name == "--frames") options.frames = std::atoi(value.c_str());
        else if (name == "--cut") options.cut = std::atoi(value.c_str());
        else if (name == "--dll") options.dll = value;
        else if (name == "--upscaler") options.upscaler = value;
        else if (name == "--save") options.save = value;
        else if (name == "--from" || name == "--to") {
            const std::string names[]{"r11g11b10", "rgba8", "rgba16"};
            constexpr VkFormat formats[]{VK_FORMAT_B10G11R11_UFLOAT_PACK32, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R16G16B16A16_SFLOAT};
            if (among(names) == 3) return usage();
            (name == "--from" ? options.from : options.to) = formats[among(names)];
        } else if (name == "--still") {
            if (value != "camera" && value != "objects" && value != "all") return usage();
            if (value != "objects") options.camera = false;
            if (value != "camera") options.objects = false;
        } else if (name == "--flip") {
            const std::string axes[]{"jx", "jy", "mx", "my"};
            if (among(axes) == 4) return usage();
            options.flip[among(axes)] = -1;
        } else return usage();
    }
    if (options.scale < 1 || options.frames < 1 || !options.output.width || !options.output.height ||
        (options.upscaler != "bilinear" && options.upscaler != "temporal" && options.upscaler != "xess")) return usage();
    if (options.dll.empty() && (options.upscaler == "xess" || job == "--table" || job == "--lives")) options.dll = XESS_DLLS;
    if (!options.save.empty()) std::filesystem::create_directories(options.save);

    Gpu gpu(options);
    if (job == "--check") return !conventions(gpu, options);
    if (job == "--table") return !table(gpu, options);
    if (job == "--lives") return !lives(gpu, options);
    return show(options.upscaler, run(gpu, options)) <= 0 && options.judge;
}
