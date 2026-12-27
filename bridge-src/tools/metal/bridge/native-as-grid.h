#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// One rt_indices invocation consumes two triangles and writes 12 bytes.
// The kernel uses only its global position and returns before any load,
// store or diagnostic for IDs outside the original pair count. No SIMD or
// threadgroup communication. The odd final triangle still gets its pair.
static inline unsigned native_as_grid(uint64_t pairs, unsigned width)
{
    // Short or unusually large grids and unsupported widths stay unchanged.
    if (pairs <= 64 || pairs > (1ull<<20) ||
        (width!=128 && width!=256 && width!=512 && width!=1024)) return 0;
    // dispatchThreads supplies precisely the requested count, even for
    // the last, partial workgroup. Don't request a larger group than
    // the next SIMD boundary on the small grids.
    return pairs < width ? (unsigned)((pairs+31)&~31ull) : width;
}

#ifdef __OBJC__
// Called under the bridge's submit lock, only on family 10. Cache only
// this single pipeline's immutable limit. Never inspect GPU contents.
static inline unsigned native_as_cap(id<MTLComputePipelineState> p)
{
    static int selected = -1;
    if (selected < 0) {
        const char *v=getenv("WINMAC_AS_GRID");
        unsigned requested = !v || !strcmp(v,"512") ? 512 :
            !strcmp(v,"128") ? 128 : !strcmp(v,"256") ? 256 :
            !strcmp(v,"1024") ? 1024 : 0;
        selected = p.threadExecutionWidth==32 && p.maxTotalThreadsPerThreadgroup>=requested ?
            (int)requested : 0;
    }
    return (unsigned)selected;
}
#endif
