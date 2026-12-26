#include "render.hpp"
#include "engine.hpp"
#include "menu.hpp"
#include "pairing.hpp"
#include "xess/latency.hpp"
#include "AntiLag.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <mutex>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>
#include <utility>

namespace sotr {
namespace {
using Markers = ou::render::AntiLagMarkers;
using Pump = void (*)();
// Writable SDL_PumpEvents JUMP_SLOT of the build verified by installMenu().
const auto pumpSlot = reinterpret_cast<Pump*>(0x4579708);
std::atomic<Pump> original{};

// The game holds this recursive lock around SDL_PumpEvents, so the driver's
// sleep holds it too. The simulation takes it to read the mouse while a menu or
// prompt follows the pointer, often twice in a row.
struct EventLock {
    std::atomic<int> users; // Owner and waiters.
    int64_t depth;
};
auto& eventLock = *reinterpret_cast<EventLock**>(0x6aa6fd8);
const auto lockEvents = reinterpret_cast<bool (*)(EventLock*, double seconds)>(0x2592a40);
const auto unlockEvents = reinterpret_cast<void (*)(EventLock*)>(0x25928a0);

// The next pump follows within 40 us. Without a gap the second read can miss
// it and wait out another sleep: a frame of 28 ms among 14 ms ones.
void letSimulationRead() {
    const auto events = eventLock;
    if (!events || events->depth != 1) return;
    unlockEvents(events);
    std::this_thread::sleep_for(std::chrono::microseconds(200));
    lockEvents(events, -1);
}

// The game's main loop runs on a thread of its own: input, simulation, a wait until the render thread takes the frame
// before, then the draw lists. Each of these methods is called from one place, once a frame, and this is where the
// method tables hold them. Two get the game's number of the frame. The pump above does not fit: it runs 100 times a second on another thread,
// and the main loop does not wait for it.
using Method = void (*)(void*, uint32_t);
struct Hook {
    std::atomic<Method>& slot;
    Method original, ours;
};
void beginFrame(void*, uint32_t);
void endSimulation(void*, uint32_t);
void drawFrame(void*, uint32_t);
void renderFrame(void*, uint32_t);
const Hook hooks[]{
    {*reinterpret_cast<std::atomic<Method>*>(0x39ed9c0), reinterpret_cast<Method>(0x11970e0), beginFrame}, // Before input.
    {*reinterpret_cast<std::atomic<Method>*>(0x3a77eb0), reinterpret_cast<Method>(0x1807770), endSimulation}, // Before the wait.
    {*reinterpret_cast<std::atomic<Method>*>(0x3a77ea8), reinterpret_cast<Method>(0x18065d0), drawFrame}, // After it.
    {*reinterpret_cast<std::atomic<Method>*>(0x3a77eb8), reinterpret_cast<Method>(0x1806660), renderFrame}, // On the render thread.
};

struct Driver {
    VkDevice device{};
    PFN_vkAntiLagUpdateAMD update{};

