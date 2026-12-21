#pragma once

#include <algorithm>
#include <chrono>

namespace sotr {
// Only the thread presenting this pair advances the clock. The next game
// present waits for that thread before either resetting or reusing it.
struct Cadence {
    using Clock = std::chrono::steady_clock;
    Clock::time_point ready{}, real{};
    Clock::duration spacing{}, jitter{};
    int refresh{};

    Clock::time_point generatedDeadline(Clock::time_point now, int hz) {
        using namespace std::chrono;
        // Leave 2% headroom below the VRR ceiling for both images.
        const auto minimum = hz ? duration_cast<Clock::duration>(duration<double>(1.0 / (0.98 * hz)))
                                : Clock::duration::zero();
        const auto elapsed = now - ready;
        ready = now;
        if (refresh != hz || elapsed > std::max(4 * spacing, Clock::duration(milliseconds(40)))) {
            refresh = hz;
            real = {};
            spacing = jitter = {};
        }
        if (real == Clock::time_point{}) {
            if (!spacing.count()) spacing = std::max(minimum, std::min(elapsed / 2, Clock::duration(milliseconds(8))));
            return now;
        }

        // Follow the GPU's pair period, not our own paced output. Aim to have
        // the copy ready a little early so small RT spikes don't move both presents.
        const auto lead = std::min(spacing / 2, milliseconds(1) + jitter);
        const auto phase = now + lead - (real + spacing);
        const auto periodError = elapsed - 2 * spacing;
        spacing += std::clamp((periodError + phase) / 12, -spacing / 16, spacing / 16);
        spacing = std::max(minimum, std::min(spacing, Clock::duration(milliseconds(25))));
        return std::max(now, real + spacing);
    }

    Clock::time_point handoff(Clock::time_point start, Clock::time_point end) {
        // Budget downstream work for both images. Decay the peak rather than
        // adding latency for late GPU frames or a missed scheduler wake-up.
        jitter = std::max(jitter * 127 / 128, std::min(2 * (end - start), Clock::duration(std::chrono::milliseconds(3))));
        // An overlay draws before the driver sees the image, but a blocking
        // present must not make us wait an entire extra refresh.
        return std::min(end, start + spacing / 4);
    }

    Clock::time_point realDeadline(Clock::time_point generated) const {
        auto interval = spacing;
        if (real != Clock::time_point{})
            interval += std::clamp((generated - real - spacing) / 2, Clock::duration::zero(), spacing / 16);
        return generated + interval;
    }
};
} // namespace sotr
