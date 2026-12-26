// Shared by all passes of traced indirect light and reflections.
// Set 0 is what the game bound for its own indirect light pass, right before we replace the
// light in it. One variant of that pass has an extra texture at binding 13, which moves the rest.
#extension GL_EXT_samplerless_texture_functions : require
#ifndef FLAGGED
#define FLAGGED 0
#endif

layout(set = 0, binding = 1, std140) uniform View { vec4 view[94]; };
layout(set = 0, binding = 2, std140) uniform Lists { vec4 lists[7]; };
layout(set = 0, binding = 3, std140) uniform Tiles { vec4 grid; };
layout(set = 0, binding = 4) uniform texture2D gameDepth;
layout(set = 0, binding = 5) uniform texture2D gameNormal;  // Octahedral normal, metal and occlusion in one channel.
layout(set = 0, binding = 6) uniform texture2D gameSurface; // Square root of the base colour, roughness.
layout(set = 0, binding = 8) uniform texture2D gameLight;   // Lit by the sun and lamps only, exposed.
layout(set = 0, binding = 14 + FLAGGED, std430) readonly buffer Probes { float probes[]; };
layout(set = 0, binding = 15 + FLAGGED) uniform textureCubeArray probeIrradiance;
layout(set = 0, binding = 16 + FLAGGED) uniform textureCubeArray probeRadiance;
layout(set = 0, binding = 17 + FLAGGED, std430) readonly buffer Exposure { float exposure[]; };
layout(set = 0, binding = 20 + FLAGGED, std430) readonly buffer Masks { uint masks[]; };
layout(set = 0, binding = 24 + FLAGGED) writeonly uniform image2D gameOutput;
layout(set = 0, binding = 27 + FLAGGED) uniform sampler probeSampler;

layout(set = 1, binding = 0, std430) readonly buffer Frame {
    ivec2 size, halfSize;
    uint epoch, instances, serial, history; // Frames since the history started. Zero: there is none.
    float reach;
    uint features, reserved[2];
} frame;

const float pi = 3.14159265;
const uint traceMatt = 1u, traceMirror = 2u, traceTurns = 4u; // In turns: every other pixel per frame.
const float roughest = 0.6; // Rougher surfaces show no reflection that one could tell from matt light.

// The pixel of the half image that an invocation traces, and the one that has to wait a frame.
ivec2 tracedPixel(ivec2 at, out ivec2 waits) {
    if ((frame.features & traceTurns) == 0u) {
        waits = ivec2(-1);
        return at;
    }
    at.x = 2 * at.x + (at.y + int(frame.serial) & 1);
    waits = ivec2(at.x ^ 1, at.y);
    return at;
}
// The pixel of the full image that stands for a pixel of the half image. Four frames see all of them.
ivec2 fullPixel(ivec2 q) {
    const ivec2 order[4] = ivec2[](ivec2(0, 0), ivec2(1, 1), ivec2(1, 0), ivec2(0, 1));
    return min(2 * q + order[frame.serial & 3u], frame.size - 1);
}
// Distance along the view axis, in centimetres like everything here. Zero is the sky.
float distanceAt(ivec2 pixel) {
    const float depth = texelFetch(gameDepth, pixel, 0).x;
    return depth > 0.0 ? 1.0 / (depth * view[18].x + view[18].y) : 0.0;
}
// Relative to the camera: at the far end of a level a float no longer resolves a millimetre.
vec3 positionAt(vec2 pixel, float z) {
    const vec2 uv = pixel * view[42].zw + view[42].xy;
    const vec2 plane = (uv * view[17].xy + view[17].zw) * z;
    return plane.x * view[79].xyz + plane.y * view[80].xyz + z * view[81].xyz;
}
const uint viewRow = 82; // The camera's position.

