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
