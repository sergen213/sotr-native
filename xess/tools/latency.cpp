// What does xellSleep do? Runs a loop like the game's without a window and prints one line per configuration:
// loads and frame limits, or with --markers what missing and late markers do.
//
// The main thread sleeps, samples input and simulates. The render thread works one frame behind: it records,
// submits work for the GPU and presents. The next frame's submission waits until the GPU has finished the
// one before the last, as a swap chain with three images does.
//   sleep   Time in xellSleep.
//   queue   From submission until the GPU begins, which is what XeLL is to remove.
//   latency From the input sample until the GPU has finished the picture.
#include "../d3d12.hpp"
#include "../latency.hpp"

#include <volk.h>
#include "headless.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace sotr;
using Marker = Xell::Marker;
namespace {
#define NEED(x) do { if (!(x)) { std::fprintf(stderr, "skipped: %s\n", #x); std::exit(77); } } while (0)
#define OK(x) do { if (const HRESULT result_ = (x); FAILED(result_)) { std::fprintf(stderr, "%s: %08x\n", #x, unsigned(result_)); std::exit(1); } } while (0)

double now() { // Milliseconds of the clock that XeLL and D3D12 use here.
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec * 1e-6;
}
void work(double ms) {
    for (const double end = now() + ms; now() < end;) __builtin_ia32_pause();
}
double at(std::vector<double> values, double part) {
    if (values.empty()) return 0;
    auto middle = values.begin() + size_t(part * double(values.size() - 1));
    std::nth_element(values.begin(), middle, values.end());
    return *middle;
}

// A wait that never ends would keep the GPU from everybody else.
std::atomic<unsigned> alive;
void giveUp() {
    std::thread([] {
        for (unsigned seen = ~0u; seen != alive; std::this_thread::sleep_for(std::chrono::seconds(5))) seen = alive;
        std::fprintf(stderr, "no new frame for 5 seconds, giving up\n");
        std::_Exit(1);
    }).detach();
}

enum class Feed { Off, All, NoPresentEnd, NoSubmit, NoPresents, NoSimulation, SkipThird, LateRender, SleepTwice, SameNumber, Gaps, NoSleepThird, Skipped, Dropped };
constexpr const char* feedNames[]{"no XeLL calls", "all markers", "no PRESENT_END", "no submit markers", "no present markers", "no simulation markers",
    "every 3rd frame unmarked", "render markers after the next sleep", "two sleeps a frame", "one number for all", "numbers with gaps", "every 3rd frame no sleep", "every 10th number left out", "every 10th number only simulated"};

struct Case {
    bool lowLatency;
    uint32_t limitUs;
    double gpu, simulation, render; // Milliseconds of work.
    Feed feed = Feed::All;
};

class Loop {
    static constexpr unsigned slots = 3, copyBytes = 64 << 20;
    ID3D12Device* device;
    Xell& xell;
    Com<ID3D12CommandQueue> queue;
    Com<ID3D12CommandAllocator> allocators[slots];
    Com<ID3D12GraphicsCommandList> list;
    Com<ID3D12Resource> from, to, times;
    Com<ID3D12QueryHeap> stamps;
    Com<ID3D12Fence> fence;
    uint64_t* gpuTimes{};
    double gpuPeriod{}, gpuOffset{}, copyMs{};
    uint64_t submitted{};