    void operator()(Markers::Call call, uint64_t frame) const {
        const bool off = call == Markers::Call::Off;
        const VkAntiLagPresentationInfoAMD info{VK_STRUCTURE_TYPE_ANTI_LAG_PRESENTATION_INFO_AMD, nullptr,
            call == Markers::Call::Input ? VK_ANTI_LAG_STAGE_INPUT_AMD : VK_ANTI_LAG_STAGE_PRESENT_AMD, frame};
        const VkAntiLagDataAMD data{VK_STRUCTURE_TYPE_ANTI_LAG_DATA_AMD, nullptr,
            off ? VK_ANTI_LAG_MODE_OFF_AMD : VK_ANTI_LAG_MODE_ON_AMD, 0, off ? nullptr : &info};
        update(device, &data);
    }
};

std::mutex lock;
std::condition_variable idle;
Driver driver;
Markers markers;
// One sample for the render thread and one frame of simulation lookahead.
// Each snapshot carries its own marked frame index for beforePresent().
std::array<Markers, 2> ready;
unsigned queued{}, unpaired{};
bool pumping{}, issuing{}, contended{}; // Only the pumping thread uses the last one.
uint64_t epoch{};

Xell* xell{}; // Under the lock, like all below. Anti-Lag 2 is off while it is set.
unsigned xellCalls{}; // Threads that are using it.
FramePairs pairs;
uint32_t simulating{}, presenting{}; // The numbers of the frame in simulation and of the last present.
bool paced{}; // The driver may be on. XeLL waits until it is off.
bool limited() { return xell || xellCalls; } // And the driver until XeLL has returned.

using Clock = std::chrono::steady_clock;
const bool trace = [] {
    const char* value = std::getenv("SOTR_TRACE");
    return value && !std::strcmp(value, "1");
}();
struct Counts {
    Clock::time_point start = Clock::now();
    unsigned polls{}, inputs{}, full{}, busy{}, presents{}, paired{}, missed{}, maintenance{};
    long inputUs{};
    void* site{};
    void* other{};
};
thread_local Counts counts;

void report() {
    using namespace std::chrono;
    const auto elapsed = duration_cast<milliseconds>(Clock::now() - counts.start).count();
    if (elapsed < 1000) return;
    std::fprintf(stderr, "[SOTR] Anti-Lag tid=%d ms=%ld site=%p other=%p polls=%u inputs=%u input_us=%ld "
                 "full=%u busy=%u presents=%u paired=%u missed=%u maintenance=%u\n",
                 gettid(), long(elapsed), counts.site, counts.other, counts.polls, counts.inputs, counts.inputUs,
                 counts.full, counts.busy, counts.presents, counts.paired, counts.missed, counts.maintenance);
    counts = {};
}

void pump() {
    const Pump next = original.load();
    sampleDisplayRefresh();
    if (trace) {
        report();
        ++counts.polls;
        auto site = __builtin_return_address(0);
        if (!counts.site) counts.site = site;
        else if (site != counts.site) counts.other = site;
    }
    std::unique_lock guard(lock);
    if (!driver.update || lowLatency() != AntiLag || limited() || pumping || queued == ready.size()) {
        if (trace) {
            counts.full += queued == ready.size();
            counts.busy += pumping;
        }
        guard.unlock();
        return next();
    }

    // Reserve the one producer before dropping the lock. Neither the driver
    // sleep nor SDL (which can re-enter this hook) holds up a presentation.
    const Driver send = driver;
    const auto generation = epoch;
    const bool first = !markers.on();
    pumping = issuing = paced = true;
    guard.unlock();
    if (contended) letSimulationRead();
    const auto begin = trace ? Clock::now() : Clock::time_point{};
    markers.beginInput(true, send);
    contended = eventLock && eventLock->users.load(std::memory_order_relaxed) > 1;
    if (trace) {
        ++counts.inputs;
        counts.inputUs += std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - begin).count();
    }
    guard.lock();
    issuing = false;
    idle.notify_all();
    guard.unlock();
    if (first) std::fprintf(stderr, "[SOTR] AMD Anti-Lag 2 on\n");
    next();

    // A present during the sleep or pump belongs to an older sample. An
    // SDL filter can even destroy the device; never publish across teardown.
    guard.lock();
    if (generation != epoch) return;
    ready[queued++] = markers;
    pumping = false;
    unpaired = 0;
}

// Runs number(pairs), then call(xell, that number) without the lock. Does nothing without XeLL or for number zero.
void withXell(auto number, auto call) {
    std::unique_lock guard(lock);
    if (!xell || paced) return; // The next present ends the driver's pacing.
    auto& user = *xell;
    const uint32_t frame = number(pairs);
    if (!frame) return;
    ++xellCalls;
    guard.unlock();
    call(user, frame);
    guard.lock();
    if (!--xellCalls) idle.notify_all();
}

void markSimulationEnd() {
    withXell([](FramePairs&) { return std::exchange(simulating, 0); }, [](Xell& x, uint32_t frame) { x.mark(frame, Xell::Marker::SimulationEnd); });
}

void beginFrame(void* self, uint32_t unused) {
    markSimulationEnd(); // Of a frame that was not drawn.
    withXell([](FramePairs& p) { return simulating = p.simulate(); }, [](Xell& x, uint32_t frame) {
        x.sleep(frame);
        x.mark(frame, Xell::Marker::SimulationStart);
    });
    hooks[0].original(self, unused);
}

void endSimulation(void* self, uint32_t unused) {
    markSimulationEnd();
    hooks[1].original(self, unused);
}

void drawFrame(void* self, uint32_t frame) {
    if (std::lock_guard guard(lock); true) pairs.draw(frame);
    hooks[2].original(self, frame);
}

void renderFrame(void* self, uint32_t frame) {
    if (std::lock_guard guard(lock); true) pairs.render(frame - 1); // The game has counted on since it was drawn.
    hooks[3].original(self, frame);
}

bool patchLoop(bool install) {
    if (!knownGame()) return false;
    for (const auto& hook : hooks)
        if (hook.slot != (install ? hook.original : hook.ours)) return false;
    const auto size = uintptr_t(sysconf(_SC_PAGESIZE));
    for (const auto& hook : hooks) {
        auto* page = reinterpret_cast<void*>(uintptr_t(&hook.slot) & ~(size - 1));
        if (mprotect(page, size, PROT_READ | PROT_WRITE)) return false;
        hook.slot = install ? hook.ours : hook.original;
        mprotect(page, size, PROT_READ);
    }
    return true;
}

// layer.cpp's effects lock serializes install, presentation and removal.
// Close admission first. Drain only the driver call, never the SDL callback.
void stop(std::unique_lock<std::mutex>& guard, bool removing) {
    const Driver retiring = std::exchange(driver, Driver{});
    idle.wait(guard, [] { return !issuing; });
    ++epoch;
    pumping = false;
    queued = unpaired = 0;
    if (removing) paced = false; // Nobody uses XeLL any more.
    guard.unlock();
    if (markers.on()) {
        markers.beginInput(false, retiring);
        std::fprintf(stderr, "[SOTR] AMD Anti-Lag 2 off\n");
    }
    if (!removing) {
        guard.lock();
        driver = retiring;
        paced = false;
    }
}
} // namespace

