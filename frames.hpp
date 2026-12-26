#pragma once
#include <vulkan/vulkan_core.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <span>

namespace sotr {
// Images for a swapchain that shows `generated` ones in front of each rendered one: as many more as the game asks
// for, and one that it can always hold beside them. `most`: of the surface, or zero.
constexpr uint32_t swapchainImages(uint32_t game, uint32_t least, uint32_t most, uint32_t generated) {
    const auto wanted = std::max(game + generated, least + generated + 1);
    return most ? std::min(wanted, most) : wanted;
}
// Which generated image goes to flip number `flip` of `flips` even ones in front of the rendered image: the one whose
// moment is closest. `times` are the moments between two rendered images, 0 to 1 and rising. All count from zero.
constexpr uint32_t imageForFlip(uint32_t flip, uint32_t flips, std::span<const float> times) {
    const float at = float(flip + 1) / float(flips + 1);
    uint32_t best = 0;
    while (best + 1 < times.size() && times[best + 1] - at < at - times[best]) ++best;
    return best;
}

// Which upscaled frame a present shows. The game records a frame while the one before it is still on
// its way to the screen, and records, submits and presents on different threads. Numbers start at 1.
class FrameQueue {
public:
    static constexpr unsigned size = 3; // The upscalers keep descriptors for as many.

    // One recording thread at a time, never when full().
    uint64_t record(VkCommandBuffer cb) {
        const auto frame = recorded.load(std::memory_order_relaxed) + 1;
        buffers[frame % size].store(cb, std::memory_order_relaxed);
        recorded.store(frame, std::memory_order_release);
        return frame;
    }
    uint64_t next() const { return recorded.load(std::memory_order_relaxed) + 1; }
    bool full() const { return recorded.load(std::memory_order_relaxed) - shown.load(std::memory_order_acquire) >= size; }

    // Every submission of the game. Returns the frame in it, or zero.
    uint64_t submit(std::span<const VkCommandBuffer> list) {
        const auto last = shown.load(std::memory_order_acquire);
        // Newest first: a buffer that was never submitted can come back in a later frame.
        for (auto frame = recorded.load(std::memory_order_acquire); frame > last; --frame) {
            const auto cb = buffers[frame % size].load(std::memory_order_relaxed);
            if (std::ranges::find(list, cb) == list.end()) continue;
            submitted.store(frame, std::memory_order_release);
            return frame;
        }
        return 0;
    }
    // The submission that the next present waits for. The next scene may follow before that present.
    void close() { closed.store(submitted.load(std::memory_order_acquire), std::memory_order_release); }
    // The frame of this present, or zero when it shows none. Frees it and everything older.
    uint64_t present() {
        const auto frame = closed.load(std::memory_order_acquire);
        if (frame <= shown.load(std::memory_order_relaxed)) return 0;
        shown.store(frame, std::memory_order_release);
        return frame;
    }
    // Frames that never reached the screen.
    void forget() { shown.store(recorded.load(std::memory_order_relaxed), std::memory_order_release); }

private:
    std::array<std::atomic<VkCommandBuffer>, size> buffers{};
    std::atomic<uint64_t> recorded{}, submitted{}, closed{}, shown{};
};
inline FrameQueue gameFrames;
} // namespace sotr
