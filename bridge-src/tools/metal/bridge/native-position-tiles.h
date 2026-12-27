#pragma once
#include "native-decode.h"
#include "native-index-tiles.h"

// rt.rs::write_copy records one K_RT_POSITIONS per geometry, after all of the
// build's decodes. Its output is a layer-private pool, not a title memory
// span. Never read the current contents on the CPU or cache data across jobs.
// Each tile covers <= 512 complete triangles with a uniform descriptor.
enum { NativePosWidth = 512, NativePosCapacity = 128, NativePosWords = 20 };
typedef struct {
    uint64_t vb, ib;
    uint32_t dst, last, count, layout;
} NativePositionTile;
_Static_assert(sizeof(NativePositionTile) == 32, "Metal position tile stride");

typedef struct {
    uint64_t lo, hi;
    unsigned jobs, groups;
} NativePositionPlan;

static inline uint32_t native_position_limit(NativeIndexSource s, uint64_t offset)
{
    if (!s.base || (s.base & 3) || offset >= s.bytes || s.bytes > UINT64_MAX-s.base)
        return 0;
    uint64_t limit = (s.bytes - (offset & ~15ull)) / 4;
    return (uint32_t)(limit > 0x3fffffffull ? 0x3fffffffull : limit);
}

// Never cross a different opcode or pool, an unmapped source or an output
// hazard. Restrict the run to ascending, disjoint writes. Every vertex and
// index (including the last dword for 16-bit indices) must be accessible.
// The old runtime clamp and diagnostics still run on the GPU.
static inline NativePositionPlan native_position_plan(const uint64_t *w, uint64_t words,
    uint64_t bytes, NativePositionTile *tiles, NativeIndexSource (*resolve)(uint64_t))
{
    NativePositionPlan p = {0};
    const uint64_t *first = w;
    uint64_t vh = 0, ih = 0;
    NativeIndexSource vb = {0}, ib = {0};
    for (; words >= NativePosWords && p.groups < NativePosCapacity;
         words -= NativePosWords, w += NativePosWords) {
        if (w[0] != (33u | NativePosWords << 16) || !w[1] || w[1] != first[1]) break;
        const uint64_t *o = w+1, *g = o+6;
        if (!g[0] || !g[4] || (g[6] != 1 && g[6] != 2) || g[9] || g[3] != 30 ||
            (g[2] != 12 && g[2] != 16) || g[0] == o[0] || g[4] == o[0] ||
            (o[5] && (o[5] == o[0] || o[5] == g[0] || o[5] == g[4])) ||
            !g[7] || g[7] > (uint64_t)(NativePosCapacity - p.groups) * NativePosWidth ||
            o[1] > UINT32_MAX || o[2] > UINT32_MAX || o[3] > UINT32_MAX) break;
        const uint64_t lo = o[1] + o[2] + 36 * o[3], hi = lo + 36 * g[7];
        if (lo < p.hi || hi > bytes || hi > UINT32_MAX) break;
        if (vh != g[0]) vb = resolve(vh = g[0]);
        if (ih != g[4]) ib = resolve(ih = g[4]);
        if (!native_float3_eligible(o, native_position_limit(vb, g[1]),
                                       native_position_limit(ib, g[5]))) break;
        if (!p.jobs) p.lo = lo;
        p.hi = hi;
        ++p.jobs;
        for (uint64_t t = 0; t < g[7]; t += NativePosWidth) {
            uint64_t left = g[7] - t;
            tiles[p.groups++] = (NativePositionTile){
                vb.base + g[1], ib.base + g[5] + 6*g[6]*t, (uint32_t)(lo + 36*t),
                (uint32_t)o[4]-1, (uint32_t)(left < NativePosWidth ? left : NativePosWidth),
                (uint32_t)((g[6] == 2) | ((g[2] == 16) << 1))
            };
        }
    }
    return p;
}

