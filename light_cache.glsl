// What surfaces send out, so that a ray can look it up where it ends.
// First choice is the last picture, at half size. Whatever was seen before and is not on the
// screen now stays in a hash table of small cubes, larger ones further away.
struct Cell { uint key, light, count, seen; };
struct Eye { vec4 right, up, forward, position, plane; };
layout(set = 1, binding = 15, std430) buffer Guide { uvec2 guide[]; }; // Distance, normal and roughness.
layout(set = 1, binding = 16, std430) buffer PastGuide { uvec2 pastGuide[]; };
layout(set = 1, binding = 17, std430) buffer Lit { uint lit[]; };
layout(set = 1, binding = 18, std430) buffer Cache { Cell cells[]; };
layout(set = 1, binding = 19, std430) buffer Eyes {
    Eye eyes[2]; // Even and odd frames.
    // Sums over the picture, also for two frames: light of the probes, and what arrives of it
    // together with the light of surfaces in the way. The gain brings their average back to what the
    // game's artists chose. So the rays move light around, and do not make a level darker.
    uint wanted[2], arrived[2];
    float gain;
};

const uint cellMask = (1u << 20) - 1u, cellProbes = 6u;

uint cellLevel(vec3 point) { return uint(clamp(ceil(log2(max(length(point), 1.0) / 500.0)), 0.0, 7.0)); }
float cellSize(vec3 point) { return 14.0 * float(1u << cellLevel(point)); }
// The point is relative to this frame's camera. Returns the cell's key and its first slot.
uvec2 cellOf(vec3 point, vec3 normal) {
    const uint level = cellLevel(point);
    const float size = 14.0 * float(1u << level);
    const ivec3 cube = ivec3(floor((point + view[viewRow].xyz) / size));
    const vec3 a = abs(normal);
    const uint axis = a.x > a.y ? (a.x > a.z ? 0u : 2u) : (a.y > a.z ? 1u : 2u);
    const uint side = axis * 2u + uint(normal[axis] < 0.0);
    uint hash = scramble(uint(cube.x) ^ level << 28);
    hash = scramble(hash + uint(cube.y) * 0x9e3779b9u ^ side << 24);
    hash = scramble(hash + uint(cube.z) * 0x85ebca6bu);
    return uvec2(scramble(hash ^ uint(cube.x) * 0xc2b2ae35u ^ uint(cube.y) << 11 ^ side) | 1u, hash & cellMask);
}
bool cachedLight(vec3 point, vec3 normal, out vec3 light) {
    const uvec2 at = cellOf(point, normal);
    for (uint i = 0u; i < cellProbes; ++i) {
        const Cell cell = cells[at.y + i & cellMask];
        if (cell.key != at.x) continue;
        light = unpackLight(cell.light);
        return cell.count > 1u;
    }
    return false;
}
void rememberLight(vec3 point, vec3 normal, vec3 light) {
    const uvec2 at = cellOf(point, normal);
    uint slot = at.y, oldest = ~0u, target = at.y;
    for (uint i = 0u; i < cellProbes; ++i) {
        slot = at.y + i & cellMask;
        const uint key = cells[slot].key;
        if (key == at.x) {
            // Many pixels can write one cell in the same frame. Any of them will do.
            const uint count = min(cells[slot].count + 1u, 48u);
            cells[slot].light = packLight(mix(unpackLight(cells[slot].light), light, 1.0 / float(count)));
            cells[slot].count = count;
            cells[slot].seen = frame.serial;
            return;
        }
        const uint seen = key == 0u ? 0u : cells[slot].seen;
        if (seen < oldest) { oldest = seen; target = slot; }
    }
    if (oldest == frame.serial) return; // Six neighbours are in use this very frame.
    cells[target].key = at.x;
    cells[target].light = packLight(light);
    cells[target].count = 1u;
    cells[target].seen = frame.serial;
}
// Where this frame's point was in the last picture: pixel of the half image, and distance.
vec3 lastPixel(vec3 point) {
    const Eye eye = eyes[~frame.serial & 1u];
    const vec3 p = point + (view[viewRow].xyz - eye.position.xyz);
    const float z = dot(p, eye.forward.xyz);
    if (z < 1.0) return vec3(-1.0);
    const vec2 uv = (vec2(dot(p, eye.right.xyz), dot(p, eye.up.xyz)) / z - eye.plane.zw) / eye.plane.xy;
    return vec3(uv * vec2(frame.size) * 0.5, z);
}
bool shownLight(vec3 point, vec3 normal, float slack, out vec3 light) {
    if (frame.history == 0u) return false;
    const vec3 at = lastPixel(point);
    const ivec2 q = ivec2(at.xy);
    if (at.z < 0.0 || any(lessThan(at.xy, vec2(0.0))) || any(greaterThanEqual(q, frame.halfSize))) return false;
    const uint i = uint(q.y * frame.halfSize.x + q.x);
    const float shown = uintBitsToFloat(pastGuide[i].x);
    if (abs(shown - at.z) > slack) return false;
    if (dot(surfaceNormal(pastGuide[i].y), normal) < 0.1) return false;
    light = unpackLight(lit[i]);
    return true;
}
