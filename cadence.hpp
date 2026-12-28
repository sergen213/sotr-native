#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

namespace sotr {
// The next scene shares the queue with the flips of the generated images and of the rendered one, and no flip
// can interrupt a command buffer. So the scene is cut in front of all, by measured GPU time: with few draws one
// buffer can take half of the frame, and equal numbers of buffers leave the GPU idle for the other half.
class SceneSplit {
public:
    static constexpr unsigned limit = 128; // Command buffers. The game submits up to about 90.
    static constexpr unsigned samplePeriod = 5;
    // One timestamp in front of every piece, because the GPU may wait there, and one behind each buffer.
    static constexpr unsigned mostImages = 3, marks = limit + mostImages + 2;
    struct Cuts {
        unsigned generated, real; // Buffers in front of the first flip and of the last one.
        std::array<unsigned, mostImages - 1> between{}; // The same for further generated images.
        bool operator==(const Cuts &) const = default;
        // In the order of the flips, with `images` generated ones.
        unsigned &flip(unsigned i, unsigned images) { return !i ? generated : i == images ? real : between[i - 1]; }
    };

    // The scene arrived before the first flip. Equal parts without an idle GPU, then the
    // earliest flips. `shortest` is the least time per image, `rest` the work between two scenes,
    // `beside` how long the generated image takes elsewhere: without a scene to work on, the queue idles.
    Cuts early(unsigned count, uint64_t shortest, uint64_t rest, uint64_t beside, uint64_t now, unsigned images = 1) {
        const auto &sum = sums(count, now);
        struct Choice {
            Cuts cuts;
            uint64_t longest; // Time between two flips.
        };
        const auto choice = [&](unsigned a, unsigned b) {
            Choice c{{a, b}, sum.back() + rest + std::max(beside, sum[a]) - sum[b]};
            auto last = sum[a];
            for (unsigned i = 1; i <= images; ++i) {
                if (i < images) { // The cut next to an equal share.
                    const auto share = sum[a] + (sum[b] - sum[a]) * i / images;
                    auto at = std::ranges::lower_bound(sum, share);
                    if (at != sum.begin() && share - at[-1] < *at - share) --at;
                    c.cuts.between[i - 1] = unsigned(at - sum.begin());
                }
                const auto next = sum[c.cuts.flip(i, images)];
                c.longest = std::max(c.longest, next - last);
                last = next;
            }
            return c;
        };
        // XeSS must finish before the midpoint can flip. Work that fits beside it
        // costs no extra time and leaves less scene between the real flip and the next midpoint.
        unsigned overlap = 0;
        if (newest && beside && images == 1)
            while (overlap < count && sum[overlap + 1] <= beside) ++overlap;
        // With one XeSS midpoint the next generation waits for this scene. A tail
        // after the real flip delays the next midpoint whenever the layout changes.
        const auto finish = beside && images == 1 ? count : 0u;
        auto best = choice(overlap, std::max({overlap, count / 2, finish}));
        for (unsigned a = overlap; a <= count; ++a)
            for (unsigned b = std::max(a, finish); b <= count; ++b)
                if (const auto c = choice(a, b); c.longest < best.longest) best = c;
        // Beyond that, take the first cut that costs at most 3 % of the frame rate.
        const auto enough = std::max(shortest, best.longest + best.longest / 32);
        for (unsigned a = overlap; a < best.cuts.generated; ++a)
            for (unsigned b = std::max(a, finish); b <= count; ++b)
                if (const auto c = choice(a, b); c.longest <= enough && (best.cuts.generated != a || c.longest < best.longest)) best = c;
        return best.cuts;
    }

    // `sent` flips are out: as much as fits before the next one, and before each one that follows `step` later. Also for
    // several images of a generator that works beside the queue: it starts on a scene when that is complete.
    Cuts late(unsigned count, uint64_t remaining, uint64_t now, uint64_t step = 0, unsigned images = 1, unsigned sent = 1) {
        if (!newest) return {};
        const auto &sum = sums(count, now);
        Cuts cuts{};
        for (unsigned i = sent, b = 0; i <= images; ++i) {
            // Each piece starts after its flip. Time left idle before that flip is gone.
            const auto first = b;
            const auto budget = i == sent ? remaining : step;
            // In an unmeasured layout the upscale may now include lighting. Give
            // it a separate slot from geometry while there is a flip to spare.
            const auto end = &sum == &guess && images > 1 && i < images && count > first + 3 ? count - 3 : count;
            while (b < end && sum[b + 1] - sum[first] <= budget) ++b;
            // A buffer longer than a full interval must run alone, not inflate every interval.
            if (b == first && b < count && i != sent && step) ++b;
            cuts.flip(i, images) = b;
        }
        return cuts;
    }

