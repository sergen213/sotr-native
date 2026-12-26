#include "../menu.hpp"
#include "../pairing.hpp"
#include "../render.hpp"
#include "../xess/latency.hpp"

#include <atomic>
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
// Plays frames one letter at a time: s simulates, r renders the oldest that is not yet, p presents the oldest rendered.
// e presents something that was never simulated, d drops the oldest frame before it is rendered.
struct Play {
    sotr::FramePairs pairs;
    struct Picture { uint32_t simulated, submitted; };
    std::deque<Picture> waiting, rendered;
    uint32_t last = 0;
    int wrong = 0; // Presents with another number than their simulation or submission.
    void run(std::string_view steps, int times = 1) {
        while (times--)
            for (const char step : steps) switch (step) {
                case 's': waiting.push_back({pairs.simulate(), 0}); break;
                case 'r': {
                    const auto first = pairs.submit();
                    check(!pairs.submit(), "only the first submission begins a frame");
                    check(pairs.close() == first, "submissions begin and end with one number");
                    waiting.front().submitted = first;
                    rendered.push_back(waiting.front());
                    waiting.pop_front();
                    break;
                }
                case 'd': waiting.pop_front(); break;
                case 'e': present({}); break;
                case 'p':
                    present(rendered.front());
                    rendered.pop_front();
            }
    }
    void present(Picture picture) {
        const auto number = pairs.present();
        check(number == last + 1, "numbers count up by one");
        last = number;
        wrong += picture.simulated != number || picture.submitted != number;
    }
};
void settles(const char* steady, const char* disturbance, const char* what) {
    Play play;
    play.run("s");
    play.run(steady, 100);
    play.wrong = 0;
    play.run(steady, 100);
    check(!play.wrong, what);
    play.run(disturbance);
    play.run(steady, 40);
    play.wrong = 0;
    play.run(steady, 200);
    if (play.wrong) std::printf("%d of 200 frames have the wrong number after \"%s\" in \"%s\"\n", play.wrong, disturbance, steady);
    check(!play.wrong, what);
}
void pairing() {
    for (auto steady : {"srp", "rsp"}) { // The next frame is always in simulation when one is presented.
        settles(steady, "", "the normal order");
        settles(steady, "e", "a present without a simulation");
        settles(steady, "eeeeeeeeee", "a loading screen");
        settles(steady, "sd", "a frame that is never rendered");
        settles(steady, "sdsdsd", "three frames that are never rendered");
        settles(steady, "sssssssddddddd", "a minimized window");
    }
    Play().run("srp", 100); // A loop that waits for its present gets numbers too, only their times are off by one.
}

// ---- The game
using Pump = void (*)();
using Loop = void (*)(void*);
auto& pumpSlot = *reinterpret_cast<std::atomic<Pump>*>(0x4579708);
auto& loopSlot = *reinterpret_cast<std::atomic<Loop>*>(0x39ed9c0); // Before input.
auto& waitSlot = *reinterpret_cast<std::atomic<Loop>*>(0x3a77eb0); // After simulation.
const auto loopTop = reinterpret_cast<Loop>(0x11970e0), waitForRender = reinterpret_cast<Loop>(0x1807770);
bool makeGame() {
    for (const uintptr_t page : {0x4579000, 0x39ed000, 0x3a77000, 0x6aa6000, 0x1197000, 0x1807000})
        if (mmap(reinterpret_cast<void*>(page), 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) != reinterpret_cast<void*>(page))
            return false;
    *reinterpret_cast<uint8_t*>(loopTop) = *reinterpret_cast<uint8_t*>(waitForRender) = 0xc3; // ret
    pumpSlot = SDL_PumpEvents;
    loopSlot = loopTop;
    waitSlot = waitForRender;
    return true;
}
uint32_t present() { // As the layer does it.
    sotr::markSubmission();
    sotr::markSubmission();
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
    const auto simulate = [] { loopSlot.load()(nullptr), waitSlot.load()(nullptr); };
    const auto pump = [] { pumpSlot.load()(); };
    check(!present(), "no numbers without XeLL");

    choice = sotr::AntiLag;
    for (int i = 0; i < 10; ++i) simulate(), pump(), present();
    check(driverInputs == 10 && driverPresents == 10 && driverOn && asked.empty(), "Anti-Lag 2 as ever");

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

    retire(xell);
    for (int i = 0; i < 10; ++i) check(!present(), "no numbers after XeLL"), simulate(), pump();
    check(driverInputs > 10 && driverOn, "Anti-Lag 2 comes back");
    choice = sotr::NoLatency;
    present();
    const auto inputs = driverInputs;
    for (int i = 0; i < 10; ++i) present(), simulate(), pump();
    check(driverInputs == inputs && !driverOn && driverOffs == 2, "off is off");
    sotr::removeInputHook();
    check(pumpSlot == SDL_PumpEvents && loopSlot == loopTop && waitSlot == waitForRender, "the game gets its functions back");
}

// All threads of the game at once, and the menu that keeps changing its mind.
void threads() {
    const sotr::Device gpu{.device = reinterpret_cast<VkDevice>(1), .deviceProc = proc};
    check(sotr::installInputHook(gpu, true), "installs again");
    std::atomic<bool> stop{};
    std::atomic<unsigned> simulated{}, frames{}, uses{};
    std::thread pump([&] { while (!stop) pumpSlot.load()(), std::this_thread::yield(); });
    std::thread simulation([&] {
        while (!stop) {
            loopSlot.load()(nullptr);
            if (simulated % 7) waitSlot.load()(nullptr); // Not every frame is drawn.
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
    if (!makeGame()) return std::printf("skipped: the game's addresses are taken\n"), failures ? 1 : 77;
    markers();
    threads();
    return failures != 0;
}
