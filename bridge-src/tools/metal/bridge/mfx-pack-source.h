#pragma once
// Shared RGB9E5 packer. IEEE float bias 127, shared step 2^(e-24).
#define MFX_PACK9_SOURCE \
    "static inline uint pack9(float3 v) { float3 c = clamp(select(float3(0.0f), v, isfinite(v)), 0.0f, 65408.0f);\n" \
    "    float peak = max(c.r, max(c.g, c.b));\n" \
    "    int e = max(0, int((as_type<uint>(peak) >> 23u) & 255u) - 127 + 16);\n" \
    "    float scale = as_type<float>(uint(127 + 24 - e) << 23u);\n" \
    "    if (peak * scale >= 511.5f) { scale *= 0.5f; ++e; }\n" \
    "    uint3 q = uint3(c * scale + 0.5f);\n" \
    "    return q.r | (q.g << 9u) | (q.b << 18u) | (uint(e) << 27u); }\n"
