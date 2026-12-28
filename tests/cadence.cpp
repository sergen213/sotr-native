#include "../cadence.hpp"
#include <cstdio>

namespace {
using sotr::SceneSplit;
// The timestamps of a scene cut like this, with a long wait of the GPU at both flips.
std::vector<uint64_t> play(std::span<const uint64_t> costs, SceneSplit::Cuts cuts) {
    std::vector<uint64_t> ticks{50000};
    for (unsigned i = 0; i < costs.size(); ++i) {
        if (i && (i == cuts.generated || i == cuts.real || i == cuts.between[0] || i == cuts.between[1])) ticks.push_back(ticks.back() + 7000);
        ticks.push_back(ticks.back() + costs[i]);
    }
    return ticks;
}
uint64_t sum(std::span<const uint64_t> costs, unsigned from, unsigned to) {
    uint64_t total = 0;
    for (unsigned i = from; i < to; ++i) total += costs[i];
    return total;
}
bool splits() {
    // Seven buffers of the game, the upscaler in the last but one, and frame generation behind them.
    // Cutting by number put nearly all work on one side and halved the frame rate.
    const uint64_t light[]{600, 700, 900, 800, 1000, 5500, 200, 3000};
    SceneSplit split;
    auto cuts = split.early(8, 0, 150, 0, 0);
    split.measure(8, play(light, cuts), cuts, 0);
    cuts = split.early(8, 0, 150, 0, 1);
    const auto between = sum(light, cuts.generated, cuts.real), whole = sum(light, 0, 8) + 150;
    if (std::max(between, whole - between) > whole * 53 / 100) {
        std::fprintf(stderr, "Uneven halves: %llu of %llu\n", static_cast<unsigned long long>(between), static_cast<unsigned long long>(whole));
        return false;
    }
    // With room below the display's limit nothing may delay the pair.
    cuts = split.early(8, 9000, 150, 0, 1);
    if (cuts.generated || std::max(sum(light, 0, cuts.real), whole - sum(light, 0, cuts.real)) > 9000) {
        std::fputs("Delayed the pair without need\n", stderr);
        return false;
    }
    // XeSS works on the image beside the queue. Without enough scene in front of the flip the queue would idle.
    cuts = split.early(8, 0, 150, 2500, 1);
    if (cuts.real != 8 || sum(light, cuts.generated, cuts.real) > 9000) {
        std::fputs("Carried scene work past the real flip into the next XeSS pair\n", stderr);
        return false;
    }
    if (sum(light, 0, cuts.generated) + whole * 4 / 100 < 2500) {
        std::fputs("Left the queue idle while XeSS works\n", stderr);
        return false;
    }
    // XeSS still needs 2.5 ms. Overlap the first three commands even when the display
    // leaves enough time to put them all behind the generated flip.
    cuts = split.early(8, 12000, 150, 2500, 1);
    if (cuts.generated != 3 || sum(light, cuts.generated, cuts.real) > 12000) {
        std::fputs("Wasted the wait for the XeSS midpoint\n", stderr);
        return false;
    }
    // With a queued midpoint, filling only the time left before each flip can
    // put the entire upscale after the real image, delaying the next pair.
    cuts = split.queuedPair(8, 750, 6500, false, 1);
    if (sum(light, 0, cuts.generated) > 750 + 3200 || sum(light, cuts.generated, cuts.real) > 6500 + 3200 ||
        sum(light, cuts.real, 8) > 3200) {
        std::fputs("One flip absorbed the whole overrun of a late scene\n", stderr);
        return false;
    }
    cuts = split.queuedPair(8, 6500, 6500, true, 1);
    if (cuts.generated || cuts.real != 6) {
        std::fputs("Late scene reused an elapsed midpoint or delayed the next pair\n", stderr);
        return false;
    }
    // More geometry buffers than ever measured: the upscaler stays in the last but two.
    const auto more = split.early(12, 0, 150, 0, 1);
    if (more.real != 11 && more.real != 10) {
        std::fprintf(stderr, "Lost the end of the scene: %u of 12\n", more.real);
        return false;
    }
    // A scene that arrives late gets only what fits before the real image.
    if (split.late(8, 2300, 1) != SceneSplit::Cuts{0, 3} || split.late(8, 500, 1).real) {
        std::fputs("Late scene missed the remaining time\n", stderr);
        return false;
    }
    // Clocks that run backwards say nothing.
    auto broken = play(light, cuts);
    broken[3] = 0;
    split.measure(8, broken, cuts, 2);
    if (split.late(8, 2300, 2) != SceneSplit::Cuts{0, 3} || !split.fresh(8, 2) || split.fresh(8, 5000) || split.fresh(12, 2)) {
        std::fputs("Invalid timestamps or old costs replaced a valid measurement\n", stderr);
        return false;
    }
    // Every cut must read back the same costs, also with empty pieces.
    for (unsigned a = 0; a <= 8; ++a)
        for (unsigned b = a; b <= 8; ++b) {
            SceneSplit fresh;
            fresh.measure(8, play(light, {a, b}), {a, b}, 0);
            if (fresh.late(8, sum(light, 0, 5), 0).real != 5) {
                std::fprintf(stderr, "Costs shifted with cuts %u and %u\n", a, b);
                return false;
            }
        }
    return true;
}
// Three generated images: four flips in front of and between the pieces of a scene.
bool pieces() {
    const auto fail = [](const char *what) { return std::fprintf(stderr, "Several images: %s\n", what), false; };
    std::vector<uint64_t> costs(40, 200);
    costs[30] = 2600; // Ray tracing cannot be cut.
    costs[38] = 1500;
    const auto whole = sum(costs, 0, 40) + 150;
    const auto longest = [&](SceneSplit::Cuts c) {
        uint64_t result = whole + sum(costs, 0, c.generated) - sum(costs, 0, c.real);
        for (unsigned i = 1; i <= 3; ++i) result = std::max(result, sum(costs, c.flip(i - 1, 3), c.flip(i, 3)));
        return result;
    };
    SceneSplit split;
    auto cuts = split.early(40, 0, 150, 0, 0, 3);
    if (!(cuts.generated <= cuts.between[0] && cuts.between[0] <= cuts.between[1] && cuts.between[1] <= cuts.real)) return fail("flips out of order");
    split.measure(40, play(costs, cuts), cuts, 0);
    cuts = split.early(40, 0, 150, 0, 1, 3);
    if (longest(cuts) > whole * 30 / 100) return fail("a flip waits behind a long piece");
    if (split.early(40, whole, 150, 0, 1, 3).generated) return fail("delayed without need");
    // XeSS starts when the scene is complete, so it goes in front of the first flips that have room for it.
    if (const auto c = split.late(40, 4000, 1, 4000, 3, 0); c != SceneSplit::Cuts{20, 40, {30, 38}}) return fail("unused time carried across a flip");
    // A late first flip leaves only one millisecond. The next slot cannot borrow the unused 900 us.
    const uint64_t uneven[]{100, 3500, 1200, 4800, 300};
    SceneSplit staggered;
    staggered.measure(5, play(uneven, {}), {}, 0);
    if (staggered.late(5, 1000, 1, 4000, 3, 0) != SceneSplit::Cuts{1, 4, {2, 3}}) return fail("work crosses a generated image deadline");
    if (staggered.late(5, 5000, 1, 4000, 3, 0) != SceneSplit::Cuts{3, 5, {4, 5}}) return fail("long buffer not isolated");
    // Two flips are out. The next one is 700 away, and the last one 1000 behind it.
    if (split.late(40, 700, 1, 1000, 3, 2) != SceneSplit::Cuts{0, 8, {0, 3}}) return fail("a late scene missed the remaining time");
    if (split.late(40, 700, 1, 1000, 3, 3) != SceneSplit::Cuts{0, 3}) return fail("a scene behind the last generated flip");
    // On the first frame of a new layout the old estimate can fit the upscale
    // with geometry. In reality they would miss the second generated flip.
    SceneSplit turn;
    const uint64_t separate[]{700, 1500, 600, 3100, 20, 1800, 170, 310};
    turn.measure(8, play(separate, {}), {}, 0);
    const auto cold = turn.late(6, 2400, 1, 6400, 3, 0);
    if (cold.between[0] != 3 || cold.between[1] != 6) return fail("crowded a newly combined upscale");
    // A returning buffer count can have the lighting and upscale merged into one command now.
    const uint64_t merged[]{100, 3500, 1200, 2200, 300};
    staggered.measure(5, play(merged, {}), {}, 60);
    if (staggered.late(5, 4800, 61, 2500, 3, 0).between[0] != 5) return fail("reused a stale scene layout");
    // Any cuts read back the same costs.
    for (const SceneSplit::Cuts c : {SceneSplit::Cuts{0, 9, {0, 4}}, {3, 3, {3, 3}}, {2, 40, {7, 7}}, {0, 0, {}}, {40, 40, {40, 40}}, {1, 39, {2, 31}}}) {
        SceneSplit fresh;
        fresh.measure(40, play(costs, c), c, 0);
        if (fresh.late(40, sum(costs, 0, 33), 0).real != 33) return fail("costs shifted");
    }
    // The most buffers there can be, on every frame of the game's thread.
    const auto start = std::chrono::steady_clock::now();
    split.early(SceneSplit::limit, 0, 150, 0, 1, 3);
    if (std::chrono::steady_clock::now() - start > std::chrono::milliseconds(5)) return fail("the cuts take too long");
    return true;
}
// Even flips with one to three generated images, below and at the display's limit, with uneven renders.
bool flips() {
    using namespace std::chrono_literals;
    using Clock = sotr::Cadence::Clock;
    for (int hz : {0, 60, 120, 160, 240, 480})
        for (int images = 1; images <= 3; ++images)
            for (auto period : {12ms, 20ms, 33ms}) {
                sotr::Cadence cadence;
                auto arrival = Clock::time_point{1s};
                Clock::time_point due[4], before{};
                for (int i = 0; i < 400; ++i) {
                    // At the limit of the display the scene waits for it.
                    arrival = std::max(arrival + period + (i % 2 ? 600us : -600us), cadence.real);
                    due[0] = cadence.generatedDeadline(arrival, hz, unsigned(images));
                    before = cadence.real;
                    for (int k = 0; k < images; ++k) {
                        due[k + 1] = cadence.nextDeadline(due[k], before);
                        before = due[k];
                    }
                    const auto shortest = cadence.shortest();
                    const auto even = std::max<Clock::duration>(shortest, Clock::duration(period) / (images + 1));
                    if (i > 200)
                        for (int k = 0; k <= images; ++k) {
                            const auto gap = due[k] - (k ? due[k - 1] : cadence.real);
                            if (gap < shortest || std::chrono::abs(gap - even) > 300us || (even > shortest && due[0] - arrival > 3ms)) {
                                std::fprintf(stderr, "%d images at %d Hz: gap %d is %.2f instead of %.2f ms, %.2f ms after the scene\n", images, hz, k,
                                             std::chrono::duration<double, std::milli>(gap).count(), std::chrono::duration<double, std::milli>(even).count(),
                                             std::chrono::duration<double, std::milli>(due[0] - arrival).count());
                                return false;
                            }
                        }
                    cadence.real = due[images];
                }
            }
    // Fewer images for a moment, when the display has none to spare: the period stays.
    sotr::Cadence cadence;
    auto arrival = Clock::time_point{1s};
    for (int i = 0; i < 200; ++i) {
        const unsigned images = i % 50 == 49 ? 1 : 3;
        arrival += 24ms;
        const auto first = cadence.generatedDeadline(arrival, 240, images);
        if (i > 100 && std::chrono::abs(cadence.spacing * (images + 1) - 24ms) > 1ms) {
            std::fprintf(stderr, "Another number of images upset the rhythm at frame %d\n", i);
            return false;
        }
        cadence.real = first + images * cadence.spacing;
    }
    return true;
}
} // namespace

