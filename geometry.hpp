#pragma once
#include "casters.hpp"
#include <vector>

namespace sotr {
// Rows map a column vector: out = m * (x, y, z, 1).
struct Affine { double m[3][4]; };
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
struct RigidDraw {
    MeshKey key;
    uint64_t written{}; // The last frame in which any of the source ranges changed.
    std::vector<Affine> toClip; // One per instance.
};
// D3D-style row vectors, as in WorldBuffer: false unless light and world are affine.
bool objectToClip(const float light[4][4], const float camera[3], const float world[4][4], Affine& out);
bool invert(const Affine&, Affine& out);
Affine compose(const Affine& outer, const Affine& inner);

// Frames in which the game wrote into its vertex, index and constant pools.
void rememberGeometryBuffer(VkBuffer, VkDeviceSize size);
void forgetGeometryBuffer(VkBuffer);
void noteBufferWrite(VkBuffer, VkDeviceSize offset, VkDeviceSize size);
uint64_t lastBufferWrite(VkBuffer, VkDeviceSize offset, VkDeviceSize size);

// All functions below run under the caster scene's lock.
struct MeshRegion {
    VkBuffer buffer{};
    VkDeviceAddress address{};
    VkDeviceSize arena{}, arenaBytes{}, transient{}, transientBytes{}, scratch{}, scratchBytes{}, scratchAlignment{};
};
VkDeviceSize meshCacheBytes(VkDeviceSize heap, bool shared);
void configureMeshes(VkDevice, VkPhysicalDevice, const MeshRegion&);
struct CachedMesh {
    VkAccelerationStructureKHR handle{};
    VkDeviceAddress reference{};
    VkDeviceSize offset{}, bytes{}, vertices{}, vertexBytes{};
    uint64_t captured{}, ready{}, used{}, checked{};
    uint32_t triangles{};
    Affine fromClip{};
};
CachedMesh* findMesh(const RigidDraw&, uint64_t frame);
// The draw's first instance was captured at this offset of the scene buffer.
void offerMesh(const RigidDraw&, uint64_t frame, VkDeviceSize vertices, uint32_t triangles);
bool wantsCheck(const CachedMesh&, uint64_t frame);
void checkMesh(const MeshKey&, const CachedMesh&, const Affine& toFresh, VkDeviceSize fresh, uint64_t frame);
// Around the frame's own builds: copies and checks need the captured vertices,
// the builds share their batch and the size queries follow the build barrier.
void copyMeshes(VkCommandBuffer, uint64_t frame);
void buildMeshes(VkCommandBuffer);
void measureMeshes(VkCommandBuffer);
void dropOffers();
void reportMeshes(uint64_t frame);
void destroyMeshes();
} // namespace sotr
