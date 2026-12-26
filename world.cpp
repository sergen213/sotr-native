#include "world.hpp"
#include "memory.hpp"
#include "profile.hpp"
#include "sync.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <spirv/unified1/spirv.h>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace sotr {
// Feral keeps the D3D slot names. b0 holds the matrices, b1 the bones of a skinned mesh.
uint8_t rigidMeshSet(std::span<const uint32_t> code) {
    if (code.size() <= 5 || code[0] != SpvMagicNumber) return 0;
    std::unordered_map<uint32_t, std::string_view> names;
    std::unordered_map<uint32_t, uint32_t> sets, bindings, pointees;
    std::unordered_map<uint32_t, bool> constants;
    uint32_t matrices = 0;
    uint8_t positions = 0;
    bool placed = false;
    for (size_t at = 5; at < code.size();) {
        const auto inst = code.subspan(at);
        const auto words = inst[0] >> SpvWordCountShift, op = inst[0] & SpvOpCodeMask;
        if (!words || words > inst.size()) return 0;
        at += words;
        if (op == SpvOpEntryPoint && inst[1] != SpvExecutionModelVertex) return 0;
        if (op == SpvOpName) names[inst[1]] = reinterpret_cast<const char*>(&inst[2]);
        else if (op == SpvOpDecorate && inst[2] == SpvDecorationDescriptorSet) sets[inst[1]] = inst[3];
        else if (op == SpvOpDecorate && inst[2] == SpvDecorationBinding) bindings[inst[1]] = inst[3];
        else if (op == SpvOpConstant) constants[inst[2]] = true;
        else if (op == SpvOpTypePointer) pointees[inst[1]] = inst[3];
        else if (op == SpvOpVariable && (inst[3] == SpvStorageClassUniform || inst[3] == SpvStorageClassStorageBuffer)) {
            const auto name = names[pointees[inst[1]]];
            const bool first = !bindings[inst[2]];
            if (name == "cb_vs1") return 0;
            if (name == "cb_vs0" && !sets[inst[2]] && first) matrices = inst[2];
            if (const auto set = sets[inst[2]]; name == "vertex0_vs" && (set == 2 || set == 4) && first) positions = uint8_t(set);
        } else if (op == SpvOpAccessChain && words >= 6 && matrices && inst[3] == matrices && !constants.contains(inst[5]))
            placed = true; // Rows 0-3 are the camera. Only an instance's own matrix has a computed row.
    }
    return placed ? positions : 0;
}

