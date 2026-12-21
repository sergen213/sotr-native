// CORTAO v1.0.3, Daniel Isheden (MIT). CMake embeds the upstream notice with the lookup table.
#extension GL_EXT_control_flow_attributes : enable
#extension GL_EXT_samplerless_texture_functions : require
#define CORTAO_GLSL 1
#define CORTAO_PERSPECTIVE_PROJECTION 1
#define CORTAO_PACKED_NORMAL_BITS 12
#define CORTAO_16_BIT 0

layout(push_constant) uniform Frame {
    uint packedResolution, mipCount, seed;
    uint mipOffset[9];
};
layout(binding = 0, std140) uniform Camera { vec4 c[19]; };
layout(binding = 1) uniform texture2D cameraDepth;
layout(binding = 2, std430) buffer Scratch { uint data[]; };
layout(binding = 4) writeonly uniform image2D mask;
layout(binding = 5) uniform texture2D materialNormals;

ivec2 resolution() { return ivec2(packedResolution & 65535u, packedResolution >> 16u); }
float readDepth(ivec2 p) { return texelFetch(cameraDepth, p, 0).r; }
vec3 viewNormal(ivec2 p) {
    // Match the BTAO sample centre even when the render size isn't divisible by four.
    vec2 uv = (vec2(p) + 0.5) / vec2(resolution());
    ivec2 texel = ivec2(uv * vec2(textureSize(materialNormals, 0)));
    vec3 n = texelFetch(materialNormals, texel, 0).xyz * 2.0 - 1.0;
    n.z = -n.z; // Feral looks down +Z, CORTAO down -Z.
    // Keep bump-mapped silhouettes on the visible side of the hemisphere.
    vec3 v = normalize(vec3(uv * c[17].xy + c[17].zw, -1.0));
    return normalize(n - v * max(0.0, dot(n, v) + 0.02));
}
