#pragma once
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
    // The render thread begins this frame of the game.
    void render(uint32_t frame) {
        rendered = frame;
        within = false;
        rendering = true;
    }
    // A submission begins. The number of its frame when it is the first one, otherwise zero.
    uint32_t submit() {
        if (!rendering || within) return 0;
        within = true;
        return upcoming();
    }
    // The last submission of a frame is through. Its number or zero.
    uint32_t close() { return rendering && std::exchange(within, false) ? rendering = false, upcoming() : 0; }
    // A present, whatever it shows. Never zero.
    uint32_t present() {
        ++shown;
        distance = shown - rendered;
        known = true;
        return shown;
    }
    // A new user of the numbers. Those of frames on their way stay unused.
    void restart() {
        simulated = shown;
        known = false;
    }

private:
    uint32_t upcoming() const { return int32_t(simulated - shown) > 0 ? shown + 1 : 0; } // Zero: it was simulated without.
    uint32_t simulated{}, shown{};    // The newest of our numbers.
    uint32_t drawn{}, rendered{};     // The game's.
    uint32_t distance{};              // From the game's numbers to ours.
    bool known{}, rendering{}, within{};
};
} // namespace sotr
