#include "memory.hpp"
#include "completion.hpp"
#include "cadence.hpp"
#include "frames.hpp"
#include "profile.hpp"
#include "sync.hpp"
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
#include <span>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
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

struct SceneTiming {
    SceneSplit split;
    SceneSplit::Cuts cuts{}; // Of the sampled scene, as the next two.
    unsigned buffers{};
    uint64_t sampled{};
    bool unread{};
    VkQueryPool queries{};
    std::array<VkCommandBuffer, SceneSplit::marks> marks{};
    float tickNs{};
};

// Frame generation and its interface, recorded into a command buffer of our own. Inside the game's
// buffer they and the upscaler were one block longer than half a frame, which no flip can interrupt.
// The pass goes right behind the scene in the same submission: the fence of the game also
// protects the images and constants that the pass borrows.
struct GenerationPass {
    VkCommandPool pool{};
    VkCommandBuffer cmd{}, composite{}; // Ours, and the game's buffer with the interface.
    bool shows{}; // Not after a reset: then it only starts the history.
    std::atomic<uint64_t> frame{};
};
std::array<GenerationPass, FrameQueue::size> passes;
// The last frame whose pass went to the GPU, and the last one whose present is over.
// In between, its image waits to be copied and no other pass may write to it.
std::atomic<uint64_t> passSent{}, frameOver{};

struct Presentation {
    VkDevice device{};
    VkExtent2D size{};
    VkImage composed{};
    VkDeviceMemory memory{};
    VkImageView view{};
    VkSampler sampler{};
    VkDescriptorSetLayout descriptors{};
    VkPipelineLayout layout{};
    VkPipeline pipeline{};

    VkSwapchainKHR chain{};
    VkCommandPool pool{};
    struct Slot {
        uint64_t copied{}; // Timeline point.
        VkSemaphore acquired{};
    };
    std::array<Slot, 2> slots{};
    unsigned slot{};
    std::vector<VkCommandBuffer> copies;
    std::vector<VkSemaphore> ready;
    std::vector<VkSemaphore> waits;
    std::vector<VkPipelineStageFlags> stages;
    bool disabled{}, synchronous{};
    unsigned long long real{}, generated{}, deferred{};
    Cadence cadence{};
    SceneTiming timing{};
} state;
std::mutex guard;

// What the player gets to see. Single dropped images are counted, not hidden: each one is a stutter.
struct Status {
    enum Mode { Unknown, Off, Paused, On } mode{};
    unsigned long long dropped{}, reported{};
    const char *reason{};
    Clock::time_point last{};
} status;

bool success(VkResult result) {
    return result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR;
}

void report() {
    std::fprintf(stderr, "[sotr] present: generated=%llu real=%llu dropped=%llu\n", state.generated, state.real, status.dropped);
}

// The next pair starts a new rhythm.
void breakCadence() {
    state.cadence.ready = Clock::now();
    state.cadence.real = {};
}
void enter(Status::Mode mode) {
    if (status.mode == mode) return;
    constexpr const char *names[]{"", "off", "paused (menu, map or cutscene screen)", "on"};
    std::fprintf(stderr, "[SOTR] Frame generation %s: generated=%llu real=%llu dropped=%llu\n", names[mode], state.generated,
                 state.real, status.dropped);
    status.mode = mode;
    if (mode != Status::On) state.cadence = {};
}
void drop(const char *reason) {
    breakCadence();
    // The first images after a menu only start the history.
    if (status.mode != Status::On) return;
    ++status.dropped;
    status.reason = reason;
    const auto now = Clock::now();
    if (now - status.last < std::chrono::seconds(10)) return;
    status.last = now;
    std::fprintf(stderr, "[SOTR] Frame generation left out %llu images, last reason: %s\n", status.dropped - status.reported, status.reason);
    status.reported = status.dropped;
}

// Until the next swapchain. A window change can lose one at any time, that must not end the feature.
void disable(const char *operation, VkResult result) {
    state.disabled = true;
    std::fprintf(stderr, "[SOTR] Frame generation waits for a new swapchain: %s (%d)\n", operation, int(result));
}