    Com<ID3D12Resource> buffer(uint64_t size, D3D12_HEAP_TYPE heap) {
        D3D12_HEAP_PROPERTIES place{};
        place.Type = heap;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = size;
        desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        Com<ID3D12Resource> made;
        OK(device->CreateCommittedResource(&place, D3D12_HEAP_FLAG_NONE, &desc, heap == D3D12_HEAP_TYPE_READBACK ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_COMMON, nullptr, IID_OUT(made)));
        return made;
    }
    void waitFor(uint64_t value) {
        if (value && fence->GetCompletedValue() < value) OK(fence->SetEventOnCompletion(value, nullptr)); // Without an event it blocks.
    }
    // Copies for about this long. Its two time stamps go to `frame`.
    void submit(unsigned frame, double ms) {
        waitFor(submitted > slots - 1 ? submitted - (slots - 1) : 0);
        auto& allocator = allocators[submitted % slots];
        OK(allocator->Reset());
        OK(list->Reset(allocator.get(), nullptr));
        list->EndQuery(stamps.get(), D3D12_QUERY_TYPE_TIMESTAMP, 2 * frame);
        for (int i = std::max(1, int(ms / copyMs + .5)); i--;) {
            list->CopyBufferRegion(to.get(), 0, from.get(), 0, copyBytes);
            D3D12_RESOURCE_BARRIER order{};
            order.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            order.Transition = {to.get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON};
            list->ResourceBarrier(1, &order);
        }
        list->EndQuery(stamps.get(), D3D12_QUERY_TYPE_TIMESTAMP, 2 * frame + 1);
        list->ResolveQueryData(stamps.get(), D3D12_QUERY_TYPE_TIMESTAMP, 2 * frame, 2, times.get(), 16 * frame);
        OK(list->Close());
        ID3D12CommandList* one = list.get();
        queue->ExecuteCommandLists(1, &one);
        OK(queue->Signal(fence.get(), ++submitted));
    }
    double gpuTime(unsigned index) const { return double(gpuTimes[index]) * gpuPeriod + gpuOffset; }
    void calibrate() {
        UINT64 frequency, gpu, cpu;
        OK(queue->GetTimestampFrequency(&frequency));
        OK(queue->GetClockCalibration(&gpu, &cpu));
        gpuPeriod = 1e3 / double(frequency);
        gpuOffset = double(cpu) * 1e-4 - double(gpu) * gpuPeriod; // The performance counter runs at 10 MHz.
    }

public:
    static constexpr unsigned most = 4096;
    Loop(ID3D12Device* d, Xell& x) : device(d), xell(x) {
        D3D12_COMMAND_QUEUE_DESC direct{};
        OK(device->CreateCommandQueue(&direct, IID_OUT(queue)));
        for (auto& allocator : allocators) OK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_OUT(allocator)));
        OK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators[0].get(), nullptr, IID_OUT(list)));
        OK(list->Close());
        OK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_OUT(fence)));
        const D3D12_QUERY_HEAP_DESC two{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2 * most, 0};
        OK(device->CreateQueryHeap(&two, IID_OUT(stamps)));
        from = buffer(copyBytes, D3D12_HEAP_TYPE_DEFAULT);
        to = buffer(copyBytes, D3D12_HEAP_TYPE_DEFAULT);
        times = buffer(16 * most, D3D12_HEAP_TYPE_READBACK);
        OK(times->Map(0, nullptr, reinterpret_cast<void**>(&gpuTimes)));
        copyMs = .2;
        for (int i = 0; i < 40; ++i) submit(i, 20); // Clocks up.
        idle();
        calibrate();
        copyMs *= 20 / (gpuTime(79) - gpuTime(78));
    }
    ~Loop() { idle(); }
    void idle() { waitFor(submitted); }

    struct Result {
        double frame, sleep, sleepMost, gpu, gpuQueue, latency;
        std::map<int, int> codes; // What XeLL answered, by code.
    };
    Result run(const Case& c, unsigned frames) {
        static uint32_t number = 0; // Never goes back while the context lives.
        const bool on = c.feed != Feed::Off;
        idle();
        if (on) xell.setMode(c.lowLatency, c.limitUs);
        std::vector<double> input(frames), sleeping(frames), submitting(frames);
        std::mutex lock;
        std::condition_variable changed;
        std::deque<std::pair<unsigned, uint32_t>> waiting;
        std::map<int, int> codes;
        unsigned slept = 0; // Frames that are past their sleep.
        const auto answer = [&](int code) {
            std::lock_guard hold(lock);
            ++codes[code];
        };
        const auto mark = [&](unsigned i, uint32_t id, Marker marker) {
            if (!on || (c.feed == Feed::SkipThird && i % 3 == 2)) return;
            const bool submits = marker == Marker::SubmitStart || marker == Marker::SubmitEnd;
            const bool presents = marker == Marker::PresentStart || marker == Marker::PresentEnd;
            if ((c.feed == Feed::NoPresentEnd && marker == Marker::PresentEnd) || (c.feed == Feed::NoSubmit && submits) ||
                (c.feed == Feed::NoPresents && presents) || (c.feed == Feed::NoSimulation && !submits && !presents)) return;
            answer(xell.mark(id, marker));
        };
        std::thread renderer([&] {
            for (unsigned i = 0; i < frames; ++i) {
                std::unique_lock hold(lock);
                changed.wait(hold, [&] { return !waiting.empty() && (c.feed != Feed::LateRender || slept > i + 1 || i + 1 == frames); });
                const uint32_t id = waiting.front().second;
                hold.unlock();
                mark(i, id, Marker::SubmitStart);
                work(c.render);
                waitFor(submitted > slots - 1 ? submitted - (slots - 1) : 0);
                submitting[i] = now();
                submit(i, c.gpu);
                mark(i, id, Marker::SubmitEnd);
                mark(i, id, Marker::PresentStart);
                mark(i, id, Marker::PresentEnd);
                hold.lock();
                waiting.pop_front();
                changed.notify_all();
            }
        });
        for (unsigned i = 0; i < frames; ++i) {
            if (c.feed != Feed::SameNumber || !i) number += c.feed == Feed::Gaps ? 7 : 1;
            if (i % 10 == 9 && (c.feed == Feed::Skipped || c.feed == Feed::Dropped)) {
                if (c.feed == Feed::Dropped) {
                    answer(xell.sleep(number));
                    mark(i, number, Marker::SimulationStart);
                    mark(i, number, Marker::SimulationEnd);
                }
                ++number;
            }
            const uint32_t id = number;
            const double before = now();
            if (on && !(c.feed == Feed::NoSleepThird && i % 3 == 2))
                for (int n = c.feed == Feed::SleepTwice ? 2 : 1; n--;) answer(xell.sleep(id));
            input[i] = now();
            ++alive;
            sleeping[i] = input[i] - before;
            {
                std::lock_guard hold(lock);
                ++slept;
            }
            changed.notify_all();
            mark(i, id, Marker::InputSample);
            mark(i, id, Marker::SimulationStart);
            work(c.simulation);
            mark(i, id, Marker::SimulationEnd);
            std::unique_lock hold(lock);
            // The render thread's previous frame has to be done, unless its markers are to come late.
            changed.wait(hold, [&] { return waiting.size() < (c.feed == Feed::LateRender ? 2u : 1u); });
            waiting.emplace_back(i, id);
            changed.notify_all();
        }
        renderer.join();
        idle();
        calibrate();
        std::vector<double> gpu, wait, latency;
        const unsigned warm = frames / 4; // XeLL has to learn first.
        for (unsigned i = warm; i < frames; ++i) {
            gpu.push_back(gpuTime(2 * i + 1) - gpuTime(2 * i));
            wait.push_back(gpuTime(2 * i) - submitting[i]);
            latency.push_back(gpuTime(2 * i + 1) - input[i]);
        }
        sleeping.erase(sleeping.begin(), sleeping.begin() + warm);
        const double steady = (gpuTime(2 * frames - 1) - gpuTime(2 * warm - 1)) / (frames - warm);
        return {steady, at(sleeping, .5), at(sleeping, .99), at(gpu, .5), at(wait, .5), at(latency, .5), codes};
    }
};

