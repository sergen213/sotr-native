#pragma once
#include "../../render.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <vector>

// A Vulkan device as the game has one, without a window. For tests and tools.
namespace sotr {
#define VK_TRY(call) do { if (VkResult r_ = call; r_ < 0) { std::printf("%s:%d: %s = %d\n", __FILE__, __LINE__, #call, r_); std::exit(1); } } while (0)

struct Headless {
    Device gpu{};
    uint32_t family{};
    VkQueue queue{};
    VkCommandPool pool{};
    VkPhysicalDeviceMemoryProperties memory{};
    float timestampPeriod{};
    // To add to before create().
    std::vector<const char*> instanceExtensions, extensions{VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME, VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME};
    void* features{};

    bool create() { // False: no GPU that could run the DLLs.
        if (volkInitialize()) return false;
        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.apiVersion = VK_API_VERSION_1_3;
        VkInstanceCreateInfo instance{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        instance.pApplicationInfo = &app;
        instance.enabledExtensionCount = uint32_t(instanceExtensions.size());
        instance.ppEnabledExtensionNames = instanceExtensions.data();
        if (vkCreateInstance(&instance, nullptr, &gpu.instance)) return false;
        volkLoadInstance(gpu.instance);
        VkPhysicalDevice all[8];
        uint32_t count = 8;
        if (vkEnumeratePhysicalDevices(gpu.instance, &count, all) < 0) return false;
        for (uint32_t i = 0; i < count; i++) {
            VkPhysicalDeviceProperties p;
            vkGetPhysicalDeviceProperties(all[i], &p);
            if (p.apiVersion >= VK_API_VERSION_1_3 && (!gpu.physical || p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU))
                gpu.physical = all[i], timestampPeriod = p.limits.timestampPeriod;
        }
        if (!gpu.physical) return false;
        const float priority = 1;
        VkDeviceQueueCreateInfo q{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, 0, 1, &priority}; // Family 0 can do everything on the known drivers.
        VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, features};
        f13.synchronization2 = VK_TRUE;
        VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &f13};
        f12.timelineSemaphore = f12.hostQueryReset = VK_TRUE;
        VkDeviceCreateInfo device{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f12, 0, 1, &q, 0, nullptr, uint32_t(extensions.size()), extensions.data()};
        if (vkCreateDevice(gpu.physical, &device, nullptr, &gpu.device)) return false;
        volkLoadDevice(gpu.device);
        gpu.instanceProc = vkGetInstanceProcAddr;
        gpu.deviceProc = vkGetDeviceProcAddr;
        vkGetDeviceQueue(gpu.device, 0, 0, &queue);
        vkGetPhysicalDeviceMemoryProperties(gpu.physical, &memory);
        VkCommandPoolCreateInfo p{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, 0};
        return !vkCreateCommandPool(gpu.device, &p, nullptr, &pool);
    }
    void destroy() {
        vkDeviceWaitIdle(gpu.device);
        vkDestroyCommandPool(gpu.device, pool, nullptr);
        vkDestroyDevice(gpu.device, nullptr);
        vkDestroyInstance(gpu.instance, nullptr);
    }
    struct Buffer {
        VkBuffer buffer{};
        VkDeviceMemory memory{};
        uint8_t* data{};
    };
    Buffer buffer(VkDeviceSize size, VkMemoryPropertyFlags kind = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) const {
        Buffer out;
        VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT};
        VK_TRY(vkCreateBuffer(gpu.device, &info, nullptr, &out.buffer));
        VkMemoryRequirements need;
        vkGetBufferMemoryRequirements(gpu.device, out.buffer, &need);
        VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, need.size, 0};
        while (!(need.memoryTypeBits >> allocation.memoryTypeIndex & 1 && (memory.memoryTypes[allocation.memoryTypeIndex].propertyFlags & kind) == kind)) allocation.memoryTypeIndex++;
        VK_TRY(vkAllocateMemory(gpu.device, &allocation, nullptr, &out.memory));
        VK_TRY(vkBindBufferMemory(gpu.device, out.buffer, out.memory, 0));
        VK_TRY(vkMapMemory(gpu.device, out.memory, 0, VK_WHOLE_SIZE, 0, reinterpret_cast<void**>(&out.data)));
        return out;
    }
    Image image(VkExtent2D size, VkFormat format, VkDeviceMemory& where) const { // For everything but drawing.
        Image out{{}, {}, size, format, VK_IMAGE_LAYOUT_GENERAL};
        VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = format;
        info.extent = {size.width, size.height, 1};
        info.mipLevels = info.arrayLayers = 1;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        VK_TRY(vkCreateImage(gpu.device, &info, nullptr, &out.image));
        VkMemoryRequirements need;
        vkGetImageMemoryRequirements(gpu.device, out.image, &need);
        VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, need.size, 0};
        while (!(need.memoryTypeBits >> allocation.memoryTypeIndex & 1 && memory.memoryTypes[allocation.memoryTypeIndex].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) allocation.memoryTypeIndex++;
        VK_TRY(vkAllocateMemory(gpu.device, &allocation, nullptr, &where));
        VK_TRY(vkBindImageMemory(gpu.device, out.image, where, 0));
        VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, nullptr, 0, out.image, VK_IMAGE_VIEW_TYPE_2D, format, {}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        VK_TRY(vkCreateImageView(gpu.device, &view, nullptr, &out.view));
        return out;
    }
    void destroy(Image& i, VkDeviceMemory where) const {
        vkDestroyImageView(gpu.device, i.view, nullptr);
        vkDestroyImage(gpu.device, i.image, nullptr);
        vkFreeMemory(gpu.device, where, nullptr);
        i = {};
    }
    void destroy(Buffer& b) const {
        vkDestroyBuffer(gpu.device, b.buffer, nullptr);
        vkFreeMemory(gpu.device, b.memory, nullptr);
        b = {};
    }
    VkCommandBuffer commands() const {
        VkCommandBuffer cb;
        VkCommandBufferAllocateInfo info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        VK_TRY(vkAllocateCommandBuffers(gpu.device, &info, &cb));
        return cb;
    }
    // Records and submits. Signals the value on the timeline when given one, and starts after the other timeline has
    // reached its value. `cb` must not be running any more.
    void submit(VkCommandBuffer cb, const std::function<void(VkCommandBuffer)>& record, VkSemaphore timeline = {}, uint64_t value = 0,
                VkSemaphore after = {}, uint64_t afterValue = 0, VkFence fence = {}) const {
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        VK_TRY(vkBeginCommandBuffer(cb, &begin));
        record(cb);
        VK_TRY(vkEndCommandBuffer(cb));
        const VkPipelineStageFlags everything = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        VkTimelineSemaphoreSubmitInfo values{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, nullptr, after ? 1u : 0u, &afterValue, timeline ? 1u : 0u, &value};
        VkSubmitInfo info{VK_STRUCTURE_TYPE_SUBMIT_INFO, &values, after ? 1u : 0u, &after, &everything, 1, &cb, timeline ? 1u : 0u, &timeline};
        VK_TRY(vkQueueSubmit(queue, 1, &info, fence));
    }
    bool wait(VkSemaphore timeline, uint64_t value, uint64_t nanoseconds = 5'000'000'000) const {
        VkSemaphoreWaitInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, nullptr, 0, 1, &timeline, &value};
        return vkWaitSemaphores(gpu.device, &info, nanoseconds) == VK_SUCCESS;
    }
};
} // namespace sotr
