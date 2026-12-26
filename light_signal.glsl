// One sample or average of indirect light. The probes stay the base: "open" of "sky" is the
// share of their light that reaches the surface, and bounce is what blocked directions send.
struct Signal {
    vec3 bounce;
    float open, sky, reach; // Sky is zero without any ray. Reach: how far the rays went, in metres.
};
uvec3 packSignal(Signal s) {
    return uvec3(packHalf2x16(s.bounce.rg), packHalf2x16(vec2(s.bounce.b, s.open)), packHalf2x16(vec2(s.sky, s.reach)));
}
Signal unpackSignal(uvec3 p) {
    const vec2 a = unpackHalf2x16(p.x), b = unpackHalf2x16(p.y), c = unpackHalf2x16(p.z);
    return Signal(vec3(a, b.x), b.y, c.x, c.y);
}
Signal scaled(Signal s, float k) { return Signal(s.bounce * k, s.open * k, s.sky * k, s.reach * k); }
Signal sum(Signal a, Signal b) { return Signal(a.bounce + b.bounce, a.open + b.open, a.sky + b.sky, a.reach + b.reach); }

// For the picture only, never for what the rays find: more than nature, so that one can tell where light
// comes from. Most of all in the dark, where the game's contrast would swallow it.
vec3 shown(vec3 bounce) {
    const float seen = luminance(bounce) * exposure[5];
    return bounce * min(3.0 * pow(max(seen, 1e-6) / 0.25, -0.55), 14.0);
}
