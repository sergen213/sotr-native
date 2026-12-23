// The surface point of a pixel, its projections and its rays towards the sun.
layout(binding = 1, std140) uniform Sun { vec4 sun[12]; };
// The filter's half-resolution scratch holds the distance of each first hit until the rays are done.
// All bits set: a pixel without a ray. The scale keeps the second highest bit of a distance free.
#define firstHit(id) data[imageSize(mask).x * imageSize(mask).y + ((id) >> 1)][(id) & 1]
const uint noRay = ~0u, unknownHit = 0x80000000u, special = 0x40000000u;
// A hit at zero must differ from a miss. The clamps lie far outside what changes a result.
uint packHit(vec2 hit) { return hit.y > 0.0 ? floatBitsToUint(clamp(hit.x, 1e-18, 1e9) * exp2(-32.0)) : 0u; }
float hitDistance(uint hit) { return uintBitsToFloat(hit & 0x3fffffffu) * exp2(32.0); }
// Bits of a special pixel that no visibility or radius uses. They are gone before the filter runs.
const uint partialHit = 0x8000u, overlapping = 0x80000000u;
vec3 reconstruct(vec2 fragment, float depth) {
    float z = 1.0 / max(depth * c[18].x + c[18].y, 1e-6);
    vec2 uv = fragment * c[42].zw + c[42].xy;
    vec2 xy = (uv * c[17].xy + c[17].zw) * z;
    xy.x -= (c[73].x * z + c[73].y) * c[73].z;
    xy.y -= (c[74].x * z + c[74].y) * c[74].z;
    return vec3(xy, z);
}

// Use the neighbour on the same side of a silhouette, not a normal spanning
// the sky or the far wall. The receiver here uses pixel centres.
vec3 tangentAt(ivec2 pixel, ivec2 stepXY, float depth, vec3 view) {
    float a = texelFetch(cameraDepth, pixel - stepXY, 0).r;
    float b = texelFetch(cameraDepth, pixel + stepXY, 0).r;
    return abs(a - depth) < abs(b - depth)
        ? view - reconstruct(vec2(pixel - stepXY) + 0.5, a)
        : reconstruct(vec2(pixel + stepXY) + 0.5, b) - view;
}

// XFB captures gl_Position before the caster viewport's negative-height flip.
vec3 lightClip(vec3 uvz) {
    return vec3((uvz.xy * 2.0 - 1.0) * vec2(1, -1), uvz.z);
}

bool inside(vec3 p) {
    return all(greaterThanEqual(p, vec3(0))) && all(lessThan(p, vec3(1)));
}

// Directional light c17.x is in degrees. World-space distances are cm.
const float solarRadius = radians(0.69813168);
vec3 origin, center, normal;
mat2 discToClip;
float footprint, confidence, native, coverage;
vec3 view, toSun;

