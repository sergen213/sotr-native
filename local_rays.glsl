// Disk rays of penumbra tiles. A lane that traces them one after another can
// hold up the whole pass, so each one becomes a separate entry of a list.
// Only XFB queries bind the full sun camera. Grid queries have c[0..82].
layout(binding = 0, std140) uniform Camera { vec4 c[94]; };
layout(binding = 1, std140) uniform Light { vec4 light[5]; };
layout(binding = 2) uniform texture2D cameraDepth;
layout(binding = 3) uniform image2DArray mask;
layout(binding = 4) uniform accelerationStructureEXT surfaces;
layout(binding = 5, std430) readonly buffer Lights { float records[]; };
layout(binding = 13, std430) readonly buffer Moving { uint moving[]; }; // Only for rays on the grid.
layout(push_constant) uniform Capture {
    int rays, spacing; // Zero spacing selects XFB.
    uint layers, complete, drawCount;
    uint offsets[4];
    float lightZ;
    int stage, history;
    uint adaptive; // Fewer disk rays, see diskStep and Receiver.
};

#ifdef CUTOUTS
#extension GL_EXT_nonuniform_qualifier : require
#include "cutouts.glsl"
#else
uint completeLayers() { return complete; }
#endif

uint cascade;
float mipFraction;
float contact(vec3 origin, vec3 direction, float start, float stop) {
    rayQueryEXT ray;
    // The instance mask excludes other cascades and the sun receiver mesh.
    // Opaque hits finish in hardware; only two-sided cutouts need an alpha test.
    uint flags = spacing == 0 ? gl_RayFlagsCullBackFacingTrianglesEXT | gl_RayFlagsTerminateOnFirstHitEXT
                              : gl_RayFlagsCullNoOpaqueEXT;
    uint instances = 0xffu;
    if (spacing == 0) {
        instances = 1u << cascade;
#ifdef CUTOUTS
        if (mipFraction < 1.0) instances |= 16u << cascade;
#endif
    }
    rayQueryInitializeEXT(ray, surfaces, flags, instances, origin, start, direction, stop);
    while (rayQueryProceedEXT(ray)) {
#ifdef CUTOUTS
        uint geometry = rayQueryGetIntersectionInstanceCustomIndexEXT(ray, false);
        if (geometry == cascade + 4u &&
                 covered(geometry, rayQueryGetIntersectionPrimitiveIndexEXT(ray, false),
                         rayQueryGetIntersectionBarycentricsEXT(ray, false), mipFraction, 0.0))
            rayQueryConfirmIntersectionEXT(ray);
#endif
    }
    if (rayQueryGetIntersectionTypeEXT(ray, true) == gl_RayQueryCommittedIntersectionNoneEXT) return 0.0;
    if (spacing == 0) return 1.0;
    float t = rayQueryGetIntersectionTEXT(ray, true);
    return smoothstep(start, 2.0 * start, t) * (1.0 - smoothstep(0.7 * stop, stop, t));
}

#ifdef LISTS
struct Receiver {
    vec4 disk; // Origin and projection of the shared disk. Zero w: nothing to lend.
    float fade, original, confidence, reuse;
    float occlusion; // Of the centre ray.
    uint id;
    uint info; // Shares its disk, has a disk, unknown mask, complete projections in 3..5, their number in 8..9, their cascades from 10.
    float weight[3];
    uint first[3]; // First ray of each projection.
};
struct Disk {
    vec3 origin;
    float start;
    vec3 u;
    float stop;
    vec3 v;
    float slope;
    vec3 dir;
    float mip;
};
layout(binding = 9, std430) coherent buffer Work {
    uvec4 rayArgs, receiverArgs; // Indirect dispatch, then the number of entries.
    uint reserved[3], diskCount;
    uvec4 overflowArgs; // Tiles without room in the lists are traced in place.
    // Receiver of each pixel in a listed tile, plus one. The first pixel of a tile first adds up
    // what the tile needs, and keeps tileOverflow if the lists have no room.
    uint slots[];
};
layout(binding = 10, std430) buffer Receivers { Receiver receivers[]; };
layout(binding = 11, std430) buffer Disks { Disk disks[]; };
// Disk and ray number, replaced by the contact. A set sign marks an unknown mask.
layout(binding = 12, std430) buffer Rays { uint list[]; };
const uint tileOverflow = ~0u;
#endif
const uint centreRay = 15u;
// Contacts on the camera-depth grid are short. The light disk is narrower than
// a pixel there, so every third ray is enough and neighbours have nothing to add.
uint diskStep() { return adaptive != 0u && spacing != 0 && rays == 13 ? 3u : 1u; }
// Opposite rays integrate a symmetric disk, even when the centre misses a
// thin blocker.
vec3 diskDirection(uint k, float slope, mat3 lightDisk) {
    float ring = float(k >> 1u);
    float radius = slope * (rays == 5 ? 0.75 : sqrt((2.0 * ring + 1.5) / float(rays)));
    float angle = 0.3926991 + ring * (rays == 5 ? 1.5707963 : 2.3999632);
    vec2 disk = radius * vec2(cos(angle), sin(angle)) * ((k & 1u) == 0u ? 1.0 : -1.0);
    return lightDisk * vec3(disk, 1.0) * inversesqrt(1.0 + radius * radius);
}