    // After the XeSS 2x copy is queued, work after the real flip delays the
    // next input. Minimize the worst overrun, including that third interval.
    Cuts queuedPair(unsigned count, uint64_t remaining, uint64_t step, bool sent, uint64_t now) {
        if (!newest) return {};
        const auto &sum = sums(count, now);
        const auto over = [](uint64_t cost, uint64_t room) { return cost > room ? cost - room : 0; };
        Cuts best{};
        auto worst = sum.back();
        for (unsigned a = 0; a <= (sent ? 0u : count); ++a) {
            const auto first = over(sum[a], remaining);
            if (first >= worst) break;
            for (unsigned b = a; b <= count; ++b) {
                const auto middle = over(sum[b] - sum[a], sent ? remaining : step);
                if (middle >= worst) break;
                const auto delay = std::max({first, middle, sum.back() - sum[b]});
                if (delay < worst) {
                    best = {a, b};
                    worst = delay;
                }
            }
        }
        return best;
    }

    // Alternate layouts recur within a few samples. After a turn the same count
    // may instead include a single combined lighting and upscale command.
    bool fresh(unsigned count, uint64_t now) const {
        return !table[count].sum.empty() && now - table[count].time < 3 * samplePeriod;
    }

    void measure(unsigned count, std::span<const uint64_t> ticks, Cuts cuts, uint64_t now) {
        if (!count || count > limit || !std::ranges::is_sorted(ticks)) return;
        std::vector<uint64_t> sum(count + 1);
        size_t t = 0;
        for (unsigned i = 0; i < count; ++i) {
            // A piece starts with a timestamp of its own, behind the wait for the flip.
            if (i && (i == cuts.generated || i == cuts.real || std::ranges::find(cuts.between, i) != cuts.between.end())) ++t;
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

// Only the thread presenting these images advances the clock. The next game
// present waits for that thread before either resetting or reusing it.
struct Cadence {
    using Clock = std::chrono::steady_clock;
    Clock::time_point ready{}, real{};
    Clock::duration spacing{}, jitter{};
    int refresh{}, flips{2}; // Per rendered image, with its own.
    bool overlapped{};

    // The least time per image. Leave 2% headroom below the VRR ceiling.
    Clock::duration shortest() const {
        using namespace std::chrono;
        return refresh ? duration_cast<Clock::duration>(duration<double>(1.0 / (0.98 * refresh))) : Clock::duration::zero();
    }

    // Of the first of these generated images.
    Clock::time_point generatedDeadline(Clock::time_point now, int hz, unsigned images = 1) {
        using namespace std::chrono;
        const int before = std::exchange(flips, int(images) + 1);
        if (before != flips) spacing = spacing * before / flips;
        const auto elapsed = now - ready;
        ready = now;
        const bool changed = std::exchange(refresh, hz) != hz;
        const auto minimum = shortest();
        if (changed || elapsed > std::max(2 * flips * spacing, Clock::duration(milliseconds(80)))) {
            real = {};
            spacing = jitter = {};
        }
        if (real == Clock::time_point{}) {
            if (!spacing.count()) spacing = std::max(minimum, std::min(elapsed, Clock::duration(milliseconds(16))) / flips);
            return now;
        }

        // Follow the GPU's period, not our own paced output. Aim to have
        // the copies ready a little early so small RT spikes don't move the presents.
        const auto lead = overlapped ? Clock::duration::zero() : std::min(spacing / 2, milliseconds(1) + jitter);
        const auto phase = now + lead - (real + spacing);
        const auto periodError = elapsed - flips * spacing;
        spacing += std::clamp((periodError + phase) / (6 * flips), -spacing / 16, spacing / 16);
        spacing = std::max(minimum, std::min(spacing, Clock::duration(milliseconds(50)) / flips));
        return std::max(now, real + spacing);
    }

    Clock::time_point handoff(Clock::time_point start, Clock::time_point end) {
        // Budget downstream work for all images. Decay the peak rather than
        // adding latency for late GPU frames or a missed scheduler wake-up.
        jitter = std::max(jitter * 127 / 128, std::min(flips * (end - start), Clock::duration(std::chrono::milliseconds(3))));
        // An overlay draws before the driver sees the image, but a blocking
        // present must not make us wait an entire extra refresh.
        return std::min(end, start + spacing / 4);
    }

    // Of the flip after a generated one. `before`: when the flip in front of that one was.
    Clock::time_point nextDeadline(Clock::time_point generated, Clock::time_point before) const {
        auto interval = spacing;
        if (before != Clock::time_point{})
            interval += std::clamp((generated - before - spacing) / 2, Clock::duration::zero(), spacing / 16);
        return generated + interval;
    }
};
} // namespace sotr