void print(const Case& c, const Loop::Result& r) {
    std::printf("%-3s %7.3f | %4.1f %4.1f %4.1f | %7.2f %6.1f | %6.2f %6.2f | %6.2f %6.2f | %7.2f | %s", c.lowLatency ? "on" : "off", c.limitUs / 1e3,
        c.gpu, c.simulation, c.render, r.frame, 1e3 / r.frame, r.sleep, r.sleepMost, r.gpu, r.gpuQueue, r.latency, feedNames[int(c.feed)]);
    for (auto [code, times] : r.codes)
        if (code) std::printf(", %d x \"%s\"", times, Xell::reason(code));
    std::printf("\n");
}
} // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    const bool check = argc > 1 && !std::strcmp(argv[1], "--check");
    NEED(!access(XESS_DLLS "/libxell.dll", R_OK));
    Headless game;
    NEED(game.create());
    giveUp();
    std::string why;
    auto d3d = D3d12::create(game.gpu, VKD3D_CORE, why); // Before the DLL, which imports from it.
    if (!d3d) return std::fprintf(stderr, "%s\n", why.c_str()), 1;
    if (!Xell::load(XESS_DLLS)) return 1;
    Xell xell;
    if (const int result = xell.create(d3d->device()); result < 0) return std::fprintf(stderr, "XeLL: %s\n", Xell::reason(result)), 1;
    Loop loop(d3d->device(), xell);

    if (check) {
        const Case limited{false, 10000, 1, 1, 1}, free{true, 0, 1, 1, 1};
        const auto a = loop.run(limited, 200), b = loop.run(free, 200);
        print(limited, a), print(free, b);
        bool low = false;
        uint32_t limit = 1;
        return !(a.codes.size() == 1 && a.codes.count(0) && b.codes.size() == 1 && b.codes.count(0) && xell.mode(low, limit) >= 0 && low && !limit);
    }

    std::printf("XeLL %s\nlow   limit |  gpu  sim rend |   frame    fps |  sleep    99%% |    gpu  queue | latency | markers\n", Xell::version());
    std::vector<Case> cases;
    if (argc > 1 && !std::strcmp(argv[1], "--markers")) {
        for (int feed = int(Feed::All); feed <= int(Feed::Dropped); ++feed)
            for (const uint32_t limit : {0, 16667}) cases.push_back({true, limit, 12, 3, 3, Feed(feed)});
    } else
        for (const auto& load : {Case{false, 0, 12, 3, 3}, Case{false, 0, 3, 8, 3}, Case{false, 0, 3, 3, 8}, Case{false, 0, 1, 1, 1}}) {
            auto c = load;
            c.feed = Feed::Off, cases.push_back(c);
            for (const bool low : {false, true})
                for (const uint32_t limit : {0, 5000, 16667}) c = load, c.lowLatency = low, c.limitUs = limit, cases.push_back(c);
        }
    for (const auto& c : cases) print(c, loop.run(c, 120));

    Xell::Report reports[Xell::reportCount]{};
    const int result = xell.reports(reports);
    std::printf("reports: %s\n", Xell::reason(result));
    for (int i = 0; i < Xell::reportCount; i += 21) {
        auto& r = reports[i];
        const auto ms = [&](uint64_t t) { return t ? double(int64_t(t - r.simulationStart)) * 1e-6 : -1; };
        std::printf("  %u: simulation at %.3f ms (%.3f ms ago) until %.3f, submit %.3f..%.3f, present %.3f..%.3f\n", r.frame, r.simulationStart * 1e-6, now() - r.simulationStart * 1e-6,
            ms(r.simulationEnd), ms(r.submitStart), ms(r.submitEnd), ms(r.presentStart), ms(r.presentEnd));
    }
}
