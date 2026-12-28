// The presenter with stand-ins for the game, for a generator inside the scene's pass (as FSR) and for one that answers
// later (as XeSS). Needs a Vulkan device with a headless surface, also one on the CPU. Skipped without one.
#include "../completion.hpp"
#include "../frames.hpp"
#include "../intel.hpp"
#include "../menu.hpp"
#include "../profile.hpp"
#include "../sync.hpp"
#include "../xess/tools/headless.hpp"

#include <SDL2/SDL.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>

using namespace sotr;
using Clock = std::chrono::steady_clock;
#define CHECK(...) do { if (!(__VA_ARGS__)) { std::fprintf(stderr, "%s, line %d: %s\n", scenario.c_str(), __LINE__, #__VA_ARGS__); std::fflush(stdout); std::_Exit(1); } } while (0)

namespace {
std::string scenario;
constexpr VkExtent2D size{64, 64};
constexpr uint32_t pieces = 10; // Command buffers of a scene, without our pass.
constexpr int displayHz = 240;

Headless game;
std::vector<float> times; // Of the generated images.
std::vector<bool> broken; // Those that XeSS does not deliver.
bool late;                // XeSS.

// ---- What the presenter does with the queue and the display.
struct Event {
    enum { Scene, Flip } kind;
    Clock::time_point at;
    uint32_t image{};        // Flip
    std::vector<int> pieces; // Scene: which, counting on over all frames.
    bool fence{};
};
std::mutex guard;
std::vector<Event> events;
std::vector<std::pair<VkCommandBuffer, int>> scenes; // Those on their way.
VkSemaphore answers{}; // The outputs() of XeSS.
PFN_vkQueueSubmit realSubmit;
PFN_vkQueuePresentKHR realPresent;
PFN_vkAcquireNextImageKHR realAcquire;
VkSwapchainKHR chain;
std::vector<VkImage> screens;
bool look; // Read every flip back. Not while timing.
std::vector<std::array<uint8_t, 8>> seen; // The interface and the picture beside it.
Headless::Buffer back;
VkCommandBuffer readCb;

VKAPI_ATTR VkResult VKAPI_CALL noteSubmit(VkQueue queue, uint32_t count, const VkSubmitInfo* info, VkFence fence) {
    {
        std::lock_guard hold(guard);
        Event event{Event::Scene, Clock::now()};
        for (uint32_t s = 0; s < count; ++s)
            for (uint32_t i = 0; i < info[s].commandBufferCount; ++i)
                for (auto& [cb, number] : scenes)
                    if (cb == info[s].pCommandBuffers[i]) event.pieces.push_back(number);
        event.fence = fence;
        for (uint32_t s = 0; s < count && times.size() > 1; ++s) // Several pictures of XeSS must not hold up the queue: the next scene would wait, too.
            for (uint32_t i = 0; i < info[s].waitSemaphoreCount; ++i) {
                if (info[s].pWaitSemaphores[i] != answers) continue;
                uint64_t reached;
                VK_TRY(vkGetSemaphoreCounterValue(game.gpu.device, answers, &reached));
                CHECK(static_cast<const VkTimelineSemaphoreSubmitInfo*>(info[s].pNext)->pWaitSemaphoreValues[i] <= reached);
            }
        if (!event.pieces.empty()) events.push_back(std::move(event));
    }
    return realSubmit(queue, count, info, fence);
}
VKAPI_ATTR VkResult VKAPI_CALL notePresent(VkQueue queue, const VkPresentInfoKHR* info) {
    const auto image = info->pImageIndices[0];
    if (look) {
        VK_TRY(vkQueueWaitIdle(queue));
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        VK_TRY(vkBeginCommandBuffer(readCb, &begin));
        auto b = imageBarrier(screens[image], VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, anyWrite, transferRead);
        barrier(readCb, {}, {&b, 1});
        const VkBufferImageCopy parts[]{{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {8, 8, 0}, {1, 1, 1}}, {4, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {48, 48, 0}, {1, 1, 1}}};
        vkCmdCopyImageToBuffer(readCb, screens[image], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, back.buffer, 2, parts);
        b = imageBarrier(screens[image], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, transferRead, untouched);
        barrier(readCb, {}, {&b, 1});
        barrier(readCb, transferWrite, hostRead);
        VK_TRY(vkEndCommandBuffer(readCb));
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &readCb;
        VK_TRY(realSubmit(queue, 1, &submit, {}));
        VK_TRY(vkQueueWaitIdle(queue));
        std::memcpy(seen.emplace_back().data(), back.data, 8);
    }
    {
        std::lock_guard hold(guard);
        events.push_back({Event::Flip, Clock::now(), image});
    }
    return realPresent(queue, info);
}

// ---- The game's pictures. Green is the time in frames, red says who made it.
struct Kept {
    Image image;
    VkDeviceMemory memory{};
};
Kept keep(VkFormat format) {
    Kept k;
    k.image = game.image(size, format, k.memory);
    return k;
}
Kept depth, motion;
Kept inScene; // What the FSR stand-in makes.
double frameTime; // The one that is being recorded.
constexpr double span = 8; // Frames until green starts again.
float green(double time) { return float(0.2 + 0.6 * std::fmod(time, span) / span); }
// The grading takes the fourth root.
VkClearColorValue color(double time, float red) { return {.float32 = {std::pow(red, 4.f), std::pow(green(time), 4.f), 0, 1}}; }

void clear(VkCommandBuffer cb, const Image& image, VkClearColorValue value, uint32_t owner = VK_QUEUE_FAMILY_IGNORED) {
    const VkImageSubresourceRange all{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    const auto before = imageBarrier(image.image, VK_IMAGE_LAYOUT_UNDEFINED, image.layout, anyWrite | computeRead, transferWrite);
    barrier(cb, {}, {&before, 1});
    vkCmdClearColorImage(cb, image.image, image.layout, &value, 1, &all);
    auto after = imageBarrier(image.image, image.layout, image.layout, transferWrite, owner == VK_QUEUE_FAMILY_IGNORED ? computeRead : untouched);
    if (owner != VK_QUEUE_FAMILY_IGNORED) after.srcQueueFamilyIndex = game.family, after.dstQueueFamilyIndex = owner;
    barrier(cb, {}, {&after, 1});
}
} // namespace

// ---- What the presenter needs of the rest of the layer.
extern "C" {
SDL_Window* SDL_GetKeyboardFocus() { return reinterpret_cast<SDL_Window*>(1); }
int SDL_GetWindowDisplayIndex(SDL_Window*) { return 0; }
int SDL_GetCurrentDisplayMode(int, SDL_DisplayMode* mode) { return mode->refresh_rate = displayHz, 0; }
}
namespace sotr {
std::atomic<unsigned> profiling{}, abVariant{};
void profileBegin(VkCommandBuffer, const VkCommandBufferBeginInfo&) {}
void profileEnd(VkCommandBuffer) {}
void profileEffect(VkCommandBuffer, const char*) {}
void profileSubmit(uint32_t, const VkSubmitInfo*) {}
void addStall(Stall, Clock::duration) {}
void markSubmission() {}
void markLastSubmission() {}
unsigned withdrawn;
void withdraw(Feature, unsigned) { ++withdrawn; }
Image generate(VkCommandBuffer cb, float at) {
    clear(cb, inScene.image, color(frameTime - 1 + at, 0.4f));
    return inScene.image;
}

// The stand-in for XeSS. Its commands follow the scene on the same queue.
uint32_t presentNumber;
void holdFrames(std::chrono::nanoseconds, std::chrono::nanoseconds) {}
uint32_t presentedNumber() { return late ? presentNumber : 0; }
struct FrameGeneration::Impl {};
struct Stand {
    struct Entry : FrameGeneration::Slot {
        Kept kept[8];
        VkCommandBuffer cb;
        bool used{};
        uint64_t done{}, first{};
        uint32_t number{};
    } entries[4];
    VkSemaphore input{}, output{};
    uint64_t lastInput{}, lastOutput{};
    uint32_t counted{};
    // The one that answers late: after the scene, and then so long for each picture.
    std::chrono::microseconds work{};
    VkSemaphore drawn{};
    std::jthread thread;
    std::mutex lock;
    std::condition_variable_any more;
    struct Job {
        uint64_t input, last; // What it waits for, and its last picture.
        Clock::time_point given;
    };
    std::deque<Job> jobs;
    std::vector<double> took; // From the scene's submission to the last picture, in ms.
}* stand;
namespace {
struct Holder { // For the layer's FrameGeneration needs a device of its own.
    alignas(FrameGeneration) unsigned char bytes[sizeof(FrameGeneration)];
};
Holder holder;
FrameGeneration* intel() { return reinterpret_cast<FrameGeneration*>(holder.bytes); }
}
FrameGeneration* intelFrames() { return late ? intel() : nullptr; }
std::span<const float> FrameGeneration::times() const { return ::times; }
VkSemaphore FrameGeneration::inputs() const { return stand->input; }
VkSemaphore FrameGeneration::outputs() const { return stand->output; }
void FrameGeneration::enable(bool) {}
void FrameGeneration::skip(uint32_t number) {
    CHECK(number == stand->counted + 1);
    stand->counted = number;
}
FrameGeneration::Slot* FrameGeneration::acquire() {
    for (auto& e : stand->entries)
        if (!e.used && game.wait(stand->output, e.done, 0)) return e.used = true, e.value = ++stand->lastInput, &e;
    return nullptr;
}
void FrameGeneration::release(Slot* slot) { static_cast<Stand::Entry*>(slot)->used = false; }
void FrameGeneration::submit(Slot* slot, const Frame& frame) {
    auto& e = static_cast<Stand::Entry&>(*slot);
    CHECK(frame.number == stand->counted + 1);
    stand->counted = e.number = frame.number;
    e.first = stand->lastOutput;
    e.done = stand->lastOutput += ::times.size();
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    VK_TRY(vkBeginCommandBuffer(e.cb, &begin));
    for (size_t i = 0; i < ::times.size(); ++i) {
        // Graded already, so without the fourth power.
        const VkClearColorValue value{.float32 = {0.7f, green(frame.jitterX * 1000 - 1 + ::times[i]), 0, 1}};
        clear(e.cb, e.generated[i], value, VK_QUEUE_FAMILY_EXTERNAL);
    }
    VK_TRY(vkEndCommandBuffer(e.cb));
    const VkPipelineStageFlags everything = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkTimelineSemaphoreSubmitInfo values{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, nullptr, 1, &e.value, 1, &e.done};
    const bool slow = stand->work.count();
    VkSubmitInfo info{VK_STRUCTURE_TYPE_SUBMIT_INFO, &values, 1, &stand->input, &everything, 1, &e.cb, 1, slow ? &stand->drawn : &stand->output};
    VK_TRY(reinterpret_cast<PFN_vkQueueSubmit>(sharedDeviceProc(game.gpu.device, "vkQueueSubmit"))(game.queue, 1, &info, {}));
    if (!slow) return;
    std::lock_guard hold(stand->lock);
    stand->jobs.push_back({e.value, e.done, Clock::now()});
    stand->more.notify_one();
}
void answerLate(std::stop_token stop) {
    std::unique_lock hold(stand->lock);
    while (stand->more.wait(hold, stop, [] { return !stand->jobs.empty(); })) {
        const auto [input, last, given] = stand->jobs.front();
        stand->jobs.pop_front();
        hold.unlock();
        CHECK(game.wait(stand->input, input) && game.wait(stand->drawn, last));
        auto at = Clock::now();
        for (uint64_t value = last - ::times.size() + 1; value <= last; ++value) {
            std::this_thread::sleep_until(at += stand->work);
            const VkSemaphoreSignalInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, nullptr, stand->output, value};
            VK_TRY(vkSignalSemaphore(game.gpu.device, &info));
        }
        hold.lock();
        stand->took.push_back(std::chrono::duration<double, std::milli>(Clock::now() - given).count());
    }
}
FrameGeneration::Result FrameGeneration::result(Slot* slot, uint64_t, uint32_t picture) {
    const auto& e = static_cast<Stand::Entry&>(*slot);
    CHECK(picture < ::times.size());
    if (broken[picture]) return {Result::None, 0, "left out by the test"};
    const uint64_t value = e.done - ::times.size() + 1 + picture;
    if (stand->work.count()) CHECK(game.wait(stand->output, value)); // Nobody may wait on a queue for what the CPU signals later.
    return {Result::Ready, value, nullptr};
}
FrameGeneration::~FrameGeneration() {}
} // namespace sotr

