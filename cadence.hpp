#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

namespace sotr {
// The next scene shares the queue with the two flips of a pair, and no flip can interrupt a command
// buffer. So the scene is cut in front of both, by measured GPU time: with few draws one buffer
// can take half of the frame, and equal numbers of buffers leave the GPU idle for the other half.
class SceneSplit {
public:
    static constexpr unsigned limit = 128; // Command buffers. The game submits up to about 90.
    // One timestamp in front of every piece, because the GPU may wait there, and one behind each buffer.
    static constexpr unsigned marks = limit + 3;
    struct Cuts {
        unsigned generated, real; // Buffers in front of each flip.
        bool operator==(const Cuts &) const = default;
    };

    // The scene arrived before the generated flip. Equal halves without an idle GPU, then the
    // earliest pair. `shortest` is the least time per image, `rest` the work between two scenes,
    // `beside` how long the generated image takes elsewhere: without a scene to work on, the queue idles.
    Cuts early(unsigned count, uint64_t shortest, uint64_t rest, uint64_t beside, uint64_t now) {
        const auto &sum = sums(count, now);
        const auto half = [&](Cuts c) {
            const auto between = sum[c.real] - sum[c.generated];
            return std::max(between, sum.back() + rest + std::max(beside, sum[c.generated]) - sum[c.generated] - between);
        };
        Cuts best{0, count / 2};
        for (unsigned a = 0; a <= count; ++a)
            for (unsigned b = a; b <= count; ++b)
                if (half({a, b}) < half(best)) best = {a, b};
        // Every buffer in front of the generated flip delays both images: take the
        // first cut that costs at most 3 % of the frame rate, or nothing below the display's limit.
        const auto enough = std::max(shortest, half(best) + half(best) / 32);
        for (unsigned a = 0; a < best.generated; ++a)
            for (unsigned b = a; b <= count; ++b)
                if (half({a, b}) <= enough && (best.generated != a || half({a, b}) < half(best))) best = {a, b};
        return best;
    }

    // The generated image is out: as much as fits before the real one.
    Cuts late(unsigned count, uint64_t remaining, uint64_t now) {
        if (!newest) return {};
        const auto &sum = sums(count, now);
        unsigned b = 0;
        while (b < count && sum[b + 1] <= remaining) ++b;
        return {0, b};
    }

    // Whether scenes with this many buffers were measured lately.
    bool fresh(unsigned count, uint64_t now) const {
        return !table[count].sum.empty() && now - table[count].time < 600;
    }

    void measure(unsigned count, std::span<const uint64_t> ticks, Cuts cuts, uint64_t now) {
        if (!count || count > limit || !std::ranges::is_sorted(ticks)) return;
        std::vector<uint64_t> sum(count + 1);
        size_t t = 0;
        for (unsigned i = 0; i < count; ++i) {
            // A piece starts with a timestamp of its own, behind the wait for the flip.
            if (i && (i == cuts.generated || i == cuts.real)) ++t;
            if (t + 1 >= ticks.size()) return;
            sum[i + 1] = sum[i] + (ticks[t + 1] - ticks[t]);
            ++t;
        }
        if (!sum.back()) return;
        auto &entry = table[count];
        if (fresh(count, now))
            for (unsigned i = 0; i <= count; ++i) sum[i] = (sum[i] + entry.sum[i]) / 2;
        entry = {std::move(sum), now};
        newest = count;
    }

private:
    struct Entry {
        std::vector<uint64_t> sum; // GPU time of the first i buffers.
        uint64_t time{};
    };
    std::array<Entry, limit + 1> table; // By number of buffers: the game alternates between layouts.
    std::vector<uint64_t> guess;
    unsigned newest{};

    const std::vector<uint64_t> &sums(unsigned count, uint64_t now) {
        if (fresh(count, now)) return table[count].sum;
        auto &result = guess;
        result.assign(count + 1, 0);
        if (!newest) {
            for (unsigned i = 0; i <= count; ++i) result[i] = i;
            return result;
        }
        // Geometry fills more or fewer buffers from frame to frame, the ones at the end always hold
        // lighting, upscaler, interface and frame generation. Match those, stretch the others.
        const auto &from = table[newest].sum;
        const unsigned same = std::min({4u, count, newest}), front = count - same, source = newest - same;
        for (unsigned i = 1; i <= front; ++i) result[i] = from[source * i / front];
        for (unsigned i = 1; i <= same; ++i) result[front + i] = result[front] + from[source + i] - from[source];
        return result;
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

    // The least time per image. Leave 2% headroom below the VRR ceiling.
    Clock::duration shortest() const {
        using namespace std::chrono;
        return refresh ? duration_cast<Clock::duration>(duration<double>(1.0 / (0.98 * refresh))) : Clock::duration::zero();
    }

    Clock::time_point generatedDeadline(Clock::time_point now, int hz) {
        using namespace std::chrono;
        const auto elapsed = now - ready;
        ready = now;
        const bool changed = std::exchange(refresh, hz) != hz;
        const auto minimum = shortest();
        if (changed || elapsed > std::max(4 * spacing, Clock::duration(milliseconds(80)))) {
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
