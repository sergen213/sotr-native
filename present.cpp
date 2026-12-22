#include "render.hpp"
#include "cadence.hpp"
#include "profile.hpp"
#include "present.comp.h"

#include <SDL2/SDL_keyboard.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <mutex>
#include <system_error>
#include <thread>
#include <type_traits>
#include <vector>

namespace sotr {
namespace {
using Clock = Cadence::Clock;
constexpr VkImageSubresourceRange colorRange{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
constexpr VkImageSubresourceLayers colorLayer{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
struct CompositeOptions {
    uint32_t layered, bgra;
};
constexpr VkDescriptorType bindings[]{
    VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
    VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
    VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER};

const int refreshOverride = [] {
    const char *value = std::getenv("SOTR_FG_REFRESH_HZ");
    if (!value || !*value) return -1;
    char *end;
    const long hz = std::strtol(value, &end, 10);
    if (*end || (hz != 0 && (hz < 10 || hz > 1000))) return -1;
    std::fprintf(stderr, "[sotr] FG refresh override: %ld Hz (0 disables ceiling)\n", hz);
    return int(hz);
}();
std::atomic<int> displayHz{};

void waitUntil(Clock::time_point target) {
    // Sleep outside the queue and WSI locks; only spin for the scheduler's wake-up margin.
    const auto wake = target - std::chrono::microseconds(200);
    if (Clock::now() < wake) std::this_thread::sleep_until(wake);
    while (Clock::now() < target) __builtin_ia32_pause();
}

void beginPair(Cadence &cadence) {
    const int hz = refreshOverride < 0 ? displayHz.load(std::memory_order_relaxed) : refreshOverride;
    waitUntil(cadence.generatedDeadline(Clock::now(), hz));
}

struct BatchProfile {
    // Feral alternates two distinct layouts even for a stationary camera.
    FrameBatch timing[2];
    FrameBatch::Cuts cuts{};
    VkQueryPool queries{};
    std::array<VkCommandBuffer, FrameBatch::marks> marks{};
    uint64_t measured{};
    bool unread{};
    float tickNs{};
};

struct Presentation {
    VkDevice device{};
    VkExtent2D size{};
    VkImage composed{}, captured{};
    VkDeviceMemory memory{};
    VkImageView view{};
    VkSampler sampler{};
    VkDescriptorSetLayout descriptors{};
    VkPipelineLayout layout{};
    VkPipeline pipeline{};

    VkSwapchainKHR chain{};
    VkCommandPool pool{};
    struct Slot {
        VkFence copied{};
        VkSemaphore acquired{};
    };
    std::array<Slot, 2> slots{};
    unsigned slot{};
    std::vector<VkCommandBuffer> copies;
    std::vector<VkSemaphore> ready;
    std::vector<VkSemaphore> waits;
    std::vector<VkPipelineStageFlags> stages;
    bool disabled{}, synchronous{};
    unsigned long long real{}, generated{}, skipped{}, upstream{}, missingHud{}, deferred{};
    unsigned gap{};
    const char *reason{};
    Cadence cadence{};
    BatchProfile profile{};
} state;
std::mutex guard;
// The Feral worker submitting a scene need not be the one recording its HUD.
std::atomic<VkCommandBuffer> composedBy{};

bool success(VkResult result) {
    return result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR;
}

void report() {
    std::fprintf(stderr,
                 "[sotr] present: generated=%llu real=%llu no-spare=%llu upstream=%llu no-HUD=%llu deferred=%llu\n",
                 state.generated, state.real, state.skipped, state.upstream, state.missingHud, state.deferred);
}

void gap(const char *reason) {
    if (state.gap >= 2) state.cadence = {};
    state.cadence.ready = Clock::now();
    state.cadence.real = {};
    if (!state.generated) return;
    if (!state.gap) state.reason = reason;
    if (++state.gap == 3) std::fprintf(stderr, "[sotr] FG gap: %s (real=%llu)\n", state.reason, state.real);
}

void disable(const char *operation, VkResult result) {
    state.disabled = true;
    std::fprintf(stderr, "[sotr] frame presentation disabled: %s (%d)\n", operation, int(result));
}

VkResult createComposite(const Device &d, VkExtent2D size) {
    state.device = d.device;
    state.size = size;
    VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    image.imageType = VK_IMAGE_TYPE_2D;
    image.format = VK_FORMAT_R8G8B8A8_UNORM;
    image.extent = {size.width, size.height, 1};
    image.mipLevels = image.arrayLayers = 1;
    image.samples = VK_SAMPLE_COUNT_1_BIT;
    image.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    VkResult result = vkCreateImage(d.device, &image, nullptr, &state.composed);
    if (result != VK_SUCCESS) return result;
    VkMemoryRequirements req;
    VkPhysicalDeviceMemoryProperties properties;
    vkGetImageMemoryRequirements(d.device, state.composed, &req);
    vkGetPhysicalDeviceMemoryProperties(d.physical, &properties);
    VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    alloc.allocationSize = req.size;
    while (alloc.memoryTypeIndex < properties.memoryTypeCount) {
        uint32_t i = alloc.memoryTypeIndex;
        if ((req.memoryTypeBits & (1u << i)) &&
            (properties.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
            break;
        ++alloc.memoryTypeIndex;
    }
    if (alloc.memoryTypeIndex == properties.memoryTypeCount) return VK_ERROR_FEATURE_NOT_PRESENT;
    result = vkAllocateMemory(d.device, &alloc, nullptr, &state.memory);
    if (result != VK_SUCCESS) return result;
    result = vkBindImageMemory(d.device, state.composed, state.memory, 0);
    if (result != VK_SUCCESS) return result;
    VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    view.image = state.composed;
    view.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view.format = image.format;
    view.subresourceRange = colorRange;
    result = vkCreateImageView(d.device, &view, nullptr, &state.view);
    if (result != VK_SUCCESS) return result;
    VkSamplerCreateInfo sampler{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sampler.minFilter = sampler.magFilter = VK_FILTER_LINEAR;
    sampler.addressModeU = sampler.addressModeV = sampler.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    result = vkCreateSampler(d.device, &sampler, nullptr, &state.sampler);
    if (result != VK_SUCCESS) return result;

    VkDescriptorSetLayoutBinding entries[std::size(bindings)]{};
    for (uint32_t i = 0; i < std::size(bindings); ++i)
        entries[i] = {i, bindings[i], 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo set{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    set.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
    set.bindingCount = std::size(entries);
    set.pBindings = entries;
    result = vkCreateDescriptorSetLayout(d.device, &set, nullptr, &state.descriptors);
    if (result != VK_SUCCESS) return result;
    VkPipelineLayoutCreateInfo layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layout.setLayoutCount = 1;
    layout.pSetLayouts = &state.descriptors;
    const VkPushConstantRange options{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(CompositeOptions)};
    layout.pushConstantRangeCount = 1;
    layout.pPushConstantRanges = &options;
    result = vkCreatePipelineLayout(d.device, &layout, nullptr, &state.layout);
    if (result != VK_SUCCESS) return result;
    VkShaderModuleCreateInfo code{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    code.codeSize = sizeof(::present);
    code.pCode = ::present;
    VkShaderModule module;
    result = vkCreateShaderModule(d.device, &code, nullptr, &module);
    if (result != VK_SUCCESS) return result;
    VkComputePipelineCreateInfo pipeline{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    pipeline.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                      nullptr,
                      0,
                      VK_SHADER_STAGE_COMPUTE_BIT,
                      module,
                      "main",
                      nullptr};
    pipeline.layout = state.layout;
    result = vkCreateComputePipelines(d.device, VK_NULL_HANDLE, 1, &pipeline, nullptr, &state.pipeline);
    vkDestroyShaderModule(d.device, module, nullptr);
    return result;
}

VkImageMemoryBarrier transition(VkImage image, VkImageLayout oldLayout, VkImageLayout newLayout, VkAccessFlags from,
                                VkAccessFlags to) {
    return {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            nullptr,
            from,
            to,
            oldLayout,
            newLayout,
            VK_QUEUE_FAMILY_IGNORED,
            VK_QUEUE_FAMILY_IGNORED,
            image,
            colorRange};
}

// Reuse small timestamp buffers on sampled frames only. Queue order and the
// previous pair's completed copy protect their query slots without a CPU wait.
void prepareProfile(const Device &d) {
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(d.physical, &props);
    if (!props.limits.timestampComputeAndGraphics) return;
    auto &profile = state.profile;
    VkCommandBufferAllocateInfo alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    alloc.commandPool = state.pool;
    alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    alloc.commandBufferCount = profile.marks.size();
    if (vkAllocateCommandBuffers(d.device, &alloc, profile.marks.data()) != VK_SUCCESS) return;
    VkQueryPoolCreateInfo ci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    ci.queryType = VK_QUERY_TYPE_TIMESTAMP;
    ci.queryCount = alloc.commandBufferCount;
    VkQueryPool queries{};
    if (vkCreateQueryPool(d.device, &ci, nullptr, &queries) != VK_SUCCESS) return;
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    for (unsigned i = 0; i < ci.queryCount; ++i) {
        auto cmd = profile.marks[i];
        if (d.setLoaderData(d.device, cmd) != VK_SUCCESS || vkBeginCommandBuffer(cmd, &begin) != VK_SUCCESS) {
            vkDestroyQueryPool(d.device, queries, nullptr);
            return;
        }
        if (!i) vkCmdResetQueryPool(cmd, queries, 0, ci.queryCount);
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries, i);
        if (vkEndCommandBuffer(cmd) != VK_SUCCESS) {
            vkDestroyQueryPool(d.device, queries, nullptr);
            return;
        }
    }
    profile.queries = queries;
    profile.tickNs = props.limits.timestampPeriod;
}

// Prepare every copy before acquiring anything: an allocation/recording error cannot strand a WSI image.
VkResult prepareCopies(const Device &d, VkSwapchainKHR chain, uint32_t family, bool paced) {
    if (!d.setLoaderData) return VK_ERROR_INITIALIZATION_FAILED;
    uint32_t count{};
    VkResult result = vkGetSwapchainImagesKHR(d.device, chain, &count, nullptr);
    if (result != VK_SUCCESS) return result;
    if (count < 2) return VK_ERROR_FEATURE_NOT_PRESENT;
    std::vector<VkImage> images(count);
    result = vkGetSwapchainImagesKHR(d.device, chain, &count, images.data());
    if (result != VK_SUCCESS) return result;
    state.copies.resize(count);
    state.ready.resize(count);
    VkCommandPoolCreateInfo pool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pool.queueFamilyIndex = family;
    result = vkCreateCommandPool(d.device, &pool, nullptr, &state.pool);
    if (result != VK_SUCCESS) return result;
    VkSemaphoreCreateInfo sem{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VkFenceCreateInfo fence{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    fence.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    for (auto &slot : state.slots) {
        result = vkCreateSemaphore(d.device, &sem, nullptr, &slot.acquired);
        if (result != VK_SUCCESS) return result;
        result = vkCreateFence(d.device, &fence, nullptr, &slot.copied);
        if (result != VK_SUCCESS) return result;
    }
    VkCommandBufferAllocateInfo alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    alloc.commandPool = state.pool;
    alloc.commandBufferCount = count;
    result = vkAllocateCommandBuffers(d.device, &alloc, state.copies.data());
    if (result != VK_SUCCESS) return result;
    for (uint32_t i = 0; i < count; ++i) {
        result = vkCreateSemaphore(d.device, &sem, nullptr, &state.ready[i]);
        if (result != VK_SUCCESS) return result;
        VkCommandBuffer cmd = state.copies[i];
        result = d.setLoaderData(d.device, cmd);
        if (result != VK_SUCCESS) return result;
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        begin.flags = VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT;
        result = vkBeginCommandBuffer(cmd, &begin);
        if (result != VK_SUCCESS) return result;
        auto dst = transition(images[i], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                              VK_ACCESS_TRANSFER_WRITE_BIT);
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                             nullptr, 1, &dst);
        VkImageCopy copy{colorLayer, {}, colorLayer, {}, {state.size.width, state.size.height, 1}};
        vkCmdCopyImage(cmd, state.composed, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, images[i],
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        auto done = transition(images[i], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                               VK_ACCESS_TRANSFER_WRITE_BIT, 0);
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr,
                             0, nullptr, 1, &done);
        result = vkEndCommandBuffer(cmd);
        if (result != VK_SUCCESS) return result;
    }
    if (paced) prepareProfile(d);
    state.chain = chain;
    return VK_SUCCESS;
}

// Keep all Vulkan calls downstream, including both presentations through MangoHud.
// The worker never holds a queue or swapchain lock while waiting for the GPU or the midpoint.
std::mutex queueAccess, wsi;
struct Pending {
    VkDevice device{};
    VkQueue queue{};
    VkSwapchainKHR chain{};
    VkSemaphore middle{}, ready{};
    VkFence copied{};
    uint32_t extra{}, index{}, gameLimit{};
    VkResult result{};
    bool busy{}, generatedSent{};
    Clock::time_point deadline{};
} pending;

// One independent scene can follow a pair. Keep its last command handles
// until the real flip; the application's fence still retires the whole scene.
struct SceneTail {
    static constexpr unsigned limit = 256;
    std::array<VkCommandBuffer, limit + FrameBatch::marks> buffers;
    uint32_t first{}, count{};
    // Writers hold both wsi and this lock. Fence polls must not wait on a flip.
    std::mutex mutex;
    VkFence fence{};
    VkDevice failed{};
} tail;
VkSwapchainKHR gameChain{};
uint32_t gameHeld{};
std::condition_variable_any changed;
std::jthread worker;

VkResult timedPresent(VkQueue queue, const VkPresentInfoKHR &info, Clock::time_point &presented) {
    const auto start = Clock::now();
    const auto result = vkQueuePresentKHR(queue, &info);
    presented = state.cadence.handoff(start, Clock::now());
    return result;
}

void presentReal(std::stop_token stop) {
    std::unique_lock lock(wsi);
    while (changed.wait(lock, stop, [] { return pending.busy; })) {
        lock.unlock();
        VkResult result = vkWaitForFences(pending.device, 1, &pending.copied, VK_TRUE, UINT64_MAX);
        if (result == VK_SUCCESS) {
            auto show = [](VkSemaphore wait, uint32_t index, Clock::time_point &presented) {
                VkPresentInfoKHR info{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
                info.waitSemaphoreCount = info.swapchainCount = 1;
                info.pWaitSemaphores = &wait;
                info.pSwapchains = &pending.chain;
                info.pImageIndices = &index;
                std::scoped_lock access(queueAccess, wsi);
                const auto result = timedPresent(pending.queue, info, presented);
                if (index == pending.extra && success(result)) {
                    // The game can use the released acquisition slot during the real-frame delay.
                    ++pending.gameLimit;
                    pending.generatedSent = true;
                    pending.deadline = state.cadence.realDeadline(presented);
                    changed.notify_all();
                }
                return result;
            };
            beginPair(state.cadence);
            Clock::time_point generated;
            const auto first = show(pending.middle, pending.extra, generated);
            if (success(first)) waitUntil(pending.deadline);
            const auto second =
                first == VK_ERROR_DEVICE_LOST ? first : show(pending.ready, pending.index, state.cadence.real);
            result = success(second) && first != VK_SUCCESS ? first : second;
        }
        lock.lock();
        state.cadence.overlapped = tail.fence != VK_NULL_HANDLE;
        if (tail.fence) {
            VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
            submit.commandBufferCount = tail.count;
            submit.pCommandBuffers = tail.buffers.data() + tail.first;
            std::lock_guard access(queueAccess);
            const bool lost = result == VK_ERROR_DEVICE_LOST || vkQueueSubmit(pending.queue, 1, &submit, tail.fence) != VK_SUCCESS;
            std::lock_guard update(tail.mutex);
            if (lost) {
                // Earlier commands are in flight. Don't retry or wait for an unsent fence.
                tail.failed = pending.device;
                result = VK_ERROR_DEVICE_LOST;
            }
            tail.fence = VK_NULL_HANDLE;
        }
        pending.result = result;
        pending.busy = false;
        changed.notify_all();
    }
}

// A blocked game acquire must not prevent the outstanding presentation from returning its image.
template <class Acquire> VkResult acquireGame(VkSwapchainKHR chain, uint64_t timeout, Acquire acquire) {
    StallTimer timer(Stall::Acquire);
    std::unique_lock lock(wsi);
    while (pending.chain == chain && pending.busy) {
        const auto limit = pending.gameLimit;
        const auto start = Clock::now();
        if (gameHeld < limit) {
            VkResult result = acquire(0);
            if (success(result)) ++gameHeld;
            if (result != VK_NOT_READY && result != VK_TIMEOUT) return result;
        }
        if (!timeout) return VK_NOT_READY;
        const auto progress = [&] { return !pending.busy || pending.chain != chain || pending.gameLimit != limit; };
        if (timeout > uint64_t(INT64_MAX)) {
            changed.wait(lock, progress);
        } else {
            if (!changed.wait_for(lock, std::chrono::nanoseconds(timeout), progress)) return VK_TIMEOUT;
            auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
            if (uint64_t(elapsed) >= timeout) return VK_TIMEOUT;
            timeout -= uint64_t(elapsed);
        }
    }
    if (tail.failed) return VK_ERROR_DEVICE_LOST;
    if (pending.chain == chain && !success(pending.result)) return pending.result;
    // No worker can start on this chain until the game presents again. Let unrelated
    // queue operations and teardown on other chains proceed during an infinite wait.
    lock.unlock();
    VkResult result = acquire(timeout);
    if (success(result)) {
        lock.lock();
        if (gameChain != chain) {
            gameChain = chain;
            gameHeld = 0;
        }
        ++gameHeld;
    }
    return result;
}

VkResult acquireNext(VkDevice device, VkSwapchainKHR chain, uint64_t timeout, VkSemaphore semaphore, VkFence fence,
                     uint32_t *index) {
    return acquireGame(chain, timeout, [&](uint64_t wait) {
        return vkAcquireNextImageKHR(device, chain, wait, semaphore, fence, index);
    });
}
VkResult acquireNext2(VkDevice device, const VkAcquireNextImageInfoKHR *info, uint32_t *index) {
    return acquireGame(info->swapchain, info->timeout, [&](uint64_t wait) {
        auto request = *info;
        request.timeout = wait;
        return vkAcquireNextImage2KHR(device, &request, index);
    });
}

VkResult fenceStatus(VkDevice device, VkFence fence) {
    {
        std::lock_guard lock(tail.mutex);
        if (tail.failed == device) return VK_ERROR_DEVICE_LOST;
        if (tail.fence == fence && pending.device == device) return VK_NOT_READY;
    }
    return vkGetFenceStatus(device, fence);
}

VkResult waitFences(VkDevice device, uint32_t count, const VkFence *fences, VkBool32 all, uint64_t timeout) {
    StallTimer timer(Stall::Fence);
    // A driver wait must not race the worker's submission of the same fence.
    const bool finite = timeout && timeout != UINT64_MAX;
    const auto start = finite ? Clock::now() : Clock::time_point{};
    const auto remaining = [&] {
        if (!finite) return timeout;
        const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start);
        return timeout - std::min<uint64_t>(timeout, elapsed.count());
    };
    std::unique_lock lock(tail.mutex);
    const auto fence = tail.fence;
    if (fence && pending.device == device && std::find(fences, fences + count, fence) != fences + count) {
        const bool any = !all && count > 1;
        while (tail.fence == fence) {
            // A wait-any can finish on another fence before the flip.
            if (any) {
                for (uint32_t i = 0; i < count; ++i) {
                    if (fences[i] == fence) continue;
                    const auto status = vkGetFenceStatus(device, fences[i]);
                    if (status != VK_NOT_READY) return status;
                }
            }
            const auto left = remaining();
            if (!left) return VK_TIMEOUT;
            if (!any && left == UINT64_MAX) {
                changed.wait(lock);
            } else {
                const auto slice = std::min<uint64_t>(left, any ? 200000 : 1000000000);
                changed.wait_for(lock, std::chrono::nanoseconds(slice));
            }
        }
    }
    if (tail.failed == device) return VK_ERROR_DEVICE_LOST;
    lock.unlock();
    return vkWaitForFences(device, count, fences, all, remaining());
}

template <auto &call, typename... Args> auto queueCall(VkQueue queue, Args... args) -> decltype(call(queue, args...)) {
    // Later queue operations must not overtake a scene that the game has
    // already submitted. Other queues can still supply dependencies.
    {
        std::unique_lock lock(tail.mutex);
        changed.wait(lock, [queue] { return !tail.fence || pending.queue != queue; });
        if constexpr (std::is_same_v<decltype(call(queue, args...)), VkResult>)
            if (tail.failed) return VK_ERROR_DEVICE_LOST;
    }
    std::lock_guard lock(queueAccess);
    return call(queue, args...);
}
template <auto &call, typename Handle> VkResult waitIdle(Handle handle) {
    StallTimer timer(Stall::Idle);
    // The app owns its idle queue(s) exclusively; holding queueAccess here could
    // prevent a different queue from submitting work needed by this wait.
    const auto status = drainPresentation();
    const auto idle = call(handle);
    return status == VK_SUCCESS ? idle : status;
}
// Feral submits the next scene in one independent batch, often *before*
// the worker presents the preceding midpoint. Submitting it intact puts
// both flips (including overlay draws) behind another full frame of work.
VkResult interleave(std::unique_lock<std::mutex> &lock, VkQueue queue, const VkSubmitInfo &scene, VkFence fence) {
    auto &profile = state.profile;
    const auto frame = state.deferred;
    // At most one pair is outstanding. By two pairs later the sampled
    // scene and the copy following it have both retired.
    if (profile.unread && frame - profile.measured >= 2) {
        FrameBatch::Times t;
        if (vkGetQueryPoolResults(state.device, profile.queries, 0, t.size(), sizeof(t), t.data(),
                                  sizeof(t[0]), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)
            profile.timing[profile.measured % 2].measure(t, profile.cuts);
        profile.unread = false;
    }
    const auto &timing = profile.timing[frame % 2];
    auto cuts = timing.early;
    if (pending.generatedSent) {
        const auto remaining = std::chrono::duration_cast<std::chrono::nanoseconds>(pending.deadline - Clock::now());
        const auto budget = profile.queries && remaining.count() > 0 ? remaining.count() / double(profile.tickNs) : 0;
        cuts = timing.late(uint64_t(budget));
    }
    const auto count = scene.commandBufferCount;
    const auto boundary = [count](unsigned i) { return count * i / FrameBatch::samples; };
    auto buffers = scene.pCommandBuffers;
    auto first = boundary(cuts.generated), second = boundary(cuts.real), end = count;
    // Odd sample period so both layouts get measured.
    const bool sample = profile.queries && count <= SceneTail::limit && (!profile.measured || frame - profile.measured >= 5);
    if (sample) {
        auto &sampled = tail.buffers;
        unsigned j = 0, in = 0, out = 0;
        for (unsigned i = 0; i <= FrameBatch::samples; ++i) {
            while (in < boundary(i)) sampled[out++] = buffers[in++];
            sampled[out++] = profile.marks[j++];
            if (i == cuts.generated) {
                first = out;
                sampled[out++] = profile.marks[j++];
            }
            if (i == cuts.real) {
                second = out;
                sampled[out++] = profile.marks[j++];
            }
        }
        buffers = sampled.data();
        end = out;
    }
    auto submit = [&](unsigned from, unsigned to, VkFence done) {
        if (from == to) return VK_SUCCESS;
        auto part = scene;
        part.pCommandBuffers = buffers + from;
        part.commandBufferCount = to - from;
        std::lock_guard access(queueAccess);
        return vkQueueSubmit(queue, 1, &part, done);
    };
    auto result = submit(0, first, VK_NULL_HANDLE);
    if (result != VK_SUCCESS) return result;
    changed.wait(lock, [] { return !pending.busy || pending.generatedSent; });
    result = submit(first, second, VK_NULL_HANDLE);
    if (result != VK_SUCCESS) return first ? VK_ERROR_DEVICE_LOST : result;
    if (pending.busy && end - second <= tail.buffers.size()) {
        // Let Feral prepare the next frame while the worker paces this one.
        tail.count = end - second;
        tail.first = sample ? second : 0;
        if (!sample) std::copy_n(buffers + second, tail.count, tail.buffers.begin());
        std::lock_guard update(tail.mutex);
        tail.fence = fence;
    } else {
        changed.wait(lock, [] { return !pending.busy; });
        result = submit(second, end, fence);
    }
    // An earlier piece is in flight: retrying the original batch is unsafe.
    if (result != VK_SUCCESS && second) return VK_ERROR_DEVICE_LOST;
    if (sample && result == VK_SUCCESS) {
        profile.measured = frame;
        profile.cuts = cuts;
        profile.unread = true;
    }
    return result;
}
} // namespace

// Called by the game's SDL event pump, never the render or presentation thread.
// Retain the last focused display across alt-tab; no window pointer crosses threads.
void sampleDisplayRefresh() {
    if (refreshOverride >= 0) return;
    thread_local Clock::time_point next{};
    const auto now = Clock::now();
    if (now < next) return;
    next = now + std::chrono::seconds(1);
    static const auto focus =
        reinterpret_cast<decltype(&SDL_GetKeyboardFocus)>(dlsym(RTLD_DEFAULT, "SDL_GetKeyboardFocus"));
    static const auto display =
        reinterpret_cast<decltype(&SDL_GetWindowDisplayIndex)>(dlsym(RTLD_DEFAULT, "SDL_GetWindowDisplayIndex"));
    static const auto current =
        reinterpret_cast<decltype(&SDL_GetCurrentDisplayMode)>(dlsym(RTLD_DEFAULT, "SDL_GetCurrentDisplayMode"));
    if (!focus || !display || !current) return;
    auto *window = focus();
    if (!window) return;
    const int index = display(window);
    SDL_DisplayMode mode{};
    if (index < 0 || current(index, &mode) != 0) return;
    const int hz = mode.refresh_rate >= 10 && mode.refresh_rate <= 1000 ? mode.refresh_rate : 0;
    if (displayHz.exchange(hz, std::memory_order_relaxed) != hz)
        std::fprintf(stderr, "[sotr] FG display %d: %d Hz\n", index, hz);
}

VkResult drainPresentation() {
    std::unique_lock lock(wsi);
    changed.wait(lock, [] { return !pending.busy; });
    return tail.failed ? VK_ERROR_DEVICE_LOST : VK_SUCCESS;
}

void forgetPresentationDevice(VkDevice device) {
    // A render-size change also destroys the swapchain resources, not the
    // game's device or its outstanding fences.
    std::scoped_lock lock(wsi, tail.mutex);
    if (tail.failed == device) tail.failed = VK_NULL_HANDLE;
}

VkResult presentationSubmit(VkQueue queue, uint32_t count, const VkSubmitInfo *submits, VkFence fence) {
    if (profileLevel() && count) profileSubmit(count, submits);
    StallTimer timer(Stall::Submit);
    // Keep semaphore scopes, extension chains and all non-scene batches intact.
    if (count == 1 && fence && !submits->pNext && !submits->waitSemaphoreCount &&
        !submits->signalSemaphoreCount && submits->commandBufferCount >= 3) {
        const auto hud = composedBy.load(std::memory_order_relaxed);
        const auto end = submits->pCommandBuffers + submits->commandBufferCount;
        if (hud && std::find(submits->pCommandBuffers, end, hud) != end) {
            std::unique_lock lock(wsi);
            if (pending.busy && pending.queue == queue && !tail.fence) return interleave(lock, queue, *submits, fence);
        }
    }
    return queueCall<vkQueueSubmit>(queue, count, submits, fence);
}

PFN_vkVoidFunction presentationProc(const char *n) {
#define HOOK(name, fn)                                                                                                 \
    if (!std::strcmp(n, "vk" #name)) return reinterpret_cast<PFN_vkVoidFunction>(static_cast<PFN_vk##name>(fn))
    HOOK(AcquireNextImageKHR, acquireNext);
    HOOK(AcquireNextImage2KHR, acquireNext2);
    HOOK(GetFenceStatus, fenceStatus);
    HOOK(WaitForFences, waitFences);
    HOOK(QueueWaitIdle, waitIdle<vkQueueWaitIdle>);
    HOOK(DeviceWaitIdle, waitIdle<vkDeviceWaitIdle>);
    HOOK(QueueSubmit, presentationSubmit);
    HOOK(QueueSubmit2, queueCall<vkQueueSubmit2>);
    HOOK(QueueSubmit2KHR, queueCall<vkQueueSubmit2KHR>);
    HOOK(QueueBindSparse, queueCall<vkQueueBindSparse>);
    HOOK(QueueBeginDebugUtilsLabelEXT, queueCall<vkQueueBeginDebugUtilsLabelEXT>);
    HOOK(QueueInsertDebugUtilsLabelEXT, queueCall<vkQueueInsertDebugUtilsLabelEXT>);
    HOOK(QueueEndDebugUtilsLabelEXT, queueCall<vkQueueEndDebugUtilsLabelEXT>);
#undef HOOK
    return nullptr;
}

bool captureHud(const Device &d, VkCommandBuffer cmd, const Image &hud, const Image &lut, const Image &sceneOverlay,
                VkBuffer finalConstants, VkDeviceSize finalOffset, const Output &output, VkFormat swapFormat) {
    std::lock_guard lock(guard);
    const auto &generated = output.generated;
    state.captured = VK_NULL_HANDLE;
    if (state.disabled || !generated.view || !hud.view || !lut.view || !finalConstants) return false;
    if (!state.pipeline) {
        VkResult result =
            vkCmdPushDescriptorSetKHR ? createComposite(d, generated.size) : VK_ERROR_EXTENSION_NOT_PRESENT;
        if (result != VK_SUCCESS) {
            disable("creating HUD composition", result);
            return false;
        }
    }
    if (state.size.width != generated.size.width || state.size.height != generated.size.height) return false;

    // Use the game's views and constants only here, while still in their original command buffer.
    const CompositeOptions options{sceneOverlay.view != VK_NULL_HANDLE, swapFormat == VK_FORMAT_B8G8R8A8_UNORM};
    const auto &extra = options.layered ? sceneOverlay : hud;
    VkDescriptorImageInfo images[]{{state.sampler, generated.view, generated.layout},
                                   {state.sampler, hud.view, hud.layout},
                                   {state.sampler, lut.view, lut.layout},
                                   {},
                                   {VK_NULL_HANDLE, state.view, VK_IMAGE_LAYOUT_GENERAL},
                                   {state.sampler, extra.view, extra.layout}};
    VkDescriptorBufferInfo constants{finalConstants, finalOffset, 32};
    VkWriteDescriptorSet writes[std::size(bindings)]{};
    for (uint32_t i = 0; i < std::size(bindings); ++i) {
        auto &w = writes[i];
        w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w.dstBinding = i;
        w.descriptorType = bindings[i];
        w.descriptorCount = 1;
        if (w.descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER)
            w.pBufferInfo = &constants;
        else
            w.pImageInfo = &images[i];
    }
    auto begin =
        transition(state.composed, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0, VK_ACCESS_SHADER_WRITE_BIT);
    VkMemoryBarrier inputs{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_MEMORY_WRITE_BIT,
                           VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_UNIFORM_READ_BIT};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &inputs,
                         0, nullptr, 1, &begin);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, state.pipeline);
    vkCmdPushConstants(cmd, state.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(options), &options);
    vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, state.layout, 0, std::size(writes), writes);
    vkCmdDispatch(cmd, (state.size.width + 7) / 8, (state.size.height + 7) / 8, 1);
    if (profileLevel()) profileEffect(cmd, "companion: generated frame HUD");
    auto end = transition(state.composed, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                          VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr,
                         0, nullptr, 1, &end);
    state.captured = generated.image;
    composedBy.store(cmd, std::memory_order_relaxed);
    return true;
}

VkResult present(const Device &d, VkQueue queue, uint32_t family, const VkPresentInfoKHR &info,
                 const VkSwapchainCreateInfoKHR &swap, const Output &output, uint32_t surfaceMinImages,
                 bool fgRequested) {
    StallTimer timer(Stall::Present);
    std::lock_guard lock(guard);
    const bool captured = output.generated.image && state.captured == output.generated.image;
    composedBy.store(VK_NULL_HANDLE, std::memory_order_relaxed);
    state.captured = VK_NULL_HANDLE;
    VkResult previous = VK_SUCCESS;
    uint32_t held = 1;
    {
        std::unique_lock access(wsi);
        changed.wait(access, [] { return !pending.busy; });
        if (tail.failed == d.device) return VK_ERROR_DEVICE_LOST;
        if (pending.chain) {
            previous = pending.result;
            if (success(previous)) {
                ++state.real;
                ++state.generated;
                if (state.generated == 1 || state.generated % 240 == 0) report();
            } else
                disable("presenting deferred pair", previous);
            pending = {};
        }
        if (info.swapchainCount == 1 && gameChain == info.pSwapchains[0] && gameHeld) held = gameHeld--;
    }
    auto ordinary = [&] {
        if (previous == VK_ERROR_DEVICE_LOST) return previous;
        VkResult result = vkQueuePresentKHR(queue, &info);
        if (success(result)) {
            ++state.real;
            if (previous != VK_SUCCESS) {
                if (info.pResults) *info.pResults = previous;
                return previous;
            }
        }
        return result;
    };
    if (!fgRequested) {
        gap("gameplay/setting off");
        return ordinary();
    }
    if (!captured) {
        if (output.generated.image)
            ++state.missingHud;
        else
            ++state.upstream;
        gap(output.generated.image ? "no HUD composition" : "no generated output");
        return ordinary();
    }
    if (state.disabled || info.swapchainCount != 1 || !canCopyGeneratedFrame(swap) ||
        swap.imageExtent.width != state.size.width ||
        swap.imageExtent.height != state.size.height || (state.chain && state.chain != info.pSwapchains[0])) {
        gap("incompatible swapchain");
        return ordinary();
    }
    // FIFO already queues the two images for successive refreshes.
    const bool paced =
        swap.presentMode == VK_PRESENT_MODE_IMMEDIATE_KHR || swap.presentMode == VK_PRESENT_MODE_MAILBOX_KHR;
    if (!state.chain) {
        VkResult result = prepareCopies(d, info.pSwapchains[0], family, paced);
        if (result != VK_SUCCESS) {
            disable("preparing swapchain copies", result);
            return ordinary();
        }
    }
    auto fail = [&](const char *what, VkResult error) {
        disable(what, error);
        if (info.pResults) *info.pResults = error;
        return error;
    };
    const auto maxAcquired = surfaceMinImages && state.copies.size() >= surfaceMinImages
                                 ? uint32_t(state.copies.size()) - surfaceMinImages + 1
                                 : 0u;
    if (held >= maxAcquired) {
        if (++state.skipped == 1 || state.skipped % 240 == 0) report();
        gap("acquisition limit");
        return ordinary();
    }
    auto &slot = state.slots[state.slot];
    // Paced pairs already waited for this copy before showing the midpoint,
    // either inline or on the worker joined above. FIFO queues it without a host wait.
    VkResult result;
    if (!paced) {
        result = vkWaitForFences(d.device, 1, &slot.copied, VK_TRUE, UINT64_MAX);
        if (result != VK_SUCCESS) return fail("retiring copy slot", result);
    }
    const uint32_t count = info.waitSemaphoreCount;
    state.waits.resize(count + 1);
    state.stages.resize(count + 1, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    if (count) std::copy_n(info.pWaitSemaphores, count, state.waits.begin());
    state.waits[count] = slot.acquired;

    // Reserve the second image first. No spare means the original frame and all its waits are untouched.
    uint32_t extra;
    constexpr uint64_t acquireTimeoutNs = 20'000'000; // One 50 Hz refresh, never an unbounded extra acquire.
    VkResult acquire =
        vkAcquireNextImageKHR(d.device, state.chain, acquireTimeoutNs, slot.acquired, VK_NULL_HANDLE, &extra);
    if (acquire == VK_NOT_READY || acquire == VK_TIMEOUT) {
        if (++state.skipped == 1 || state.skipped % 240 == 0) report();
        gap("no spare image");
        return ordinary();
    }
    if (!success(acquire)) {
        if (acquire != VK_ERROR_DEVICE_LOST) {
            result = ordinary();
            if (!success(result)) return fail("presenting original", result);
        }
        return fail("acquiring generated image", acquire);
    }
    result = vkResetFences(d.device, 1, &slot.copied);
    if (result != VK_SUCCESS) return fail("resetting copy fence", result);
    // The game waits are consumed once. Each present waits on its own image's semaphore, which
    // cannot be signalled again until that image has been reacquired and its acquire wait executed.
    VkSemaphore signals[]{state.ready[extra], state.ready[info.pImageIndices[0]]};
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.waitSemaphoreCount = count + 1;
    submit.pWaitSemaphores = state.waits.data();
    submit.pWaitDstStageMask = state.stages.data();
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &state.copies[extra];
    submit.signalSemaphoreCount = 2;
    submit.pSignalSemaphores = signals;
    result = vkQueueSubmit(queue, 1, &submit, slot.copied);
    if (result != VK_SUCCESS) return fail("submitting generated copy", result);
    state.slot = (state.slot + 1) % state.slots.size();

    if (state.gap >= 3) std::fprintf(stderr, "[sotr] FG resumed after %u frames (%s)\n", state.gap, state.reason);
    state.gap = 0;
    // Only copy owned handles to the worker. Extension chains and pResults
    // must be used synchronously and never outlive the application call.
    if (paced && !info.pNext && !info.pResults && !state.synchronous) {
        if (!worker.joinable()) {
            try {
                worker = std::jthread(presentReal);
            } catch (const std::system_error &error) {
                std::fprintf(stderr, "[sotr] synchronous FG: %s\n", error.what());
                state.synchronous = true;
            }
        }
        if (worker.joinable()) {
            std::lock_guard access(wsi);
            pending = {d.device,
                       queue,
                       state.chain,
                       signals[0],
                       signals[1],
                       slot.copied,
                       extra,
                       info.pImageIndices[0],
                       maxAcquired - 2,
                       VK_SUCCESS,
                       true};
            ++state.deferred;
            changed.notify_all();
            return acquire == VK_SUBOPTIMAL_KHR ? acquire : previous;
        }
    }
    VkPresentInfoKHR generated{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    generated.waitSemaphoreCount = 1;
    generated.pWaitSemaphores = &signals[0];
    generated.swapchainCount = 1;
    generated.pSwapchains = info.pSwapchains;
    generated.pImageIndices = &extra;
    Clock::time_point generatedAt;
    if (paced) {
        result = vkWaitForFences(d.device, 1, &slot.copied, VK_TRUE, UINT64_MAX);
        if (result != VK_SUCCESS) return fail("waiting for generated copy", result);
        beginPair(state.cadence);
    }
    const VkResult first = paced ? timedPresent(queue, generated, generatedAt) : vkQueuePresentKHR(queue, &generated);
    if (first == VK_ERROR_DEVICE_LOST) return fail("presenting generated image", first);
    if (success(first)) {
        ++state.generated;
        if (paced) waitUntil(state.cadence.realDeadline(generatedAt));
    }
    {
        VkPresentInfoKHR real = info;
        real.waitSemaphoreCount = 1;
        real.pWaitSemaphores = &signals[1];
        result = paced ? timedPresent(queue, real, state.cadence.real) : vkQueuePresentKHR(queue, &real);
        if (!success(result)) return fail("presenting original", result);
        ++state.real;
    }
    if (!success(first)) return fail("presenting generated image", first);
    if (state.generated == 1 || state.generated % 240 == 0) report();
    if (previous == VK_SUBOPTIMAL_KHR || acquire == VK_SUBOPTIMAL_KHR || first == VK_SUBOPTIMAL_KHR)
        result = VK_SUBOPTIMAL_KHR;
    if (info.pResults) *info.pResults = result;
    return result;
}

void destroyPresentation() {
    std::lock_guard lock(guard);
    drainPresentation();
    worker = {};
    {
        std::lock_guard access(wsi);
        if (pending.chain && success(pending.result)) {
            ++state.real;
            ++state.generated;
        }
        pending = {};
    }
    if (state.generated || state.skipped || state.upstream || state.missingHud) report();
    if (VkDevice d = state.device) {
        vkDestroyCommandPool(d, state.pool, nullptr);
        if (state.profile.queries) vkDestroyQueryPool(d, state.profile.queries, nullptr);
        for (auto s : state.ready)
            vkDestroySemaphore(d, s, nullptr);
        for (const auto &slot : state.slots) {
            vkDestroySemaphore(d, slot.acquired, nullptr);
            vkDestroyFence(d, slot.copied, nullptr);
        }
        vkDestroyPipeline(d, state.pipeline, nullptr);
        vkDestroyPipelineLayout(d, state.layout, nullptr);
        vkDestroyDescriptorSetLayout(d, state.descriptors, nullptr);
        vkDestroySampler(d, state.sampler, nullptr);
        vkDestroyImageView(d, state.view, nullptr);
        vkDestroyImage(d, state.composed, nullptr);
        vkFreeMemory(d, state.memory, nullptr);
    }
    composedBy.store(VK_NULL_HANDLE, std::memory_order_relaxed);
    state = {};
}
} // namespace sotr
