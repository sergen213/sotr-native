#include "../sizing.hpp"
#include <cstdio>
#include <cstdlib>

using namespace sotr;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #x); std::exit(1); } } while (0)
constexpr uint64_t mb = 1ull << 20, plenty = 4096 * mb;

int main() {
    Sizing s;
    const auto resize = [&](uint64_t bytes) {
        s.resized(bytes);
        s.pause = 0;
    };
    s.start = 256 * mb;
    resize(256 * mb);
    // One heavy frame is no reason to grow, a trend is.
    CHECK(!s.next(300 * mb, plenty, false, false));
    CHECK(!s.next(100 * mb, plenty, false, false));
    uint64_t grown = 0;
    for (uint32_t i = 0; i < Sizing::trend; ++i) {
        CHECK(!grown);
        grown = s.next(300 * mb, plenty, false, false);
    }
    CHECK(grown >= 375 * mb && grown < 400 * mb);
    // Frames that already lose casters cannot wait, but the budget holds.
    CHECK(s.next(600 * mb, plenty, true, false) >= 750 * mb);
    CHECK(s.next(600 * mb, 500 * mb, true, false) == 496 * mb);
    resize(496 * mb);
    CHECK(!s.next(600 * mb, 500 * mb, true, false));
    // A limit that creeps up must not resize in every frame, nor two urgent demands in a row.
    uint32_t resizes = 0;
    for (uint64_t i = 0; i < 1000; ++i)
        if (const auto size = s.next(600 * mb, 500 * mb + i * mb / 10, true, false)) s.resized(size), ++resizes;
    CHECK(resizes >= 4 && resizes <= 7);
    // No retry in every frame after a failed allocation.
    s.failed();
    CHECK(!s.next(600 * mb, plenty, true, false));

    // Shrinking takes half a minute without need, and never goes below the start.
    s.pause = 0;
    resize(1024 * mb);
    uint32_t frames = 0;
    uint64_t less = 0;
    while (!less && frames < 10000) less = s.next(++frames == 10 ? 400 * mb : 50 * mb, plenty, false, false);
    CHECK(frames == Sizing::patience && less >= 500 * mb && less < 520 * mb);
    frames = 0;
    less = 0;
    while (!less && frames < 10000) ++frames, less = s.next(50 * mb, plenty, false, false);
    CHECK(frames == Sizing::patience && less == 256 * mb);
    resize(256 * mb);
    for (int i = 0; i < 5000; ++i) CHECK(!s.next(50 * mb, plenty, false, false));
    // Unless the card is full.
    resize(256 * mb);
    less = 0;
    for (int i = 0; i < 200 && !less; ++i) less = s.next(50 * mb, plenty, false, true);
    CHECK(less == 64 * mb);
    // Then a block near its need stays.
    resize(208 * mb);
    for (int i = 0; i < 1000; ++i) CHECK(!s.next(180 * mb, plenty, false, true));

    // Cozumel: two crowded near cascades get the room that the third does not need.
    StreamShare cozumel[]{{1'400'000, 10, 48}, {2'600'000, 24, 48}, {0, 40, 48}, {180'000, 5, 96}, {450'000, 11, 96}, {0, 21, 96}};
    uint32_t capacity[6];
    shareStreams(400 * mb, 6'000'000, 4'000'000, cozumel, capacity);
    uint64_t bytes = 0;
    for (int i = 0; i < 6; ++i) {
        CHECK(capacity[i] >= cozumel[i].needed && capacity[i] % 16 == 0);
        bytes += uint64_t(capacity[i]) * cozumel[i].bytes;
    }
    CHECK(bytes <= 400 * mb && capacity[2] > 0);
    // Tight, but enough for what is needed: a margin near the camera must not cost casters far away.
    shareStreams(250 * mb, 6'000'000, 4'000'000, cozumel, capacity);
    for (int i = 0; i < 6; ++i) CHECK(capacity[i] >= cozumel[i].needed);
    // Too little for everything: the nearest cascade is complete.
    shareStreams(100 * mb, 6'000'000, 4'000'000, cozumel, capacity);
    CHECK(capacity[0] >= 1'400'000 && capacity[3] >= 180'000 && capacity[1] < 2'600'000 && !capacity[4]);
    // Limits hold, and a stream without weight stays closed.
    cozumel[2].weight = cozumel[5].weight = 0;
    shareStreams(4000 * mb, 1'000'000, 100'000, cozumel, capacity);
    CHECK(!capacity[2] && !capacity[5] && capacity[3] + capacity[4] <= 100'000);
    CHECK(capacity[0] + capacity[1] + capacity[3] + capacity[4] <= 1'000'000);
}
