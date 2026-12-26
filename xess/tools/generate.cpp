// Feeds XeSS Frame Generation a synthetic scene the way the layer will, compares what comes out with the true
// picture in between, and measures. xess_generate <folder of Intel's DLLs> <libvkd3d-proton-d3d12core.so> [name=value ...]
#include "../frame_generation.hpp"
#include "../d3d12.hpp"
#include "../latency.hpp"
#include "../../sync.hpp"
#include "headless.hpp"

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <time.h>
#include <unistd.h>
#include <vector>

using namespace sotr;
namespace {
double now() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return double(t.tv_sec) * 1e3 + double(t.tv_nsec) / 1e6;
}
int option(int argc, char** argv, const char* name, int fallback) {
    const std::string start = std::string(name) + "=";
    for (int i = 3; i < argc; i++)
        if (!std::strncmp(argv[i], start.c_str(), start.size())) return std::atoi(argv[i] + start.size());
    return fallback;
}
template <class F> void rows(uint32_t count, F body) {
    std::vector<std::thread> threads;
    for (uint32_t t = 0; t < 8; t++) threads.emplace_back([=] { for (uint32_t y = t; y < count; y += 8) body(y); });
    for (auto& t : threads) t.join();
}

// A patterned wall that moves left and a patterned disc in front of it that moves right and down. Lengths are parts of the height.
struct Scene {
    uint32_t width, height;
    static constexpr float wall[2]{-0.006f, 0}, disc[2]{0.009f, 0.004f}, radius = 0.2f;
    float discX(float t) const { return 0.45f + disc[0] * t; }
    float discY(float t) const { return 0.35f + disc[1] * t; }
    // How much of the pixel is disc.
    float cover(float u, float v, float t, float pixel) const {
        return std::clamp((radius - std::hypot(u - discX(t), v - discY(t))) / pixel + 0.5f, 0.f, 1.f);
    }
    uint32_t color(uint32_t x, uint32_t y, float t) const {
        const float pixel = 1.f / float(height), u = (float(x) + 0.5f) * pixel, v = (float(y) + 0.5f) * pixel, c = cover(u, v, t, pixel);
        const auto pattern = [](float a, float b, float f) { return 0.5f + 0.25f * std::sin(a * f) * std::sin(b * f * 0.8f) + 0.2f * std::sin((a + b) * f * 0.37f); };
        const float a = u - wall[0] * t, b = v, p = u - discX(t), q = v - discY(t);
        uint32_t out = 0xff000000;
        for (int i = 0; i < 3; i++) {
            const float back = pattern(a, b, 40.f + 25.f * float(i)), front = 0.3f + 0.7f * pattern(p, q, 90.f - 20.f * float(i));
            out |= uint32_t(std::clamp(back * (1 - c) + front * c, 0.f, 1.f) * 255.f + 0.5f) << (8 * i);
        }
        return out;
    }
};
uint16_t half(float f) { // Enough for motion: no NaN, tiny values become zero.
    uint32_t bits;
    std::memcpy(&bits, &f, 4);
    const int exponent = int(bits >> 23 & 255) - 112;
    return uint16_t(bits >> 16 & 0x8000 | (exponent <= 0 ? 0 : uint32_t(exponent) << 10 | (bits >> 13 & 1023)));
}
// How far disc and wall have moved from the frame before (0) to this one (1): where the picture fits the scene best.
struct Way {
    double disc, wall;
};
Way moved(const Scene& scene, const uint32_t* picture, float t) {
    double errors[2][3]{};
    for (uint32_t y = 0; y < scene.height; y += 3)
        for (uint32_t x = 0; x < scene.width; x += 3) {
            const float pixel = 1.f / float(scene.height), u = (float(x) + 0.5f) * pixel, v = (float(y) + 0.5f) * pixel;
            const float before = scene.cover(u, v, t - 1, 4 * pixel), after = scene.cover(u, v, t, 4 * pixel);
            const int wall = before + after == 0;
            if (!wall && before + after != 2) continue; // The edge between them.
            for (int k = 0; k < 3; k++) {
                const uint32_t real = scene.color(x, y, t - 0.75f + 0.25f * float(k)), got = picture[size_t(y) * scene.width + x];
                for (int c = 0; c < 24; c += 8) {
                    const double d = double(real >> c & 255) - double(got >> c & 255);
                    errors[wall][k] += d * d;
                }
            }
        }
    const auto lowest = [](const double (&e)[3]) { return 0.5 + 0.125 * (e[0] - e[2]) / (e[0] - 2 * e[1] + e[2]); }; // Of the parabola through them.
    return {lowest(errors[0]), lowest(errors[1])};
}
double psnr(const uint8_t* a, const uint8_t* b, size_t bytes) {
    double sum = 0;
    for (size_t i = 0; i < bytes; i++)
        if (i % 4 != 3) sum += double(int(a[i]) - b[i]) * (int(a[i]) - b[i]);
    return sum ? 10 * std::log10(255. * 255. * (double(bytes) * 0.75) / sum) : 99;
}
void save(const char* path, const uint8_t* rgba, uint32_t width, uint32_t height) {
    if (auto f = std::fopen(path, "wb")) {
        std::fprintf(f, "P6 %u %u 255\n", width, height);
        std::vector<uint8_t> row(width * 3);
        for (uint32_t y = 0; y < height; y++) {
            for (uint32_t x = 0; x < width * 3; x++) row[x] = rgba[(size_t(y) * width + x / 3) * 4 + x % 3];
            std::fwrite(row.data(), 1, row.size(), f);
        }
        std::fclose(f);
    }
}
double cpuTime() { // Of all threads, in ms.
    timespec t;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t);
    return double(t.tv_sec) * 1e3 + double(t.tv_nsec) / 1e6;
}
double kernelCount(const std::string& what) { // Of this process, over all its Vulkan devices.
    double sum = 0;
    std::vector<std::string> seen;
    for (auto& entry : std::filesystem::directory_iterator("/proc/self/fdinfo")) {
        std::ifstream file(entry.path());
        std::string line, client;
        double here = 0;
        while (std::getline(file, line)) {
            if (line.starts_with("drm-client-id:")) client = line;
            if (line.starts_with(what)) here = std::strtod(line.c_str() + what.size(), nullptr);
        }
        if (client.empty() || std::find(seen.begin(), seen.end(), client) != seen.end()) continue;
        seen.push_back(client);
        sum += here;
    }
    return sum;
}
double videoMemory() { return kernelCount("drm-memory-vram:") / 1024; } // MB
double gpuTime(const char* engine) { return kernelCount(std::string("drm-engine-") + engine + ":") / 1e6; } // ms
double median(std::vector<double> v, double at = 0.5) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[size_t(double(v.size() - 1) * at)];
}

