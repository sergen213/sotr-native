// Feeds XeSS Frame Generation a synthetic scene the way the layer will, compares what comes out with the true
// picture in between, and measures. xess_generate <folder of Intel's DLLs> <libvkd3d-proton-d3d12core.so> [name=value ...]
#include "../frame_generation.hpp"
#include "../d3d12.hpp"
#include "../../sync.hpp"
#include "headless.hpp"

#include <xell/xell_d3d12.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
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
double median(std::vector<double> v, double at = 0.5) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[size_t(double(v.size() - 1) * at)];
}

FrameGeneration::Frame describe(uint32_t number, bool cut, float milliseconds) {
    FrameGeneration::Frame frame{};
    frame.number = number;
    for (int k = 0; k < 4; k++) frame.view[k * 5] = frame.projection[k * 5] = 1;
    frame.motionScaleX = frame.motionScaleY = 1;
    frame.milliseconds = milliseconds;
    frame.cut = cut;
    return frame;
}
// `from` holds colour, depth and motion one after the other.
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
template <class> struct Microsofts;
template <class R, class... A> struct Microsofts<R(A...)> { using type = R(MSABI*)(A...); };
#define XELL(name) const auto name##_ = reinterpret_cast<Microsofts<decltype(name)>::type>(host::symbol(xellDll, #name))
} // namespace

int main(int argc, char** argv) {
    if (argc < 3) return std::printf("usage: %s <folder of Intel's DLLs> <libvkd3d-proton-d3d12core.so> [width= height= scale=%% frames= pace=ms save=1]\n", argv[0]), 1;
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    const std::string folder = argv[1];
    Headless game;
    if (access((folder + "/libxess_fg.dll").c_str(), R_OK) || access(argv[2], R_OK) || !game.create()) return std::printf("skipped: no DLLs or no GPU\n"), 77;
    const VkExtent2D output{uint32_t(option(argc, argv, "width", 1280)), uint32_t(option(argc, argv, "height", 720))};
    const uint32_t scale = uint32_t(option(argc, argv, "scale", 67)), frames = uint32_t(option(argc, argv, "frames", 24)), pace = uint32_t(option(argc, argv, "pace", 0));
    const VkExtent2D render{output.width * scale / 100, output.height * scale / 100};

    std::string why;
    auto dx = D3d12::create(game.gpu, argv[2], why);
    if (!dx) return std::printf("skipped: %s\n", why.c_str()), 77;
    host::enterThread();
    const auto xellDll = host::load((folder + "/libxell.dll").c_str());
    if (!xellDll) return std::printf("libxell.dll does not load\n"), 1;
    XELL(xellD3D12CreateContext);
    XELL(xellSetSleepMode);
    XELL(xellDestroyContext);
    xell_context_handle_t xell{};
    if (int r = host::call(XELL_RESULT_ERROR_UNKNOWN, xellD3D12CreateContext_, dx->device(), &xell)) return std::printf("xellD3D12CreateContext: %d\n", r), 1;

    double start = now();
    auto fg = std::make_unique<FrameGeneration>(*dx, xell, folder.c_str(), output, render, false, 120);
    while (fg->state() == FrameGeneration::State::Starting) usleep(200);
    if (fg->state() == FrameGeneration::State::Failed) return std::printf("not available: %s\n", fg->reason()), 1;
    std::printf("ready after %.1f ms\n", now() - start);
    xell_sleep_params_t mode{};
    mode.bLowLatencyMode = 1;
    if (int r = host::call(XELL_RESULT_ERROR_UNKNOWN, xellSetSleepMode_, xell, &mode)) return std::printf("xellSetSleepMode: %d\n", r), 1;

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
    double begin = now(), cpu = cpuTime();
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
        const auto frame = describe(i + 1, phase == 0, float(pace));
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
                if (i < loop) std::printf("frame %u: generated %.1f dB, blend %.1f dB, repeated %.1f dB\n", i, quality.back(),
                                          psnr(reinterpret_cast<uint8_t*>(blend.data()), real, colorBytes), psnr(last, real, colorBytes));
                if (option(argc, argv, "save", 0) && i == loop - 1) save("generated.ppm", read.data, output.width, output.height), save("truth.ppm", real, output.width, output.height);
            }
        } else {
            none++;
            if (i < loop || result.state == FrameGeneration::Result::Pending) std::printf("frame %u: none, %s\n", i, result.reason ? result.reason : "no answer");
            if (fg->state() == FrameGeneration::State::Failed) return 1;
        }
        fg->release(slot);
        if (i == loop) cpu = cpuTime(); // Without the comparisons above.
        if (const double left = double(pace) - (now() - frameStart); left > 0) usleep(useconds_t(left * 1000));
    }
    std::printf("%ux%u from %ux%u, %u frames in %.0f ms: %zu generated, %u not. Median quality %.1f dB, worst %.1f dB\n", output.width, output.height, render.width, render.height,
                frames, now() - begin, answered.size(), none, median(quality), quality.empty() ? 0 : *std::min_element(quality.begin(), quality.end()));
    if (pace && frames > loop + 1) std::printf("%.2f ms of processor time per frame, all threads\n", (cpuTime() - cpu) / (frames - loop - 1));
    std::printf("from submit() to the answer %.2f ms (95%% %.2f), to the finished picture %.2f ms (95%% %.2f)\n", median(answered), median(answered, 0.95), median(finished), median(finished, 0.95));
    fg.reset();
    host::call(XELL_RESULT_ERROR_UNKNOWN, xellDestroyContext_, xell);
    for (auto& b : uploads) game.destroy(b);
    game.destroy(read);
    dx.reset();
    game.destroy();
    return quality.empty() || median(quality) < 25;
}
