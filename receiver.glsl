// Feral's local-light resolve uses integer dispatch coordinates, not +0.5.
// Both the depth mesh and the receiver must use this same view space (cm).
vec3 reconstruct(ivec2 pixel, float depth) {
    float z = 1.0 / max(depth * c[18].x + c[18].y, 1e-6);
    vec2 uv = vec2(pixel) * c[42].zw + c[42].xy;
    vec2 xy = (uv * c[17].xy + c[17].zw) * z;
    xy.x -= (c[73].x * z + c[73].y) * c[73].z;
    xy.y -= (c[74].x * z + c[74].y) * c[74].z;
    return vec3(xy, z);
}
