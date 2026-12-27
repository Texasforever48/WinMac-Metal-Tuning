#ifndef NATIVE_INDEX_TILES_H
#define NATIVE_INDEX_TILES_H
#include <stdint.h>

// One entry per group. Byte offsets are relative to the two original
// buffers. Never dereference a title pointer or wait for a GPU producer.
typedef struct { uint32_t src, dst, count, upper; } NativeIndexTile;
_Static_assert(sizeof(NativeIndexTile) == 16, "MSL Tile stride");
enum { NativeTileCapacity = 64, NativeTileTriangles = 512 };

static inline unsigned native_index_prefix(const uint64_t *w, uint64_t words,
    uint64_t src_bytes, uint64_t dst_bytes, NativeIndexTile *tiles, unsigned *groups, unsigned cap)
{
    unsigned jobs = 0, n = 0;
    uint64_t end = 0;
    const uint64_t *first = w;
    while (words >= 10 && n < cap) {
        if (w[0] != (32u | (10u << 16))) break;
        const uint64_t *o = w + 1;
        if ((o[0] != 2 && o[0] != 3) || o[0] != first[1] ||
            !o[1] || o[1] != first[2] || !o[3] || o[3] != first[4] ||
            o[1] == o[3] || o[8] == o[1] || o[8] == o[3] ||
            !o[5] || o[5] > (cap - n) * NativeTileTriangles ||
            o[2] > UINT32_MAX || o[4] > UINT32_MAX || o[7] > UINT32_MAX) break;
        const uint64_t stride = o[0] == 2 ? 6 : 12;
        const uint64_t src_end = (o[2] + stride * o[5] + 3) & ~3ull;
        const uint64_t dst_end = o[4] + (stride == 6 ? 12 * ((o[5]+1)/2) : 12 * o[5]);
        // The old decoder reads entire source words. Its last 16-bit pair
        // also writes a zero triangle on odd lengths. Include both tails.
        if (o[2] % (stride/3) || o[4] % 4 || o[4] < end ||
            src_end > src_bytes || src_end > UINT32_MAX ||
            dst_end > dst_bytes || dst_end > UINT32_MAX) break;
        for (uint64_t i = 0; i < o[5]; i += NativeTileTriangles) {
            uint64_t left = o[5] - i;
            tiles[n++] = (NativeIndexTile){
                (uint32_t)(o[2] + stride*i), (uint32_t)(o[4] + stride*i),
                (uint32_t)(left < NativeTileTriangles ? left : NativeTileTriangles), (uint32_t)o[7]-1u};
        }
        end = dst_end;
        ++jobs;
        w += 10;
        words -= 10;
    }
    *groups = n;
    return jobs;
}

static inline unsigned native_index_tiles(const uint64_t *w, uint64_t words,
    uint64_t src_bytes, uint64_t dst_bytes, NativeIndexTile *tiles, unsigned *groups)
{
    return native_index_prefix(w, words, src_bytes, dst_bytes, tiles, groups, NativeTileCapacity);
}

typedef struct {
    uint64_t address;
    uint32_t dst, count, upper, reserved;
} NativeIndexWork;
_Static_assert(sizeof(NativeIndexWork) == 24, "MSL work stride");

// One descriptor per group, with the same width for the whole dispatch.
// The narrow kernel must also store the zero triangle after an odd count.
// Stop as soon as even a single tile requires the final 32-lane segment.
static inline unsigned native_index_trim(const NativeIndexWork *tiles, unsigned groups, int wide)
{
    if (!tiles || groups < 2 || groups > NativeTileCapacity || (wide != 0 && wide != 1))
        return NativeTileTriangles;
    unsigned peak = 0;
    for (unsigned i = 0; i < groups; ++i) {
        unsigned n = tiles[i].count;
        if (!n || n > NativeTileTriangles - 32u) return NativeTileTriangles;
        if (!wide) n += n & 1u;
        if (n > peak) peak = n;
    }
    return (peak + 31u) & ~31u;
}

typedef struct { uint64_t base, bytes; } NativeIndexSource;
typedef struct { unsigned jobs, groups, sources; uint64_t end; } NativeIndexPlan;

