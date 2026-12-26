// Feeds FSR's frame interpolation a moving scene through temporal.cpp, as the layer does, and compares what comes out
// with the true picture at that time. Needs a Vulkan device, also one on the CPU. Skipped without one.
//
// test_generate [width=1280 height=720 inwidth=755 inheight=425 frames=14 speed=100 images=2 time=0 save=0]
//   frames   The last three are judged. FSR ignores its optical flow in the first ten after a cut.
//   speed    Of the scene in percent, at 60 rendered frames per second.
//   images   Shown per rendered frame: 2 for the middle, 3 for one and two thirds.
//   time     1 measures the GPU instead of the quality: every image, and the memory.
//   save     1 writes the pictures of the last frame as .ppm into the current folder.
#include "../menu.hpp"
#include "../profile.hpp"
#include "../sync.hpp"
#include "../xess/tools/headless.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <string>

using namespace sotr;

// ---- What temporal.cpp needs of the rest of the layer.
namespace sotr {
std::atomic<unsigned> profiling{}, abVariant{};
void profileEffect(VkCommandBuffer, const char*) {}
void withdraw(Feature, unsigned) {}
QuietQueue::QuietQueue(VkDevice) {}
QuietQueue::~QuietQueue() {}
PFN_vkVoidFunction VKAPI_PTR sharedDeviceProc(VkDevice device, const char* name) { return vkGetDeviceProcAddr(device, name); }
VkDeviceMemory allocateMemory(const Device& d, const VkMemoryRequirements& need, VkMemoryPropertyFlags wanted, VkMemoryAllocateFlags) {
    VkPhysicalDeviceMemoryProperties memory;
    vkGetPhysicalDeviceMemoryProperties(d.physical, &memory);
    for (uint32_t i = 0; i < memory.memoryTypeCount; ++i) {
        if (!(need.memoryTypeBits >> i & 1) || (memory.memoryTypes[i].propertyFlags & wanted) != wanted) continue;
        const VkMemoryAllocateInfo info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, need.size, i};
        VkDeviceMemory out{};
        if (!vkAllocateMemory(d.device, &info, nullptr, &out)) return out;
    }
    return {};
}
} // namespace sotr

