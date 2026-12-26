// Follow a ray through the traced level and find the light that comes back along it.
layout(set = 1, binding = 1) uniform accelerationStructureEXT scene;
layout(set = 1, binding = 9, std430) buffer Counters { uint live, reserved[63], votes[]; };

// Neighbours in space and time get directions that are far apart: a Hilbert curve
// over the pixels feeds a low discrepancy sequence.
uint hilbert(uvec2 p) {
    uint index = 0u;
    for (uint s = 32u; s > 0u; s >>= 1) {
        const uvec2 r = uvec2(notEqual(p & s, uvec2(0u)));
        index += s * s * (3u * r.x ^ r.y);
        if (r.y == 0u) {
            if (r.x == 1u) p = 63u - p;
            p = p.yx;
        }
    }
    return index;
}
vec2 sampleAt(ivec2 q, uint salt) {
    const uint n = hilbert(uvec2(q) + salt * uvec2(23u, 41u) & 63u) + 288u * (frame.serial & 63u);
    return fract(0.5 + float(n) * vec2(0.75487766624669276, 0.56984029099805327));
}
// Whether the picture shows a point: 1 if it does, -1 if one can see through the place, 0 if it cannot tell.
int shownAt(vec3 point) {
    const float z = dot(point, view[81].xyz);
    if (z < 5.0) return 0;
    const vec2 plane = vec2(dot(point, view[79].xyz), dot(point, view[80].xyz)) / z;
    const vec2 pixel = ((plane - view[17].zw) / view[17].xy - view[42].xy) / view[42].zw;
    if (any(lessThan(pixel, vec2(0.0))) || any(greaterThanEqual(pixel, vec2(frame.size)))) return 0;
    const float shown = distanceAt(ivec2(pixel));
    return shown == 0.0 || shown > 1.01 * z + 2.0 ? -1 : shown > 0.99 * z - 2.0 ? 1 : 0;
}
// Some rays say for each thing in the level whether the picture agrees that it is there.
void vote(int place, int shown, uint seed) {
    if (shown != 0 && (seed & 6u) == 0u) atomicAdd(votes[place], shown > 0 ? 1u : 0x10000u);
}
struct Found {
    bool hit, known; // Known: some picture showed the place, so its light is not a guess.
    float t;
    vec3 light;
};
Found follow(vec3 origin, vec3 direction, uint seed) {
    rayQueryEXT ray;
    rayQueryInitializeEXT(ray, scene, gl_RayFlagsCullBackFacingTrianglesEXT, 0xff, origin, 0.05, direction, frame.reach);
    // Leaves, fences and things that fade have holes. Off the screen about half of the rays pass, and
    // also far away, where it does not matter which.
    while (rayQueryProceedEXT(ray)) {
        seed = scramble(seed + uint(rayQueryGetIntersectionPrimitiveIndexEXT(ray, false)));
        const float t = rayQueryGetIntersectionTEXT(ray, false);
        int there = 0;
        if (t < 400.0) {
            there = shownAt(origin + t * direction);
            vote(rayQueryGetIntersectionInstanceCustomIndexEXT(ray, false), there, seed);
        }
        if (there > 0 || there == 0 && (seed & 1u) != 0u) rayQueryConfirmIntersectionEXT(ray);
    }
    Found found = Found(false, false, frame.reach, vec3(0.0));
    if (rayQueryGetIntersectionTypeEXT(ray, true) != gl_RayQueryCommittedIntersectionTriangleEXT) return found;
    const float t = rayQueryGetIntersectionTEXT(ray, true);
    const vec3 point = origin + t * direction;
    // Displaced ground is there, but the picture shows it a hand higher or lower.
    const bool uneven = rayQueryGetIntersectionInstanceShaderBindingTableRecordOffsetEXT(ray, true) != 0u;
    if (!uneven) {
        const int there = shownAt(point);
        vote(rayQueryGetIntersectionInstanceCustomIndexEXT(ray, true), there, seed);
        if (there < 0) return found;
    }
    vec3 corners[3];
    rayQueryGetIntersectionTriangleVertexPositionsEXT(ray, true, corners);
    vec3 wall = normalize(mat3(rayQueryGetIntersectionObjectToWorldEXT(ray, true)) * cross(corners[1] - corners[0], corners[2] - corners[0]));
    if (dot(wall, direction) > 0.0) wall = -wall;
    found.hit = true;
    found.t = t;
    vec3 light;
    found.known = shownLight(point, wall, uneven ? 20.0 + 0.1 * length(point) : 2.0 + 0.015 * length(point), light) ||
                  cachedLight(point, wall, light);
    if (uneven && !found.known) {
        const vec3 up = cellSize(point) * wall;
        found.known = cachedLight(point + up, wall, light) || cachedLight(point - up, wall, light);
    }
    if (found.known) {
        // Few rays meet a bulb or a flame. A single one must not light a spot for half a second.
        const float most = 8.0 / max(exposure[5], 1e-6);
        found.light = light * min(1.0, most / max(max(light.r, max(light.g, light.b)), 1e-6));
    }
    return found;
}
