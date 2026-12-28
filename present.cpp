#include "memory.hpp"
#include "completion.hpp"
#include "cadence.hpp"
#include "frames.hpp"
#include "halfway.hpp"
#include "intel.hpp"
#include "menu.hpp"
#include "profile.hpp"
#include "sync.hpp"
#include "present.comp.h"
#include "present_join.comp.h"
#include "present_split.comp.h"

#include <SDL2/SDL_keyboard.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <mutex>
#include <span>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace sotr {
namespace {
using Clock = Cadence::Clock;
static_assert(SceneSplit::mostImages == mostGenerated);
constexpr VkImageSubresourceRange colorRange{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
constexpr VkImageSubresourceLayers colorLayer{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
struct CompositeOptions {
    uint32_t layered, bgra;
    float joinGamma;
};
// As in present.comp.
enum Composite : unsigned { Whole, Split, Join, CompositeCount };
constexpr VkDescriptorType bindings[]{
    VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
    VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
    VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
    VK_DESCRIPTOR_TYPE_STORAGE_IMAGE};

const int refreshOverride = [] {
    const char *value = std::getenv("SOTR_FG_REFRESH_HZ");
    if (!value || !*value) return -1;
    char *end;
    const long hz = std::strtol(value, &end, 10);
    if (*end || (hz != 0 && (hz < 10 || hz > 1000))) return -1;
    std::fprintf(stderr, "[sotr] FG refresh override: %ld Hz (0 disables ceiling)\n", hz);
    return int(hz);
}();
std::atomic<int> displayHz{};

void waitUntil(Clock::time_point target) {
    // Sleep outside the queue and WSI locks; only spin for the scheduler's wake-up margin.
    const auto wake = target - std::chrono::microseconds(200);
    if (Clock::now() < wake) std::this_thread::sleep_until(wake);
    while (Clock::now() < target) __builtin_ia32_pause();
}

Clock::time_point schedulePair(Cadence &cadence, unsigned images, bool xess) {
    const int hz = refreshOverride < 0 ? displayHz.load(std::memory_order_relaxed) : refreshOverride;
    const auto due = cadence.generatedDeadline(Clock::now(), hz, images);
    holdFrames(cadence.shortest() * int(images + 1), xess && images == 1 ? 2 * cadence.spacing : Clock::duration{});
    return due;
}

struct SceneTiming {
    SceneSplit split;
    SceneSplit::Cuts cuts{}; // Of the sampled scene, as the next two.
    unsigned buffers{}, pieces{};
    uint64_t sampled{};
    bool unread{};
    VkQueryPool queries{};
    std::array<VkCommandBuffer, SceneSplit::marks> marks{};
    float tickNs{};
};
struct Picture {
    VkImage image{};
    VkDeviceMemory memory{};
    VkImageView view{};
};

// Frame generation and its interface, recorded into a command buffer of our own. Inside the game's
// buffer they and the upscaler were one block longer than half a frame, which no flip can interrupt.
// The pass goes right behind the scene in the same submission: the fence of the game also
// protects the images and constants that the pass borrows.
struct GenerationPass {
    VkCommandPool pool{};
    VkCommandBuffer cmd{}, composite{}; // Ours, and the game's buffer with the interface.
    std::array<float, mostGenerated> times{}; // Of the generated images, as in generatedTimes().
    unsigned images{}; // None after a reset: then it only starts the history.
    // XeSS answers after the scene. Then `late` puts a copy of the interface over its pictures or, when
    // it has none, `still` over the rendered one.
    std::array<VkCommandBuffer, mostGenerated> late{};
    VkCommandBuffer still{};
    Picture interface{};
    FrameGeneration::Slot *slot{};
    FrameGeneration::Frame shot{};
    std::atomic<uint64_t> frame{};
};
std::array<GenerationPass, FrameQueue::size> passes;
// The last frame whose pass went to the GPU, and the last one whose present is over.
// In between, its image waits to be copied and no other pass may write to it.
std::atomic<uint64_t> passSent{}, frameOver{};

// From the end of a scene until XeSS has made its one image. The worker measures it.
std::atomic<Clock::rep> beside{};
// Several images take XeSS most of a frame, so it works while the images of the last one flip: it gets the scene before
// that, and nothing of a scene waits longer than it has to. One image is quick. Then the end of a scene behind the last
// flip is better: the GPU has work until the game's next scene.
bool worksAhead(const FrameGeneration *source) { return source && source->times().size() > 1; }

struct Presentation {
    VkDevice device{};
    VkExtent2D size{};
    Halfway halfway;
    std::array<Picture, mostGenerated> composed{}; // More than one only for a generator that works inside the scene's pass.
    VkSampler sampler{};
    VkDescriptorSetLayout descriptors{};
    VkPipelineLayout layout{};
    std::array<VkPipeline, CompositeCount> pipelines{};

    VkSwapchainKHR chain{};
    VkCommandPool pool{};
    struct Slot {
        uint64_t copied{}; // Timeline point.
        std::array<VkSemaphore, mostGenerated> acquired{};
    };
    std::array<Slot, 2> slots{};
    unsigned slot{};
    std::vector<VkImage> images;
    std::array<std::vector<VkCommandBuffer>, mostGenerated> copies; // Of each composed image to each of those.
    std::vector<VkSemaphore> ready;
    std::vector<VkSemaphore> waits;
    std::vector<VkPipelineStageFlags> stages;
    bool disabled{}, synchronous{};
    unsigned long long real{}, generated{}, deferred{};
    Cadence cadence{};
    SceneTiming timing{};
} state;
std::mutex guard;

// What the player gets to see. Single dropped images are counted, not hidden: each one is a stutter.
struct Status {
    enum Mode { Unknown, Off, Paused, On } mode{};
    unsigned long long dropped{}, reported{};
    const char *reason{};
    Clock::time_point last{};
} status;

bool success(VkResult result) {
    return result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR;
}

void report() {
    std::fprintf(stderr, "[sotr] present: generated=%llu real=%llu dropped=%llu\n", state.generated, state.real, status.dropped);
}

// The next pair starts a new rhythm.
void breakCadence() {
    state.cadence.ready = Clock::now();
    state.cadence.real = {};
}
void enter(Status::Mode mode) {
    if (status.mode == mode) return;
    constexpr const char *names[]{"", "off", "paused (menu, map or cutscene screen)", "on"};
    std::fprintf(stderr, "[SOTR] Frame generation %s: generated=%llu real=%llu dropped=%llu\n", names[mode], state.generated,
                 state.real, status.dropped);
    status.mode = mode;
    if (mode == Status::On) return;
    state.cadence = {};
    holdFrames({});
}
void miss(const char *reason, unsigned images = 1) {
    // The first images after a menu only start the history.
    if (status.mode != Status::On) return;
    status.dropped += images;
    status.reason = reason;
    const auto now = Clock::now();
    if (now - status.last < std::chrono::seconds(10)) return;
    status.last = now;
    std::fprintf(stderr, "[SOTR] Frame generation left out %llu images, last reason: %s\n", status.dropped - status.reported, status.reason);
    status.reported = status.dropped;
}
void drop(const char *reason) {
    breakCadence();
    miss(reason);
}

// Until the next swapchain. A window change can lose one at any time, that must not end the feature.
void disable(const char *operation, VkResult result) {
    state.disabled = true;
    holdFrames({});
    std::fprintf(stderr, "[SOTR] Frame generation waits for a new swapchain: %s (%d)\n", operation, int(result));
}

// All have the size and format of the screen, and all are written by a shader.
VkResult create(const Device &d, VkImageUsageFlags use, Picture &picture) {
    VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    image.imageType = VK_IMAGE_TYPE_2D;
    image.format = VK_FORMAT_R8G8B8A8_UNORM;
    image.extent = {state.size.width, state.size.height, 1};
    image.mipLevels = image.arrayLayers = 1;
    image.samples = VK_SAMPLE_COUNT_1_BIT;
    image.usage = VK_IMAGE_USAGE_STORAGE_BIT | use;
    VkResult result = vkCreateImage(d.device, &image, nullptr, &picture.image);
    if (result != VK_SUCCESS) return result;
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(d.device, picture.image, &req);
    picture.memory = allocateMemory(d, req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (!picture.memory) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    result = vkBindImageMemory(d.device, picture.image, picture.memory, 0);
    if (result != VK_SUCCESS) return result;
    VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    view.image = picture.image;
    view.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view.format = image.format;
    view.subresourceRange = colorRange;
    return vkCreateImageView(d.device, &view, nullptr, &picture.view);
}
void destroy(VkDevice d, Picture &picture) {
    vkDestroyImageView(d, picture.view, nullptr);
    vkDestroyImage(d, picture.image, nullptr);
    vkFreeMemory(d, picture.memory, nullptr);
    picture = {};
}
void destroyComposite() {
    const VkDevice d = state.device;
    if (!d) return;
    for (auto &pipeline : state.pipelines) vkDestroyPipeline(d, std::exchange(pipeline, {}), nullptr);
    vkDestroyPipelineLayout(d, std::exchange(state.layout, {}), nullptr);
    vkDestroyDescriptorSetLayout(d, std::exchange(state.descriptors, {}), nullptr);
    vkDestroySampler(d, std::exchange(state.sampler, {}), nullptr);
    for (auto &picture : state.composed) destroy(d, picture);
}
VkResult createComposite(const Device &d, VkExtent2D size) {
    state.device = d.device;
    state.size = size;
    VkResult result = create(d, VK_IMAGE_USAGE_TRANSFER_SRC_BIT, state.composed[0]);
    if (result != VK_SUCCESS) return result;
    VkSamplerCreateInfo sampler{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sampler.minFilter = sampler.magFilter = VK_FILTER_LINEAR;
    sampler.addressModeU = sampler.addressModeV = sampler.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    result = vkCreateSampler(d.device, &sampler, nullptr, &state.sampler);
    if (result != VK_SUCCESS) return result;

    VkDescriptorSetLayoutBinding entries[std::size(bindings)]{};
    for (uint32_t i = 0; i < std::size(bindings); ++i)
        entries[i] = {i, bindings[i], 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo set{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    set.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
    set.bindingCount = std::size(entries);
    set.pBindings = entries;
    result = vkCreateDescriptorSetLayout(d.device, &set, nullptr, &state.descriptors);
    if (result != VK_SUCCESS) return result;
    VkPipelineLayoutCreateInfo layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layout.setLayoutCount = 1;
    layout.pSetLayouts = &state.descriptors;
    const VkPushConstantRange options{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(CompositeOptions)};
    layout.pushConstantRangeCount = 1;
    layout.pPushConstantRanges = &options;
    result = vkCreatePipelineLayout(d.device, &layout, nullptr, &state.layout);
    if (result != VK_SUCCESS) return result;
    constexpr std::span<const uint32_t> shaders[]{::present, present_split, present_join};
    for (unsigned kind = 0; kind < CompositeCount && result == VK_SUCCESS; ++kind) {
        VkShaderModuleCreateInfo code{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        code.codeSize = shaders[kind].size_bytes();
        code.pCode = shaders[kind].data();
        VkShaderModule module;
        result = vkCreateShaderModule(d.device, &code, nullptr, &module);
        if (result != VK_SUCCESS) return result;
        VkComputePipelineCreateInfo pipeline{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        pipeline.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, module, "main", nullptr};
        pipeline.layout = state.layout;
        result = vkCreateComputePipelines(d.device, VK_NULL_HANDLE, 1, &pipeline, nullptr, &state.pipelines[kind]);
        vkDestroyShaderModule(d.device, module, nullptr);
    }
    return result;
}

// Reuse small timestamp buffers on sampled frames only. Queue order and the
// previous pair's completed copy protect their query slots without a CPU wait.
void prepareTiming(const Device &d) {
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(d.physical, &props);
    if (!props.limits.timestampComputeAndGraphics) return;
    auto &timing = state.timing;
    VkCommandBufferAllocateInfo alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    alloc.commandPool = state.pool;
    alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    alloc.commandBufferCount = timing.marks.size();
    if (vkAllocateCommandBuffers(d.device, &alloc, timing.marks.data()) != VK_SUCCESS) return;
    VkQueryPoolCreateInfo ci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    ci.queryType = VK_QUERY_TYPE_TIMESTAMP;
    ci.queryCount = alloc.commandBufferCount;
    VkQueryPool queries{};
    if (vkCreateQueryPool(d.device, &ci, nullptr, &queries) != VK_SUCCESS) return;
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    for (unsigned i = 0; i < ci.queryCount; ++i) {
        auto cmd = timing.marks[i];
        if (d.setLoaderData(d.device, cmd) != VK_SUCCESS || vkBeginCommandBuffer(cmd, &begin) != VK_SUCCESS) {
            vkDestroyQueryPool(d.device, queries, nullptr);
            return;
        }
        if (!i) vkCmdResetQueryPool(cmd, queries, 0, ci.queryCount);
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries, i);
        if (vkEndCommandBuffer(cmd) != VK_SUCCESS) {
            vkDestroyQueryPool(d.device, queries, nullptr);
            return;
        }
    }
    timing.queries = queries;
    timing.tickNs = props.limits.timestampPeriod;
}

// Of one composed image to every image of the swapchain.
VkResult recordCopies(const Device &d, unsigned composed) {
    auto &copies = state.copies[composed];
    copies.resize(state.images.size());
    VkCommandBufferAllocateInfo alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    alloc.commandPool = state.pool;
    alloc.commandBufferCount = uint32_t(copies.size());
    VkResult result = vkAllocateCommandBuffers(d.device, &alloc, copies.data());
    if (result != VK_SUCCESS) return copies.clear(), result;
    for (size_t i = 0; i < copies.size(); ++i) {
        VkCommandBuffer cmd = copies[i];
        result = d.setLoaderData(d.device, cmd);
        if (result != VK_SUCCESS) return result;
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        begin.flags = VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT;
        result = vkBeginCommandBuffer(cmd, &begin);
        if (result != VK_SUCCESS) return result;
        // Both semaphores wait for every stage.
        const auto dst = imageBarrier(state.images[i], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                      {VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT}, transferWrite);
        barrier(cmd, {}, {&dst, 1});
        VkImageCopy copy{colorLayer, {}, colorLayer, {}, {state.size.width, state.size.height, 1}};
        vkCmdCopyImage(cmd, state.composed[composed].image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, state.images[i],
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        const auto done = imageBarrier(state.images[i], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                                       transferWrite, untouched);
        barrier(cmd, {}, {&done, 1});
        result = vkEndCommandBuffer(cmd);
        if (result != VK_SUCCESS) return result;
    }
    return VK_SUCCESS;
}

// Prepare every copy before acquiring anything: an allocation/recording error cannot strand a WSI image.
VkResult prepareCopies(const Device &d, VkSwapchainKHR chain, uint32_t family, bool paced) {
    if (!d.setLoaderData) return VK_ERROR_INITIALIZATION_FAILED;
    uint32_t count{};
    VkResult result = vkGetSwapchainImagesKHR(d.device, chain, &count, nullptr);
    if (result != VK_SUCCESS) return result;
    if (count < 2) return VK_ERROR_FEATURE_NOT_PRESENT;
    state.images.resize(count);
    result = vkGetSwapchainImagesKHR(d.device, chain, &count, state.images.data());
    if (result != VK_SUCCESS) return result;
    state.ready.resize(count);
    VkCommandPoolCreateInfo pool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pool.queueFamilyIndex = family;
    result = vkCreateCommandPool(d.device, &pool, nullptr, &state.pool);
    if (result != VK_SUCCESS) return result;
    VkSemaphoreCreateInfo sem{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    for (auto &slot : state.slots)
        for (auto &acquired : slot.acquired)
            if (result = vkCreateSemaphore(d.device, &sem, nullptr, &acquired); result != VK_SUCCESS) return result;
    for (auto &ready : state.ready)
        if (result = vkCreateSemaphore(d.device, &sem, nullptr, &ready); result != VK_SUCCESS) return result;
    if (result = recordCopies(d, 0); result != VK_SUCCESS) return result;
    if (paced) prepareTiming(d);
    state.chain = chain;
    return VK_SUCCESS;
}

// Keep all Vulkan calls downstream, including all presentations through MangoHud.
// The worker never holds a queue or swapchain lock while waiting for the GPU or the next flip.
std::recursive_mutex queueAccess; // A flip sends the next piece of the scene before it lets go.
std::mutex wsi;
struct Pending {
    VkDevice device{};
    VkQueue queue{};
    VkSwapchainKHR chain{};
    // The first `images` of each belong to the generated ones, in the order of their flips.
    std::array<VkSemaphore, mostGenerated> middle{}, acquired{};
    VkSemaphore ready{};
    uint64_t copied{};
    std::array<uint32_t, mostGenerated> extra{};
    uint32_t images{}, index{}, gameLimit{};
    bool paced{};
    uint64_t scenePoint{}; // Next-scene work queued after the XeSS copy, before the next flip.
    // For XeSS the worker makes `copied` itself.
    FrameGeneration *source{};
    FrameGeneration::Slot *slot{};
    std::array<VkCommandBuffer, mostGenerated> late{};
    VkCommandBuffer still{};
    const char *missing{}; // Why another image stands in for one or more of them.
    unsigned made{};       // How many are really there.
    VkResult result{};
    bool busy{};
    unsigned sent{}; // Flips of generated images.
    Clock::time_point deadline{}; // Of the next flip.
} pending;

// The finished one in `pending`, or one shown without the worker.
void countPair(const Pending &pair) {
    constexpr unsigned often = 2400;
    const auto before = state.generated;
    ++state.real;
    state.generated += pair.made;
    if (pair.made < pair.images) miss(pair.missing, pair.images - pair.made);
    if (state.generated / often != before / often) report();
}

// XeSS answers when the GPU is through with the scene. The game goes on submitting the next one meanwhile.
VkResult fetch(Pending &pair) {
    constexpr uint64_t second = 1'000'000'000;
    const auto reached = [&](VkSemaphore semaphore, uint64_t value) {
        const VkSemaphoreWaitInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, nullptr, 0, 1, &semaphore, &value};
        return vkWaitSemaphores(pair.device, &info, second) == VK_SUCCESS;
    };
    const bool ahead = worksAhead(pair.source), timed = !ahead && reached(pair.source->inputs(), pair.slot->value);
    const auto begin = Clock::now();
    using Result = FrameGeneration::Result;
    const auto times = pair.source->times();
    const auto rendering = uint32_t(times.size()); // Stands for the rendered image.
    std::array<Result, mostGenerated> made{};
    for (uint32_t i = 0; i < rendering; ++i) {
        made[i] = pair.source->result(pair.slot, second, i);
        if (made[i].state == Result::None) pair.missing = made[i].reason;
        if (made[i].state == Result::Pending) {
            pair.missing = "XeSS did not answer";
            withdraw(Generation, rendering > 1 ? XessFour : XessGenerator);
            break;
        }
    }
    VkResult result = VK_SUCCESS;
    for (uint32_t flip = 0, last = ~0u; flip < pair.images; ++flip) {
        // The next one in time stands in for one that is missing: the game must never run backwards.
        auto which = imageForFlip(flip, pair.images, times);
        while (which < rendering && made[which].state != Result::Ready) ++which;
        const bool ready = which < rendering, again = which == std::exchange(last, which); // Still in `composed`.
        pair.made += ready && !again;
        // Here and not on the queue, where the game's next scene would have to wait as well. After one image it does anyway.
        if (ahead && ready && !again) reached(pair.source->outputs(), made[which].value);
        const VkSemaphore waits[]{pair.acquired[flip], pair.source->outputs()};
        const uint64_t values[]{0, ready ? made[which].value : 0};
        constexpr VkPipelineStageFlags stages[]{VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT};
        const VkCommandBuffer commands[]{ready ? pair.late[which] : pair.still, state.copies[0][pair.extra[flip]]};
        const uint32_t count = ready ? 2 : 1;
        const VkTimelineSemaphoreSubmitInfo numbers{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, nullptr, count, values, 0, nullptr};
        const VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO, &numbers, count, waits, stages, again ? 1u : 2u, commands + again, 1, &pair.middle[flip]};
        std::scoped_lock access(wsi, queueAccess);
        result = submitPoint(pair.queue, &submit, VK_NULL_HANDLE);
        if (result != VK_SUCCESS) return result;
        pair.copied = lastPoint();
    }
    if (timed && !pair.missing && made[0].state == Result::Ready && reached(pair.source->outputs(), made[0].value)) {
        const auto took = (Clock::now() - begin).count(), old = beside.load(std::memory_order_relaxed);
        beside.store(old ? old + (took - old) / 8 : took, std::memory_order_relaxed);
    }
    result = waitPoint(pair.copied);
    pair.source->release(pair.slot);
    return result;
}

// One independent scene can follow the images of a frame. Keep the command handles behind the
// next flips until those; the application's fence still retires the whole scene.
struct SceneTail {
    std::array<VkCommandBuffer, SceneSplit::limit + SceneSplit::marks> buffers;
    uint32_t first{};
    std::array<uint32_t, mostGenerated + 2> ends{}; // In `buffers`: how much may follow after so many flips.
    // Writers hold both wsi and this lock. Fence polls must not wait on a flip.
    std::mutex mutex;
    VkFence fence{};
    VkDevice failed{};
} tail;
VkSwapchainKHR gameChain{};
uint32_t gameHeld{};
std::condition_variable_any changed;
std::jthread worker;

VkResult timedPresent(VkQueue queue, const VkPresentInfoKHR &info, Clock::time_point &presented) {
    const auto start = Clock::now();
    const auto result = vkQueuePresentKHR(queue, &info);
    presented = state.cadence.handoff(start, Clock::now());
    return result;
}

// Whether so many flips are enough for the whole scene and its fence. The fence and all that the game submits next
// follow the last flip, unless XeSS works ahead.
bool lastPiece(unsigned flips) {
    return flips > pending.images || (worksAhead(pending.source) && tail.ends[flips] == tail.ends[pending.images + 1]);
}
// What may follow so many flips. The caller holds wsi.
VkResult sendTail(unsigned flips, VkFence done) {
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = tail.ends[flips] - tail.first;
    submit.pCommandBuffers = tail.buffers.data() + std::exchange(tail.first, tail.ends[flips]);
    const bool last = lastPiece(flips);
    if (!submit.commandBufferCount && !last) return VK_SUCCESS;
    std::lock_guard access(queueAccess);
    if (pending.source && pending.paced && pending.copied && flips <= pending.images) {
        const auto result = submitPoint(pending.queue, &submit, last ? done : VK_NULL_HANDLE);
        if (result == VK_SUCCESS) pending.scenePoint = lastPoint();
        return result;
    }
    return vkQueueSubmit(pending.queue, 1, &submit, last ? done : VK_NULL_HANDLE);
}

void presentImages(std::stop_token stop) {
    std::unique_lock lock(wsi);
    while (changed.wait(lock, stop, [] { return pending.busy; })) {
        lock.unlock();
        VkResult result = pending.source ? fetch(pending) : waitPoint(pending.copied);
        if (result == VK_SUCCESS) {
            const auto show = [](VkSemaphore wait, uint32_t index, Clock::time_point &presented) {
                VkPresentInfoKHR info{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
                info.waitSemaphoreCount = info.swapchainCount = 1;
                info.pWaitSemaphores = &wait;
                info.pSwapchains = &pending.chain;
                info.pImageIndices = &index;
                // A late scene can delay the overlay even when the image was ready.
                // Start the next interval from a flip the GPU can actually execute.
                std::unique_lock scene(wsi);
                while (pending.scenePoint) {
                    const auto point = std::exchange(pending.scenePoint, 0);
                    scene.unlock();
                    if (waitPoint(point) != VK_SUCCESS) return VK_ERROR_DEVICE_LOST;
                    scene.lock();
                }
                std::lock_guard access(queueAccess);
                const auto before = presented;
                const auto result = timedPresent(pending.queue, info, presented);
                if (index == pending.index || !success(result)) return result;
                // The game can use the released acquisition slot during the delay of the next flip.
                ++pending.gameLimit;
                pending.deadline = state.cadence.nextDeadline(presented, before);
                changed.notify_all();
                // Behind the first flip the game's own thread sends what fits.
                if (++pending.sent == 1 || !tail.fence) return result;
                if (sendTail(pending.sent, tail.fence) != VK_SUCCESS) return VK_ERROR_DEVICE_LOST;
                if (!lastPiece(pending.sent)) return result;
                std::lock_guard update(tail.mutex);
                tail.fence = VK_NULL_HANDLE;
                changed.notify_all();
                return result;
            };
            if (pending.paced) {
                lock.lock();
                pending.deadline = schedulePair(state.cadence, pending.images, pending.source != nullptr);
                lock.unlock();
                waitUntil(pending.deadline);
            }
            auto shown = state.cadence.real;
            for (uint32_t i = 0; i < pending.images && result != VK_ERROR_DEVICE_LOST; ++i) {
                const auto one = show(pending.middle[i], pending.extra[i], shown);
                if (pending.paced && success(one)) waitUntil(pending.deadline);
                if (result == VK_SUCCESS || !success(one)) result = one;
            }
            if (result != VK_ERROR_DEVICE_LOST) {
                const auto real = show(pending.ready, pending.index, state.cadence.real);
                if (result == VK_SUCCESS || !success(real)) result = real;
            }
        }
        lock.lock();
        state.cadence.overlapped = tail.fence != VK_NULL_HANDLE;
        if (tail.fence) {
            const bool lost = result == VK_ERROR_DEVICE_LOST || sendTail(pending.images + 1, tail.fence) != VK_SUCCESS;
            std::lock_guard update(tail.mutex);
            if (lost) {
                // Earlier commands are in flight. Don't retry or wait for an unsent fence.
                tail.failed = pending.device;
                result = VK_ERROR_DEVICE_LOST;
            }
            tail.fence = VK_NULL_HANDLE;
        }
        pending.result = result;
        pending.busy = false;
        changed.notify_all();
    }
}

// A blocked game acquire must not prevent the outstanding presentation from returning its image.
template <class Acquire> VkResult acquireGame(VkSwapchainKHR chain, uint64_t timeout, Acquire acquire) {
    StallTimer timer(Stall::Acquire);
    std::unique_lock lock(wsi);
    while (pending.chain == chain && pending.busy) {
        const auto limit = pending.gameLimit;
        const auto start = Clock::now();
        if (gameHeld < limit) {
            VkResult result = acquire(0);
            if (success(result)) ++gameHeld;
            if (result != VK_NOT_READY && result != VK_TIMEOUT) return result;
        }
        if (!timeout) return VK_NOT_READY;
        const auto progress = [&] { return !pending.busy || pending.chain != chain || pending.gameLimit != limit; };
        if (timeout > uint64_t(INT64_MAX)) {
            changed.wait(lock, progress);
        } else {
            if (!changed.wait_for(lock, std::chrono::nanoseconds(timeout), progress)) return VK_TIMEOUT;
            auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
            if (uint64_t(elapsed) >= timeout) return VK_TIMEOUT;
            timeout -= uint64_t(elapsed);
        }
    }
    if (tail.failed) return VK_ERROR_DEVICE_LOST;
    if (pending.chain == chain && !success(pending.result)) return pending.result;
    // No worker can start on this chain until the game presents again. Let unrelated
    // queue operations and teardown on other chains proceed during an infinite wait.
    lock.unlock();
    VkResult result = acquire(timeout);
    if (success(result)) {
        lock.lock();
        if (gameChain != chain) {
            gameChain = chain;
            gameHeld = 0;
        }
        ++gameHeld;
    }
    return result;
}

VkResult acquireNext(VkDevice device, VkSwapchainKHR chain, uint64_t timeout, VkSemaphore semaphore, VkFence fence,
                     uint32_t *index) {
    return acquireGame(chain, timeout, [&](uint64_t wait) {
        return vkAcquireNextImageKHR(device, chain, wait, semaphore, fence, index);
    });
}
VkResult acquireNext2(VkDevice device, const VkAcquireNextImageInfoKHR *info, uint32_t *index) {
    return acquireGame(info->swapchain, info->timeout, [&](uint64_t wait) {
        auto request = *info;
        request.timeout = wait;
        return vkAcquireNextImage2KHR(device, &request, index);
    });
}

VkResult fenceStatus(VkDevice device, VkFence fence) {
    {
        std::lock_guard lock(tail.mutex);
        if (tail.failed == device) return VK_ERROR_DEVICE_LOST;
        if (tail.fence == fence && pending.device == device) return VK_NOT_READY;
    }
    return vkGetFenceStatus(device, fence);
}

VkResult waitFences(VkDevice device, uint32_t count, const VkFence *fences, VkBool32 all, uint64_t timeout) {
    StallTimer timer(Stall::Fence);
    // A driver wait must not race the worker's submission of the same fence.
    const bool finite = timeout && timeout != UINT64_MAX;
    const auto start = finite ? Clock::now() : Clock::time_point{};
    const auto remaining = [&] {
        if (!finite) return timeout;
        const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start);
        return timeout - std::min<uint64_t>(timeout, elapsed.count());
    };
    std::unique_lock lock(tail.mutex);
    const auto fence = tail.fence;
    if (fence && pending.device == device && std::find(fences, fences + count, fence) != fences + count) {
        const bool any = !all && count > 1;
        while (tail.fence == fence) {
            // A wait-any can finish on another fence before the flip.
            if (any) {
                for (uint32_t i = 0; i < count; ++i) {
                    if (fences[i] == fence) continue;
                    const auto status = vkGetFenceStatus(device, fences[i]);
                    if (status != VK_NOT_READY) return status;
                }
            }
            const auto left = remaining();
            if (!left) return VK_TIMEOUT;
            if (!any && left == UINT64_MAX) {
                changed.wait(lock);
            } else {
                const auto slice = std::min<uint64_t>(left, any ? 200000 : 1000000000);
                changed.wait_for(lock, std::chrono::nanoseconds(slice));
            }
        }
    }
    if (tail.failed == device) return VK_ERROR_DEVICE_LOST;
    lock.unlock();
    return vkWaitForFences(device, count, fences, all, remaining());
}

template <auto &call, typename... Args> auto queueCall(VkQueue queue, Args... args) -> decltype(call(queue, args...)) {
    // Later queue operations must not overtake a scene that the game has
    // already submitted. Other queues can still supply dependencies.
    {
        std::unique_lock lock(tail.mutex);
        changed.wait(lock, [queue] { return !tail.fence || pending.queue != queue; });
        if constexpr (std::is_same_v<decltype(call(queue, args...)), VkResult>)
            if (tail.failed) return VK_ERROR_DEVICE_LOST;
    }
    std::lock_guard lock(queueAccess);
    return call(queue, args...);
}
template <auto &call, typename Handle> VkResult waitIdle(Handle handle) {
    StallTimer timer(Stall::Idle);
    const auto status = drainPresentation();
    // The game has one queue, so nothing that this waits for still needs the lock.
    std::lock_guard access(queueAccess);
    const auto idle = call(handle);
    return status == VK_SUCCESS ? idle : status;
}
// Feral submits the next scene in one independent batch, often *before*
// the worker presents the preceding generated images. Submitting it intact puts
// all flips (including overlay draws) behind another full frame of work.
// It belongs to the next frame, whose final submit covers it on the timeline.
VkResult interleave(std::unique_lock<std::mutex> &lock, const VkSubmitInfo &scene, VkFence fence) {
    auto &timing = state.timing;
    const auto frame = state.deferred;
    // At most one pair is outstanding. By two pairs later the sampled
    // scene and the copy following it have both retired.
    if (timing.unread && frame - timing.sampled >= 2) {
        const unsigned pieces = timing.pieces;
        std::array<uint64_t, SceneSplit::marks> t;
        if (vkGetQueryPoolResults(state.device, timing.queries, 0, timing.buffers + pieces, sizeof(t), t.data(),
                                  sizeof(t[0]), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)
            timing.split.measure(timing.buffers, {t.data(), timing.buffers + pieces}, timing.cuts, frame);
        timing.unread = false;
    }
    const auto count = scene.commandBufferCount;
    const auto ticks = [&](Clock::duration time) {
        const auto ns = std::chrono::duration<double, std::nano>(time).count();
        return timing.queries && ns > 0 ? uint64_t(ns / timing.tickNs) : 0;
    };
    // The game's copy to the swapchain and ours follow each scene.
    constexpr auto copies = std::chrono::microseconds(150);
    const auto images = pending.images;
    const bool ahead = worksAhead(pending.source);
    // Once XeSS has queued the copy, the scene can no longer run beside generation.
    const bool queued = pending.source && pending.paced && pending.copied;
    const auto reserve = ahead || queued ? copies : Clock::duration::zero();
    SceneSplit::Cuts cuts;
    if (pending.sent || ahead || queued) {
        const auto remaining = ticks(pending.deadline - Clock::now() - reserve);
        const auto step = ticks(state.cadence.spacing - reserve);
        cuts = queued && !ahead ? timing.split.queuedPair(count, remaining, step, pending.sent != 0, frame)
                                : timing.split.late(count, remaining, frame, step, images, pending.sent);
    } else {
        cuts = timing.split.early(count, ticks(state.cadence.shortest()), ticks(copies),
                                  ticks(Clock::duration(beside.load(std::memory_order_relaxed))), frame, images);
    }
    const bool sample = timing.queries && !timing.unread &&
                        (frame - timing.sampled >= SceneSplit::samplePeriod || !timing.split.fresh(count, frame));
    unsigned end = 0, mark = 0, pieces = 0;
    auto &list = tail.buffers;
    for (unsigned flips = 0, i = 0; flips <= images + 1; ++flips) {
        const unsigned edge = flips <= images ? cuts.flip(flips, images) : count;
        if (i < edge) {
            ++pieces;
            if (sample) list[end++] = timing.marks[mark++];
        }
        for (; i < edge; ++i) {
            list[end++] = scene.pCommandBuffers[i];
            if (sample) list[end++] = timing.marks[mark++];
        }
        tail.ends[flips] = end;
    }
    tail.first = 0;
    auto result = sendTail(0, fence);
    if (result != VK_SUCCESS) return result;
    bool begun = tail.first;
    unsigned flips = 0;
    if (!lastPiece(0)) {
        changed.wait(lock, [] { return !pending.busy || pending.sent; });
        flips = std::max(pending.sent, 1u);
        result = sendTail(flips, fence);
        if (result != VK_SUCCESS) return begun ? VK_ERROR_DEVICE_LOST : result;
        begun = tail.first;
    }
    if (lastPiece(flips)) {
    } else if (pending.busy) {
        // Let Feral prepare the next frame while the worker paces this one.
        std::lock_guard update(tail.mutex);
        tail.fence = fence;
    } else {
        result = sendTail(images + 1, fence);
    }
    // An earlier piece is in flight: retrying the original batch is unsafe.
    if (result != VK_SUCCESS && begun) return VK_ERROR_DEVICE_LOST;
    if (sample && result == VK_SUCCESS) {
        timing.sampled = frame;
        timing.buffers = count;
        timing.pieces = pieces;
        timing.cuts = cuts;
        timing.unread = true;
    }
    return result;
}

// Our pass for the scene in this submission, or null.
VkCommandBuffer passBehind(std::span<const VkCommandBuffer> list) {
    const auto frame = gameFrames.submit(list);
    if (!frame) return VK_NULL_HANDLE;
    auto &pass = passes[frame % passes.size()];
    if (pass.frame.load(std::memory_order_acquire) != frame || std::ranges::find(list, pass.composite) == list.end() ||
        passSent.load(std::memory_order_relaxed) > frameOver.load(std::memory_order_acquire)) return VK_NULL_HANDLE;
    passSent.store(frame, std::memory_order_release);
    return pass.cmd;
}
} // namespace

// Called by the game's SDL event pump, never the render or presentation thread.
// Retain the last focused display across alt-tab; no window pointer crosses threads.
void sampleDisplayRefresh() {
    if (refreshOverride >= 0) return;
    thread_local Clock::time_point next{};
    const auto now = Clock::now();
    if (now < next) return;
    next = now + std::chrono::seconds(1);
    static const auto focus =
        reinterpret_cast<decltype(&SDL_GetKeyboardFocus)>(dlsym(RTLD_DEFAULT, "SDL_GetKeyboardFocus"));
    static const auto display =
        reinterpret_cast<decltype(&SDL_GetWindowDisplayIndex)>(dlsym(RTLD_DEFAULT, "SDL_GetWindowDisplayIndex"));
    static const auto current =
        reinterpret_cast<decltype(&SDL_GetCurrentDisplayMode)>(dlsym(RTLD_DEFAULT, "SDL_GetCurrentDisplayMode"));
    if (!focus || !display || !current) return;
    auto *window = focus();
    if (!window) return;
    const int index = display(window);
    SDL_DisplayMode mode{};
    if (index < 0 || current(index, &mode) != 0) return;
    const int hz = mode.refresh_rate >= 10 && mode.refresh_rate <= 1000 ? mode.refresh_rate : 0;
    if (displayHz.exchange(hz, std::memory_order_relaxed) != hz)
        std::fprintf(stderr, "[sotr] FG display %d: %d Hz\n", index, hz);
}

uint32_t displayRefresh() { return uint32_t(displayHz.load(std::memory_order_relaxed)); }

VkResult drainPresentation() {
    std::unique_lock lock(wsi);
    changed.wait(lock, [] { return !pending.busy; });
    return tail.failed ? VK_ERROR_DEVICE_LOST : VK_SUCCESS;
}

void forgetPresentationDevice(VkDevice device) {
    // A render-size change also destroys the swapchain resources, not the
    // game's device or its outstanding fences.
    std::scoped_lock lock(wsi, tail.mutex);
    if (tail.failed == device) tail.failed = VK_NULL_HANDLE;
}

VkResult finishFrame(VkQueue queue) {
    // Checked first: with a pair pending, the queue can be closed until its real flip.
    return frameCovered() ? VK_SUCCESS : queueCall<submitFramePoint>(queue);
}

static VkResult submitForGame(VkQueue queue, uint32_t count, const VkSubmitInfo *submits, VkFence fence) {
    VkSubmitInfo scene;
    std::array<VkCommandBuffer, SceneSplit::limit> list;
    VkCommandBuffer pass{};
    if (count == 1 && submits->commandBufferCount < list.size()) {
        pass = passBehind({submits->pCommandBuffers, submits->commandBufferCount});
        if (pass) {
            std::copy_n(submits->pCommandBuffers, submits->commandBufferCount, list.begin());
            scene = *submits;
            list[scene.commandBufferCount++] = pass;
            scene.pCommandBuffers = list.data();
            submits = &scene;
        }
    } else
        for (uint32_t i = 0; i < count; ++i) gameFrames.submit({submits[i].pCommandBuffers, submits[i].commandBufferCount});
    if (count && submits[count - 1].signalSemaphoreCount) gameFrames.close();
    if (profileLevel() && count) profileSubmit(count, submits);
    StallTimer timer(Stall::Submit);
    // Keep semaphore scopes, extension chains and all non-scene batches intact.
    if (pass && fence && !submits->pNext && !submits->waitSemaphoreCount && !submits->signalSemaphoreCount) {
        std::unique_lock lock(wsi);
        if (pending.busy && pending.queue == queue && !tail.fence) return interleave(lock, *submits, fence);
    }
    // The game's last submit of a frame signals the semaphore for its present.
    if (count == 1 && submits->signalSemaphoreCount) return queueCall<submitPoint>(queue, submits, fence);
    return queueCall<submitPlain>(queue, count, submits, fence);
}


static VkResult presentationSubmit(VkQueue queue, uint32_t count, const VkSubmitInfo *submits, VkFence fence) {
    markSubmission();
    const auto result = submitForGame(queue, count, submits, fence);
    if (count && submits[count - 1].signalSemaphoreCount) markLastSubmission();
    return result;
}

PFN_vkVoidFunction presentationProc(const char *n) {
#define HOOK(name, fn)                                                                                                 \
    if (!std::strcmp(n, "vk" #name)) return reinterpret_cast<PFN_vkVoidFunction>(static_cast<PFN_vk##name>(fn))
    HOOK(AcquireNextImageKHR, acquireNext);
    HOOK(AcquireNextImage2KHR, acquireNext2);
    HOOK(GetFenceStatus, fenceStatus);
    HOOK(WaitForFences, waitFences);
    HOOK(QueueWaitIdle, waitIdle<vkQueueWaitIdle>);
    HOOK(DeviceWaitIdle, waitIdle<vkDeviceWaitIdle>);
    HOOK(QueueSubmit, presentationSubmit);
    HOOK(QueueSubmit2, queueCall<vkQueueSubmit2>);
    HOOK(QueueSubmit2KHR, queueCall<vkQueueSubmit2KHR>);
    HOOK(QueueBindSparse, queueCall<vkQueueBindSparse>);
    HOOK(QueueBeginDebugUtilsLabelEXT, queueCall<vkQueueBeginDebugUtilsLabelEXT>);
    HOOK(QueueInsertDebugUtilsLabelEXT, queueCall<vkQueueInsertDebugUtilsLabelEXT>);
    HOOK(QueueEndDebugUtilsLabelEXT, queueCall<vkQueueEndDebugUtilsLabelEXT>);
#undef HOOK
    return nullptr;
}

VkResult presentAlone(VkQueue queue, const VkPresentInfoKHR *info) { return queueCall<vkQueuePresentKHR>(queue, info); }
VkResult waitForDevice(VkDevice device) { return waitIdle<vkDeviceWaitIdle>(device); }

PFN_vkVoidFunction VKAPI_PTR sharedDeviceProc(VkDevice device, const char *name) {
    // Not a submission of the game.
    if (!std::strcmp(name, "vkQueueSubmit")) return reinterpret_cast<PFN_vkVoidFunction>(queueCall<submitPlain, uint32_t, const VkSubmitInfo *, VkFence>);
    const auto shared = presentationProc(name);
    return shared ? shared : vkGetDeviceProcAddr(device, name);
}

namespace {
VkResult createPass(const Device &d, uint32_t family, GenerationPass &pass) {
    if (!d.setLoaderData) return VK_ERROR_INITIALIZATION_FAILED;
    const VkCommandPoolCreateInfo pool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_TRANSIENT_BIT, family};
    auto result = vkCreateCommandPool(d.device, &pool, nullptr, &pass.pool);
    if (result != VK_SUCCESS) return result;
    const VkCommandBufferAllocateInfo info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pass.pool,
                                           VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    for (auto *cmd : {&pass.cmd, &pass.still, &pass.late[0], &pass.late[1], &pass.late[2]}) {
        if (result == VK_SUCCESS) result = vkAllocateCommandBuffers(d.device, &info, cmd);
        if (result == VK_SUCCESS) result = d.setLoaderData(d.device, *cmd);
    }
    return result;
}

using Pictures = std::array<VkDescriptorImageInfo, std::size(bindings)>;
VkDescriptorImageInfo sampled(const Image &image) { return {state.sampler, image.view, image.layout}; }
VkDescriptorImageInfo stored(VkImageView view) { return {VK_NULL_HANDLE, view, VK_IMAGE_LAYOUT_GENERAL}; }

// Leaves out what a pass does not use.
void composite(VkCommandBuffer cmd, Composite kind, const Pictures &pictures, VkDescriptorBufferInfo constants, const CompositeOptions &options) {
    VkWriteDescriptorSet writes[std::size(bindings)]{};
    uint32_t count = 0;
    for (uint32_t i = 0; i < std::size(bindings); ++i) {
        const bool buffer = bindings[i] == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        if (buffer ? !constants.buffer : !pictures[i].imageView) continue;
        writes[count++] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, i, 0, 1, bindings[i],
                           buffer ? nullptr : &pictures[i], buffer ? &constants : nullptr, nullptr};
    }
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, state.pipelines[kind]);
    vkCmdPushConstants(cmd, state.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(options), &options);
    vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, state.layout, 0, count, writes);
    vkCmdDispatch(cmd, (state.size.width + 7) / 8, (state.size.height + 7) / 8, 1);
}
Pictures screen(const Image &picture, const Interface &ui) {
    return {sampled(picture), sampled(ui.hud), sampled(ui.lut), {}, {}, sampled(ui.overlay.view ? ui.overlay : ui.hud)};
}

// `before`: what else the pass reads. The game's composite read the interface and its constants after
// barriers that open every shader stage, and the copy of the previous composition is on the queue.
void beginComposed(VkCommandBuffer cmd, const Picture &composed, const VkImageMemoryBarrier2 *before = nullptr) {
    const auto inputs = memoryBarrier(computeWrite, computeRead);
    const VkImageMemoryBarrier2 images[]{imageBarrier(composed.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                                                      {VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT}, computeWrite),
                                         before ? *before : VkImageMemoryBarrier2{}};
    barrier(cmd, {&inputs, 1}, {images, before ? 2u : 1u});
}
void endComposed(VkCommandBuffer cmd, const Picture &composed) {
    if (profileLevel()) profileEffect(cmd, "companion: generated frame HUD");
    const auto end = imageBarrier(composed.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, computeWrite, transferRead);
    barrier(cmd, {}, {&end, 1});
}
// The generated image as the game would show it, with this frame's interface.
void compose(VkCommandBuffer cmd, const Image &generated, const Picture &composed, const Interface &ui, bool bgra) {
    beginComposed(cmd, composed);
    auto pictures = screen(generated, ui);
    pictures[4] = stored(composed.view);
    composite(cmd, Whole, pictures, {ui.constants, ui.offset, 32}, {ui.overlay.view != VK_NULL_HANDLE, bgra, 1});
    endComposed(cmd, composed);
}

VkImageMemoryBarrier2 handOver(const Image &image, uint32_t from, uint32_t to, Use before, Use after) {
    auto result = imageBarrier(image.image, image.layout, image.layout, before, after);
    result.srcQueueFamilyIndex = from;
    result.dstQueueFamilyIndex = to;
    return result;
}
// What XeSS wants to see of a frame, and a copy of the interface for later.
void split(VkCommandBuffer cmd, uint32_t family, const GenerationPass &pass, const Output &made, const Interface &ui) {
    const auto &slot = *pass.slot;
    const auto inputs = memoryBarrier(effectWrite, effectUse);
    VkImageMemoryBarrier2 begin[6], end[5];
    unsigned count = 0;
    for (const auto *image : {&slot.color, &slot.depth, &slot.motion, &slot.halfDepth, &slot.halfMotion}) {
        if (!image->image) continue;
        begin[count] = imageBarrier(image->image, VK_IMAGE_LAYOUT_UNDEFINED, image->layout, effectWrite, effectWrite);
        end[count++] = handOver(*image, family, VK_QUEUE_FAMILY_EXTERNAL, effectWrite, untouched);
    }
    begin[count] = imageBarrier(pass.interface.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, computeRead, computeWrite);
    barrier(cmd, {&inputs, 1}, {begin, count + 1});
    auto pictures = screen(made.upscaled, ui);
    pictures[4] = stored(slot.color.view);
    pictures[6] = stored(pass.interface.view);
    composite(cmd, Split, pictures, {ui.constants, ui.offset, 32}, {ui.overlay.view != VK_NULL_HANDLE, false, 1});
    for (const auto &[from, to] : {std::pair{&made.depth, &slot.depth}, {&made.motion, &slot.motion}}) {
        const VkImageCopy copy{colorLayer, {}, colorLayer, {}, {from->size.width, from->size.height, 1}};
        vkCmdCopyImage(cmd, from->image, from->layout, to->image, to->layout, 1, &copy);
    }
    if (slot.halfDepth.image)
        state.halfway.record(cmd, made.depth, made.motion, {float(made.motion.size.width), float(made.motion.size.height)}, slot.halfDepth, slot.halfMotion);
    barrier(cmd, {}, {end, count});
    if (profileLevel()) profileEffect(cmd, "companion: inputs for XeSS");
}
// In front of the copy to the screen: `picture` with the interface of its frame. All go through one image, in turn.
VkResult join(VkCommandBuffer cmd, uint32_t family, const Image &picture, const GenerationPass &pass, const Interface &ui, bool bgra) {
    const VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    if (const auto result = vkBeginCommandBuffer(cmd, &begin); result != VK_SUCCESS) return result;
    const auto back = handOver(picture, VK_QUEUE_FAMILY_EXTERNAL, family, untouched, computeRead);
    const auto &composed = state.composed[0];
    beginComposed(cmd, composed, &back);
    composite(cmd, Join, {sampled(picture), {state.sampler, pass.interface.view, VK_IMAGE_LAYOUT_GENERAL}, {}, {}, stored(composed.view)},
              {}, {false, bgra, ui.gamma});
    const auto end = imageBarrier(composed.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, computeWrite, transferRead);
    barrier(cmd, {}, {&end, 1});
    return vkEndCommandBuffer(cmd);
}

void describe(FrameGeneration::Frame &shot, const Output &made, const Camera &camera) {
    std::ranges::copy(camera.view, shot.view);
    std::ranges::copy(camera.projection, shot.projection);
    shot.jitterX = std::clamp(camera.jitterX, -0.5f, 0.5f);
    shot.jitterY = std::clamp(camera.jitterY, -0.5f, 0.5f);
    shot.motionScaleX = float(made.motion.size.width);
    shot.motionScaleY = float(made.motion.size.height);
    shot.cut = made.reset;
}
} // namespace

void recordGeneration(const Device &d, uint32_t family, uint64_t frame, VkCommandBuffer composite, const Interface &ui,
                      const Output &made, const Camera &camera, VkFormat swapFormat) {
    std::lock_guard lock(guard);
    auto &pass = passes[frame % passes.size()];
    if (state.disabled || pass.frame.load(std::memory_order_relaxed) == frame || !ui.hud.view || !ui.lut.view || !ui.constants) return;
    const auto size = made.upscaled.size;
    if (!state.layout) {
        if (const auto result = createComposite(d, size); result != VK_SUCCESS) {
            destroyComposite();
            return disable("creating the interface pass", result);
        }
    }
    if (state.size.width != size.width || state.size.height != size.height) return;
    const bool xess = madeByXess(made.generating);
    if (!pass.pool || (xess && !pass.interface.image)) {
        auto result = pass.pool ? VK_SUCCESS : createPass(d, family, pass);
        if (result == VK_SUCCESS && xess) result = create(d, VK_IMAGE_USAGE_SAMPLED_BIT, pass.interface);
        if (result != VK_SUCCESS) {
            vkDestroyCommandPool(d.device, std::exchange(pass.pool, {}), nullptr);
            destroy(d.device, pass.interface);
            return disable("creating the generation pass", result);
        }
    }
    auto *const source = xess ? intelFrames() : nullptr;
    const auto times = source ? source->times() : generatedTimes(made.generating);
    if (xess) {
        if (!source) return;
        if (times.size() > 1 && !state.halfway && !state.halfway.create(d, made.depth.size))
            return disable("creating the pass for the picture in the middle", VK_ERROR_OUT_OF_DEVICE_MEMORY);
        // The frame that had the last one was never presented.
        if (pass.slot) source->release(pass.slot);
        pass.slot = source->acquire();
        if (!pass.slot) return;
    } else
        for (size_t i = 1; i < times.size(); ++i)
            if (!state.composed[i].view)
                if (const auto result = create(d, VK_IMAGE_USAGE_TRANSFER_SRC_BIT, state.composed[i]); result != VK_SUCCESS) {
                    destroy(d.device, state.composed[i]);
                    return disable("creating the interface pass", result);
                }
    // The upscaler has waited for the GPU to finish the frame that used this slot last.
    const VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    if (vkResetCommandPool(d.device, pass.pool, 0) != VK_SUCCESS || vkBeginCommandBuffer(pass.cmd, &begin) != VK_SUCCESS) return;
    if (profileLevel()) profileBegin(pass.cmd, begin);
    const bool bgra = swapFormat == VK_FORMAT_B8G8R8A8_UNORM;
    bool shows = true;
    if (xess) {
        split(pass.cmd, family, pass, made, ui);
        describe(pass.shot, made, camera);
    } else {
        for (size_t i = 0; i < times.size(); ++i) {
            const auto generated = generate(pass.cmd, times[i]);
            shows &= generated.view != VK_NULL_HANDLE;
            if (generated.view) compose(pass.cmd, generated, state.composed[i], ui, bgra);
        }
    }
    if (profileLevel()) profileEnd(pass.cmd);
    if (vkEndCommandBuffer(pass.cmd) != VK_SUCCESS) return;
    if (xess) {
        if (join(pass.still, family, pass.slot->color, pass, ui, bgra) != VK_SUCCESS) return;
        for (size_t i = 0; i < times.size(); ++i)
            if (join(pass.late[i], family, pass.slot->generated[i], pass, ui, bgra) != VK_SUCCESS) return;
    }
    pass.composite = composite;
    pass.images = shows ? unsigned(times.size()) : 0;
    std::ranges::copy(times, pass.times.begin());
    pass.frame.store(frame, std::memory_order_release);
}

VkResult present(const Device &d, VkQueue queue, uint32_t family, const VkPresentInfoKHR &info,
                 const VkSwapchainCreateInfoKHR &swap, uint64_t frame, uint32_t surfaceMinImages, Generating wanted) {
    StallTimer timer(Stall::Present);
    std::lock_guard lock(guard);
    auto &pass = passes[frame % passes.size()];
    const bool sent = frame && passSent.load(std::memory_order_acquire) == frame;
    const bool shows = sent && pass.images;
    // XeSS counts every frame, also those that go without its image.
    struct Turn {
        FrameGeneration *source;
        FrameGeneration::Slot *slot;
        uint32_t number;
        bool given{}; // XeSS has got it. Later the worker has.
        ~Turn() {
            if (source && slot) source->release(slot);
            if (source && number && !given) source->skip(number);
        }
    } turn{intelFrames(), pass.frame.load(std::memory_order_acquire) == frame ? std::exchange(pass.slot, nullptr) : nullptr, presentedNumber()};
    // From here on the next pass may write to our images: whatever this present shows is on the queue.
    struct Over {
        uint64_t frame;
        ~Over() { if (frame) frameOver.store(frame, std::memory_order_release); }
    } over{frame};
    auto fail = [&](const char *what, VkResult error) {
        disable(what, error);
        if (info.pResults) *info.pResults = error;
        return error;
    };
    auto rendered = info; // To present the game's own picture with.
    // XeSS learns that the scene is complete. Its images follow from the worker.
    const auto give = [&] {
        const auto *ready = &state.ready[info.pImageIndices[0]];
        const VkSemaphore signals[]{*ready, turn.source->inputs()};
        const uint64_t values[]{0, turn.slot->value};
        const VkTimelineSemaphoreSubmitInfo numbers{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, nullptr, 0, nullptr, 2, values};
        state.stages.resize(info.waitSemaphoreCount, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
        const VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO, &numbers, info.waitSemaphoreCount, info.pWaitSemaphores, state.stages.data(), 0, nullptr, 2, signals};
        const auto result = queueCall<submitPoint>(queue, &submit, VkFence{});
        if (result != VK_SUCCESS) return result;
        rendered.waitSemaphoreCount = 1;
        rendered.pWaitSemaphores = ready;
        pass.shot.number = turn.number;
        turn.source->enable(true);
        turn.source->submit(turn.slot, pass.shot);
        turn.given = true;
        return result;
    };
    const bool fits = !state.disabled && info.swapchainCount == 1 && canCopyGeneratedFrame(swap) && swap.imageExtent.width == state.size.width &&
                      swap.imageExtent.height == state.size.height && (!state.chain || state.chain == info.pSwapchains[0]);
    const bool xess = wanted == Generating::On && shows && fits && turn.source && turn.slot && turn.number;
    // Before waiting for the last frame. The game still waits for its images.
    if (xess && state.chain && worksAhead(turn.source))
        if (const auto result = give(); result != VK_SUCCESS) return fail("submitting the inputs of XeSS", result);
    VkResult previous = VK_SUCCESS;
    uint32_t held = 1;
    {
        std::unique_lock access(wsi);
        changed.wait(access, [] { return !pending.busy; });
        if (tail.failed == d.device) return VK_ERROR_DEVICE_LOST;
        if (pending.chain) {
            previous = pending.result;
            if (success(previous)) {
                countPair(pending);
            } else
                disable("presenting a pair", previous);
            pending = {};
        }
        if (info.swapchainCount == 1 && gameChain == info.pSwapchains[0] && gameHeld) held = gameHeld--;
    }
    auto ordinary = [&] {
        if (previous == VK_ERROR_DEVICE_LOST) return previous;
        VkResult result = presentAlone(queue, &rendered);
        if (success(result)) {
            ++state.real;
            if (previous != VK_SUCCESS) {
                if (info.pResults) *info.pResults = previous;
                return previous;
            }
        }
        return result;
    };
    if (wanted != Generating::On) {
        if (turn.source) turn.source->enable(false);
        enter(wanted == Generating::Off ? Status::Off : Status::Paused);
        return ordinary();
    }
    if (!shows) {
        drop(!frame ? "the game's own picture was shown" : sent ? "its history started again" : "no interface pass");
        return ordinary();
    }
    if (state.disabled || !fits) {
        drop("the swapchain does not fit");
        return ordinary();
    }
    // FIFO already queues the images for successive refreshes.
    const bool paced =
        swap.presentMode == VK_PRESENT_MODE_IMMEDIATE_KHR || swap.presentMode == VK_PRESENT_MODE_MAILBOX_KHR;
    if (!state.chain) {
        VkResult result = prepareCopies(d, info.pSwapchains[0], family, paced);
        if (result != VK_SUCCESS) {
            disable("preparing swapchain copies", result);
            return ordinary();
        }
    }
    for (unsigned i = 1; i < mostGenerated; ++i)
        if (state.composed[i].view && state.copies[i].empty())
            if (const auto result = recordCopies(d, i); result != VK_SUCCESS) {
                disable("preparing swapchain copies", result);
                return ordinary();
            }
    if (xess && !turn.given)
        if (const auto result = give(); result != VK_SUCCESS) return fail("submitting the inputs of XeSS", result);
    const auto maxAcquired = surfaceMinImages && state.images.size() >= surfaceMinImages
                                 ? uint32_t(state.images.size()) - surfaceMinImages + 1
                                 : 0u;
    if (held >= maxAcquired) {
        drop("the game holds too many images");
        return ordinary();
    }
    auto &slot = state.slots[state.slot];
    // Paced pairs already waited for this copy before showing the midpoint,
    // either inline or on the worker joined above. FIFO queues it without a host wait.
    VkResult result;
    if (!paced) {
        result = waitPoint(slot.copied);
        if (result != VK_SUCCESS) return fail("retiring copy slot", result);
    }
    // Reserve the other images first. No spare means the original frame and all its waits are untouched,
    // and with fewer than there are generated ones the display gets a part of those. The second one and
    // further ones leave the game an image, or it could not go on before the first flip.
    const auto spare = std::max(maxAcquired - held, 2u) - 1;
    uint32_t images = 0;
    std::array<uint32_t, mostGenerated> extra{};
    constexpr uint64_t acquireTimeoutNs = 20'000'000; // One 50 Hz refresh, never an unbounded extra acquire.
    VkResult acquire = VK_SUCCESS;
    while (images < std::min(pass.images, spare)) {
        const auto one = vkAcquireNextImageKHR(d.device, state.chain, acquireTimeoutNs, slot.acquired[images], VK_NULL_HANDLE, &extra[images]);
        if (one != VK_SUCCESS && (success(one) || !images)) acquire = one;
        if (!success(one)) break;
        ++images;
    }
    if (acquire == VK_NOT_READY || acquire == VK_TIMEOUT) {
        drop("the display had no free image");
        return ordinary();
    }
    if (images && images < pass.images) miss("the display had no free image", pass.images - images);
    if (!success(acquire)) {
        if (acquire != VK_ERROR_DEVICE_LOST) {
            result = ordinary();
            if (!success(result)) return fail("presenting original", result);
        }
        return fail("acquiring generated image", acquire);
    }
    // The game waits are consumed once. Each present waits on its own image's semaphore, which
    // cannot be signalled again until that image has been reacquired and its acquire wait executed.
    const uint32_t count = info.waitSemaphoreCount;
    state.waits.assign(info.pWaitSemaphores, info.pWaitSemaphores + count);
    state.waits.insert(state.waits.end(), slot.acquired.begin(), slot.acquired.begin() + images);
    state.stages.resize(count + images, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    auto *const source = turn.given ? std::exchange(turn.source, nullptr) : nullptr;
    std::array<VkSemaphore, mostGenerated + 1> signals{state.ready[info.pImageIndices[0]]};
    std::array<VkSemaphore, mostGenerated> middle{};
    std::array<VkCommandBuffer, mostGenerated> copies{};
    for (uint32_t i = 0; i < images; ++i) {
        signals[i + 1] = middle[i] = state.ready[extra[i]];
        if (!source) copies[i] = state.copies[imageForFlip(i, images, {pass.times.data(), pass.images})][extra[i]];
    }
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.waitSemaphoreCount = count + images;
    submit.pWaitSemaphores = state.waits.data();
    submit.pWaitDstStageMask = state.stages.data();
    submit.commandBufferCount = images;
    submit.pCommandBuffers = copies.data();
    submit.signalSemaphoreCount = images + 1;
    submit.pSignalSemaphores = signals.data();
    if (!source) {
        result = queueCall<submitPoint>(queue, &submit, VkFence{});
        if (result != VK_SUCCESS) return fail("submitting generated copy", result);
    }
    Pending pair{.device = d.device, .queue = queue, .chain = state.chain, .middle = middle, .acquired = slot.acquired,
                 .ready = signals[0], .extra = extra, .images = images, .index = info.pImageIndices[0],
                 .gameLimit = maxAcquired - images - 1, .paced = paced, .source = source, .slot = turn.slot, .late = pass.late,
                 .still = pass.still, .made = source ? 0 : images, .busy = true};
    // When its first flip is due.
    if (source) pair.deadline = state.cadence.real == Clock::time_point{} ? Clock::now() : state.cadence.real + state.cadence.spacing;
    slot.copied = lastPoint();
    state.slot = (state.slot + 1) % state.slots.size();

    enter(Status::On);
    // Only copy owned handles to the worker. Extension chains and pResults
    // must be used synchronously and never outlive the application call.
    if ((paced || source) && !info.pNext && !info.pResults && !state.synchronous) {
        if (!worker.joinable()) {
            try {
                worker = std::jthread(presentImages);
            } catch (const std::system_error &error) {
                std::fprintf(stderr, "[sotr] synchronous FG: %s\n", error.what());
                state.synchronous = true;
            }
        }
        if (worker.joinable()) {
            std::lock_guard access(wsi);
            if (!source) pair.copied = slot.copied;
            pending = pair;
            ++state.deferred;
            changed.notify_all();
            return acquire == VK_SUBOPTIMAL_KHR ? acquire : previous;
        }
    }
    if (source) {
        result = fetch(pair);
        if (result != VK_SUCCESS) return fail("fetching the images of XeSS", result);
        slot.copied = pair.copied;
    }
    if (paced) {
        result = waitPoint(slot.copied);
        if (result != VK_SUCCESS) return fail("waiting for generated copy", result);
        waitUntil(schedulePair(state.cadence, images, false));
    }
    const auto show = [&](const VkPresentInfoKHR &image, Clock::time_point &shown) {
        std::lock_guard access(queueAccess);
        return paced ? timedPresent(queue, image, shown) : vkQueuePresentKHR(queue, &image);
    };
    VkResult first = VK_SUCCESS;
    auto shown = state.cadence.real;
    for (uint32_t i = 0; i < images; ++i) {
        VkPresentInfoKHR generated{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        generated.waitSemaphoreCount = 1;
        generated.pWaitSemaphores = &middle[i];
        generated.swapchainCount = 1;
        generated.pSwapchains = info.pSwapchains;
        generated.pImageIndices = &extra[i];
        const auto before = shown;
        const VkResult one = show(generated, shown);
        if (one == VK_ERROR_DEVICE_LOST) return fail("presenting generated image", one);
        if (paced && success(one)) waitUntil(state.cadence.nextDeadline(shown, before));
        if (first == VK_SUCCESS || !success(one)) first = one;
    }
    {
        auto real = info;
        real.waitSemaphoreCount = 1;
        real.pWaitSemaphores = &pair.ready;
        result = show(real, state.cadence.real);
        if (!success(result)) return fail("presenting original", result);
    }
    if (!success(first)) return fail("presenting generated image", first);
    countPair(pair);
    if (previous == VK_SUBOPTIMAL_KHR || acquire == VK_SUBOPTIMAL_KHR || first == VK_SUBOPTIMAL_KHR)
        result = VK_SUBOPTIMAL_KHR;
    if (info.pResults) *info.pResults = result;
    return result;
}

namespace {
// The caller holds guard.
void releaseCopies() {
    drainPresentation();
    {
        std::lock_guard access(wsi);
        if (pending.chain && success(pending.result)) countPair(pending);
        pending = {};
    }
    if (VkDevice d = state.device) {
        vkDestroyCommandPool(d, state.pool, nullptr);
        if (state.timing.queries) vkDestroyQueryPool(d, state.timing.queries, nullptr);
        for (auto s : state.ready)
            vkDestroySemaphore(d, s, nullptr);
        for (const auto &slot : state.slots)
            for (auto s : slot.acquired) vkDestroySemaphore(d, s, nullptr);
    }
    state.pool = {};
    state.timing = {};
    for (auto &copies : state.copies) copies.clear();
    state.images.clear();
    state.ready.clear();
    state.slots = {};
    state.slot = 0;
    state.chain = {};
    state.cadence = {};
    holdFrames({});
    state.disabled = false;
}
} // namespace

void releaseSwapchainCopies() {
    std::lock_guard lock(guard);
    releaseCopies();
}

void forgetGeneration() {
    std::lock_guard lock(guard);
    drainPresentation();
    beside = 0;
    if (!state.device) return;
    for (auto &pass : passes) {
        pass.slot = {};
        pass.images = 0;
        destroy(state.device, pass.interface);
    }
    state.halfway.destroy(state.device);
    for (unsigned i = 1; i < mostGenerated; ++i) {
        auto &copies = state.copies[i];
        if (!copies.empty()) vkFreeCommandBuffers(state.device, state.pool, uint32_t(copies.size()), copies.data());
        copies.clear();
        destroy(state.device, state.composed[i]);
    }
}

void destroyPresentation() {
    forgetGeneration();
    std::lock_guard lock(guard);
    releaseCopies();
    worker = {};
    if (state.generated) report();
    for (auto &pass : passes) {
        if (pass.pool) vkDestroyCommandPool(state.device, pass.pool, nullptr);
        pass.pool = {};
        pass.cmd = pass.composite = pass.still = {};
        pass.late = {};
        pass.frame.store(0, std::memory_order_relaxed);
    }
    frameOver.store(passSent.load());
    destroyComposite();
    state = {};
}
} // namespace sotr
