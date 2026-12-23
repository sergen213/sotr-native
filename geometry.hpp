#pragma once
#include "affine.hpp"
#include "casters.hpp"
#include <array>
#include <cstring>
#include <vector>

namespace sotr {
// Everything the shape of a rigid shadow draw depends on, except its placement.
struct MeshKey {
    VkBuffer index{}, vertices[3]{};
    VkDeviceSize indexOffset{}, offsets[3]{};
    uint64_t shader{};
    uint32_t indexType{}, first{}, count{}, strides[2]{};
    int32_t vertexOffset{};
    bool operator==(const MeshKey&) const;
};
// One cascade's camera, as the game gives it to the vertex shader.
struct LightView {
    float light[4][4], camera[3];
};
struct RigidDraw {
    MeshKey key;
    LightView view;
    uint64_t axes{}; // Hash of the light's directions and scale.
    uint64_t written{}; // The last frame in which any of the source ranges changed.
    // One per instance, with its hash.
    std::vector<std::array<float, 16>> world;
    std::vector<uint64_t> placement;
};
inline uint64_t mix(const void* data, size_t bytes, uint64_t h = 0x9e3779b97f4a7c15u) {
    for (size_t i = 0; i + 8 <= bytes; i += 8) {
        uint64_t w;
        std::memcpy(&w, static_cast<const char*>(data) + i, sizeof(w));
        h = (h ^ w) * 0x9e3779b97f4a7c15u;
        h ^= h >> 32;
    }
    return h;
}

// Frames in which the game wrote into its vertex, index and constant pools.
void rememberGeometryBuffer(VkBuffer, VkDeviceSize size);
void forgetGeometryBuffer(VkBuffer);
void noteBufferWrite(VkBuffer, VkDeviceSize offset, VkDeviceSize size);
uint64_t lastBufferWrite(VkBuffer, VkDeviceSize offset, VkDeviceSize size);

// All functions below run under the caster scene's lock.
//
// The first capture of a solid rigid mesh keeps a copy of its triangles. From
// then on its draws are not captured: each cascade traces a few structures that
// merge the copies of all its meshes. A structure is rebuilt when the set of
// meshes in its tile of the light's plane changes and is reused otherwise.
struct MeshRegion {
    VkBuffer buffer{};
    VkDeviceAddress address{};
    VkDeviceSize transforms{}, boxes{}, arena{}, arenaBytes{}, scratch{}, scratchBytes{}, scratchAlignment{};
};
constexpr uint32_t maxPlacements = 8192, maxTiles = 64; // Per frame and per cascade.
constexpr VkDeviceSize transformBytes = maxPlacements * sizeof(VkTransformMatrixKHR);
constexpr uint32_t batchMeshes = 256; // Copied into the cache at a time.
constexpr VkDeviceSize boxBytes = batchMeshes * 6 * sizeof(int32_t);
VkDeviceSize meshCacheBytes(VkDeviceSize heap, bool shared);
void configureMeshes(VkDevice, VkPhysicalDevice, const MeshRegion&);
struct CachedMesh {
    VkDeviceSize vertices{}, vertexBytes{};
    uint64_t id{}, captured{}, used{}, checked{};
    uint32_t triangles{};
    bool bounded{};
    float center[3]{}, extent[3]{};
    Affine fromClip{}; // From the light clip space of the capture to the object.
};
struct Placement {
    uint64_t identity; // The mesh at one bit-identical World.
    uint64_t tile;
    VkDeviceSize vertices;
    uint32_t triangles;
    std::array<float, 16> world;
    Affine fromClip;
};
CachedMesh* findMesh(const RigidDraw&, uint64_t frame);
// Where an instance belongs. A moving object, or one at the edge of a cascade
// that sways with the camera, would change a merged structure again and again.
enum class Place { Outside, Restless, Tile };
Place place(const CachedMesh&, const RigidDraw&, uint32_t instance, uint32_t layer, uint64_t frame, Placement&);
// The draw's first instance was captured at this offset of the scene buffer.
bool offerMesh(const RigidDraw&, uint64_t frame, VkDeviceSize vertices, uint32_t triangles);
bool wantsCheck(const CachedMesh&, uint64_t frame);
bool checkMesh(const RigidDraw&, CachedMesh&, VkDeviceSize fresh, uint64_t frame);
// Appends the instances of one cascade. False if they cannot hold every mesh.
bool mergeMeshes(uint32_t layer, const LightView&, uint64_t frame, const std::vector<Placement>&,
                 std::vector<VkAccelerationStructureInstanceKHR>&);
// Around the frame's own builds: copies and checks need the untouched streams,
// the merged structures build alongside, and size queries follow the build barrier.
void copyMeshes(VkCommandBuffer, uint64_t frame);
void buildMeshes(VkCommandBuffer);
void measureMeshes(VkCommandBuffer);
void resetMeshes(); // Forget what the previous frame scheduled but never recorded.
void reportMeshes(uint64_t frame);
void destroyMeshes();
} // namespace sotr
