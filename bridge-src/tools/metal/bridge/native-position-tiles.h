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
    unsigned jobs, groups, full, segments;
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
        // 512 triangles occupy exactly twelve 32-lane segments. Only the last
        // block of each geometry needs rounding. Use the command once here.
        p.full += (unsigned)g[7] / NativePosWidth;
        p.segments += ((unsigned)g[7] * 3u + 127u) >> 7;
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

enum { NativePosQuadWidth = (3 * NativePosWidth + 3) / 4 };
_Static_assert(NativePosQuadWidth == 384, "four corners per thread");

// Fit an already validated quad dispatch to its actual tile sizes. This does
// not admit extra commands, touch GPU data or change the dispatch boundary.
// Each 128-triangle slice starts on the same 4-corner vector boundary. Only
// the final slice can take the original scalar tail. Quad indices and output
// offsets stay within the exact intervals proved by native_position_plan.
typedef struct { unsigned groups, width; } NativePositionGrid;

static inline NativePositionGrid native_position_fit(NativePositionTile *tiles,
    unsigned groups, size_t available)
{
    NativePositionGrid old = {groups, NativePosQuadWidth};
    if (groups < 2 || groups > NativePosCapacity || groups*sizeof(*tiles) > available)
        return old;
    unsigned peak = 0, halves = 0, quarters = 0;
    for (unsigned i = 0; i < groups; ++i) {
        unsigned n = tiles[i].count;
        if (!n || n > NativePosWidth) return old;
        if (peak < n) peak = n;
        halves += (n + 255u) >> 8;
        quarters += (n + 127u) >> 7;
    }
    // The PSO requires 32-wide SIMD. Trim a short batch even when no
    // descriptor space is left. Prefer fewer descriptors on equal scores.
    NativePositionGrid best = {groups, ((3u*peak + 127u) >> 7) * 32u};
    const NativePositionGrid options[] = {{halves, 192}, {quarters, 96}};
    unsigned score = groups * best.width;
    for (unsigned i = 0; i < 2; ++i) {
        const NativePositionGrid g = options[i];
        // Limit metadata growth to 2x, preserve 64 KiB of headroom and
        // charge a heuristic eight lanes per extra group. Only split if
        // the predicted lane reduction also clears a 1/16 margin.
        if (g.groups <= groups || g.groups > 2*groups || g.groups > NativePosCapacity ||
            g.groups*sizeof(*tiles) + 65536u > available) continue;
        unsigned cost = g.groups*g.width + 8u*(g.groups-groups);
        if (cost < score && cost*16u <= groups*old.width*15u) {
            best = g;
            score = cost;
        }
    }
    if (best.groups == groups) return best;
    // Expand in reverse so no unread descriptor can be overwritten.
    unsigned out = best.groups, step = best.width == 96 ? 128u : 256u;
    for (unsigned i = groups; i != 0; --i) {
        const NativePositionTile src = tiles[i-1];
        for (unsigned end = src.count; end; ) {
            unsigned start = (end - 1u) & ~(step - 1u);
            NativePositionTile dst = src;
            dst.ib += (6u << (src.layout & 1u)) * start;
            dst.dst += 36u * start;
            dst.count = end - start;
            tiles[--out] = dst;
            end = start;
        }
    }
    return best;
}

// Quad PSO only. A 32-lane segment covers 128 corners. Each lane processes
// four corners or the scalar tail, so removing fully inactive segments never
// changes the reads, stores, diagnostic counts or descriptor order.
static inline NativePositionGrid native_position_trim(const NativePositionTile *tiles,
    unsigned groups)
{
    NativePositionGrid g = {groups, NativePosQuadWidth};
    if (!tiles || groups < 2 || groups > NativePosCapacity) return g;
    unsigned peak = 0;
    for (unsigned i = 0; i < groups; ++i) {
        unsigned n = tiles[i].count;
        if (!n || n > 4u * (NativePosQuadWidth - 32u) / 3u) return g;
        if (n > peak) peak = n;
    }
    g.width = ((3u * peak + 127u) >> 7) * 32u;
    return g;
}

