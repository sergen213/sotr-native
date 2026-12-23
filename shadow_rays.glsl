// Rays that only some lanes of a wave need go through a list and run in full
// waves. Tracing them in place leaves most of the wave idle.
layout(binding = 4) uniform accelerationStructureEXT casters;
#ifdef CUTOUTS
#extension GL_EXT_nonuniform_qualifier : require
#include "cutouts.glsl"
#else
uint completeLayers() { return complete; }
#endif

#ifdef LISTS
struct Ray {
    vec3 origin;
    float mip;
    vec3 direction; // The hit distance and weight replace X and Y.
    uint unknown;
};
struct Pixel {
    uint id;
    uint info; // Extra rays in 0..1, unknown mask in 2, projections in 4..6, their cascades from 8.
    uint normal;
    float footprint, confidence, coverage;
    float hit[2];
    float outer[2]; // Weights of the later projections.
    uint first[3];  // First ray of each projection.
};
const uint tileColumns = 256u;
layout(binding = 9, std430) buffer Work {
    uvec4 rayArgs, pixelArgs; // Indirect dispatch, then the number of entries.
    uint reserved[4];
    // Tiles that trace in place, X and Y: most pixels want rays, or the lists have no room.
    // They run in rows, as 4K has more tiles than some devices dispatch at once.
    uvec4 tileArgs;
    uint tiles[];
};
layout(binding = 10, std430) buffer Pixels { Pixel pixels[]; };
layout(binding = 11, std430) buffer Rays { Ray list[]; };
#endif

uint cascade;
float mipFraction;
float sheetContact(float t) { return smoothstep(0.5, 1.0, t) * (1.0 - smoothstep(175.0, 250.0, t)); }
// Return distance and occlusion. Keep partial contacts separate so a
// fading camera sheet cannot hide a solid caster farther along the ray.
vec2 blocker(vec3 origin, vec3 direction) {
    rayQueryEXT ray;
    vec2 contact = vec2(0);
    // Stop at the first accepted blocker, as in the directional DXR pass.
    // Instance masks select a single light projection, including its cutouts.
    // Only opaque XFB is single-sided. Hardware resolves those hits directly.
    uint instances = (1u << cascade) | (cascade == 0u ? 8u : 0u);
#ifdef CUTOUTS
    if (mipFraction < 1.0) instances |= 16u << cascade;
#endif
    // ShadowLib's directional ray is unbounded. The cascade selects casters,
    // not ray length: tilted rays reach the clamped depth plane later than the centre ray.
    // Rays is never zero. RADV 26.3 builds a 3% slower traversal loop, with the same result,
    // when it knows that non-opaque hits are never culled.
    const uint flags = rays > 0 ? gl_RayFlagsCullBackFacingTrianglesEXT | gl_RayFlagsTerminateOnFirstHitEXT : gl_RayFlagsCullNoOpaqueEXT;
    rayQueryInitializeEXT(ray, casters, flags, instances, origin, 0.0, direction, 1e32);
    while (rayQueryProceedEXT(ray)) {
        uint geom = rayQueryGetIntersectionInstanceCustomIndexEXT(ray, false);
        if (geom == 3u) {
            // A camera depth sheet has no off-screen continuation. It can
            // establish a contact, not a distant wall or its own silhouette.
            float t = rayQueryGetIntersectionTEXT(ray, false);
            float w = sheetContact(t);
            if (w == 1.0) rayQueryConfirmIntersectionEXT(ray);
            else if (w > contact.y) contact = vec2(t, w);
        }
#ifdef CUTOUTS
        // Directional ShadowLib c25.x adds three mip levels on High, zero on Ultra.
        else if (geom == cascade + 4u &&
                 covered(geom, rayQueryGetIntersectionPrimitiveIndexEXT(ray, false),
                         rayQueryGetIntersectionBarycentricsEXT(ray, false), mipFraction, rays == 1 ? 3.0 : 0.0))
            rayQueryConfirmIntersectionEXT(ray);
#endif
    }
    return rayQueryGetIntersectionTypeEXT(ray, true) == gl_RayQueryCommittedIntersectionNoneEXT
        ? contact : vec2(rayQueryGetIntersectionTEXT(ray, true), 1.0);
}