// Keep V17's size bands comparable. Work outside those bands is included
// in the total but not counted as a V17 specialized job.
static inline void native_position_account(NativeDecodeStats *s, const uint64_t *w, unsigned jobs)
{
    for (; jobs; --jobs, w += NativePosWords) {
        const uint64_t *g = w+7;
        ++s->positions;
        s->triangles += g[7];
        if (!native_float3_route(g[7],g[6])) continue;
        ++s->eligible; ++s->fast;
        s->eligible_triangles += g[7]; s->fast_triangles += g[7];
        if (g[7] < 1536) { ++s->small; s->small_triangles += g[7]; }
        else if (g[7] > 4096) { ++s->large; s->large_triangles += g[7]; }
    }
}

#ifdef __OBJC__
static id<MTLComputePipelineState> native_position_pipeline(id<MTLDevice> gpu)
{
    static dispatch_once_t once;
    static id<MTLComputePipelineState> state;
    dispatch_once(&once, ^{
        const char *enable = getenv("WINMAC_RT_POS_TILES");
        if (enable && strcmp(enable, "1")) return;
        NSString *source =
            @"#include <metal_stdlib>\n"
            @"using namespace metal;\n"
            @"struct Tile { ulong vb, ib; uint dst, last, count, layout; };\n"
            @"kernel void native_position_tiles(device uchar *pool [[buffer(3)]],\n"
            @"    constant Tile *tiles [[buffer(4)]], device atomic_uint *diag [[buffer(5)]],\n"
            @"    uint j [[threadgroup_position_in_grid]], uint t [[thread_index_in_threadgroup]]) {\n"
            @"    Tile a = tiles[j];\n"
            @"    if (t >= a.count) return;\n"
            @"    uint base = t & ~31u, span = min(32u, a.count - base);\n"
            @"    uint start = 3u*base + (t-base);\n"
            @"    uint3 idx;\n"
            @"    if (a.layout & 1u) {\n"
            @"        const device uint *u = (const device uint *)a.ib + start;\n"
            @"        idx = uint3(u[0],u[span],u[2u*span]);\n"
            @"    } else {\n"
            @"        const device ushort *u = (const device ushort *)a.ib + start;\n"
            @"        idx = uint3(u[0],u[span],u[2u*span]);\n"
            @"    }\n"
            @"    idx = min(idx, uint3(a.last));\n"
            @"    const device uint *v = (const device uint *)a.vb;\n"
            @"    uint stride = (a.layout & 2u) ? 4u : 3u;\n"
            @"    device packed_uint3 *d = (device packed_uint3 *)(pool + a.dst) + start;\n"
            @"    for (uint c=0; c<3u; ++c) {\n"
            @"        uint3 bits = uint3(*(const device packed_uint3 *)(v + idx[c]*stride));\n"
            @"        if (any(abs(as_type<float3>(bits)) > 100000.0f))\n"
            @"            atomic_fetch_add_explicit(diag+5,1u,memory_order_relaxed);\n"
            @"        d[c*span] = packed_uint3(bits);\n"
            @"    }\n"
            @"}\n";
        MTLCompileOptions *opts = [MTLCompileOptions new];
        opts.mathMode = MTLMathModeSafe;
        NSError *err = nil;
        id<MTLLibrary> lib = [gpu newLibraryWithSource:source options:opts error:&err];
        id<MTLFunction> fn = [lib newFunctionWithName:@"native_position_tiles"];
        id<MTLComputePipelineState> pipeline = fn ? [gpu newComputePipelineStateWithFunction:fn error:&err] : nil;
        if (pipeline && pipeline.threadExecutionWidth == 32 && pipeline.maxTotalThreadsPerThreadgroup >= NativePosWidth)
            state = pipeline;
        else fprintf(stderr,"winmac_metal: RT position tiles unavailable, retaining single dispatch: %s\n",
                     err.localizedDescription.UTF8String ?: "unsupported threadgroup");
    });
    return state;
}
#endif
