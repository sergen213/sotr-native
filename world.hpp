#pragma once
#include "render.hpp"
#include <span>

namespace sotr {
// The level as the rays of indirect light and reflections see it. The game's rigid vertex
// shaders all pull a position as three floats from their first stream, and place it with one
// matrix per instance. So a structure can read the game's own buffers, and each mesh is built
// once. Recording threads only note where a draw keeps its matrices, and a compute pass reads
// them: for the CPU every cache line there is a round trip over the bus.

// The descriptor set with the positions if a vertex shader places rigid triangles that way: 2, or 4
// in front of tessellation. Otherwise 0.
uint8_t rigidMeshSet(std::span<const uint32_t> code);

struct MeshDraw {
    VkBuffer indices, vertices, matrices;
    VkDeviceSize indexOffset, vertexOffset, vertexBytes, matrixOffset;
    uint32_t count, instances, stride; // Indices per instance. The stride is in bytes.
    int32_t base;
    bool wide, cutout, displaced; // 32-bit indices. Cutout: the fragment shader can discard. Displaced: by tessellation.
};
void noteMesh(const Device&, const MeshDraw&); // Any recording thread.
void forgetMeshes(VkBuffer); // The game destroys it.
void forgetMeshes(VkBuffer, VkDeviceSize offset, VkDeviceSize bytes); // The game writes into it.
void advanceWorld(); // Before the game records a frame, on its render thread.

// Mirrored in world.glsl.
constexpr uint32_t maxNotes = 8192, maxPlaces = 32768, maxInstances = 16384;
struct WorldFrame {
    VkAccelerationStructureKHR scene{};
    VkDescriptorBufferInfo notes{}, meshes{}, keys[2]{}, places[2]{}, instances{}, counters{}, jobs{}; // New, then old.
    uint32_t epoch{}, built{}, jobGroups{}; // Instances that the top level build reads; groups of the bounds pass.
};
bool openWorld(const Device&); // Allocates. Not on a thread that records a frame.
// Builds what was drawn for the first time, then clears this frame's tables for the two placing passes.
bool beginWorld(const Device&, VkCommandBuffer, WorldFrame&);
void finishWorld(VkCommandBuffer, const WorldFrame&); // The top level, after both passes.
void destroyWorld(); // The device is idle.
} // namespace sotr
