layout(binding = 0, std140) uniform Camera { vec4 c[94]; };
layout(binding = 2) uniform texture2D cameraDepth;
layout(binding = 3) uniform image2D mask;
// Scratch is reused only after the AS build. Full resolution stores visibility,
// projected penumbra radius, normal and signed coverage. Each half-resolution
// buffer keeps the first pair and an index back to its actual surface sample.
layout(binding = 5, std430) buffer Samples { uvec2 data[]; };
layout(push_constant) uniform Capture {
    int rays, spacing;
    uint layers, complete, drawCount;
    uint offsets[4];
    float lightZ;
    int stage, history;
    uint adaptive; // Extra rays only where neighbours disagree about the light.
};
int indexAt(ivec2 pixel, ivec2 size) { return pixel.y * size.x + pixel.x; }
float linearDepth(ivec2 pixel) {
    return 1.0 / max(texelFetch(cameraDepth, pixel, 0).r * c[18].x + c[18].y, 1e-6);
}