namespace {
#include "picture.h"
#include "scene.h"

constexpr uint32_t judgedFrames = 3;
constexpr uint32_t steps = 6; // Between two rendered frames there is a true picture at every sixth.
Headless game;

// The SDK insists on device memory that the CPU cannot see. A driver on the CPU has a single kind, which it is shown
// as two: number 0 without the CPU's view, and number 1.
VKAPI_ATTR void VKAPI_CALL twoKinds(VkPhysicalDevice gpu, VkPhysicalDeviceMemoryProperties* out) {
    vkGetPhysicalDeviceMemoryProperties(gpu, out);
    out->memoryTypes[1] = out->memoryTypes[0];
    out->memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    out->memoryTypeCount = 2;
}
VKAPI_ATTR void VKAPI_CALL bufferKinds(VkDevice device, VkBuffer buffer, VkMemoryRequirements* out) {
    vkGetBufferMemoryRequirements(device, buffer, out);
    out->memoryTypeBits = 3;
}
VKAPI_ATTR void VKAPI_CALL bufferKinds2(VkDevice device, const VkBufferMemoryRequirementsInfo2* info, VkMemoryRequirements2* out) {
    vkGetBufferMemoryRequirements2(device, info, out);
    out->memoryRequirements.memoryTypeBits = 3;
}
VKAPI_ATTR void VKAPI_CALL imageKinds(VkDevice device, VkImage image, VkMemoryRequirements* out) {
    vkGetImageMemoryRequirements(device, image, out);
    out->memoryTypeBits = 3;
}
VKAPI_ATTR VkResult VKAPI_CALL allocateOnly(VkDevice device, const VkMemoryAllocateInfo* info, const VkAllocationCallbacks* callbacks, VkDeviceMemory* out) {
    auto real = *info;
    real.memoryTypeIndex = 0;
    return vkAllocateMemory(device, &real, callbacks, out);
}
PFN_vkVoidFunction VKAPI_PTR instanceProc(VkInstance instance, const char* name) {
    if (!std::strcmp(name, "vkGetPhysicalDeviceMemoryProperties")) return reinterpret_cast<PFN_vkVoidFunction>(twoKinds);
    return vkGetInstanceProcAddr(instance, name);
}
PFN_vkVoidFunction VKAPI_PTR deviceProc(VkDevice device, const char* name) {
    if (!std::strcmp(name, "vkGetBufferMemoryRequirements")) return reinterpret_cast<PFN_vkVoidFunction>(bufferKinds);
    if (!std::strcmp(name, "vkGetBufferMemoryRequirements2")) return reinterpret_cast<PFN_vkVoidFunction>(bufferKinds2);
    if (!std::strcmp(name, "vkGetImageMemoryRequirements")) return reinterpret_cast<PFN_vkVoidFunction>(imageKinds);
    if (!std::strcmp(name, "vkAllocateMemory")) return reinterpret_cast<PFN_vkVoidFunction>(allocateOnly);
    return vkGetDeviceProcAddr(device, name);
}

int option(int argc, char** argv, const char* name, int fallback) {
    const std::string start = std::string(name) + "=";
    for (int i = 1; i < argc; ++i)
        if (!std::strncmp(argv[i], start.c_str(), start.size())) return std::atoi(argv[i] + start.size());
    return fallback;
}

// As in scene.comp.
struct ScenePush {
    float size[2], jitter[2], camera[2], objects[2], motionScale[2], detail, brightness, aspect;
    int32_t samples;
};
struct ScenePass { // Writes only storage images, all in GENERAL.
    uint32_t count;
    VkDescriptorSetLayout set{};
    VkPipelineLayout layout{};
    VkPipeline pipeline{};
    template <size_t N> ScenePass(const uint32_t (&code)[N], uint32_t images) : count(images) {
        const auto device = game.gpu.device;
        VkDescriptorSetLayoutBinding list[3];
        for (uint32_t i = 0; i < count; ++i) list[i] = {i, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        const VkDescriptorSetLayoutCreateInfo sets{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR, count, list};
        VK_TRY(vkCreateDescriptorSetLayout(device, &sets, nullptr, &set));
        const VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(ScenePush)};
        const VkPipelineLayoutCreateInfo layouts{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &set, 1, &range};
        VK_TRY(vkCreatePipelineLayout(device, &layouts, nullptr, &layout));
        const VkShaderModuleCreateInfo module{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, sizeof code, code};
        VkComputePipelineCreateInfo info{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        info.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, {}, "main"};
        info.layout = layout;
        VK_TRY(vkCreateShaderModule(device, &module, nullptr, &info.stage.module));
        VK_TRY(vkCreateComputePipelines(device, {}, 1, &info, nullptr, &pipeline));
        vkDestroyShaderModule(device, info.stage.module, nullptr);
    }
    ~ScenePass() {
        vkDestroyPipeline(game.gpu.device, pipeline, nullptr);
        vkDestroyPipelineLayout(game.gpu.device, layout, nullptr);
        vkDestroyDescriptorSetLayout(game.gpu.device, set, nullptr);
    }
    void run(VkCommandBuffer cb, const ScenePush& push, VkExtent2D size, std::initializer_list<const Image*> images) const {
        VkDescriptorImageInfo views[3];
        VkWriteDescriptorSet writes[3];
        uint32_t i = 0;
        for (auto image : images) {
            views[i] = {{}, image->view, VK_IMAGE_LAYOUT_GENERAL};
            writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, {}, i, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &views[i]};
            ++i;
        }
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
        vkCmdPushDescriptorSetKHR(cb, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, count, writes);
        vkCmdPushConstants(cb, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
        vkCmdDispatch(cb, (size.width + 7) / 8, (size.height + 7) / 8, 1);
    }
};

struct Score {
    double all{}, worst{}; // In dB. The second for the worst twentieth of all blocks of 16x16: edges, and what appears from behind them.
};
double decibel(double squares, double values) { return squares ? 10 * std::log10(255. * 255. * values / squares) : 99; }
double squares(const uint8_t* a, const uint8_t* b, size_t bytes) {
    uint64_t sum = 0;
    for (size_t i = 0; i < bytes; ++i)
        if (i % 4 != 3) sum += uint64_t((int(a[i]) - b[i]) * (int(a[i]) - b[i]));
    return double(sum);
}
Score compare(const uint8_t* a, const uint8_t* b, VkExtent2D size) {
    std::vector<double> blocks;
    for (uint32_t y = 0; y + 16 <= size.height; y += 16)
        for (uint32_t x = 0; x + 16 <= size.width; x += 16) {
            double& sum = blocks.emplace_back();
            for (uint32_t row = 0; row < 16; ++row) {
                const size_t at = (size_t(y + row) * size.width + x) * 4;
                sum += squares(a + at, b + at, 64);
            }
        }
    std::sort(blocks.rbegin(), blocks.rend());
    blocks.resize(std::max<size_t>(blocks.size() / 20, 1));
    double worst = 0;
    for (double block : blocks) worst += block / double(blocks.size());
    const size_t pixels = size_t(size.width) * size.height;
    return {decibel(squares(a, b, pixels * 4), double(pixels) * 3), decibel(worst, 768)};
}
void save(const std::string& name, const uint8_t* rgba, VkExtent2D size) {
    const auto f = std::fopen((name + ".ppm").c_str(), "wb");
    if (!f) return std::perror(name.c_str());
    std::fprintf(f, "P6 %u %u 255\n", size.width, size.height);
    std::vector<uint8_t> rgb;
    for (size_t i = 0; i < size_t(size.width) * size.height * 4; ++i)
        if (i % 4 != 3) rgb.push_back(rgba[i]);
    std::fwrite(rgb.data(), 1, rgb.size(), f);
    std::fclose(f);
}

double videoMemory() { // Of this process, in MB. The driver's descriptors are in it, too.
    double most = 0;
    for (auto& entry : std::filesystem::directory_iterator("/proc/self/fdinfo")) {
        std::ifstream file(entry.path());
        for (std::string line; std::getline(file, line);)
            if (line.starts_with("drm-memory-vram:")) most = std::max(most, std::atof(line.c_str() + 16) / 1024);
    }
    return most;
}

struct Test {
    VkExtent2D output, render;
    uint32_t frames;
    float elapsed; // Seconds of the scene from one rendered frame to the next.
    bool timing;
    size_t bytes = size_t(output.width) * output.height * 4;
    Headless::Buffer shown{}; // The rendered frames as a display gets them, one after the other.
    std::vector<std::vector<uint8_t>> truth[judgedFrames]; // At every sixth, from the frame before to the judged one.

