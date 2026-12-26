#include "../cadence.hpp"
#include <cstdio>

namespace {
using sotr::SceneSplit;
// The timestamps of a scene cut like this, with a long wait of the GPU at both flips.
std::vector<uint64_t> play(std::span<const uint64_t> costs, SceneSplit::Cuts cuts) {
    std::vector<uint64_t> ticks{50000};
    for (unsigned i = 0; i < costs.size(); ++i) {
        if (i && (i == cuts.generated || i == cuts.real)) ticks.push_back(ticks.back() + 7000);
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
    if (sum(light, 0, cuts.generated) + whole * 4 / 100 < 2500) {
        std::fputs("Left the queue idle while XeSS works\n", stderr);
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
        const auto real = cadence.realDeadline(generated);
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
        const auto real = cadence.realDeadline(generated);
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
    if (cadence.realDeadline(shown) - (start + 1400us) < 6250us ||
        cadence.handoff(start, start + 20ms) - start > 2ms) {
        std::fputs("Overlay or swapchain wait distorted the midpoint\n", stderr);
        return 1;
    }

    sotr::Cadence capped;
    auto midpoint = capped.generatedDeadline(Clock::time_point{1s}, 60);
    if (capped.realDeadline(midpoint) - midpoint < 16666us) {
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
        const auto real = loaded.realDeadline(generated);
        if (i % 90 > 45 && (std::chrono::abs(real - generated - interval) > 200us ||
                            std::chrono::abs(generated - loaded.real - interval) > 200us)) {
            std::fputs("Rendering the next scene distorted the presentation intervals\n", stderr);
            return 1;
        }
        loaded.real = real;
    }

    if (!splits()) return 1;

    // A sustained 20 FPS render must settle at a 25 ms half-period,
    // not continually reset the timer as if coming out of a loading screen.
    sotr::Cadence slow;
    for (int i = 1; i <= 60; ++i) {
        auto g = slow.generatedDeadline(Clock::time_point{50ms * i}, 160);
        slow.real = slow.realDeadline(g);
        if (i > 45 && std::chrono::abs(slow.real - g - 25ms) > 300us) {
            std::fputs("Slow rendering repeatedly reset the frame clock\n", stderr);
            return 1;
        }
    }

    now += 250ms;
    const auto resumed = cadence.generatedDeadline(now, 160);
    if (resumed != now || cadence.realDeadline(resumed) - resumed > 10ms) {
        std::fputs("Repeated a stall on resume\n", stderr);
        return 1;
    }
}