FrameGeneration::Frame describe(uint32_t number, bool cut) {
    FrameGeneration::Frame frame{};
    frame.number = number;
    for (int k = 0; k < 4; k++) frame.view[k * 5] = frame.projection[k * 5] = 1;
    frame.motionScaleX = frame.motionScaleY = 1;
    frame.cut = cut;
    return frame;
}// `from` holds colour, depth and motion one after the other.
void fill(const Headless& game, VkCommandBuffer cb, VkBuffer from, const FrameGeneration::Slot& slot) {
    const Image* pictures[]{&slot.color, &slot.depth, &slot.motion};
    VkImageMemoryBarrier2 before[3], after[3];
    for (int k = 0; k < 3; k++) {
        before[k] = imageBarrier(pictures[k]->image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, anyWrite, transferWrite);
        after[k] = imageBarrier(pictures[k]->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, pictures[k]->layout, transferWrite, untouched);
        after[k].srcQueueFamilyIndex = game.family;
        after[k].dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
    }
    barrier(cb, {}, before);
    VkDeviceSize offset = 0;
    for (auto picture : pictures) {
        VkBufferImageCopy region{offset, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {}, {picture->size.width, picture->size.height, 1}};
        vkCmdCopyBufferToImage(cb, from, picture->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        offset += VkDeviceSize(picture->size.width) * picture->size.height * 4;
    }
    barrier(cb, {}, after);
}

// As a player who switches it on and off in the menu, each time with another render size.
bool cycle(const Headless& game, const char* folder, const char* library, VkExtent2D output, int number) {
    const VkExtent2D render{output.width * uint32_t(50 + number % 3 * 17) / 100, output.height * uint32_t(50 + number % 3 * 17) / 100};
    auto blank = game.buffer((VkDeviceSize(output.width) * output.height + 2 * VkDeviceSize(render.width) * render.height) * 4);
    const auto cb = game.commands();
    const double before = videoMemory(), start = now();
    std::string why;
    auto dx = D3d12::create(game.gpu, library, why);
    if (!dx) return std::printf("cycle %d: %s\n", number, why.c_str()), false;
    const double device = now();
    Xell xell;
    if (!Xell::load(folder) || xell.create(dx->device())) return std::printf("cycle %d: no XeLL\n", number), false;
    const double latency = now();
    auto fg = std::make_unique<FrameGeneration>(dx.get(), xell.context(), folder, output, render, true, 120);
    while (fg->state() == FrameGeneration::State::Starting) usleep(100);
    const double ready = now();
    if (fg->state() == FrameGeneration::State::Failed) return std::printf("cycle %d: %s\n", number, fg->reason()), false;
    xell.setMode(true, 0);
    int generated = 0;
    for (uint32_t i = 1; i <= 15; i++) {
        if (i == 11) fg->enable(false); // A menu, for two frames.
        if (i == 13) fg->enable(true);
        if (i == 5) { // A frame that the layer drops, and one whose slot it gives back unused.
            fg->release(fg->acquire());
            fg->skip(i);
            continue;
        }
        const auto slot = fg->acquire();
        if (!slot) return std::printf("cycle %d: no free slot\n", number), false;
        game.submit(cb, [&](VkCommandBuffer cb) { fill(game, cb, blank.buffer, *slot); }, fg->inputs(), slot->value);
        fg->submit(slot, describe(i, false));
        const auto result = fg->result(slot, 1'000'000'000);
        if (result.state == FrameGeneration::Result::Pending || !game.wait(fg->inputs(), slot->value)) return std::printf("cycle %d: frame %u hangs\n", number, i), false;
        if (result.state == FrameGeneration::Result::Ready) {
            if (!game.wait(fg->outputs(), result.value)) return std::printf("cycle %d: picture %u never finishes\n", number, i), false;
            generated++;
        }
        VK_TRY(vkQueueWaitIdle(game.queue));
        fg->release(slot);
        usleep(2000); // So that D3D12 has let go of the slot, too.
    }
    // The game's signal comes late, and then not at all for longer than anybody wants to wait.
    const auto late = fg->acquire();
    fg->submit(late, describe(16, false));
    const bool waited = fg->result(late, 50'000'000).state == FrameGeneration::Result::Pending;
    game.submit(cb, [&](VkCommandBuffer cb) { fill(game, cb, blank.buffer, *late); }, fg->inputs(), late->value);
    const auto after = fg->result(late, 1'000'000'000);
    if (!waited || after.state != FrameGeneration::Result::Ready || !game.wait(fg->outputs(), after.value)) return std::printf("cycle %d: a late input breaks it\n", number), false;
    VK_TRY(vkQueueWaitIdle(game.queue));
    fg->release(late);
    const auto missing = fg->acquire();
    fg->submit(missing, describe(17, false));
    fg->result(missing, 50'000'000);
    fg->release(missing);
    if (fg->finish(200'000'000)) return std::printf("cycle %d: nothing waits for the input\n", number), false;
    game.submit(cb, [&](VkCommandBuffer cb) { fill(game, cb, blank.buffer, *missing); }, fg->inputs(), missing->value);
    VK_TRY(vkQueueWaitIdle(game.queue));

    const double used = videoMemory(), stop = now();
    fg.reset();
    const double stopped = now();
    xell.destroy();
    dx.reset();
    const double gone = now();
    std::printf("cycle %d, render size %ux%u: D3D12 %.1f ms, XeLL %.1f ms, constructor to Ready %.1f ms; %d of 15 generated; destructor %.1f ms, XeLL and D3D12 %.1f ms; video memory %.0f MB, before %.0f, after %.0f\n",
                number, render.width, render.height, device - start, latency - device, ready - latency, generated, stopped - stop, gone - stopped, used - before, before, videoMemory());
    game.destroy(blank);
    return generated == 9; // Not the first, the fifth and the one after it, the two in the menu and the one after them.
}

// Slots change hands as in the layer: this thread records, a second one submits, a third waits for the pictures and
// gives the slots back, some of them while they are still pending. A frame without a slot is skipped. Every 100 frames
// it is switched off or on, and every 1000 the window gets another size, with frames still on their way.
bool passAround(const Headless& game, const char* folder, const char* library, VkExtent2D size, uint32_t frames, uint32_t pace) {
    std::string why;
    auto dx = D3d12::create(game.gpu, library, why);
    Xell xell;
    if (!dx || !Xell::load(folder) || xell.create(dx->device())) return std::printf("no D3D12 or XeLL: %s\n", why.c_str()), false;
    std::unique_ptr<FrameGeneration> fg;
    auto blank = game.buffer(VkDeviceSize(size.width) * size.height * 12);
    struct Item {
        FrameGeneration::Slot* slot;
        uint32_t number;
    };
    struct Line { // Between two threads. Number 0 ends it.
        std::mutex lock;
        std::condition_variable more;
        std::deque<Item> items;
        void put(Item item) {
            std::lock_guard hold(lock);
            items.push_back(item);
            more.notify_one();
        }
        Item take() {
            std::unique_lock hold(lock);
            more.wait(hold, [&] { return !items.empty(); });
            const auto item = items.front();
            items.pop_front();
            return item;
        }
    };
    uint32_t generated = 0, abandoned = 0, skipped = 0, off = 0, none = 0;
    bool finished = true, working = true;
    double memory[2]{};
    VkCommandBuffer cbs[2]{game.commands(), game.commands()};
    VkFenceCreateInfo signalled{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, VK_FENCE_CREATE_SIGNALED_BIT};
    VkFence done[2];
    for (auto& fence : done) VK_TRY(vkCreateFence(game.gpu.device, &signalled, nullptr, &fence));
    for (uint32_t first = 1; first <= frames && working; first += 1000) {
        const uint32_t part = first / 1000 % 3 + 2;
        const VkExtent2D output{size.width * part / 4 & ~1u, size.height * part / 4 & ~1u}, render{output.width * 2 / 3, output.height * 2 / 3};
        fg = std::make_unique<FrameGeneration>(dx.get(), xell.context(), folder, output, render, true, 120);
        while (fg->state() == FrameGeneration::State::Starting) usleep(100);
        xell.setMode(true, 0);
        Line recorded, submitted;
        std::thread presenter([&] {
            for (Item item; (item = recorded.take()).number;) {
                fg->enable(item.number / 100 % 2 == 0);
                if (item.slot) fg->submit(item.slot, describe(item.number, false)), submitted.put(item);
                else fg->skip(item.number), skipped++;
            }
            submitted.put({});
        });
        std::thread worker([&] {
            for (Item item; (item = submitted.take()).number;) {
                const auto result = fg->result(item.slot, item.number % 7 ? 5'000'000'000 : 0);
                if (result.state == FrameGeneration::Result::Ready) finished &= game.wait(fg->outputs(), result.value), generated++;
                else (result.state == FrameGeneration::Result::Pending ? abandoned : item.number / 100 % 2 ? off : none)++;
                fg->release(item.slot);
            }
        });
        for (uint32_t i = first; i <= std::min(frames, first + 999); i++) {
            const auto fence = done[i % 2];
            VK_TRY(vkWaitForFences(game.gpu.device, 1, &fence, VK_TRUE, UINT64_MAX));
            const auto slot = fg->acquire();
            if (slot) {
                VK_TRY(vkResetFences(game.gpu.device, 1, &fence));
                game.submit(cbs[i % 2], [&](VkCommandBuffer cb) { fill(game, cb, blank.buffer, *slot); }, fg->inputs(), slot->value, {}, 0, fence);
            }
            recorded.put({slot, i});
            usleep(i % 50 < 10 ? 0 : pace * 1000); // Now and then faster than the pictures come.
        }
        recorded.put({});
        presenter.join(), worker.join();
        for (uint32_t k = 0; k < 2; k++) // Two more that nobody waits for: the generator goes while they are in it.
            if (const auto slot = fg->acquire()) {
                VK_TRY(vkWaitForFences(game.gpu.device, 1, &done[k], VK_TRUE, UINT64_MAX));
                VK_TRY(vkResetFences(game.gpu.device, 1, &done[k]));
                game.submit(cbs[k], [&](VkCommandBuffer cb) { fill(game, cb, blank.buffer, *slot); }, fg->inputs(), slot->value, {}, 0, done[k]);
                fg->submit(slot, describe(first + 1000 + k, false));
            }
        VK_TRY(vkWaitForFences(game.gpu.device, 2, done, VK_TRUE, UINT64_MAX));
        working = fg->state() == FrameGeneration::State::Ready;
        if (!working) std::printf("failed after %u frames: %s\n", first, fg->reason());
        working &= fg->finish();
        fg.reset();
        memory[first > 1] = videoMemory();
    }
    std::printf("%u frames through three threads: %u generated, %u given back early, %u without a slot, %u while switched off, %u not generated; video memory without a generator %.0f MB, at the end %.0f\n",
                frames, generated, abandoned, skipped, off, none, memory[0], memory[1]);
    xell.destroy();
    for (auto fence : done) vkDestroyFence(game.gpu.device, fence, nullptr);
    game.destroy(blank);
    return working && finished && generated > frames / 5 && generated + abandoned + skipped + off + none == frames;
}
} // namespace

int main(int argc, char** argv) {
    if (argc < 3) return std::printf("usage: %s <folder of Intel's DLLs> <libvkd3d-proton-d3d12core.so> [width= height= scale=%% or inwidth= inheight= frames= pace=ms save=1, or cycles=, or threads=frames]\n", argv[0]), 1;
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    const std::string folder = argv[1];
    Headless game;
    if (access((folder + "/libxess_fg.dll").c_str(), R_OK) || access(argv[2], R_OK) || !game.create()) return std::printf("skipped: no DLLs or no GPU\n"), 77;
    const VkExtent2D output{uint32_t(option(argc, argv, "width", 1280)), uint32_t(option(argc, argv, "height", 720))};
    const uint32_t scale = uint32_t(option(argc, argv, "scale", 67)), frames = uint32_t(option(argc, argv, "frames", 24)), pace = uint32_t(option(argc, argv, "pace", 0));
    const VkExtent2D render{uint32_t(option(argc, argv, "inwidth", int(output.width * scale / 100))), uint32_t(option(argc, argv, "inheight", int(output.height * scale / 100)))};

    std::string why;
    if (const int cycles = option(argc, argv, "cycles", 0)) {
        for (int i = 0; i < cycles; i++)
            if (!cycle(game, folder.c_str(), argv[2], output, i)) return 1;
        game.destroy();
        return 0;
    }
    if (const int threaded = option(argc, argv, "threads", 0)) {
        const bool good = passAround(game, folder.c_str(), argv[2], output, uint32_t(threaded), uint32_t(option(argc, argv, "pace", 3)));
        game.destroy();
        return good ? 0 : 1;
    }
    auto dx = D3d12::create(game.gpu, argv[2], why);
    if (!dx) return std::printf("skipped: %s\n", why.c_str()), 77;
    Xell xell;
    if (!Xell::load(folder.c_str())) return 1; // It imports from the DXGI that comes with D3D12.
    if (int r = xell.create(dx->device())) return std::printf("XeLL: %s\n", Xell::reason(r)), 1;

    double start = now();
    auto fg = std::make_unique<FrameGeneration>(dx.get(), xell.context(), folder.c_str(), output, render, false, 120);
    while (fg->state() == FrameGeneration::State::Starting) usleep(200);
    if (fg->state() == FrameGeneration::State::Failed) return std::printf("not available: %s\n", fg->reason()), 1;
    std::printf("ready after %.1f ms\n", now() - start);
    if (int r = xell.setMode(true, 0)) return std::printf("XeLL: %s\n", Xell::reason(r)), 1;

    // All frames beforehand, so that only the interpolation is measured. The scene repeats, with a cut.
    const Scene scene{output.width, output.height};
    const uint32_t loop = std::min(frames, 8u);
    const size_t colorBytes = size_t(output.width) * output.height * 4, smallBytes = size_t(render.width) * render.height * 4;
    std::vector<Headless::Buffer> uploads;
    for (uint32_t i = 0; i < loop; i++) {
        auto& b = uploads.emplace_back(game.buffer(colorBytes + 2 * smallBytes));
        const float t = float(i), pixel = 1.f / float(render.height);
        rows(output.height, [&](uint32_t y) { for (uint32_t x = 0; x < output.width; x++) reinterpret_cast<uint32_t*>(b.data)[size_t(y) * output.width + x] = scene.color(x, y, t); });
        rows(render.height, [&](uint32_t y) {
            for (uint32_t x = 0; x < render.width; x++) {
                const size_t at = size_t(y) * render.width + x;
                const bool front = scene.cover((float(x) + 0.5f) * pixel, (float(y) + 0.5f) * pixel, t, pixel) >= 0.5f;
                const float* speed = front ? Scene::disc : Scene::wall;
                reinterpret_cast<float*>(b.data + colorBytes)[at] = front ? 0.3f : 0.8f;
                const uint16_t motion[2]{half(-speed[0] * float(render.height)), half(-speed[1] * float(render.height))}; // To where it was.
                std::memcpy(b.data + colorBytes + smallBytes + at * 4, motion, 4);
            }
        });
    }
    auto read = game.buffer(colorBytes, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    std::vector<uint32_t> truth(size_t(output.width) * output.height), blend(truth.size());
    VkCommandBuffer cbs[3]{game.commands(), game.commands(), game.commands()}, readCb = game.commands();

    std::vector<double> answered, finished, quality;
    uint32_t none = 0;
    double off = 0; // From half the way.
    double begin = now(), cpu = cpuTime(), compute = 0, graphics = 0;
    for (uint32_t i = 0; i < frames; i++) {
        const double frameStart = now();
        FrameGeneration::Slot* slot;
        while (!(slot = fg->acquire())) usleep(50);
        const uint32_t phase = i % loop;
        const auto& from = uploads[phase];
        game.submit(cbs[i % 3], [&](VkCommandBuffer cb) {
            fill(game, cb, from.buffer, *slot);
        }, fg->inputs(), slot->value);
        if (!game.wait(fg->inputs(), slot->value)) return std::printf("the game's own work hangs\n"), 1; // So that only the generation is timed.
        const auto frame = describe(i + 1, phase == 0);
        const double sent = now();
        fg->submit(slot, frame);
        const auto result = fg->result(slot, 5'000'000'000);
        const double got = now();
        if (result.state == FrameGeneration::Result::Ready) {
            if (!game.wait(fg->outputs(), result.value)) return std::printf("frame %u never finishes\n", i), 1;
            answered.push_back(got - sent);
            finished.push_back(now() - sent);
            if (!pace || i == loop - 1) {
                game.submit(readCb, [&](VkCommandBuffer cb) {
                    auto b = imageBarrier(slot->generated.image, slot->generated.layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, untouched, transferRead);
                    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
                    b.dstQueueFamilyIndex = game.family;
                    barrier(cb, {}, {&b, 1});
                    VkBufferImageCopy region{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {}, {output.width, output.height, 1}};
                    vkCmdCopyImageToBuffer(cb, slot->generated.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, read.buffer, 1, &region);
                });
                VK_TRY(vkQueueWaitIdle(game.queue));
                rows(output.height, [&](uint32_t y) { for (uint32_t x = 0; x < output.width; x++) truth[size_t(y) * output.width + x] = scene.color(x, y, float(phase) - 0.5f); });
                const auto last = uploads[phase - 1].data;
                for (size_t k = 0; k < colorBytes; k++) reinterpret_cast<uint8_t*>(blend.data())[k] = uint8_t((last[k] + from.data[k] + 1) / 2);
                const auto real = reinterpret_cast<uint8_t*>(truth.data());
                quality.push_back(psnr(read.data, real, colorBytes));
                const auto way = moved(scene, reinterpret_cast<uint32_t*>(read.data), float(phase));
                off = std::max({off, std::abs(way.disc - 0.5), std::abs(way.wall - 0.5)});
                if (i < loop) std::printf("frame %u: generated %.1f dB, blend %.1f dB, repeated %.1f dB; disc at %.3f and wall at %.3f of the way\n", i, quality.back(),
                                          psnr(reinterpret_cast<uint8_t*>(blend.data()), real, colorBytes), psnr(last, real, colorBytes), way.disc, way.wall);
                if (option(argc, argv, "save", 0) && i == loop - 1) {
                    save("before.ppm", last, output.width, output.height), save("after.ppm", from.data, output.width, output.height);
                    save("generated.ppm", read.data, output.width, output.height), save("truth.ppm", real, output.width, output.height);
                }
            }
        } else {
            none++;
            if (i < loop || result.state == FrameGeneration::Result::Pending) std::printf("frame %u: none, %s\n", i, result.reason ? result.reason : "no answer");
            if (fg->state() == FrameGeneration::State::Failed) return 1;
        }
        fg->release(slot);
        if (i == loop) cpu = cpuTime(), compute = gpuTime("compute"), graphics = gpuTime("gfx"); // Without the comparisons above.
        if (const double left = double(pace) - (now() - frameStart); left > 0) usleep(useconds_t(left * 1000));
    }
    std::printf("%ux%u from %ux%u, %u frames in %.0f ms: %zu generated, %u not. Median quality %.1f dB, worst %.1f dB\n", output.width, output.height, render.width, render.height,
                frames, now() - begin, answered.size(), none, median(quality), quality.empty() ? 0 : *std::min_element(quality.begin(), quality.end()));
    if (pace && frames > loop + 1) {
        const double count = frames - loop - 1;
        std::printf("per frame: %.2f ms of processor time over all threads, %.2f ms on the GPU's compute queues, %.2f ms on its graphics queue; video memory %.0f MB\n",
                    (cpuTime() - cpu) / count, (gpuTime("compute") - compute) / count, (gpuTime("gfx") - graphics) / count, videoMemory());
    }
    std::printf("from submit() to the answer %.2f ms (95%% %.2f), to the finished picture %.2f ms (95%% %.2f)\n", median(answered), median(answered, 0.95), median(finished), median(finished, 0.95));
    fg.reset();
    xell.destroy();
    for (auto& b : uploads) game.destroy(b);
    game.destroy(read);
    dx.reset();
    game.destroy();
    return quality.empty() || median(quality) < 25 || off > 0.05;
}