// Repack only the disjoint tiles admitted by native_position_plan. Each tile
// stays intact and occupies ceil(3*count/128) whole 32-lane segments. Group
// width is still V23's maximum. The first grid.groups descriptors are group
// heads. All other descriptors are addressed in reverse order from the end
// of the SAME array. Always upload the original descriptor count.
//
// Head layout bits 0..1 retain the vertex/index formats. Bit 16+s marks the
// start of a follower at segment s. Bits 8..15 are its one-past-end index
// before subtracting the number of follower starts through this segment.
// Thus a full head needs neither a second descriptor nor a search.
_Static_assert(NativePosCapacity <= 255 && NativePosQuadWidth == 12*32,
               "packed position head encoding");
static inline NativePositionGrid native_position_pack_impl(NativePositionTile *tiles,
    unsigned groups, int selective)
{
    NativePositionGrid g = {groups, NativePosQuadWidth};
    if (!tiles || groups < 2 || groups > NativePosCapacity) return g;
    uint8_t bucket[13] = {0}, next[NativePosCapacity], order[NativePosCapacity];
    unsigned sizes = 0, small = 13, second = 13;
    for (unsigned i = groups; i; --i) {
        unsigned n = tiles[i-1].count;
        if (!n || n > NativePosWidth || tiles[i-1].layout > 3u) return g;
        unsigned s = (3u*n + 127u) >> 7;
        if (s < small) { second = small; small = s; }
        else if (s < second) second = s;
        next[i-1] = bucket[s];
        bucket[s] = (uint8_t)i;
        sizes |= 1u << s;
    }
    const unsigned peak = 31u - __builtin_clz(sizes);
    g.width = 32u * peak;
    if (small + second > peak) return g;

    // Largest remaining tile that fits, FIFO within each size. Each pass
    // consumes one complete tile. At most 12 buckets and 128 total tiles.
    unsigned heads = 0, end = groups;
    while (sizes) {
        unsigned room = peak, starts = 0, base = end;
        unsigned fits = sizes;
        do {
            unsigned s = 31u - __builtin_clz(fits);
            unsigned id = bucket[s] - 1u;
            bucket[s] = next[id];
            if (!bucket[s]) sizes &= ~(1u << s);
            if (room == peak) order[heads++] = (uint8_t)id;
            else {
                starts |= 1u << (peak - room);
                order[--end] = (uint8_t)id;
            }
            room -= s;
            fits = sizes & ((2u << room) - 1u);
        } while (fits);
        if (starts) tiles[order[heads-1]].layout |= (starts << 16) | (base << 8);
    }

    // Do not lower parallelism too far or pay for routing to save only a
    // handful of groups. Before permutation only leader metadata changed.
    if (selective && (heads < 40 || 5u*heads > 4u*groups)) {
        for (unsigned i=0;i<heads;++i) tiles[order[i]].layout &= 3u;
        return g;
    }

    // Permute in place, retiring each visited destination. No extra tile
    // storage in the encoder or TLAB and no changes to the source intervals.
    for (unsigned i = 0; i < groups; ++i) {
        if (order[i] == i) continue;
        NativePositionTile first = tiles[i];
        unsigned dst = i;
        while (order[dst] != i) {
            unsigned src = order[dst];
            tiles[dst] = tiles[src];
            order[dst] = (uint8_t)dst;
            dst = src;
        }
        tiles[dst] = first;
        order[dst] = (uint8_t)dst;
    }
    g.groups = heads;
    return g;
}

static inline NativePositionGrid native_position_pack(NativePositionTile *tiles, unsigned groups)
{
    return native_position_pack_impl(tiles,groups,0);
}