namespace {
constexpr uint32_t slotBits = 14, maxMeshes = 1u << slotBits, slotMask = maxMeshes - 1;
constexpr uint32_t noteParts = 8, maxBuilds = 128, trianglesPerFrame = 160'000, groupIndices = 4096;
constexpr VkDeviceSize scratchBytes = 48ull << 20;
constexpr size_t spareSlots = 1024;
struct Note {
    VkDeviceAddress matrices;
    uint32_t mesh, instances, epoch, kind, reserved[2]; // Kind: 1 cutout, 2 displaced.
};
struct MeshRow {
    VkDeviceAddress structure;
    uint32_t id, triangles;
    int32_t low[3], high[3]; // Object space, in the ordered integers of world_bounds.comp.
    uint32_t reserved[2];
};
struct Place {
    float rows[12];
    uint32_t mesh, world, seen, flags;
};
struct Job { // One group of the bounds pass.
    VkDeviceAddress indices, vertices;
    uint32_t count, stride, slot, wide;
};
static_assert(sizeof(Note) == 32 && sizeof(MeshRow) == 48 && sizeof(Place) == 64 && sizeof(Job) == 32);

struct Key {
    VkBuffer indices{}, vertices{};
    VkDeviceSize indexOffset{}, vertexOffset{};
    uint32_t count{}, stride{};
    int32_t base{};
    uint32_t wide{};
    bool operator==(const Key&) const = default;
};
struct KeyHash {
    size_t operator()(const Key& key) const {
        uint64_t hash = 0x9e3779b97f4a7c15u, words[sizeof(Key) / 8];
        static_assert(sizeof(Key) % 8 == 0);
        std::memcpy(words, &key, sizeof(key));
        for (const auto word : words) {
            hash = (hash ^ word) * 0x9e3779b97f4a7c15u;
            hash ^= hash >> 32;
        }
        return hash * 0x9e3779b97f4a7c15u;
    }
};
struct Mesh {
    Key key;
    VkDeviceSize vertexBytes{}, offset{}, bytes{};
    VkAccelerationStructureKHR structure{};
    uint32_t id{}, born{}; // In epochs, like lastUse.
    bool live{};
};
struct Freed {
    uint64_t frame;
    VkDeviceSize offset, bytes;
};
struct Level {
    Device gpu{};
    Block notes, tables, storage, scratch, counters;
    FrameArena arena;
    VkAccelerationStructureKHR scene{};
    VkDeviceSize sceneBytes{}, sceneScratch{}, alignment{};
    std::map<VkDeviceSize, VkDeviceSize> room; // Free ranges of the storage.
    std::vector<Freed> freed;
    std::vector<uint32_t> waiting, stale; // Slots to build, and rows to clear on the GPU.
    std::unordered_map<Key, uint32_t, KeyHash> slots;
    std::unordered_map<VkBuffer, std::vector<uint32_t>> users; // Slots by the game's buffer.
    std::vector<Mesh> meshes;
    std::vector<uint32_t> spare;
    VkDeviceSize used{};
    uint64_t frames{}, evicted{};
    uint32_t half{};
};
Level level;
std::mutex mutex;
std::atomic<bool> opened{};
std::atomic<uint32_t> epoch{1};
std::atomic<uint64_t> version{1}; // Changes whenever a key can mean another mesh.
std::atomic<uint32_t> noted[noteParts]{};
std::atomic<uint64_t> noteUse[noteParts]{}; // The frame after which the GPU no longer reads a part.
std::atomic<uint32_t> lastUse[maxMeshes]{};

constexpr VkDeviceSize alignUp(VkDeviceSize n, VkDeviceSize alignment) { return (n + alignment - 1) / alignment * alignment; }
// One block: the mesh rows, two halves of keys and places, the instances of the top level and their count.
constexpr VkDeviceSize rowBytes = maxMeshes * sizeof(MeshRow), keyBytes = maxPlaces * sizeof(uint32_t),
                       placeBytes = maxPlaces * sizeof(Place), instanceBytes = maxInstances * sizeof(VkAccelerationStructureInstanceKHR);
constexpr VkDeviceSize keysAt(uint32_t half) { return rowBytes + half * keyBytes; }
constexpr VkDeviceSize placesAt(uint32_t half) { return rowBytes + 2 * keyBytes + half * placeBytes; }
constexpr VkDeviceSize instancesAt = rowBytes + 2 * keyBytes + 2 * placeBytes, countAt = instancesAt + instanceBytes;
constexpr VkDeviceSize countBytes = 256 + maxPlaces * sizeof(uint32_t); // Behind the count, one word of votes per place.
static_assert(rowBytes % 256 == 0 && instancesAt % 256 == 0);

VkDeviceAddress addressOf(VkBuffer buffer) {
    const VkBufferDeviceAddressInfo info{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, nullptr, buffer};
    return (vkGetBufferDeviceAddress ? vkGetBufferDeviceAddress : vkGetBufferDeviceAddressKHR)(level.gpu.device, &info);
}
void giveBack(VkDeviceSize offset, VkDeviceSize bytes) {
    auto next = level.room.lower_bound(offset);
    if (next != level.room.end() && next->first == offset + bytes) {
        bytes += next->second;
        next = level.room.erase(next);
    }
    if (next != level.room.begin()) {
        auto& last = *std::prev(next);
        if (last.first + last.second == offset) {
            last.second += bytes;
            return;
        }
    }
    level.room.emplace(offset, bytes);
}
bool take(VkDeviceSize bytes, VkDeviceSize& offset) {
    for (auto it = level.room.begin(); it != level.room.end(); ++it) {
        if (it->second < bytes) continue;
        offset = it->first;
        const auto rest = it->second - bytes;
        level.room.erase(it);
        if (rest) level.room.emplace(offset + bytes, rest);
        return true;
    }
    return false;
}
// The GPU finds a structure through the row of its mesh. So beginWorld() clears the row first and only
// then gives the structure back, once the frames that may still trace it are done.
void forget(uint32_t slot) {
    auto& mesh = level.meshes[slot];
    if (!mesh.live) return;
    level.slots.erase(mesh.key);
    for (const auto buffer : {mesh.key.indices, mesh.key.vertices})
        if (auto it = level.users.find(buffer); it != level.users.end()) std::erase(it->second, slot);
    mesh.live = false;
    level.stale.push_back(slot);
    version.fetch_add(1, std::memory_order_release);
}
uint32_t find(const MeshDraw& draw, const Key& key) {
    std::lock_guard lock(mutex);
    if (!opened) return 0;
    if (const auto it = level.slots.find(key); it != level.slots.end()) return level.meshes[it->second].id;
    if (level.spare.empty()) return 0;
    const auto slot = level.spare.back();
    level.spare.pop_back();
    auto& mesh = level.meshes[slot];
    // The upper bits tell the meshes of one slot apart. Zero stays free for "none".
    auto id = (mesh.id | slotMask) + 1 + slot;
    if (id <= slotMask) id += maxMeshes;
    mesh = {key, draw.vertexBytes, 0, 0, {}, id, epoch.load(std::memory_order_relaxed), true};
    lastUse[slot].store(mesh.born, std::memory_order_relaxed);
    level.slots.emplace(key, slot);
    level.users[key.indices].push_back(slot);
    if (key.vertices != key.indices) level.users[key.vertices].push_back(slot);
    level.waiting.push_back(slot);
    return mesh.id;
}

struct Build {
    VkAccelerationStructureGeometryKHR geometry{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
    VkAccelerationStructureBuildGeometryInfoKHR info{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
    VkAccelerationStructureBuildRangeInfoKHR range{};
    VkAccelerationStructureBuildSizesInfoKHR sizes{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};

    void measure(VkAccelerationStructureTypeKHR type, VkBuildAccelerationStructureFlagsKHR flags) {
        info.type = type;
        info.flags = flags;
        info.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
        info.geometryCount = 1;
        info.pGeometries = &geometry;
        vkGetAccelerationStructureBuildSizesKHR(level.gpu.device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &info,
                                                &range.primitiveCount, &sizes);
    }
    void mesh(const Mesh& m) {
        geometry.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
        auto& data = geometry.geometry.triangles;
        data = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR};
        data.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
        data.vertexData.deviceAddress = addressOf(m.key.vertices) + m.key.vertexOffset;
        data.vertexStride = m.key.stride;
        data.maxVertex = uint32_t(m.vertexBytes / m.key.stride) - 1;
        data.indexType = m.key.wide ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
        data.indexData.deviceAddress = addressOf(m.key.indices) + m.key.indexOffset;
        range = {m.key.count / 3, 0, uint32_t(m.key.base), 0};
        measure(VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
                VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR | VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_DATA_ACCESS_BIT_KHR);
    }
    void top(uint32_t instances) {
        geometry.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
        auto& data = geometry.geometry.instances;
        data = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR};
        data.data.deviceAddress = level.tables.address + instancesAt;
        range = {instances, 0, 0, 0};
        measure(VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR);
    }
};
VkAccelerationStructureKHR createStructure(VkBuffer buffer, VkDeviceSize offset, VkDeviceSize bytes, VkAccelerationStructureTypeKHR type) {
    VkAccelerationStructureCreateInfoKHR info{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
    info.buffer = buffer;
    info.offset = offset;
    info.size = bytes;
    info.type = type;
    VkAccelerationStructureKHR out;
    return vkCreateAccelerationStructureKHR(level.gpu.device, &info, nullptr, &out) == VK_SUCCESS ? out : VkAccelerationStructureKHR{};
}
// Make room by dropping what was not drawn for the longest time. The game writes ropes and cloth to
// a new place every few frames, so what was drawn only briefly goes before the walls behind the camera.
void evict(VkDeviceSize bytes, size_t slots) {
    // Some are on their way back already.
    for (const auto& f : level.freed) bytes -= std::min(bytes, f.bytes);
    for (const auto slot : level.stale) bytes -= std::min(bytes, level.meshes[slot].bytes);
    slots -= std::min(slots, level.stale.size());
    if (!bytes && !slots) return;
    const auto now = epoch.load(std::memory_order_relaxed);
    std::vector<std::tuple<bool, uint32_t, uint32_t>> old;
    for (uint32_t slot = 0; slot < maxMeshes; ++slot) {
        const auto use = lastUse[slot].load(std::memory_order_relaxed);
        const bool lasting = use - level.meshes[slot].born > 60;
        if (level.meshes[slot].live && now - use > (lasting ? 300u : 30u)) old.emplace_back(lasting, use, slot);
    }
    std::ranges::sort(old);
    for (const auto& [lasting, use, slot] : old) {
        if (!bytes && !slots) break;
        bytes -= std::min(bytes, level.meshes[slot].bytes);
        slots -= slots != 0;
        forget(slot);
        ++level.evicted;
    }
}
// The device is idle, or nothing was recorded with it yet.
void release() {
    const auto device = level.gpu.device;
    for (auto& mesh : level.meshes)
        if (mesh.structure) vkDestroyAccelerationStructureKHR(device, mesh.structure, nullptr);
    if (level.scene) vkDestroyAccelerationStructureKHR(device, level.scene, nullptr);
    for (auto* block : {&level.notes, &level.tables, &level.storage, &level.scratch, &level.counters})
        if (block->buffer) destroyBlock(device, *block);
    level.arena.close();
    level = {};
}
} // namespace

bool openWorld(const Device& d) {
    std::lock_guard lock(mutex);
    if (opened) return true;
    level.gpu = d;
    VkPhysicalDeviceAccelerationStructurePropertiesKHR limits{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR};
    VkPhysicalDeviceProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &limits};
    vkGetPhysicalDeviceProperties2(d.physical, &props);
    level.alignment = std::max(limits.minAccelerationStructureScratchOffsetAlignment, 1u);
    VkPhysicalDeviceMemoryProperties memory;
    vkGetPhysicalDeviceMemoryProperties(d.physical, &memory);
    VkDeviceSize heap = 0;
    for (uint32_t i = 0; i < memory.memoryHeapCount; ++i)
        if (memory.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) heap = std::max(heap, memory.memoryHeaps[i].size);
    // The busiest measured view has 1.9 M different triangles, and one takes about 110 bytes.
    const auto budget = std::clamp<VkDeviceSize>(heap / 32, 128ull << 20, 512ull << 20) & ~255ull;
    constexpr VkBufferUsageFlags shader = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    constexpr VkBufferUsageFlags structures = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    constexpr VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    constexpr auto local = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    const auto shared = [&](VkDeviceSize bytes, Block& out) {
        return createBlock(d, bytes, shader, host | local, out) || createBlock(d, bytes, shader, host, out);
    };
    constexpr VkBufferUsageFlags copied = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bool ready = createBlock(d, countAt + countBytes, shader | copied | VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR,
                             local, level.tables);
    if (ready) {
        Build top;
        top.top(maxInstances);
        level.sceneBytes = alignUp(top.sizes.accelerationStructureSize, 256);
        level.sceneScratch = top.sizes.buildScratchSize;
        ready = createBlock(d, level.sceneBytes + budget, structures, local, level.storage) &&
                createBlock(d, std::max(scratchBytes, level.sceneScratch + level.alignment), shader, local, level.scratch) &&
                shared(noteParts * maxNotes * sizeof(Note), level.notes) &&
                createBlock(d, 256, copied, host | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, level.counters) &&
                level.arena.open(d, 512 << 10, shader | VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    }
    if (ready) level.scene = createStructure(level.storage.buffer, 0, level.sceneBytes, VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR);
    if (!level.scene) {
        std::fprintf(stderr, "[SOTR] No memory for the traced level\n");
        release();
        return false;
    }
    std::memset(level.notes.map, 0, level.notes.size);
    std::memset(level.counters.map, 0, level.counters.size);
    for (auto& use : noteUse) use = 0;
    level.room.emplace(level.sceneBytes, budget);
    level.meshes.resize(maxMeshes);
    level.spare.reserve(maxMeshes);
    for (uint32_t slot = maxMeshes; slot--;) level.spare.push_back(slot);
    std::fprintf(stderr, "[SOTR] Traced level: %.0f MiB for structures, %.0f MiB for tables and scratch\n", double(budget) / (1 << 20),
                 double(level.tables.size + level.scratch.size + level.notes.size) / (1 << 20));
    version.fetch_add(1, std::memory_order_release);
    opened = true;
    return true;
}

void noteMesh(const Device&, const MeshDraw& draw) {
    if (!opened.load(std::memory_order_acquire) || draw.count < 3 || draw.stride < 12 || draw.vertexBytes < draw.stride) return;
    const Key key{draw.indices, draw.vertices, draw.indexOffset, draw.vertexOffset, draw.count, draw.stride, draw.base, draw.wide};
    struct Entry {
        Key key;
        uint64_t version;
        uint32_t id;
    };
    thread_local std::vector<Entry> recent(4096);
    auto& entry = recent[KeyHash{}(key) >> 52];
    const auto now = version.load(std::memory_order_acquire);
    if (entry.version != now || !(entry.key == key)) entry = {key, now, find(draw, key)};
    if (!entry.id) return;
    const auto frame = epoch.load(std::memory_order_relaxed);
    lastUse[entry.id & slotMask].store(frame, std::memory_order_relaxed);
    const auto part = frame % noteParts, at = noted[part].fetch_add(1, std::memory_order_relaxed);
    if (at >= maxNotes) return;
    const Note note{addressOf(draw.matrices) + draw.matrixOffset, entry.id, draw.instances, frame, draw.cutout | draw.displaced * 2u};
    std::memcpy(level.notes.map + (part * maxNotes + at) * sizeof(note), &note, sizeof(note));
}
void forgetMeshes(VkBuffer buffer) { forgetMeshes(buffer, 0, VK_WHOLE_SIZE); }
void forgetMeshes(VkBuffer buffer, VkDeviceSize offset, VkDeviceSize bytes) {
    if (!opened.load(std::memory_order_acquire)) return;
    std::lock_guard lock(mutex);
    const auto it = level.users.find(buffer);
    if (it == level.users.end()) return;
    const auto slots = it->second; // forget() edits the list.
    for (const auto slot : slots) {
        const auto& mesh = level.meshes[slot];
        const auto touches = [&](VkBuffer source, VkDeviceSize at, VkDeviceSize size) {
            return source == buffer && (bytes == VK_WHOLE_SIZE || (at < offset + bytes && offset < at + size));
        };
        if (touches(mesh.key.indices, mesh.key.indexOffset, mesh.key.count * (mesh.key.wide ? 4ull : 2ull)) ||
            touches(mesh.key.vertices, mesh.key.vertexOffset, mesh.vertexBytes)) forget(slot);
    }
    if (bytes == VK_WHOLE_SIZE) level.users.erase(buffer);
}
void advanceWorld() {
    if (!opened.load(std::memory_order_acquire)) return;
    // A GPU that is far behind can still read this part. Then the next frame notes nothing.
    const auto next = (epoch + 1) % noteParts;
    noted[next].store(completed(noteUse[next].load(std::memory_order_relaxed)) ? 0 : maxNotes, std::memory_order_relaxed);
    epoch.fetch_add(1, std::memory_order_release);
}

bool beginWorld(const Device& d, VkCommandBuffer cb, WorldFrame& out) {
    std::lock_guard lock(mutex);
    if (!opened || level.gpu.device != d.device || !level.arena.next()) return false;
    std::erase_if(level.freed, [](const Freed& f) {
        if (!completed(f.frame)) return false;
        giveBack(f.offset, f.bytes);
        return true;
    });
    if (level.spare.size() + level.stale.size() < spareSlots) evict(0, spareSlots);
    // Rows of forgotten meshes, then of new ones. A slot returns only after its row was cleared.
    std::vector<MeshRow> rows;
    std::vector<VkBufferCopy> copies;
    const auto write = [&](uint32_t slot, const MeshRow& row) {
        copies.push_back({rows.size() * sizeof(row), slot * sizeof(row), sizeof(row)});
        rows.push_back(row);
    };
    constexpr size_t maxRows = 1024;
    while (!level.stale.empty() && rows.size() < maxRows) {
        const auto slot = level.stale.back();
        level.stale.pop_back();
        write(slot, {});
        if (auto& mesh = level.meshes[slot]; mesh.structure) {
            retire(level.gpu, std::exchange(mesh.structure, {}));
            level.freed.push_back({frameValue() + 1, mesh.offset, mesh.bytes});
            level.used -= mesh.bytes;
        }
        level.spare.push_back(slot);
    }
    std::erase_if(level.waiting, [](uint32_t slot) { return !level.meshes[slot].live || level.meshes[slot].structure; });
    // Only what this frame draws: the game can free anything else while the GPU still builds from it.
    const auto now = epoch.load(std::memory_order_acquire), part = now % noteParts;
    const auto drawn = size_t(std::ranges::stable_partition(level.waiting, [now](uint32_t slot) {
        return lastUse[slot].load(std::memory_order_relaxed) == now;
    }).begin() - level.waiting.begin());
    std::vector<Build> builds;
    std::vector<Job> jobs;
    builds.reserve(maxBuilds);
    VkDeviceSize scratch = 0, lacking = 0;
    uint32_t triangles = 0;
    std::vector<uint32_t> later; // No gap is large enough for these. Smaller ones may fit.
    size_t next = 0;
    for (; next < drawn && builds.size() < maxBuilds && later.size() < 16; ++next) {
        const auto slot = level.waiting[next];
        auto& mesh = level.meshes[slot];
        const auto count = mesh.key.count / 3;
        if (!builds.empty() && triangles + count > trianglesPerFrame) break;
        Build build;
        build.mesh(mesh);
        const auto needed = alignUp(build.sizes.buildScratchSize, level.alignment);
        const auto bytes = alignUp(build.sizes.accelerationStructureSize, 256);
        if (needed + level.alignment > level.scratch.size) continue; // No mesh of the game comes near this.
        if (scratch + needed + level.alignment > level.scratch.size) break;
        VkDeviceSize offset;
        if (!take(bytes, offset)) {
            lacking = std::max(lacking, bytes);
            later.push_back(slot);
            continue;
        }
        mesh.structure = createStructure(level.storage.buffer, offset, bytes, VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR);
        if (!mesh.structure) {
            giveBack(offset, bytes);
            break;
        }
        mesh.offset = offset;
        mesh.bytes = bytes;
        level.used += bytes;
        build.info.dstAccelerationStructure = mesh.structure;
        build.info.scratchData.deviceAddress = alignUp(level.scratch.address, level.alignment) + scratch;
        scratch += needed;
        triangles += count;
        const VkAccelerationStructureDeviceAddressInfoKHR reference{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR, nullptr, mesh.structure};
        write(slot, {vkGetAccelerationStructureDeviceAddressKHR(d.device, &reference), mesh.id, count,
                     {INT32_MAX, INT32_MAX, INT32_MAX}, {INT32_MIN, INT32_MIN, INT32_MIN}});
        const auto& data = build.geometry.geometry.triangles;
        const auto width = mesh.key.wide ? 4u : 2u;
        for (uint32_t first = 0; first < mesh.key.count; first += groupIndices)
            jobs.push_back({data.indexData.deviceAddress + first * width, data.vertexData.deviceAddress + VkDeviceSize(int64_t(mesh.key.base) * mesh.key.stride),
                            std::min(mesh.key.count - first, groupIndices), mesh.key.stride / 4, slot, mesh.key.wide});
        builds.push_back(build);
    }
    level.waiting.erase(level.waiting.begin(), level.waiting.begin() + next);
    level.waiting.insert(level.waiting.end(), later.begin(), later.end());
    if (lacking) evict(lacking + (8ull << 20), 0);
    const auto rowSlice = level.arena.take(std::max<size_t>(rows.size(), 1) * sizeof(MeshRow));
    const auto jobSlice = level.arena.take(std::max<size_t>(jobs.size(), 1) * sizeof(Job));
    if (!rowSlice.data || !jobSlice.data) return false;
    std::memcpy(jobSlice.data, jobs.data(), jobs.size() * sizeof(Job));

    // Earlier frames read the tables, and transfers of the game filled the buffers of a new mesh.
    barrier(cb, anyWrite, transferWrite | buildInput | buildRead | buildWrite | computeRead);
    if (!rows.empty()) {
        std::memcpy(rowSlice.data, rows.data(), rows.size() * sizeof(MeshRow));
        for (auto& copy : copies) copy.srcOffset += rowSlice.offset;
        vkCmdCopyBuffer(cb, level.arena.buffer(), level.tables.buffer, uint32_t(copies.size()), copies.data());
    }
    if (!builds.empty()) {
        std::vector<VkAccelerationStructureBuildGeometryInfoKHR> infos;
        std::vector<const VkAccelerationStructureBuildRangeInfoKHR*> ranges;
        for (auto& build : builds) {
            build.info.pGeometries = &build.geometry;
            infos.push_back(build.info);
            ranges.push_back(&build.range);
        }
        vkCmdBuildAccelerationStructuresKHR(cb, uint32_t(infos.size()), infos.data(), ranges.data());
        if (profileLevel()) profileEffect(cb, "companion: level meshes");
    }
    // The number of instances is only known on the GPU, a few frames later on the CPU.
    uint32_t live = 0, counted[noteParts];
    std::memcpy(counted, level.counters.map, sizeof(counted));
    for (const auto n : counted) live = std::max(live, n);
    out.epoch = now;
    noteUse[part].store(frameValue() + 1, std::memory_order_relaxed);
    out.built = std::min(maxInstances, (live + live / 4 + 512 + 255) & ~255u);
    level.half ^= 1;
    vkCmdFillBuffer(cb, level.tables.buffer, keysAt(level.half), keyBytes, 0);
    vkCmdFillBuffer(cb, level.tables.buffer, instancesAt, out.built * sizeof(VkAccelerationStructureInstanceKHR), 0);
    vkCmdFillBuffer(cb, level.tables.buffer, countAt, 256, 0);
    barrier(cb, transferWrite | buildWrite, computeRead | computeWrite | buildRead);

    out.scene = level.scene;
    out.notes = {level.notes.buffer, part * maxNotes * sizeof(Note), maxNotes * sizeof(Note)};
    out.meshes = {level.tables.buffer, 0, rowBytes};
    for (uint32_t i = 0; i < 2; ++i) {
        out.keys[i] = {level.tables.buffer, keysAt(level.half ^ i), keyBytes};
        out.places[i] = {level.tables.buffer, placesAt(level.half ^ i), placeBytes};
    }
    out.instances = {level.tables.buffer, instancesAt, instanceBytes};
    out.counters = {level.tables.buffer, countAt, countBytes};
    out.jobs = {level.arena.buffer(), jobSlice.offset, std::max<size_t>(jobs.size(), 1) * sizeof(Job)};
    out.jobGroups = uint32_t(jobs.size());
    if (++level.frames == 1 || level.frames % 600 == 0)
        std::fprintf(stderr, "[SOTR] Traced level frame %lu: %u instances of %zu meshes, %zu waiting, %.0f of %.0f MiB, %u draws noted, %lu evicted\n",
                     level.frames, live, level.slots.size(), level.waiting.size(), double(level.used) / (1 << 20),
                     double(level.storage.size) / (1 << 20), noted[part].load(), level.evicted);
    return true;
}
void finishWorld(VkCommandBuffer cb, const WorldFrame& frame) {
    barrier(cb, computeWrite, buildInput | buildRead | buildWrite | transferRead);
    const VkBufferCopy count{countAt, frame.epoch % noteParts * sizeof(uint32_t), sizeof(uint32_t)};
    vkCmdCopyBuffer(cb, level.tables.buffer, level.counters.buffer, 1, &count);
    // The placing passes have read the votes of the last frame.
    barrier(cb, computeRead, transferWrite);
    vkCmdFillBuffer(cb, level.tables.buffer, countAt + 256, countBytes - 256, 0);
    Build top;
    top.top(frame.built);
    top.info.dstAccelerationStructure = level.scene;
    top.info.scratchData.deviceAddress = alignUp(level.scratch.address, level.alignment);
    const auto* range = &top.range;
    vkCmdBuildAccelerationStructuresKHR(cb, 1, &top.info, &range);
    if (profileLevel()) profileEffect(cb, "companion: level instances");
    barrier(cb, buildWrite | transferWrite, traceRead | computeRead | computeWrite | hostRead);
}
void destroyWorld() {
    std::lock_guard lock(mutex);
    if (!opened) return;
    opened = false;
    release();
}
} // namespace sotr