    ScenePush view(float time, VkExtent2D size, int samples) const {
        return {{float(size.width), float(size.height)}, {}, {time, elapsed}, {time, elapsed}, {-1, -1}, // The game's motion has the other sign.
                float(output.height), 1, float(output.width) / float(output.height), samples};
    }
    uint32_t pictures = timing ? std::min(frames, 16u) : frames; // While timing they repeat.

    void draw() {
        shown = game.buffer(pictures * bytes, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
        const ScenePass pass(picture_spv, 1);
        VkDeviceMemory memory;
        auto large = game.image(output, VK_FORMAT_R8G8B8A8_UNORM, memory);
        const auto cb = game.commands();
        const auto picture = [&](float frame, uint32_t slot) {
            game.submit(cb, [&](VkCommandBuffer cb) {
                const auto start = imageBarrier(large.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, untouched, computeWrite);
                barrier(cb, {}, {&start, 1});
                pass.run(cb, view(frame * elapsed, output, 8), output, {&large});
                barrier(cb, computeWrite, transferRead);
                const VkBufferImageCopy region{slot * bytes, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {}, {output.width, output.height, 1}};
                vkCmdCopyImageToBuffer(cb, large.image, VK_IMAGE_LAYOUT_GENERAL, shown.buffer, 1, &region);
                barrier(cb, transferWrite, hostRead);
            });
            VK_TRY(vkQueueWaitIdle(game.queue));
            return shown.data + slot * bytes;
        };
        for (uint32_t j = 0; !timing && j < judgedFrames; ++j)
            for (uint32_t s = 0; s <= steps; ++s) {
                const auto data = picture(float(frames - judgedFrames + j - 1) + float(s) / steps, 0);
                truth[j].emplace_back(data, data + bytes);
            }
        for (uint32_t i = 0; i < pictures; ++i) picture(float(i), i);
        game.destroy(large, memory);
    }

    // What the layer does with every frame. Returns the images of the judged ones, empty where there was none.
    using Images = std::array<std::vector<std::vector<uint8_t>>, judgedFrames>;
    Images run(Generator generator) const {
        const auto times = generatedTimes(generator);
        const ScenePass scene(scene_spv, 3);
        VkDeviceMemory memory[4];
        auto color = game.image(render, VK_FORMAT_R16G16B16A16_SFLOAT, memory[0]), depth = game.image(render, VK_FORMAT_R32_SFLOAT, memory[1]),
             motion = game.image(render, VK_FORMAT_R16G16_SFLOAT, memory[2]), velocity = game.image(render, VK_FORMAT_R16G16_UINT, memory[3]);
        auto read = game.buffer(times.size() * bytes, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
        // Three frames on their way, as in the game: the SDK reuses its views and descriptors.
        VkCommandBuffer cbs[3]{game.commands(), game.commands(), game.commands()};
        VkFence done[3];
        const VkFenceCreateInfo signalled{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, VK_FENCE_CREATE_SIGNALED_BIT};
        for (auto& fence : done) VK_TRY(vkCreateFence(game.gpu.device, &signalled, nullptr, &fence));
        // Before the first call and behind every one.
        const uint32_t stamps = uint32_t(times.size()) + 1;
        VkQueryPool clock;
        const VkQueryPoolCreateInfo queries{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, nullptr, 0, VK_QUERY_TYPE_TIMESTAMP, 3 * stamps};
        VK_TRY(vkCreateQueryPool(game.gpu.device, &queries, nullptr, &clock));
        std::vector<std::vector<double>> took(times.size());
        Images out;
        for (uint32_t i = 0; i < frames; ++i) {
            const auto fence = done[i % 3];
            VK_TRY(vkWaitForFences(game.gpu.device, 1, &fence, VK_TRUE, UINT64_MAX));
            VK_TRY(vkResetFences(game.gpu.device, 1, &fence));
            if (uint64_t at[mostGenerated + 1]; timing && i >= 13) { // Frame 10 and later.
                VK_TRY(vkGetQueryPoolResults(game.gpu.device, clock, i % 3 * stamps, stamps, sizeof at, at, 8, VK_QUERY_RESULT_64_BIT));
                for (size_t k = 0; k < times.size(); ++k) took[k].push_back(double(at[k + 1] - at[k]) * game.timestampPeriod / 1e6);
            }
            const auto stamp = [&](VkCommandBuffer cb, uint32_t which) {
                if (!timing) return;
                barrier(cb, effectWrite, effectUse); // Nothing overlaps.
                if (!which) vkCmdResetQueryPool(cb, clock, i % 3 * stamps, stamps);
                vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, clock, i % 3 * stamps + which);
            };
            const bool judged = !timing && i >= frames - judgedFrames;
            std::vector<bool> made;
            game.submit(cbs[i % 3], [&](VkCommandBuffer cb) {
                VkImageMemoryBarrier2 start[4];
                uint32_t k = 0;
                for (auto image : {&color, &depth, &motion, &velocity})
                    start[k++] = imageBarrier(image->image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, computeRead | transferRead, computeWrite | transferWrite);
                barrier(cb, {}, start);
                scene.run(cb, view(float(i) * elapsed, render, 1), render, {&color, &depth, &motion});
                barrier(cb, computeWrite, computeRead | transferRead);
                const VkImageSubresourceLayers layer{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                const VkImageCopy whole{layer, {}, layer, {}, {render.width, render.height, 1}};
                vkCmdCopyImage(cb, motion.image, VK_IMAGE_LAYOUT_GENERAL, velocity.image, VK_IMAGE_LAYOUT_GENERAL, 1, &whole);
                barrier(cb, transferWrite, computeRead);

                TemporalFrame frame{};
                frame.color = color, frame.velocity = velocity, frame.depth = depth;
                frame.camera.nearPlane = 10, frame.camera.farPlane = 20000, frame.camera.verticalFov = 2 * std::atan(0.577f); // In cm.
                frame.outputSize = output;
                frame.serial = i + 1;
                frame.generator = generator;
                frame.directColor = true;
                frame.upscaler = Fsr3;
                const auto upscaled = temporal(game.gpu, cb, frame).upscaled;
                if (!upscaled.image) std::exit(1); // It has said why.
                // The true picture instead of the upscaled one, so that only the interpolation counts.
                barrier(cb, effectWrite, transferWrite);
                const VkBufferImageCopy from{i % pictures * bytes, 0, 0, layer, {}, {output.width, output.height, 1}};
                vkCmdCopyBufferToImage(cb, shown.buffer, upscaled.image, upscaled.layout, 1, &from);
                stamp(cb, 0);
                for (float at : times) {
                    const auto image = generate(cb, at);
                    made.push_back(image.view);
                    stamp(cb, uint32_t(made.size()));
                    if (!judged || !image.view) continue;
                    barrier(cb, effectWrite, transferRead);
                    const VkBufferImageCopy to{(made.size() - 1) * bytes, 0, 0, layer, {}, {output.width, output.height, 1}};
                    vkCmdCopyImageToBuffer(cb, image.image, image.layout, read.buffer, 1, &to);
                }
                barrier(cb, transferWrite, hostRead);
            }, {}, 0, {}, 0, fence);
            if (!judged) continue;
            VK_TRY(vkQueueWaitIdle(game.queue));
            for (size_t k = 0; k < times.size(); ++k) {
                auto& picture = out[i + judgedFrames - frames].emplace_back();
                if (made[k]) picture.assign(read.data + k * bytes, read.data + (k + 1) * bytes);
            }
        }
        VK_TRY(vkQueueWaitIdle(game.queue));
        for (size_t k = 0; k < took.size() && timing; ++k) {
            std::ranges::sort(took[k]);
            std::printf("GPU, image %zu%s: %.3f ms (95%% %.3f)\n", k + 1, k ? "" : " with preparation and optical flow", took[k][took[k].size() / 2], took[k][took[k].size() * 95 / 100]);
        }
        if (timing) std::printf("GPU memory with everything: %.0f MB\n", videoMemory());
        vkDestroyQueryPool(game.gpu.device, clock, nullptr);
        destroyTemporal();
        for (auto fence : done) vkDestroyFence(game.gpu.device, fence, nullptr);
        game.destroy(read);
        uint32_t k = 0;
        for (auto image : {&color, &depth, &motion, &velocity}) game.destroy(*image, memory[k++]);
        return out;
    }

    // At `step` sixths: the images generated for that time, or null.
    bool judge(uint32_t step, const Images* images, size_t which, const Images& middle, bool keep) const {
        const std::string name = step == 3 ? "1of2" : step == 2 ? "1of3" : "2of3";
        Score generated, blend, held;
        double place = 0;
        uint64_t hash = 14695981039346656037u;
        for (uint32_t j = 0; j < judgedFrames; ++j) {
            const auto& real = truth[j];
            const auto add = [&](Score& to, const std::vector<uint8_t>& picture) {
                const auto score = compare(picture.data(), real[step].data(), output);
                to.all += score.all / judgedFrames, to.worst += score.worst / judgedFrames;
            };
            std::vector<uint8_t> mixed(bytes);
            for (size_t i = 0; i < bytes; ++i) mixed[i] = uint8_t((real[0][i] * (steps - step) + real[steps][i] * step + steps / 2) / steps);
            add(blend, mixed), add(held, middle[j][0]);
            const bool write = keep && j == judgedFrames - 1;
            if (write) save("blend-" + name, mixed.data(), output), save("truth-" + name, real[step].data(), output);
            if (!images) continue;
            const auto& got = (*images)[j][which];
            if (got.empty()) return std::printf("at %s: no image\n", name.c_str()), false;
            add(generated, got);
            if (write) save("generated-" + name, got.data(), output);
            // The time that it fits best: the lowest point of the parabola through the errors against three times.
            double e[3];
            for (uint32_t k = 0; k < 3; ++k) e[k] = squares(got.data(), real[step + k - 1].data(), bytes);
            place += (step + 0.5 * (e[0] - e[2]) / (e[0] - 2 * e[1] + e[2])) / steps / judgedFrames;
            for (auto byte : got) hash = (hash ^ byte) * 1099511628211u;
        }
        std::printf("at %s: ", name.c_str());
        if (images) std::printf("generated %.2f dB (worst blocks %.2f), in place %.3f, hash %016lx; ", generated.all, generated.worst, place, hash);
        std::printf("blend %.2f (%.2f)", blend.all, blend.worst);
        if (step != 3) std::printf("; 2X middle %.2f (%.2f)", held.all, held.worst);
        std::puts("");
        return !images || (generated.all > blend.all && generated.all > (step == 3 ? 0 : held.all));
    }
};
} // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    game.extensions = {VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME};
    VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    features.features.shaderStorageImageReadWithoutFormat = features.features.shaderStorageImageWriteWithoutFormat =
        features.features.shaderStorageImageExtendedFormats = VK_TRUE;
    game.features = &features;
    if (!game.create()) return std::puts("skipped: no Vulkan device"), 77;
    pipelineBarrier2 = vkCmdPipelineBarrier2;
    if (game.memory.memoryTypeCount == 1) game.gpu.instanceProc = instanceProc, game.gpu.deviceProc = deviceProc;
    const auto size = [&](const char* name, int fallback) { return uint32_t(option(argc, argv, name, fallback)); };
    const VkExtent2D output{size("width", 1280), size("height", 720)};
    Test test{output, {size("inwidth", int(output.width * 59 / 100)), size("inheight", int(output.height * 59 / 100))}, size("frames", 14), float(option(argc, argv, "speed", 100)) / 6000, option(argc, argv, "time", 0) != 0};
    const uint32_t images = size("images", 2);
    const bool keep = size("save", 0);
    if (test.frames < judgedFrames + 1 || test.render.width >= output.width || test.render.height >= output.height || images < 2 || images > 3)
        return std::puts("at least 4 frames, an input smaller than the output, 2 or 3 images"), 2;
    if (test.timing && test.frames < 20) return std::puts("at least 20 frames to measure the time"), 2;
    test.draw();
    if (test.timing) return test.run(images == 3 ? FsrThree : FsrGenerator), game.destroy(test.shown), game.destroy(), 0;
    std::printf("%ux%u from %ux%u, scene at %d%%, frames %u to %u after a cut\n", output.width, output.height, test.render.width, test.render.height,
                option(argc, argv, "speed", 100), test.frames - judgedFrames, test.frames - 1);
    const auto middle = test.run(FsrGenerator);
    bool good = test.judge(3, &middle, 0, middle, keep);
    const auto thirds = images == 3 ? test.run(FsrThree) : Test::Images{};
    for (uint32_t k = 0; good && k < 2; ++k) good = test.judge(2 + 2 * k, images == 3 ? &thirds : nullptr, k, middle, keep);
    for (uint32_t s : {1, 5}) if (keep) save("truth-" + std::to_string(s) + "of6", test.truth[judgedFrames - 1][s].data(), output);
    if (keep) save("before", test.truth[judgedFrames - 1][0].data(), output), save("after", test.truth[judgedFrames - 1][steps].data(), output);
    game.destroy(test.shown);
    game.destroy();
    return !good;
}
