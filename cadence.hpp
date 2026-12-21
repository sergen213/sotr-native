#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>

namespace sotr {
// The next game batch shares the presentation queue. Fit half of its GPU
// work between the two flips; counting command buffers misses long RT passes.
struct FrameBatch {
    static constexpr unsigned samples = 24;
    // One additional timestamp after each present isolates the work in
    // the three pieces from time spent waiting for the presentation thread.
    static constexpr unsigned marks = samples + 3;
    using Times = std::array<uint64_t, marks>;
    struct Cuts {
        unsigned generated, real;
    };
    // Cold start: straddle lighting, leaving the temporal resolve in the tail.
    static constexpr Cuts initial{9, 20};
    Cuts early = initial;
    std::array<uint64_t, samples + 1> cost{};

    Cuts late(uint64_t remaining) const {
        if (!cost.back()) return {};
        unsigned b = 0;
        while (b + 1 < samples && cost[b + 1] <= remaining) ++b;
        return {0, b};
    }

    void measure(const Times &t, Cuts cuts) {
        if (!std::is_sorted(t.begin(), t.end())) return;
        for (unsigned i = 0, j = 0; i < samples; ++i, ++j) {
            j += (i == cuts.generated) + (i == cuts.real);
            cost[i + 1] = cost[i] + (t[j + 1] - t[j]);
        }
        const auto work = cost.back();
        if (!work) return;
        const auto distance = [](uint64_t a, uint64_t b) { return std::max(a, b) - std::min(a, b); };
        uint64_t best = UINT64_MAX;
        // Feral's large lighting pass moves as worker counts change. Prefer
        // boundaries in cheap stretches over an exact fit next to a long pass.
        for (unsigned a = 1; a < samples - 1 && cost[a] <= work / 2; ++a) {
            for (unsigned b = a + 1; b < samples; ++b) {
                const auto error = distance(cost[b] - cost[a], work / 2);
                const auto edges = (cost[a + 1] - cost[a - 1]) + (cost[b + 1] - cost[b - 1]);
                const auto drift = distance(a, initial.generated) + distance(b, initial.real);
                const auto score = error + edges / 4 + drift * (work / 128);
                if (score < best) {
                    best = score;
                    early = {a, b};
                }
            }
        }
    }
};

// Only the thread presenting this pair advances the clock. The next game
// present waits for that thread before either resetting or reusing it.
struct Cadence {
    using Clock = std::chrono::steady_clock;
    Clock::time_point ready{}, real{};
    Clock::duration spacing{}, jitter{};
    int refresh{};
    bool overlapped{};

    Clock::time_point generatedDeadline(Clock::time_point now, int hz) {
        using namespace std::chrono;
        // Leave 2% headroom below the VRR ceiling for both images.
        const auto minimum = hz ? duration_cast<Clock::duration>(duration<double>(1.0 / (0.98 * hz))) : Clock::duration::zero();
        const auto elapsed = now - ready;
        ready = now;
        if (refresh != hz || elapsed > std::max(4 * spacing, Clock::duration(milliseconds(80)))) {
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
        const auto lead = overlapped ? Clock::duration::zero() : std::min(spacing / 2, milliseconds(1) + jitter);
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