bool installInputHook(const Device& gpu, bool antiLag) {
    std::lock_guard guard(lock);
    if (driver.device) return driver.device == gpu.device && driver.update;
    auto fn = antiLag ? reinterpret_cast<PFN_vkAntiLagUpdateAMD>(gpu.deviceProc(gpu.device, "vkAntiLagUpdateAMD")) : nullptr;
    auto next = reinterpret_cast<Pump>(dlsym(RTLD_DEFAULT, "SDL_PumpEvents"));
    if (!next || next == pump) return false;
    // Accept only the resolved symbol or its original PLT+6 lazy thunk.
    // Calling that thunk would cause the loader to overwrite our hook.
    auto expected = __atomic_load_n(pumpSlot, __ATOMIC_ACQUIRE);
    if (expected != next && expected != reinterpret_cast<Pump>(0x420e06)) return false;
    original = next;
    if (!__atomic_compare_exchange_n(pumpSlot, &expected, &pump, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return false;
    if (!patchLoop(true)) std::fprintf(stderr, "[SOTR] XeLL: no matching main loop, so it cannot wait\n");
    driver = {gpu.device, fn};
    return fn != nullptr;
}

void useXell(Xell* next) {
    std::unique_lock guard(lock);
    if (xell == next) return;
    xell = nullptr;
    idle.wait(guard, [] { return !xellCalls; });
    simulating = presenting = 0;
    pairs.restart();
    xell = next;
}

uint32_t presentedNumber() {
    std::lock_guard guard(lock);
    return xell ? presenting : 0;
}

void markSubmission() {
    withXell([](FramePairs& p) { return p.submit(); }, [](Xell& x, uint32_t frame) { x.mark(frame, Xell::Marker::SubmitStart); });
}

void markLastSubmission() {
    withXell([](FramePairs& p) { return p.close(); }, [](Xell& x, uint32_t frame) { x.mark(frame, Xell::Marker::SubmitEnd); });
}

void markPresented() {
    withXell([](FramePairs&) { return presenting; }, [](Xell& x, uint32_t frame) { x.mark(frame, Xell::Marker::PresentEnd); });
}

void markPresentation() {
    if (trace) {
        report();
        ++counts.presents;
    }
    std::unique_lock guard(lock);
    if (driver.update && (lowLatency() != AntiLag || limited()) && (issuing || markers.on())) stop(guard, false);
    if (xell) {
        presenting = pairs.present(); // Also while the main loop has not come to XeLL yet.
        guard.unlock();
        return withXell([](FramePairs&) { return presenting; }, [](Xell& x, uint32_t frame) { x.mark(frame, Xell::Marker::PresentStart); });
    }
    if (!driver.update || lowLatency() != AntiLag || limited()) return;
    if (queued) {
        auto sample = ready[0];
        if (--queued) ready[0] = ready[1];
        guard.unlock();
        if (trace) ++counts.paired;
        sample.beforePresent(driver);
        return;
    }

    // No input was sampled for this image. Don't sleep on the render thread
    // to manufacture a pair. Only prolonged, pump-free menu/load loops need
    // servicing for older Mesa's eight-slot, one-slot-per-present timing ring.
    if (trace) ++counts.missed;
    if (pumping || !markers.on() || ++unpaired < 3) return;
    if (inGameplay()) {
        // No simulation input for six possible downstream presents. Retire
        // the pacer before its ring fills; the next real poll restarts it.
        stop(guard, false);
        return;
    }
    unpaired = 0;
    pumping = true;
    guard.unlock();
    if (trace) ++counts.maintenance;
    markers.beginInput(true, driver);
    markers.beforePresent(driver);
    guard.lock();
    pumping = false;
}

void removeInputHook() {
    useXell(nullptr);
    std::unique_lock guard(lock);
    if (!driver.device) return;
    Pump expected = pump;
    __atomic_compare_exchange_n(pumpSlot, &expected, original.load(), false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
    patchLoop(false);
    stop(guard, true);
}
} // namespace sotr
