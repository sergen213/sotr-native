#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace sotr {
// Decides when a block of transient memory changes its size, once per frame.
struct Sizing {
    static constexpr uint64_t step = 16ull << 20;
    static constexpr uint32_t trend = 120, patience = 1800, hurry = 120, retry = 600, rest = 60;
    uint64_t start{}, size{}, recent{};
    uint32_t above{}, age{}, pause{};

    // The wanted size, or zero to keep the block. Under pressure other programs or
    // the game need the memory: give back sooner, and more than the starting size.
    uint64_t next(uint64_t bytes, uint64_t most, bool urgent, bool pressure) {
        // Whole steps only, or a limit that moves a little would resize in every frame.
        const auto roomy = [&](uint64_t n) {
            return std::min(most / step * step, std::max(pressure ? step : start, (n + n / (pressure ? 8 : 4) + step - 1) / step * step));
        };
        recent = std::max(recent, bytes);
        if (pause) --pause;
        if (bytes > size) {
            age = 0;
            const auto target = roomy(bytes);
            if ((++above < trend && !urgent) || pause || target <= size) return 0;
            return target;
        }
        above = 0;
        if (++age < (pressure ? hurry : patience) || pause) return 0;
        const auto target = roomy(recent);
        age = 0;
        recent = bytes;
        return target + (pressure ? step : target / 4) <= size ? target : 0;
    }
    void resized(uint64_t bytes) {
        size = bytes;
        above = age = 0;
        recent = 0;
        pause = std::max(pause, rest);
    }
    void failed() { pause = retry; }
};

struct StreamShare {
    uint32_t needed{}, weight{}, bytes{}; // Triangles, and the bytes of one.
};
constexpr uint32_t streamMargin(uint32_t needed) { return needed ? needed / 4 + 8192 : 0; }
// Divide the capture memory. Every stream first gets what it recently needed, then
// room for the next frame, the nearest cascade first. The rest is shared by weight
// for sudden changes. Solids of cascade i sit at i, its cutouts at i + N / 2.
// Capacities are multiples of 16 triangles.
template <size_t N>
void shareStreams(uint64_t room, uint64_t triangles, uint64_t cutouts, const StreamShare (&streams)[N], uint32_t (&capacity)[N]) {
    constexpr auto half = N / 2;
    uint64_t weights = 0, weightBytes = 0;
    const auto grant = [&](size_t i, uint64_t count) {
        const auto& s = streams[i];
        count = std::min({count, room / s.bytes, triangles});
        if (i >= half) count = std::min(count, cutouts);
        count &= ~15ull;
        capacity[i] += uint32_t(count);
        room -= count * s.bytes;
        triangles -= count;
        if (i >= half) cutouts -= count;
    };
    for (size_t i = 0; i < N; ++i) {
        capacity[i] = 0;
        weights += streams[i].weight;
        weightBytes += uint64_t(streams[i].weight) * streams[i].bytes;
    }
    for (const bool margin : {false, true})
        for (size_t i = 0; i < N; ++i) {
            const auto k = i / 2 + i % 2 * half;
            const auto needed = streams[k].needed;
            if (streams[k].weight) grant(k, (uint64_t(margin ? streamMargin(needed) : needed) + 15) & ~15ull);
        }
    if (!weights) return;
    const auto unit = std::min(room / weightBytes, triangles / weights);
    for (size_t i = 0; i < N; ++i)
        if (streams[i].weight) grant(i, unit * streams[i].weight);
}
} // namespace sotr