namespace {
struct Run {
    unsigned images;
    bool xess;
    VkPresentModeKHR mode = VK_PRESENT_MODE_MAILBOX_KHR;
    std::vector<unsigned> missing{};
    unsigned then = 0; // From the middle of the run on, so many images. Zero: no change.
    unsigned room = 0; // The swapchain is made for so many generated images. Zero: for all.
    int frames = 24;
    std::chrono::microseconds work{}; // Of a generator that answers late, for each image. The scene takes 4 ms, and the game does not wait.
    std::chrono::microseconds period{}; // Zero: as fast as it goes, and look at the pictures.
};

template <class F> F hook(const char* name) { return reinterpret_cast<F>(presentationProc(name)); }

// Plays the game. Every frame: scene, last submission, present. The next scene comes at once.
void play(const Run& run, VkSurfaceKHR surface, const Interface& ui, const Kept& hud, Kept (&upscaled)[3], Headless::Buffer& work) {
    scenario = std::string(run.xess ? "XeSS" : "FSR") + ", " + std::to_string(run.images) + " images" + (run.mode == VK_PRESENT_MODE_FIFO_KHR ? ", FIFO" : "") +
               (run.missing.empty() ? "" : ", without number " + std::to_string(run.missing[0]) + (run.missing.size() > 1 ? " and more" : "")) +
               (run.room ? ", room for " + std::to_string(run.room) : "") + (run.then ? ", then " + std::to_string(run.then) : "") + (run.period.count() ? ", timed" : run.work.count() ? ", answers late" : "");
    const auto device = game.gpu.device;
    const auto choose = [&](unsigned images) {
        times.clear();
        for (unsigned i = 1; i <= images; ++i) times.push_back(float(i) / float(images + 1));
        // The real one has these for its second stage.
        for (auto& e : stand->entries) e.halfDepth = images == 3 ? e.kept[6].image : Image{}, e.halfMotion = images == 3 ? e.kept[7].image : Image{};
    };
    choose(run.images);
    broken.assign(run.images, false);
    for (unsigned i : run.missing) broken[i] = true;
    late = run.xess;
    look = !run.period.count() && !run.work.count();
    stand->work = run.work;
    stand->took.clear();
    if (run.work.count()) {
        const uint64_t here = stand->lastOutput;
        const VkSemaphoreSignalInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, nullptr, stand->drawn, here};
        uint64_t before;
        VK_TRY(vkGetSemaphoreCounterValue(device, stand->drawn, &before));
        if (before < here) VK_TRY(vkSignalSemaphore(device, &info));
        stand->thread = std::jthread(answerLate);
    }
    events.clear(), seen.clear(), scenes.clear();

