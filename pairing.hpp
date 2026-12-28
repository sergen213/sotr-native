#pragma once
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <utility>

namespace sotr {
// One number per frame for XeLL and XeSS-FG: the simulation gets it, the submissions and the present that follow on
// other threads use it. Both libraries want every number once, in order and without holes.
//
// How many frames lie between a simulation and the next present changes all the time: none after a slow loop, one with
// a limiter, two without. Counting them says nothing. The game numbers its frames itself, so a present tells how far
// its number is from the game's, and the simulation adds that to the game's next one. The caller holds a lock.
class FramePairs {
public:
    // The simulation begins a frame. Zero when it has to do without a number: the last one was not drawn and still has
    // its own, or no present has told the distance yet.
    uint32_t simulate() {
        const auto next = drawn + 1 + distance;
        if (!known || int32_t(next - simulated) <= 0) return 0;
        return simulated = next;
    }
    // The simulated frame is going to be drawn and has this number in the game.
    void draw(uint32_t frame) { drawn = frame; }
    // The render thread begins this frame of the game, and is through with it.
    void render(uint32_t frame) {
        rendering = frame;
        submitting = false;
    }
    void finish() { finished = rendering; }
    // A submission begins. The number of the frame in the render thread when it is its first one, otherwise zero.
    uint32_t submit() { return std::exchange(submitting, true) ? 0 : awaited(rendering + distance); }
    // The last submission of the frame that is presented next. Its number or zero.
    uint32_t close() { return awaited(shown + 1); }
    // A present, whatever it shows. Never zero. The game has a thread for it, so the next frame may have begun, and
    // now and then it is even finished: the presents follow the finished frames in their order.
    uint32_t present() {
        ++shown;
        if (!known) presented = finished;
        else if (finished != presented) {
            ++presented; // Otherwise it shows nothing new.
            behind = finished == presented ? 0 : behind + 1;
            if (behind == patience) presented = finished, behind = 0; // One was never presented.
        }
        distance = shown - presented;
        known = true;
        return shown;
    }
    // A new user of the numbers. Those of frames on their way stay unused.
    void restart() {
        simulated = shown;
        behind = 0;
        known = false;
    }
    static constexpr unsigned patience = 8;

private:
    // Zero when that frame was simulated without a number.
    uint32_t awaited(uint32_t number) const {
        return known && int32_t(number - shown) > 0 && int32_t(simulated - number) >= 0 ? number : 0;
    }
    uint32_t simulated{}, shown{}; // The newest of our numbers.
    uint32_t drawn{}, rendering{}, finished{}, presented{}; // The game's.
    uint32_t distance{}; // From the game's numbers to ours.
    unsigned behind{}; // Presents in a row with another finished frame waiting.
    bool known{}, submitting{};
};

// The time from one frame to the next in the main loop while the display holds the game back. `shortest` is what the
// presenter allows per frame. `queue` is how long the last frame lay waiting for the render thread: that much later it
// could have been simulated. A small rest stays, so that a slow frame does not come late to its flip.
inline constexpr std::chrono::nanoseconds inputReserve = std::chrono::microseconds(2500);
inline std::chrono::nanoseconds heldFrame(std::chrono::nanoseconds shortest, std::chrono::nanoseconds queue) {
    return shortest + std::clamp((queue - inputReserve) / 16, -shortest / 100, shortest / 24);
}

// Whether the display holds the game back and not the GPU, by the last thirty or so frames. A single slow frame does not
// change that, and neither do the uneven frames that XeLL makes.
class DisplayLimit {
public:
    // `shortest` as above, zero without a limit. `frame` is what the last one took.
    bool judge(std::chrono::nanoseconds shortest, std::chrono::nanoseconds frame) {
        // It takes a moment to see that the display is the limit, but only a few frames to see that it is not.
        if (shortest != limit) limit = average = shortest, limits = true;
        average += (std::min(frame, 2 * limit) - average) / 32;
        // Near the ceiling a second limiter can drain the input reserve in one sleep.
        // Keep the hold through that margin, with hysteresis when resuming it.
        const auto margin = std::clamp(inputReserve, limit / 10, limit / 4);
        return limits = limit.count() && average <= limit + (limits ? margin : margin / 2);
    }

private:
    std::chrono::nanoseconds limit{}, average{};
    bool limits{};
};
} // namespace sotr
