#pragma once
#include <stdint.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Retain V9's 1536..4096 and extend only into the validated bands.
// Leave the first partial 64-thread group above 4096 on the generic
// path: the 4097-triangle probe had a worse P95 with 32-bit indices.
// Source validity, transforms, aliases and output bounds are separate
// mandatory gates. No specialization changes the dispatch dimensions.
static inline int native_float3_size(uint64_t n)
{
    return (n >= 1280 && n <= 4096) || (n >= 4160 && n <= 16384);
}

// V11 also accelerates smaller indexed batches. Retain the generic path
// for non-indexed batches below 1280: alternating pipelines made some slower.
static inline int native_float3_route(uint64_t n, uint64_t index_kind)
{
    return native_float3_size(n) || (n >= 512 && n < 1280 && (index_kind == 1 || index_kind == 2));
}

// The normal path accepts out-of-bounds and unmapped sources and reads
// missing words as zero. Specialize only when every read is known to fit,
// including the complete last uint containing a 16-bit index. The caller
// has already validated the output range and the length of the command.
// o = six K_RT_POSITIONS operands followed by thirteen geometry operands.
static inline int native_float3_eligible(const uint64_t *o, uint32_t vlimit, uint32_t ilimit)
{
    const uint64_t *g = o + 6;
    if ((g[2] != 12 && g[2] != 16) || g[3] != 30 || g[9] || g[6] > 2 || !o[4] || !g[7] ||
        !g[0] || !o[0] || g[0] == o[0] || g[4] == o[0] || (g[1] & 3) ||
        (o[5] && (o[5] == g[0] || (g[6] && o[5] == g[4])))) return 0;
    if ((o[1] & 15) || (o[2] & 3) || o[2] > UINT32_MAX ||
        o[3] > UINT32_MAX || o[4] > UINT32_MAX || g[7] > UINT32_MAX ||
        o[2] + 36 * (o[3] + g[7]) > UINT32_MAX) return 0;
    // Padded Float3 only reads xyz. Prove the last complete triple on the CPU
    // without relying on a final padding word or touching a GPU-written index.
    const uint64_t vend = (g[1] & 15) + g[2] * (o[4] - 1) + 12;
    if (vend > 4ull * vlimit || vend > UINT32_MAX) return 0;
    if (g[6] == 0) return 1;
    const unsigned size = (unsigned)g[6] * 2;
    const uint64_t iend = (g[5] & 15) + 3 * size * g[7];
    return g[4] && !(g[5] & (size-1)) && iend <= 4ull * ilimit && iend <= UINT32_MAX;
}

typedef struct {
    uint64_t positions, triangles, eligible, eligible_triangles, fast, fast_triangles;
    uint64_t small, small_triangles, large, large_triangles;
    uint64_t tile_jobs, tile_batches, tile_multi, plain;
    uint64_t decoded, decoded_bytes, duplicates, duplicate_bytes;
} NativeDecodeStats;

// Optional telemetry only. No value, pointer or output is reused. Count one
// match at most per dispatch, in the last eight independent writes of this
// pass to the same private buffer. The independent flag comes from the
// existing range/barrier check, which also resets at encoder boundaries.
typedef struct {
    uint64_t pass, input, offset, output, count, arg, most, limit;
} NativeDecodeKey;
typedef struct { NativeDecodeKey keys[8]; unsigned used, next; } NativeDecodeRecent;
static inline void native_decode_note(NativeDecodeRecent *recent, NativeDecodeStats *s,
    const uint64_t *o, uint32_t limit, uint64_t threads, int independent)
{
    ++s->decoded;
    s->decoded_bytes += 12 * threads;
    if (!independent || !limit || o[1] == o[3]) recent->used = recent->next = 0;
    if (!limit || o[1] == o[3]) return;
    const NativeDecodeKey key = {o[0],o[1],o[2],o[3],o[5],o[6],o[7],limit};
    for (unsigned i=0; i<recent->used; ++i) {
        if (!memcmp(&recent->keys[i], &key, sizeof key)) {
            ++s->duplicates;
            s->duplicate_bytes += 12 * threads;
            break;
        }
    }
    recent->keys[recent->next] = key;
    recent->next = (recent->next+1) & 7;
    if (recent->used<8) ++recent->used;
}

static inline void native_decode_report(const NativeDecodeStats *s, int measure)
{
    fprintf(stderr, "winmac_metal: RT geometry positions=%" PRIu64 " triangles=%" PRIu64
            " eligible=%" PRIu64 " eligible_triangles=%" PRIu64 " fast=%" PRIu64
            " fast_triangles=%" PRIu64 " small=%" PRIu64 " small_triangles=%" PRIu64
            " large=%" PRIu64 " large_triangles=%" PRIu64 " small_min=512"
            " tile_jobs=%" PRIu64 " tile_batches=%" PRIu64 " tile_multi=%" PRIu64 " plain=%" PRIu64 "\n",
            s->positions, s->triangles, s->eligible, s->eligible_triangles, s->fast,
            s->fast_triangles, s->small, s->small_triangles, s->large, s->large_triangles,
            s->tile_jobs, s->tile_batches, s->tile_multi, s->plain);
    if (measure)
        fprintf(stderr, "winmac_metal: RT decode lookback=8 dispatches=%" PRIu64 " bytes=%" PRIu64
                " repeated=%" PRIu64 " repeated_bytes=%" PRIu64 "\n",
                s->decoded, s->decoded_bytes, s->duplicates, s->duplicate_bytes);
}

