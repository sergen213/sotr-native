#include "profile.hpp"
#include "menu.hpp"

#include <algorithm>
#include <array>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <filesystem>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace sotr {
std::atomic<unsigned> profiling{}, abVariant{};
namespace {
using Clock = std::chrono::steady_clock;
constexpr uint32_t maxMarks = 1024, maxStatistics = 128, maxPending = 12;
constexpr unsigned settleFrames = 6; // Recorded or in flight while the variant changed.
constexpr const char* counterNames[] = {
    "command_buffers", "submits", "render_passes", "draws", "indirect_draws", "instances", "triangles", "dispatches",
    "barriers", "image_barriers", "transfers", "transfer_bytes", "pipeline_binds", "descriptor_binds", "descriptor_updates",
    "captured_draws", "skipped_draws", "blas_builds", "blas_triangles", "tlas_instances"};
constexpr const char* stallNames[] = {"submit", "present", "fence", "acquire", "idle", "casters"};
constexpr const char* statisticNames[] = {"input_primitives", "vertex_invocations", "clip_input", "clip_output", "fragment_invocations"};
constexpr VkQueryPipelineStatisticFlags statistics =
    VK_QUERY_PIPELINE_STATISTIC_INPUT_ASSEMBLY_PRIMITIVES_BIT | VK_QUERY_PIPELINE_STATISTIC_VERTEX_SHADER_INVOCATIONS_BIT |
    VK_QUERY_PIPELINE_STATISTIC_CLIPPING_INVOCATIONS_BIT | VK_QUERY_PIPELINE_STATISTIC_CLIPPING_PRIMITIVES_BIT |
    VK_QUERY_PIPELINE_STATISTIC_FRAGMENT_SHADER_INVOCATIONS_BIT;
static_assert(std::size(counterNames) == size_t(Counter::Count) && std::size(stallNames) == size_t(Stall::Count));
using Counters = std::array<uint64_t, size_t(Counter::Count)>;

struct Pipeline { uint64_t shader; bool strip; };
struct Mark {
    uint32_t pass, draws;
    uint64_t triangles, instances;
    int32_t statistic;
};
// Belongs to one recording thread until submission, then to the frame that holds it.
// Never freed: recording threads keep a pointer and compare its command buffer.
struct Recording {
    std::atomic<VkCommandBuffer> cb{};
    VkQueryPool times{}, counts{};
    std::vector<Mark> marks;
    struct State {
        uint32_t statistics{};
        Counters counters{};
        Clock::time_point begin;
        double recordMs{};
        // Current render pass.
        VkFramebuffer target{};
        Pipeline graphics{}, compute{};
        uint64_t passShader{}, triangles{}, instances{};
        uint32_t draws{};
        int32_t statistic = -1;
    } state;
};
struct Frame {
    std::vector<std::unique_ptr<Recording>> recordings;
    std::vector<uint32_t> submits; // First recording of each submission.
    VkFence fence{};
    Clock::time_point presented;
    ProfileFrame info{};
    unsigned variant{};
    Counters counters{};
    std::array<double, size_t(Stall::Count)> stalls{};
    double recordMs{};
};
struct Pass {
    std::string name;
    double ms{}, worst{};
    uint64_t count{}, draws{}, triangles{}, instances{};
    std::array<uint64_t, std::size(statisticNames)> statistics{};
};
struct FrameRow { double cpuMs, gpuMs; bool generated; };

std::mutex mutex;
std::unordered_map<VkFramebuffer, std::string> framebuffers;
std::unordered_map<VkPipeline, Pipeline> pipelines;
std::unordered_map<VkCommandBuffer, std::unique_ptr<Recording>> recordings;
std::vector<std::unique_ptr<Recording>> spare;
std::vector<Pass> passes;
std::unordered_map<std::string, uint32_t> passIds;
std::atomic<uint64_t> stallNs[size_t(Stall::Count)]{}, loose[size_t(Counter::Count)]{};

struct Output {
    VkDevice device{};
    VkPhysicalDevice physical{};
    double tickMs{};
    uint64_t tickMask{};
    bool budget{}, failed{};
    std::FILE *frames{}, *segments{};
    Frame current;
    std::deque<Frame> pending;
    std::vector<VkFence> fences;
    std::vector<FrameRow> rows;
    Counters totals{};
    std::array<double, size_t(Stall::Count)> stalls{};
    double recordMs{};
    Clock::time_point start{}, segment{}, lastPresent{};
    uint64_t lastTick{}, frame{}, dropped{};
    unsigned variant{}, settle{}, sinceFlip{};
} out;

std::string hex(uint64_t value) {
    char text[17];
    std::snprintf(text, sizeof(text), "%016" PRIx64, value);
    return text;
}
uint32_t passId(std::string name) {
    std::lock_guard lock(mutex);
    auto [it, added] = passIds.try_emplace(std::move(name), uint32_t(passes.size()));
    if (added) passes.push_back({it->first});
    return it->second;
}
Pipeline pipelineFor(VkPipeline pipeline) {
    std::lock_guard lock(mutex);
    const auto it = pipelines.find(pipeline);
    return it == pipelines.end() ? Pipeline{} : it->second;
}
Recording* recordingFor(VkCommandBuffer cb) {
    thread_local VkCommandBuffer last{};
    thread_local Recording* found{};
    // A command buffer is recorded by one thread at a time, but can move between them.
    if (last == cb && found && found->cb.load(std::memory_order_relaxed) == cb) return found;
    std::lock_guard lock(mutex);
    const auto it = recordings.find(cb);
    last = cb;
    return found = it == recordings.end() ? nullptr : it->second.get();
}
void mark(Recording& r, const Mark& m) {
    if (r.marks.size() == maxMarks) return;
    vkCmdWriteTimestamp(r.cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, r.times, uint32_t(r.marks.size()));
    r.marks.push_back(m);
}
void mark(Recording& r, uint32_t pass) { mark(r, Mark{pass, 0, 0, 0, -1}); }
void add(Recording& r, Counter counter, uint64_t n = 1) { r.state.counters[size_t(counter)] += n; }

void retirePools(std::unique_ptr<Recording>& r) {
    vkDestroyQueryPool(out.device, std::exchange(r->times, {}), nullptr);
    vkDestroyQueryPool(out.device, std::exchange(r->counts, {}), nullptr);
}
bool open(const Device& gpu) {
    if (out.frames) return true;
    if (out.failed) return false;
    out.failed = true;
    std::filesystem::path dir;
    if (auto* p = std::getenv("SOTR_PROFILE_DIR"); p && *p == '/') dir = p;
    else if (auto* s = std::getenv("XDG_STATE_HOME"); s && *s == '/') dir = std::filesystem::path(s) / "sotr-native";
    else if (auto* h = std::getenv("HOME"); h && *h == '/') dir = std::filesystem::path(h) / ".local/state/sotr-native";
    else return false;
    std::error_code error;
    std::filesystem::create_directories(dir, error);
    char stamp[32];
    const auto now = std::time(nullptr);
    std::tm local{};
    localtime_r(&now, &local);
    std::strftime(stamp, sizeof(stamp), "profile-%Y%m%d-%H%M%S", &local);
    out.frames = std::fopen((dir / (std::string(stamp) + ".csv")).c_str(), "w");
    out.segments = std::fopen((dir / (std::string(stamp) + ".jsonl")).c_str(), "w");
    if (!out.frames || !out.segments) {
        std::perror("[SOTR] Diagnostics output");
        return false;
    }
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(gpu.physical, &props);
    uint32_t count{};
    vkGetPhysicalDeviceQueueFamilyProperties(gpu.physical, &count, nullptr);
    std::vector<VkQueueFamilyProperties> families(count);
    vkGetPhysicalDeviceQueueFamilyProperties(gpu.physical, &count, families.data());
    uint32_t bits = 0;
    for (const auto& family : families)
        if (family.queueFlags & VK_QUEUE_GRAPHICS_BIT) { bits = family.timestampValidBits; break; }
    if (!bits || !props.limits.timestampComputeAndGraphics) {
        std::fprintf(stderr, "[SOTR] Diagnostics need GPU timestamps, which this device does not have\n");
        return false;
    }
    out.tickMask = bits >= 64 ? ~0ull : (1ull << bits) - 1;
    out.tickMs = props.limits.timestampPeriod * 1e-6;
    vkEnumerateDeviceExtensionProperties(gpu.physical, nullptr, &count, nullptr);
    std::vector<VkExtensionProperties> extensions(count);
    vkEnumerateDeviceExtensionProperties(gpu.physical, nullptr, &count, extensions.data());
    for (const auto& e : extensions) out.budget |= std::string_view(e.extensionName) == VK_EXT_MEMORY_BUDGET_EXTENSION_NAME;
    out.device = gpu.device;
    out.physical = gpu.physical;
    out.failed = false;
    std::fprintf(out.frames, "seconds,frame,variant,cpu_ms,gpu_ms,generated,record_ms");
    for (auto* name : stallNames) std::fprintf(out.frames, ",stall_%s_ms", name);
    for (auto* name : counterNames) std::fprintf(out.frames, ",%s", name);
    std::fprintf(out.frames, "\n");
    std::fprintf(stderr, "[SOTR] Diagnostics: writing %s/%s.{csv,jsonl}\n", dir.c_str(), stamp);
    return true;
}

double percentile(const std::vector<double>& sorted, double q) {
    return sorted.empty() ? 0 : sorted[std::min(sorted.size() - 1, size_t(q * sorted.size()))];
}
// Mean FPS over the slowest share of frames.
double low(const std::vector<double>& sorted, double share) {
    const auto n = std::max<size_t>(1, size_t(share * sorted.size()));
    double sum = 0;
    for (size_t i = 0; i < n && i < sorted.size(); ++i) sum += sorted[sorted.size() - 1 - i];
    return sum > 0 ? 1000.0 * n / sum : 0;
}
void beginSegment(Clock::time_point now) {
    out.rows.clear();
    out.totals = {};
    out.stalls = {};
    out.recordMs = 0;
    out.segment = now;
}
void writeSegment(Clock::time_point now, const ProfileFrame& info) {
    auto* f = out.segments;
    const auto frames = out.rows.size();
    if (!frames) return;
    const auto seconds = [](Clock::time_point t) { return std::chrono::duration<double>(t - out.start).count(); };
    std::vector<double> cpu;
    double gpu = 0, total = 0;
    unsigned generated = 0;
    for (const auto& row : out.rows) {
        cpu.push_back(row.cpuMs);
        total += row.cpuMs;
        gpu += row.gpuMs;
        generated += row.generated;
    }
    std::ranges::sort(cpu);
    const auto scale = savedScale();
    // The monotonic second at t = 0 lines these times up with other logs of the same session.
    std::fprintf(f, "{\"epoch\":%.6f,", std::chrono::duration<double>(out.start.time_since_epoch()).count());
    std::fprintf(f, "\"variant\":%u,\"t0\":%.3f,\"t1\":%.3f,\"frames\":%zu,\"dropped\":%" PRIu64 ",\"render\":[%u,%u],\"output\":[%u,%u],",
                 out.variant, seconds(out.segment), seconds(now), frames, out.dropped, info.render.width, info.render.height,
                 info.output.width, info.output.height);
    std::fprintf(f, "\"settings\":{\"fsr\":%u,\"generation\":%d,\"shadow_quality\":%u,\"adaptive_rays\":%d,\"cortao\":%d,\"anti_lag\":%d,\"quality\":%u},",
                 upscaler(), selected(Generation), shadowQuality(), selected(AdaptiveRays), selected(Cortao), selected(AntiLag), scale.quality);
    std::fprintf(f, "\"fps\":{\"rendered\":%.2f,\"generated\":%.2f},", 1000 * frames / total, 1000 * generated / total);
    std::fprintf(f, "\"frame_ms\":{\"mean\":%.3f,\"median\":%.3f,\"p95\":%.3f,\"p99\":%.3f,\"max\":%.3f,\"low1_fps\":%.2f,\"low01_fps\":%.2f},",
                 total / frames, percentile(cpu, .5), percentile(cpu, .95), percentile(cpu, .99), cpu.back(), low(cpu, .01), low(cpu, .001));
    std::fprintf(f, "\"gpu_ms\":%.3f,\"record_ms\":%.3f,\"stall_ms\":{", gpu / frames, out.recordMs / frames);
    for (size_t i = 0; i < std::size(stallNames); ++i)
        std::fprintf(f, "%s\"%s\":%.3f", i ? "," : "", stallNames[i], out.stalls[i] / frames);
    std::fprintf(f, "},\"per_frame\":{");
    for (size_t i = 0; i < std::size(counterNames); ++i)
        std::fprintf(f, "%s\"%s\":%.1f", i ? "," : "", counterNames[i], double(out.totals[i]) / frames);
    std::fprintf(f, "},\"memory_mb\":[");
    if (out.budget) {
        VkPhysicalDeviceMemoryBudgetPropertiesEXT budget{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
        VkPhysicalDeviceMemoryProperties2 memory{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2, &budget};
        vkGetPhysicalDeviceMemoryProperties2(out.physical, &memory);
        for (uint32_t i = 0; i < memory.memoryProperties.memoryHeapCount; ++i)
            std::fprintf(f, "%s{\"used\":%" PRIu64 ",\"budget\":%" PRIu64 ",\"device_local\":%s}", i ? "," : "",
                         uint64_t(budget.heapUsage[i] >> 20), uint64_t(budget.heapBudget[i] >> 20),
                         memory.memoryProperties.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT ? "true" : "false");
    }
    std::fprintf(f, "],\"passes\":[");
    std::lock_guard lock(mutex);
    bool first = true;
    for (auto& p : passes) {
        if (!p.count) continue;
        std::fprintf(f, "%s{\"name\":\"%s\",\"ms\":%.4f,\"worst_ms\":%.3f,\"per_frame\":%.2f", first ? "" : ",", p.name.c_str(),
                     p.ms / frames, p.worst, double(p.count) / frames);
        if (p.draws)
            std::fprintf(f, ",\"draws\":%.1f,\"triangles\":%.0f,\"instances\":%.0f", double(p.draws) / frames,
                         double(p.triangles) / frames, double(p.instances) / frames);
        if (p.statistics[0] || p.statistics[1])
            for (size_t i = 0; i < std::size(statisticNames); ++i)
                std::fprintf(f, ",\"%s\":%.0f", statisticNames[i], double(p.statistics[i]) / frames);
        std::fprintf(f, "}");
        first = false;
        p = {std::move(p.name)};
    }
    std::fprintf(f, "]}\n");
    std::fflush(f);
    beginSegment(now);
}

// The frame's fence has signalled, so every query in it is final.
void resolve(Frame& frame) {
    static const uint32_t sameSubmit = passId("gap: next command buffer"), newSubmit = passId("gap: new submit");
    if (frame.variant != out.variant) {
        writeSegment(out.lastPresent, frame.info);
        out.variant = frame.variant;
        out.settle = settleFrames;
    }
    std::vector<uint64_t> ticks(maxMarks), counts;
    const auto frameStart = out.lastTick;
    size_t submit = 0;
    {
        std::lock_guard lock(mutex);
        for (size_t i = 0; i < frame.recordings.size(); ++i) {
            auto& r = *frame.recordings[i];
            const bool starts = submit < frame.submits.size() && frame.submits[submit] == i;
            submit += starts;
            const auto n = uint32_t(r.marks.size());
            if (!n || vkGetQueryPoolResults(out.device, r.times, 0, n, n * 8, ticks.data(), 8, VK_QUERY_RESULT_64_BIT) != VK_SUCCESS) continue;
            if (const auto used = r.state.statistics) {
                counts.assign(size_t(used) * std::size(statisticNames), 0);
                if (vkGetQueryPoolResults(out.device, r.counts, 0, used, counts.size() * 8, counts.data(),
                                          8 * std::size(statisticNames), VK_QUERY_RESULT_64_BIT) != VK_SUCCESS) counts.clear();
            }
            for (uint32_t m = 0; m < n; ++m) {
                const auto& mark = r.marks[m];
                auto& pass = passes[m ? mark.pass : starts ? newSubmit : sameSubmit];
                const auto delta = (ticks[m] - out.lastTick) & out.tickMask;
                // Passes overlap on the GPU. Each interval goes to the pass that finished it.
                const double ms = out.lastTick && delta < out.tickMask / 2 ? delta * out.tickMs : 0;
                if (ms > 0 || !out.lastTick) out.lastTick = ticks[m];
                pass.ms += ms;
                pass.worst = std::max(pass.worst, ms);
                ++pass.count;
                pass.draws += mark.draws;
                pass.triangles += mark.triangles;
                pass.instances += mark.instances;
                if (mark.statistic >= 0 && !counts.empty())
                    for (size_t s = 0; s < std::size(statisticNames); ++s)
                        pass.statistics[s] += counts[mark.statistic * std::size(statisticNames) + s];
            }
            for (size_t c = 0; c < frame.counters.size(); ++c) frame.counters[c] += r.state.counters[c];
            frame.recordMs += r.state.recordMs;
        }
        for (auto& r : frame.recordings) spare.push_back(std::move(r));
    }
    frame.counters[size_t(Counter::Submits)] = frame.submits.size();
    const double cpuMs = std::chrono::duration<double, std::milli>(frame.presented - out.lastPresent).count();
    const double gpuMs = frameStart ? ((out.lastTick - frameStart) & out.tickMask) * out.tickMs : 0;
    const bool counted = out.lastPresent != Clock::time_point{};
    out.lastPresent = frame.presented;
    if (!counted) return;
    out.rows.push_back({cpuMs, gpuMs, frame.info.generated});
    out.recordMs += frame.recordMs;
    std::fprintf(out.frames, "%.4f,%" PRIu64 ",%u,%.3f,%.3f,%d,%.3f", std::chrono::duration<double>(frame.presented - out.start).count(),
                 ++out.frame, frame.variant, cpuMs, gpuMs, frame.info.generated, frame.recordMs);
    for (size_t i = 0; i < frame.stalls.size(); ++i) {
        out.stalls[i] += frame.stalls[i];
        std::fprintf(out.frames, ",%.3f", frame.stalls[i]);
    }
    for (size_t i = 0; i < frame.counters.size(); ++i) {
        out.totals[i] += frame.counters[i];
        std::fprintf(out.frames, ",%" PRIu64, frame.counters[i]);
    }
    std::fputc('\n', out.frames);
    if (out.settle) {
        if (--out.settle) return;
        std::lock_guard lock(mutex);
        for (auto& p : passes) p = {std::move(p.name)};
        beginSegment(frame.presented);
    } else if (frame.presented - out.segment >= std::chrono::seconds(2)) writeSegment(frame.presented, frame.info);
}
void retire(bool all) {
    while (!out.pending.empty()) {
        auto& frame = out.pending.front();
        if (all) vkWaitForFences(out.device, 1, &frame.fence, VK_TRUE, UINT64_MAX);
        else if (vkGetFenceStatus(out.device, frame.fence) != VK_SUCCESS) return;
        resolve(frame);
        vkResetFences(out.device, 1, &frame.fence);
        out.fences.push_back(frame.fence);
        out.pending.pop_front();
    }
}
} // namespace

void profileFramebuffer(VkFramebuffer framebuffer, const Image* attachments, uint32_t count, uint32_t layer) {
    std::string name;
    for (uint32_t i = 0; i < count; ++i) {
        if (i) name += '+';
        name += 'f' + std::to_string(attachments[i].format);
    }
    if (count) name += ' ' + std::to_string(attachments[0].size.width) + 'x' + std::to_string(attachments[0].size.height);
    if (layer) name += " layer " + std::to_string(layer);
    std::lock_guard lock(mutex);
    framebuffers[framebuffer] = std::move(name);
}
void profilePipeline(VkPipeline pipeline, uint64_t shader, bool strip) {
    std::lock_guard lock(mutex);
    pipelines[pipeline] = {shader, strip};
}
void forgetProfileFramebuffer(VkFramebuffer framebuffer) {
    std::lock_guard lock(mutex);
    framebuffers.erase(framebuffer);
}
void forgetProfilePipeline(VkPipeline pipeline) {
    std::lock_guard lock(mutex);
    pipelines.erase(pipeline);
}

void profileBegin(VkCommandBuffer cb, const VkCommandBufferBeginInfo& info) {
    // Queries cannot be reset inside an inherited render pass.
    if (!out.device || (info.flags & VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT)) return;
    static const uint32_t start = passId("start");
    std::unique_ptr<Recording> r;
    {
        std::lock_guard lock(mutex);
        if (auto it = recordings.find(cb); it != recordings.end()) {
            r = std::move(it->second); // Recorded again without a submission.
            recordings.erase(it);
        } else if (!spare.empty()) {
            r = std::move(spare.back());
            spare.pop_back();
        }
    }
    if (!r) r = std::make_unique<Recording>();
    auto pool = [&](VkQueryPool& queries, VkQueryType type, uint32_t count, VkQueryPipelineStatisticFlags flags) {
        const VkQueryPoolCreateInfo info{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, nullptr, 0, type, count, flags};
        if (!queries && vkCreateQueryPool(out.device, &info, nullptr, &queries) != VK_SUCCESS) queries = {};
        return queries != VK_NULL_HANDLE;
    };
    if (!pool(r->times, VK_QUERY_TYPE_TIMESTAMP, maxMarks, 0)) return;
    if (profileLevel() >= 3) pool(r->counts, VK_QUERY_TYPE_PIPELINE_STATISTICS, maxStatistics, statistics);
    r->marks.clear();
    r->state = {};
    r->state.begin = Clock::now();
    r->cb = cb;
    vkCmdResetQueryPool(cb, r->times, 0, maxMarks);
    if (r->counts) vkCmdResetQueryPool(cb, r->counts, 0, maxStatistics);
    mark(*r, start);
    add(*r, Counter::CommandBuffers);
    std::lock_guard lock(mutex);
    recordings[cb] = std::move(r);
}
void profileEnd(VkCommandBuffer cb) {
    if (auto* r = recordingFor(cb))
        r->state.recordMs = std::chrono::duration<double, std::milli>(Clock::now() - r->state.begin).count();
}
void profileRenderBegin(VkCommandBuffer cb, VkFramebuffer framebuffer) {
    auto* r = recordingFor(cb);
    if (!r) return;
    auto& s = r->state;
    s.target = framebuffer;
    s.passShader = s.triangles = s.instances = s.draws = 0;
    s.statistic = -1;
    add(*r, Counter::RenderPasses);
    if (profileLevel() >= 3 && r->counts && s.statistics < maxStatistics) {
        s.statistic = int32_t(s.statistics++);
        vkCmdBeginQuery(cb, r->counts, s.statistic, 0);
    }
}
void profileRenderEnd(VkCommandBuffer cb) {
    auto* r = recordingFor(cb);
    if (!r || !r->state.target) return;
    auto& s = r->state;
    if (s.statistic >= 0) vkCmdEndQuery(cb, r->counts, s.statistic);
    std::string name;
    {
        std::lock_guard lock(mutex);
        const auto it = framebuffers.find(s.target);
        name = "render " + (it == framebuffers.end() ? std::string("unknown") : it->second);
    }
    // A full-screen effect is known by its shader, a geometry pass by its attachments.
    if (!s.draws) name += " (empty)";
    else if (s.draws <= 2) name += " ps " + hex(s.passShader);
    mark(*r, {passId(std::move(name)), s.draws, s.triangles, s.instances, s.statistic});
    s.target = {};
}
void profileBind(VkCommandBuffer cb, VkPipelineBindPoint point, VkPipeline pipeline) {
    auto* r = recordingFor(cb);
    if (!r) return;
    add(*r, Counter::PipelineBinds);
    if (point == VK_PIPELINE_BIND_POINT_GRAPHICS) r->state.graphics = pipelineFor(pipeline);
    else if (point == VK_PIPELINE_BIND_POINT_COMPUTE) r->state.compute = pipelineFor(pipeline);
}
void profileDraw(VkCommandBuffer cb, uint32_t vertices, uint32_t instances) {
    auto* r = recordingFor(cb);
    if (!r) return;
    auto& s = r->state;
    const uint64_t triangles = uint64_t(s.graphics.strip ? vertices - std::min(vertices, 2u) : vertices / 3) * instances;
    ++s.draws;
    s.triangles += triangles;
    s.instances += instances;
    s.passShader = s.graphics.shader;
    add(*r, Counter::Draws);
    add(*r, Counter::Triangles, triangles);
    add(*r, Counter::Instances, instances);
}
void profileIndirectDraw(VkCommandBuffer cb) {
    auto* r = recordingFor(cb);
    if (!r) return;
    ++r->state.draws;
    r->state.passShader = r->state.graphics.shader;
    add(*r, Counter::IndirectDraws);
}
void profileDispatch(VkCommandBuffer cb, uint32_t x, uint32_t y, uint32_t z) {
    auto* r = recordingFor(cb);
    if (!r) return;
    add(*r, Counter::Dispatches);
    char size[48];
    std::snprintf(size, sizeof(size), " %ux%ux%u", x, y, z);
    mark(*r, passId("compute " + hex(r->state.compute.shader) + (x ? size : " indirect")));
}
void profileTransfer(VkCommandBuffer cb, const char* name, uint64_t bytes) {
    auto* r = recordingFor(cb);
    if (!r) return;
    add(*r, Counter::Transfers);
    add(*r, Counter::TransferBytes, bytes);
    if (!r->state.target) mark(*r, passId(name));
}
void profileBarrier(VkCommandBuffer cb, uint32_t images, const VkImageMemoryBarrier* list) {
    auto* r = recordingFor(cb);
    if (!r) return;
    add(*r, Counter::Barriers);
    add(*r, Counter::ImageBarriers, images);
    if (profileLevel() < 2 || r->state.target) return;
    std::string name = "barrier";
    for (uint32_t i = 0; i < std::min(images, 3u); ++i)
        name += (i ? ", " : " ") + std::to_string(list[i].oldLayout) + ">" + std::to_string(list[i].newLayout);
    if (images > 3) name += " and more";
    mark(*r, passId(std::move(name)));
}
void profileEffect(VkCommandBuffer cb, const char* name) {
    if (auto* r = recordingFor(cb)) mark(*r, passId(name));
}
void profileCount(VkCommandBuffer cb, Counter counter, uint64_t n) {
    if (auto* r = recordingFor(cb)) add(*r, counter, n);
}
void profileCount(Counter counter, uint64_t n) { loose[size_t(counter)].fetch_add(n, std::memory_order_relaxed); }
void profileSubmit(uint32_t count, const VkSubmitInfo* submits) {
    std::lock_guard lock(mutex);
    for (uint32_t i = 0; i < count; ++i) {
        const auto first = out.current.recordings.size();
        for (uint32_t j = 0; j < submits[i].commandBufferCount; ++j) {
            const auto it = recordings.find(submits[i].pCommandBuffers[j]);
            if (it == recordings.end()) continue;
            it->second->cb = VK_NULL_HANDLE; // Invalidates the recording thread's cached pointer.
            out.current.recordings.push_back(std::move(it->second));
            recordings.erase(it);
        }
        if (out.current.recordings.size() > first) out.current.submits.push_back(uint32_t(first));
    }
}
void addStall(Stall kind, Clock::duration time) {
    stallNs[size_t(kind)].fetch_add(uint64_t(std::chrono::nanoseconds(time).count()), std::memory_order_relaxed);
}

void profileFrame(const Device& gpu, VkQueue queue, const ProfileFrame& info) {
    const auto now = Clock::now();
    if (out.start == Clock::time_point{}) out.start = out.segment = now;
    static const unsigned forced = [] {
        const char* value = std::getenv("SOTR_PROFILE");
        return value && *value >= '0' && *value <= '3' && !value[1] ? unsigned(*value - '0') : 0u;
    }();
    const unsigned level = forced ? forced : selected(Diagnostics) ? 1u : 0u;
    const unsigned active = profileLevel();
    if (active) {
        Frame frame;
        {
            std::lock_guard lock(mutex);
            frame = std::move(out.current);
            out.current = {};
        }
        frame.presented = now;
        frame.info = info;
        frame.variant = abVariant.load(std::memory_order_relaxed);
        static const unsigned period = [] {
            const char* value = std::getenv("SOTR_AB");
            return value ? unsigned(std::strtoul(value, nullptr, 10)) : 0u;
        }();
        if (period && ++out.sinceFlip >= period) {
            out.sinceFlip = 0;
            abVariant.fetch_xor(1, std::memory_order_relaxed);
        }
        for (size_t i = 0; i < frame.stalls.size(); ++i) frame.stalls[i] = stallNs[i].exchange(0) * 1e-6;
        for (size_t i = 0; i < frame.counters.size(); ++i) frame.counters[i] = loose[i].exchange(0);
        if (!out.fences.empty()) {
            frame.fence = out.fences.back();
            out.fences.pop_back();
        } else {
            VkFenceCreateInfo fence{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            if (vkCreateFence(gpu.device, &fence, nullptr, &frame.fence) != VK_SUCCESS) frame.fence = {};
        }
        if (frame.fence && out.pending.size() < maxPending &&
            presentationSubmit(queue, 0, nullptr, frame.fence) == VK_SUCCESS) {
            out.pending.push_back(std::move(frame));
        } else {
            // Without a fence nothing proves the queries final. Drop this frame's numbers.
            ++out.dropped;
            if (frame.fence) out.fences.push_back(frame.fence);
            std::lock_guard lock(mutex);
            for (auto& r : frame.recordings) spare.push_back(std::move(r));
        }
        retire(false);
    }
    if (level == active) return;
    if (level && !open(gpu)) return;
    if (!level) {
        profiling = 0;
        std::fprintf(stderr, "[SOTR] Diagnostics off\n");
        return;
    }
    out.segment = now;
    out.lastPresent = {};
    out.lastTick = 0;
    profiling = level;
}

// The caller has made the device idle.
void destroyProfile() {
    if (!out.device) return;
    profiling = 0;
    retire(true);
    if (!out.rows.empty()) writeSegment(out.lastPresent, {});
    std::lock_guard lock(mutex);
    for (auto& r : out.current.recordings) spare.push_back(std::move(r));
    for (auto& [cb, r] : recordings) spare.push_back(std::move(r));
    for (auto& r : spare) {
        r->cb = VK_NULL_HANDLE;
        retirePools(r);
    }
    for (auto fence : out.fences) vkDestroyFence(out.device, fence, nullptr);
    recordings.clear();
    framebuffers.clear();
    pipelines.clear();
    if (out.frames) std::fclose(out.frames);
    if (out.segments) std::fclose(out.segments);
    out = {};
}
} // namespace sotr
