#pragma once
#include "affine.hpp"
#include "casters.hpp"
#include <array>
#include <vector>

namespace sotr {
// Everything the shape of a rigid shadow draw depends on, except its placement.
struct MeshKey {
    VkBuffer index{}, vertices[3]{}, scale{};
    VkDeviceSize indexOffset{}, offsets[3]{}, scaleOffset{};
    float scales[8]{}; // Texture coordinate scales while they live in mapped memory.
    uint64_t shader{};
    uint32_t indexType{}, first{}, count{}, strides[2]{}, cutout{};
    int32_t vertexOffset{};
    uint32_t zero{};
    bool operator==(const MeshKey&) const;
};
// One cascade's camera, as the game gives it to the vertex shader.
struct LightView {
    float light[4][4], camera[3];
};
struct RigidDraw {
    MeshKey key;
    LightView view;
    std::vector<std::array<float, 16>> world; // One per instance, like toClip.
    uint64_t written{}; // The last frame in which any of the source ranges changed.
    std::vector<Affine> toClip; // One per instance.
};
// Frames in which the game wrote into its vertex, index and constant pools.
void rememberGeometryBuffer(VkBuffer, VkDeviceSize size);
void forgetGeometryBuffer(VkBuffer);
void noteBufferWrite(VkBuffer, VkDeviceSize offset, VkDeviceSize size);
uint64_t lastBufferWrite(VkBuffer, VkDeviceSize offset, VkDeviceSize size);

// All functions below run under the caster scene's lock.
struct MeshRegion {
    VkBuffer buffer{};
    VkDeviceAddress address{};
    VkDeviceSize transforms{}, arena{}, arenaBytes{}, transient{}, transientBytes{}, scratch{}, scratchBytes{}, scratchAlignment{};
};
VkDeviceSize meshCacheBytes(VkDeviceSize heap, bool shared);
void configureMeshes(VkDevice, VkPhysicalDevice, const MeshRegion&);
struct StoredStructure {
    VkAccelerationStructureKHR handle{};
    VkDeviceAddress reference{};
    VkDeviceSize offset{}, bytes{};
};
struct CachedMesh : StoredStructure {
    VkDeviceSize vertices{}, vertexBytes{};
    uint64_t id{};
    uint64_t captured{}, ready{}, used{}, checked{};
    uint32_t triangles{};
    Affine fromClip{};
};
constexpr uint32_t mergedMeshes = 256; // Transforms in MeshRegion::transforms.
constexpr VkDeviceSize transformBytes = mergedMeshes * sizeof(VkTransformMatrixKHR);
CachedMesh* findMesh(const RigidDraw&, uint64_t frame);
// The draw's first instance was captured at this offset of the scene buffer.
void offerMesh(const RigidDraw&, uint64_t frame, VkDeviceSize vertices, uint32_t triangles);
bool wantsCheck(const CachedMesh&, uint64_t frame);
void checkMesh(const MeshKey&, const CachedMesh&, const Affine& toFresh, VkDeviceSize fresh, uint64_t frame);
// Around the frame's own builds: copies and checks need the untouched streams,
// the new meshes build alongside, and their size queries follow the build barrier.
void copyMeshes(VkCommandBuffer, uint64_t frame);
void buildMeshes(VkCommandBuffer);
void measureMeshes(VkCommandBuffer);
// Hundreds of overlapping instances slow the rays down. Solid instances that
// keep appearing together in a cascade are merged into one structure, which
// stands in for them only in frames that draw every one of them.
struct Placement {
    uint64_t identity, mesh; // The mesh at one bit-identical World.
    std::array<float, 16> world;
};
uint64_t placementIdentity(const CachedMesh&, const std::array<float, 16>& world);
void mergeInstances(uint32_t layer, const LightView&, uint64_t frame, const std::vector<Placement>&,
                    std::vector<VkAccelerationStructureInstanceKHR>&);
void dropOffers();
void reportMeshes(uint64_t frame);
void destroyMeshes();
} // namespace sotr