void destroyComposite() {
    const VkDevice d = state.device;
    if (!d) return;
    vkDestroyPipeline(d, std::exchange(state.pipeline, {}), nullptr);
    vkDestroyPipelineLayout(d, std::exchange(state.layout, {}), nullptr);
    vkDestroyDescriptorSetLayout(d, std::exchange(state.descriptors, {}), nullptr);
    vkDestroySampler(d, std::exchange(state.sampler, {}), nullptr);
    vkDestroyImageView(d, std::exchange(state.view, {}), nullptr);
    vkDestroyImage(d, std::exchange(state.composed, {}), nullptr);
    vkFreeMemory(d, std::exchange(state.memory, {}), nullptr);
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
    vkGetImageMemoryRequirements(d.device, state.composed, &req);
    state.memory = allocateMemory(d, req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (!state.memory) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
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

// Reuse small timestamp buffers on sampled frames only. Queue order and the
// previous pair's completed copy protect their query slots without a CPU wait.
void prepareTiming(const Device &d) {
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(d.physical, &props);
    if (!props.limits.timestampComputeAndGraphics) return;
    auto &timing = state.timing;
    VkCommandBufferAllocateInfo alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    alloc.commandPool = state.pool;
    alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    alloc.commandBufferCount = timing.marks.size();
    if (vkAllocateCommandBuffers(d.device, &alloc, timing.marks.data()) != VK_SUCCESS) return;
    VkQueryPoolCreateInfo ci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    ci.queryType = VK_QUERY_TYPE_TIMESTAMP;
    ci.queryCount = alloc.commandBufferCount;
    VkQueryPool queries{};
    if (vkCreateQueryPool(d.device, &ci, nullptr, &queries) != VK_SUCCESS) return;
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    for (unsigned i = 0; i < ci.queryCount; ++i) {
        auto cmd = timing.marks[i];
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
    timing.queries = queries;
    timing.tickNs = props.limits.timestampPeriod;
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
    for (auto &slot : state.slots) {
        result = vkCreateSemaphore(d.device, &sem, nullptr, &slot.acquired);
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
        // Both semaphores wait for every stage.
        const auto dst = imageBarrier(images[i], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                      {VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT}, transferWrite);
        barrier(cmd, {}, {&dst, 1});
        VkImageCopy copy{colorLayer, {}, colorLayer, {}, {state.size.width, state.size.height, 1}};
        vkCmdCopyImage(cmd, state.composed, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, images[i],
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        const auto done = imageBarrier(images[i], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                                       transferWrite, untouched);
        barrier(cmd, {}, {&done, 1});
        result = vkEndCommandBuffer(cmd);
        if (result != VK_SUCCESS) return result;
    }
    if (paced) prepareTiming(d);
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
    uint64_t copied{};
    uint32_t extra{}, index{}, gameLimit{};
    VkResult result{};
    bool busy{}, generatedSent{};
    Clock::time_point deadline{};
} pending;

// One independent scene can follow a pair. Keep its last command handles
// until the real flip; the application's fence still retires the whole scene.
struct SceneTail {
    std::array<VkCommandBuffer, SceneSplit::limit + SceneSplit::marks> buffers;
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
        VkResult result = waitPoint(pending.copied);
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
// It belongs to the next frame, whose final submit covers it on the timeline.
VkResult interleave(std::unique_lock<std::mutex> &lock, VkQueue queue, const VkSubmitInfo &scene, VkFence fence) {
    auto &timing = state.timing;
    const auto frame = state.deferred;
    // At most one pair is outstanding. By two pairs later the sampled
    // scene and the copy following it have both retired.
    if (timing.unread && frame - timing.sampled >= 2) {
        const auto &c = timing.cuts;
        const unsigned pieces = (c.generated > 0) + (c.real > c.generated) + (timing.buffers > c.real);
        std::array<uint64_t, SceneSplit::marks> t;
        if (vkGetQueryPoolResults(state.device, timing.queries, 0, timing.buffers + pieces, sizeof(t), t.data(),
                                  sizeof(t[0]), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)
            timing.split.measure(timing.buffers, {t.data(), timing.buffers + pieces}, c, frame);
        timing.unread = false;
    }
    const auto count = scene.commandBufferCount;
    const auto ticks = [&](Clock::duration time) {
        const auto ns = std::chrono::duration<double, std::nano>(time).count();
        return timing.queries && ns > 0 ? uint64_t(ns / timing.tickNs) : 0;
    };
    // The game's copy to the swapchain and ours follow each scene.
    constexpr auto copies = std::chrono::microseconds(150);
    const auto cuts = pending.generatedSent ? timing.split.late(count, ticks(pending.deadline - Clock::now()), frame)
                                            : timing.split.early(count, ticks(state.cadence.shortest()), ticks(copies), frame);
    const bool sample = timing.queries && !timing.unread && (frame - timing.sampled >= 5 || !timing.split.fresh(count, frame));
    const unsigned edges[]{0, cuts.generated, cuts.real, count};
    unsigned from[4]{}, end = 0, mark = 0;
    auto &list = tail.buffers;
    for (unsigned piece = 0; piece < 3; ++piece) {
        from[piece] = end;
        if (edges[piece] == edges[piece + 1]) continue;
        if (sample) list[end++] = timing.marks[mark++];
        for (unsigned i = edges[piece]; i < edges[piece + 1]; ++i) {
            list[end++] = scene.pCommandBuffers[i];
            if (sample) list[end++] = timing.marks[mark++];
        }
    }
    from[3] = end;
    const auto submit = [&](unsigned piece, VkFence done) {
        auto part = scene;
        part.pCommandBuffers = list.data() + from[piece];
        part.commandBufferCount = from[piece + 1] - from[piece];
        if (!part.commandBufferCount && !done) return VK_SUCCESS;
        std::lock_guard access(queueAccess);
        return vkQueueSubmit(queue, 1, &part, done);
    };
    auto result = submit(0, VK_NULL_HANDLE);
    if (result != VK_SUCCESS) return result;
    changed.wait(lock, [] { return !pending.busy || pending.generatedSent; });
    result = submit(1, VK_NULL_HANDLE);
    if (result != VK_SUCCESS) return cuts.generated ? VK_ERROR_DEVICE_LOST : result;
    if (pending.busy) {
        // Let Feral prepare the next frame while the worker paces this one.
        tail.first = from[2];
        tail.count = from[3] - from[2];
        std::lock_guard update(tail.mutex);
        tail.fence = fence;
    } else {
        result = submit(2, fence);
    }
    // An earlier piece is in flight: retrying the original batch is unsafe.
    if (result != VK_SUCCESS && cuts.real) return VK_ERROR_DEVICE_LOST;
    if (sample && result == VK_SUCCESS) {
        timing.sampled = frame;
        timing.buffers = count;
        timing.cuts = cuts;
        timing.unread = true;
    }
    return result;
}

// Our pass for the scene in this submission, or null.
VkCommandBuffer passBehind(std::span<const VkCommandBuffer> list) {
    const auto frame = gameFrames.submit(list);
    if (!frame) return VK_NULL_HANDLE;
    auto &pass = passes[frame % passes.size()];
    if (pass.frame.load(std::memory_order_acquire) != frame || std::ranges::find(list, pass.composite) == list.end() ||
        passSent.load(std::memory_order_relaxed) > frameOver.load(std::memory_order_acquire)) return VK_NULL_HANDLE;
    passSent.store(frame, std::memory_order_release);
    return pass.cmd;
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

VkResult finishFrame(VkQueue queue) {
    // Checked first: with a pair pending, the queue can be closed until its real flip.
    return frameCovered() ? VK_SUCCESS : queueCall<submitFramePoint>(queue);
}

static VkResult presentationSubmit(VkQueue queue, uint32_t count, const VkSubmitInfo *submits, VkFence fence) {
    VkSubmitInfo scene;
    std::array<VkCommandBuffer, SceneSplit::limit> list;
    VkCommandBuffer pass{};
    if (count == 1 && submits->commandBufferCount < list.size()) {
        pass = passBehind({submits->pCommandBuffers, submits->commandBufferCount});
        if (pass) {
            std::copy_n(submits->pCommandBuffers, submits->commandBufferCount, list.begin());
            scene = *submits;
            list[scene.commandBufferCount++] = pass;
            scene.pCommandBuffers = list.data();
            submits = &scene;
        }
    } else
        for (uint32_t i = 0; i < count; ++i) gameFrames.submit({submits[i].pCommandBuffers, submits[i].commandBufferCount});
    if (count && submits[count - 1].signalSemaphoreCount) gameFrames.close();
    if (profileLevel() && count) profileSubmit(count, submits);
    StallTimer timer(Stall::Submit);
    // Keep semaphore scopes, extension chains and all non-scene batches intact.
    if (pass && fence && !submits->pNext && !submits->waitSemaphoreCount && !submits->signalSemaphoreCount) {
        std::unique_lock lock(wsi);
        if (pending.busy && pending.queue == queue && !tail.fence) return interleave(lock, queue, *submits, fence);
    }
    // The game's last submit of a frame signals the semaphore for its present.
    if (count == 1 && submits->signalSemaphoreCount) return queueCall<submitPoint>(queue, submits, fence);
    return queueCall<submitPlain>(queue, count, submits, fence);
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

namespace {
VkResult createPass(const Device &d, uint32_t family, GenerationPass &pass) {
    if (!d.setLoaderData) return VK_ERROR_INITIALIZATION_FAILED;
    const VkCommandPoolCreateInfo pool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_TRANSIENT_BIT, family};
    auto result = vkCreateCommandPool(d.device, &pool, nullptr, &pass.pool);
    if (result != VK_SUCCESS) return result;
    const VkCommandBufferAllocateInfo info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pass.pool,
                                           VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    result = vkAllocateCommandBuffers(d.device, &info, &pass.cmd);
    return result == VK_SUCCESS ? d.setLoaderData(d.device, pass.cmd) : result;
}

// The generated image as the game would show it, with this frame's interface.
void compose(VkCommandBuffer cmd, const Image &generated, const Interface &ui, VkFormat swapFormat) {
    const CompositeOptions options{ui.overlay.view != VK_NULL_HANDLE, swapFormat == VK_FORMAT_B8G8R8A8_UNORM};
    const auto &extra = options.layered ? ui.overlay : ui.hud;
    VkDescriptorImageInfo images[]{{state.sampler, generated.view, generated.layout},
                                   {state.sampler, ui.hud.view, ui.hud.layout},
                                   {state.sampler, ui.lut.view, ui.lut.layout},
                                   {},
                                   {VK_NULL_HANDLE, state.view, VK_IMAGE_LAYOUT_GENERAL},
                                   {state.sampler, extra.view, extra.layout}};
    const VkDescriptorBufferInfo constants{ui.constants, ui.offset, 32};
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
    // The game's composite read the same images and constants after barriers that open every shader stage.
    // Only our own are left: the generated frame, and the copy of the previous composition.
    const auto inputs = memoryBarrier(computeWrite, computeRead);
    const auto begin = imageBarrier(state.composed, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                                    {VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT}, computeWrite);
    barrier(cmd, {&inputs, 1}, {&begin, 1});
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, state.pipeline);
    vkCmdPushConstants(cmd, state.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(options), &options);
    vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, state.layout, 0, std::size(writes), writes);
    vkCmdDispatch(cmd, (state.size.width + 7) / 8, (state.size.height + 7) / 8, 1);
    if (profileLevel()) profileEffect(cmd, "companion: generated frame HUD");
    const auto end = imageBarrier(state.composed, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                  computeWrite, transferRead);
    barrier(cmd, {}, {&end, 1});
}
} // namespace

void recordGeneration(const Device &d, uint32_t family, uint64_t frame, VkCommandBuffer composite, const Interface &ui,
                      VkExtent2D size, VkFormat swapFormat) {
    std::lock_guard lock(guard);
    auto &pass = passes[frame % passes.size()];
    if (state.disabled || pass.frame.load(std::memory_order_relaxed) == frame || !ui.hud.view || !ui.lut.view || !ui.constants) return;
    if (!state.pipeline) {
        if (const auto result = createComposite(d, size); result != VK_SUCCESS) {
            destroyComposite();
            return disable("creating the interface pass", result);
        }
    }
    if (state.size.width != size.width || state.size.height != size.height) return;
    if (!pass.pool) {
        if (const auto result = createPass(d, family, pass); result != VK_SUCCESS) {
            vkDestroyCommandPool(d.device, std::exchange(pass.pool, {}), nullptr);
            return disable("creating the generation pass", result);
        }
    }
    // The upscaler has waited for the GPU to finish the frame that used this slot last.
    const VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    if (vkResetCommandPool(d.device, pass.pool, 0) != VK_SUCCESS || vkBeginCommandBuffer(pass.cmd, &begin) != VK_SUCCESS) return;
    if (profileLevel()) profileBegin(pass.cmd, begin);
    const auto generated = generate(pass.cmd);
    if (generated.view) compose(pass.cmd, generated, ui, swapFormat);
    if (profileLevel()) profileEnd(pass.cmd);
    if (vkEndCommandBuffer(pass.cmd) != VK_SUCCESS) return;
    pass.composite = composite;
    pass.shows = generated.view != VK_NULL_HANDLE;
    pass.frame.store(frame, std::memory_order_release);
}

VkResult present(const Device &d, VkQueue queue, uint32_t family, const VkPresentInfoKHR &info,
                 const VkSwapchainCreateInfoKHR &swap, uint64_t frame, uint32_t surfaceMinImages, Generating wanted) {
    StallTimer timer(Stall::Present);
    std::lock_guard lock(guard);
    const bool sent = frame && passSent.load(std::memory_order_acquire) == frame;
    const bool shows = sent && passes[frame % passes.size()].shows;
    // From here on the next pass may write to our images: whatever this present shows is on the queue.
    struct Over {
        uint64_t frame;
        ~Over() { if (frame) frameOver.store(frame, std::memory_order_release); }
    } over{frame};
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
                if (state.generated % 2400 == 0) report();
            } else
                disable("presenting a pair", previous);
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
    if (wanted != Generating::On) {
        enter(wanted == Generating::Off ? Status::Off : Status::Paused);
        return ordinary();
    }
    if (!shows) {
        drop(!frame ? "the game's own picture was shown" : sent ? "its history started again" : "no interface pass");
        return ordinary();
    }
    if (state.disabled || info.swapchainCount != 1 || !canCopyGeneratedFrame(swap) ||
        swap.imageExtent.width != state.size.width ||
        swap.imageExtent.height != state.size.height || (state.chain && state.chain != info.pSwapchains[0])) {
        drop("the swapchain does not fit");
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
        drop("the game holds too many images");
        return ordinary();
    }
    auto &slot = state.slots[state.slot];
    // Paced pairs already waited for this copy before showing the midpoint,
    // either inline or on the worker joined above. FIFO queues it without a host wait.
    VkResult result;
    if (!paced) {
        result = waitPoint(slot.copied);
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
        drop("the display had no free image");
        return ordinary();
    }
    if (!success(acquire)) {
        if (acquire != VK_ERROR_DEVICE_LOST) {
            result = ordinary();
            if (!success(result)) return fail("presenting original", result);
        }
        return fail("acquiring generated image", acquire);
    }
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
    result = queueCall<submitPoint>(queue, &submit, VkFence{});
    if (result != VK_SUCCESS) return fail("submitting generated copy", result);
    slot.copied = lastPoint();
    state.slot = (state.slot + 1) % state.slots.size();

    enter(Status::On);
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
        result = waitPoint(slot.copied);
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
    if (state.generated % 2400 == 0) report();
    if (previous == VK_SUBOPTIMAL_KHR || acquire == VK_SUBOPTIMAL_KHR || first == VK_SUBOPTIMAL_KHR)
        result = VK_SUBOPTIMAL_KHR;
    if (info.pResults) *info.pResults = result;
    return result;
}

namespace {
// The caller holds guard.
void releaseCopies() {
    drainPresentation();
    {
        std::lock_guard access(wsi);
        if (pending.chain && success(pending.result)) {
            ++state.real;
            ++state.generated;
        }
        pending = {};
    }
    if (VkDevice d = state.device) {
        vkDestroyCommandPool(d, state.pool, nullptr);
        if (state.timing.queries) vkDestroyQueryPool(d, state.timing.queries, nullptr);
        for (auto s : state.ready)
            vkDestroySemaphore(d, s, nullptr);
        for (const auto &slot : state.slots) {
            vkDestroySemaphore(d, slot.acquired, nullptr);
        }
    }
    state.pool = {};
    state.timing = {};
    state.copies.clear();
    state.ready.clear();
    state.slots = {};
    state.slot = 0;
    state.chain = {};
    state.cadence = {};
    state.disabled = false;
}
} // namespace

void releaseSwapchainCopies() {
    std::lock_guard lock(guard);
    releaseCopies();
}

void destroyPresentation() {
    std::lock_guard lock(guard);
    releaseCopies();
    worker = {};
    if (state.generated) report();
    for (auto &pass : passes) {
        if (pass.pool) vkDestroyCommandPool(state.device, pass.pool, nullptr);
        pass.pool = {};
        pass.cmd = pass.composite = {};
        pass.frame.store(0, std::memory_order_relaxed);
    }
    frameOver.store(passSent.load());
    destroyComposite();
    state = {};
}
} // namespace sotr
