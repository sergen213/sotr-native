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

    now += 250ms;
    const auto resumed = cadence.generatedDeadline(now, 160);
    if (resumed != now || cadence.realDeadline(resumed) - resumed > 10ms) {
        std::fputs("Repeated a stall on resume\n", stderr);
        return 1;
    }
}
