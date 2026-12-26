#pragma once
#include <algorithm>
#include <cstdint>
#include <utility>

namespace sotr {
// One number per frame for XeLL and XeSS-FG, given out by the simulation and used up by submissions and presents
// that follow on other threads. Both libraries want every number once, in order and without holes, so nothing here
// goes back or leaves one out. When the stages lose each other the simulation gives out one more or one fewer.
// The caller holds a lock.
class FramePairs {
public:
    // The simulation begins a frame. Zero when this one has to do without a number.
    uint32_t simulate() {
        // One frame is on its way to the display now, two when its present is late.
        const auto ahead = simulated - shown;
        if (ahead > 2 || lag.tooLong(ahead, 1)) return 0; // One of them never came.
        if (!ahead) ++simulated; // Presents without a simulation used up what was there. Theirs stays empty.
        return ++simulated;
    }
    // A submission begins. The number of its frame when it is the first one, otherwise zero.
    uint32_t submit() {
        if (within) return 0;
        within = true;
        const auto ahead = submitted - shown;
        if (ahead > 1 || late.tooLong(ahead, 0)) return 0; // One was not presented.
        open = true;
        return submitted < simulated ? submitted + 1 : 0;
    }
    // The last submission of a frame is through: the next one belongs to the present after that. Its number or zero.
    uint32_t close() {
        within = false;
        if (!std::exchange(open, false)) return 0;
        return ++submitted <= simulated ? submitted : 0;
    }
    // A present, whatever it shows. Never zero.
    uint32_t present() {
        ++shown;
        simulated = std::max(simulated, shown);
        if (submitted < shown) submitted = shown, open = within = false;
        return shown;
    }
    // Forget the frames on their way, for a new user of the numbers.
    void restart() {
        shown = submitted = simulated;
        open = within = false;
        lag = late = {};
    }

private:
    // Whether a stage stayed further ahead than usual for a whole while, not just once.
    struct Lead {
        uint32_t least = ~0u, seen = 0;
        bool tooLong(uint32_t ahead, uint32_t usual) {
            least = std::min(least, ahead);
            if (++seen < 16) return false;
            const bool stuck = least > usual;
            *this = {};
            return stuck;
        }
    };
    uint32_t simulated{}, submitted{}, shown{}; // The newest of each.
    bool within{}, open{}; // Between the first and the last submission of a frame, and it has a number.
    Lead lag, late;
};
} // namespace sotr