int main() {
    using namespace std::chrono_literals;
    using Clock = sotr::Cadence::Clock;
    sotr::Cadence cadence;
    auto now = Clock::time_point{1s};
    // Alternate 14.8 and 17.2 ms renders. Both halves should settle near
    // 8 ms without hiding the jitter behind an extra frame of latency.
    for (int i = 0; i < 120; ++i) {
        now += i % 2 ? 14800us : 17200us;
        const auto generated = cadence.generatedDeadline(now, 160);
        const auto real = cadence.nextDeadline(generated, cadence.real);
        if (i > 40 && (generated < now || generated - now > 3ms ||
                       std::chrono::abs(generated - cadence.real - 8ms) > 200us ||
                       std::chrono::abs(real - generated - 8ms) > 200us)) {
            std::fprintf(stderr, "Uneven frame pair or excessive queuing at pair %d\n", i);
            return 1;
        }
        cadence.real = real;
    }

    // A faster scene must recover to just below 160 Hz, not stay at 125 Hz.
    for (int i = 0; i < 30; ++i) {
        now = std::max(now + 10ms, cadence.real);
        const auto generated = cadence.generatedDeadline(now, 160);
        const auto real = cadence.nextDeadline(generated, cadence.real);
        if (generated - cadence.real < 6250us || real - generated < 6250us ||
            (i == 29 && real - cadence.real > 13ms)) {
            std::fputs("Refresh ceiling or recovery failed\n", stderr);
            return 1;
        }
        cadence.real = real;
    }

    // Time in the overlay must not be deducted from the generated frame's
    // display time, but a blocked swapchain should not cost another refresh.
    auto start = cadence.generatedDeadline(cadence.real + 5ms, 160);
    auto shown = cadence.handoff(start, start + 1400us);
    if (cadence.nextDeadline(shown, cadence.real) - (start + 1400us) < 6250us ||
        cadence.handoff(start, start + 20ms) - start > 2ms) {
        std::fputs("Overlay or swapchain wait distorted the midpoint\n", stderr);
        return 1;
    }

    sotr::Cadence capped;
    auto midpoint = capped.generatedDeadline(Clock::time_point{1s}, 60);
    if (capped.nextDeadline(midpoint, capped.real) - midpoint < 16666us) {
        std::fputs("Overlapping GPU work bypassed the refresh ceiling\n", stderr);
        return 1;
    }
    // A busy queue is not a substitute for time between calls to present.
    // Keep both halves even through a drop from 48 to 40 real FPS.
    sotr::Cadence loaded;
    auto arrival = Clock::time_point{1s};
    for (int i = 0; i < 180; ++i) {
        const auto interval = i < 90 ? 10400us : 12500us;
        arrival += 2 * interval;
        loaded.overlapped = true;
        const auto generated = loaded.generatedDeadline(arrival, 160);
        const auto real = loaded.nextDeadline(generated, loaded.real);
        if (i % 90 > 45 && (std::chrono::abs(real - generated - interval) > 200us ||
                            std::chrono::abs(generated - loaded.real - interval) > 200us)) {
            std::fputs("Rendering the next scene distorted the presentation intervals\n", stderr);
            return 1;
        }
        loaded.real = real;
    }

    if (!splits() || !pieces() || !flips()) return 1;

    // A sustained 20 FPS render must settle at a 25 ms half-period,
    // not continually reset the timer as if coming out of a loading screen.
    sotr::Cadence slow;
    for (int i = 1; i <= 60; ++i) {
        auto g = slow.generatedDeadline(Clock::time_point{50ms * i}, 160);
        slow.real = slow.nextDeadline(g, slow.real);
        if (i > 45 && std::chrono::abs(slow.real - g - 25ms) > 300us) {
            std::fputs("Slow rendering repeatedly reset the frame clock\n", stderr);
            return 1;
        }
    }

    now += 250ms;
    const auto resumed = cadence.generatedDeadline(now, 160);
    if (resumed != now || cadence.nextDeadline(resumed, cadence.real) - resumed > 10ms) {
        std::fputs("Repeated a stall on resume\n", stderr);
        return 1;
    }
}
