// The game's own indirect light: boxes in the level, each with a small cube of irradiance and a
// larger one of radiance. Rays that leave the traced level end in the radiance of these probes.
#if FLAGGED
layout(set = 0, binding = 13) uniform utexture2D gameIndoors;
#endif
struct ProbeSet {
    uint count;
    uint layers[4]; // Radiance in the low half, irradiance in the high half.
    float weights[4];
};

float smoothFall(float t) { return 1.0 - t * t * (3.0 - 2.0 * t); }

// Which probes light a point, in the game's order and with its weights. Every 8x8 tile of
// the screen has a mask of candidates.
ProbeSet probesAt(vec3 position, vec3 normal, uvec2 pixel) {
    ProbeSet found;
    found.count = 0u;
    const uvec3 g = floatBitsToUint(grid.xyz);
    const uvec2 tile = min(pixel / 8u, g.xy - 1u);
    const uint index = tile.y * g.x + tile.x, total = min(floatBitsToUint(lists[1].y), 64u), first = floatBitsToUint(lists[1].z);
    if (total == 0u) return found;
    const uint range = masks[g.z * 22u + index];
    const uint last = min(total - 1u, range & 0xffffu) >> 5;
#if FLAGGED // This variant tells probes for inside and outside of a building apart.
    const uint kind = texelFetch(gameIndoors, ivec2(pixel), 0).x != 0u ? 64u : 128u;
#else
    const uint kind = 0u;
#endif
    float covered = 0.0;
    for (uint word = range >> 21; word <= last && covered < 1.0; ++word) {
        for (uint bits = masks[g.z * 8u + index * 2u + word]; bits != 0u && covered < 1.0 && found.count < 4u; bits &= bits - 1u) {
            const uint p = (first + word * 32u + uint(findLSB(bits))) * 40u;
            const uint flags = floatBitsToUint(probes[p + 36u]);
            if ((flags & kind) != kind) continue;
            if ((flags & 256u) != 0u && (probes[p + 39u] < position.z) != ((flags & 512u) != 0u)) continue;
            if ((flags & 16u) != 0u) {
                const vec4 a = vec4(probes[p + 4u], probes[p + 5u], probes[p + 6u], probes[p + 7u]);
                const vec4 b = vec4(probes[p + 8u], probes[p + 9u], probes[p + 10u], probes[p + 11u]);
                if (min(dot(a, vec4(position, 1.0)), dot(b, vec4(position, 1.0))) < 0.0) continue;
            }
            const vec3 away = position - vec3(probes[p], probes[p + 1u], probes[p + 2u]);
            const mat3 axes = mat3(probes[p + 24u], probes[p + 25u], probes[p + 26u], probes[p + 27u], probes[p + 28u],
                                   probes[p + 29u], probes[p + 30u], probes[p + 31u], probes[p + 32u]);
            const vec3 inside = (vec3(probes[p + 15u], probes[p + 16u], probes[p + 17u]) - away * axes) *
                                vec3(probes[p + 12u], probes[p + 13u], probes[p + 14u]);
            if (max(abs(inside.x), max(abs(inside.y), abs(inside.z))) >= 1.0) continue;
            // Full strength in the middle, and it fades towards the sides of the box.
            const vec3 s = inside * inside;
            const float side = 1.0 - (1.0 - s.x) * (1.0 - s.y) * (1.0 - s.z);
            const float core = probes[p + 3u] * (1.0 + clamp(dot(normalize(away), normal), 0.0, 1.0) * (probes[p + 33u] - 1.0));
            const float weight = probes[p + 34u] * smoothFall(clamp((side - core) / (1.0 - core), 0.0, 1.0));
            const float share = clamp(weight - covered, 0.0, 1.0);
            if (share < 1e-3) continue;
            covered += share;
            found.layers[found.count] = floatBitsToUint(probes[p + 37u]);
            found.weights[found.count++] = share;
        }
    }
    return found;
}
vec3 probeLight(ProbeSet p, vec3 direction) {
    vec3 light = vec3(0.0);
    for (uint i = 0u; i < p.count; ++i)
        light += p.weights[i] * textureLod(samplerCubeArray(probeRadiance, probeSampler), vec4(direction, float(p.layers[i] & 0xffffu)), 4.0).rgb;
    return light;
}
vec3 probeAmbient(ProbeSet p, vec3 normal) {
    vec3 light = vec3(0.0);
    for (uint i = 0u; i < p.count; ++i)
        light += p.weights[i] * textureLod(samplerCubeArray(probeIrradiance, probeSampler), vec4(normal, float(p.layers[i] >> 16)), 0.0).rgb;
    return light;
}
