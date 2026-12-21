#include "../cadence.hpp"
#include <cstdio>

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

    // A nearly 10 ms lighting pass sits in a 22 ms render. Counting
    // command buffers rather than GPU time puts both flips on the same side.
    sotr::FrameBatch batch;
    sotr::FrameBatch::Times ticks{};
    for (unsigned i = 0, j = 0; i <= batch.samples; ++i) {
        ticks[j++] = 50000 + i * 500 + (i > 14 ? 10000 : 0) + (i > 9 ? 3000 : 0) + (i > 20 ? 5000 : 0);
        if (i == 9 || i == 20) {
            ticks[j] = ticks[j - 1] + (i == 9 ? 3000 : 5000);
            ++j;
        }
    }
    batch.measure(ticks, {9, 20});
    const auto middle = batch.cost[batch.early.real] - batch.cost[batch.early.generated];
    if (batch.early.generated > 14 || batch.early.real <= 14 || batch.early.real >= batch.samples ||
        middle < 10500 || middle > 11500 || batch.late(11000).real != 14 ||
        batch.late(1000).real != 2 || batch.late(300).real) {
        std::fputs("Scene or late submit missed the actual remaining GPU budget\n", stderr);
        return 1;
    }
    ticks[9] = 0;
    batch.measure(ticks, {9, 20});
    if (batch.late(11000).real != 14) {
        std::fputs("Invalid GPU timestamp replaced a valid schedule\n", stderr);
        return 1;
    }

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