#ifdef __OBJC__
// Keep the triangle-sized grid, but stripe each 32-triangle tile into
// three contiguous spans. At every store adjacent threads now write 12
// bytes apart instead of 36. The short final tile uses its actual width,
// so each corner maps to exactly one lane without a padded read. No
// subgroup operations or assumptions about the hardware's SIMD width.
// Preserve raw NaN payloads. With MTLMathModeSafe, absolute infinity
// exceeds the limit, and unordered NaN comparisons remain false.
static const char *NATIVE_FLOAT3_SOURCE =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "#pragma METAL fp contract(off)\n"
    "struct Args { uint triangles, first, area, format, stride, vertices, vbias, vlimit, index_size, ibias, ilimit, transform; };\n"
    "kernel void native_float3(const device uint *vb [[buffer(0)]], const device uint *ib [[buffer(1)]],\n"
    "    device uint *out [[buffer(3)]], constant Args &a [[buffer(4)]], device atomic_uint *diag [[buffer(5)]],\n"
    "    uint t [[thread_position_in_grid]]) {\n"
    "    if (t >= a.triangles) return;\n"
    "#ifdef PADDED_XYZ\n"
    "    const device uint *v = vb + (a.vbias >> 2);\n"
    "#else\n"
    "    const device packed_uint3 *v = (const device packed_uint3 *)(vb + (a.vbias >> 2));\n"
    "#endif\n"
    "    uint tile = t & ~31u, span = min(32u,a.triangles-tile);\n"
    "    uint start = 3u*tile + (t-tile);\n"
    "    device packed_uint3 *d = (device packed_uint3 *)(out + (a.area >> 2)) + 3u*a.first + start;\n"
    "    uint3 idx;\n"
    "    if (a.index_size == 2u) {\n"
    "        const device ushort *u = (const device ushort *)ib + (a.ibias >> 1) + start;\n"
    "        idx = uint3(u[0],u[span],u[2u*span]);\n"
    "    } else if (a.index_size == 4u) {\n"
    "        const device uint *u = ib + (a.ibias >> 2) + start;\n"
    "        idx = uint3(u[0],u[span],u[2u*span]);\n"
    "    } else idx = start + uint3(0u,span,2u*span);\n"
    "    idx = min(idx, uint3(a.vertices-1u));\n"
    "    for (uint c=0; c<3u; ++c) {\n"
    "#ifdef PADDED_XYZ\n"
    "        uint3 bits = uint3(*(const device packed_uint3 *)(v + idx[c] * 4u));\n"
    "#else\n"
    "        uint3 bits = uint3(v[idx[c]]);\n"
    "#endif\n"
    "        float3 p = as_type<float3>(bits);\n"
    "        if (any(abs(p)>100000.0f))\n"
    "            atomic_fetch_add_explicit(&diag[5], 1u, memory_order_relaxed);\n"
    "        d[c*span] = packed_uint3(bits);\n"
    "    }\n"
    "}\n";

static id<MTLComputePipelineState> native_xyz_variant(id<MTLDevice> gpu, unsigned padded)
{
    static id<MTLComputePipelineState> variants[2];
    static dispatch_once_t once[2];
    dispatch_once(&once[padded], ^{
        id<MTLComputePipelineState> pipeline = nil;
        MTLCompileOptions *options = [MTLCompileOptions new];
        options.mathMode = MTLMathModeSafe;
        if (padded) options.preprocessorMacros = @{@"PADDED_XYZ": @1};
        NSError *err = nil;
        id<MTLLibrary> lib = [gpu newLibraryWithSource:@(NATIVE_FLOAT3_SOURCE) options:options error:&err];
        id<MTLFunction> fn = [lib newFunctionWithName:@"native_float3"];
        if (fn) pipeline = [gpu newComputePipelineStateWithFunction:fn error:&err];
        if (!pipeline || pipeline.maxTotalThreadsPerThreadgroup < 64) {
            pipeline = nil;
            fprintf(stderr, "winmac_metal: RT Float3 unavailable, retaining generic positions: %s\n",
                    err.localizedDescription.UTF8String ?: "unsupported group size");
        }
        variants[padded] = pipeline;
    });
    return variants[padded];
}

static id<MTLComputePipelineState> native_float3_pipeline(id<MTLDevice> gpu)
{
    return native_xyz_variant(gpu, 0);
}
#endif
