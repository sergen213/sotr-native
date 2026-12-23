#include "geometry.hpp"
#include "mesh_bounds.comp.h"
#include "mesh_check.comp.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <unordered_set>

namespace sotr {
static_assert(sizeof(MeshKey) == 96); // Compared and hashed as bytes: no padding.
bool MeshKey::operator==(const MeshKey& o) const { return !std::memcmp(this, &o, sizeof(*this)); }

namespace {
constexpr VkDeviceSize page = 4096;
struct Written {
    VkDeviceSize size;
    uint64_t created;
    std::vector<uint64_t> pages; // Empty until the first write after creation.
};
std::shared_mutex writtenMutex;
std::unordered_map<VkBuffer, Written> written;
} // namespace

void rememberGeometryBuffer(VkBuffer buffer, VkDeviceSize size) {
    std::unique_lock guard(writtenMutex);
    written[buffer] = {size, casterFrame(), {}};
}
void forgetGeometryBuffer(VkBuffer buffer) {
    std::unique_lock guard(writtenMutex);
    written.erase(buffer);
}
void noteBufferWrite(VkBuffer buffer, VkDeviceSize offset, VkDeviceSize size) {
    std::unique_lock guard(writtenMutex);
    auto it = written.find(buffer);
    if (it == written.end() || offset >= it->second.size) return;
    auto& w = it->second;
    size = std::min(size, w.size - offset);
    if (!size) return;
    if (w.pages.empty()) w.pages.assign((w.size + page - 1) / page, w.created);
    std::fill(w.pages.begin() + offset / page, w.pages.begin() + (offset + size - 1) / page + 1, casterFrame());
}
uint64_t lastBufferWrite(VkBuffer buffer, VkDeviceSize offset, VkDeviceSize size) {
    std::shared_lock guard(writtenMutex);
    auto it = written.find(buffer);
    if (it == written.end() || !size || offset >= it->second.size || size > it->second.size - offset) return UINT64_MAX;
    const auto& w = it->second;
    if (w.pages.empty()) return w.created;
    return *std::max_element(w.pages.begin() + offset / page, w.pages.begin() + (offset + size - 1) / page + 1);
}

namespace {
constexpr VkDeviceSize alignment = 256, triangleBytes = 48;
constexpr uint32_t maxTriangles = 196'608, checkSlots = 64;
constexpr uint32_t copiedTriangles = 262'144; // Per batch.
// Recording order is not submission order. A capture may only be trusted once
// the last upload into its source is this many frames old.
constexpr uint64_t settled = 3;
// No command buffer that can still reference a structure is older than this.
constexpr uint64_t retirement = 16;
constexpr uint64_t recheck = 600;
// A tile that has not changed for this long is worth a structure that builds
// three times slower and traces twice as fast.
constexpr uint64_t steady = 30;
// Frames in a row that a cascade must have drawn an object at one World before
// it joins a tile. Doubles whenever the object drops out.
constexpr uint32_t shortestRest = 8, longestRest = 1024;

struct KeyHash {
    size_t operator()(const MeshKey& key) const { return mix(&key, sizeof(key)); }
};
class Arena {
    std::map<VkDeviceSize, VkDeviceSize> holes;
public:
    VkDeviceSize free = 0;
    void reset(VkDeviceSize offset, VkDeviceSize size) {
        holes.clear();
        free = size;
        if (size) holes[offset] = size;
    }
    VkDeviceSize take(VkDeviceSize size) { // Zero is never a valid offset.
        for (auto it = holes.begin(); it != holes.end(); ++it) {
            if (it->second < size) continue;
            const auto [offset, room] = *it;
            holes.erase(it);
            if (room > size) holes[offset + size] = room - size;
            free -= size;
            return offset;
        }
        return 0;
    }
    void give(VkDeviceSize offset, VkDeviceSize size) {
        if (!size) return;
        free += size;
        auto next = holes.lower_bound(offset);
        if (next != holes.end() && offset + size == next->first) {
            size += next->second;
            next = holes.erase(next);
        }
        if (next != holes.begin()) {
            auto before = std::prev(next);
            if (before->first + before->second == offset) {
                before->second += size;
                return;
            }
        }
        holes[offset] = size;
    }
};
struct Offer {
    MeshKey key;
    Affine fromClip;
    VkDeviceSize vertices;
    uint32_t triangles;
};
struct Contents { // Which meshes a tile holds, in any order.
    uint64_t sum{};
    uint32_t count{};
    bool operator==(const Contents&) const = default;
};
struct Structure {
    VkAccelerationStructureKHR handle{};
    VkDeviceAddress reference{};
    VkDeviceSize offset{}, bytes{};
};
struct Tile : Structure {
    Contents built, now;
    // Built in the light clip space of that frame, like the captured streams.
    Affine toWorld{};
    uint64_t seen{}, changed{};
    bool optimized{};
    std::vector<uint32_t> members; // This frame's placements.
};
struct Build {
    uint64_t tile;
    Contents contents;
    VkAccelerationStructureKHR target;
    std::vector<VkAccelerationStructureGeometryKHR> geometries;
    std::vector<VkAccelerationStructureBuildRangeInfoKHR> ranges;
    VkDeviceSize work;
    Affine toWorld;
};
struct Retired {
    uint64_t frame;
    VkAccelerationStructureKHR handle;
    VkDeviceSize offset, bytes;
};
struct Check {
    MeshKey key;
    uint64_t id;
};
struct BoxPush {
    VkDeviceAddress mesh, box;
    uint32_t vertices, zero;
};
struct CheckPush {
    float row[3][4];
    VkDeviceAddress cached, fresh, failures;
    uint32_t vertices, serial;
};
static_assert(sizeof(CheckPush) == 80);
struct Meshes {
    VkDevice device{};
    MeshRegion region;
    Arena arena;
    std::unordered_map<MeshKey, CachedMesh, KeyHash> entries;
    std::unordered_set<MeshKey, KeyHash> rejected;
    std::unordered_map<uint64_t, Tile> tiles;
    struct Rest {
        uint64_t first, last, axes, tile;
        uint32_t needed;
        bool member;
        double at[2], reach[2]; // The box in the light's axes, in cascade half widths.
    };
    std::unordered_map<uint64_t, Rest> rests[shadowCascades];
    struct { uint64_t now, before; } drawn[shadowCascades]{}; // The layer's own last two frames.
    std::vector<Offer> offers;
    std::vector<Retired> retired;
    std::vector<Build> builds;
    std::vector<VkTransformMatrixKHR> transforms;
    // One tile at a time gets its better structure: built, measured on the
    // GPU, then copied into exactly as much memory as it needs.
    Build upgrade{};
    Structure loose{};
    enum { Idle, Scheduled, Measuring } stage{};
    VkQueryPool size{};
    VkEvent measured{};
    VkPipelineLayout checkLayout{};
    VkPipeline check{}, bounds{};
    // One batch of new meshes waits for its boxes. Until then they are captured.
    std::vector<MeshKey> unbounded;
    VkEvent boxed{};
    const int32_t* boxes{};
    VkBuffer failures{};
    VkDeviceMemory failureMemory{};
    VkDeviceAddress failureAddress{};
    const uint32_t* failed{};
    Check checks[checkSlots]{};
    uint32_t serial{};
    CheckPush queued{};
    uint64_t checkFrame{}, nextMesh{}, triangles{};
    uint64_t stale{}, evicted{}, mismatches{}, checksDone{}, rebuilt{}, rebuiltTriangles{}, upgraded{};
} meshes;

VkDeviceSize alignUp(VkDeviceSize n, VkDeviceSize a) { return (n + a - 1) & ~(a - 1); }
VkDeviceAddress bufferAddress(VkDevice device, VkBuffer buffer) {
    VkBufferDeviceAddressInfo info{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, nullptr, buffer};
    return vkGetBufferDeviceAddress ? vkGetBufferDeviceAddress(device, &info) : vkGetBufferDeviceAddressKHR(device, &info);
}
void retire(Structure& s, uint64_t frame) {
    if (s.handle) meshes.retired.push_back({frame, s.handle, s.offset, s.bytes});
    s = {};
}
void retire(const CachedMesh& m, uint64_t frame) {
    meshes.retired.push_back({std::max(frame, m.used), {}, m.vertices, m.vertexBytes});
    meshes.triangles -= m.triangles;
}
void dropTiles(uint64_t frame, uint64_t idle) {
    std::erase_if(meshes.tiles, [&](auto& entry) {
        if (entry.second.seen + idle >= frame) return false;
        retire(entry.second, frame);
        return true;
    });
}
// Nothing reclaimed here is free before its retirement: it makes room for later.
void reclaim(uint64_t frame) {
    dropTiles(frame, 8);
    std::erase_if(meshes.entries, [&](const auto& entry) {
        if (entry.second.used + 300 >= frame) return false;
        retire(entry.second, frame);
        ++meshes.evicted;
        return true;
    });
}
VkDeviceSize reserve(VkDeviceSize size, uint64_t frame) {
    const auto offset = meshes.arena.take(size);
    if (!offset) reclaim(frame);
    return offset;
}
bool create(Structure& out, VkDeviceSize size, uint64_t frame) {
    const auto bytes = alignUp(size, alignment);
    VkAccelerationStructureCreateInfoKHR info{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
    info.buffer = meshes.region.buffer;
    info.offset = reserve(bytes, frame);
    info.size = bytes;
    info.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    if (!info.offset) return false;
    VkAccelerationStructureKHR handle;
    if (vkCreateAccelerationStructureKHR(meshes.device, &info, nullptr, &handle) != VK_SUCCESS) {
        meshes.arena.give(info.offset, bytes);
        return false;
    }
    VkAccelerationStructureDeviceAddressInfoKHR ref{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR, nullptr, handle};
    out = {handle, vkGetAccelerationStructureDeviceAddressKHR(meshes.device, &ref), info.offset, bytes};
    return true;
}
bool createChecks() {
    const auto device = meshes.device;
    const VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(CheckPush)};
    VkPipelineLayoutCreateInfo layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layout.pushConstantRangeCount = 1;
    layout.pPushConstantRanges = &range;
    if (vkCreatePipelineLayout(device, &layout, nullptr, &meshes.checkLayout) != VK_SUCCESS) return false;
    auto compile = [&](const auto& code, VkPipeline& pipeline) {
        VkShaderModuleCreateInfo module{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        module.codeSize = sizeof(code);
        module.pCode = code;
        VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        ci.layout = meshes.checkLayout;
        ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        ci.stage.pName = "main";
        if (vkCreateShaderModule(device, &module, nullptr, &ci.stage.module) != VK_SUCCESS) return false;
        const auto result = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &ci, nullptr, &pipeline);
        vkDestroyShaderModule(device, ci.stage.module, nullptr);
        return result == VK_SUCCESS;
    };
    if (!compile(mesh_check, meshes.check) || !compile(mesh_bounds, meshes.bounds)) return false;
    VkBufferCreateInfo b{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    b.size = checkSlots * sizeof(uint32_t) + boxBytes;
    b.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    if (vkCreateBuffer(device, &b, nullptr, &meshes.failures) != VK_SUCCESS) return false;
    return true;
}
bool mapFailures(const VkPhysicalDeviceMemoryProperties& memory) {
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(meshes.device, meshes.failures, &req);
    constexpr auto host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    VkMemoryAllocateFlagsInfo flags{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};
    flags.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
    VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &flags, req.size, 0};
    // The host polls this every frame, so prefer cached system memory.
    for (auto wanted : {host | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, host})
        for (uint32_t i = 0; i < memory.memoryTypeCount; ++i) {
            if (!(req.memoryTypeBits & (1u << i)) || (memory.memoryTypes[i].propertyFlags & wanted) != VkMemoryPropertyFlags(wanted)) continue;
            alloc.memoryTypeIndex = i;
            if (vkAllocateMemory(meshes.device, &alloc, nullptr, &meshes.failureMemory) != VK_SUCCESS) return false;
            void* data;
            if (vkBindBufferMemory(meshes.device, meshes.failures, meshes.failureMemory, 0) != VK_SUCCESS ||
                vkMapMemory(meshes.device, meshes.failureMemory, 0, VK_WHOLE_SIZE, 0, &data) != VK_SUCCESS) return false;
            std::memset(data, 0, checkSlots * sizeof(uint32_t));
            meshes.failed = static_cast<const uint32_t*>(data);
            meshes.boxes = reinterpret_cast<const int32_t*>(meshes.failed + checkSlots);
            meshes.failureAddress = bufferAddress(meshes.device, meshes.failures);
            return true;
        }
    return false;
}
constexpr VkBuildAccelerationStructureFlagsKHR quick = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR;
constexpr VkBuildAccelerationStructureFlagsKHR thorough = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR |
                                                          VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_COMPACTION_BIT_KHR;
VkAccelerationStructureBuildGeometryInfoKHR describe(const Build& b, VkBuildAccelerationStructureFlagsKHR flags, VkDeviceSize scratch) {
    VkAccelerationStructureBuildGeometryInfoKHR info{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
    info.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    info.flags = flags;
    info.geometryCount = uint32_t(b.geometries.size());
    info.pGeometries = b.geometries.data();
    info.dstAccelerationStructure = b.target;
    info.scratchData.deviceAddress = alignUp(meshes.region.address + meshes.region.scratch, meshes.region.scratchAlignment) + scratch;
    return info;
}
VkDeviceSize scratchRoom() { return meshes.region.scratchBytes - (meshes.region.scratchAlignment - 1); }
// Reference the tile's meshes, each with its own transform into the tile's space.
uint32_t fill(Build& b, const std::vector<uint32_t>& members, const std::vector<Placement>& placements, const Affine& light) {
    uint32_t triangles = 0;
    b.geometries.reserve(members.size());
    b.ranges.reserve(members.size());
    for (auto index : members) {
        const auto& p = placements[index];
        Affine world;
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 4; ++j) world.m[i][j] = p.world[4 * j + i];
        const auto placed = compose(compose(light, world), p.fromClip);
        VkTransformMatrixKHR t;
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 4; ++j) t.matrix[i][j] = float(placed.m[i][j]);
        VkAccelerationStructureGeometryKHR g{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
        g.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
        g.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
        auto& data = g.geometry.triangles;
        data = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR};
        data.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
        data.vertexData.deviceAddress = meshes.region.address + p.vertices;
        data.vertexStride = triangleBytes / 3;
        data.maxVertex = 3 * p.triangles - 1;
        data.indexType = VK_INDEX_TYPE_NONE_KHR;
        data.transformData.deviceAddress = meshes.region.address + meshes.region.transforms + meshes.transforms.size() * sizeof(t);
        meshes.transforms.push_back(t);
        b.geometries.push_back(g);
        b.ranges.push_back({p.triangles, 0, 0, 0});
        triangles += p.triangles;
    }
    return triangles;
}
VkAccelerationStructureBuildSizesInfoKHR sizesOf(const Build& b, VkBuildAccelerationStructureFlagsKHR flags) {
    std::vector<uint32_t> counts;
    counts.reserve(b.ranges.size());
    for (const auto& r : b.ranges) counts.push_back(r.primitiveCount);
    const auto info = describe(b, flags, 0);
    VkAccelerationStructureBuildSizesInfoKHR need{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
    vkGetAccelerationStructureBuildSizesKHR(meshes.device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &info, counts.data(), &need);
    return need;
}
void rollBack(const Build& b) { meshes.transforms.resize(meshes.transforms.size() - b.ranges.size()); }
void scheduleUpgrade(uint64_t id, const Tile& tile, uint64_t frame, const std::vector<Placement>& placements,
                     const Affine& light, const Affine& toWorld) {
    uint32_t triangles = 0;
    for (auto i : tile.members) triangles += placements[i].triangles;
    if (triangles > maxTriangles || meshes.transforms.size() + tile.members.size() > maxPlacements) return;
    Build b{id, tile.now, {}, {}, {}, {}, toWorld};
    fill(b, tile.members, placements, light);
    const auto need = sizesOf(b, thorough);
    // The spare room belongs to tiles that have no structure at all.
    if (need.buildScratchSize > scratchRoom() || meshes.arena.free < meshes.region.arenaBytes / 4 ||
        !create(meshes.loose, need.accelerationStructureSize, frame)) return rollBack(b);
    b.target = meshes.loose.handle;
    b.work = need.buildScratchSize;
    meshes.upgrade = std::move(b);
    meshes.stage = Meshes::Scheduled;
}
void finishUpgrade(VkCommandBuffer cb, uint64_t frame) {
    if (meshes.stage != Meshes::Measuring || vkGetEventStatus(meshes.device, meshes.measured) != VK_EVENT_SET) return;
    VkDeviceSize size;
    if (vkGetQueryPoolResults(meshes.device, meshes.size, 0, 1, sizeof(size), &size, sizeof(size), VK_QUERY_RESULT_64_BIT) != VK_SUCCESS) return;
    auto wanted = [&] {
        const auto it = meshes.tiles.find(meshes.upgrade.tile);
        return it != meshes.tiles.end() && it->second.built == meshes.upgrade.contents && !it->second.optimized ? &it->second : nullptr;
    };
    Structure compact;
    // Finding room can drop idle tiles, this one included.
    const bool made = wanted() && create(compact, size, frame);
    auto* tile = wanted();
    if (made && !tile) retire(compact, frame);
    if (made && tile) {
        VkCopyAccelerationStructureInfoKHR copy{VK_STRUCTURE_TYPE_COPY_ACCELERATION_STRUCTURE_INFO_KHR};
        copy.src = meshes.loose.handle;
        copy.dst = compact.handle;
        copy.mode = VK_COPY_ACCELERATION_STRUCTURE_MODE_COMPACT_KHR;
        vkCmdCopyAccelerationStructureKHR(cb, &copy);
        // This frame's instances still name the old structure.
        retire(*tile, frame);
        static_cast<Structure&>(*tile) = compact;
        tile->toWorld = meshes.upgrade.toWorld;
        tile->optimized = true;
        ++meshes.upgraded;
    }
    retire(meshes.loose, frame);
    meshes.upgrade = {};
    meshes.stage = Meshes::Idle;
}
void readBoxes() {
    if (meshes.unbounded.empty() || vkGetEventStatus(meshes.device, meshes.boxed) != VK_EVENT_SET) return;
    for (size_t i = 0; i < meshes.unbounded.size(); ++i) {
        const auto it = meshes.entries.find(meshes.unbounded[i]);
        if (it == meshes.entries.end()) continue;
        auto& m = it->second;
        m.bounded = true;
        for (int k = 0; k < 3; ++k) {
            float end[2];
            for (int e = 0; e < 2; ++e) {
                auto bits = meshes.boxes[6 * i + 3 * e + k];
                bits ^= (bits >> 31) & 0x7fffffff;
                std::memcpy(&end[e], &bits, sizeof(bits));
            }
            m.center[k] = 0.5f * (end[0] + end[1]);
            m.extent[k] = 0.5f * (end[1] - end[0]);
            m.bounded = m.bounded && std::isfinite(m.center[k]) && m.extent[k] >= 0;
        }
    }
    meshes.unbounded.clear();
}
void copyOffers(VkCommandBuffer cb, uint64_t frame) {
    std::vector<VkBufferCopy> copies;
    std::vector<BoxPush> boxes;
    uint32_t copied = 0;
    for (const auto& offer : meshes.offers) {
        if (copies.size() == batchMeshes) break;
        if (copied + offer.triangles > copiedTriangles || meshes.entries.contains(offer.key)) continue;
        const auto bytes = offer.triangles * triangleBytes;
        CachedMesh m;
        m.vertexBytes = alignUp(bytes, alignment);
        m.vertices = reserve(m.vertexBytes, frame);
        if (!m.vertices) break;
        m.id = ++meshes.nextMesh;
        m.captured = m.used = frame;
        m.triangles = offer.triangles;
        m.fromClip = offer.fromClip;
        boxes.push_back({meshes.region.address + m.vertices, meshes.region.address + meshes.region.boxes + copies.size() * 24,
                         3 * offer.triangles, 0});
        copies.push_back({offer.vertices, m.vertices, bytes});
        copied += m.triangles;
        meshes.triangles += m.triangles;
        meshes.entries.emplace(offer.key, m);
        meshes.unbounded.push_back(offer.key);
    }
    meshes.offers.clear();
    if (copies.empty()) return;
    auto wait = [cb](VkPipelineStageFlags from, VkAccessFlags writes, VkPipelineStageFlags to, VkAccessFlags reads) {
        const VkMemoryBarrier b{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, writes, reads};
        vkCmdPipelineBarrier(cb, from, to, 0, 1, &b, 0, nullptr, 0, nullptr);
    };
    constexpr auto transfer = VK_PIPELINE_STAGE_TRANSFER_BIT, compute = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    std::vector<int32_t> empty(6 * copies.size());
    for (size_t i = 0; i < empty.size(); ++i) empty[i] = i % 6 < 3 ? INT32_MAX : INT32_MIN;
    const auto bytes = empty.size() * sizeof(empty[0]);
    vkCmdCopyBuffer(cb, meshes.region.buffer, meshes.region.buffer, uint32_t(copies.size()), copies.data());
    vkCmdUpdateBuffer(cb, meshes.region.buffer, meshes.region.boxes, bytes, empty.data());
    wait(transfer, VK_ACCESS_TRANSFER_WRITE_BIT, compute, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, meshes.bounds);
    for (const auto& box : boxes) {
        vkCmdPushConstants(cb, meshes.checkLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(box), &box);
        vkCmdDispatch(cb, (box.vertices + 63) / 64, 1, 1);
    }
    wait(compute, VK_ACCESS_SHADER_WRITE_BIT, transfer, VK_ACCESS_TRANSFER_READ_BIT);
    const VkBufferCopy result{meshes.region.boxes, checkSlots * sizeof(uint32_t), bytes};
    vkCmdCopyBuffer(cb, meshes.region.buffer, meshes.failures, 1, &result);
    wait(transfer, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);
    vkResetEvent(meshes.device, meshes.boxed);
    vkCmdSetEvent(cb, meshes.boxed, transfer);
}
} // namespace

VkDeviceSize meshCacheBytes(VkDeviceSize heap, bool shared) {
    // A new structure takes about 210 bytes per triangle, an optimized one 70. The
    // largest crowd scene draws 1.25 million static ones.
    const auto bytes = std::min<VkDeviceSize>(448ull << 20, heap / (shared ? 512 : 54)) & ~(alignment - 1);
    return bytes < (24ull << 20) ? 0 : bytes;
}
void configureMeshes(VkDevice device, VkPhysicalDevice physical, const MeshRegion& region) {
    destroyMeshes();
    if (!region.arenaBytes) return;
    meshes.device = device;
    meshes.region = region;
    meshes.arena.reset(region.arena, region.arenaBytes);
    VkPhysicalDeviceMemoryProperties memory;
    vkGetPhysicalDeviceMemoryProperties(physical, &memory);
    VkQueryPoolCreateInfo q{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    q.queryType = VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR;
    q.queryCount = 1;
    VkEventCreateInfo event{VK_STRUCTURE_TYPE_EVENT_CREATE_INFO};
    if (vkCreateQueryPool(device, &q, nullptr, &meshes.size) != VK_SUCCESS ||
        vkCreateEvent(device, &event, nullptr, &meshes.measured) != VK_SUCCESS ||
        vkCreateEvent(device, &event, nullptr, &meshes.boxed) != VK_SUCCESS || !createChecks() || !mapFailures(memory)) {
        std::fprintf(stderr, "[SOTR] shadow mesh cache unavailable\n");
        destroyMeshes();
    }
}
CachedMesh* findMesh(const RigidDraw& draw, uint64_t frame) {
    auto it = meshes.entries.find(draw.key);
    if (it == meshes.entries.end()) return nullptr;
    auto& m = it->second;
    if (draw.written >= m.captured || m.captured - draw.written < settled) {
        retire(m, frame);
        meshes.entries.erase(it);
        ++meshes.stale;
        return nullptr;
    }
    m.used = std::max(m.used, frame);
    return m.bounded ? &m : nullptr;
}
static bool firstToClip(const RigidDraw& draw, Affine& out) {
    float world[4][4];
    std::memcpy(world, draw.world.front().data(), sizeof(world));
    return objectToClip(draw.view.light, draw.view.camera, world, out);
}
Place place(const CachedMesh& mesh, const RigidDraw& draw, uint32_t instance, uint32_t layer, uint64_t frame, Placement& out) {
    auto& drawn = meshes.drawn[layer];
    if (drawn.now != frame) drawn = {frame, drawn.now};
    const auto& world = draw.world[instance];
    const auto identity = mix(&mesh.id, sizeof(mesh.id), draw.placement[instance]);
    auto& rest = meshes.rests[layer][identity];
    const auto& light = draw.view.light;
    if (!rest.needed || rest.axes != draw.axes) {
        Affine placed;
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 4; ++j) placed.m[i][j] = world[4 * j + i];
        placed = compose(placed, mesh.fromClip);
        for (int k = 0; k < 2; ++k) {
            rest.at[k] = rest.reach[k] = 0;
            for (int j = 0; j < 4; ++j) {
                const double m = light[0][k] * placed.m[0][j] + light[1][k] * placed.m[1][j] + light[2][k] * placed.m[2][j];
                rest.at[k] += j < 3 ? m * mesh.center[j] : m;
                if (j < 3) rest.reach[k] += std::abs(m) * mesh.extent[j];
            }
        }
        // Tiles are fixed in the world, so the moving camera does not reshuffle
        // them. Four span the cascade: larger ones change more often while it moves,
        // smaller ones overlap and slow the rays. Large meshes get wider tiles, as
        // one of them would ruin the structure of the small ones around it.
        const double size = std::max({4 * rest.reach[0], 4 * rest.reach[1], 1.0});
        const int level = std::min(15, int(std::ceil(std::log2(size))));
        rest.tile = uint64_t(layer + 1) << 4 | uint64_t(level);
        for (int k = 0; k < 2; ++k)
            rest.tile = rest.tile << 28 | (uint64_t(int64_t(std::floor(std::ldexp(rest.at[k], 1 - level)))) & 0xfffffff);
        if (!rest.needed) rest.needed = shortestRest;
        rest.axes = draw.axes;
        rest.first = rest.last = frame;
        rest.member = false;
    }
    if (rest.last < drawn.before) {
        rest.first = frame;
        rest.member = false;
        rest.needed = std::min(2 * rest.needed, longestRest);
    }
    rest.last = frame;
    for (int k = 0; k < 2; ++k) {
        const auto* eye = draw.view.camera;
        const double camera = light[3][k] - light[0][k] * eye[0] - light[1][k] * eye[1] - light[2][k] * eye[2];
        if (std::abs(rest.at[k] + camera) - rest.reach[k] > 4) return Place::Outside; // As in the capture shader.
    }
    // A tile takes new members only now and then, all at once. The far cascade
    // sees every other frame, hence the halved count.
    if (!rest.member && rest.first + rest.needed <= frame) rest.member = (frame / 2 + rest.tile) % 16 == 0;
    if (!rest.member) return Place::Restless;
    out = {identity, rest.tile, mesh.vertices, mesh.triangles, world, mesh.fromClip};
    return Place::Tile;
}
bool offerMesh(const RigidDraw& draw, uint64_t frame, VkDeviceSize vertices, uint32_t triangles) {
    if (!meshes.device || !meshes.unbounded.empty() || triangles > maxTriangles || draw.written >= frame || frame - draw.written < settled ||
        meshes.entries.contains(draw.key) || meshes.rejected.contains(draw.key)) return false;
    Offer offer{draw.key, {}, vertices, triangles};
    Affine toClip;
    if (!firstToClip(draw, toClip) || !invert(toClip, offer.fromClip)) return false;
    meshes.offers.push_back(offer);
    return true;
}
bool wantsCheck(const CachedMesh& m, uint64_t frame) {
    return meshes.checkFrame < frame && (!m.checked || m.checked + recheck < frame);
}
bool checkMesh(const RigidDraw& draw, CachedMesh& m, VkDeviceSize fresh, uint64_t frame) {
    Affine toFresh;
    if (!firstToClip(draw, toFresh)) return false;
    toFresh = compose(toFresh, m.fromClip);
    meshes.checkFrame = m.checked = frame;
    if (!++meshes.serial) ++meshes.serial;
    meshes.checks[meshes.serial % checkSlots] = {draw.key, m.id};
    auto& p = meshes.queued;
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 4; ++j) p.row[i][j] = float(toFresh.m[i][j]);
    p.cached = meshes.region.address + m.vertices;
    p.fresh = meshes.region.address + fresh;
    p.failures = meshes.failureAddress;
    p.vertices = 3 * m.triangles;
    p.serial = meshes.serial;
    return true;
}
bool mergeMeshes(uint32_t layer, const LightView& view, uint64_t frame, const std::vector<Placement>& placements,
                 std::vector<VkAccelerationStructureInstanceKHR>& instances) {
    if (placements.empty()) return true;
    static constexpr float identity[4][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}, {0, 0, 0, 1}};
    Affine light, toWorld;
    if (!objectToClip(view.light, view.camera, identity, light) || !invert(light, toWorld)) return false;
    std::vector<uint64_t> touched;
    for (uint32_t i = 0; i < placements.size(); ++i) {
        const auto id = placements[i].tile;
        auto& tile = meshes.tiles[id];
        if (tile.seen != frame) {
            tile.seen = frame;
            tile.now = {};
            tile.members.clear();
            touched.push_back(id);
        }
        tile.now.sum += placements[i].identity;
        ++tile.now.count;
        tile.members.push_back(i);
    }
    if (touched.size() > maxTiles) return false;
    bool complete = true;
    for (auto id : touched) {
        auto& tile = meshes.tiles[id];
        if (!tile.handle || !(tile.built == tile.now)) {
            if (meshes.transforms.size() + tile.members.size() > maxPlacements) {
                complete = false;
                continue;
            }
            Build b{id, tile.now, {}, {}, {}, {}, toWorld};
            const auto triangles = fill(b, tile.members, placements, light);
            const auto need = sizesOf(b, quick);
            // Refill in place when it fits. Some slack absorbs small changes.
            if (tile.optimized || tile.bytes < need.accelerationStructureSize) {
                Structure larger;
                if (need.buildScratchSize > scratchRoom() || !create(larger, need.accelerationStructureSize * 9 / 8, frame)) {
                    rollBack(b);
                    complete = false;
                    continue;
                }
                retire(tile, frame);
                static_cast<Structure&>(tile) = larger;
                tile.optimized = false;
            }
            b.target = tile.handle;
            b.work = need.buildScratchSize;
            tile.built = {}; // Until the build is recorded.
            tile.changed = frame;
            tile.toWorld = toWorld;
            meshes.builds.push_back(std::move(b));
            meshes.rebuiltTriangles += triangles;
        } else if (meshes.stage == Meshes::Idle && !tile.optimized && tile.changed + steady < frame)
            scheduleUpgrade(id, tile, frame, placements, light, toWorld);
        auto toClip = compose(light, tile.toWorld);
        toClip.m[2][3] += 8.0 * layer;
        VkAccelerationStructureInstanceKHR instance{};
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 4; ++j) instance.transform.matrix[i][j] = float(toClip.m[i][j]);
        instance.instanceCustomIndex = layer;
        instance.mask = 1u << layer;
        // Facing is decided in the structure's own space.
        instance.flags = mirrored(toClip) ? VK_GEOMETRY_INSTANCE_TRIANGLE_FLIP_FACING_BIT_KHR : 0;
        instance.accelerationStructureReference = tile.reference;
        instances.push_back(instance);
    }
    return complete;
}
void copyMeshes(VkCommandBuffer cb, uint64_t frame) {
    if (!meshes.device) return;
    std::erase_if(meshes.retired, [&](const Retired& r) {
        if (r.frame + retirement > frame) return false;
        if (r.handle) vkDestroyAccelerationStructureKHR(meshes.device, r.handle, nullptr);
        meshes.arena.give(r.offset, r.bytes);
        return true;
    });
    for (uint32_t i = 0; i < checkSlots; ++i) {
        const auto serial = __atomic_load_n(&meshes.failed[i], __ATOMIC_RELAXED);
        auto& check = meshes.checks[i];
        // Slot i holds the newest check with this remainder; an older failure is already handled.
        if (!serial || !check.id || meshes.serial - serial >= checkSlots) continue;
        if (auto it = meshes.entries.find(check.key); it != meshes.entries.end() && it->second.id == check.id) {
            retire(it->second, frame);
            meshes.entries.erase(it);
        }
        meshes.rejected.insert(check.key);
        check.id = 0;
        if (++meshes.mismatches <= 8)
            std::fprintf(stderr, "[SOTR] shadow mesh cache: %u indices of shader %016lx changed, no longer cached\n",
                         check.key.count, check.key.shader);
    }
    if (meshes.queued.vertices) {
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, meshes.check);
        vkCmdPushConstants(cb, meshes.checkLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(CheckPush), &meshes.queued);
        vkCmdDispatch(cb, (meshes.queued.vertices + 63) / 64, 1, 1);
        meshes.queued.vertices = 0;
        ++meshes.checksDone;
        const VkMemoryBarrier result{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT};
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &result, 0, nullptr, 0, nullptr);
    }
    dropTiles(frame, 60);
    finishUpgrade(cb, frame);
    readBoxes();
    copyOffers(cb, frame);
    constexpr size_t chunk = 65536 / sizeof(VkTransformMatrixKHR);
    for (size_t i = 0; i < meshes.transforms.size(); i += chunk)
        vkCmdUpdateBuffer(cb, meshes.region.buffer, meshes.region.transforms + i * sizeof(VkTransformMatrixKHR),
                          std::min(chunk, meshes.transforms.size() - i) * sizeof(VkTransformMatrixKHR), &meshes.transforms[i]);
    if (meshes.transforms.empty()) return;
    const VkMemoryBarrier ready{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                         0, 1, &ready, 0, nullptr, 0, nullptr);
}
void buildMeshes(VkCommandBuffer cb) {
    std::vector<VkAccelerationStructureBuildGeometryInfoKHR> infos;
    std::vector<const VkAccelerationStructureBuildRangeInfoKHR*> ranges;
    VkDeviceSize scratch = 0;
    auto flush = [&] {
        if (!infos.empty()) vkCmdBuildAccelerationStructuresKHR(cb, uint32_t(infos.size()), infos.data(), ranges.data());
        infos.clear();
        ranges.clear();
        scratch = 0;
    };
    auto add = [&](const Build& b, VkBuildAccelerationStructureFlagsKHR flags) {
        if (scratch + b.work > scratchRoom()) {
            flush();
            constexpr auto stage = VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
            constexpr auto access = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
            const VkMemoryBarrier reuse{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, access, access};
            vkCmdPipelineBarrier(cb, stage, stage, 0, 1, &reuse, 0, nullptr, 0, nullptr);
        }
        infos.push_back(describe(b, flags, scratch));
        ranges.push_back(b.ranges.data());
        scratch += alignUp(b.work, meshes.region.scratchAlignment);
    };
    for (const auto& b : meshes.builds) {
        add(b, quick);
        if (auto it = meshes.tiles.find(b.tile); it != meshes.tiles.end()) it->second.built = b.contents;
        ++meshes.rebuilt;
    }
    if (meshes.stage == Meshes::Scheduled) add(meshes.upgrade, thorough);
    flush();
    meshes.builds.clear();
    meshes.transforms.clear();
}
void measureMeshes(VkCommandBuffer cb) {
    if (meshes.stage != Meshes::Scheduled) return;
    vkResetEvent(meshes.device, meshes.measured);
    vkCmdResetQueryPool(cb, meshes.size, 0, 1);
    vkCmdWriteAccelerationStructuresPropertiesKHR(cb, 1, &meshes.loose.handle, VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR,
                                                  meshes.size, 0);
    vkCmdSetEvent(cb, meshes.measured, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    meshes.stage = Meshes::Measuring;
}
void resetMeshes() {
    if (const auto frame = casterFrame(); frame % 128 == 0)
        for (auto& rests : meshes.rests)
            std::erase_if(rests, [&](const auto& entry) { return entry.second.last + longestRest < frame; });
    meshes.offers.clear();
    meshes.builds.clear();
    meshes.transforms.clear();
    meshes.queued.vertices = 0;
    if (meshes.stage == Meshes::Scheduled) {
        retire(meshes.loose, casterFrame());
        meshes.upgrade = {};
        meshes.stage = Meshes::Idle;
    }
}
void reportMeshes(uint64_t frame) {
    if (!meshes.device) return;
    size_t fast = 0;
    VkDeviceSize structures = 0;
    for (const auto& [id, t] : meshes.tiles) {
        fast += t.optimized;
        structures += t.bytes;
    }
    std::fprintf(stderr, "[SOTR] shadow mesh cache frame %lu: %zu meshes, %lu triangles; %zu tiles (%zu optimized), %.1f MiB structures; "
                         "%.1f of %.1f MiB used; %lu tiles rebuilt (%lu triangles), %lu optimized, %lu stale, %lu evicted, %lu checks, %lu mismatches\n",
                 frame, meshes.entries.size(), meshes.triangles, meshes.tiles.size(), fast, double(structures) / (1 << 20),
                 double(meshes.region.arenaBytes - meshes.arena.free) / (1 << 20), double(meshes.region.arenaBytes) / (1 << 20),
                 meshes.rebuilt, meshes.rebuiltTriangles, meshes.upgraded, meshes.stale, meshes.evicted, meshes.checksDone, meshes.mismatches);
}
void destroyMeshes() {
    const auto device = meshes.device;
    if (!device) return;
    for (const auto& [id, t] : meshes.tiles)
        if (t.handle) vkDestroyAccelerationStructureKHR(device, t.handle, nullptr);
    for (const auto& r : meshes.retired)
        if (r.handle) vkDestroyAccelerationStructureKHR(device, r.handle, nullptr);
    if (meshes.loose.handle) vkDestroyAccelerationStructureKHR(device, meshes.loose.handle, nullptr);
    if (meshes.size) vkDestroyQueryPool(device, meshes.size, nullptr);
    if (meshes.measured) vkDestroyEvent(device, meshes.measured, nullptr);
    if (meshes.boxed) vkDestroyEvent(device, meshes.boxed, nullptr);
    if (meshes.check) vkDestroyPipeline(device, meshes.check, nullptr);
    if (meshes.bounds) vkDestroyPipeline(device, meshes.bounds, nullptr);
    if (meshes.checkLayout) vkDestroyPipelineLayout(device, meshes.checkLayout, nullptr);
    if (meshes.failures) vkDestroyBuffer(device, meshes.failures, nullptr);
    if (meshes.failureMemory) vkFreeMemory(device, meshes.failureMemory, nullptr);
    meshes = {};
}
} // namespace sotr