vec3 octahedral(vec2 e) {
    vec3 n = vec3(e, 1.0 - abs(e.x) - abs(e.y));
    if (n.z < 0.0) n.xy = (1.0 - abs(n.yx)) * mix(vec2(-1.0), vec2(1.0), greaterThanEqual(n.xy, vec2(0.0)));
    return normalize(n);
}
vec2 octahedralEncode(vec3 n) {
    n /= abs(n.x) + abs(n.y) + abs(n.z);
    return n.z >= 0.0 ? n.xy : (1.0 - abs(n.yx)) * mix(vec2(-1.0), vec2(1.0), greaterThanEqual(n.xy, vec2(0.0)));
}
// Leaves and skin have a sheen of their own that has nothing to do with a mirror.
float roughnessAt(ivec2 pixel) { return texelFetch(gameNormal, pixel, 0).a < 0.17 ? 1.0 : texelFetch(gameSurface, pixel, 0).a; }
vec3 normalAt(ivec2 pixel) { return octahedral(texelFetch(gameNormal, pixel, 0).xy * 2.0 - 1.0); }
// The plane of the surface itself, without its normal map. Takes the closer neighbour on each axis.
vec3 facing(ivec2 pixel, vec3 position, float z, vec3 normal) {
    vec3 edges[2];
    for (int axis = 0; axis < 2; ++axis) {
        const ivec2 along = axis == 0 ? ivec2(1, 0) : ivec2(0, 1);
        const ivec2 a = min(pixel + along, frame.size - 1), b = max(pixel - along, ivec2(0));
        const float za = distanceAt(a), zb = distanceAt(b);
        edges[axis] = abs(za - z) < abs(zb - z) && a != pixel || b == pixel ? positionAt(vec2(a) + 0.5, za) - position
                                                                           : position - positionAt(vec2(b) + 0.5, zb);
    }
    const vec3 n = cross(edges[0], edges[1]);
    const float size = length(n);
    if (!(size > 1e-6)) return normal;
    return n / (dot(n, position) > 0.0 ? -size : size); // Towards the camera, which is the origin.
}

// A ray must not start inside its own surface, nor go into it. Far away a pixel covers
// centimetres, and so does the error of its depth.
vec3 lifted(vec3 direction, vec3 plane) {
    const float under = dot(direction, plane);
    return under < 0.01 ? normalize(direction + (0.02 - 2.0 * min(under, 0.0)) * plane) : direction;
}
vec3 liftedOrigin(vec3 position, vec3 plane, float z) { return position + plane * (0.3 + 0.0015 * z); }

// Normal and roughness of a half image pixel.
uint packSurface(vec3 normal, float rough) {
    const uvec2 e = uvec2((octahedralEncode(normal) * 0.5 + 0.5) * 4095.0 + 0.5);
    return e.x | e.y << 12 | uint(clamp(rough, 0.0, 1.0) * 255.0 + 0.5) << 24;
}
vec3 surfaceNormal(uint p) { return octahedral(vec2(p & 4095u, p >> 12 & 4095u) / 4095.0 * 2.0 - 1.0); }
float surfaceRoughness(uint p) { return float(p >> 24) / 255.0; }

float luminance(vec3 c) { return dot(c, vec3(0.2126, 0.7152, 0.0722)); }
uint packLight(vec3 c) { // Shared exponent, 9 bits per channel.
    if (any(isnan(c)) || any(isinf(c))) c = vec3(0.0); // One such pixel of the game would spread everywhere.
    c = clamp(c, 0.0, 65408.0);
    const float top = max(max(c.r, c.g), max(c.b, 1e-6));
    int e = max(-16, int(floor(log2(top)))) + 1 + 15;
    float scale = exp2(float(e - 15 - 9));
    if (int(floor(top / scale + 0.5)) == 512) { scale *= 2.0; ++e; }
    const uvec3 m = uvec3(floor(c / scale + 0.5));
    return m.r | m.g << 9 | m.b << 18 | uint(e) << 27;
}
vec3 unpackLight(uint p) {
    return vec3(p & 511u, p >> 9 & 511u, p >> 18 & 511u) * exp2(float(p >> 27) - 24.0);
}

uint scramble(uint x) {
    x ^= x >> 16; x *= 0x7feb352du;
    x ^= x >> 15; x *= 0x846ca68bu;
    return x ^ x >> 16;
}
