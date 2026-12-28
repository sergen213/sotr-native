#include "../menu.hpp"
#include "../pairing.hpp"
#include "../render.hpp"
#include "../xess/latency.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <string_view>
#include <sys/mman.h>
#include <thread>
#include <vector>

// The pairing of frames, then latency.cpp itself inside a small stand-in for the game, the driver and Intel's DLL.
namespace {
std::atomic<int> failures;
void check(bool good, const char* what) {
    if (!good && failures++ < 20) std::printf("FAILED: %s\n", what);
}

// ---- The driver and the DLL
std::atomic<unsigned> choice{sotr::NoLatency};
std::mutex recording;
struct Sleeper { // What one Xell object was asked for.
    std::vector<uint32_t> sleeps;
    std::map<uint32_t, std::vector<int>> marks;
    bool retired;
};
std::map<const sotr::Xell*, Sleeper> asked;
unsigned driverInputs, driverPresents, driverOffs;
bool driverOn;
std::atomic<bool> asleep;
VKAPI_ATTR void VKAPI_CALL update(VkDevice, const VkAntiLagDataAMD* data) {
    std::lock_guard hold(recording);
    driverOn = data->mode == VK_ANTI_LAG_MODE_ON_AMD;
    if (!driverOn) ++driverOffs;
    else if (data->pPresentationInfo->stage == VK_ANTI_LAG_STAGE_INPUT_AMD) {
        ++driverInputs;
        check(!asleep, "Anti-Lag 2 and XeLL wait at the same time");
    } else ++driverPresents;
}
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL proc(VkDevice, const char* name) {
    return std::string_view(name) == "vkAntiLagUpdateAMD" ? reinterpret_cast<PFN_vkVoidFunction>(update) : nullptr;
}
} // namespace

extern "C" [[gnu::visibility("default")]] void SDL_PumpEvents() {}

namespace sotr {
bool knownGame() { return true; }
bool inGameplay() { return true; }
void sampleDisplayRefresh() {}
unsigned lowLatency() { return choice; }
void Xell::destroy() {}
int Xell::sleep(uint32_t frame) {
    {
        std::lock_guard hold(recording);
        check(!asked[this].retired, "a sleep after useXell() took it away");
        check(!driverOn, "a sleep while Anti-Lag 2 is on");
        asked[this].sleeps.push_back(frame);
        asleep = true;
    }
    std::this_thread::sleep_for(std::chrono::microseconds(100));
    std::lock_guard hold(recording);
    check(!asked[this].retired, "useXell() did not wait for a sleep");
    asleep = false;
    return 0;
}
int Xell::mark(uint32_t frame, Marker marker) {
    std::lock_guard hold(recording);
    check(!asked[this].retired, "a marker after useXell() took it away");
    asked[this].marks[frame].push_back(int(marker));
    return 0;
}
} // namespace sotr

