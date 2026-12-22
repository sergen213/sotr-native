#include "geometry.hpp"
#include "mesh_check.comp.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <unordered_set>

namespace sotr {
static_assert(sizeof(MeshKey) == 152); // Compared and hashed as bytes: no padding.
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
constexpr VkDeviceSize alignment = 256;
constexpr uint32_t batchMeshes = 64, batchTriangles = 49'152, checkSlots = 64;
// Recording order is not submission order. A capture may only be trusted once
// the last upload into its source is this many frames old.
constexpr uint64_t settled = 3;
// No command buffer that can still reference a structure is older than this.
constexpr uint64_t retirement = 16;
constexpr uint64_t recheck = 600;
// Merge what a cascade has drawn for this long, and give up on a group that
// has not been drawn completely for that long.
constexpr uint64_t steady = 10;
// Small groups: one mesh that leaves the cascade costs only its neighbours.
constexpr uint32_t minMerged = 4, mergedTriangles = 12'288;

struct KeyHash {
    size_t operator()(const MeshKey& key) const {
        uint64_t words[sizeof(MeshKey) / 8], h = 0x9e3779b97f4a7c15u;
        std::memcpy(words, &key, sizeof(key));
        for (auto w : words) {
            h = (h ^ w) * 0x9e3779b97f4a7c15u;
            h ^= h >> 32;
        }
        return h;
    }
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
struct Item {
    MeshKey key;
    uint32_t cluster{}; // Zero for a single mesh.
    VkAccelerationStructureKHR structure{};
    std::vector<VkAccelerationStructureGeometryKHR> geometries;
    std::vector<VkAccelerationStructureBuildRangeInfoKHR> ranges;
    VkAccelerationStructureBuildGeometryInfoKHR info{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
};
struct Cluster : StoredStructure {
    uint32_t layer{}, present{};
    uint64_t ready{}, complete{};
    double anchor[3]{}; // Keeps the merged coordinates small.
    std::vector<uint64_t> members;
};
struct Member {
    uint32_t cluster{};
    uint64_t first{}, last{};
};
struct Candidate {
    Placement placement;
    uint32_t order;
};
struct Retired {
    uint64_t frame;
    VkAccelerationStructureKHR handle;
    VkDeviceSize offset, bytes, vertices, vertexBytes;
};
struct Check {
    MeshKey key;
    uint64_t captured;
};
struct CheckPush {
    float row[3][4];
    VkDeviceAddress cached, fresh, failures;
    uint32_t vertices, step, serial, zero;
};
static_assert(sizeof(CheckPush) == 88);
struct Meshes {
    VkDevice device{};
    MeshRegion region;
    Arena arena;
    std::unordered_map<MeshKey, CachedMesh, KeyHash> entries;
    std::unordered_set<MeshKey, KeyHash> rejected;
    std::vector<Offer> offers;
    std::vector<Item> batch;
    std::unordered_map<uint32_t, Cluster> clusters;
    std::unordered_map<uint64_t, Member> members[shadowCascades];
    std::vector<Candidate> candidates; // Of one layer.
    uint32_t candidateLayer{}, nextCluster{};
    uint64_t nextMesh{}, merged{};
    std::vector<Retired> retired;
    bool pending{}, fresh{}; // A batch waits for its sizes; its builds are not recorded yet.
    VkQueryPool sizes{};
    VkEvent measured{};
    VkPipelineLayout checkLayout{};
    VkPipeline check{};
    VkBuffer failures{};
    VkDeviceMemory failureMemory{};
    VkDeviceAddress failureAddress{};
    const uint32_t* failed{};
    Check checks[checkSlots]{};
    uint32_t serial{};
    CheckPush queued{};
    uint64_t checkFrame{};
    uint64_t built{}, stale{}, evicted{}, mismatches{}, checksDone{}, triangles{}, structureBytes{}, looseBytes{};
} meshes;

VkDeviceSize alignUp(VkDeviceSize n, VkDeviceSize a) { return (n + a - 1) & ~(a - 1); }
VkDeviceAddress bufferAddress(VkDevice device, VkBuffer buffer) {
    VkBufferDeviceAddressInfo info{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, nullptr, buffer};
    return vkGetBufferDeviceAddress ? vkGetBufferDeviceAddress(device, &info) : vkGetBufferDeviceAddressKHR(device, &info);
}
void retire(const Cluster& c, uint64_t frame) {
    for (auto id : c.members)
        if (auto it = meshes.members[c.layer].find(id); it != meshes.members[c.layer].end()) it->second.cluster = 0;
    meshes.retired.push_back({std::max(frame, c.complete), c.handle, c.offset, c.bytes, 0, 0});
    meshes.structureBytes -= c.bytes;
}
void retire(const CachedMesh& m, uint64_t frame) {
    meshes.retired.push_back({std::max(frame, m.used), m.handle, m.offset, m.bytes, m.vertices, m.vertexBytes});
    meshes.triangles -= m.triangles;
    meshes.structureBytes -= m.bytes;
}
// Nothing reclaimed here is free before its retirement: it makes room for later.
void reclaim(uint64_t frame) {
    std::erase_if(meshes.clusters, [&](const auto& entry) {
        const auto& c = entry.second;
        if (!c.handle || c.complete + 120 >= frame) return false;
        retire(c, frame);
        return true;
    });
    std::vector<std::pair<uint64_t, const MeshKey*>> idle;
    for (const auto& [key, m] : meshes.entries)
        if (m.handle && m.used + 120 < frame) idle.push_back({m.used, &key});
    std::sort(idle.begin(), idle.end());
    VkDeviceSize reclaimed = 0;
    for (const auto& r : meshes.retired) reclaimed += r.bytes + r.vertexBytes;
    for (const auto& [used, key] : idle) {
        if (reclaimed >= meshes.region.arenaBytes / 8) break;
        auto it = meshes.entries.find(*key);
        reclaimed += it->second.bytes + it->second.vertexBytes;
        retire(it->second, frame);
        meshes.entries.erase(it);
        ++meshes.evicted;
    }
}
VkDeviceSize reserve(VkDeviceSize size, uint64_t frame) {
    const auto offset = meshes.arena.take(size);
    if (!offset) reclaim(frame);
    return offset;
}
bool createChecks() {
    const auto device = meshes.device;
    const VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(CheckPush)};
    VkPipelineLayoutCreateInfo layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layout.pushConstantRangeCount = 1;
    layout.pPushConstantRanges = &range;
    if (vkCreatePipelineLayout(device, &layout, nullptr, &meshes.checkLayout) != VK_SUCCESS) return false;
    VkShaderModuleCreateInfo module{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    module.codeSize = sizeof(mesh_check);
    module.pCode = mesh_check;
    VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.layout = meshes.checkLayout;
    ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.pName = "main";
    if (vkCreateShaderModule(device, &module, nullptr, &ci.stage.module) != VK_SUCCESS) return false;
    const auto result = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &ci, nullptr, &meshes.check);
    vkDestroyShaderModule(device, ci.stage.module, nullptr);
    if (result != VK_SUCCESS) return false;
    VkBufferCreateInfo b{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    b.size = checkSlots * sizeof(uint32_t);
    b.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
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
            meshes.failureAddress = bufferAddress(meshes.device, meshes.failures);
            return true;
        }
    return false;
}
bool keep(VkCommandBuffer cb, VkAccelerationStructureKHR source, VkDeviceSize size, StoredStructure& out, uint64_t frame) {
    const auto bytes = alignUp(size, alignment);
    VkAccelerationStructureCreateInfoKHR create{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
    create.buffer = meshes.region.buffer;
    create.offset = reserve(bytes, frame);
    create.size = size;
    create.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    if (!create.offset) return false;
    if (vkCreateAccelerationStructureKHR(meshes.device, &create, nullptr, &out.handle) != VK_SUCCESS) {
        meshes.arena.give(create.offset, bytes);
        out.handle = {};
        return false;
    }
    out.offset = create.offset;
    out.bytes = bytes;
    meshes.structureBytes += bytes;
    VkAccelerationStructureDeviceAddressInfoKHR ref{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR, nullptr, out.handle};
    out.reference = vkGetAccelerationStructureDeviceAddressKHR(meshes.device, &ref);
    VkCopyAccelerationStructureInfoKHR copy{VK_STRUCTURE_TYPE_COPY_ACCELERATION_STRUCTURE_INFO_KHR};
    copy.src = source;
    copy.dst = out.handle;
    copy.mode = VK_COPY_ACCELERATION_STRUCTURE_MODE_COMPACT_KHR;
    vkCmdCopyAccelerationStructureKHR(cb, &copy);
    return true;
}
// The copies out of the finished batch, now that their exact sizes are known.
bool compact(VkCommandBuffer cb, uint64_t frame) {
    if (!meshes.pending || meshes.fresh || vkGetEventStatus(meshes.device, meshes.measured) != VK_EVENT_SET) return false;
    const uint32_t count = uint32_t(meshes.batch.size());
    VkDeviceSize sizes[batchMeshes];
    if (vkGetQueryPoolResults(meshes.device, meshes.sizes, 0, count, sizeof(sizes), sizes, sizeof(*sizes),
                              VK_QUERY_RESULT_64_BIT) != VK_SUCCESS) return false;
    for (uint32_t i = 0; i < count; ++i) {
        const auto& item = meshes.batch[i];
        meshes.retired.push_back({frame, item.structure, 0, 0, 0, 0});
        if (item.cluster) {
            auto it = meshes.clusters.find(item.cluster);
            if (keep(cb, item.structure, sizes[i], it->second, frame)) {
                it->second.ready = it->second.complete = frame;
                ++meshes.merged;
            } else {
                retire(it->second, frame);
                meshes.clusters.erase(it);
            }
        } else if (auto it = meshes.entries.find(item.key); it != meshes.entries.end()) {
            if (keep(cb, item.structure, sizes[i], it->second, frame)) {
                it->second.ready = frame;
                ++meshes.built;
            } else {
                retire(it->second, frame);
                meshes.entries.erase(it);
            }
        }
    }
    meshes.batch.clear();
    meshes.pending = false;
    return true;
}
void addGeometry(Item& item, uint32_t triangles, VkDeviceSize step, bool cutout) {
    VkAccelerationStructureGeometryKHR g{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
    g.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
    g.flags = cutout ? 0 : VK_GEOMETRY_OPAQUE_BIT_KHR;
    auto& data = g.geometry.triangles;
    data = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR};
    data.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
    data.vertexStride = step;
    data.maxVertex = 3 * triangles - 1;
    data.indexType = VK_INDEX_TYPE_NONE_KHR;
    item.geometries.push_back(g);
    item.ranges.push_back({triangles, 0, 0, 0});
}
void measure(Item& item, VkDeviceSize& room, VkDeviceSize& work) {
    item.info.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    item.info.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR | VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_COMPACTION_BIT_KHR;
    item.info.geometryCount = uint32_t(item.geometries.size());
    item.info.pGeometries = item.geometries.data();
    uint32_t counts[mergedMeshes];
    for (size_t i = 0; i < item.ranges.size(); ++i) counts[i] = item.ranges[i].primitiveCount;
    VkAccelerationStructureBuildSizesInfoKHR need{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
    vkGetAccelerationStructureBuildSizesKHR(meshes.device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &item.info, counts, &need);
    room = alignUp(need.accelerationStructureSize, alignment);
    work = alignUp(need.buildScratchSize, meshes.region.scratchAlignment);
}
bool stage(Item& item, VkDeviceSize storage, VkDeviceSize room, VkDeviceSize scratch) {
    VkAccelerationStructureCreateInfoKHR create{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
    create.buffer = meshes.region.buffer;
    create.offset = meshes.region.transient + storage;
    create.size = room;
    create.type = item.info.type;
    if (vkCreateAccelerationStructureKHR(meshes.device, &create, nullptr, &item.structure) != VK_SUCCESS) return false;
    item.info.dstAccelerationStructure = item.structure;
    item.info.scratchData.deviceAddress = alignUp(meshes.region.address + meshes.region.scratch, meshes.region.scratchAlignment) + scratch;
    return true;
}
void finishCopies(VkCommandBuffer cb) {
    const VkMemoryBarrier copied{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                         0, 1, &copied, 0, nullptr, 0, nullptr);
}
void startBatch(VkCommandBuffer cb, uint64_t frame) {
    if (meshes.pending || meshes.offers.empty()) return;
    // The transient structures are gone once their copies have run. Commands of
    // this submission order wait for them in the caller's build barrier.
    VkDeviceSize storage = 0, scratch = 0;
    uint32_t triangles = 0;
    for (const auto& offer : meshes.offers) {
        if (meshes.batch.size() == batchMeshes) break;
        if (triangles + offer.triangles > batchTriangles || meshes.entries.contains(offer.key)) continue;
        Item item{offer.key};
        const VkDeviceSize step = offer.key.cutout ? 32 : 16, bytes = 3 * offer.triangles * step;
        addGeometry(item, offer.triangles, step, offer.key.cutout);
        VkDeviceSize room, work;
        measure(item, room, work);
        if (storage + room > meshes.region.transientBytes ||
            scratch + work > meshes.region.scratchBytes - (meshes.region.scratchAlignment - 1)) continue;
        const auto vertices = reserve(alignUp(bytes, alignment), frame);
        if (!vertices) break;
        if (!stage(item, storage, room, scratch)) {
            meshes.arena.give(vertices, alignUp(bytes, alignment));
            break;
        }
        // Later passes of this frame may cull the stream in place.
        item.geometries[0].geometry.triangles.vertexData.deviceAddress = meshes.region.address + vertices;
        storage += room;
        scratch += work;
        triangles += offer.triangles;
        const VkBufferCopy copy{offer.vertices, vertices, bytes};
        vkCmdCopyBuffer(cb, meshes.region.buffer, meshes.region.buffer, 1, &copy);
        CachedMesh m;
        m.vertices = vertices;
        m.vertexBytes = alignUp(bytes, alignment);
        m.captured = m.used = frame;
        m.triangles = offer.triangles;
        m.fromClip = offer.fromClip;
        m.id = ++meshes.nextMesh;
        meshes.triangles += m.triangles;
        meshes.looseBytes += room;
        meshes.entries.emplace(offer.key, m);
        meshes.batch.push_back(std::move(item));
    }
    meshes.pending = meshes.fresh = !meshes.batch.empty();
    if (meshes.fresh) finishCopies(cb);
}
// Spread the bits of a light-space position, so that neighbours sort together.
uint32_t interleave(float x, float y) {
    auto spread = [](float v) {
        uint32_t n = uint32_t(std::clamp(v * 0.25f + 0.5f, 0.f, 1.f) * 65535.f);
        n = (n | n << 8) & 0x00ff00ff;
        n = (n | n << 4) & 0x0f0f0f0f;
        n = (n | n << 2) & 0x33333333;
        return (n | n << 1) & 0x55555555;
    };
    return spread(x) | spread(y) << 1;
}
void startClusters(VkCommandBuffer cb, uint64_t frame) {
    if (meshes.pending || meshes.candidates.size() < minMerged) return;
    // Merging is optional. Leave the room to meshes when it gets short.
    if (meshes.arena.free < meshes.region.arenaBytes / 5) return reclaim(frame);
    std::sort(meshes.candidates.begin(), meshes.candidates.end(),
              [](const Candidate& a, const Candidate& b) { return a.order < b.order; });
    std::unordered_map<uint64_t, const CachedMesh*> byId;
    for (const auto& [key, m] : meshes.entries) byId[m.id] = &m;
    VkTransformMatrixKHR transforms[mergedMeshes];
    uint32_t used = 0, total = 0;
    VkDeviceSize storage = 0, scratch = 0;
    for (size_t next = 0; next < meshes.candidates.size() && used < mergedMeshes && total < batchTriangles;) {
        Item item{};
        Cluster cluster;
        cluster.layer = meshes.candidateLayer;
        uint32_t triangles = 0;
        for (; next < meshes.candidates.size() && used + item.geometries.size() < mergedMeshes; ++next) {
            const auto& placement = meshes.candidates[next].placement;
            const auto it = byId.find(placement.mesh);
            if (it == byId.end()) continue;
            const auto& m = *it->second;
            if (m.triangles > mergedTriangles) continue; // Large enough on its own.
            if (triangles + m.triangles > mergedTriangles) break;
            const auto& w = placement.world;
            if (item.geometries.empty())
                for (int k = 0; k < 3; ++k) cluster.anchor[k] = w[12 + k];
            Affine world;
            for (int i = 0; i < 3; ++i)
                for (int j = 0; j < 4; ++j) world.m[i][j] = double(w[4 * j + i]) - (j == 3 ? cluster.anchor[i] : 0.0);
            const auto placed = compose(world, m.fromClip);
            const auto slot = used + item.geometries.size();
            for (int i = 0; i < 3; ++i)
                for (int j = 0; j < 4; ++j) transforms[slot].matrix[i][j] = float(placed.m[i][j]);
            addGeometry(item, m.triangles, 16, false);
            auto& data = item.geometries.back().geometry.triangles;
            data.vertexData.deviceAddress = meshes.region.address + m.vertices;
            data.transformData.deviceAddress = meshes.region.address + meshes.region.transforms + slot * sizeof(VkTransformMatrixKHR);
            cluster.members.push_back(placement.identity);
            triangles += m.triangles;
        }
        if (cluster.members.size() < minMerged) continue;
        VkDeviceSize room, work;
        measure(item, room, work);
        if (storage + room > meshes.region.transientBytes ||
            scratch + work > meshes.region.scratchBytes - (meshes.region.scratchAlignment - 1) ||
            !stage(item, storage, room, scratch)) break;
        storage += room;
        scratch += work;
        used += uint32_t(cluster.members.size());
        total += triangles;
        if (!++meshes.nextCluster) ++meshes.nextCluster;
        item.cluster = meshes.nextCluster;
        for (auto id : cluster.members) meshes.members[cluster.layer][id].cluster = item.cluster;
        cluster.complete = frame;
        meshes.clusters.emplace(item.cluster, std::move(cluster));
        meshes.batch.push_back(std::move(item));
    }
    meshes.pending = meshes.fresh = !meshes.batch.empty();
    if (!meshes.fresh) return;
    vkCmdUpdateBuffer(cb, meshes.region.buffer, meshes.region.transforms, used * sizeof(*transforms), transforms);
    finishCopies(cb);
}
} // namespace

VkDeviceSize meshCacheBytes(VkDeviceSize heap, bool shared) {
    // 160 bytes per mesh triangle and 110 per merged one. The largest crowd scene has
    // 430,000 and 1,250,000 of them.
    const auto bytes = std::min<VkDeviceSize>(256ull << 20, heap / (shared ? 512 : 96)) & ~(alignment - 1);
    return bytes < (16ull << 20) ? 0 : bytes;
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
    q.queryCount = batchMeshes;
    VkEventCreateInfo event{VK_STRUCTURE_TYPE_EVENT_CREATE_INFO};
    if (vkCreateQueryPool(device, &q, nullptr, &meshes.sizes) != VK_SUCCESS ||
        vkCreateEvent(device, &event, nullptr, &meshes.measured) != VK_SUCCESS || !createChecks() || !mapFailures(memory)) {
        std::fprintf(stderr, "[SOTR] shadow mesh cache unavailable\n");
        destroyMeshes();
    }
}
CachedMesh* findMesh(const RigidDraw& draw, uint64_t frame) {
    if (!meshes.device) return nullptr;
    auto it = meshes.entries.find(draw.key);
    if (it == meshes.entries.end()) return nullptr;
    auto& m = it->second;
    if (draw.written >= m.captured || m.captured - draw.written < settled) {
        // A batch still owns the entry until its copy; the copy then finds nothing.
        retire(m, frame);
        meshes.entries.erase(it);
        ++meshes.stale;
        return nullptr;
    }
    m.used = std::max(m.used, frame);
    return m.handle && m.ready < frame ? &m : nullptr;
}
void offerMesh(const RigidDraw& draw, uint64_t frame, VkDeviceSize vertices, uint32_t triangles) {
    if (!meshes.device || meshes.pending || meshes.offers.size() >= 4 * batchMeshes || triangles > batchTriangles ||
        draw.written >= frame || frame - draw.written < settled ||
        meshes.entries.contains(draw.key) || meshes.rejected.contains(draw.key)) return;
    Offer offer{draw.key, {}, vertices, triangles};
    if (invert(draw.toClip.front(), offer.fromClip)) meshes.offers.push_back(offer);
}
bool wantsCheck(const CachedMesh& m, uint64_t frame) {
    return meshes.checkFrame < frame && (!m.checked || m.checked + recheck < frame);
}
void checkMesh(const MeshKey& key, const CachedMesh& m, const Affine& toFresh, VkDeviceSize fresh, uint64_t frame) {
    const_cast<CachedMesh&>(m).checked = frame;
    meshes.checkFrame = frame;
    if (!++meshes.serial) ++meshes.serial;
    meshes.checks[meshes.serial % checkSlots] = {key, m.captured};
    auto& p = meshes.queued;
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 4; ++j) p.row[i][j] = float(toFresh.m[i][j]);
    p.cached = meshes.region.address + m.vertices;
    p.fresh = meshes.region.address + fresh;
    p.failures = meshes.failureAddress;
    p.vertices = 3 * m.triangles;
    p.step = key.cutout ? 2 : 1;
    p.serial = meshes.serial;
}
void copyMeshes(VkCommandBuffer cb, uint64_t frame) {
    if (!meshes.device) return;
    std::erase_if(meshes.retired, [&](const Retired& r) {
        if (r.frame + retirement > frame) return false;
        if (r.handle) vkDestroyAccelerationStructureKHR(meshes.device, r.handle, nullptr);
        meshes.arena.give(r.offset, r.bytes);
        meshes.arena.give(r.vertices, r.vertexBytes);
        return true;
    });
    for (uint32_t i = 0; i < checkSlots; ++i) {
        const auto serial = __atomic_load_n(&meshes.failed[i], __ATOMIC_RELAXED);
        auto& check = meshes.checks[i];
        // Slot i holds the newest check with this remainder; an older failure is already handled.
        if (!serial || !check.captured || meshes.serial - serial >= checkSlots) continue;
        if (auto it = meshes.entries.find(check.key); it != meshes.entries.end() && it->second.captured == check.captured) {
            retire(it->second, frame);
            meshes.entries.erase(it);
        }
        meshes.rejected.insert(check.key);
        check.captured = 0;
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
    // The next batch reuses the storage that these copies still read.
    if (!compact(cb, frame)) {
        startBatch(cb, frame);
        startClusters(cb, frame);
    }
    meshes.offers.clear();
    meshes.candidates.clear();
}
void buildMeshes(VkCommandBuffer cb) {
    if (!meshes.fresh) return;
    VkAccelerationStructureBuildGeometryInfoKHR infos[batchMeshes];
    const VkAccelerationStructureBuildRangeInfoKHR* ranges[batchMeshes];
    for (size_t i = 0; i < meshes.batch.size(); ++i) {
        auto& item = meshes.batch[i];
        infos[i] = item.info;
        ranges[i] = item.ranges.data();
    }
    vkCmdBuildAccelerationStructuresKHR(cb, uint32_t(meshes.batch.size()), infos, ranges);
}
void measureMeshes(VkCommandBuffer cb) {
    if (!meshes.fresh) return;
    VkAccelerationStructureKHR handles[batchMeshes];
    const uint32_t count = uint32_t(meshes.batch.size());
    for (uint32_t i = 0; i < count; ++i) handles[i] = meshes.batch[i].structure;
    vkResetEvent(meshes.device, meshes.measured);
    vkCmdResetQueryPool(cb, meshes.sizes, 0, count);
    vkCmdWriteAccelerationStructuresPropertiesKHR(cb, count, handles, VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR,
                                                  meshes.sizes, 0);
    vkCmdSetEvent(cb, meshes.measured, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    meshes.fresh = false;
}
uint64_t placementIdentity(const CachedMesh& mesh, const std::array<float, 16>& world) {
    uint64_t words[8], h = mesh.id * 0x9e3779b97f4a7c15u;
    std::memcpy(words, world.data(), sizeof(words));
    for (auto w : words) {
        h = (h ^ w) * 0x9e3779b97f4a7c15u;
        h ^= h >> 32;
    }
    return h;
}
void mergeInstances(uint32_t layer, const LightView& view, uint64_t frame, const std::vector<Placement>& placements,
                    std::vector<VkAccelerationStructureInstanceKHR>& instances) {
    if (!meshes.device) return;
    static constexpr float identity[4][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}, {0, 0, 0, 1}};
    auto& members = meshes.members[layer];
    Affine light;
    if (placements.empty() || !objectToClip(view.light, view.camera, identity, light)) return;
    for (auto& [id, c] : meshes.clusters)
        if (c.layer == layer) c.present = 0;
    std::vector<uint32_t> cluster(placements.size());
    std::vector<Candidate> candidates;
    for (size_t i = 0; i < placements.size(); ++i) {
        const auto& p = placements[i];
        auto& m = members[p.identity];
        if (m.last + 2 < frame) m.first = frame;
        const bool repeated = m.last == frame;
        m.last = frame;
        cluster[i] = m.cluster;
        if (repeated) continue;
        if (m.cluster) ++meshes.clusters.find(m.cluster)->second.present;
        else if (m.first + steady <= frame) {
            const auto& w = p.world;
            float at[2];
            for (int k = 0; k < 2; ++k)
                at[k] = float(light.m[k][0] * w[12] + light.m[k][1] * w[13] + light.m[k][2] * w[14] + light.m[k][3]);
            candidates.push_back({p, interleave(at[0], at[1])});
        }
    }
    if (candidates.size() > meshes.candidates.size()) {
        meshes.candidates.swap(candidates);
        meshes.candidateLayer = layer;
    }
    auto whole = [&](const Cluster& c) { return c.ready && c.ready < frame && c.present == c.members.size(); };
    size_t kept = 0;
    for (size_t i = 0; i < placements.size(); ++i)
        if (!cluster[i] || !whole(meshes.clusters.find(cluster[i])->second)) instances[kept++] = instances[i];
    instances.resize(kept);
    std::erase_if(meshes.clusters, [&](auto& entry) {
        auto& c = entry.second;
        if (c.layer != layer || !c.ready) return false;
        if (!whole(c)) {
            if (c.complete + steady >= frame) return false;
            retire(c, frame);
            return true;
        }
        c.complete = frame;
        Affine toClip = light;
        for (int i = 0; i < 3; ++i)
            toClip.m[i][3] += light.m[i][0] * c.anchor[0] + light.m[i][1] * c.anchor[1] + light.m[i][2] * c.anchor[2];
        VkAccelerationStructureInstanceKHR instance{};
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 4; ++j) instance.transform.matrix[i][j] = float(toClip.m[i][j] + (i == 2 && j == 3 ? 8.0 * layer : 0.0));
        instance.instanceCustomIndex = layer;
        instance.mask = 1u << layer;
        instance.flags = mirrored(toClip) ? VK_GEOMETRY_INSTANCE_TRIANGLE_FLIP_FACING_BIT_KHR : 0;
        instance.accelerationStructureReference = c.reference;
        instances.push_back(instance);
        return false;
    });
    if (frame % 256 == layer)
        std::erase_if(members, [&](const auto& entry) { return !entry.second.cluster && entry.second.last + 600 < frame; });
}
void dropOffers() {
    meshes.offers.clear();
    meshes.candidates.clear();
    meshes.queued.vertices = 0;
}
void reportMeshes(uint64_t frame) {
    if (!meshes.device) return;
    std::fprintf(stderr, "[SOTR] shadow mesh cache frame %lu: %zu meshes, %lu triangles, %.1f MiB structures, %.1f of %.1f MiB used; "
                         "%lu built (%.1f MiB before compaction), %lu stale, %lu evicted, %lu checks, %lu mismatches; %zu groups, %lu merged\n",
                 frame, meshes.entries.size(), meshes.triangles, double(meshes.structureBytes) / (1 << 20),
                 double(meshes.region.arenaBytes - meshes.arena.free) / (1 << 20), double(meshes.region.arenaBytes) / (1 << 20),
                 meshes.built, double(meshes.looseBytes) / (1 << 20), meshes.stale, meshes.evicted, meshes.checksDone, meshes.mismatches,
                 meshes.clusters.size(), meshes.merged);
}
void destroyMeshes() {
    const auto device = meshes.device;
    if (!device) return;
    for (const auto& [key, m] : meshes.entries)
        if (m.handle) vkDestroyAccelerationStructureKHR(device, m.handle, nullptr);
    for (const auto& [id, c] : meshes.clusters)
        if (c.handle) vkDestroyAccelerationStructureKHR(device, c.handle, nullptr);
    for (const auto& r : meshes.retired)
        if (r.handle) vkDestroyAccelerationStructureKHR(device, r.handle, nullptr);
    for (const auto& item : meshes.batch) vkDestroyAccelerationStructureKHR(device, item.structure, nullptr);
    if (meshes.sizes) vkDestroyQueryPool(device, meshes.sizes, nullptr);
    if (meshes.measured) vkDestroyEvent(device, meshes.measured, nullptr);
    if (meshes.check) vkDestroyPipeline(device, meshes.check, nullptr);
    if (meshes.checkLayout) vkDestroyPipelineLayout(device, meshes.checkLayout, nullptr);
    if (meshes.failures) vkDestroyBuffer(device, meshes.failures, nullptr);
    if (meshes.failureMemory) vkFreeMemory(device, meshes.failureMemory, nullptr);
    meshes = {};
}
} // namespace sotr
