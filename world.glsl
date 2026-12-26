// The tables of world.cpp. Each frame starts with empty new tables: one pass enters what the
// camera drew, a second one carries over what it only cannot see right now.
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_buffer_reference_uvec2 : require

const uint slotMask = 16383u, placeCount = 32768u, maxInstances = 16384u, maxProbes = 192u;
// Flags of a place. Two counters are what rays found out, see judge(). The third is for how many
// frames the camera drew the mesh right here.
const uint moving = 1u, cutout = 2u, absent = 4u, displaced = 8u, rightShift = 8u, wrongShift = 16u, timesShift = 24u;
struct Note { uvec2 matrices; uint mesh, instances, epoch, kind; uvec2 reserved; }; // Kind: 1 cutout, 2 displaced.
struct Mesh {
    uvec2 structure;
    uint id, triangles;
    int low[3], high[3];
    uvec2 reserved;
};
struct Place {
    vec4 axes[3]; // Rows of the 3x4 matrix from the object to the world.
    uint mesh, world, seen, flags;
};
struct Instance { vec4 rows[3]; uint indexAndMask, offsetAndFlags; uvec2 structure; };
layout(set = 1, binding = 2, std430) readonly buffer Notes { Note notes[]; };
layout(set = 1, binding = 3, std430) buffer Meshes { Mesh meshes[]; };
layout(set = 1, binding = 4, std430) buffer Keys { uint keys[]; };
layout(set = 1, binding = 5, std430) buffer Places { Place places[]; };
layout(set = 1, binding = 6, std430) readonly buffer OldKeys { uint oldKeys[]; };
layout(set = 1, binding = 7, std430) readonly buffer OldPlaces { Place oldPlaces[]; };
layout(set = 1, binding = 8, std430) writeonly buffer Instances { Instance instances[]; };
layout(set = 1, binding = 9, std430) buffer Counters { uint live, reserved[63], votes[]; };

// Integers in the order of the floats they stand for.
int ordered(float x) { const int i = floatBitsToInt(x); return i ^ (i >> 31 & 0x7fffffff); }
float unordered(int i) { return intBitsToFloat(i ^ (i >> 31 & 0x7fffffff)); }
// Centre and radius in the object's space.
vec4 sphereOf(Mesh m) {
    const vec3 low = vec3(unordered(m.low[0]), unordered(m.low[1]), unordered(m.low[2]));
    const vec3 high = vec3(unordered(m.high[0]), unordered(m.high[1]), unordered(m.high[2]));
    return vec4(0.5 * (low + high), 0.5 * length(high - low));
}
uint keyOf(Place p) { return scramble(p.world ^ p.mesh * 0x9e3779b9u) | 1u; }
// All meshes with one matrix share a run of slots, so a pass can look at the neighbours.
// Some meshes are not where their matrix says: cloth, vines in the wind, things that the game faded
// out. Rays that meet one where the picture shows something further away vote against it.
uint judge(uint old, uint flags) {
    const uint before = oldPlaces[old].flags;
    uint right = votes[old] & 0xffffu, wrong = votes[old] >> 16;
    if (right + wrong > 64u) {
        const uint total = right + wrong;
        right = right * 64u / total;
        wrong = wrong * 64u / total;
    }
    right += before >> rightShift & 255u;
    wrong += before >> wrongShift & 255u;
    if (right + wrong > 190u) { right /= 2u; wrong /= 2u; }
    bool gone = (before & absent) != 0u || wrong > 40u && wrong > ((flags & cutout) != 0u ? 12u : 4u) * right;
    // Give it another chance now and then.
    if (gone && (frame.epoch + old & 1023u) == 0u) { gone = false; right = wrong = 0u; }
    return flags & (moving | cutout | displaced) | (gone ? absent : 0u) | right << rightShift | wrong << wrongShift;
}
uint remembered(Place p) {
    const uint key = keyOf(p);
    for (uint i = 0u; i < maxProbes; ++i) {
        const uint slot = (p.world + i) & (placeCount - 1u);
        if (oldKeys[slot] == key) return judge(slot, p.flags) | min((oldPlaces[slot].flags >> timesShift) + 1u, 255u) << timesShift;
        if (oldKeys[slot] == 0u) break;
    }
    return p.flags;
}
bool claim(Place p, out uint slot) {
    const uint key = keyOf(p);
    for (uint i = 0; i < maxProbes; ++i) {
        slot = (p.world + i) & (placeCount - 1u);
        const uint before = atomicCompSwap(keys[slot], 0u, key);
        if (before == 0u) return true;
        if (before == key) return false;
    }
    return false;
}
void enter(uint slot, Place p, uvec2 structure) {
    places[slot] = p;
    if ((p.flags & absent) != 0u) return;
    const uint at = atomicAdd(live, 1u);
    if (at >= frame.instances) return;
    Instance i;
    for (int row = 0; row < 3; ++row) i.rows[row] = vec4(p.axes[row].xyz, p.axes[row].w - view[viewRow][row]);
    i.indexAndMask = slot | 0xff000000u;
    // Both sides stop a ray. A solid mesh never asks the shader, a cutout always does. The game moves the
    // surface of displaced ground, also below the triangles here. A ray from there must not hit them from
    // below. The holes of such ground only blend two levels of detail.
    const bool uneven = (p.flags & displaced) != 0u;
    i.offsetAndFlags = (uneven ? 4u : 1u | ((p.flags & cutout) != 0u ? 8u : 4u)) << 24 | uint(uneven);
    i.structure = structure;
    instances[at] = i;
}