namespace {
// Plays frames one letter at a time: s simulates and draws, l simulates without drawing, b begins to render the oldest
// that is not yet, f finishes it, p presents the oldest finished one. r stands for bf. e presents once more, d renders
// the oldest without a present.
struct Play {
    sotr::FramePairs pairs;
    struct Frame { uint32_t game, number; };
    std::deque<Frame> waiting, finished;
    std::vector<uint32_t> sleeps;
    uint32_t game = 700, last = 0, undrawn = 0; // The game counts from anywhere.
    Frame rendering{};
    int wrong = 0; // Presents with another number than their simulation.
    uint32_t simulate() {
        const auto number = pairs.simulate();
        check(!number || sleeps.empty() || number > sleeps.back(), "no number sleeps twice");
        if (number) sleeps.push_back(number);
        return number;
    }
    void begin() {
        rendering = waiting.front();
        waiting.pop_front();
        pairs.render(rendering.game);
        const auto first = pairs.submit();
        wrong += first && first != rendering.number;
        check(!pairs.submit(), "only the first submission begins a frame");
    }
    void present(uint32_t expected) {
        const auto closed = pairs.close(), number = pairs.present();
        check(number == last + 1 && (!closed || closed == number), "numbers count up by one");
        last = number;
        wrong += expected != number;
    }
    void run(std::string_view steps, int times = 1) {
        while (times--)
            for (const char step : steps) switch (step) {
                case 'l': undrawn = simulate(); break;
                case 's': {
                    const auto number = simulate();
                    waiting.push_back({++game, number ? number : undrawn});
                    undrawn = 0;
                    pairs.draw(game);
                    break;
                }
                case 'b': begin(); break;
                case 'd': begin(), pairs.finish(); break;
                case 'r': begin(); [[fallthrough]];
                case 'f': pairs.finish(), finished.push_back(rendering); break;
                case 'e': present(0); break;
                case 'p': present(finished.front().number), finished.pop_front();
            }
    }
    // Whether every sleep since then had the number after the one before.
    bool holes(size_t from) const {
        for (size_t i = from + 1; i < sleeps.size(); ++i)
            if (sleeps[i] != sleeps[i - 1] + 1) return true;
        return false;
    }
};
void pairing() {
    // The simulation runs ahead by nothing, a frame, two frames, and the next one begins to render before the present.
    const struct { const char *start, *steady; } speeds[]{{"", "srp"}, {"s", "srp"}, {"s", "rsp"}, {"ss", "rsp"}, {"ss", "srp"}, {"srsb", "spfb"}, {"srsb", "pfsb"}};
    for (const auto [start, steady] : speeds) {
        const auto settled = [&](const char* disturbance, const char* what) {
            Play play;
            play.run(start), play.run(steady, 20);
            play.run(disturbance), play.run(steady, sotr::FramePairs::patience + 6);
            play.wrong = 0;
            const auto from = play.sleeps.size();
            play.run(steady, 200);
            check(!play.wrong && !play.holes(from) && play.sleeps.size() == from + 200, what);
            if (play.wrong) std::printf("%d of 200 frames have the wrong number after \"%s\" in \"%s\"\n", play.wrong, disturbance, steady);
        };
        settled("", "the normal order");
        settled("l", "a loop that draws nothing");
        settled("e", "a present without a simulation");
        settled("eeeeeeeeee", "ten presents without a simulation");
        if (std::strchr(steady, 'b')) continue; // One is always in the render thread.
        settled("sd", "a frame that is not presented");
        settled("sdsdsd", "three frames that are not presented");
    }
    // Simulation, rendering and present drift against each other, but every frame is presented: no holes, never a wrong number.
    Play play;
    play.run("srp", 3);
    play.wrong = 0;
    const auto from = play.sleeps.size();
    constexpr const char* drift[]{"srp", "srsprp", "ssrsprprp", "lsrp", "srsbpfp", "srspbfp", "srsrpp", "srsbpfsbpfp"};
    for (int i = 0; i < 2000; ++i) play.run(drift[i * 7919 % 31 % std::size(drift)]);
    check(!play.wrong && !play.holes(from), "threads that drift against each other");
    // A loading screen draws without the main loop.
    for (int i = 0; i < 700; ++i) play.pairs.draw(++play.game), play.pairs.render(play.game), play.pairs.finish(), play.pairs.present();
    play.last += 700;
    play.run("srp");
    play.wrong = 0;
    const auto after = play.sleeps.size() - 1;
    play.run("srp", 50);
    check(!play.wrong && !play.holes(after), "after a loading screen");
}

// A main loop, a render thread that takes a frame when the display has room for it, and a GPU that is slower or faster.
void holding() {
    using namespace std::chrono;
    using Ms = duration<double, std::milli>;
    const auto play = [](double shortest, double gpu, double& waited) { // Returns the time per frame, both at the end.
        double loop = 0, taken = 0, queue = 0, start = 0;
        waited = 0;
        for (int i = 0; i < 3000; ++i) {
            const auto held = sotr::heldFrame(duration_cast<nanoseconds>(Ms(shortest)), duration_cast<nanoseconds>(Ms(queue)));
            const double work = 2 + (i * 37 % 11) * .1; // Simulation and draw lists.
            loop = std::max({loop + Ms(held).count(), loop + work, taken}); // The game's own wait: one frame may lie there.
            const double ready = loop + work;
            taken = std::max(ready, taken + std::max(shortest, gpu));
            queue = taken - ready;
            if (i == 1999) start = taken;
            if (i >= 2000) waited += queue / 1000;
        }
        return (taken - start) / 1000;
    };
    double waited;
    for (const double shortest : {4., 12.755, 19.13, 25.5, 51.}) {
        const double frame = play(shortest, 1, waited);
        check(frame < shortest * 1.001, "the display never waits for the main loop");
        check(waited > 1 && waited < 4, "a simulation hardly waits");
        for (const double slower : {1.01, 1.03, 1.2, 2.}) {
            const double busy = play(shortest, shortest * slower, waited);
            check(busy < shortest * slower * 1.001, "a GPU that is the limit never waits for the main loop");
        }
    }
}

void displayLimit() {
    using namespace std::chrono_literals;
    constexpr std::chrono::nanoseconds pace = 25500us;
    sotr::DisplayLimit display;
    const auto frames = [&](int count, std::chrono::nanoseconds frame) { // How many of them it takes for the display's.
        int limited = 0;
        for (int i = 0; i < count; ++i) limited += display.judge(pace, frame);
        return limited;
    };
    check(frames(100, pace) == 100, "the display is the limit from the first frame");
    check(frames(1, 200ms) == 1 && frames(50, pace) == 50, "one slow frame changes nothing");
    check(frames(50, pace * 25 / 24) == 50 && frames(1, 200ms) == 1 && frames(50, pace) == 50, "nor while the hold empties the queue");
    check(frames(100, pace * 3 / 2) < 20, "a GPU that is the limit is soon noticed");
    int limited = 0; // XeLL makes short and long frames, only their mean counts.
    for (int i = 0; i < 100; ++i) limited += display.judge(pace, i % 2 ? pace * 8 / 10 : pace * 22 / 10);
    check(!limited, "short frames between long ones are no limit of the display");
    check(frames(200, pace) > 80, "and it comes back");
    // On a 160 Hz display 2x can render in 14–15 ms, inside the input reserve.
    // Do not switch to XeLL sleeps on every small increase in scene cost.
    constexpr auto pair = 12755us;
    for (int i = 0; i < 100; ++i)
        check(display.judge(pair, 14500us), "near-limit 2x lost its input reserve");
    for (int i = 0; i < 100; ++i) display.judge(pair, 20ms);
    check(!display.judge(pair, 20ms), "GPU-bound 2x cannot use XeLL");
    check(!display.judge({}, pace) && !display.judge({}, 0ns), "no limit without a pace");
    check(display.judge(pace / 2, pace), "a new pace begins anew");
}

// ---- The game
using Pump = void (*)();
using Loop = void (*)(void*, uint32_t);
auto& pumpSlot = *reinterpret_cast<std::atomic<Pump>*>(0x4579708);
auto& loopSlot = *reinterpret_cast<std::atomic<Loop>*>(0x39ed9c0); // Before input.
auto& waitSlot = *reinterpret_cast<std::atomic<Loop>*>(0x3a77eb0); // After simulation.
auto& drawSlot = *reinterpret_cast<std::atomic<Loop>*>(0x3a77ea8); // After the wait.
auto& renderSlot = *reinterpret_cast<std::atomic<Loop>*>(0x3a77eb8); // The render thread begins.
auto& finishSlot = *reinterpret_cast<std::atomic<Loop>*>(0x3a77ec0); // And is through.
const auto loopTop = reinterpret_cast<Loop>(0x11970e0), waitForRender = reinterpret_cast<Loop>(0x1807770),
           afterWait = reinterpret_cast<Loop>(0x18065d0), renderBegins = reinterpret_cast<Loop>(0x1806660),
           renderEnds = reinterpret_cast<Loop>(0x1807910);
std::atomic<uint32_t> drawn{700}, begun{700}; // Frames, as the game counts them.
void draw() {
    waitSlot.load()(nullptr, 0);
    drawSlot.load()(nullptr, drawn + 1);
    ++drawn;
}
bool makeGame() {
    for (const uintptr_t page : {0x4579000, 0x39ed000, 0x3a77000, 0x1197000, 0x1806000, 0x1807000})
        if (mmap(reinterpret_cast<void*>(page), 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) != reinterpret_cast<void*>(page))
            return false;
    for (auto method : {loopTop, waitForRender, afterWait, renderBegins, renderEnds}) *reinterpret_cast<uint8_t*>(method) = 0xc3; // ret
    pumpSlot = SDL_PumpEvents;
    loopSlot = loopTop;
    waitSlot = waitForRender;
    drawSlot = afterWait;
    renderSlot = renderBegins;
    finishSlot = renderEnds;
    return true;
}
uint32_t present() { // As the layer does it.
    renderSlot.load()(nullptr, ++begun + 1);
    sotr::markSubmission();
    sotr::markSubmission();
    finishSlot.load()(nullptr, 0);
    sotr::markLastSubmission();
    sotr::markPresentation();
    const auto number = sotr::presentedNumber();
    sotr::markPresented();
    return number;
}
void retire(sotr::Xell& xell) {
    sotr::useXell(nullptr);
    std::lock_guard hold(recording);
    asked[&xell].retired = true;
}
void hire(sotr::Xell& xell) {
    std::unique_lock hold(recording);
    asked[&xell].retired = false;
    hold.unlock();
    sotr::useXell(&xell);
}

void markers() {
    const sotr::Device gpu{.device = reinterpret_cast<VkDevice>(1), .deviceProc = proc};
    check(sotr::installInputHook(gpu, true), "Anti-Lag 2 is there");
    const auto simulate = [] { loopSlot.load()(nullptr, 0), draw(); };
    const auto pump = [] { pumpSlot.load()(); };
    simulate();
    check(!present(), "no numbers without XeLL");

    choice = sotr::AntiLag;
    for (int i = 0; i < 10; ++i) simulate(), pump(), present();
    check(driverInputs == 10 && driverPresents == 10 && driverOn && asked.empty(), "Anti-Lag 2 waits once a frame");
    for (int i = 0; i < 100; ++i) pump();
    check(driverInputs == 10, "the event pump does not wait");
    for (int i = 0; i < 5; ++i) simulate();
    check(driverInputs == 12, "no more than two samples on their way");
    for (int i = 0; i < 5; ++i) present();
    driverInputs = 10;

    sotr::Xell xell;
    hire(xell);
    simulate(); // Anti-Lag 2 is still on until the next present.
    check(asked[&xell].sleeps.empty(), "XeLL waits for its turn");
    std::vector<uint32_t> shown;
    for (int i = 0; i < 100; ++i) shown.push_back(present()), pump(), simulate();
    check(driverInputs == 10 && !driverOn, "Anti-Lag 2 stops for XeLL");
    for (size_t i = 1; i < shown.size(); ++i) check(shown[i] == shown[i - 1] + 1, "numbers count up by one per present");
    auto& mine = asked[&xell];
    check(mine.sleeps.size() == 100, "one sleep a frame");
    const std::vector<int> all{0, 1, 2, 3, 4, 5};
    for (size_t i = 10; i < 90; ++i) {
        check(mine.sleeps[i] == mine.sleeps[i - 1] + 1, "sleeps count up by one");
        check(mine.marks[mine.sleeps[i]] == all, "a frame has six markers in their order");
    }

    const auto pace = [&](int frames) { // Milliseconds per frame.
        const auto begin = std::chrono::steady_clock::now();
        for (int i = 0; i < frames; ++i) simulate(), present();
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count() / frames;
    };
    sotr::holdFrames(std::chrono::milliseconds(4));
    const auto sleeps = mine.sleeps.size(), marked = mine.marks.size();
    const double held = pace(50);
    check(held > 3.9 && held < 6, "the main loop keeps to the presenter's pace"); // A busy machine may be late.
    check(mine.sleeps.size() == sleeps && mine.marks.size() == marked + 50, "XeLL does not sleep meanwhile, but gets its markers");
    for (int i = 0; i < 30; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(8)), simulate(), present();
    check(mine.sleeps.size() > sleeps + 10, "XeLL sleeps while the GPU is the limit");
    sotr::holdFrames(std::chrono::milliseconds(4), std::chrono::milliseconds(7));
    const auto beforePair = mine.sleeps.size();
    const auto pairTime = pace(20);
    check(pairTime > 6.5 && pairTime < 9, "2x input follows the whole pair, not the faster refresh limit");
    sotr::holdFrames(std::chrono::milliseconds(4), std::chrono::milliseconds(4));
    pace(100);
    check(mine.sleeps.size() == beforePair + 120, "XeLL feedback stays continuous as 2x reaches the display limit");
    sotr::holdFrames({});
    pace(1);
    sotr::holdFrames(std::chrono::milliseconds(4));
    double least = 100; // After a menu or a loading screen. A busy machine may be late once, not each time.
    for (int i = 0; i < 5; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        least = std::min(least, pace(1));
    }
    check(least < 3, "the first frame after a pause does not wait for an old deadline");
    const unsigned chosen = choice.exchange(sotr::NoLatency); // XeSS frame generation still needs XeLL.
    pace(100); // After the slow frames, until the hold sees that the display is the limit again.
    const auto slept = mine.sleeps.size(), seen = mine.marks.size();
    const double off = pace(50);
    check(off > 3.9 && off < 6, "the hold does not depend on the choice");
    for (int i = 0; i < 30; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(8)), simulate(), present();
    check(mine.sleeps.size() == slept && mine.marks.size() == seen + 80, "with Off XeLL only gets its markers, also while the GPU is the limit");
    sotr::holdFrames(std::chrono::milliseconds(4), std::chrono::milliseconds(7));
    check(pace(20) > 6.5 && mine.sleeps.size() == slept, "2x keeps the simulation cadence without XeLL sleep when off");
    choice = chosen;
    sotr::holdFrames({});
    check(pace(50) < 3, "no hold without a pace");

    retire(xell);
    for (int i = 0; i < 10; ++i) check(!present(), "no numbers after XeLL"), simulate(), pump();
    check(driverInputs > 10 && driverOn, "Anti-Lag 2 comes back");
    choice = sotr::NoLatency;
    present();
    const auto inputs = driverInputs;
    sotr::holdFrames(std::chrono::milliseconds(4));
    const double alone = pace(50);
    check(alone > 3.5 && alone < 6, "the hold needs no limiter of a vendor"); // The first frame is free.
    sotr::holdFrames({});
    for (int i = 0; i < 10; ++i) present(), simulate(), pump();
    check(driverInputs == inputs && !driverOn && driverOffs == 2, "off is off");
    sotr::removeInputHook();
    check(pumpSlot == SDL_PumpEvents && loopSlot == loopTop && waitSlot == waitForRender && drawSlot == afterWait && renderSlot == renderBegins && finishSlot == renderEnds, "the game gets its functions back");
}

// All threads of the game at once, and the menu that keeps changing its mind.
void threads() {
    const sotr::Device gpu{.device = reinterpret_cast<VkDevice>(1), .deviceProc = proc};
    check(sotr::installInputHook(gpu, true), "installs again");
    std::atomic<bool> stop{};
    std::atomic<unsigned> simulated{}, frames{}, uses{};
    std::thread pump([&] { while (!stop) pumpSlot.load()(), std::this_thread::yield(); });
    std::thread simulation([&] {
        unsigned loops = 0;
        while (!stop) {
            loopSlot.load()(nullptr, 0);
            if (loops++ % 7 == 3) continue; // Not every frame is drawn.
            draw();
            for (++simulated; !stop && simulated > frames + 1;) std::this_thread::yield();
        }
    });
    std::thread rendering([&] {
        for (uint32_t last = 0, use = 0; !stop;) {
            while (!stop && frames >= simulated) std::this_thread::yield();
            const unsigned before = uses;
            const auto number = present();
            check(!number || !last || use != uses || number == last + 1, "numbers have no holes with threads");
            last = number, use = before;
            ++frames;
        }
    });
    sotr::Xell first, second;
    for (int i = 0; i < 200; ++i) {
        auto& xell = i % 2 ? first : second;
        choice = i % 3;
        ++uses;
        hire(xell);
        std::this_thread::sleep_for(std::chrono::microseconds(1500));
        retire(xell);
        std::this_thread::sleep_for(std::chrono::microseconds(i % 5 * 200));
    }
    stop = true;
    pump.join(), simulation.join(), rendering.join();
    check(asked[&first].sleeps.size() > 100 && frames > 500, "the threads did something");
    sotr::removeInputHook();
}
} // namespace

int main() {
    pairing();
    holding();
    displayLimit();
    if (!makeGame()) return std::printf("skipped: the game's addresses are taken\n"), failures ? 1 : 77;
    markers();
    threads();
    return failures != 0;
}
