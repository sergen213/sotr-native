#include "completion.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <mutex>

namespace sotr {
namespace {
constexpr uint32_t maxSignals = 8;
constexpr uint64_t frameWindow = 64;

VkDevice device{};
VkSemaphore timeline{};
// Fallback without timeline semaphores: the newest points, each with its fence.
struct Slot {
    VkFence fence{};
    uint64_t point{};
};
std::array<Slot, 8> slots;
std::mutex mutex; // Guards slots.
std::atomic<uint64_t> last{}, done{}, presented{};
std::atomic<bool> uncovered{};
std::array<std::atomic<uint64_t>, frameWindow> frameEnds;

void advance(uint64_t point) {
    auto old = done.load(std::memory_order_relaxed);
    while (old < point && !done.compare_exchange_weak(old, point, std::memory_order_release)) {}
}
bool reached(uint64_t point) {
    if (point <= done.load(std::memory_order_acquire)) return true;
    if (timeline) {
        uint64_t value{};
        if (vkGetSemaphoreCounterValue(device, timeline, &value) != VK_SUCCESS) return false;
        advance(value);
        return value >= point;
    }
    std::lock_guard lock(mutex);
    const auto& slot = slots[point % slots.size()];
    // A reused slot proves that its earlier point was reached.
    if (slot.point > point) return true;
    if (slot.point < point || vkGetFenceStatus(device, slot.fence) != VK_SUCCESS) return false;
    advance(point);
    return true;
}
// The point that ends a frame. Older frames than the window share its oldest one.
uint64_t frameEnd(uint64_t frame, uint64_t newest) {
    if (newest >= frameWindow) frame = std::max(frame, newest - frameWindow / 2);
    return frameEnds[frame % frameWindow].load(std::memory_order_relaxed);
}
VkResult submitFenced(VkQueue queue, uint32_t count, const VkSubmitInfo* submit) {
    const auto point = last.load(std::memory_order_relaxed) + 1;
    auto& slot = slots[point % slots.size()];
    if (slot.point)
        if (const auto result = waitPoint(slot.point); result != VK_SUCCESS) return result;
    std::lock_guard lock(mutex);
    const VkFenceCreateInfo info{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    auto result = slot.fence ? vkResetFences(device, 1, &slot.fence) : vkCreateFence(device, &info, nullptr, &slot.fence);
    slot.point = 0;
    if (result == VK_SUCCESS) result = vkQueueSubmit(queue, count, submit, slot.fence);
    if (result != VK_SUCCESS) return result;
    slot.point = point;
    last.store(point, std::memory_order_release);
    return VK_SUCCESS;
}
} // namespace

void openCompletion(VkDevice d, bool available) {
    device = d;
    if (!available) return;
    const VkSemaphoreTypeCreateInfo type{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, nullptr, VK_SEMAPHORE_TYPE_TIMELINE, 0};
    const VkSemaphoreCreateInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &type};
    if (vkCreateSemaphore(d, &info, nullptr, &timeline) != VK_SUCCESS) timeline = {};
}
void closeCompletion() {
    vkDestroySemaphore(device, timeline, nullptr);
    for (auto& slot : slots) {
        vkDestroyFence(device, slot.fence, nullptr);
        slot = {};
    }
    device = {};
    timeline = {};
    last = done = presented = 0;
    uncovered = false;
    for (auto& end : frameEnds) end = 0;
}

VkResult submitPlain(VkQueue queue, uint32_t count, const VkSubmitInfo* submits, VkFence fence) {
    if (count) uncovered.store(true, std::memory_order_relaxed);
    return vkQueueSubmit(queue, count, submits, fence);
}
VkResult submitPoint(VkQueue queue, const VkSubmitInfo* submit, VkFence fence) {
    if (!timeline && !fence) {
        const auto result = submitFenced(queue, 1, submit);
        if (result == VK_SUCCESS) uncovered.store(false, std::memory_order_relaxed);
        return result;
    }
    const auto* others = static_cast<const VkTimelineSemaphoreSubmitInfo*>(submit->pNext);
    const bool known = !others || (others->sType == VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO && !others->pNext);
    if (!timeline || !known || submit->signalSemaphoreCount >= maxSignals) return submitPlain(queue, 1, submit, fence);
    std::array<VkSemaphore, maxSignals> signals;
    std::array<uint64_t, maxSignals> values{}; // Ignored for the binary semaphores.
    const auto count = submit->signalSemaphoreCount;
    std::copy_n(submit->pSignalSemaphores, count, signals.begin());
    signals[count] = timeline;
    values[count] = last.load(std::memory_order_relaxed) + 1;
    if (others) std::copy_n(others->pSignalSemaphoreValues, others->signalSemaphoreValueCount, values.begin());
    const VkTimelineSemaphoreSubmitInfo numbers{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, nullptr,
                                                others ? others->waitSemaphoreValueCount : 0,
                                                others ? others->pWaitSemaphoreValues : nullptr, count + 1, values.data()};
    auto info = *submit;
    info.pNext = &numbers;
    info.signalSemaphoreCount = count + 1;
    info.pSignalSemaphores = signals.data();
    const auto result = vkQueueSubmit(queue, 1, &info, fence);
    if (result != VK_SUCCESS) return result;
    last.store(values[count], std::memory_order_release);
    uncovered.store(false, std::memory_order_relaxed);
    return VK_SUCCESS;
}
bool frameCovered() {
    const auto frame = presented.load(std::memory_order_relaxed);
    return !uncovered.load(std::memory_order_relaxed) && lastPoint() > frameEnds[frame % frameWindow];
}
VkResult submitFramePoint(VkQueue queue) {
    const VkSubmitInfo empty{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    return submitPoint(queue, &empty, VK_NULL_HANDLE);
}
uint64_t lastPoint() { return last.load(std::memory_order_acquire); }
VkResult waitPoint(uint64_t point) {
    if (!timeline) {
        // Another thread may see the point and reuse its fence, so look again now and then.
        while (!reached(point)) {
            VkFence fence;
            {
                std::lock_guard lock(mutex);
                const auto& slot = slots[point % slots.size()];
                if (slot.point != point) continue;
                fence = slot.fence;
            }
            const auto result = vkWaitForFences(device, 1, &fence, VK_TRUE, 10'000'000);
            if (result != VK_SUCCESS && result != VK_TIMEOUT) return result;
        }
        return VK_SUCCESS;
    }
    if (point <= done.load(std::memory_order_acquire)) return VK_SUCCESS;
    const VkSemaphoreWaitInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, nullptr, 0, 1, &timeline, &point};
    const auto result = vkWaitSemaphores(device, &info, UINT64_MAX);
    if (result == VK_SUCCESS) advance(point);
    return result;
}

uint64_t endFrame() {
    const auto frame = presented.load(std::memory_order_relaxed) + 1;
    frameEnds[frame % frameWindow].store(lastPoint(), std::memory_order_relaxed);
    presented.store(frame, std::memory_order_release);
    return frame;
}
VkResult waitFrame(uint64_t frame) {
    const auto newest = presented.load(std::memory_order_acquire);
    // Nobody could end that frame while this thread waits for it.
    return frame > newest ? VK_NOT_READY : waitPoint(frameEnd(frame, newest));
}
uint64_t frameValue() {
    // The game records ahead: up to two presents can pass between beginning a command buffer
    // and submitting it. It does so for one buffer in every frame, also in menus.
    return presented.load(std::memory_order_acquire) + 3;
}
bool completed(uint64_t frame) {
    const auto newest = presented.load(std::memory_order_acquire);
    return frame <= newest && reached(frameEnd(frame, newest));
}
} // namespace sotr
