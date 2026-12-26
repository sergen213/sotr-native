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
    // earliest flips. `shortest` is the least time per image, `rest` the work between two scenes.
    Cuts early(unsigned count, uint64_t shortest, uint64_t rest, uint64_t now, unsigned images = 1) {
        const auto &sum = sums(count, now);
        struct Choice {
            Cuts cuts;
            uint64_t longest; // Time between two flips.
        };
        const auto choice = [&](unsigned a, unsigned b) {
            Choice c{{a, b}, sum.back() + rest + sum[a] - sum[b]};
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
        auto best = choice(0, count / 2);
        for (unsigned a = 0; a <= count; ++a)
            for (unsigned b = a; b <= count; ++b)
                if (const auto c = choice(a, b); c.longest < best.longest) best = c;
        // Every buffer in front of the first flip delays all images: take the
        // first cut that costs at most 3 % of the frame rate, or nothing below the display's limit.
        const auto enough = std::max(shortest, best.longest + best.longest / 32);
        for (unsigned a = 0; a < best.cuts.generated; ++a)
            for (unsigned b = a; b <= count; ++b)
                if (const auto c = choice(a, b); c.longest <= enough && (best.cuts.generated != a || c.longest < best.longest)) best = c;
        return best.cuts;
    }

    // The same for one image of XeSS, which it makes beside the queue in `beside`, but only when the scene is complete.
    // The game sends its next scene `pause` after the rendered image, and until then the GPU only has what is left of
    // this one. Of the cuts with the shortest time between two flips the one that completes the scene first.
    Cuts complete(unsigned count, uint64_t shortest, uint64_t rest, uint64_t beside, uint64_t pause, uint64_t now) {
        const auto &sum = sums(count, now);
        const auto longest = [&](unsigned a, unsigned b) {
            const auto between = sum[b] - sum[a], left = sum[count] - sum[b];
            // XeSS has until the next generated flip: one time, two or three from the flip in front of the last piece on.
            const auto answer = left ? left + rest + beside : between ? (between + rest + beside) / 2 : (sum[a] + rest + beside) / 3;
            return std::max({shortest, between, std::max(left + rest, pause) + sum[a], answer});
        };
        auto best = longest(0, count);
        for (unsigned a = 0; a <= count; ++a)
            for (unsigned b = a; b <= count; ++b) best = std::min(best, longest(a, b));
        const auto enough = best + best / 50;
        if (longest(count, count) <= enough) return {count, count};
        for (unsigned b = count;; --b)
            for (unsigned a = 0; a <= b; ++a)
                if (longest(a, b) <= enough) return {a, b};
    }

    // `sent` flips are out: as much as fits before the next one, and before each one that follows `step` later. Also for
    // several images of a generator that works beside the queue: it starts on a scene when that is complete.
    Cuts late(unsigned count, uint64_t remaining, uint64_t now, uint64_t step = 0, unsigned images = 1, unsigned sent = 1) {
        if (!newest) return {};
        const auto &sum = sums(count, now);
        Cuts cuts{};
        for (unsigned i = sent, b = 0; i <= images; ++i, remaining += step) {
            while (b < count && sum[b + 1] <= remaining) ++b;
            cuts.flip(i, images) = b;
        }
        return cuts;
    }

    // The longest single buffer.
    uint64_t longest(unsigned count, uint64_t now) {
        const auto &sum = sums(count, now);
        uint64_t result = 0;
        for (unsigned i = 0; i < count; ++i) result = std::max(result, sum[i + 1] - sum[i]);
        return result;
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
