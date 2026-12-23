#pragma once
#include "render.hpp"

namespace sotr {
// One caster stream: solids of cascade 0..2 at the same index, cutouts four later.
struct CulledStream {
    uint32_t count{}, first{}; // Triangles, and the first vec4 row in the capture.
    uint32_t primitive{}; // Where the stream starts in the material table.
    uint32_t reserved{}, target{}; // Set by planCulling. Zero keeps the capture.
    uint32_t wanted{}; // What it would have reserved with enough room.
    bool held{}; // Drawn every other frame.
};
struct CullTarget {
    VkBuffer buffer{};
    VkDeviceSize capture{}, captureBytes{}, culled{}, culledBytes{};
    VkDescriptorBufferInfo draws{};
};
constexpr uint32_t maxLamps = 4;
// Lamp passes are recorded after the sun build. It works with the lamps of the
// frame before, and coversLamp tells whether that was right for this one.
void noteLamp(uint64_t frame, const Lamp&);
bool knowsLamps(uint64_t frame); // False while there are too many, or one is not readable.
bool coversLamp(const Lamp&);
// Room to give each copy, from the survivors of recent frames. The build count
// must be known while recording, and Vulkan offers no indirect one on RADV.
// Copies of cutouts start at a row whose remainder by six is the phase.
bool planCulling(const Device&, uint64_t frame, CulledStream (&)[8], uint32_t rows, uint32_t cutoutPhase);
void cullCasters(VkCommandBuffer, uint64_t frame, const ShadowFrame&, const CullTarget&, const CulledStream (&)[8], uint32_t drawCount);
void destroyCulling();
} // namespace sotr
