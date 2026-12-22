#include "visibility.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <condition_variable>
#include <deque>
#include <thread>
#include <immintrin.h>
#include <sys/stat.h>

// Measurement only. This sits under the layer by replacing its device pointers,
// so it sees the exact commands the driver gets and costs nothing when unused.
namespace sotr {
namespace {
using Clock = std::chrono::steady_clock;
const char* folder = std::getenv("SOTR_VISIBILITY");
double setting(const char* name, double fallback) {
    const auto v = std::getenv(name);
    return v ? std::atof(v) : fallback;
}
constexpr uint32_t blockDraws = 512, statistics = 6;

enum Kind : uint32_t { DrawArrays, DrawIndexed, DrawIndirect, Dispatch, PassBegin, PassEnd, DepthCopy, Secondary };
struct Event {
    uint32_t frame, order, index, kind;
    uint64_t vs, fs;
    uint32_t pass, target, state, topology;
    uint64_t vb[2], ib;
    uint64_t vbOffset[2], ibOffset;
    uint32_t first, count, instances, firstInstance;
    int32_t vertexOffset;
    uint32_t stride;
    float viewport[6];
    int32_t scissor[4];
    uint64_t samples, stats[statistics];
    uint64_t t0, t1;
    uint64_t constants; // Offset in constants.bin plus one.
    uint32_t constantBytes, flags;
    uint64_t mesh, vertices;
    uint64_t pipeline, textures;
};
enum Flags : uint32_t { Queried = 1, Timed = 2, GameQuery = 4, Skinned = 8, Unplaced = 16 };

struct Block {
    VkQueryPool occlusion{}, stats{}, times{};
};
// Bindings are packed, so the slot a program's buffer had in D3D is only in its name.
struct Program { uint64_t hash{}; int8_t world = -1, scene = -1, vertexSet = -1; bool skinned{}; };
struct Pipe { uint64_t handle{}, vs{}, fs{}; uint32_t state{}, topology{}, stride{}; Program program; };
constexpr uint32_t sets = 5;
struct Set { VkDescriptorSet handle{}; uint32_t count{}, offsets[16]{}; };
struct Depth { VkBuffer buffer{}; VkDeviceMemory memory{}; const void* data{}; VkExtent2D size{}; };
struct Recording {
    std::vector<Event> events;
    std::vector<unsigned char> constants;
    std::vector<Block> blocks;
    uint32_t used{}, frame{}, order{}, mode{};
    bool once{};
    // Bound state.
    Pipe pipe{};
    uint64_t cs{};
    uint64_t vb[2]{}, vbOffset[2]{}, ib{}, ibOffset{};
    float viewport[6]{};
    int32_t scissor[4]{};
    uint32_t pass{}, target{}, queries{};
    Set bound[sets], compute;
    uint32_t push[4]{}, geometry{}, skipped{}, skippedTriangles{}, draws{};
    Clock::time_point began{};
    VkIndexType indexType{};
    VkBuffer depth{};
    Depth depthData;
};
// Probe modes: 1 queries, 2 a timestamp per draw, then the price of culling
// without culling anything. Those only time whole passes, in turns.
enum Mode : uint32_t { Off, Queries, Times, Plain, PredicateAll, PredicateHeavy, QueryAll, QueryHeavy, Modes, Keep, Skip };
constexpr uint32_t heavyTriangles = 2000, turn = 24;
struct Attachment { uint64_t image{}; uint32_t layer{}, width{}, height{}, format{}; };

Device gpu;
std::mutex mutex;
std::unordered_map<VkShaderModule, Program> modules;
struct Memory { const unsigned char* data{}; bool ours{}; };
struct Range { VkDeviceMemory memory{}; VkDeviceSize offset{}, size{}; };
std::unordered_map<VkDeviceMemory, Memory> memory;
std::unordered_map<VkBuffer, Range> buffers;
struct Mesh { uint64_t id; const unsigned char *indices, *vertices; uint32_t count, stride; int32_t offset; bool wide; uint64_t limit; };
std::deque<Mesh> meshes;
std::unordered_set<uint64_t> measured;
std::condition_variable work;
std::vector<Depth> freeDepth;
uint32_t visibleMemory = UINT32_MAX, deviceTypes, cachedMemory;
std::unordered_map<VkPipeline, Pipe> pipelines;
std::unordered_map<VkRenderPass, uint32_t> passes;
std::unordered_map<uint32_t, uint32_t> geometry; // 1 writes depth, 2 shades what is equal to it.
VkBuffer always{};
std::atomic<uint32_t> nextPredicate{};
// Experiment only: what the frame would cost without the draws that were hidden
// a moment ago. It answers how large the gain can get, and is wrong for pictures.
using Seen = std::unordered_map<uint64_t, bool>;
std::atomic<std::shared_ptr<const Seen>> seen;
Seen learning;
int prices{};
std::unordered_map<VkFramebuffer, uint32_t> targets;
std::unordered_map<VkImage, Attachment> images;
std::unordered_map<VkImageView, Attachment> views;
std::unordered_map<VkCommandBuffer, std::unique_ptr<Recording>> finished;
std::vector<std::unique_ptr<Recording>> pending;
std::vector<Block> idle;
std::unordered_set<uint64_t> dumped;
FILE *text, *events, *blob, *bounds;
uint32_t passCount, targetCount, order;
uint64_t blobSize;
std::atomic<uint32_t> frame{}, probing{}; // probing: 0 off, 1 queries, 2 timestamps
uint32_t burstStart{}, burstEnd{};
Clock::time_point nextBurst{};
thread_local std::unordered_map<VkCommandBuffer, std::unique_ptr<Recording>> live;

struct Next {
#define EACH(X) X(CreateShaderModule) X(CreateGraphicsPipelines) X(CreateComputePipelines) X(CreateRenderPass) \
    X(CreateFramebuffer) X(CreateImage) X(CreateImageView) X(BeginCommandBuffer) X(EndCommandBuffer) \
    X(CmdBeginRenderPass) X(CmdEndRenderPass) X(CmdBindPipeline) X(CmdDraw) X(CmdDrawIndexed) \
    X(CmdDrawIndirect) X(CmdDrawIndexedIndirect) X(CmdDispatch) X(CmdDispatchIndirect) X(CmdBeginQuery) X(CmdEndQuery) \
    X(CmdBindVertexBuffers) X(CmdBindIndexBuffer) X(CmdSetViewport) X(CmdSetScissor) X(CmdExecuteCommands) \
    X(CmdBindDescriptorSets) X(CmdPushConstants) X(AllocateMemory) X(FreeMemory) X(MapMemory) X(UnmapMemory) \
    X(BindBufferMemory) X(CreateBuffer) X(DestroyBuffer) \
    X(QueueSubmit) X(QueuePresentKHR)
#define X(name) PFN_vk##name name;
    EACH(X)
#undef X
} next;

Recording* recording(VkCommandBuffer cb) {
    if (live.empty()) return nullptr;
    auto it = live.find(cb);
    return it == live.end() ? nullptr : it->second.get();
}
Block newBlock() {
    {
        std::lock_guard guard(mutex);
        if (!idle.empty()) {
            auto b = idle.back();
            idle.pop_back();
            return b;
        }
    }
    Block b;
    VkQueryPoolCreateInfo info{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    info.queryCount = blockDraws;
    info.queryType = VK_QUERY_TYPE_OCCLUSION;
    vkCreateQueryPool(gpu.device, &info, nullptr, &b.occlusion);
    info.queryType = VK_QUERY_TYPE_PIPELINE_STATISTICS;
    info.pipelineStatistics = VK_QUERY_PIPELINE_STATISTIC_INPUT_ASSEMBLY_VERTICES_BIT |
        VK_QUERY_PIPELINE_STATISTIC_INPUT_ASSEMBLY_PRIMITIVES_BIT | VK_QUERY_PIPELINE_STATISTIC_VERTEX_SHADER_INVOCATIONS_BIT |
        VK_QUERY_PIPELINE_STATISTIC_CLIPPING_INVOCATIONS_BIT | VK_QUERY_PIPELINE_STATISTIC_CLIPPING_PRIMITIVES_BIT |
        VK_QUERY_PIPELINE_STATISTIC_FRAGMENT_SHADER_INVOCATIONS_BIT;
    vkCreateQueryPool(gpu.device, &info, nullptr, &b.stats);
    info.queryType = VK_QUERY_TYPE_TIMESTAMP;
    info.pipelineStatistics = 0;
    info.queryCount = blockDraws * 2;
    vkCreateQueryPool(gpu.device, &info, nullptr, &b.times);
    vkResetQueryPool(gpu.device, b.occlusion, 0, blockDraws);
    vkResetQueryPool(gpu.device, b.stats, 0, blockDraws);
    vkResetQueryPool(gpu.device, b.times, 0, blockDraws * 2);
    return b;
}
void retire(Recording& r) { // mutex held
    for (auto& b : r.blocks) {
        const auto n = blockDraws;
        vkResetQueryPool(gpu.device, b.occlusion, 0, n);
        vkResetQueryPool(gpu.device, b.stats, 0, n);
        vkResetQueryPool(gpu.device, b.times, 0, n * 2);
        idle.push_back(b);
    }
    r.blocks.clear();
    if (r.depth) freeDepth.push_back(r.depthData), r.depth = {};
}
Event& event(Recording& r, uint32_t kind) {
    if (r.used % blockDraws == 0) r.blocks.push_back(newBlock());
    auto& e = r.events.emplace_back();
    e.index = r.used++;
    e.kind = kind;
    e.pass = r.pass;
    e.target = r.target;
    return e;
}
void stamp(Recording& r, VkCommandBuffer cb, Event& e, uint32_t end) {
    if (r.mode < Times || (r.mode > Times && e.kind != PassBegin && e.kind != PassEnd)) return;
    vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, r.blocks.back().times, (e.index % blockDraws) * 2 + end);
    e.flags |= Timed;
}
const unsigned char* address(uint64_t buffer, uint64_t offset, uint64_t& size) { // mutex held
    const auto b = buffers.find(VkBuffer(buffer));
    if (b == buffers.end() || offset >= b->second.size) return nullptr;
    auto m = memory.find(b->second.memory);
    if (m == memory.end()) return nullptr;
    if (!m->second.data && m->second.ours) {
        void* data{};
        if (next.MapMemory(gpu.device, m->first, 0, VK_WHOLE_SIZE, 0, &data)) return nullptr;
        m->second.data = static_cast<const unsigned char*>(data);
    }
    size = b->second.size - offset;
    return m->second.data ? m->second.data + b->second.offset + offset : nullptr;
}
// Video memory is not cached for the CPU. Whole-line streaming loads read it 50 times faster.
__attribute__((target("sse4.1"))) void fetch(void* out, const unsigned char* in, size_t bytes) {
    alignas(16) unsigned char line[64];
    auto to = static_cast<unsigned char*>(out);
    while (bytes) {
        const size_t skip = uintptr_t(in) & 63, n = std::min(bytes, 64 - skip);
        auto from = reinterpret_cast<__m128i*>(uintptr_t(in) & ~uintptr_t(63));
        for (int i = 0; i < 4; ++i) _mm_store_si128(reinterpret_cast<__m128i*>(line) + i, _mm_stream_load_si128(from + i));
        std::memcpy(to, line + skip, n);
        in += n; to += n; bytes -= n;
    }
}
// Keep what places the draw: view-projection, camera, then World of every instance.
void place(Recording& r, Event& e) {
    const auto& p = r.pipe.program;
    if (p.skinned) e.flags |= Skinned;
    // The layer's lock comes first: it creates views while holding it.
    const auto uniform = [&](int binding) {
        return binding < 0 ? VkDescriptorBufferInfo{} : boundBuffer(r.bound[0].handle, unsigned(binding), r.bound[0].count, r.bound[0].offsets);
    };
    const auto worldInfo = uniform(p.world), sceneInfo = uniform(p.scene);
    uint64_t worldSize{}, sceneSize{}, vertexSize{}, indexSize{};
    VkDescriptorBufferInfo pull{};
    if (p.vertexSet > 0 && p.vertexSet < int(sets)) {
        const auto& set = r.bound[p.vertexSet];
        pull = boundBuffer(set.handle, 0, set.count, set.offsets);
    }
    std::lock_guard guard(mutex);
    const auto world = address(uint64_t(worldInfo.buffer), worldInfo.offset, worldSize);
    const auto scene = address(uint64_t(sceneInfo.buffer), sceneInfo.offset, sceneSize);
    const auto n = std::min(e.instances, 255u);
    if (world && scene && worldSize >= (8 + n * 8) * 16 && sceneSize >= 64 * 16) {
        const auto at = r.constants.size();
        r.constants.resize(at + 80 + n * 128);
        fetch(&r.constants[at], world, 64);
        fetch(&r.constants[at + 64], scene + 63 * 16, 16);
        fetch(&r.constants[at + 80], world + 128, n * 128);
        e.constants = at + 1;
        e.constantBytes = uint32_t(80 + n * 128);
    } else e.flags |= Unplaced;
    const auto vertices = pull.buffer ? address(uint64_t(pull.buffer), pull.offset, vertexSize) : nullptr;
    const auto indices = r.ib ? address(r.ib, r.ibOffset, indexSize) : nullptr;
    e.vertices = uint64_t(pull.buffer) ^ pull.offset * 0x9e3779b97f4a7c15u;
    const bool wide = r.indexType == VK_INDEX_TYPE_UINT32;
    const uint64_t bytes = uint64_t(e.count) * (wide ? 4 : 2), start = uint64_t(e.first) * (wide ? 4 : 2);
    if (e.kind != DrawIndexed || !vertices || !indices || start + bytes > indexSize || !r.push[0] || r.push[0] > 64) return;
    auto id = 14695981039346656037ull;
    for (uint64_t v : {e.vertices, r.ib, r.ibOffset + start, uint64_t(e.count), uint64_t(uint32_t(e.vertexOffset)), uint64_t(r.push[0])})
        id = (id ^ v) * 1099511628211ull, id ^= id >> 29;
    e.mesh = id;
    e.stride = r.push[0];
    if (prices || !measured.insert(id).second) return;
    meshes.push_back({id, indices + start, vertices, e.count, r.push[0] * 4, e.vertexOffset, wide, vertexSize});
    work.notify_one();
}
// Object-space box of exactly the vertices this index range uses.
void measureMeshes() {
    std::vector<unsigned char> indices, vertices;
    std::unique_lock lock(mutex);
    while (true) {
        work.wait(lock, [] { return !meshes.empty(); });
        const auto m = meshes.front();
        meshes.pop_front();
        lock.unlock();
        indices.resize(size_t(m.count) * (m.wide ? 4 : 2));
        fetch(indices.data(), m.indices, indices.size());
        int64_t low = INT64_MAX, high = INT64_MIN;
        const auto each = [&](auto use) {
            for (uint32_t i = 0; i < m.count; ++i) {
                const uint32_t v = m.wide ? reinterpret_cast<uint32_t*>(indices.data())[i] : reinterpret_cast<uint16_t*>(indices.data())[i];
                if (v != (m.wide ? 0xffffffffu : 0xffffu)) use(int64_t(v) + m.offset);
            }
        };
        each([&](int64_t v) { low = std::min(low, v); high = std::max(high, v); });
        struct { uint64_t id; float low[3], high[3]; uint32_t count, vertices; } box{m.id, {1e30f, 1e30f, 1e30f}, {-1e30f, -1e30f, -1e30f}, m.count, 0};
        if (low >= 0 && low <= high && uint64_t(high) * m.stride + 12 <= m.limit) {
            vertices.resize(size_t(high - low) * m.stride + 12);
            fetch(vertices.data(), m.vertices + low * m.stride, vertices.size());
            box.vertices = uint32_t(high - low + 1);
            each([&](int64_t v) {
                float p[3];
                std::memcpy(p, &vertices[size_t(v - low) * m.stride], 12);
                for (int k = 0; k < 3; ++k) box.low[k] = std::min(box.low[k], p[k]), box.high[k] = std::max(box.high[k], p[k]);
            });
        }
        std::fwrite(&box, sizeof(box), 1, bounds);
        lock.lock();
    }
}
constexpr uint64_t cameraMotion = 0x85bf2f4f060340a4; // Reads the depth right after geometry pass 1.
void copyDepth(Recording& r, VkCommandBuffer cb) {
    const auto depth = boundImage(r.compute.handle, 3);
    if (!depth.image || (depth.format != VK_FORMAT_D32_SFLOAT_S8_UINT && depth.format != VK_FORMAT_D32_SFLOAT) || r.depth) return;
    Depth d;
    {
        std::lock_guard guard(mutex);
        if (!freeDepth.empty()) d = freeDepth.back(), freeDepth.pop_back();
    }
    const auto bytes = VkDeviceSize(depth.size.width) * depth.size.height * 4;
    if (!d.buffer) {
        VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        info.size = bytes;
        info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        if (next.CreateBuffer(gpu.device, &info, nullptr, &d.buffer)) return;
        VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        VkMemoryRequirements needs;
        vkGetBufferMemoryRequirements(gpu.device, d.buffer, &needs);
        alloc.allocationSize = needs.size;
        alloc.memoryTypeIndex = cachedMemory;
        void* data{};
        if (next.AllocateMemory(gpu.device, &alloc, nullptr, &d.memory) || next.BindBufferMemory(gpu.device, d.buffer, d.memory, 0) ||
            next.MapMemory(gpu.device, d.memory, 0, VK_WHOLE_SIZE, 0, &data)) return;
        d.data = data;
        d.size = depth.size;
    } else if (d.size.width != depth.size.width || d.size.height != depth.size.height) return;
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    b.oldLayout = depth.layout;
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = depth.image;
    b.subresourceRange = {VkImageAspectFlags(VK_IMAGE_ASPECT_DEPTH_BIT | (depth.format == VK_FORMAT_D32_SFLOAT ? 0 : VK_IMAGE_ASPECT_STENCIL_BIT)), 0, 1, 0, 1};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
    copy.imageExtent = {depth.size.width, depth.size.height, 1};
    vkCmdCopyImageToBuffer(cb, depth.image, b.newLayout, d.buffer, 1, &copy);
    std::swap(b.oldLayout, b.newLayout);
    b.srcAccessMask = 0;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    r.depth = d.buffer;
    r.depthData = d;
}
// One mesh range at one World: the engine regroups instances every pass and frame.
template <class Use> void identities(const Event& e, const unsigned char* placed, Use use) {
    if (!e.mesh || !placed) return;
    if (e.flags & Skinned) return use(e.mesh);
    for (uint32_t i = 0; i * 128 + 80 < e.constantBytes; ++i) {
        uint64_t id = e.mesh, row;
        for (int k = 0; k < 8; ++k) {
            std::memcpy(&row, placed + 80 + i * 128 + k * 8, 8);
            id = (id ^ row) * 1099511628211ull, id ^= id >> 29;
        }
        use(id);
    }
}
bool hidden(Recording& r, const Event& draw) {
    auto e = draw;
    const auto kept = r.constants.size();
    place(r, e);
    bool any = false, all = true;
    static thread_local std::shared_ptr<const Seen> table;
    table = seen.load();
    if (table && e.constants) identities(e, &r.constants[kept], [&](uint64_t id) {
        const auto it = table->find(id);
        any = true;
        all = all && it != table->end() && !it->second;
    });
    r.constants.resize(kept);
    return any && all;
}
// The predicate is always true and no query result is used: only their cost shows.
template <class Draw> void price(Recording& r, VkCommandBuffer cb, uint32_t triangles, Draw draw) {
    const bool wanted = triangles >= (r.mode == PredicateHeavy || r.mode == QueryHeavy ? heavyTriangles : 1);
    if (wanted && r.geometry == 2 && (r.mode == PredicateAll || r.mode == PredicateHeavy) && always) {
        VkConditionalRenderingBeginInfoEXT info{VK_STRUCTURE_TYPE_CONDITIONAL_RENDERING_BEGIN_INFO_EXT};
        info.buffer = always;
        info.offset = nextPredicate++ % 16384 * 4;
        vkCmdBeginConditionalRenderingEXT(cb, &info);
        draw();
        vkCmdEndConditionalRenderingEXT(cb);
    } else if (wanted && r.geometry == 1 && r.mode >= QueryAll && !r.queries) {
        const auto slot = event(r, DrawIndexed).index % blockDraws;
        next.CmdBeginQuery(cb, r.blocks.back().occlusion, slot, 0);
        draw();
        next.CmdEndQuery(cb, r.blocks.back().occlusion, slot);
    } else draw();
}
template <class Draw>
void measure(VkCommandBuffer cb, uint32_t kind, uint32_t first, uint32_t count, uint32_t instances, int32_t offset,
             uint32_t firstInstance, Draw draw) {
    auto* r = recording(cb);
    if (!r) return draw();
    if (r->mode == Keep || r->mode == Skip) {
        if (!r->geometry) return draw();
        ++r->draws;
        Event e{};
        e.kind = kind; e.first = first; e.count = count; e.instances = instances; e.vertexOffset = offset;
        // Look it up in both variants, so that only the draw itself differs.
        if (kind == DrawIndexed && hidden(*r, e)) {
            ++r->skipped;
            r->skippedTriangles += count / 3 * instances;
            if (r->mode == Skip) return;
        }
        return draw();
    }
    if (r->mode > Times) return price(*r, cb, kind == DrawIndexed ? count / 3 * instances : 0, draw);
    auto& e = event(*r, kind);
    e.vs = r->pipe.vs; e.fs = r->pipe.fs; e.state = r->pipe.state; e.topology = r->pipe.topology; e.stride = r->pipe.stride;
    std::copy_n(r->vb, 2, e.vb); std::copy_n(r->vbOffset, 2, e.vbOffset);
    e.ib = r->ib; e.ibOffset = r->ibOffset;
    e.first = first; e.count = count; e.instances = instances; e.vertexOffset = offset; e.firstInstance = firstInstance;
    std::copy_n(r->viewport, 6, e.viewport); std::copy_n(r->scissor, 4, e.scissor);
    if (count > 4) place(*r, e);
    if (r->geometry) {
        e.pipeline = r->pipe.handle;
        for (const auto& set : r->bound) if (set.handle) e.textures = (e.textures ^ boundTextures(set.handle)) * 1099511628211ull;
    }
    const auto slot = e.index % blockDraws;
    const auto block = r->blocks.back();
    const bool query = r->mode == 1 && !r->queries;
    if (r->queries) e.flags |= GameQuery;
    stamp(*r, cb, e, 0);
    if (query) {
        e.flags |= Queried;
        next.CmdBeginQuery(cb, block.occlusion, slot, VK_QUERY_CONTROL_PRECISE_BIT);
        next.CmdBeginQuery(cb, block.stats, slot, 0);
    }
    draw();
    if (query) {
        next.CmdEndQuery(cb, block.stats, slot);
        next.CmdEndQuery(cb, block.occlusion, slot);
    }
    stamp(*r, cb, e, 1);
}

Program inspect(const uint32_t* code, size_t words, uint64_t hash) {
    Program p{hash};
    std::unordered_map<uint32_t, std::string> names;
    std::unordered_map<uint32_t, uint32_t> set, binding, pointee;
    for (size_t i = 5; i < words && code[i] >> 16; i += code[i] >> 16) {
        const auto* w = code + i;
        switch (w[0] & 0xffff) {
        case 5: names[w[1]] = reinterpret_cast<const char*>(w + 2); break;
        case 71:
            if (w[2] == 34) set[w[1]] = w[3];
            if (w[2] == 33) binding[w[1]] = w[3];
            break;
        case 32: pointee[w[1]] = w[3]; break;
        case 59:
            if (names[w[2]] == "idx_uniforms0_vs") p.world = int8_t(binding[w[2]]);
            else if (names[w[2]] == "idx_uniforms2_vs") p.scene = int8_t(binding[w[2]]);
            else if (names[w[2]] == "idx_uniforms1_vs") p.skinned = true;
            else if (names[pointee[w[1]]] == "vertex0_vs") p.vertexSet = int8_t(set[w[2]]);
            break;
        case 54: return p;
        }
    }
    return p;
}
VKAPI_ATTR VkResult VKAPI_CALL createShaderModule(VkDevice d, const VkShaderModuleCreateInfo* i, const VkAllocationCallbacks* a, VkShaderModule* out) {
    const auto r = next.CreateShaderModule(d, i, a, out);
    if (r) return r;
    uint64_t hash = 14695981039346656037ull;
    for (size_t j = 0; j < i->codeSize / 4; ++j) hash = (hash ^ i->pCode[j]) * 1099511628211ull;
    std::lock_guard guard(mutex);
    modules[*out] = inspect(i->pCode, i->codeSize / 4, hash);
    if (dumped.insert(hash).second) {
        char name[4096];
        std::snprintf(name, sizeof(name), "%s/spirv/%016lx.spv", folder, hash);
        if (auto f = std::fopen(name, "wb")) {
            std::fwrite(i->pCode, 1, i->codeSize, f);
            std::fclose(f);
        }
    }
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL createGraphicsPipelines(VkDevice d, VkPipelineCache c, uint32_t n, const VkGraphicsPipelineCreateInfo* infos, const VkAllocationCallbacks* a, VkPipeline* out) {
    const auto r = next.CreateGraphicsPipelines(d, c, n, infos, a, out);
    if (r) return r;
    std::lock_guard guard(mutex);
    for (uint32_t i = 0; i < n; ++i) {
        const auto& p = infos[i];
        Pipe pipe;
        bool gs = false;
        for (uint32_t s = 0; s < p.stageCount; ++s) {
            const auto it = modules.find(p.pStages[s].module);
            const auto hash = it == modules.end() ? 0 : it->second.hash;
            if (p.pStages[s].stage == VK_SHADER_STAGE_VERTEX_BIT) pipe.vs = hash, pipe.program = it == modules.end() ? Program{} : it->second;
            else if (p.pStages[s].stage == VK_SHADER_STAGE_FRAGMENT_BIT) pipe.fs = hash;
            else gs = true;
        }
        if (p.pInputAssemblyState) pipe.topology = p.pInputAssemblyState->topology;
        if (const auto z = p.pDepthStencilState)
            pipe.state = z->depthTestEnable | z->depthWriteEnable << 1 | z->depthCompareOp << 2 | z->stencilTestEnable << 5;
        if (const auto x = p.pRasterizationState) pipe.state |= x->cullMode << 6 | x->frontFace << 8 | x->depthBiasEnable << 9 | x->depthClampEnable << 10;
        if (const auto b = p.pColorBlendState) {
            bool blend = false, write = false;
            for (uint32_t j = 0; j < b->attachmentCount; ++j) {
                blend |= b->pAttachments[j].blendEnable;
                write |= b->pAttachments[j].colorWriteMask != 0;
            }
            pipe.state |= blend << 11 | write << 12;
        }
        pipe.state |= gs << 13;
        const auto v = p.pVertexInputState;
        if (v && v->vertexBindingDescriptionCount) pipe.stride = v->pVertexBindingDescriptions[0].stride;
        pipelines[out[i]] = pipe;
        if (v && dumped.insert(pipe.vs * 31 + pipe.fs).second) {
            std::fprintf(text, "PIPE %016lx %016lx state %x topology %u inputs", pipe.vs, pipe.fs, pipe.state, pipe.topology);
            for (uint32_t j = 0; j < v->vertexAttributeDescriptionCount; ++j) {
                const auto& at = v->pVertexAttributeDescriptions[j];
                std::fprintf(text, " %u:b%u+%u/f%u", at.location, at.binding, at.offset, at.format);
            }
            for (uint32_t j = 0; j < v->vertexBindingDescriptionCount; ++j)
                std::fprintf(text, " stride%u=%u,%u", v->pVertexBindingDescriptions[j].binding, v->pVertexBindingDescriptions[j].stride, v->pVertexBindingDescriptions[j].inputRate);
            std::fputc('\n', text);
        }
    }
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL createComputePipelines(VkDevice d, VkPipelineCache c, uint32_t n, const VkComputePipelineCreateInfo* infos, const VkAllocationCallbacks* a, VkPipeline* out) {
    const auto r = next.CreateComputePipelines(d, c, n, infos, a, out);
    if (r) return r;
    std::lock_guard guard(mutex);
    for (uint32_t i = 0; i < n; ++i) {
        const auto it = modules.find(infos[i].stage.module);
        pipelines[out[i]].vs = it == modules.end() ? 0 : it->second.hash;
    }
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL createRenderPass(VkDevice d, const VkRenderPassCreateInfo* i, const VkAllocationCallbacks* a, VkRenderPass* out) {
    const auto r = next.CreateRenderPass(d, i, a, out);
    if (r) return r;
    std::lock_guard guard(mutex);
    const auto id = passes[*out] = ++passCount;
    if (i->attachmentCount == 3 && i->pAttachments[0].format == VK_FORMAT_R8G8B8A8_UNORM && i->pAttachments[1].format == VK_FORMAT_R16G16B16A16_UINT)
        geometry[id] = 1;
    if (i->attachmentCount == 4 && i->pAttachments[0].format == VK_FORMAT_B10G11R11_UFLOAT_PACK32 && i->pAttachments[2].format == VK_FORMAT_A2B10G10R10_UNORM_PACK32)
        geometry[id] = 2;
    std::fprintf(text, "PASS %u subpasses %u attachments", id, i->subpassCount);
    for (uint32_t j = 0; j < i->attachmentCount; ++j) {
        const auto& t = i->pAttachments[j];
        std::fprintf(text, " f%u:load%u:store%u:%u>%u", t.format, t.loadOp, t.storeOp, t.initialLayout, t.finalLayout);
    }
    std::fputc('\n', text);
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL createImage(VkDevice d, const VkImageCreateInfo* i, const VkAllocationCallbacks* a, VkImage* out) {
    const auto r = next.CreateImage(d, i, a, out);
    if (r) return r;
    std::lock_guard guard(mutex);
    images[*out] = {uint64_t(*out), 0, i->extent.width, i->extent.height, uint32_t(i->format)};
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL createImageView(VkDevice d, const VkImageViewCreateInfo* i, const VkAllocationCallbacks* a, VkImageView* out) {
    const auto r = next.CreateImageView(d, i, a, out);
    if (r) return r;
    std::lock_guard guard(mutex);
    auto& v = views[*out] = images[i->image];
    v.layer = i->subresourceRange.baseArrayLayer;
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL createFramebuffer(VkDevice d, const VkFramebufferCreateInfo* i, const VkAllocationCallbacks* a, VkFramebuffer* out) {
    const auto r = next.CreateFramebuffer(d, i, a, out);
    if (r) return r;
    std::lock_guard guard(mutex);
    const auto id = targets[*out] = ++targetCount;
    std::fprintf(text, "TARGET %u pass %u %ux%ux%u", id, passes[i->renderPass], i->width, i->height, i->layers);
    if (i->pAttachments) for (uint32_t j = 0; j < i->attachmentCount; ++j) {
        const auto& v = views[i->pAttachments[j]];
        std::fprintf(text, " %lx/%u:f%u", v.image, v.layer, v.format);
    }
    std::fputc('\n', text);
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL beginCommandBuffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo* i) {
    live.erase(cb);
    {
        std::lock_guard guard(mutex);
        if (auto node = finished.extract(cb)) retire(*node.mapped());
    }
    const auto r = next.BeginCommandBuffer(cb, i);
    if (const auto mode = probing.load(); mode && !r) {
        auto& rec = live[cb] = std::make_unique<Recording>();
        rec->mode = mode;
        rec->once = i->flags & VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    }
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL endCommandBuffer(VkCommandBuffer cb) {
    if (auto node = live.extract(cb)) {
        std::lock_guard guard(mutex);
        finished[cb] = std::move(node.mapped());
    }
    return next.EndCommandBuffer(cb);
}
VKAPI_ATTR void VKAPI_CALL cmdBeginRenderPass(VkCommandBuffer cb, const VkRenderPassBeginInfo* i, VkSubpassContents contents) {
    if (auto* r = recording(cb)) {
        {
            std::lock_guard guard(mutex);
            r->pass = passes[i->renderPass];
            r->target = targets[i->framebuffer];
            const auto it = geometry.find(r->pass);
            r->geometry = it == geometry.end() ? 0 : it->second;
        }
        auto& e = event(*r, PassBegin);
        e.count = contents;
        e.first = r->mode;
        e.scissor[2] = i->renderArea.extent.width;
        e.scissor[3] = i->renderArea.extent.height;
        stamp(*r, cb, e, 0);
        next.CmdBeginRenderPass(cb, i, contents);
        stamp(*r, cb, e, 1);
        return;
    }
    next.CmdBeginRenderPass(cb, i, contents);
}
VKAPI_ATTR void VKAPI_CALL cmdEndRenderPass(VkCommandBuffer cb) {
    auto* r = recording(cb);
    if (!r) return next.CmdEndRenderPass(cb);
    auto& e = event(*r, PassEnd);
    e.first = r->skipped; e.count = r->skippedTriangles; e.instances = r->draws;
    r->skipped = r->skippedTriangles = r->draws = 0;
    stamp(*r, cb, e, 0);
    next.CmdEndRenderPass(cb);
    stamp(*r, cb, e, 1);
    r->pass = r->target = 0;
}
VKAPI_ATTR void VKAPI_CALL cmdBindPipeline(VkCommandBuffer cb, VkPipelineBindPoint point, VkPipeline p) {
    next.CmdBindPipeline(cb, point, p);
    if (auto* r = recording(cb)) {
        std::lock_guard guard(mutex);
        const auto it = pipelines.find(p);
        const auto pipe = it == pipelines.end() ? Pipe{} : it->second;
        if (point == VK_PIPELINE_BIND_POINT_COMPUTE) r->cs = pipe.vs;
        else r->pipe = pipe, r->pipe.handle = uint64_t(p);
    }
}
VKAPI_ATTR void VKAPI_CALL cmdDraw(VkCommandBuffer cb, uint32_t n, uint32_t instances, uint32_t first, uint32_t base) {
    measure(cb, DrawArrays, first, n, instances, 0, base, [&] { next.CmdDraw(cb, n, instances, first, base); });
}
VKAPI_ATTR void VKAPI_CALL cmdDrawIndexed(VkCommandBuffer cb, uint32_t n, uint32_t instances, uint32_t first, int32_t offset, uint32_t base) {
    measure(cb, DrawIndexed, first, n, instances, offset, base, [&] { next.CmdDrawIndexed(cb, n, instances, first, offset, base); });
}
VKAPI_ATTR void VKAPI_CALL cmdDrawIndirect(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t stride) {
    measure(cb, DrawIndirect, 0, 5, n, 0, 0, [&] { next.CmdDrawIndirect(cb, b, o, n, stride); });
}
VKAPI_ATTR void VKAPI_CALL cmdDrawIndexedIndirect(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t stride) {
    measure(cb, DrawIndirect, 1, 5, n, 0, 0, [&] { next.CmdDrawIndexedIndirect(cb, b, o, n, stride); });
}
template <class Run> void compute(VkCommandBuffer cb, uint32_t x, uint32_t y, uint32_t z, Run run) {
    auto* r = recording(cb);
    if (!r || r->mode > Times) return run();
    auto& e = event(*r, Dispatch);
    e.vs = r->cs; e.first = x; e.count = y; e.instances = z;
    stamp(*r, cb, e, 0);
    run();
    stamp(*r, cb, e, 1);
}
VKAPI_ATTR void VKAPI_CALL cmdDispatch(VkCommandBuffer cb, uint32_t x, uint32_t y, uint32_t z) {
    if (auto* r = recording(cb); r && !prices && r->mode <= Times && r->cs == cameraMotion) copyDepth(*r, cb);
    compute(cb, x, y, z, [&] { next.CmdDispatch(cb, x, y, z); });
}
VKAPI_ATTR void VKAPI_CALL cmdDispatchIndirect(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o) {
    compute(cb, 0, 0, 0, [&] { next.CmdDispatchIndirect(cb, b, o); });
}
VKAPI_ATTR void VKAPI_CALL cmdBeginQuery(VkCommandBuffer cb, VkQueryPool p, uint32_t i, VkQueryControlFlags f) {
    if (auto* r = recording(cb)) ++r->queries;
    next.CmdBeginQuery(cb, p, i, f);
}
VKAPI_ATTR void VKAPI_CALL cmdEndQuery(VkCommandBuffer cb, VkQueryPool p, uint32_t i) {
    next.CmdEndQuery(cb, p, i);
    if (auto* r = recording(cb)) --r->queries;
}
VKAPI_ATTR void VKAPI_CALL cmdBindVertexBuffers(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkBuffer* b, const VkDeviceSize* o) {
    next.CmdBindVertexBuffers(cb, first, n, b, o);
    if (auto* r = recording(cb)) for (uint32_t i = 0; i < n && first + i < 2; ++i) {
        r->vb[first + i] = uint64_t(b[i]);
        r->vbOffset[first + i] = o[i];
    }
}
VKAPI_ATTR void VKAPI_CALL cmdBindIndexBuffer(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkIndexType t) {
    next.CmdBindIndexBuffer(cb, b, o, t);
    if (auto* r = recording(cb)) { r->ib = uint64_t(b); r->ibOffset = o; r->indexType = t; }
}
VKAPI_ATTR void VKAPI_CALL cmdSetViewport(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkViewport* v) {
    next.CmdSetViewport(cb, first, n, v);
    if (auto* r = recording(cb); r && !first && n) std::memcpy(r->viewport, v, sizeof(r->viewport));
}
VKAPI_ATTR void VKAPI_CALL cmdSetScissor(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkRect2D* v) {
    next.CmdSetScissor(cb, first, n, v);
    if (auto* r = recording(cb); r && !first && n) std::memcpy(r->scissor, v, sizeof(r->scissor));
}
VKAPI_ATTR void VKAPI_CALL cmdBindDescriptorSets(VkCommandBuffer cb, VkPipelineBindPoint point, VkPipelineLayout layout, uint32_t first,
                                                 uint32_t n, const VkDescriptorSet* s, uint32_t offsets, const uint32_t* o) {
    next.CmdBindDescriptorSets(cb, point, layout, first, n, s, offsets, o);
    auto* r = recording(cb);
    if (!r) return;
    for (uint32_t i = 0; i < n; ++i) {
        const auto used = std::min(n == 1 ? offsets : dynamicOffsets(s[i]), std::min(offsets, 16u));
        Set set{s[i], used};
        std::copy_n(o, used, set.offsets);
        o += used; offsets -= used;
        if (point == VK_PIPELINE_BIND_POINT_COMPUTE) { if (first + i == 0) r->compute = set; }
        else if (first + i < sets) r->bound[first + i] = set;
    }
}
VKAPI_ATTR void VKAPI_CALL cmdPushConstants(VkCommandBuffer cb, VkPipelineLayout l, VkShaderStageFlags stages, uint32_t offset, uint32_t size, const void* data) {
    next.CmdPushConstants(cb, l, stages, offset, size, data);
    if (auto* r = recording(cb); r && (stages & VK_SHADER_STAGE_VERTEX_BIT) && offset < sizeof(r->push))
        std::memcpy(reinterpret_cast<char*>(r->push) + offset, data, std::min<size_t>(size, sizeof(r->push) - offset));
}
// The same heap, only readable from the CPU: the card's timing does not change.
VKAPI_ATTR VkResult VKAPI_CALL allocateMemory(VkDevice d, const VkMemoryAllocateInfo* i, const VkAllocationCallbacks* a, VkDeviceMemory* out) {
    auto info = *i;
    const bool ours = visibleMemory != UINT32_MAX && (deviceTypes >> i->memoryTypeIndex & 1);
    if (ours) info.memoryTypeIndex = visibleMemory;
    const auto r = next.AllocateMemory(d, &info, a, out);
    if (!r) {
        std::lock_guard guard(mutex);
        memory[*out] = {nullptr, ours};
    }
    return r;
}
VKAPI_ATTR void VKAPI_CALL freeMemory(VkDevice d, VkDeviceMemory m, const VkAllocationCallbacks* a) {
    {
        std::lock_guard guard(mutex);
        // A mesh may still be waiting for its box. Keep the memory readable.
        if (auto it = memory.find(m); it != memory.end()) {
            if (it->second.ours && it->second.data) return;
            memory.erase(it);
        }
    }
    next.FreeMemory(d, m, a);
}
VKAPI_ATTR VkResult VKAPI_CALL mapMemory(VkDevice d, VkDeviceMemory m, VkDeviceSize offset, VkDeviceSize size, VkMemoryMapFlags f, void** data) {
    const auto r = next.MapMemory(d, m, offset, size, f, data);
    if (!r) {
        std::lock_guard guard(mutex);
        memory[m].data = static_cast<const unsigned char*>(*data) - offset;
    }
    return r;
}
VKAPI_ATTR void VKAPI_CALL unmapMemory(VkDevice d, VkDeviceMemory m) {
    {
        std::lock_guard guard(mutex);
        memory[m].data = nullptr;
    }
    next.UnmapMemory(d, m);
}
VKAPI_ATTR VkResult VKAPI_CALL createBuffer(VkDevice d, const VkBufferCreateInfo* i, const VkAllocationCallbacks* a, VkBuffer* out) {
    const auto r = next.CreateBuffer(d, i, a, out);
    if (!r) {
        std::lock_guard guard(mutex);
        buffers[*out] = {{}, 0, i->size};
    }
    return r;
}
VKAPI_ATTR void VKAPI_CALL destroyBuffer(VkDevice d, VkBuffer b, const VkAllocationCallbacks* a) {
    {
        std::lock_guard guard(mutex);
        buffers.erase(b);
    }
    next.DestroyBuffer(d, b, a);
}
VKAPI_ATTR VkResult VKAPI_CALL bindBufferMemory(VkDevice d, VkBuffer b, VkDeviceMemory m, VkDeviceSize offset) {
    const auto r = next.BindBufferMemory(d, b, m, offset);
    if (!r) {
        std::lock_guard guard(mutex);
        buffers[b].memory = m;
        buffers[b].offset = offset;
    }
    return r;
}
VKAPI_ATTR void VKAPI_CALL cmdExecuteCommands(VkCommandBuffer cb, uint32_t n, const VkCommandBuffer* b) {
    if (auto* r = recording(cb)) event(*r, Secondary).count = n;
    next.CmdExecuteCommands(cb, n, b);
}
VKAPI_ATTR VkResult VKAPI_CALL queueSubmit(VkQueue q, uint32_t n, const VkSubmitInfo* s, VkFence f) {
    {
        std::lock_guard guard(mutex);
        for (uint32_t i = 0; i < n; ++i) for (uint32_t j = 0; j < s[i].commandBufferCount; ++j) {
            ++order;
            auto node = finished.extract(s[i].pCommandBuffers[j]);
            if (!node) {
                if (probing) std::fprintf(text, "GAP frame %u order %u\n", frame.load(), order);
                continue;
            }
            auto& r = node.mapped();
            r->frame = frame;
            r->order = order;
            if (!r->once) std::fprintf(text, "REUSABLE frame %u order %u\n", r->frame, order);
            pending.push_back(std::move(r));
        }
    }
    return next.QueueSubmit(q, n, s, f);
}
bool collect(Recording& r) { // mutex held
    {
        std::vector<uint64_t> a(blockDraws * 2), b(blockDraws * (statistics + 1)), c(blockDraws * 4);
        for (size_t k = 0; k < r.blocks.size(); ++k) {
            const auto n = std::min<uint32_t>(blockDraws, r.used - uint32_t(k) * blockDraws);
            constexpr auto flags = VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT;
            if (r.mode == 1) {
                vkGetQueryPoolResults(gpu.device, r.blocks[k].occlusion, 0, n, n * 16, a.data(), 16, flags);
                vkGetQueryPoolResults(gpu.device, r.blocks[k].stats, 0, n, n * 8 * (statistics + 1), b.data(), 8 * (statistics + 1), flags);
            } else vkGetQueryPoolResults(gpu.device, r.blocks[k].times, 0, n * 2, n * 32, c.data(), 16, flags);
            for (uint32_t i = 0; i < n; ++i) {
                auto& e = r.events[k * blockDraws + i];
                if (e.flags & Queried) {
                    if (!a[i * 2 + 1] || !b[i * (statistics + 1) + statistics]) return false;
                    e.samples = a[i * 2];
                    std::copy_n(&b[i * (statistics + 1)], statistics, e.stats);
                }
                if (e.flags & Timed) {
                    if (!c[i * 4 + 1] || !c[i * 4 + 3]) return false;
                    e.t0 = c[i * 4];
                    e.t1 = c[i * 4 + 2];
                }
            }
        }
    }
    if (prices == 2 && r.mode == Queries) for (const auto& e : r.events) {
        const auto pass = geometry.find(e.pass);
        if (e.kind != DrawIndexed || !e.constants || !(e.flags & Queried) || pass == geometry.end() || pass->second != 2) continue;
        identities(e, &r.constants[e.constants - 1], [&](uint64_t id) { learning[id] |= e.samples != 0; });
    }
    for (auto& e : r.events) {
        e.frame = r.frame;
        e.order = r.order;
        if (e.constants) e.constants += blobSize;
    }
    if (r.depth) {
        char name[4096];
        std::snprintf(name, sizeof(name), "%s/depth/%u.%ux%u", folder, r.frame, r.depthData.size.width, r.depthData.size.height);
        if (auto f = std::fopen(name, "wb")) {
            std::fwrite(r.depthData.data, 4, size_t(r.depthData.size.width) * r.depthData.size.height, f);
            std::fclose(f);
        }
    }
    std::fwrite(r.constants.data(), 1, r.constants.size(), blob);
    blobSize += r.constants.size();
    std::fwrite(r.events.data(), sizeof(Event), r.events.size(), events);
    return true;
}
VKAPI_ATTR VkResult VKAPI_CALL queuePresent(VkQueue q, const VkPresentInfoKHR* i) {
    static const double period = setting("SOTR_VISIBILITY_PERIOD", 2), start = setting("SOTR_VISIBILITY_START", 0);
    static const uint32_t length = uint32_t(setting("SOTR_VISIBILITY_FRAMES", 8));
    static const auto origin = Clock::now();
    const auto r = next.QueuePresentKHR(q, i);
    std::lock_guard guard(mutex);
    const auto now = Clock::now();
    const auto f = ++frame;
    if (prices) {
        const uint32_t phase = f % 28, swap = f / 28 % 2;
        if (now - origin < std::chrono::duration<double>(start)) probing = Off;
        else if (prices == 1) probing = Plain + f / turn % (Modes - Plain);
        else probing = phase < 2 ? Queries : phase < 8 ? Off : (phase < 18) == !swap ? Keep : Skip;
        if (f % 240 == 0) {
            std::fprintf(text, "BURST frame %u at %.3f clock 0\n", f, std::chrono::duration<double>(now - origin).count());
            std::fflush(events); std::fflush(text);
        }
    } else
    if (f < burstEnd) probing = 1 + (f - burstStart) / 2 % 2;
    else if (probing) {
        probing = 0;
        std::fflush(events); std::fflush(blob); std::fflush(bounds); std::fflush(text);
    } else if (now >= nextBurst && now - origin >= std::chrono::duration<double>(start)) {
        nextBurst = now + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(period));
        burstStart = f;
        burstEnd = f + length;
        measured.clear(); // Streaming reuses buffer ranges.
        probing = 1 + (f - burstStart) / 2 % 2;
        std::fprintf(text, "BURST frame %u at %.3f clock %.6f\n", f, std::chrono::duration<double>(now - origin).count(),
                     std::chrono::duration<double>(now.time_since_epoch()).count());
    }
    std::erase_if(pending, [&](auto& p) {
        if (f < p->frame + 3) return false;
        if (!collect(*p) && f < p->frame + 60) return false;
        retire(*p);
        return true;
    });
    if (prices == 2 && f % 28 == 7) seen.store(std::make_shared<const Seen>(std::move(learning))), learning = {};
    return r;
}
} // namespace

bool visibilityWanted() { return folder && *folder; }

void installVisibility(const Device& d) {
    if (!visibilityWanted()) return;
    gpu = d;
    prices = int(setting("SOTR_VISIBILITY_PRICE", 0));
    const std::string root = folder;
    mkdir(folder, 0755);
    mkdir((root + "/spirv").c_str(), 0755);
    text = std::fopen((root + "/index.txt").c_str(), "w");
    events = std::fopen((root + "/events.bin").c_str(), "wb");
    mkdir((root + "/depth").c_str(), 0755);
    blob = std::fopen((root + "/constants.bin").c_str(), "wb");
    bounds = std::fopen((root + "/bounds.bin").c_str(), "wb");
    if (!text || !events || !blob || !bounds) {
        std::fprintf(stderr, "[SOTR] Visibility probe: cannot write %s\n", folder);
        return;
    }
#define X(name) next.name = vk##name;
    EACH(X)
#undef X
#define HOOK(name, fn) vk##name = fn;
    HOOK(CreateShaderModule, createShaderModule)
    HOOK(CreateGraphicsPipelines, createGraphicsPipelines)
    HOOK(CreateComputePipelines, createComputePipelines)
    HOOK(CreateRenderPass, createRenderPass)
    HOOK(CreateFramebuffer, createFramebuffer)
    HOOK(CreateImage, createImage)
    HOOK(CreateImageView, createImageView)
    HOOK(BeginCommandBuffer, beginCommandBuffer)
    HOOK(EndCommandBuffer, endCommandBuffer)
    HOOK(CmdBeginRenderPass, cmdBeginRenderPass)
    HOOK(CmdEndRenderPass, cmdEndRenderPass)
    HOOK(CmdBindPipeline, cmdBindPipeline)
    HOOK(CmdDraw, cmdDraw)
    HOOK(CmdDrawIndexed, cmdDrawIndexed)
    HOOK(CmdDispatch, cmdDispatch)
    HOOK(CmdBeginQuery, cmdBeginQuery)
    HOOK(CmdEndQuery, cmdEndQuery)
    HOOK(CmdBindVertexBuffers, cmdBindVertexBuffers)
    HOOK(CmdBindIndexBuffer, cmdBindIndexBuffer)
    HOOK(CmdSetViewport, cmdSetViewport)
    HOOK(CmdSetScissor, cmdSetScissor)
    HOOK(CmdExecuteCommands, cmdExecuteCommands)
    HOOK(CmdDrawIndirect, cmdDrawIndirect)
    HOOK(CmdDrawIndexedIndirect, cmdDrawIndexedIndirect)
    HOOK(CmdDispatchIndirect, cmdDispatchIndirect)
    HOOK(CmdBindDescriptorSets, cmdBindDescriptorSets)
    HOOK(CmdPushConstants, cmdPushConstants)
    HOOK(AllocateMemory, allocateMemory)
    HOOK(FreeMemory, freeMemory)
    HOOK(MapMemory, mapMemory)
    HOOK(UnmapMemory, unmapMemory)
    HOOK(CreateBuffer, createBuffer)
    HOOK(DestroyBuffer, destroyBuffer)
    HOOK(BindBufferMemory, bindBufferMemory)
    HOOK(QueueSubmit, queueSubmit)
    HOOK(QueuePresentKHR, queuePresent)
#undef HOOK
    VkPhysicalDeviceMemoryProperties heaps;
    vkGetPhysicalDeviceMemoryProperties(gpu.physical, &heaps);
    for (uint32_t i = 0; i < heaps.memoryTypeCount; ++i) {
        const auto& t = heaps.memoryTypes[i];
        constexpr VkMemoryPropertyFlags device = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        if (t.propertyFlags == device) deviceTypes |= 1u << i;
        if (t.propertyFlags == (device | host) && visibleMemory == UINT32_MAX && heaps.memoryHeaps[t.heapIndex].size > 1u << 30) visibleMemory = i;
        if (t.propertyFlags == (host | VK_MEMORY_PROPERTY_HOST_CACHED_BIT)) cachedMemory = i;
    }
    std::thread(measureMeshes).detach();
    if (vkCmdBeginConditionalRenderingEXT && visibleMemory != UINT32_MAX) {
        VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        info.size = 65536;
        info.usage = VK_BUFFER_USAGE_CONDITIONAL_RENDERING_BIT_EXT;
        VkMemoryRequirements needs;
        VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        VkDeviceMemory where{};
        void* data{};
        if (next.CreateBuffer(gpu.device, &info, nullptr, &always) == VK_SUCCESS) {
            vkGetBufferMemoryRequirements(gpu.device, always, &needs);
            alloc.allocationSize = needs.size;
            alloc.memoryTypeIndex = visibleMemory;
            if (next.AllocateMemory(gpu.device, &alloc, nullptr, &where) || next.BindBufferMemory(gpu.device, always, where, 0) ||
                next.MapMemory(gpu.device, where, 0, VK_WHOLE_SIZE, 0, &data)) always = {};
            else std::fill_n(static_cast<uint32_t*>(data), 16384, 1u);
        }
    }
    std::fprintf(text, "PREDICATES %d\n", always != VK_NULL_HANDLE);
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(gpu.physical, &props);
    std::fprintf(text, "EVENT %zu PERIOD %f\n", sizeof(Event), props.limits.timestampPeriod);
    std::fprintf(stderr, "[SOTR] Visibility probe: %s\n", folder);
}
// Commands the layer itself has no interest in still need to reach the probe.
PFN_vkVoidFunction visibilityProc(const char* n) {
    if (!text) return nullptr;
#define DIRECT(name) if (!std::strcmp(n, "vk" #name)) return reinterpret_cast<PFN_vkVoidFunction>(vk##name);
    DIRECT(CmdBindVertexBuffers) DIRECT(CmdBindIndexBuffer) DIRECT(CmdSetViewport) DIRECT(CmdSetScissor)
    DIRECT(CmdExecuteCommands) DIRECT(CmdDispatchIndirect)
    DIRECT(CmdPushConstants) DIRECT(AllocateMemory) DIRECT(FreeMemory)
#undef DIRECT
    if (std::strstr(n, "Rendering") || std::strstr(n, "RenderPass2") || std::strstr(n, "BindBufferMemory2") || std::strstr(n, "MapMemory") || std::strstr(n, "Conditional") || std::strstr(n,"Submit2"))
        std::fprintf(text, "PROC %s\n", n);
    return nullptr;
}
} // namespace sotr