// Skip sorting if the sum of the rounded SIMD lengths already rules out
// a fifth of the launch. The full and tail counts are ordinary CPU metadata.
static inline NativePositionGrid native_position_select(NativePositionTile *tiles, NativePositionPlan p)
{
    if (!p.full) return native_position_trim(tiles,p.groups);
    if (p.groups < 50 || p.groups-p.full < 2 || p.segments*5u > p.groups*12u*4u)
        return (NativePositionGrid){p.groups,NativePosQuadWidth};
    return native_position_pack_impl(tiles,p.groups,1);
}

#ifdef __OBJC__
// The mode is fixed by the same dispatch_once that publishes the pipeline.
// The submission thread consults the width only after acquiring a valid PSO.
static unsigned native_position_width = NativePosWidth;
static int native_position_fit_on;
static id<MTLComputePipelineState> native_position_packed_pipeline;
static id<MTLComputePipelineState> native_position_pipeline(id<MTLDevice> gpu)
{
    static dispatch_once_t once;
    static id<MTLComputePipelineState> state;
    dispatch_once(&once, ^{
        const char *enable = getenv("WINMAC_RT_POS_TILES");
        if (enable && strcmp(enable, "1")) return;
        const char *quad = getenv("WINMAC_POSITION_QUADS");
        if (!quad || !strcmp(quad, "1")) {
            NSString *q =
                @"#include <metal_stdlib>\n"
                @"using namespace metal;\n"
                @"\n"
                @"// One descriptor per SIMD, no cross-lane exchange. Each thread expands four\n"
                @"// consecutive corners. Packed vectors require only scalar alignment.\n"
                @"struct Tile { ulong vb, ib; uint dst, last, count, layout; };\n"
                @"inline uint3 quad_xyz(const device uint *v, uint stride, uint i) {\n"
                @"    return uint3(*(const device packed_uint3 *)(v + i*stride));\n"
                @"}\n"
                @"inline uint quad_bad(uint3 p) {\n"
                @"    return uint(any(abs(as_type<float3>(p)) > 100000.0f));\n"
                @"}\n"
                @"#ifdef NATIVE_POSITION_PACKED\n"
                @"kernel void native_position_packed(device uchar *pool [[buffer(3)]],\n"
                @"#else\n"
                @"kernel void native_position_quads(device uchar *pool [[buffer(3)]],\n"
                @"#endif\n"
                @"    constant Tile *tiles [[buffer(4)]], device atomic_uint *diag [[buffer(5)]],\n"
                @"    uint j [[threadgroup_position_in_grid]], uint t [[thread_index_in_threadgroup]]) {\n"
                @"    Tile a = tiles[j];\n"
                @"#ifdef NATIVE_POSITION_PACKED\n"
                @"    if (a.layout > 3u) {\n"
                @"        uint starts = (a.layout >> 16) & ((2u << (t >> 5)) - 1u);\n"
                @"        if (starts) {\n"
                @"            uint base = (a.layout >> 8) & 255u;\n"
                @"            a = tiles[base - popcount(starts)];\n"
                @"            t -= (31u - clz(starts)) << 5;\n"
                @"        }\n"
                @"    }\n"
                @"#endif\n"
                @"    uint k = 4u*t, end = 3u*a.count;\n"
                @"    if (k >= end) return;\n"
                @"    const device uint *v = (const device uint *)a.vb;\n"
                @"    uint stride = (a.layout & 2u) ? 4u : 3u;\n"
                @"    uint bad = 0u;\n"
                @"    if (k + 4u <= end) {\n"
                @"        uint4 idx;\n"
                @"        if (a.layout & 1u) idx = uint4(((const device packed_uint4 *)a.ib)[t]);\n"
                @"        else idx = uint4(ushort4(((const device packed_ushort4 *)a.ib)[t]));\n"
                @"        idx = min(idx, uint4(a.last));\n"
                @"        uint3 x = quad_xyz(v, stride, idx.x);\n"
                @"        uint3 y = quad_xyz(v, stride, idx.y);\n"
                @"        uint3 z = quad_xyz(v, stride, idx.z);\n"
                @"        uint3 w = quad_xyz(v, stride, idx.w);\n"
                @"        device packed_uint4 *d = (device packed_uint4 *)(pool + a.dst) + 3u*t;\n"
                @"        d[0] = packed_uint4(uint4(x,y.x));\n"
                @"        d[1] = packed_uint4(uint4(y.yz,z.xy));\n"
                @"        d[2] = packed_uint4(uint4(z.z,w));\n"
                @"        bad = quad_bad(x) + quad_bad(y) + quad_bad(z) + quad_bad(w);\n"
                @"    } else {\n"
                @"        device packed_uint3 *d = (device packed_uint3 *)(pool + a.dst);\n"
                @"        for (uint i = k; i < end; ++i) {\n"
                @"            uint id;\n"
                @"            if (a.layout & 1u) id = ((const device uint *)a.ib)[i];\n"
                @"            else id = uint(((const device ushort *)a.ib)[i]);\n"
                @"            uint3 bits = quad_xyz(v, stride, min(id,a.last));\n"
                @"            d[i] = packed_uint3(bits);\n"
                @"            bad += quad_bad(bits);\n"
                @"        }\n"
                @"    }\n"
                @"    if (bad) atomic_fetch_add_explicit(diag+5,bad,memory_order_relaxed);\n"
                @"}\n";
            MTLCompileOptions *opts = [MTLCompileOptions new];
            opts.mathMode = MTLMathModeSafe;
            NSError *err = nil;
            id<MTLLibrary> lib = [gpu newLibraryWithSource:q options:opts error:&err];
            id<MTLFunction> fn = [lib newFunctionWithName:@"native_position_quads"];
            id<MTLComputePipelineState> ps = fn ? [gpu newComputePipelineStateWithFunction:fn error:&err] : nil;
            if (ps && ps.threadExecutionWidth == 32 && ps.maxTotalThreadsPerThreadgroup >= NativePosQuadWidth) {
                const char *fit = getenv("WINMAC_POSITION_FIT");
                native_position_fit_on = !fit || !strcmp(fit, "1") ? 1 :
                                         (!strcmp(fit, "split") ? 2 : 0);
                const int selective = (!fit || !strcmp(fit,"auto")) && gpu.hasUnifiedMemory;
                if (selective || (fit && !strcmp(fit, "pack"))) {
                    // Compile separately: normal runs keep the plain quad PSO,
                    // including when the optional variant is unavailable.
                    NSString *packed = [@"#define NATIVE_POSITION_PACKED 1\n" stringByAppendingString:q];
                    NSError *error = nil;
                    id<MTLLibrary> plib = [gpu newLibraryWithSource:packed options:opts error:&error];
                    id<MTLFunction> pfn = [plib newFunctionWithName:@"native_position_packed"];
                    id<MTLComputePipelineState> pipe = pfn ?
                        [gpu newComputePipelineStateWithFunction:pfn error:&error] : nil;
                    if (pipe && pipe.threadExecutionWidth == 32 &&
                        pipe.maxTotalThreadsPerThreadgroup >= NativePosQuadWidth) {
                        native_position_packed_pipeline = pipe;
                        native_position_fit_on = selective ? 4 : 3;
                    } else {
                        native_position_fit_on = 1;
                        fprintf(stderr, "winmac_metal: position pack fallback: %s\n",
                                error.localizedDescription.UTF8String ?: "unsupported threadgroup");
                    }
                }
                native_position_width = NativePosQuadWidth;
                state = ps;
                return;
            }
            fprintf(stderr, "winmac_metal: position quads fallback: %s\n",
                    err.localizedDescription.UTF8String ?: "unsupported threadgroup");
        }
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