// The directional shadow raygen draws azimuth and cos(theta) uniformly.
uint noise;
float randomUnit() {
    noise ^= noise << 13;
    noise ^= noise >> 17;
    noise ^= noise << 5;
    return float(noise) * (1.0 / 4294967296.0);
}
vec3 discRay() {
    float angle = 6.2831853 * randomUnit();
    // Form sin(theta) from 1 - cos(theta) to keep small angles precise.
    float d = (1.0 - cos(solarRadius)) * (1.0 - randomUnit());
    vec2 offset = sqrt(d * (2.0 - d)) * vec2(cos(angle), sin(angle));
    return (1.0 - d) * center + vec3(discToClip * offset, 0);
}
vec2 traceDisc() {
    if ((layers & (1u << cascade)) == 0u) return vec2(0);
    return blocker(origin, discRay());
}
// Interior projections share a basis. The final one is independent, even
// in a one-cascade view. Test the actual ray origin as well as the receiver.
float projectSun(int first) {
    int last = floatBitsToInt(c[93].y);
    if (last < 0 || last > 3) return 0.0;
    mat3 basis;
    float weight = 0.0;
    for (int layer = first; layer <= last; ++layer) {
        // A missing inner pass still owns its footprint. Blend from the
        // raster map there instead of promoting a coarse LOD over the box.
        if ((layers >> layer) == 0u) break;
        if (!(sun[8].x == 0.0 || (sun[8].x == 1.0 && sun[8].y <= float(layer)))) continue;
        int row = layer == last ? 55 : 51;
        basis = mat3(c[row].xyz, c[row+1].xyz, c[row+2].xyz);
        vec3 uvz = basis * view + c[row+3].xyz;
        if (layer != last) {
            int k = 48 - 2 * layer;
            uvz = uvz * c[k].xyz + c[k+1].xyz;
            for (int i = 0; i < 3; ++i) basis[i] *= c[k].xyz;
        }
        vec3 test = uvz + basis[2] * (c[44].w * sun[7].w);
        if (!inside(test) || !inside(uvz)) continue;
        mat3 axes = transpose(basis);
        float unitZ = length(axes[2]);
        if (!(unitZ > 0.0 && unitZ < 1.0 && min(dot(axes[0], axes[0]), dot(axes[1], axes[1])) > 0.0)) continue;
        toSun = axes[2] * (lightZ / unitZ);
        // ShadowLib c14: bias along the light/view blend, not the normal.
        float bias = 2.0 + pow(view.z / 250.0, 1.1);
        vec3 ray = uvz + basis * (normalize(mix(toSun, vec3(0, 0, -1), 0.3)) * bias);
        vec3 edge = max(max(abs(test - 0.5), abs(uvz - 0.5)), abs(ray - 0.5)) * 2.0;
        if (any(greaterThanEqual(edge, vec3(1)))) continue;
        float fadeStart = min(c[49-layer].w, 0.85);
        weight = 1.0 - max(smoothstep(fadeStart, 1.0, max(edge.x, edge.y)),
                            smoothstep(0.95, 1.0, edge.z));
        cascade = uint(layer);
        origin = lightClip(ray);
        origin.z += float(layer) * 8.0;
        center = vec3(0, 0, lightZ * unitZ);
        break;
    }
    if (weight <= 0.0) return 0.0;
    // ShadowLib's disk basis is tied to the world sun, independent of
    // camera roll and of the atlas packing chosen for this frame.
    mat3 world = mat3(c[79].xyz, c[80].xyz, c[81].xyz);
    vec3 w = world * toSun;
    vec3 u = normalize(abs(w.x) > abs(w.y) ? vec3(-w.z, 0, w.x) : vec3(0, w.z, -w.y));
    mat3 toLight = basis * transpose(world);
    discToClip = mat2((toLight * u).xy * vec2(2, -2),
                      (toLight * cross(w, u)).xy * vec2(2, -2));
    return weight;
}

// Everything before the first ray. False: this pixel keeps the native map.
bool receive(ivec2 pixel) {
    if (any(lessThan(pixel, ivec2(1))) || any(greaterThanEqual(pixel + 1, imageSize(mask)))) return false;
    float depth = texelFetch(cameraDepth, pixel, 0).r;
    if (!(depth > 0.0 && depth <= 1.0)) return false;
    view = reconstruct(vec2(pixel) + 0.5, depth);
    coverage = projectSun(0);
    if (!(coverage > 0.0)) return false;
    native = imageLoad(mask, pixel).r;
    if (coverage == 1.0 && ((layers & (1u << cascade)) == 0u ||
        (native <= 0.0 && (completeLayers() & (1u << cascade)) == 0u))) return false;
    mipFraction = (view.z - 2500.0) / 2500.0;
    vec3 dx = tangentAt(pixel, ivec2(1, 0), depth, view);
    vec3 dy = tangentAt(pixel, ivec2(0, 1), depth, view);
    vec2 pitch = abs(c[17].xy * c[42].zw) * view.z;
    footprint = max(pitch.x, pitch.y);
    if (!(footprint > 0.0)) return false;
    float slope = max(abs(dx.z), abs(dy.z)) / footprint;
    if (slope >= 6.0) return false;
    normal = cross(dx, dy);
    if (dot(normal, normal) < 1e-16) return false;
    normal = normalize(normal);
    if (dot(normal, view) > 0.0) normal = -normal;
    confidence = (1.0 - smoothstep(2.0, 6.0, slope)) * smoothstep(0.0, 0.24, dot(normal, toSun));
    if (!(confidence > 0.0)) return false;
    // First pass uses the 4x4 repeating pattern from c22.x. Keep the
    // refinement rays independent of that pattern to break up visible tiling.
    noise = uint(indexAt(pixel & 3, imageSize(mask))) * 1664525u + 1013904223u;
    return true;
}