    VkSurfaceCapabilitiesKHR caps;
    VK_TRY(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(game.gpu.physical, surface, &caps));
    VkSwapchainCreateInfoKHR swap{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    swap.surface = surface;
    swap.minImageCount = swapchainImages(caps.minImageCount, caps.minImageCount, caps.maxImageCount, run.room ? run.room : std::max(run.images, run.then));
    swap.imageFormat = VK_FORMAT_R8G8B8A8_UNORM;
    swap.imageExtent = size;
    swap.imageArrayLayers = 1;
    swap.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    swap.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    swap.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    swap.presentMode = run.mode;
    VK_TRY(vkCreateSwapchainKHR(device, &swap, nullptr, &chain));
    uint32_t count = 0;
    VK_TRY(vkGetSwapchainImagesKHR(device, chain, &count, nullptr));
    screens.resize(count);
    VK_TRY(vkGetSwapchainImagesKHR(device, chain, &count, screens.data()));

    struct Turn {
        VkCommandBuffer scene[pieces], end;
        VkFence scenes, ends;
        VkSemaphore acquired;
    } turns[3];
    std::vector<VkSemaphore> presentable(count);
    const VkSemaphoreCreateInfo semaphore{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    const VkFenceCreateInfo signalled{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, VK_FENCE_CREATE_SIGNALED_BIT};
    for (auto& s : presentable) VK_TRY(vkCreateSemaphore(device, &semaphore, nullptr, &s));
    for (auto& t : turns) {
        for (auto& cb : t.scene) cb = game.commands();
        t.end = game.commands();
        VK_TRY(vkCreateFence(device, &signalled, nullptr, &t.scenes));
        VK_TRY(vkCreateFence(device, &signalled, nullptr, &t.ends));
        VK_TRY(vkCreateSemaphore(device, &semaphore, nullptr, &t.acquired));
    }
    const VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    const auto submit = hook<PFN_vkQueueSubmit>("vkQueueSubmit");
    const auto wait = hook<PFN_vkWaitForFences>("vkWaitForFences");

    gameFrames.forget();
    auto next = Clock::now();
    std::vector<Clock::time_point> arrivals;
    for (int i = 0; i < run.frames; ++i) {
        auto& t = turns[i % 3];
        const VkFence both[]{t.scenes, t.ends};
        VK_TRY(wait(device, 2, both, VK_TRUE, UINT64_MAX));
        VK_TRY(vkResetFences(device, 2, both));
        frameTime = i + 1;
        if (run.work.count()) std::this_thread::sleep_for(std::chrono::milliseconds(4));
        const auto& picture = upscaled[i % 3];
        for (uint32_t k = 0; k < pieces; ++k) {
            VK_TRY(vkBeginCommandBuffer(t.scene[k], &begin));
            if (!k) {
                clear(t.scene[k], picture.image, color(frameTime, 0.2f));
                clear(t.scene[k], hud.image, {.float32 = {0, 0, 1, 1}}); // Covered everywhere, but `cut` below opens a part.
                const VkImageCopy cut{{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {32, 32, 0}, {32, 32, 1}};
                barrier(t.scene[k], computeRead, transferWrite);
                vkCmdCopyImage(t.scene[k], ui.overlay.image, VK_IMAGE_LAYOUT_GENERAL, hud.image.image, VK_IMAGE_LAYOUT_GENERAL, 1, &cut);
                barrier(t.scene[k], transferWrite, computeRead);
            }
            if (run.period.count()) { // Something that takes time.
                vkCmdFillBuffer(t.scene[k], work.buffer, 0, VK_WHOLE_SIZE, uint32_t(i));
                barrier(t.scene[k], transferWrite, transferWrite);
            }
            VK_TRY(vkEndCommandBuffer(t.scene[k]));
        }
        {
            std::lock_guard hold(guard);
            if (scenes.size() == 3 * pieces) scenes.erase(scenes.begin(), scenes.begin() + pieces);
            for (int k = 0; k < int(pieces); ++k) scenes.emplace_back(t.scene[k], i * int(pieces) + k);
        }
        if (run.then && i == run.frames / 2) { // As the layer does it, once nothing uses the last generator any more.
            VK_TRY(waitForDevice(device));
            forgetGeneration();
            for (auto& e : stand->entries) e.used = false;
            choose(run.then);
        }
        const auto frame = gameFrames.record(t.scene[pieces - 1]);
        Output made{picture.image, depth.image, motion.image, !i, run.xess ? unsigned(XessGenerator) : times.size() > 1 ? unsigned(FsrThree) : unsigned(FsrGenerator)};
        Camera camera{};
        camera.jitterX = float(frameTime / 1000); // Tells the stand-in the time.
        auto shown = ui;
        shown.overlay = {};
        recordGeneration(game.gpu, game.family, frame, t.scene[pieces - 1], shown, made, camera, VK_FORMAT_R8G8B8A8_UNORM);
        VkSubmitInfo scene{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        scene.commandBufferCount = pieces;
        scene.pCommandBuffers = t.scene;
        VK_TRY(submit(game.queue, 1, &scene, t.scenes));

        uint32_t index;
        VK_TRY(hook<PFN_vkAcquireNextImageKHR>("vkAcquireNextImageKHR")(device, chain, UINT64_MAX, t.acquired, {}, &index));
        VK_TRY(vkBeginCommandBuffer(t.end, &begin));
        Image screen{screens[index], {}, size, swap.imageFormat, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL};
        const VkClearColorValue real{.float32 = {0.2f, green(frameTime), 1, 1}};
        clear(t.end, screen, real);
        const auto presentingLayout = imageBarrier(screen.image, screen.layout, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, transferWrite, untouched);
        barrier(t.end, {}, {&presentingLayout, 1});
        VK_TRY(vkEndCommandBuffer(t.end));
        const VkPipelineStageFlags everything = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        VkSubmitInfo last{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 1, &t.acquired, &everything, 1, &t.end, 1, &presentable[index]};
        VK_TRY(submit(game.queue, 1, &last, t.ends));

        if (run.period.count()) {
            VK_TRY(wait(device, 1, &t.scenes, VK_TRUE, UINT64_MAX)); // Its GPU is the bottleneck.
            std::this_thread::sleep_until(next += run.period);
        }
        arrivals.push_back(Clock::now());
        const auto number = gameFrames.present();
        CHECK(number == frame);
        presentNumber += late;
        VkPresentInfoKHR info{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, nullptr, 1, &presentable[index], 1, &chain, &index};
        VK_TRY(present(game.gpu, game.queue, game.family, info, swap, number, caps.minImageCount, Generating::On));
        VK_TRY(finishFrame(game.queue));
        endFrame();
    }
    VK_TRY(waitForDevice(device));
    stand->thread = {};

    // Every piece once and in order, and no fence before the last one of its scene. It may also follow alone.
    int expected = 0;
    for (const auto& e : events) {
        for (int p : e.pieces) CHECK(p == expected++);
        if (e.fence && !e.pieces.empty()) CHECK(e.pieces.back() % int(pieces) == int(pieces) - 1);
    }
    CHECK(expected == run.frames * int(pieces));

    const unsigned most = run.room ? std::min(run.room, run.images) : run.images;
    std::vector<Clock::time_point> flips;
    for (const auto& e : events) if (e.kind == Event::Flip) flips.push_back(e.at);
    if (run.then) CHECK(flips.size() == size_t(run.frames / 2) * (run.images + 1 + run.then + 1));
    else CHECK(flips.size() == size_t(run.frames) * (most + 1));
    if (run.then) {
    } else if (run.work.count()) {
        // The next frame is made while the images of this one flip, so the longer of both counts and not their sum. If the
        // generator waited for the last flip, a frame would take its time once per image, as the flips keep even.
        const double needs = std::chrono::duration<double, std::milli>(run.work).count() * run.images, ceiling = double(most + 1) * 1000 / 0.98 / displayHz;
        std::vector<double> took;
        for (size_t i = flips.size() / 2; i + most + 1 < flips.size(); i += most + 1) took.push_back(std::chrono::duration<double, std::milli>(flips[i + most + 1] - flips[i]).count());
        std::ranges::sort(took);
        std::ranges::sort(stand->took);
        const double median = took[took.size() / 2], really = stand->took[stand->took.size() / 2];
        std::printf("%s: a frame every %.2f ms, the ceiling allows %.2f and the generator needs %.2f, really %.2f%s\n", scenario.c_str(), median, ceiling, needs, really,
                    median > 1.25 * std::max(ceiling, needs) ? ". Too long, unless this computer is busy" : "");
        CHECK(median > ceiling - 0.2);
        // One image leaves too little between right and wrong for a busy computer.
        CHECK(run.images == 1 || median < 0.95 * really * (most + 1));
    } else if (look) {
        const auto near = [](double a, double b) { return std::abs(a - b) < 0.02; };
        for (size_t i = 0; i < seen.size(); ++i) {
            const double frame = double(i / (most + 1) + 1), flip = double(i % (most + 1) + 1);
            const auto& s = seen[i];
            const double red = s[4] / 255., time = (s[5] / 255. - 0.2) / 0.6 * span;
            const bool rendered = flip == most + 1;
            CHECK(s[2] == 255); // The interface is over all of them.
            if (!rendered && run.missing.empty()) CHECK(near(red, run.xess ? 0.7 : 0.4));
            if (rendered) CHECK(near(red, 0.2));
            const double wanted = frame - 1 + flip / (most + 1);
            double real = wanted;
            if (!rendered && !run.missing.empty()) { // The next one there is.
                auto which = unsigned(flip) - 1;
                while (which < run.images && broken[which]) ++which;
                real = frame - 1 + double(which + 1) / (run.images + 1);
            }
            if (std::abs(time - std::fmod(real, span)) > 0.16) {
                std::fprintf(stderr, "%s: flip %zu shows %.2f instead of %.2f\n", scenario.c_str(), i, time, real);
                std::exit(1);
            }
        }
    } else {
        // How far the gaps of the second half are from what they should be, in ms: the median.
        const auto uneven = [](const std::vector<Clock::time_point>& at, double even) {
            std::vector<double> off;
            for (size_t i = at.size() / 2; i < at.size(); ++i) off.push_back(std::abs(std::chrono::duration<double, std::milli>(at[i] - at[i - 1]).count() - even));
            std::ranges::sort(off);
            return off[off.size() / 2];
        };
        const double period = std::chrono::duration<double, std::milli>(run.period).count(), even = period / (most + 1), shortest = 1000 / 0.98 / displayHz;
        for (size_t i = 1; i < flips.size(); ++i) CHECK(std::chrono::duration<double, std::milli>(flips[i] - flips[i - 1]).count() > shortest - 0.1);
        // A busy computer upsets the frames before the presenter gets them.
        const double before = uneven(arrivals, period), after = uneven(flips, even);
        const bool calm = before < 0.1;
        unsigned cut = 0, flipped = 0, overlapped = 0;
        for (const auto& e : events) {
            if (e.kind == Event::Flip) ++flipped;
            if (e.pieces.empty()) continue;
            cut += e.pieces.size() < pieces;
            const auto end = unsigned(e.pieces.back()) + 1;
            if (end % pieces == 0 && flipped < (end / pieces - 1) * (most + 1)) ++overlapped;
        }
        std::printf("%s: %.2f ms between flips, off by %.2f ms%s; %.1f pieces per scene\n", scenario.c_str(), even, after, calm ? "" : ", not judged on this busy computer",
                    double(std::ranges::count_if(events, [](auto& e) { return !e.pieces.empty(); })) / double(run.frames));
        CHECK(!calm || after < even / 4);
        // A small XeSS 2x scene can fit in one piece. Its last command
        // should still run before the previous pair's real image flips.
        if (run.xess && run.images == 1) CHECK(overlapped);
        else CHECK(cut);
    }

    releaseSwapchainCopies();
    destroyPresentation();
    for (auto& e : stand->entries) e.used = false;
    vkDestroySwapchainKHR(device, chain, nullptr);
    for (auto s : presentable) vkDestroySemaphore(device, s, nullptr);
    for (auto& t : turns) {
        vkFreeCommandBuffers(device, game.pool, pieces, t.scene);
        vkFreeCommandBuffers(device, game.pool, 1, &t.end);
        vkDestroyFence(device, t.scenes, nullptr), vkDestroyFence(device, t.ends, nullptr);
        vkDestroySemaphore(device, t.acquired, nullptr);
    }
}
} // namespace

int main() {
    game.instanceExtensions = {VK_KHR_SURFACE_EXTENSION_NAME, VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME};
    game.extensions = {VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME};
    if (!game.create()) return std::printf("skipped: no device with a headless surface\n"), 77;
    const auto device = game.gpu.device;
    game.gpu.setLoaderData = [](VkDevice, void*) { return VK_SUCCESS; };
    pipelineBarrier2 = vkCmdPipelineBarrier2;
    realSubmit = vkQueueSubmit, realPresent = vkQueuePresentKHR;
    vkQueueSubmit = noteSubmit, vkQueuePresentKHR = notePresent;
    openCompletion(device, true);
    sampleDisplayRefresh();
    CHECK(displayRefresh() == uint32_t(displayHz));

    VkSurfaceKHR surface;
    const VkHeadlessSurfaceCreateInfoEXT headless{VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT};
    VK_TRY(vkCreateHeadlessSurfaceEXT(game.gpu.instance, &headless, nullptr, &surface));
    VkBool32 presents = VK_FALSE;
    VK_TRY(vkGetPhysicalDeviceSurfaceSupportKHR(game.gpu.physical, 0, surface, &presents));
    CHECK(presents);
    // The worker reads back while the game records.
    auto reader = game;
    const VkCommandPoolCreateInfo pool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, game.family};
    VK_TRY(vkCreateCommandPool(device, &pool, nullptr, &reader.pool));
    readCb = reader.commands();
    back = game.buffer(8);
    auto work = game.buffer(4 << 20, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    inScene = keep(VK_FORMAT_R16G16B16A16_SFLOAT), depth = keep(VK_FORMAT_R32_SFLOAT), motion = keep(VK_FORMAT_R16G16_SFLOAT);
    Kept upscaled[3], hud = keep(VK_FORMAT_R8G8B8A8_UNORM), open = keep(VK_FORMAT_R8G8B8A8_UNORM);
    for (auto& u : upscaled) u = keep(VK_FORMAT_R16G16B16A16_SFLOAT);

    // The stand-in for XeSS.
    stand = new Stand;
    VkSemaphoreTypeCreateInfo timeline{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, nullptr, VK_SEMAPHORE_TYPE_TIMELINE, 0};
    const VkSemaphoreCreateInfo semaphore{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &timeline};
    VK_TRY(vkCreateSemaphore(device, &semaphore, nullptr, &stand->input));
    VK_TRY(vkCreateSemaphore(device, &semaphore, nullptr, &stand->output));
    answers = stand->output;
    VK_TRY(vkCreateSemaphore(device, &semaphore, nullptr, &stand->drawn));
    for (auto& e : stand->entries) {
        for (int k = 0; k < 4; ++k) e.kept[k] = keep(VK_FORMAT_R8G8B8A8_UNORM);
        for (int k : {4, 6}) e.kept[k] = keep(VK_FORMAT_R32_SFLOAT), e.kept[k + 1] = keep(VK_FORMAT_R16G16_SFLOAT);
        for (int k = 0; k < 3; ++k) e.generated[k] = e.kept[k].image;
        e.color = e.kept[3].image, e.depth = e.kept[4].image, e.motion = e.kept[5].image;
        e.cb = game.commands();
    }

    // Grading that changes nothing, and the constants of the display.
    constexpr uint32_t side = 64;
    auto table = game.buffer(side * side * side * 4), constants = game.buffer(256);
    for (uint32_t i = 0; i < side * side * side; ++i) {
        const uint32_t at[]{i % side, i / side % side, i / side / side, side - 1};
        for (int k = 0; k < 4; ++k) table.data[i * 4 + k] = uint8_t((at[k] * 255 + (side - 1) / 2) / (side - 1));
    }
    const float display[8]{1, 1, 1, 1, 1000, 1, 1, 1};
    std::memcpy(constants.data, display, sizeof display);
    VkImageCreateInfo cube{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, nullptr, 0, VK_IMAGE_TYPE_3D, VK_FORMAT_R8G8B8A8_UNORM, {side, side, side}, 1, 1, VK_SAMPLE_COUNT_1_BIT};
    cube.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    Image lut{{}, {}, {side, side}, cube.format, VK_IMAGE_LAYOUT_GENERAL};
    VK_TRY(vkCreateImage(device, &cube, nullptr, &lut.image));
    VkMemoryRequirements need;
    vkGetImageMemoryRequirements(device, lut.image, &need);
    VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, need.size, 0};
    while (!(need.memoryTypeBits >> allocation.memoryTypeIndex & 1)) allocation.memoryTypeIndex++;
    VkDeviceMemory lutMemory;
    VK_TRY(vkAllocateMemory(device, &allocation, nullptr, &lutMemory));
    VK_TRY(vkBindImageMemory(device, lut.image, lutMemory, 0));
    const VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, nullptr, 0, lut.image, VK_IMAGE_VIEW_TYPE_3D, cube.format, {}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VK_TRY(vkCreateImageView(device, &view, nullptr, &lut.view));
    game.submit(readCb, [&](VkCommandBuffer cb) {
        const auto before = imageBarrier(lut.image, VK_IMAGE_LAYOUT_UNDEFINED, lut.layout, untouched, transferWrite);
        barrier(cb, {}, {&before, 1});
        const VkBufferImageCopy all{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {}, cube.extent};
        vkCmdCopyBufferToImage(cb, table.buffer, lut.image, lut.layout, 1, &all);
        barrier(cb, transferWrite, computeRead);
        clear(cb, open.image, {});
        for (auto* k : {&depth, &motion}) clear(cb, k->image, {});
    });
    VK_TRY(vkQueueWaitIdle(game.queue));
    // The overlay is not part of the picture here, only the hole in the interface.
    const Interface ui{hud.image, lut, open.image, constants.buffer, 0, 1};

    using namespace std::chrono_literals;
    const Run runs[]{
        {1, false}, {2, false}, {1, true}, {2, true}, {3, true},
        {.images = 2, .xess = false, .mode = VK_PRESENT_MODE_FIFO_KHR}, {.images = 3, .xess = true, .mode = VK_PRESENT_MODE_FIFO_KHR},
        {.images = 1, .xess = true, .missing = {0}}, {.images = 3, .xess = true, .missing = {0}}, {.images = 3, .xess = true, .missing = {1}},
        {.images = 3, .xess = true, .missing = {2}}, {.images = 3, .xess = true, .missing = {0, 1, 2}}, {.images = 2, .xess = true, .missing = {0, 1}},
        {.images = 2, .xess = false, .room = 1}, {.images = 3, .xess = true, .room = 1}, {.images = 3, .xess = true, .room = 2},
        {.images = 1, .xess = false, .then = 2}, {.images = 2, .xess = false, .then = 1}, {.images = 1, .xess = true, .then = 3}, {.images = 3, .xess = true, .then = 1},
        {.images = 1, .xess = true, .frames = 80, .work = 6ms}, {.images = 2, .xess = true, .frames = 80, .work = 6ms}, {.images = 3, .xess = true, .frames = 80, .work = 6ms},
        {.images = 1, .xess = false, .frames = 60, .period = 24ms}, {.images = 2, .xess = false, .frames = 60, .period = 24ms},
        {.images = 1, .xess = true, .frames = 60, .period = 24ms}, {.images = 2, .xess = true, .frames = 60, .period = 24ms}, {.images = 3, .xess = true, .frames = 60, .period = 24ms},
    };
    for (const auto& run : runs) play(run, surface, ui, hud, upscaled, work);
    CHECK(!withdrawn);

    vkDeviceWaitIdle(device);
    closeCompletion();
    for (auto& e : stand->entries) for (auto& k : e.kept) game.destroy(k.image, k.memory);
    for (auto k : {&inScene, &depth, &motion, &hud, &open, &upscaled[0], &upscaled[1], &upscaled[2]}) game.destroy(k->image, k->memory);
    game.destroy(lut, lutMemory);
    for (auto b : {&back, &work, &table, &constants}) game.destroy(*b);
    vkDestroySemaphore(device, stand->input, nullptr), vkDestroySemaphore(device, stand->output, nullptr), vkDestroySemaphore(device, stand->drawn, nullptr);
    vkDestroyCommandPool(device, reader.pool, nullptr);
    vkDestroySurfaceKHR(game.gpu.instance, surface, nullptr);
    game.destroy();
    std::puts("ok");
}
