#pragma once
#include "render.hpp"

namespace sotr {
// One caster stream: solids of cascade 0..2 at the same index, cutouts four later.
struct CulledStream {
    uint32_t count{}, first{}; // Triangles, and the first vec4 row in the capture.
    uint32_t primitive{}; // Where the stream starts in the material table.
    uint32_t reserved{}, target{}; // Set by planCulling. Zero keeps the capture.
};
struct CullTarget {
    VkBuffer buffer{};
    VkDeviceSize capture{}, captureBytes{}, culled{}, culledBytes{}, draws{}, drawBytes{};
};
// Room to give each copy, from the survivors of recent frames. The build count
// must be known while recording, and Vulkan offers no indirect one on RADV.
bool planCulling(const Device&, uint64_t frame, CulledStream (&)[8], uint32_t solidRows, uint32_t cutoutRows,
                 uint32_t cutoutPhase);
void cullCasters(VkCommandBuffer, uint64_t frame, const ShadowFrame&, const CullTarget&, const CulledStream (&)[8], uint32_t drawCount);
void destroyCulling();
} // namespace sotr