// Each new handle needs its own mapping and bound. A descriptor is formed
// only for a complete verified command. Never infer one address from another.
// The output is WinMac's private decode allocation, shared by this build.
static inline NativeIndexPlan native_index_plan(const uint64_t *w, uint64_t words,
    uint64_t dst_bytes, NativeIndexWork *work, NativeIndexSource (*resolve)(uint64_t))
{
    NativeIndexPlan p = {0};
    NativeIndexTile tiles[NativeTileCapacity];
    const uint64_t *first = w;
    while (words >= 10 && p.groups < NativeTileCapacity) {
        if (w[0] != (32u | 10u << 16) || (w[1] != 2 && w[1] != 3) ||
            w[1] != first[1] || !w[2] || !w[4] || w[4] != first[4] ||
            w[2] == w[4] || w[2] == w[9] || w[4] == w[9] || w[5] < p.end) break;
        uint64_t handle = w[2];
        NativeIndexSource src = resolve(handle);
        if (!src.base || (src.base & 3) || src.bytes > UINT64_MAX-src.base) break;
        unsigned n = 0;
        unsigned jobs = native_index_prefix(w, words, src.bytes, dst_bytes, tiles, &n,
                                            NativeTileCapacity-p.groups);
        if (!jobs) break;
        for (unsigned k = 0; k < n; ++k) {
            NativeIndexTile t = tiles[k];
            work[p.groups++] = (NativeIndexWork){src.base+t.src, t.dst, t.count, t.upper, 0};
        }
        NativeIndexTile last = tiles[n-1];
        p.end = last.dst + 12ull * (w[1] == 2 ? (last.count+1)/2 : last.count);
        p.jobs += jobs;
        ++p.sources;
        w += jobs*10;
        words -= jobs*10;
        // Same handle stopped on a rejected command or capacity. Do not
        // reset prefix validation at that boundary, especially for overlap.
        if (words >= 10 && w[2] == handle) break;
    }
    return p;
}

#ifdef __OBJC__
static inline NativeIndexSource native_index_source(uint64_t handle)
{
    __unsafe_unretained id<MTLBuffer> src = OBJ(handle);
    return (NativeIndexSource){src.gpuAddress, src.length};
}

// A group has a uniform descriptor. The CPU proved all reads fit, but
// validation of GPU-generated indices and diagnostic counts stays on GPU.
static id<MTLComputePipelineState> native_index_pipeline(id<MTLDevice> gpu, unsigned wide)
{
    static dispatch_once_t once[2];
    static id<MTLComputePipelineState> state[2];
    dispatch_once(&once[wide], ^{
        const char *enable = getenv("WINMAC_INDEX_TILES");
        if (enable && strcmp(enable, "1")) return;
        NSString *source =
            @"#include <metal_stdlib>\n"
            @"using namespace metal;\n"
            @"struct Tile {ulong address; uint dst, count, upper, reserved;};\n"
            @"kernel void native_index_tiles(\n"
            @"    device uchar *output [[buffer(1)]], constant Tile *tiles [[buffer(2)]],\n"
            @"    device atomic_uint *diag [[buffer(3)]], uint j [[threadgroup_position_in_grid]],\n"
            @"    uint t [[thread_index_in_threadgroup]]) {\n"
            @"    Tile a = tiles[j];\n"
            @"#if WIDE\n"
            @"    if (t >= a.count) return;\n"
            @"    uint3 v = uint3(((const device packed_uint3 *)a.address)[t]);\n"
            @"    if (any(v > uint3(a.upper))) {\n"
            @"        atomic_fetch_add_explicit(diag+1,1u,memory_order_relaxed); v=uint3(0);\n"
            @"    }\n"
            @"    ((device packed_uint3 *)(output + a.dst))[t] = packed_uint3(v);\n"
            @"#else\n"
            @"    if (t >= a.count + (a.count & 1u)) return;\n"
            @"    ushort3 v = ushort3(0);\n"
            @"    if (t < a.count) {\n"
            @"        v = ushort3(((const device packed_ushort3 *)a.address)[t]);\n"
            @"        if (any(uint3(v) > uint3(a.upper))) {\n"
            @"            atomic_fetch_add_explicit(diag,1u,memory_order_relaxed); v=ushort3(0);\n"
            @"        }\n"
            @"    }\n"
            @"    ((device packed_ushort3 *)(output + a.dst))[t] = packed_ushort3(v);\n"
            @"#endif\n"
            @"}\n";
        NSError *err = nil;
        MTLCompileOptions *opts = [MTLCompileOptions new];
        opts.preprocessorMacros = @{@"WIDE": @(wide)};
        id<MTLLibrary> lib = [gpu newLibraryWithSource:source options:opts error:&err];
        id<MTLFunction> fn = [lib newFunctionWithName:@"native_index_tiles"];
        id<MTLComputePipelineState> p = fn ? [gpu newComputePipelineStateWithFunction:fn error:&err] : nil;
        if (p && p.maxTotalThreadsPerThreadgroup >= NativeTileTriangles) state[wide] = p;
        else fprintf(stderr,"winmac_metal: index tiles unavailable, using original decoder: %s\n",
                     err.localizedDescription.UTF8String ?: "threadgroup limit");
    });
    return state[wide];
}
#endif
#endif
