// What does xellSleep do? Runs a loop like the game's without a window and prints one line per configuration:
// loads and frame limits, or with --markers what missing and late markers do.
// Add --generate for XeSS Frame Generation. --sequence shows what switching does, see below.
//
// The main thread sleeps, samples input and simulates. The render thread works one frame behind: it records,
// submits work for the GPU and presents. The next frame's submission waits until the GPU has finished the
// one before the last, as a swap chain with three images does.
//   sleep   Time in xellSleep.
//   queue   From submission until the GPU begins, which is what XeLL is to remove.
//   latency From the input sample until the GPU has finished the rendered picture.
//   generated Pictures from XeSS-FG, and how long the render thread waits for the answer.
#include "../d3d12.hpp"
#include "../frame_generation.hpp"
#include "../latency.hpp"
#include "../../sync.hpp"

#include <volk.h>
#include "headless.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>
#include <time.h>

using namespace sotr;
using Marker = Xell::Marker;
namespace {
#define NEED(x) do { if (!(x)) { std::fprintf(stderr, "skipped: %s\n", #x); std::exit(77); } } while (0)

double now() { // Milliseconds.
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

enum class Feed { Off, All, NoPresentEnd, NoSubmit, NoPresents, NoSimulation, SkipThird, PresentEarly, LateRender, SleepTwice, SameNumber, Gaps, NoSleepThird, Skipped, Dropped };
constexpr const char* feedNames[]{"no XeLL calls", "all markers", "no PRESENT_END", "no submit markers", "no present markers", "no simulation markers",
    "every 3rd frame unmarked", "PRESENT_END before the generator has presented", "render markers after the next sleep", "two sleeps a frame", "one number for all", "numbers with gaps", "every 3rd frame no sleep", "every 10th number left out", "every 10th number only simulated"};

struct Case {
    bool lowLatency;
    uint32_t limitUs;
    double gpu, simulation, render; // Milliseconds of work.
    Feed feed = Feed::All;
    bool generate = false; // Only with a generator.
};

class Loop {
    static constexpr unsigned slots = 3;
    static constexpr VkDeviceSize copyBytes = 64 << 20;
    static constexpr VkExtent2D output{1920, 1080}, input{1280, 720};
    Headless& game;
    Xell& xell;
    std::unique_ptr<FrameGeneration> generator;
    Headless::Buffer from, to;
    VkCommandBuffer commands[slots];
    VkQueryPool stamps{};
    VkSemaphore timeline{};
    std::vector<uint64_t> gpuTimes;
    double gpuOffset{}, copyMs{};
    uint64_t submitted{};

    void waitFor(uint64_t value) { NEED(!value || game.wait(timeline, value)); }
    // Copies for about this long, and fills the slot. Its two time stamps go to `frame`.
    void submit(unsigned frame, double ms, FrameGeneration::Slot* slot = nullptr) {
        waitFor(submitted > slots - 1 ? submitted - (slots - 1) : 0);
        const auto cb = commands[submitted % slots];
        const VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        VK_TRY(vkBeginCommandBuffer(cb, &begin));
        const VkMemoryBarrier2 all{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT,
            VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
        vkCmdResetQueryPool(cb, stamps, 2 * frame, 2);
        barrier(cb, {&all, 1}, {}); // The frame before is done at the first stamp.
        vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, stamps, 2 * frame);
        const VkBufferCopy whole{0, 0, copyBytes};
        for (int i = ms > 0 ? std::max(1, int(ms / copyMs + .5)) : 0; i--;) {
            vkCmdCopyBuffer(cb, from.buffer, to.buffer, 1, &whole);
            barrier(cb, {&all, 1}, {});
        }
        if (slot) {
            const Image* pictures[]{&slot->color, &slot->depth, &slot->motion};
            for (auto* picture : pictures) {
                const auto before = imageBarrier(picture->image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, untouched, transferWrite);
                auto after = imageBarrier(picture->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, picture->layout, transferWrite, untouched);
                after.srcQueueFamilyIndex = game.family, after.dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
                barrier(cb, {}, {&before, 1});
                const VkClearColorValue grey{{picture == &slot->motion ? 0 : .5f, picture == &slot->motion ? 0 : .5f, .5f, 1}};
                const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                vkCmdClearColorImage(cb, picture->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &grey, 1, &range);
                barrier(cb, {}, {&after, 1});
            }
        }
        vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, stamps, 2 * frame + 1);
        VK_TRY(vkEndCommandBuffer(cb));
        const VkSemaphore signals[]{timeline, slot ? generator->inputs() : VK_NULL_HANDLE};
        const uint64_t values[]{++submitted, slot ? slot->value : 0};
        const VkTimelineSemaphoreSubmitInfo timelines{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, nullptr, 0, nullptr, slot ? 2u : 1u, values};
        const VkSubmitInfo info{VK_STRUCTURE_TYPE_SUBMIT_INFO, &timelines, 0, nullptr, nullptr, 1, &cb, slot ? 2u : 1u, signals};
        VK_TRY(vkQueueSubmit(game.queue, 1, &info, VK_NULL_HANDLE));
    }
    void collect(unsigned frames) {
        gpuTimes.resize(2 * frames);
        VK_TRY(vkGetQueryPoolResults(game.gpu.device, stamps, 0, 2 * frames, 16 * frames, gpuTimes.data(), 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
    }
    double gpuTime(unsigned index) const { return double(gpuTimes[index]) * game.timestampPeriod * 1e-6 + gpuOffset; }
    // The shortest way back from the GPU tells how the clocks relate, to within some 0.05 ms.
    void calibrate() {
        idle();
        gpuOffset = 0;
        double least = INFINITY;
        for (int i = 0; i < 20; ++i) {
            submit(most, 0);
            idle();
            const double back = now();
            uint64_t stamp;
            VK_TRY(vkGetQueryPoolResults(game.gpu.device, stamps, 2 * most, 1, 8, &stamp, 8, VK_QUERY_RESULT_64_BIT));
            least = std::min(least, back - double(stamp) * game.timestampPeriod * 1e-6);
        }
        gpuOffset = least;
    }

public:
    static constexpr unsigned most = 512; // Frames of a run. One more pair of stamps is for calibrate().
    Loop(Headless& g, Xell& x) : game(g), xell(x) {
        for (auto& cb : commands) cb = game.commands();
        const VkQueryPoolCreateInfo pool{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, nullptr, 0, VK_QUERY_TYPE_TIMESTAMP, 2 * (most + 1), 0};
        VK_TRY(vkCreateQueryPool(game.gpu.device, &pool, nullptr, &stamps));
        const VkSemaphoreTypeCreateInfo counting{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, nullptr, VK_SEMAPHORE_TYPE_TIMELINE, 0};
        const VkSemaphoreCreateInfo semaphore{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &counting, 0};
        VK_TRY(vkCreateSemaphore(game.gpu.device, &semaphore, nullptr, &timeline));
        const auto local = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
        from = game.buffer(copyBytes, local), to = game.buffer(copyBytes, local);
        copyMs = .2;
        for (int i = 0; i < 40; ++i) submit(i, 20); // Clocks up.
        idle();
        collect(40);
        copyMs *= 20 / (gpuTime(79) - gpuTime(78));
    }
    ~Loop() {
        idle();
        generator.reset();
        vkDestroySemaphore(game.gpu.device, timeline, nullptr);
        vkDestroyQueryPool(game.gpu.device, stamps, nullptr);
        game.destroy(from), game.destroy(to);
    }
    void idle() { waitFor(submitted); }
    void stopGenerator() {
        idle();
        generator.reset();
    }
    // Null, or why there is no frame generation.
    const char* startGenerator(D3d12& d3d) {
        generator = std::make_unique<FrameGeneration>(&d3d, xell.context(), XESS_DLLS, output, input, false, 120);
        while (generator->state() == FrameGeneration::State::Starting) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return generator->state() == FrameGeneration::State::Failed ? generator->reason() : nullptr;
    }

    struct Result {
        double frame, sleep, sleepMost, gpu, gpuQueue, latency, answer;
        unsigned generated;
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
        unsigned generated = 0;
        std::vector<double> answering; // How long frame generation keeps the render thread.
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
                FrameGeneration::Slot* slot = nullptr;
                if (c.generate)
                    while (!(slot = generator->acquire())) {
                        if (generator->state() == FrameGeneration::State::Failed) std::fprintf(stderr, "%s\n", generator->reason()), std::_Exit(1);
                        std::this_thread::sleep_for(std::chrono::microseconds(50));
                    }
                submitting[i] = now();
                submit(i, c.gpu, slot);
                mark(i, id, Marker::SubmitEnd);
                mark(i, id, Marker::PresentStart);
                if (slot) {
                    FrameGeneration::Frame frame{};
                    frame.number = id;
                    for (int k = 0; k < 4; ++k) frame.view[k * 5] = frame.projection[k * 5] = 1;
                    frame.motionScaleX = frame.motionScaleY = 1;
                    frame.cut = !i;
                    generator->submit(slot, frame);
                    if (c.feed != Feed::PresentEarly) generated += generator->result(slot, 1'000'000'000).state == FrameGeneration::Result::Ready;
                }
                mark(i, id, Marker::PresentEnd);
                if (slot) {
                    if (c.feed == Feed::PresentEarly) generated += generator->result(slot, 1'000'000'000).state == FrameGeneration::Result::Ready;
                    generator->release(slot);
                    answering.push_back(now() - submitting[i]);
                }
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
        calibrate();
        collect(frames);
        std::vector<double> gpu, wait, latency;
        const unsigned warm = frames / 4; // XeLL has to learn first.
        for (unsigned i = warm; i < frames; ++i) {
            gpu.push_back(gpuTime(2 * i + 1) - gpuTime(2 * i));
            wait.push_back(gpuTime(2 * i) - submitting[i]);
            latency.push_back(gpuTime(2 * i + 1) - input[i]);
        }
        sleeping.erase(sleeping.begin(), sleeping.begin() + warm);
        const double steady = (gpuTime(2 * frames - 1) - gpuTime(2 * warm - 1)) / (frames - warm);
        return {steady, at(sleeping, .5), at(sleeping, .99), at(gpu, .5), at(wait, .5), at(latency, .5), at(answering, .5), generated, codes};
    }
};

void print(const Case& c, const Loop::Result& r) {
    std::printf("%-3s %7.3f | %4.1f %4.1f %4.1f | %7.2f %6.1f | %6.2f %6.2f | %6.2f %6.2f | %7.2f | %3u %5.2f | %s", c.lowLatency ? "on" : "off", c.limitUs / 1e3,
        c.gpu, c.simulation, c.render, r.frame, 1e3 / r.frame, r.sleep, r.sleepMost, r.gpu, r.gpuQueue, r.latency, r.generated, r.answer, feedNames[int(c.feed)]);
    for (auto [code, times] : r.codes)
        if (code) std::printf(", %d x \"%s\"", times, Xell::reason(code));
    std::printf("\n");
}
} // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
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
    Loop loop(game, xell);
    const auto wanted = [&](const char* option) { return std::any_of(argv + 1, argv + argc, [&](const char* a) { return !std::strcmp(a, option); }); };
    const bool generate = wanted("--generate");
    if (generate) {
        if (const char* reason = loop.startGenerator(*d3d)) return std::fprintf(stderr, "XeSS-FG: %s\n", reason), 1;
    }

    if (wanted("--check")) {
        const Case limited{false, 10000, 1, 1, 1}, free{true, 0, 1, 1, 1};
        const auto a = loop.run(limited, 200), b = loop.run(free, 200);
        print(limited, a), print(free, b);
        bool low = false;
        uint32_t limit = 1;
        return !(std::abs(a.frame - 10) < .2 && a.codes.size() == 1 && a.codes.count(0) && b.codes.size() == 1 && b.codes.count(0) && xell.mode(low, limit) >= 0 && low && !limit);
    }

    std::printf("XeLL %s\nlow   limit |  gpu  sim rend |   frame    fps |  sleep    99%% |    gpu  queue | latency | generated | markers\n", Xell::version());
    // One letter for each run of 120 frames: g generates, l only has low latency on, o has it off, all three as capitals with
    // a frame limit, - calls nothing. In between d destroys the generator, c creates one, and R starts XeLL and the generator again.
    const char* sequence = nullptr;
    for (int i = 1; i + 1 < argc; ++i)
        if (!std::strcmp(argv[i], "--sequence")) sequence = argv[i + 1];
    std::vector<Case> cases;
    if (sequence)
        for (const char* step = sequence; *step; ++step) {
            const double begin = now();
            const char* reason = nullptr;
            switch (*step) {
            case 'd': loop.stopGenerator(); break;
            case 'c': reason = loop.startGenerator(*d3d); break;
            case 'R':
                loop.stopGenerator();
                xell.destroy();
                if (xell.create(d3d->device()) < 0) reason = "no XeLL";
                else reason = loop.startGenerator(*d3d);
                break;
            default: {
                const bool generates = *step == 'g' || *step == 'G', limited = *step == 'G' || *step == 'L' || *step == 'O';
                const Case c{generates || *step == 'l' || *step == 'L', limited ? 16667u : 0u, 12, 3, 3, *step == '-' ? Feed::Off : Feed::All, generates};
                print(c, loop.run(c, 120));
                continue;
            }
            }
            if (reason) return std::fprintf(stderr, "%c: %s\n", *step, reason), 1;
            std::printf("%c took %.1f ms\n", *step, now() - begin);
        }
    else if (wanted("--markers")) {
        for (int feed = int(Feed::All); feed <= int(Feed::Dropped); ++feed)
            for (const uint32_t limit : {0, 16667})
                if (!generate || Feed(feed) != Feed::SameNumber) // XeSS-FG fails for good.
                    cases.push_back({true, limit, 12, 3, 3, Feed(feed), generate});
    } else
        for (const auto& load : {Case{false, 0, 12, 3, 3}, Case{false, 0, 3, 8, 3}, Case{false, 0, 3, 3, 8}, Case{false, 0, 1, 1, 1}}) {
            auto c = load;
            c.feed = Feed::Off;
            if (!generate) cases.push_back(c);
            for (const bool low : {false, true})
                for (const uint32_t limit : {0, 5000, 16667}) // XeSS-FG refuses to work without low latency.
                    if (low || !generate) c = load, c.lowLatency = low, c.limitUs = limit, c.generate = generate, cases.push_back(c);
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
