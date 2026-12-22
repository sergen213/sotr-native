// Both light types address the same post-animation vertex and material streams.
struct Material {
    uint end, tex, kind;
    float cutoff;
};
layout(binding = 6, std430) readonly buffer Feedback { vec4 vertices[]; };
layout(binding = 7, std430) readonly buffer Draws {
    uint ranges[2044];
    uvec4 captured;
    Material material[1024];
    vec4 params[];
};
uint completeLayers() {
    return complete & ((captured.x & 1u) | (captured.y & 2u) | (captured.z & 4u));
}
layout(constant_id = 0) const uint textureLimit = 64u;
layout(set = 1, binding = 0) uniform sampler2D diffuse[textureLimit];
vec4 sampleMask(uint tex, vec2 uv, float mipFraction, float lodBias) {
    float lod = lodBias;
    if (mipFraction > 0.0)
        lod += mipFraction * float(textureQueryLevels(diffuse[nonuniformEXT(tex)]));
    return textureLod(diffuse[nonuniformEXT(tex)], uv, lod);
}
bool unknownMask = false;
// Instances from here on are cached meshes. A pair in the tail of the params
// table holds each one's material and first vertex.
const uint firstCached = 8u;
bool covered(uint geometry, uint instance, uint primitive, vec2 bary, float mipFraction, float lodBias) {
    // The ray's instance mask excludes cutouts past the DXR mip ramp,
    // where the substituted alpha (0.5) falls below the 0.53 threshold.
    uint lo, i;
    if (instance >= firstCached) {
        uint k = instance - firstCached;
        vec4 pairs = params[4096u + (k >> 1)];
        uvec2 cached = floatBitsToUint((k & 1u) == 0u ? pairs.xy : pairs.zw);
        lo = cached.x;
        i = cached.y + primitive * 6 + 1;
    } else {
        primitive += offsets[geometry - 4u];
        i = primitive * 6 + 1;
        // A culled copy is out of order and names the draw in its first position.
        if ((captured.w >> (geometry - 4u) & 1u) != 0u) lo = floatBitsToUint(vertices[i - 1].w);
        else {
            uint range = ranges[primitive >> 11];
            uint hi = range >> 16;
            lo = range & 0xffffu;
            while (lo < hi) {
                uint mid = (lo + hi) >> 1;
                if (primitive < material[mid].end) hi = mid;
                else lo = mid + 1;
            }
        }
        if (lo == drawCount) return false;
    }
    Material m = material[lo];
    // A texture outside the descriptor budget leaves the cascade incomplete.
    uint tex = m.tex & 0xffffu;
    if (tex >= textureLimit || m.cutoff < 0.0) return false;
    vec4 uv = vertices[i] * (1.0 - bary.x - bary.y) +
              vertices[i+2] * bary.x + vertices[i+4] * bary.y;
    vec4 a = params[4*lo], b = params[4*lo+1];
    if (m.kind >= 7u) {
        vec4 c = params[4*lo+2];
        vec2 scale;
        float maskSelector, alphaSelector;
        if (m.kind == 7u) {
            maskSelector = c.x;
            scale = vec2(params[4*lo+3].y, b.x);
            alphaSelector = b.w;
        } else if (m.kind == 8u) {
            maskSelector = b.y;
            scale = vec2(b.x, a.w);
            alphaSelector = c.z;
        } else {
            maskSelector = b.x;
            scale = a.wz;
            alphaSelector = c.w;
        }
        // A derivative-generated projection has no UV on this ray. Never
        // substitute a solid card for a missing mask.
        if (maskSelector >= 1.0) {
            unknownMask = true;
            return false;
        }
        float alpha = sampleMask(tex, alphaSelector >= 1.0 ? uv.zw : uv.xy, mipFraction, lodBias).a;
        return alpha * sampleMask(m.tex >> 16, uv.xy * scale, mipFraction, lodBias).r >= m.cutoff;
    }
    vec2 tc = uv.xy * (m.kind == 2 ? a.yx : a.xy);
    if (m.kind == 4) tc = uv.xy * b.xy;
    if (m.kind == 5) tc = (b.w >= 1.0 ? uv.zw : uv.xy) * vec2(b.x, params[4*lo+2].y);
    if (m.kind == 6) {
        vec4 c = params[4*lo+2];
        tc = (c.y >= 1.0 ? uv.zw : uv.xy) * vec2(c.w, b.z);
    }
    vec4 colour = sampleMask(tex, tc, mipFraction, lodBias);
    float alpha = m.kind == 2 ? colour.r : colour.a;
    if (m.kind >= 4) alpha *= a.w;
    if (m.kind == 6) {
        vec2 maskUV = (params[4*lo+3].x >= 1.0 ? uv.zw : uv.xy) * b.yw;
        alpha *= sampleMask(m.tex >> 16, maskUV, mipFraction, lodBias).r;
    }
    // Preserve the per-instance multiplier folded into the native cutoff.
    return alpha >= (m.kind == 3u ? m.cutoff : 0.53);
}
