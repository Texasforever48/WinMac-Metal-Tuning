#pragma once
#include <stdint.h>

// Eligibility is intentionally narrow. Preserve the title's point filtering,
// depth comparisons, reduction samplers, clamped targets and single-LOD views.
// The bridge has no per-draw material ID here, so never assume a specific car.
static inline uint64_t material_filter_level(uint64_t requested, unsigned floor_level,
    int trilinear, int repeat_uv, int normalized, int special, float lod_min, float lod_max)
{
    if (requested < 2 || requested >= floor_level || (floor_level != 4 && floor_level != 8) ||
        !trilinear || !repeat_uv || !normalized || special ||
        !(lod_min == 0 && lod_max >= 4)) return requested;
    return floor_level;
}
