// Metal 4 live command buffer submission (`submit_mtl4`) covering all 38 WinMac
// bridge opcodes, unified compute/blit/RT encoding, disjoint upload/blit barrier
// coalescing, TBDR fragment-only render pipelining, render-pass UAV barrier
// splits, and MTL4CounterHeap GPU timestamp accounting.
//
// Included by tools/macos/metal-bridge.sh immediately before submit().

#if WINMAC_HAVE_MTL4
#include "native-size.h"
#include "native-batch.h"
#include "native-uniforms.h"
#include "native-scratch.h"
#include "native-short-stream.h"
#include "native-draw-runs.h"
#include "native-rt.h"
#include "native-as-grid.h"
#include "native-decode.h"
#include "native-index-tiles.h"
#include "native-position-tiles.h"
#include "native-rt-pack.h"
#include "native-sample.h"
#include "native-depth.h"

#ifndef GT_ACCEL
#define GT_ACCEL 0xACCE10ull
#define GT_DECODE 0xDEC0D0ull
#define GT_POSITIONS 0xC0B1E0ull
#define GT_VIEW 0x51E3E0ull
#define GT_AMBIENT 0xA8B100ull
#endif

#define M4_CE_ALL3 (MTLStageDispatch | MTLStageBlit | MTLStageAccelerationStructure)
#define M4_ALL_RENDER (MTLStageVertex | MTLStageFragment | MTLStageObject | MTLStageMesh)

// Title memory often has more than one GPU address: the wrap of a commit, and the buffer of a span over several commits
// (crates/winmac-gpu/src/metal/memory.rs), are separate MTLBuffers over the same pages. A write through one stays unseen
// through the other behind MTL4VisibilityOptionDevice or a fence alone (measured on Apple10). ResourceAlias makes it seen.
// Without it CS_PackInstances read the instance counts from before the cull that a barrier had it wait for, and trees and
// small props lost their shadows in a quarter of the frames.
// WINMAC_MTL4_ALIAS_VISIBILITY=0 turns it off.
static int mtl4_alias_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("WINMAC_MTL4_ALIAS_VISIBILITY");
        on = !(e && !strcmp(e, "0"));
    }
    return on;
}
// Work whose writes no encoder since has made visible at other addresses: compute, blit or build work that ended an
// encoder; and render passes with programs that write buffers (the title's light and fog grids), once for the compute
// encoder and once for the render pass that comes next.
static int mtl4_alias_due = 0, mtl4_alias_due_render = 0, mtl4_alias_due_pass = 0;

static inline void mtl4_rt_bind(__unsafe_unretained id<MTL4ArgumentTable> table, NativeRTBinding *slots,
    NativeRTStats *stats, int independent, NSUInteger index, __unsafe_unretained id<MTLBuffer> buf,
    u64 offset) API_AVAILABLE(macos(26.0))
{
    if (native_rt_rebind(&slots[index], (uintptr_t)(__bridge void *)buf, offset, independent, stats))
        [table setAddress:buf.gpuAddress + offset atIndex:index];
}

// One shared scratch allocation per submit. Keep its mapping, never a copy
// of job data. Fetch the GPU address lazily, after any early exits.
typedef struct {
    NativeBuffer base;
    uint8_t *mapped;
    NativeBatch *stats;
} M4ScratchView;

static inline uint64_t mtl4_scratch_gpu(M4ScratchView *v, __unsafe_unretained id<MTLBuffer> scratch)
{
    return native_gpu_address(&v->base, (uintptr_t)(__bridge void *)scratch, v->stats ? &v->stats->scratch : NULL);
}

static inline uint8_t *mtl4_scratch_cpu(M4ScratchView *v, __unsafe_unretained id<MTLBuffer> scratch)
{
    if (!v->stats) return scratch.contents;
    ++v->stats->scratch_map_reuses;
    return v->mapped;
}

// Only a dispatch with exactly one record can use this stride. The CPU
// and both GPU producers share one setting, including during prewarming.
// All other command types retain the original 20/32-byte layout and the
// scratch allocator retains its original size and zeroed output prefix.
_Static_assert(sizeof(MTLDispatchThreadgroupsIndirectArguments) == 12, "XYZ dispatch ABI");
_Static_assert(_Alignof(MTLDispatchThreadgroupsIndirectArguments) == 4, "XYZ dispatch alignment");
static int native_grid_xyz(void)
{
    static int enabled;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *v = getenv("WINMAC_GRID_XYZ");
        enabled = !v || !strcmp(v, "1");
    });
    return enabled;
}

static NSString *native_grid_source(const char *kernel)
{
    return [NSString stringWithFormat:@"%s%s\n%s",
        native_grid_xyz() ? "#define NATIVE_GRID_XYZ 1\n" : "", NATIVE_PACK_SOURCE, kernel];
}

// Compile separately. A failure must fall back before the CPU selects the
// descriptor layout, leaving the existing clamp pipeline fully usable.
static id<MTLComputePipelineState> mtl4_single_pipeline(void)
{
    static id<MTLComputePipelineState> made;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        NSError *error = nil;
        NSString *source = native_grid_source("");
        id<MTLLibrary> lib = [device newLibraryWithSource:source options:nil error:&error];
        id<MTLFunction> fn = [lib newFunctionWithName:@"native_single"];
        if (fn) made = [device newComputePipelineStateWithFunction:fn error:&error];
        if (!made || made.threadExecutionWidth != 32 || made.maxTotalThreadsPerThreadgroup < 32) {
            made = nil;
            fprintf(stderr, "winmac_metal: RT pack unavailable, using full descriptors: %s\n",
                    error.localizedDescription.UTF8String ?: "unsupported SIMD width");
        }
    });
    return made;
}

// Whole-range proof from native_compute_plan. No new groups may compete
// in the small packed path. Keep the reference 64-wide launch for large
// batches, including its single active lane and independent budget load/add.
static inline unsigned native_extra_compute_width(uint64_t n, int single, int consecutive, int enabled)
{
    if (!enabled || !single || n < 2 || (consecutive && n <= 32) || n > UINT32_MAX / 64)
        return 0;
    return n <= 32 ? 1 : 64;
}

static int native_grid_pointer_mode(void)
{
    static dispatch_once_t once;
    static int mode;
    dispatch_once(&once, ^{
        const char *tables = getenv("WINMAC_GRID_POINTERS");
        const char *runs = getenv("WINMAC_GRID_RUNS");
        mode = tables && strcmp(tables, "1") ? 0 : runs && strcmp(runs, "1") ? 1 : 2;
    });
    return mode;
}

// One real record per thread. dispatchThreads supplies the exact record count,
// so the last SIMD group may be short. 32 * (2^20 * 64) = 2^31, safe in uint.
// No inter-thread read of output or assumptions about uniform grid dimensions.
static const char *NATIVE_TEAM_SOURCE =
    "kernel void native_team(device const ulong *jobs [[buffer(0)]],\n"
    "        device atomic_uint *budget [[buffer(1)]], device uchar *base [[buffer(2)]],\n"
    "        uint i [[thread_position_in_grid]], ushort lane [[thread_index_in_simdgroup]]) {\n"
    "#if defined(NATIVE_GRID_1M)\n"
    "    SingleJob r = {jobs[i], i * 12u, 1048576u};\n"
    "#elif defined(NATIVE_GRID_RUNS)\n"
    "    ulong meta = jobs[0];\n"
    "    SingleJob r = {jobs[i+1u], i * uint(meta >> 32), uint(meta)};\n"
    "#else\n"
    "    SingleJob r = {jobs[i], i * 12u, 65535u};\n"
    "#endif\n"
    "    device uint *dst = (device uint *)(base + r.offset);\n"
    "    uint cost = single_grid((device const uint *)r.input, dst, r.limit);\n"
    "    uint total = simd_sum(cost);\n"
    "    if (!total) return;\n"
    "    uint paid = 0;\n"
    "    if (!lane) paid = reserve_work(budget, total);\n"
    "    if (simd_broadcast_first(paid) || !cost) return;\n"
    "    if (!reserve_work(budget, cost)) {\n"
    "        dst[0] = 0;\n"
    "        atomic_fetch_add_explicit(budget + 1, 1u, memory_order_relaxed);\n"
    "    }\n"
    "}\n";

static int native_team_enabled(void)
{
    static dispatch_once_t once;
    static int enabled;
    dispatch_once(&once, ^{
        const char *flag = getenv("WINMAC_GRID_TEAM");
        enabled = flag && !strcmp(flag, "1") && device.hasUnifiedMemory;
    });
    return enabled;
}

// A failed optional compile cannot change descriptor selection or dispatch size.
static id<MTLComputePipelineState> mtl4_team_pipeline(unsigned variant)
{
    static dispatch_once_t once[4];
    static id<MTLComputePipelineState> states[4];
    if (!variant || variant > 3 || !native_team_enabled()) return nil;
    dispatch_once(&once[variant], ^{
        NSString *shader = native_grid_source(NATIVE_TEAM_SOURCE);
        if (variant == 2) shader = [@"#define NATIVE_GRID_RUNS 1\n" stringByAppendingString:shader];
        if (variant == 3) shader = [@"#define NATIVE_GRID_1M 1\n" stringByAppendingString:shader];
        NSError *error = nil;
        id<MTLLibrary> lib = [device newLibraryWithSource:shader options:nil error:&error];
        id<MTLFunction> fn = [lib newFunctionWithName:@"native_team"];
        id<MTLComputePipelineState> ps = fn ? [device newComputePipelineStateWithFunction:fn error:&error] : nil;
        if (ps && ps.threadExecutionWidth == 32 && ps.maxTotalThreadsPerThreadgroup >= 32)
            states[variant] = ps;
        else
            fprintf(stderr, "winmac_metal: compute team unavailable: %s\n",
                    error.localizedDescription.UTF8String ?: "unsupported SIMD width");
    });
    return states[variant];
}

// Compact descriptor, but no SIMD reduction or collective reservation.
// Only select this ABI after successful compilation on the regular RT path.
static id<MTLComputePipelineState> mtl4_dense_compute_variant(int pointers)
{
    static id<MTLComputePipelineState> states[4];
    static dispatch_once_t once[4];
    if ((unsigned)pointers >= 4u) return nil;
    dispatch_once(&once[pointers], ^{
        if (pointers && ((pointers == 3 ? 2 : pointers) > native_grid_pointer_mode() || !native_grid_xyz())) return;
        id<MTLComputePipelineState> made = nil;
        const char *enable = getenv("WINMAC_DENSE_COMPUTE");
        const char *math = getenv("WINMAC_CLAMP_MATH");
        if ((enable && strcmp(enable, "1")) || (math && strcmp(math, "1"))) return;
        NSError *error = nil;
        const char *src =
            "// Dense compute only. One independent threadgroup per record just as in\n"
            "// clamp_batch. Deliberately retain its separate atomic load and add, since\n"
            "// grouped or compare/exchange reservations change the budget semantics.\n"
            "#ifdef NATIVE_GRID_POINTERS\n"
            "kernel void native_dense_compute(device const ulong *jobs [[buffer(0)]],\n"
            "#else\n"
            "kernel void native_dense_compute(device const SingleJob *jobs [[buffer(0)]],\n"
            "#endif\n"
            "        device atomic_uint *budget [[buffer(1)]], device uchar *base [[buffer(2)]],\n"
            "        uint i [[threadgroup_position_in_grid]], uint lane [[thread_index_in_threadgroup]]) {\n"
            "    if (lane != 0u) return;\n"
            "#ifdef NATIVE_GRID_1M\n"
            "    SingleJob r = {jobs[i], i * 12u, 1048576u};\n"
            "#elif defined(NATIVE_GRID_RUNS)\n"
            "    ulong meta = jobs[0];\n"
            "    SingleJob r = {jobs[i + 1u], i * (uint)(meta >> 32), (uint)meta};\n"
            "#elif defined(NATIVE_GRID_POINTERS)\n"
            "    SingleJob r = {jobs[i], i * 12u, 65535u};\n"
            "#else\n"
            "    SingleJob r = jobs[i];\n"
            "#endif\n"
            "    device uint *dst = (device uint *)(base + r.offset);\n"
            "    uint cost = single_grid((device const uint *)r.input, dst, r.limit);\n"
            "    if (cost) {\n"
            "        uint used = atomic_load_explicit(budget, memory_order_relaxed);\n"
            "        if (cost <= (1u << 27) - min(used, 1u << 27))\n"
            "            atomic_fetch_add_explicit(budget, cost, memory_order_relaxed);\n"
            "        else dst[0] = 0;\n"
            "    }\n"
            "}\n";
        NSString *shader = native_grid_source(src);
        if (pointers) shader = [@"#define NATIVE_GRID_POINTERS 1\n" stringByAppendingString:shader];
        if (pointers == 3) shader = [@"#define NATIVE_GRID_1M 1\n" stringByAppendingString:shader];
        if (pointers == 2) shader = [@"#define NATIVE_GRID_RUNS 1\n" stringByAppendingString:shader];
        id<MTLLibrary> lib = [device newLibraryWithSource:shader options:nil error:&error];
        id<MTLFunction> fn = [lib newFunctionWithName:@"native_dense_compute"];
        if (fn) made = [device newComputePipelineStateWithFunction:fn error:&error];
        if (!made || made.threadExecutionWidth != 32 || made.maxTotalThreadsPerThreadgroup < 64) {
            made = nil;
            fprintf(stderr, "winmac_metal: %s unavailable: %s\n",
                    pointers == 2 ? "compute runs" : pointers ? "compute pointers" : "dense compute",
                    error.localizedDescription.UTF8String ?: "unsupported width");
        }
        states[pointers] = made;
    });
    return states[pointers];
}

static id<MTLComputePipelineState> mtl4_dense_compute_pipeline(void)
{
    return mtl4_dense_compute_variant(0);
}

// CPU validates a whole draw range before choosing the descriptor ABI.
// Dynamic counts, mesh, multi-record and misaligned jobs keep the full path.
static inline int native_can_pack_draw(const uint64_t *op)
{
    return op[0] <= 1 && op[4] == 1 && !op[5] && !(op[2] & 3);
}

typedef struct { uint64_t input; uint32_t offset, indexed; } NativeDrawJob;
_Static_assert(sizeof(NativeDrawJob) == 16, "DrawJob ABI");

// One immutable input handle, a checked 32-bit byte offset and exactly
// one draw per job. Store the index flag in the byte offset, never in a
// GPU pointer. No input data, draw counts or budgets cross to the CPU.
typedef struct { uint64_t input; uint32_t output, stride; } NativeDrawStream;
_Static_assert(sizeof(NativeDrawStream) == 16, "DrawStream ABI");

static inline int native_stream_accept(uint64_t *handle, const uint64_t *op)
{
    if (!op[1] || op[2] > UINT32_MAX || (*handle && *handle != op[1])) return 0;
    *handle = op[1];
    return 1; // Caller also requires native_can_pack_draw for every job.
}

static inline uint64_t native_stream_bytes(uint64_t n)
{
    return sizeof(NativeDrawStream) + ((n * sizeof(uint32_t) + 15u) & ~UINT64_C(15));
}

static inline uint32_t native_stream_code(const uint64_t *op)
{
    return (uint32_t)(op[2] | op[0]);
}

// Mixed-source extension for V22's already validated, packed draws.
// The CPU keeps the handle dictionary. Metal reads a single 64-bit word
// per job, restoring its full aligned address before dereferencing it.
typedef struct {
    uint32_t output, stride;
    uint64_t reserved;
} NativeDrawTable;
_Static_assert(sizeof(NativeDrawTable) == 16, "DrawTable ABI");
typedef struct { uint64_t key[8], base[8]; uint32_t count, last; } NativeDrawKeys;

static inline uint32_t native_draw_find(const NativeDrawKeys *p, uint64_t key)
{
    if (p->count && p->key[p->last] == key) return p->last;
    for (uint32_t i = 0; i < p->count; ++i)
        if (p->key[i] == key) return i;
    return p->count;
}

// Called only after native_can_pack_draw. Check the offsets of the entire
// single-handle prefix too. Defer dictionary work until a second handle.
static inline int native_draw_collect(NativeDrawKeys *p, uint64_t first, int single, const uint64_t *op)
{
    if (op[2] >= (UINT64_C(1) << 30) || (op[2] & 3) || !op[1] || !first) return 0;
    if (single) return 1;
    if (!p->count) {
        p->key[0] = first;
        p->count = 1;
        p->last = 0;
    }
    uint32_t i = native_draw_find(p, op[1]);
    if (i == p->count) {
        if (i == 8) return 0;
        p->key[p->count++] = op[1];
    }
    p->last = i;
    return 1;
}

static inline uint64_t native_draw_table_bytes(uint64_t n)
{
    return sizeof(NativeDrawTable) + ((n * sizeof(uint64_t) + 15u) & ~UINT64_C(15));
}

// Prove the full admitted offset domain before reserving scratch, including
// the final byte of an indexed draw. No per-job overflow check is needed.
static inline int native_draw_base_ok(uint64_t base)
{
    const uint64_t last_byte = (UINT64_C(1) << 30) - 4u + 19u;
    return base && !(base & 3u) && base <= UINT64_MAX - last_byte;
}

static inline int native_draw_table_code(NativeDrawKeys *p, const uint64_t *op, uint64_t *code)
{
    uint32_t i = native_draw_find(p, op[1]);
    if (i >= p->count) return 0;
    p->last = i;
    *code = (p->base[i] + op[2]) | op[0];
    return 1;
}

// Published by the same dispatch_once as the V21 pipeline. Never read
// until mtl4_draw_pipeline has returned a non-nil fallback.
static id<MTLComputePipelineState> native_stream_pso;
static id<MTLComputePipelineState> native_table_pso;

static int native_draw_sources_enabled(void)
{
    static int enabled;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *v = getenv("WINMAC_DRAW_SOURCES");
        const char *stream = getenv("WINMAC_DRAW_STREAM");
        // Higher coverage lost GPU time in both balanced three-window screens.
        // Retain the CPU address path as a separately selectable experiment.
        enabled = v && !strcmp(v, "1") && (!stream || !strcmp(stream, "1"));
    });
    return enabled;
}
static id<MTLComputePipelineState> mtl4_draw_pipeline(void)
{
    static id<MTLComputePipelineState> made;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *enable = getenv("WINMAC_DRAW_PACK");
        if (enable && strcmp(enable,"1")) return;
        NSError *err = nil;
        const char *src =
        "#include <metal_stdlib>\n"
        "using namespace metal;\n"
        "struct DrawJob { ulong input; uint offset,indexed; };\n"
        "#ifdef DRAW_STREAM\n"
        "#ifdef DRAW_SOURCES\n"
        "struct DrawStream { uint output, stride; ulong reserved; };\n"
        "#else // Single source\n"
        "struct DrawStream { ulong input; uint output, stride; };\n"
        "#endif\n"
        "kernel void native_draw(device const DrawStream *stream [[buffer(0)]],\n"
        "#else\n"
        "kernel void native_draw(device const DrawJob *jobs [[buffer(0)]],\n"
        "#endif\n"
        "        device atomic_uint *budget [[buffer(1)]], device uchar *base [[buffer(2)]],\n"
        "        uint i [[thread_position_in_grid]], uint lane [[thread_index_in_simdgroup]],\n"
        "        uint group [[simdgroup_index_in_threadgroup]], uint groups [[simdgroups_per_threadgroup]]) {\n"
        "#ifdef DRAW_STREAM\n"
        "#ifdef DRAW_SOURCES\n"
        "    ulong word = ((device const ulong *)(stream + 1))[i];\n"
        "    DrawJob r = {word & ~1ul, stream->output + i * stream->stride, uint(word & 1ul)};\n"
        "#else // Single source\n"
        "    uint code = ((device const uint *)(stream + 1))[i];\n"
        "    DrawJob r = {stream->input + (code & ~3u), stream->output + i * stream->stride, code & 1u};\n"
        "#endif\n"
        "#else\n"
        "    DrawJob r = jobs[i];\n"
        "#endif\n"
        "    device const uint *a = (device const uint *)r.input;\n"
        "    device uint *d = (device uint *)(base + r.offset);\n"
        "    uint4 raw = uint4(*((device const packed_uint4 *)a));\n"
        "    uint count = min(raw.x, 1u << 24);\n"
        // count <= 2^24. Four instances always fit. Use an exact widening
        // product to prove the common case, including count=0 (divisor=1).
        // Overflow still takes V17's full unsigned quotient, with no change
        // to the cost or the threadgroup that competes for the shared budget.
        "    uint instances = raw.y;\n"
        "    if (instances > 4u && ulong(instances)*max(count,1u) > (1ul << 26))\n"
        "        instances = (1u << 26) / max(count,1u);\n"
        "    *((device packed_uint4 *)d) = packed_uint4(uint4(count, instances, raw.z, raw.w));\n"
        "    d[4] = r.indexed ? a[4] : 0;\n"
        "    uint cost = count * instances;\n"
        "    // At most 32 lanes times 2^26, hence the sum fits in uint.\n"
        "    uint subtotal = simd_sum(cost);\n"
        "    threadgroup uint parts[8];\n"
        "    threadgroup uint paid;\n"
        "    if (!lane) parts[group] = min(subtotal, (1u << 27) + 1u);\n"
        "    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
        "    if (!group) {\n"
        "        // Read the populated parts only. A partial group with fewer\n"
        "        // than 32 threads is necessarily the only group. Saturation\n"
        "        // bounds the sum to 8 * (2^27 + 1), including rejected work.\n"
        "        uint total = simd_sum(lane < groups ? parts[lane] : 0u);\n"
        "        if (!lane) paid = !total || reserve_work(budget, total);\n"
        "    }\n"
        "    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
        "    if (paid || !cost) return;\n"
        "    if (!reserve_work(budget, cost)) d[0] = 0;\n"
        "}\n";
        // Reuse the checked atomic reservation from the compute kernel.
        NSString *shader = [NSString stringWithFormat:@"%s\n%s", NATIVE_PACK_SOURCE, src];
        id<MTLLibrary> l = [device newLibraryWithSource:shader options:nil error:&err];
        id<MTLFunction> f = [l newFunctionWithName:@"native_draw"];
        if (f) made = [device newComputePipelineStateWithFunction:f error:&err];
        if (!made || made.threadExecutionWidth != 32 || made.maxTotalThreadsPerThreadgroup < 256) {
            made = nil;
            fprintf(stderr, "winmac_metal: using full draw descriptors: %s\n",
                    err.localizedDescription.UTF8String ?: "unsupported width");
        }
        const char *stream = getenv("WINMAC_DRAW_STREAM");
        if (!made || (stream && strcmp(stream,"1"))) return;
        NSString *variant = [@"#define DRAW_STREAM 1\n" stringByAppendingString:shader];
        err = nil;
        id<MTLLibrary> lib = [device newLibraryWithSource:variant options:nil error:&err];
        id<MTLFunction> fn = [lib newFunctionWithName:@"native_draw"];
        if (fn) native_stream_pso = [device newComputePipelineStateWithFunction:fn error:&err];
        if (!native_stream_pso || native_stream_pso.threadExecutionWidth != 32 ||
            native_stream_pso.maxTotalThreadsPerThreadgroup < 256) {
            native_stream_pso = nil;
            fprintf(stderr, "winmac_metal: draw stream unavailable, using packed draws: %s\n",
                    err.localizedDescription.UTF8String ?: "unsupported width");
        }
        if (!native_stream_pso || !native_draw_sources_enabled()) return;
        NSString *multi = [@"#define DRAW_SOURCES 1\n" stringByAppendingString:variant];
        err = nil;
        id<MTLLibrary> multi_lib = [device newLibraryWithSource:multi options:nil error:&err];
        id<MTLFunction> multi_fn = [multi_lib newFunctionWithName:@"native_draw"];
        if (multi_fn) native_table_pso = [device newComputePipelineStateWithFunction:multi_fn error:&err];
        if (!native_table_pso || native_table_pso.threadExecutionWidth != 32 ||
            native_table_pso.maxTotalThreadsPerThreadgroup < 256) {
            native_table_pso = nil;
            fprintf(stderr, "winmac_metal: draw sources unavailable, using packed draws: %s\n",
                    err.localizedDescription.UTF8String ?: "unsupported width");
        }
    });
    return made;
}

// Classify from command words only. A zero return disables the entire range.
// The existing packed path takes priority, and full descriptors never change.
static inline unsigned native_short_draw_width(unsigned width, const uint64_t *op)
{
    if (!width || !op[1] || !op[4] || op[4] > 32 || op[0] == 2 || op[0] > 5 ||
        (op[2] & 3) || (op[5] && (op[6] & 3)) ||
        (op[4] > 1 && ((op[3] & 3) || op[3] > UINT32_MAX / (op[4] - 1)))) return 0;
    return op[4] > 1 ? 32 : width;
}

// Additional proof after native_short_draw_width. Kind 2 (the sole
// consumer of widest) is excluded there. A single record never strides.
// Never fold flags into a GPU pointer or change the indirect output ABI.
typedef struct { uint64_t input; uint32_t offset, bits; } NativeShortJob;
_Static_assert(sizeof(NativeShortJob) == 16, "ShortJob ABI");
static inline int native_short_uncounted(const uint64_t *op)
{
    return !op[5] && (op[4] == 1 || op[3] <= 4095u * 4u) &&
           (op[0] < 4 || op[8] <= 4095u);
}

static inline NativeShortJob native_short_encode(uint64_t input, uint32_t offset, const uint64_t *c)
{
    uint32_t step = c[4] == 1 ? 0u : (uint32_t)(c[3] >> 2);
    uint32_t verts = c[0] < 4 ? 0u : (uint32_t)c[8];
    uint32_t bits = (uint32_t)c[0] | ((uint32_t)(c[4] - 1) << 3) | (step << 8) | (verts << 20);
    return (NativeShortJob){input, offset, bits};
}

static const char *NATIVE_SHORT_DRAW_SOURCE =
    "// CPU proves 1..32 records and kind in {0,1,3,4,5}. No dispatch records.\n"
    "// The usual 0/1 case has the same exact shortcut as native_draw.\n"
    "static uint short_draw_record(device const uint *a, device uint *d, uint kind, uint widest, uint vertices) {\n"
    "    if (kind > 1u) return clamped(a, d, kind, widest, vertices);\n"
    "    uint4 raw = uint4(*((device const packed_uint4 *)a));\n"
    "    uint count = min(raw.x, 1u << 24), instances = raw.y;\n"
    "    if (instances > 4u && ulong(instances) * max(count, 1u) > (1ul << 26))\n"
    "        instances = (1u << 26) / max(count, 1u);\n"
    "    *((device packed_uint4 *)d) = packed_uint4(uint4(count, instances, raw.z, raw.w));\n"
    "    d[4] = kind ? a[4] : 0u;\n"
    "    return count * instances;\n"
    "}\n"
    "#ifdef SHORT_UNCOUNTED\n"
    "struct ShortJob { ulong input; uint offset, bits; };\n"
    "#ifdef SHORT_STREAM\n"
    "struct ShortHeader { ulong input; uint output, stride; };\n"
    "kernel void native_short_draw(device const ShortHeader *stream [[buffer(0)]],\n"
    "#else\n"
    "kernel void native_short_draw(device const ShortJob *jobs [[buffer(0)]],\n"
    "#endif\n"
    "#else\n"
    "kernel void native_short_draw(device const ClampJob *jobs [[buffer(0)]],\n"
    "#endif\n"
    "        device atomic_uint *budget [[buffer(1)]], device uchar *base [[buffer(2)]],\n"
    "        uint tg [[threadgroup_position_in_grid]], uint lane [[thread_index_in_threadgroup]]) {\n"
    "#ifdef SHORT_UNCOUNTED\n"
    "#ifdef SHORT_STREAM\n"
    "    uint2 code = ((device const uint2 *)(stream+1))[tg];\n"
    "    ShortJob s = { stream->input+code.x, stream->output+tg*stream->stride, code.y };\n"
    "#else\n"
    "    ShortJob s = jobs[tg];\n"
    "#endif\n"
    "    ClampJob r = {s.input, 0ul, s.offset, s.bits & 7u, ((s.bits >> 8) & 4095u) << 2,\n"
    "                  ((s.bits >> 3) & 31u) + 1u, 0u, 0u, s.bits >> 20, 0u};\n"
    "#else\n"
    "    ClampJob r = jobs[tg];\n"
    "#endif\n"
    "    if (r.records == 1u && lane) return;\n"
    "    uint words = r.kind >= 4u ? 8u : 5u;\n"
    "    uint walked = r.counted ? min(r.records, *((device const uint *)r.count_gpu)) : r.records;\n"
    "    uint cost = 0u;\n"
    "    device uint *d = (device uint *)(base + r.out_off);\n"
    "    if (lane < r.records) {\n"
    "        d += lane * words;\n"
    "        if (lane < walked) {\n"
    "            device const uchar *src = (device const uchar *)r.in_gpu + lane * r.stride;\n"
    "            cost = short_draw_record((device const uint *)src, d, r.kind, r.widest, r.vertices);\n"
    "        } else {\n"
    "            for (uint w = 0; w < words; ++w) d[w] = 0u;\n"
    "        }\n"
    "    }\n"
    "    // Preserve FAST_SINGLE_RECORD's independent load and add. Single\n"
    "    // records never participate in a collective or share a reservation.\n"
    "    if (r.records == 1u) {\n"
    "        if (!cost) return;\n"
    "        uint used = atomic_load_explicit(budget, memory_order_relaxed);\n"
    "        if (cost <= (1u << 27) - min(used, 1u << 27)) {\n"
    "            atomic_fetch_add_explicit(budget, cost, memory_order_relaxed);\n"
    "            return;\n"
    "        }\n"
    "    } else {\n"
    "        if (!walked) return;\n"
    "        // Every lane of exactly one 32-wide SIMD group reaches this point.\n"
    "        // Prefix <= 32 * 2^26 fits uint. After the first overrun, V18\n"
    "        // rejects all later positive costs but keeps zero-cost records.\n"
    "        uint used = 0u;\n"
    "        if (!lane) used = atomic_load_explicit(budget, memory_order_relaxed);\n"
    "        uint left = (1u << 27) - min(simd_broadcast_first(used), 1u << 27);\n"
    "        uint prefix = simd_prefix_inclusive_sum(cost);\n"
    "        bool reject = cost != 0u && prefix > left;\n"
    "        uint spent = simd_sum(reject ? 0u : cost);\n"
    "        if (!lane && spent) atomic_fetch_add_explicit(budget, spent, memory_order_relaxed);\n"
    "        if (!reject) return;\n"
    "    }\n"
    "    d[0] = 0u;\n"
    "    if (r.kind >= 4u) { d[5] = 0u; d[6] = 0u; d[7] = 0u; }\n"
    "}\n";

static id<MTLComputePipelineState> mtl4_short_draw_pipeline(void)
{
    static id<MTLComputePipelineState> made;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *enable = getenv("WINMAC_SHORT_DRAW");
        const char *fast = getenv("WINMAC_METAL_SINGLE_CLAMP");
        const char *v11 = getenv("WINMAC_CLAMP_V11");
        if ((enable && strcmp(enable, "1")) || !fast || strcmp(fast, "1") ||
            (v11 && strcmp(v11, "1"))) return;
        const char *n00 = getenv("WINMAC_METAL_MESH_N00");
        NSString *source = [NSString stringWithFormat:@"#define CLAMP_V11 1\n%s%s\n%s",
            n00 && atoi(n00) ? "#define MESH_N00 1\n" : "", CLAMP_SOURCE, NATIVE_SHORT_DRAW_SOURCE];
        NSError *err = nil;
        id<MTLLibrary> lib = [device newLibraryWithSource:source options:nil error:&err];
        id<MTLFunction> fn = [lib newFunctionWithName:@"native_short_draw"];
        if (fn) made = [device newComputePipelineStateWithFunction:fn error:&err];
        if (!made || made.threadExecutionWidth != 32 || made.maxTotalThreadsPerThreadgroup < 32) {
            made = nil;
            fprintf(stderr, "winmac_metal: short draw unavailable, using clamp_batch: %s\n",
                    err.localizedDescription.UTF8String ?: "unsupported width");
        }
    });
    return made;
}

static id<MTLComputePipelineState> mtl4_uncounted_draw_pipeline(void)
{
    static id<MTLComputePipelineState> made;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *enable = getenv("WINMAC_SHORT_UNCOUNTED");
        const char *fast = getenv("WINMAC_METAL_SINGLE_CLAMP");
        const char *v11 = getenv("WINMAC_CLAMP_V11");
        if ((enable && strcmp(enable, "1")) || !fast || strcmp(fast, "1") ||
            (v11 && strcmp(v11, "1"))) return;
        const char *n00 = getenv("WINMAC_METAL_MESH_N00");
        NSString *source = [NSString stringWithFormat:@"#define SHORT_UNCOUNTED 1\n#define CLAMP_V11 1\n%s%s\n%s",
            n00 && atoi(n00) ? "#define MESH_N00 1\n" : "", CLAMP_SOURCE, NATIVE_SHORT_DRAW_SOURCE];
        NSError *err = nil;
        id<MTLLibrary> lib = [device newLibraryWithSource:source options:nil error:&err];
        id<MTLFunction> fn = [lib newFunctionWithName:@"native_short_draw"];
        if (fn) made = [device newComputePipelineStateWithFunction:fn error:&err];
        if (!made || made.threadExecutionWidth != 32 || made.maxTotalThreadsPerThreadgroup < 32) {
            made = nil;
            fprintf(stderr, "winmac_metal: compact short draw unavailable, using full descriptors: %s\n",
                    err.localizedDescription.UTF8String ?: "unsupported width");
        }
    });
    return made;
}

// Only reached after the original short uncounted path is available.
static id<MTLComputePipelineState> mtl4_short_stream_pipeline(void)
{
    static dispatch_once_t once;
    static id<MTLComputePipelineState> state;
    dispatch_once(&once, ^{
        const char *n00 = getenv("WINMAC_METAL_MESH_N00");
        NSString *source = [NSString stringWithFormat:@"#define SHORT_STREAM 1\n#define SHORT_UNCOUNTED 1\n#define CLAMP_V11 1\n%s%s\n%s",
            n00 && atoi(n00) ? "#define MESH_N00 1\n" : "", CLAMP_SOURCE, NATIVE_SHORT_DRAW_SOURCE];
        NSError *err = nil;
        id<MTLLibrary> lib = [device newLibraryWithSource:source options:nil error:&err];
        id<MTLFunction> fn = [lib newFunctionWithName:@"native_short_draw"];
        id<MTLComputePipelineState> ps = fn ? [device newComputePipelineStateWithFunction:fn error:&err] : nil;
        if (ps && ps.threadExecutionWidth==32 && ps.maxTotalThreadsPerThreadgroup>=32) state=ps;
        else fprintf(stderr,"winmac_metal: short stream unavailable, retaining short draw: %s\n",
            err.localizedDescription.UTF8String ?: "unsupported width");
    });
    return state;
}

// One group per original job, even in mixed batches. Do not use the
// per-SIMD packed reservation for independent singleton jobs. Keep the
// original 64-record tile, including the restart after a failed prefix.
typedef struct {
    uint64_t one, streak, longest, peak;
    int invalid;
} NativeMixPlan;

static inline void native_mix_note(NativeMixPlan *p, const uint64_t *op)
{
    const uint64_t n = op[4];
    if (n == 1) {
        ++p->one;
        if (++p->streak > p->longest) p->longest = p->streak;
    } else p->streak = 0;
    if (n > p->peak) p->peak = n;
    if (op[0] > 5 || op[0] == 2 || !op[1] || !n || n > 512 ||
        (op[2]&3) || (op[5] && (op[6]&3)) ||
        (n > 1 && ((op[3]&3) || op[3]>UINT32_MAX/(n-1)))) p->invalid=1;
}
static inline unsigned native_mix_width(const NativeMixPlan *p, uint64_t count, int eligible)
{
    if (!eligible || p->invalid || count < 64 || count > UINT32_MAX / 32 ||
        p->peak < 2 || p->one >= count || p->one < count-count/8 || p->longest < 32)
        return 0;
    return p->peak > 32 ? 32 : (p->peak < 8 ? (unsigned)p->peak : 8);
}

static const char *NATIVE_MIX_SOURCE =
    "#ifdef SHORT_UNCOUNTED\n"
    "struct MixJob { ulong input; uint offset, bits; };\n"
    "kernel void native_mixed(device const MixJob *jobs [[buffer(0)]],\n"
    "#else\n"
    "kernel void native_mixed(device const ClampJob *jobs [[buffer(0)]],\n"
    "#endif\n"
    "        device atomic_uint *budget [[buffer(1)]], device uchar *base [[buffer(2)]],\n"
    "        uint tg [[threadgroup_position_in_grid]], uint lane [[thread_index_in_threadgroup]],\n"
    "        uint width [[threads_per_threadgroup]]) {\n"
    "#ifdef SHORT_UNCOUNTED\n"
    "    MixJob s=jobs[tg];\n"
    "    ClampJob r={s.input,0ul,s.offset,s.bits&7u,((s.bits>>8)&4095u)<<2,\n"
    "                ((s.bits>>3)&31u)+1u,0u,0u,s.bits>>20,0u};\n"
    "#else\n"
    "    ClampJob r=jobs[tg];\n"
    "#endif\n"
    "    if (r.records == 1u && lane) return;\n"
    "    device uint *dest=(device uint *)(base+r.out_off);\n"
    "    device const uchar *args=(device const uchar *)r.in_gpu;\n"
    "    uint walked=r.counted ? min(r.records,*((device const uint *)r.count_gpu)) : r.records;\n"
    "    uint words=r.kind>=4u ? 8u : 5u;\n"
    "    if (r.records==1u) {\n"
    "        if (!walked) { for (uint j=0u;j<words;++j) dest[j]=0u; return; }\n"
    "        uint cost=clamped((device const uint *)args,dest,r.kind,r.widest,r.vertices);\n"
    "        if (!cost) return;\n"
    "        uint used=atomic_load_explicit(budget,memory_order_relaxed);\n"
    "        if (cost <= (1u<<27)-min(used,1u<<27)) atomic_fetch_add_explicit(budget,cost,memory_order_relaxed);\n"
    "        else { dest[0]=0u; if (words==8u) dest[5]=dest[6]=dest[7]=0u; }\n"
    "        return;\n"
    "    }\n"
    "    threadgroup uint costs[64];\n"
    "    for (uint first=0; first<r.records; first+=64u) {\n"
    "        uint n=min(64u,r.records-first);\n"
    "        uint live=min(n,subsat(walked,first));\n"
    "        for (uint j=lane;j<n;j+=width) {\n"
    "            uint k=first+j;\n"
    "            device uint *d=dest+k*words;\n"
    "            if (j<live) costs[j]=clamped((device const uint *)(args+k*r.stride),d,r.kind,r.widest,r.vertices);\n"
    "            else for (uint w=0;w<words;++w) d[w]=0;\n"
    "        }\n"
    "        threadgroup_barrier(mem_flags::mem_threadgroup);\n"
    "        if (!lane && live) {\n"
    "            uint used=atomic_load_explicit(budget,memory_order_relaxed);\n"
    "            uint left=(1u<<27)-min(used,1u<<27), spent=0u;\n"
    "            for (uint j=0;j<live;++j) {\n"
    "                uint cost=costs[j];\n"
    "                if (cost>left) { costs[j]=0xffffffffu; left=0u; }\n"
    "                else { left-=cost; spent+=cost; }\n"
    "            }\n"
    "            if (spent) atomic_fetch_add_explicit(budget,spent,memory_order_relaxed);\n"
    "        }\n"
    "        threadgroup_barrier(mem_flags::mem_threadgroup);\n"
    "        for (uint j=lane;j<live;j+=width) if (costs[j]==0xffffffffu) {\n"
    "            device uint *d=dest+(first+j)*words;\n"
    "            d[0]=0; if (words==8u) d[5]=d[6]=d[7]=0u;\n"
    "        }\n"
    "        if (first+64u<r.records) threadgroup_barrier(mem_flags::mem_threadgroup);\n"
    "    }\n"
    "}\n";

static id<MTLComputePipelineState> mtl4_mixed_pipeline(unsigned small)
{
    static dispatch_once_t once[2];
    static id<MTLComputePipelineState> made[2];
    dispatch_once(&once[small], ^{
        const char *fast=getenv("WINMAC_METAL_SINGLE_CLAMP"), *mem=getenv("WINMAC_CLAMP_V11");
        if (!fast || strcmp(fast,"1") || (mem && strcmp(mem,"1"))) return;
        const char *n00=getenv("WINMAC_METAL_MESH_N00");
        NSString *source=[NSString stringWithFormat:@"#define CLAMP_V11 1\n%s%s%s\n%s",
            small ? "#define SHORT_UNCOUNTED 1\n" : "", n00 && atoi(n00) ? "#define MESH_N00 1\n" : "",
            CLAMP_SOURCE,NATIVE_MIX_SOURCE];
        NSError *err=nil;
        id<MTLLibrary> library=[device newLibraryWithSource:source options:nil error:&err];
        id<MTLFunction> fn=[library newFunctionWithName:@"native_mixed"];
        id<MTLComputePipelineState> ps=fn ? [device newComputePipelineStateWithFunction:fn error:&err] : nil;
        if (ps && ps.threadExecutionWidth==32 && ps.maxTotalThreadsPerThreadgroup>=32) made[small]=ps;
        else fprintf(stderr,"winmac_metal: mixed draw unavailable, keeping original: %s\n",
            err.localizedDescription.UTF8String ?: "incompatible group");
    });
    return made[small];
}

// Only the CPU-owned descriptor is read. No aliases, GPU data, or barriers change.
static inline int m4_clear_vector(uint64_t address, struct clear_uav_args *a)
{
    if ((address & 15) || a->w < 4096 || (a->w & 3)) return 0;
    if (a->channels == 1) a->v[1] = a->v[0];
    if (a->channels == 1 || a->channels == 2) {
        a->v[2] = a->v[0];
        a->v[3] = a->v[1];
    } else if (a->channels != 4) return 0;
    a->w /= 4;
    return 1;
}

// Plain-index decode only. Keep V13's 64/256 paths for short grids and
// devices without 32-wide SIMD or a 1024-thread pipeline. Cache the
// pipeline's capability separately for each index width, not the grid size.
static inline NSUInteger m4_rt_index_group_size(id<MTLComputePipelineState> pipe,
    NSUInteger *cached, uint64_t count)
{
    if (count < 256) return 64;
    if (!*cached) {
        NSUInteger limit = pipe.maxTotalThreadsPerThreadgroup;
        *cached = pipe.threadExecutionWidth != 32 ? 64 :
            limit >= 1024 ? 1024 : limit >= 256 ? 256 : 64;
    }
    return *cached == 1024 && count < 1280 ? 256 : *cached;
}

// Position kernels use only thread_position_in_grid and have a tail guard.
// Leave tiny batches, unsupported pipelines and split diagnostic paths alone.
static inline NSUInteger m4_rt_group_size(id<MTLComputePipelineState> pipe,
    NSUInteger *cached, NSUInteger desired, uint64_t count)
{
    if (count < 256) return 64;
    if (!*cached) {
        NSUInteger limit = pipe.maxTotalThreadsPerThreadgroup;
        *cached = pipe.threadExecutionWidth != 32 ? 64 :
            (desired >= 1024 && limit >= 1024) ? 1024 :
            (desired >= 512 && limit >= 512) ? 512 : (limit >= 256 ? 256 : 64);
    }
    // The middle Float3 range benefits from a larger group. Larger meshes
    // remain on 512, where the 1024-wide result was less consistent.
    if (*cached == 1024 && count >= 1280 && count <= 4096) return 1024;
    if (*cached >= 512) return count < 512 ? 256 : 512;
    return *cached;
}

static void mtl4_dispatch_clamp_at(
    id<MTL4ComputeCommandEncoder> ce4, id<MTL4ArgumentTable> at_c, u64 output_base,
    id<MTLBuffer> scratch, M4ScratchView *view, u64 jobs_off, u64 n_jobs,
    id<MTLComputePipelineState> packed, NSUInteger packed_width) API_AVAILABLE(macos(26.0))
{
    id<MTLComputePipelineState> p = packed ?: clamp_batch_pipeline();
    if (!p || !scratch || !n_jobs) return;
    uint64_t base = mtl4_scratch_gpu(view, scratch);
    [ce4 setComputePipelineState:p];
    [at_c setAddress:base + jobs_off atIndex:0];
    [at_c setAddress:base atIndex:1];
    [at_c setAddress:base + output_base atIndex:2];
    if (packed) {
        [ce4 dispatchThreads:MTLSizeMake((NSUInteger)n_jobs, 1, 1)
            threadsPerThreadgroup:MTLSizeMake(packed_width, 1, 1)];
    } else {
        [ce4 dispatchThreadgroups:MTLSizeMake((NSUInteger)n_jobs, 1, 1)
            threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    }
}

static void mtl4_dispatch_clamp_batch(
    id<MTL4ComputeCommandEncoder> ce4, id<MTL4ArgumentTable> at_c,
    id<MTLBuffer> scratch, M4ScratchView *view, u64 jobs_off, u64 n_jobs,
    id<MTLComputePipelineState> packed, NSUInteger packed_width) API_AVAILABLE(macos(26.0))
{
    mtl4_dispatch_clamp_at(ce4, at_c, 0, scratch, view, jobs_off, n_jobs, packed, packed_width);
}

static int mtl4_pass_has_inpass_split(const u64 *w, u64 from, u64 words)
{
    int saw_draw = 0;
    for (u64 i = from; i < words;) {
        u64 h = w[i], k = h & 0xffff, l = (h >> 16) & 0xffff;
        if (!l || l > words - i) break;
        if (k == K_END_PASS || k == K_PASS) break;
        if (k == K_DRAW || k == K_DRAW_INDEXED || k == K_DRAW_MESH || k == K_DRAW_GEOMETRY
            || (k == K_INDIRECT && l == 17 && w[i + 1] != 2)) {
            saw_draw = 1;
        } else if (k == K_BARRIER && saw_draw) {
            u64 bf = (l == 2) ? w[i + 1] : (0x0fULL | (0x0fULL << 4) | (1ULL << 8));
            if (!((bf & 8ULL) && (bf & 128ULL))) { i += l; continue; }
            u64 j = i + l;
            while (j < words && (w[j] & 0xffff) == K_BARRIER) {
                u64 jl = (w[j] >> 16) & 0xffff;
                if (!jl || jl > words - j) break;
                j += jl;
            }
            if (j < words) {
                u64 nk = w[j] & 0xffff;
                if (nk != K_END_PASS && nk != K_PASS) return 1;
            }
        }
        i += l;
    }
    return 0;
}

static MTL4RenderPassDescriptor *mtl4_make_render_pass_desc(
    const u64 *o, BOOL reopen_load, BOOL will_split) API_AVAILABLE(macos(26.0))
{
    MTL4RenderPassDescriptor *pass = [MTL4RenderPassDescriptor new];
    static const MTLLoadAction loads[3] = { MTLLoadActionLoad, MTLLoadActionClear, MTLLoadActionDontCare };
    static const MTLStoreAction stores[2] = { MTLStoreActionStore, MTLStoreActionDontCare };
    for (int i = 0; i < 8; i++) {
        const u64 *c = o + 5 * i;
        if (!c[0]) continue;
        __unsafe_unretained MTLRenderPassColorAttachmentDescriptor *d = pass.colorAttachments[i];
        __unsafe_unretained id<MTLTexture> ct = OBJ(c[0]);
        d.texture = ct;
        d.level = c[1] & 0xffff;
        if (ct.textureType == MTLTextureType3D) d.depthPlane = (c[1] >> 16) & 0xffff;
        else d.slice = (c[1] >> 16) & 0xffff;
        d.loadAction = reopen_load ? MTLLoadActionLoad : loads[(c[2] & 0xff) % 3];
        d.storeAction = will_split ? MTLStoreActionStore : stores[((c[2] >> 8) & 0xff) % 2];
        d.clearColor = MTLClearColorMake(as_float(c[3]), as_float(c[3] >> 32),
                                         as_float(c[4]), as_float(c[4] >> 32));
    }
    const u64 *dp = o + 40, *st = o + 44;
    if (dp[0]) {
        __unsafe_unretained MTLRenderPassDepthAttachmentDescriptor *da = pass.depthAttachment;
        da.texture = OBJ(dp[0]);
        da.level = dp[1] & 0xffff;
        da.slice = (dp[1] >> 16) & 0xffff;
        da.loadAction = reopen_load ? MTLLoadActionLoad : loads[(dp[2] & 0xff) % 3];
        da.storeAction = will_split ? MTLStoreActionStore : stores[((dp[2] >> 8) & 0xff) % 2];
        double cd = as_float(dp[3]);
        if (da.loadAction == MTLLoadActionClear
            && da.texture.pixelFormat == MTLPixelFormatDepth16Unorm
            && cd > 0.0 && cd < 1.0) {
            cd = (floor(cd * 65535.0 + 0.5) + 0.25) / 65535.0;
            if (cd > 1.0) cd = 1.0;
        }
        da.clearDepth = cd;
    }
    if (st[0]) {
        __unsafe_unretained MTLRenderPassStencilAttachmentDescriptor *sa = pass.stencilAttachment;
        sa.texture = OBJ(st[0]);
        sa.level = st[1] & 0xffff;
        sa.slice = (st[1] >> 16) & 0xffff;
        sa.loadAction = reopen_load ? MTLLoadActionLoad : loads[(st[2] & 0xff) % 3];
        sa.storeAction = will_split ? MTLStoreActionStore : stores[((st[2] >> 8) & 0xff) % 2];
        sa.clearStencil = (uint32_t)st[3];
    }
    pass.renderTargetWidth = (NSUInteger)o[48];
    pass.renderTargetHeight = (NSUInteger)o[49];
    pass.defaultRasterSampleCount = o[50] ? (NSUInteger)o[50] : 1;
    if (o[51] > 1) pass.renderTargetArrayLength = (NSUInteger)o[51];
    return pass;
}

static int mtl4_shadow_encode(
    id<MTL4ComputeCommandEncoder> ce4, id<MTL4ArgumentTable> at_c,
    id<MTLComputePipelineState> original, id<MTLBuffer> heap, uint32_t vertical,
    uint8_t *tlab_ptr, uint64_t tlab_gpu, size_t tlab_cap, size_t *tlab_used,
    NSMutableArray **cb_retain, NSMutableArray **unres_list,
    NSMutableArray<void (^)(int)> **cb_post_done) API_AVAILABLE(macos(26.0))
{
    if (!shadowPipeline || !heap) return 0;
    id<MTLBuffer> route = [device newBufferWithLength:32
                                              options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
    if (!route) return 0;
    make_resident(route);
    if (!*cb_retain) *cb_retain = [NSMutableArray new];
    [*cb_retain addObject:route];
    if (!*unres_list) *unres_list = [NSMutableArray new];
    [*unres_list addObject:route];

    [ce4 barrierAfterEncoderStages:MTLStageDispatch
               beforeEncoderStages:MTLStageDispatch
                 visibilityOptions:MTL4VisibilityOptionDevice];
    [ce4 setComputePipelineState:shadowPipeline];
    [at_c setAddress:route.gpuAddress atIndex:3];
    [at_c setAddress:mtl4_tlab_push(tlab_ptr, tlab_gpu, tlab_cap, tlab_used, &vertical, sizeof(vertical), cb_retain, unres_list) atIndex:4];
    [at_c setAddress:heap.gpuAddress atIndex:5];
    [at_c setAddress:heap.gpuAddress atIndex:6];
    [ce4 dispatchThreadgroups:MTLSizeMake(vertical ? 32 : 16, vertical ? 16 : 32, 1)
        threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
    [ce4 barrierAfterEncoderStages:MTLStageDispatch
               beforeEncoderStages:MTLStageDispatch
                 visibilityOptions:MTL4VisibilityOptionDevice];
    [ce4 setComputePipelineState:original];
    [ce4 dispatchThreadgroupsWithIndirectBuffer:route.gpuAddress
                          threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
    [ce4 barrierAfterEncoderStages:MTLStageDispatch
               beforeEncoderStages:MTLStageDispatch
                 visibilityOptions:MTL4VisibilityOptionDevice];

    if (!*cb_post_done) *cb_post_done = [NSMutableArray new];
    [*cb_post_done addObject:[^(int ok_done) {
        if (!ok_done) return;
        uint32_t reason = ((const uint32_t *)route.contents)[3];
        if (reason > 3) return;
        shadowFeedback(vertical, reason);
        unsigned index = reason ? reason + 1 : vertical;
        atomic_fetch_add(&shadowCounts[index], 1);
    } copy]];
    return 1;
}

static NTSTATUS submit_mtl4_impl(struct submit_args *a) API_AVAILABLE(macos(26.0))
{
    @autoreleasepool {
        const u64 *w = (const u64 *)(uintptr_t)a->stream;
        pthread_mutex_lock(&submit_lock);
        if (fg_composite_target && fg_tail_target_write_op(fg_composite_target, w, 0, a->words)) fg_composite_target = nil;
        mtl4_check_queue_health_locked();

        if (atomic_load(&mtl4_gpu_halted)) {
            a->serial = last_serial;
            a->ok = 1;
            pthread_mutex_unlock(&submit_lock);
            return 0;
        }

        id<MTL4CommandQueue> q4 = (id<MTL4CommandQueue>)mtl4_queue;
        struct mtl4_trail_entry *cur_trail = mtl4_gpu_trail_on() ? mtl4_trail_begin(last_serial + 1) : NULL;
        id<MTL4ArgumentTable> at_c = (id<MTL4ArgumentTable>)mtl4_at_c;
        id<MTL4ArgumentTable> at_r0 = (id<MTL4ArgumentTable>)mtl4_at_r[0];
        id<MTL4ArgumentTable> at_r1 = (id<MTL4ArgumentTable>)mtl4_at_r[1];
        id<MTL4ArgumentTable> at_r2 = (id<MTL4ArgumentTable>)mtl4_at_r[2];
        id<MTL4ArgumentTable> at_r3 = (id<MTL4ArgumentTable>)mtl4_at_r[3];
        id<MTL4ArgumentTable> at_clear = (id<MTL4ArgumentTable>)mtl4_at_clear;

        const int profile_cpu = ct_on();
        const int reuse_args = bindings_enabled();
        const int rt_overlap = rt_overlap_on();
        const int blit_coal = mtl4_blit_coalesce_mode();
        const int tbdr_pipe = mtl4_tbdr_pipe_on();
        const int mesh_war = mtl4_mesh_war_mode();
        const MTL4VisibilityOptions alias_vis = mtl4_alias_on() ? MTL4VisibilityOptionResourceAlias : 0;
        const int rt_split = mtl4_rt_split_n();
        const int clamp_barrier = mtl4_clamp_barrier_on();
        const int gt_level = gt_env_level();
        const int gt_split = (gt_level >= 2);

        static int serial_compute = -1;
        if (serial_compute < 0) {
            const char *v = getenv("WINMAC_METAL_SERIAL_COMPUTE");
            if (!v || !v[0]) serial_compute = 1;
            else if (strcmp(v, "pipeline") == 0) serial_compute = 2;
            else if (strcmp(v, "direct") == 0) serial_compute = 3;
            else if (strcmp(v, "0") == 0) serial_compute = 0;
            else serial_compute = 1;
        }
        static int direct_ind_c = -1;
        if (direct_ind_c < 0) {
            const char *v = getenv("WINMAC_METAL_DIRECT_INDIRECT_COMPUTE");
            direct_ind_c = (v && v[0]) ? atoi(v) : 0;
        }
        static id<MTLDepthStencilState> default_depth = nil;
        if (!default_depth) {
            MTLDepthStencilDescriptor *dd = [MTLDepthStencilDescriptor new];
            dd.depthCompareFunction = MTLCompareFunctionAlways;
            dd.depthWriteEnabled = NO;
            default_depth = [device newDepthStencilStateWithDescriptor:dd];
        }

        // Pre-scan stream for TLAB, indirect scratch, rect expansion, and RT scratch budgets.
        NativeScratch layout = {0};
        static int compact_workspace = -1;
        if (compact_workspace < 0) {
            const char *cpu = getenv("WINMAC_CPU_BATCH");
            const char *e = getenv("WINMAC_INDIRECT_WORKSPACE");
            compact_workspace = cpu && !strcmp(cpu, "1") && (!e || !strcmp(e, "1"));
        }
        u64 indirect = 0, scratch_bytes = 16, tlab_bytes = 0;
        int has_indirect_draws = 0;
        u64 rect_expands = 0, rect_scratch_bytes = 0;
        u64 rt_scratch_bytes = 0, rt_scratch_one = 0;
        for (u64 i = 0; i < a->words;) {
            u64 h = w[i], k = h & 0xffff, l = (h >> 16) & 0xffff;
            if (!l || l > a->words - i) { layout.unsupported = 1; break; }
            if (k == K_DISPATCH && l == 12) {
                tlab_bytes += (w[i + 5] + 15) & ~15ull;
            } else if (k == K_ARGS && l == 6) {
                tlab_bytes += (w[i + 3] + 15) & ~15ull;
            } else if (k == K_AMBIENT && l == 10) {
                tlab_bytes += (w[i + 9] + 31) & ~15ull;
            } else if (k == K_INDIRECT && l == 17) {
                indirect++;
                u64 bytes = clamp_bytes(w + i + 1, direct_ind_c);
                scratch_bytes += bytes;
                native_scratch_note(&layout, w[i + 1], w[i + 5]);
                if (w[i + 1] == 2) tlab_bytes += (w[i + 13] + 15) & ~15ull;
                else has_indirect_draws = 1;
            } else if (k == K_EXPAND_RECTS_INDIRECT && l >= 9) {
                rect_expands++;
                u64 stride = w[i + 4] & 0xffffffffu, max_r = w[i + 5];
                rect_scratch_bytes += (max_r * 6ull * stride + 15) & ~15ull;
            } else if ((k == K_BUILD_BOTTOM && l >= 6) || (k == K_BUILD_TOP && l == 9)) {
                u64 need = (w[i + 3] + 255) & ~255ull;
                rt_scratch_bytes += need;
                if (need > rt_scratch_one) rt_scratch_one = need;
            }
            i += l;
        }

        // Acquire pooled indirect clamping scratch buffer.
        u64 done_serial = mtl4_safe_done_serial();
        static id<MTLBuffer> m4_scratch_buf[32];
        static u64 m4_scratch_serial[32];
        static uint8_t pack_pending[32];
        static NativePackStats pack_totals;
        static int m4_scratch_slot = 0;
        id<MTLBuffer> scratch = nil;
        M4ScratchView scratch_view = {0};
        u64 scratch_used = 16;
        u64 *clamped_at = NULL;
        int scratch_used_slot = -1;
        if (indirect > 0) {
            clamped_at = calloc((size_t)indirect, sizeof(u64));
            if (scratch_bytes > 16) {
                u64 want = (scratch_bytes + 65535ull) & ~65535ull;
                int picked = -1;
                for (int i = 0; i < 32; i++) {
                    int idx = (m4_scratch_slot + i) & 31;
                    if (m4_scratch_serial[idx] <= done_serial && m4_scratch_buf[idx] && m4_scratch_buf[idx].length >= want) {
                        picked = idx; break;
                    }
                }
                if (picked < 0) {
                    for (int i = 0; i < 32; i++) {
                        int idx = (m4_scratch_slot + i) & 31;
                        if (m4_scratch_serial[idx] <= done_serial) { picked = idx; break; }
                    }
                }
                if (picked >= 0) {
                    // This slot has already retired. Read the second word of
                    // its 16-byte budget header before any resize or clear.
                    // Never wait for statistics or inspect in-flight storage.
                    if (pack_pending[picked]) {
                        pack_totals.rejects += ((const uint32_t *)m4_scratch_buf[picked].contents)[1];
                        ++pack_totals.retired;
                        pack_pending[picked] = 0;
                    }
                    if (!m4_scratch_buf[picked] || m4_scratch_buf[picked].length < want) {
                        if (m4_scratch_buf[picked]) unresident(m4_scratch_buf[picked]);
                        m4_scratch_buf[picked] = [device newBufferWithLength:(NSUInteger)want
                                                                     options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
                        if (m4_scratch_buf[picked]) make_resident(m4_scratch_buf[picked]);
                    }
                    scratch = m4_scratch_buf[picked];
                    scratch_used_slot = picked;
                    m4_scratch_slot = (picked + 1) & 31;
                } else {
                    scratch = [device newBufferWithLength:(NSUInteger)want
                                                  options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
                    if (scratch) make_resident(scratch);
                }
                // Even after a GPU reset or missing clamp pipeline every output
                // must be zero, including dynamically unused records. Only CPU
                // descriptors assigned in full before dispatch may skip clearing.
                if (scratch) {
                    scratch_view.mapped = scratch.contents;
                    const NSUInteger bytes = scratch.length;
                    const u64 clear = native_scratch_prefix(&layout, indirect, scratch_bytes, sizeof(struct clamp_job),
                        compact_workspace && !rect_expands && !direct_ind_c && !gt_level && !rt_split &&
                        !clamp_barrier && alias_vis && bytes >= scratch_bytes);
                    memset(scratch_view.mapped, 0, (size_t)(clear < bytes ? clear : bytes));
                }
            }
        }

        // Acquire pooled private RT build scratch buffer.
        static id<MTLBuffer> m4_rt_buf[8];
        static u64 m4_rt_serial[8];
        id<MTLBuffer> rt_scratch = nil;
        u64 rt_scratch_used = 0;
        int rt_used_slot = -1;
        if (rt_scratch_bytes > 0) {
            u64 want = rt_scratch_bytes < RT_SCRATCH_MOST ? rt_scratch_bytes : (rt_scratch_one > RT_SCRATCH_MOST ? rt_scratch_one : RT_SCRATCH_MOST);
            want = (want + 65535ull) & ~65535ull;
            int picked = -1;
            for (int i = 0; i < 8; i++) {
                if (m4_rt_serial[i] <= done_serial && m4_rt_buf[i] && m4_rt_buf[i].length >= want) { picked = i; break; }
            }
            if (picked < 0) {
                for (int i = 0; i < 8; i++) {
                    if (m4_rt_serial[i] <= done_serial) { picked = i; break; }
                }
            }
            if (picked >= 0) {
                if (!m4_rt_buf[picked] || m4_rt_buf[picked].length < want) {
                    if (m4_rt_buf[picked]) unresident(m4_rt_buf[picked]);
                    m4_rt_buf[picked] = [device newBufferWithLength:(NSUInteger)want
                                                            options:MTLResourceStorageModePrivate | MTLResourceHazardTrackingModeUntracked];
                    if (m4_rt_buf[picked]) make_resident(m4_rt_buf[picked]);
                }
                rt_scratch = m4_rt_buf[picked];
                rt_used_slot = picked;
            } else {
                rt_scratch = [device newBufferWithLength:(NSUInteger)want
                                                 options:MTLResourceStorageModePrivate | MTLResourceHazardTrackingModeUntracked];
                if (rt_scratch) make_resident(rt_scratch);
            }
        }

        NSMutableArray *cb_retain = nil;
        NSMutableArray *unres_list = nil;
        NSMutableArray<void (^)(int)> *cb_post_done = nil;
        if (scratch && scratch_used_slot < 0) {
            if (!cb_retain) cb_retain = [NSMutableArray new];
            [cb_retain addObject:scratch];
            if (!unres_list) unres_list = [NSMutableArray new];
            [unres_list addObject:scratch];
        }
        if (rt_scratch && rt_used_slot < 0) {
            if (!cb_retain) cb_retain = [NSMutableArray new];
            [cb_retain addObject:rt_scratch];
            if (!unres_list) unres_list = [NSMutableArray new];
            [unres_list addObject:rt_scratch];
        }

        id<MTLBuffer> rect_scratch = nil;
        u64 *rect_offs = NULL;
        u64 rect_scratch_used = 0, rect_prepped = 0, rect_seen = 0;
        if (rect_expands > 0 && rect_scratch_bytes > 0) {
            rect_scratch = rect_expand_scratch_buf(rect_scratch_bytes, &cb_retain);
            rect_offs = calloc((size_t)rect_expands, sizeof(u64));
        }

        // Acquire initial command buffer ring slot.
        int slot = (int)(mtl4_ring_idx++ & (MTL4_CMD_RING - 1));
        if (!mtl4_wait_sem(mtl4_sem[slot], "submit_mtl4")) {
            free(clamped_at);
            free(rect_offs);
            a->serial = last_serial;
            a->ok = 1;
            pthread_mutex_unlock(&submit_lock);
            return 0;
        }
        id<MTL4CommandAllocator> alloc = (id<MTL4CommandAllocator>)mtl4_alloc[slot];
        id<MTL4CommandBuffer> cb4 = (id<MTL4CommandBuffer>)mtl4_cb[slot];
        [alloc reset];
        [cb4 beginCommandBufferWithAllocator:alloc];
        int cb_open = 1, mid_committed = 0;

        // Size per-slot TLAB buffer (256 KiB baseline + stream bytes, min 1 MiB).
        size_t want_tlab = (size_t)(((tlab_bytes + (256ull << 10) + 262143ull) & ~262143ull));
        if (want_tlab < (1u << 20)) want_tlab = (1u << 20);
        if (!mtl4_tlab_buf[slot] || mtl4_tlab_cap[slot] < want_tlab) {
            if (mtl4_tlab_buf[slot]) unresident(mtl4_tlab_buf[slot]);
            id<MTLBuffer> tb = [device newBufferWithLength:want_tlab
                                                   options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
            if (tb) {
                make_resident(tb);
                mtl4_tlab_buf[slot] = tb;
                mtl4_tlab_ptr[slot] = (uint8_t *)tb.contents;
                mtl4_tlab_gpu[slot] = tb.gpuAddress;
                mtl4_tlab_cap[slot] = tb.length;
            }
        }
        uint8_t *tlab_ptr = mtl4_tlab_ptr[slot];
        uint64_t tlab_gpu = mtl4_tlab_gpu[slot];
        size_t tlab_cap = mtl4_tlab_cap[slot];
        size_t tlab_used = 0;

        // GPU timestamp profiler state for this CB.
        id gt4_heap = mtl4_gt_acquire(a->words);
        static NativeSamplePlan sample_plan;
        static int sample_init;
        if (!sample_init) {
            sample_plan.rate = native_sample_rate(getenv("WINMAC_NATIVE_SAMPLE"));
            sample_init = 1;
        }
        const int sampling = sample_plan.rate && !gt_level && !gt4_heap && native_sample_pick(&sample_plan);
        unsigned sample_part = 1;
        NativeSample *capture = sampling ? native_sample_acquire(&sample_plan, sample_part) : NULL;
        struct gt_rec gt_rec[GT_MAX];
        int gt_n = 0;
        struct gt_rec *gt_cur = NULL;
        uint32_t gt_pre[3] = { 0, 0, 0 };
        u64 gt_pre_bytes = 0;

        // Active encoder state.
        id<MTL4ComputeCommandEncoder> ce4 = nil;
        id<MTL4RenderCommandEncoder> r4 = nil;
        MTLStages ce4_stages_dirty = 0;
        MTLStages ce4_bar_disp = 0, ce4_bar_blit = 0, ce4_bar_accel = 0;
        int ce4_vis_disp = 0, ce4_vis_blit = 0, ce4_vis_accel = 0;
        int blit_untracked = 0;
        int compute_dirty = 0, render_dirty = 0, rect_expanded_next = 0;
        int compute_wrote_since_enc = 0, ind_c_saw_barrier = 0;
        int render_bar_pending = 0, pass_waited_all_render = 0;
        u64 r_draws = 0;
        int rt_ind_count = 0, blas_cb_count = 0;
        u64 acc_dst[256], acc_src[256];
        u64 acc_sb[256], acc_se[256];
        int acc_n = 0, acc_has_blas = 0, acc_has_tlas = 0;

        // Compute & render CPU shadow caches.
        u64 cur_cpipe = 0, cur_ch0 = 0, cur_ch1 = 0, previous_indirect_buffer = 0;
        struct bound_args compute_args = {0}, render_args[4] = {{0}};
        int cur_ctlab = 0;
        u64 cur_rpipe = 0, cur_rdstate = ~0ull, cur_rh[4][2] = {{0}};
        int cur_rtlab[4] = {0}, at_r_bound[4] = {0};
        const u64 *vertex_slots[25] = {0};
        struct draw_info last_info = {0};
        bool has_info = false;
        u64 cur_raster[7] = {0}, cur_blend[2] = {0}, cur_sref[2] = {0};
        int cur_has_raster = 0, cur_has_blend = 0, cur_has_sref = 0;
        MTLViewport cur_vps[16];
        u64 cur_vp_n = 0;
        MTLScissorRect cur_scs[16];
        u64 cur_sc_n = 0;
        u64 pass_w = 0, pass_h = 0, fp_rp = 0;
        static NativeSizeLog size_log;
        static int compact = -1;
        if (compact < 0) {
            const char *e = getenv("WINMAC_CPU_BATCH");
            compact = e && !strcmp(e, "1");
        }
        static NativeBatch batch;
        static uint64_t stream_batches, stream_jobs, stream_saved;
        static uint64_t fitted_runs, fitted_saved, fitted_extra;
        static uint64_t mix_candidates, mix_jobs, mix_one, mix_peak, mix_longest, mix_runs;
        static uint64_t mix_short, mix_generic, mix_ineligible, mix_no_ps, mix_saved;
        static uint64_t ix_runs, ix_saved, ix_groups, pos_groups, rect_calls, rect_capacity, rect_tail;
        static uint64_t ix_bins[6], pos_bins[6];
        static dispatch_once_t audit_once;
        static int mixed_mode, fit_index, draw_runs_mode, short_stream_mode;
        static uint64_t packed_runs, packed_tiles, packed_groups, packed_saved;
        static uint64_t pos_all, pos_full, pos_mixed, pos_tails, pos_ideal;
        static uint64_t run_batches, run_jobs, run_saved, run_unfit;
        static uint64_t ss_batches, ss_jobs, ss_saved, ss_geometry, ss_rebased;
        static uint64_t ss_small, ss_diverse, ss_other, ss_skipped;
        dispatch_once(&audit_once, ^{
            const char *mf=getenv("WINMAC_DRAW_MIXED"), *fi=getenv("WINMAC_INDEX_FIT");
            mixed_mode = mf && !strcmp(mf,"1");
            const char *dr=getenv("WINMAC_DRAW_RUNS"), *ss=getenv("WINMAC_SHORT_STREAM");
            draw_runs_mode = dr && !strcmp(dr,"1");
            short_stream_mode = !ss || !strcmp(ss,"1");
            fit_index = !fi || !strcmp(fi,"1");
        });
        static uint64_t source_batches, source_jobs, source_saved, source_candidates;
        static int share_roots=-1, vertex_reuse=0;
        if (share_roots<0) {
            const char *e=getenv("WINMAC_SHARED_ROOTS");
            // An explicit V19 binding opt-out also disables render-only reuse.
            const char *bind=getenv("WINMAC_BIND_REUSE");
            const char *v=getenv("WINMAC_VERTEX_REUSE");
            vertex_reuse=compact && device.hasUnifiedMemory && (!bind || reuse_args) &&
                (!v || !strcmp(v,"1"));
            share_roots=compact && device.hasUnifiedMemory && (!e || !strcmp(e,"1")) &&
                (!bind || reuse_args);
        }
        NativeRootTable roots={0};
        static int rt_batch = -1, rt_trace = 0, rt_pack = 0, solo_dense = 0, extra_compute = 0;
        static int depth_drop_clear = 0, depth_dual = 0;
        static int clamp_mixed = 0, depth_direct = 0, depth_reverse = 0, depth_pair = 0, read_pair = 0;
        if (rt_batch < 0) {
            const char *e = getenv("WINMAC_NATIVE_RT_BATCH");
            rt_batch = compact && e && !strcmp(e, "1") && winmac_family(device) == 1010;
            const char *t = getenv("WINMAC_NATIVE_RT_TRACE");
            rt_trace = rt_batch && t && !strcmp(t, "1");
            const char *pack = getenv("WINMAC_RT_PACK");
            const char *single = getenv("WINMAC_METAL_SINGLE_CLAMP");
            rt_pack = rt_batch && pack && !strcmp(pack, "1") && single && !strcmp(single, "1");
            const char *multi = getenv("WINMAC_EXTRA_COMPUTE");
            extra_compute = rt_pack && !rt_trace && (!multi || !strcmp(multi, "1"));
            const char *extra = getenv("WINMAC_SOLO_DENSE");
            solo_dense = rt_pack && !rt_trace && (!extra || !strcmp(extra, "1"));
            const char *clamp_mixed_env = getenv("WINMAC_CLAMP_MIXED");
            clamp_mixed = rt_pack && !rt_trace && (!clamp_mixed_env || !strcmp(clamp_mixed_env, "1"));
            const char *depth_flag = getenv("WINMAC_DEPTH_DIRECT");
            const char *array_flag = getenv("WINMAC_SHADOW_ARRAY");
            depth_direct = rt_batch && (!depth_flag || !strcmp(depth_flag, "1"));
            depth_reverse = depth_direct && (!array_flag || !strcmp(array_flag, "1"));
            const char *pair_flag = getenv("WINMAC_DEPTH_PAIR");
            const char *drop_flag = getenv("WINMAC_DEPTH_DROP_CLEAR");
            depth_drop_clear = depth_direct && (!drop_flag || !strcmp(drop_flag, "1"));
            const char *read_flag = getenv("WINMAC_DEPTH_READ_PAIR");
            read_pair = depth_direct && (!read_flag || !strcmp(read_flag, "1"));
            const char *dual_flag = getenv("WINMAC_DEPTH_DUAL");
            depth_dual = read_pair && device.hasUnifiedMemory && (!dual_flag || !strcmp(dual_flag, "1"));
            depth_pair = depth_direct && (!pair_flag || !strcmp(pair_flag, "1"));
            // Start compiling during setup if the first submission has no indirect work.
            if (rt_pack && !indirect && !gt_level && !rt_split && !direct_ind_c && !clamp_barrier && alias_vis) {
                dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                    @autoreleasepool {
                        (void)mtl4_single_pipeline();
                        (void)mtl4_draw_pipeline();
                        if (mtl4_dense_compute_pipeline() && native_grid_pointer_mode())
                            (void)mtl4_dense_compute_variant(native_grid_pointer_mode() == 2 ? 3 : 1);
                        if (mtl4_short_draw_pipeline()) (void)mtl4_uncounted_draw_pipeline();
                        if (depth_direct) {
                            id<MTLDepthStencilState> ds = nil;
                            id<MTL4ArgumentTable> table = nil;
                            (void)native_depth_pipeline(0, &ds, &table);
                            if (depth_reverse) (void)native_shadow_read_pipeline();
                            if (read_pair) (void)native_read_pair_pipeline(0);
                            if (depth_dual) (void)native_depth_dual_pipeline();
                            if (depth_pair) (void)native_pair_pipeline(&ds, &table);
                        }
                    }
                });
            }
        }
        static NativeRTStats rt_totals;
        NativeRTStats *rt_stats = rt_batch ? &rt_totals : NULL;
        NativeRTBinding rt_slots[6] = {0};
        static int float3_on = -1, dup_metrics = 0;
        if (float3_on < 0) {
            const char *f3 = getenv("WINMAC_RT_FLOAT3");
            const char *dups = getenv("WINMAC_RT_DUP_METRICS");
            float3_on = rt_batch && f3 && !strcmp(f3, "1");
            dup_metrics = rt_batch && dups && !strcmp(dups, "1");
#ifdef WINMAC_HAVE_RT_DIAG
            if (float3_on) {
                dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                    @autoreleasepool {
                        (void)native_float3_pipeline(device);
                        (void)native_xyz_variant(device, 1);
                        if (!dup_metrics) {
                            (void)native_index_pipeline(device, 0);
                            (void)native_index_pipeline(device, 1);
                            (void)native_position_pipeline(device);
                        }
                    }
                });
            }
#else
            float3_on = 0;
#endif
        }
        static NativeDecodeStats decode_totals;
        NativeDecodeRecent decode_recent;
        decode_recent.used = decode_recent.next = 0;
        int last_fast_position = 0;
        // Device limits are properties of these five fixed pipeline states.
        // Cache per submission; never inspect, copy or synchronize GPU arguments.
        NSUInteger rt_width[5] = {0};
        const int plan_compute = rt_batch && !clamp_barrier && !direct_ind_c && !gt_level && !rt_split && alias_vis;
        const int plan_sync = plan_compute && !dup_metrics && !sample_plan.rate && !gt4_heap &&
            !profile_cpu && scratch_bytes <= UINT32_MAX;
        const int grid_xyz = plan_compute && rt_pack && native_grid_xyz();
        const int draw_sources = !rt_trace && native_draw_sources_enabled();
        const int runs_mode = draw_runs_mode && compact && plan_sync && !capture && !rt_trace &&
            !draw_sources && device.hasUnifiedMemory;
        const int short_mode = short_stream_mode && compact && plan_sync && !capture && !rt_trace &&
            !mixed_mode && device.hasUnifiedMemory;
        const int pointer_mode = grid_xyz ? native_grid_pointer_mode() : 0;
        // Diagnostic only. Preserve the original scheduling at a contended budget by default.
        static dispatch_once_t trim_once;
        static int trim_single;
        dispatch_once(&trim_once, ^{
            const char *flag = getenv("WINMAC_GRID_TRIM");
            trim_single = flag && !strcmp(flag, "1");
        });
        const int team_enabled = pointer_mode && !trim_single && native_team_enabled();
        int did_pack = 0;
        __unsafe_unretained id<MTLComputePipelineState> pack_pipe =
            (rt_pack && plan_compute && indirect >= 2 && scratch_bytes <= UINT32_MAX) ? mtl4_single_pipeline() : nil;
        NativeBuffer index_buffer = {0}, heaps[2] = {{0}};
        NativeClampCache clamp_cache = {0};
        scratch_view.stats = compact ? &batch : NULL;
        static int size_enabled = -1;
        if (size_enabled < 0) {
            const char *e = getenv("WINMAC_NATIVE_SIZE_LOG");
            size_enabled = e && !strcmp(e, "1");
        }
        u64 size_draws = 0;
        MTL4RenderPassDescriptor *fg_pass_desc = nil;
        NSUInteger fg_pass_w = 0, fg_pass_h = 0, fg_pass_arr = 1;
        unsigned fg_pipe_writes = 0, fg_draw_writes = 0;
        int fg_pipe_rev_z = -1, fg_draw_rev_z = -1;
        const u64 *cur_begin = NULL, *prev_begin = NULL;
        const u64 *depth_gather = NULL;
        int adj = 0;
        struct rt_write_run rt_run = {0};
        u64 indirect_seen = 0;
        int ok = 1;
        u64 at = 0;

#define M4_TLAB(ptr, bytes) mtl4_tlab_push(tlab_ptr, tlab_gpu, tlab_cap, &tlab_used, (ptr), (size_t)(bytes), &cb_retain, &unres_list)
#define M4_SAMPLE_BEGIN(mask) do { if (capture) native_sample_stamp(capture, cb4, 0, (mask)); } while (0)
#define M4_SAMPLE_END() do { if (capture) native_sample_stamp(capture, cb4, 1, 0); } while (0)
#define M4_GT_PRE() do { \
    if (gt_cur) { \
        gt_cur->pre_copies = gt_pre[0]; gt_cur->pre_fills = gt_pre[1]; \
        gt_cur->pre_tex = gt_pre[2]; gt_cur->pre_bytes = gt_pre_bytes; \
    } \
    gt_pre[0] = gt_pre[1] = gt_pre[2] = 0; gt_pre_bytes = 0; \
} while (0)
#define M4_RESET_C() do { \
    cur_cpipe = 0; cur_ch0 = 0; cur_ch1 = 0; cur_ctlab = 0; previous_indirect_buffer = 0; \
    compute_args = (struct bound_args){0}; \
} while (0)
#define M4_RESET_R() do { \
    cur_rpipe = 0; cur_rdstate = ~0ull; memset(cur_rh, 0, sizeof(cur_rh)); \
    memset(cur_rtlab, 0, sizeof(cur_rtlab)); memset(render_args, 0, sizeof(render_args)); \
    memset(at_r_bound, 0, sizeof(at_r_bound)); memset(vertex_slots, 0, sizeof(vertex_slots)); \
    has_info = false; \
    cur_has_raster = 0; cur_has_blend = 0; cur_has_sref = 0; cur_vp_n = 0; cur_sc_n = 0; \
    fg_pipe_writes = 0; fg_pipe_rev_z = -1; \
} while (0)
#define M4_BLIT_RESET() do { \
    m4_buf_state_reset(&m4_buf_st); m4_tex_state_reset(&m4_tex_st); blit_untracked = 0; \
} while (0)
#define M4_SIZE_FLUSH() do { \
    if (size_enabled && size_draws && cur_begin) { \
        native_size_draws(&size_log.window, native_size_scene(cur_begin), size_draws, \
            cur_vp_n ? cur_vps[0].width : pass_w, cur_vp_n ? cur_vps[0].height : pass_h, \
            (unsigned)pass_w, (unsigned)pass_h, \
            (unsigned)(cur_sc_n ? cur_scs[0].width : pass_w), (unsigned)(cur_sc_n ? cur_scs[0].height : pass_h)); \
        size_draws = 0; \
    } \
} while (0)
#define M4_END_R4() do { \
    if (r4) { \
        M4_SIZE_FLUSH(); \
        if (tbdr_pipe) { \
            [r4 updateFence:mtl4_rfence afterEncoderStages:M4_ALL_RENDER]; \
            mtl4_rfence_armed = 1; \
        } else { \
            [r4 updateFence:mtl4_fence afterEncoderStages:M4_ALL_RENDER]; \
            mtl4_rfence_armed = 0; \
        } \
        [r4 endEncoding]; \
        M4_SAMPLE_END(); \
        r4 = nil; \
        if (fg_pass_desc) { \
            fg_pass_note_m4_pass(fg_pass_desc, fg_pass_w, fg_pass_h, fg_pass_arr, fg_draw_writes, fg_draw_rev_z); \
            fg_pass_desc = nil; fg_pass_w = 0; fg_pass_h = 0; fg_pass_arr = 1; \
            fg_draw_writes = 0; fg_draw_rev_z = -1; \
        } \
        mtl4_last_was_render = 1; \
        if (gt4_heap && gt_cur) { \
            [cb4 writeTimestampIntoHeap:(id<MTL4CounterHeap>)gt4_heap atIndex:(NSUInteger)(2 * gt_n + 1)]; \
            gt_n++; gt_cur = NULL; \
        } \
        render_dirty = 0; rect_expanded_next = 0; r_draws = 0; pass_w = 0; pass_h = 0; \
        cur_begin = NULL; M4_RESET_R(); \
    } \
} while (0)
#define M4_END_CE4() do { \
    if (ce4) { \
        if ((ce4_bar_disp | ce4_bar_blit | ce4_bar_accel) && profile_cpu) atomic_fetch_add(&bar_skipped, 1); \
        [ce4 updateFence:mtl4_fence afterEncoderStages:M4_CE_ALL3]; \
        [ce4 endEncoding]; \
        M4_SAMPLE_END(); \
        ce4 = nil; \
        mtl4_alias_due = 1; \
        mtl4_rfence_armed = 0; \
        mtl4_last_was_render = 0; \
        if (gt4_heap && gt_cur) { \
            [cb4 writeTimestampIntoHeap:(id<MTL4CounterHeap>)gt4_heap atIndex:(NSUInteger)(2 * gt_n + 1)]; \
            gt_n++; gt_cur = NULL; \
        } \
        ce4_stages_dirty = 0; ce4_bar_disp = 0; ce4_bar_blit = 0; ce4_bar_accel = 0; \
        ce4_vis_disp = 0; ce4_vis_blit = 0; ce4_vis_accel = 0; \
        compute_dirty = 0; compute_wrote_since_enc = 0; ind_c_saw_barrier = 0; \
        rt_ind_count = 0; acc_n = 0; acc_has_blas = 0; acc_has_tlas = 0; rt_run.buffer = 0; \
        M4_BLIT_RESET(); M4_RESET_C(); \
    } \
} while (0)
#define M4_OPEN_CE4() do { \
    if (!ce4) { \
        M4_END_R4(); \
        if (profile_cpu) atomic_fetch_add(&enc_compute, 1); \
        if (gt4_heap && gt_n < GT_MAX) { \
            [cb4 writeTimestampIntoHeap:(id<MTL4CounterHeap>)gt4_heap atIndex:(NSUInteger)(2 * gt_n)]; \
            gt_cur = &gt_rec[gt_n]; memset(gt_cur, 0, sizeof(*gt_cur)); M4_GT_PRE(); \
            gt_cur->kind = 0; \
        } else { gt_cur = NULL; } \
        M4_SAMPLE_BEGIN(0); \
        ce4 = [cb4 computeCommandEncoder]; \
        if (!ce4) { ok = 0; break; } \
        [ce4 setArgumentTable:at_c]; \
        [ce4 waitForFence:mtl4_fence beforeEncoderStages:M4_CE_ALL3]; \
        if (mtl4_rfence_armed) [ce4 waitForFence:mtl4_rfence beforeEncoderStages:M4_CE_ALL3]; \
        if (mtl4_need_queue_bar || atomic_exchange(&mtl4_post_fault_bar, 0)) { \
            [ce4 barrierAfterQueueStages:MTLStageAll beforeStages:M4_CE_ALL3 \
                       visibilityOptions:MTL4VisibilityOptionDevice | MTL4VisibilityOptionResourceAlias]; \
            mtl4_need_queue_bar = 0; mtl4_alias_due = 0; mtl4_alias_due_render = 0; \
        } \
        if (alias_vis && (mtl4_alias_due || mtl4_alias_due_render)) { \
            [ce4 barrierAfterQueueStages:M4_CE_ALL3 | (mtl4_alias_due_render ? M4_ALL_RENDER : 0) beforeStages:M4_CE_ALL3 \
                       visibilityOptions:MTL4VisibilityOptionDevice | alias_vis]; \
            mtl4_alias_due = 0; mtl4_alias_due_render = 0; \
        } \
        ce4_stages_dirty = 0; ce4_bar_disp = 0; ce4_bar_blit = 0; ce4_bar_accel = 0; \
        ce4_vis_disp = 0; ce4_vis_blit = 0; ce4_vis_accel = 0; render_bar_pending = 0; M4_BLIT_RESET(); \
    } \
} while (0)
#define M4_PREP_DISPATCH() do { \
    M4_OPEN_CE4(); \
    if (!ok) break; \
    if (capture) { \
        capture->mask |= 1u << native_sample_dispatch(kind); \
        if (kind != K_INDIRECT && kind != K_DISPATCH) native_sample_handle(capture, 0); \
    } \
    MTLStages _x = ce4_stages_dirty & (MTLStageBlit | MTLStageAccelerationStructure); \
    MTLStages _w = ce4_bar_disp | _x; \
    if (_w) { \
        MTL4VisibilityOptions _v = (_x || ce4_vis_disp) ? (MTL4VisibilityOptionDevice | alias_vis) : MTL4VisibilityOptionNone; \
        [ce4 barrierAfterEncoderStages:_w \
                   beforeEncoderStages:MTLStageDispatch \
                     visibilityOptions:_v]; \
        if (ce4_bar_disp && profile_cpu) atomic_fetch_add(&bar_sent, 1); \
        ce4_bar_disp = 0; ce4_vis_disp = 0; \
        if (_w & MTLStageBlit) { ce4_stages_dirty &= ~MTLStageBlit; M4_BLIT_RESET(); } \
        if (_w & MTLStageAccelerationStructure) { ce4_stages_dirty &= ~MTLStageAccelerationStructure; acc_n = 0; acc_has_blas = 0; acc_has_tlas = 0; } \
    } \
} while (0)
#define M4_PREP_BLIT() do { \
    M4_OPEN_CE4(); \
    if (!ok) break; \
    if (capture) capture->mask |= 1u << NSM_BLIT; \
    MTLStages _x = ce4_stages_dirty & (MTLStageDispatch | MTLStageAccelerationStructure); \
    MTLStages _w = ce4_bar_blit | _x; \
    if (_w) { \
        MTL4VisibilityOptions _v = (_x || ce4_vis_blit) ? (MTL4VisibilityOptionDevice | alias_vis) : MTL4VisibilityOptionNone; \
        [ce4 barrierAfterEncoderStages:_w \
                   beforeEncoderStages:MTLStageBlit \
                     visibilityOptions:_v]; \
        if (ce4_bar_blit && profile_cpu) atomic_fetch_add(&bar_sent, 1); \
        ce4_bar_blit = 0; ce4_vis_blit = 0; \
        if (_w & MTLStageDispatch) { ce4_stages_dirty &= ~MTLStageDispatch; compute_dirty = 0; } \
        if (_w & MTLStageAccelerationStructure) { ce4_stages_dirty &= ~MTLStageAccelerationStructure; acc_n = 0; acc_has_blas = 0; acc_has_tlas = 0; } \
        if (_w & MTLStageBlit) { M4_BLIT_RESET(); } \
    } \
} while (0)
#define M4_PREP_ACCEL() do { \
    M4_OPEN_CE4(); \
    if (!ok) break; \
    if (capture) capture->mask |= 1u << (kind == K_BUILD_BOTTOM ? NSM_BLAS : kind == K_BUILD_TOP ? NSM_TLAS : NSM_RT_AUX); \
    MTLStages _x = ce4_stages_dirty & (MTLStageDispatch | MTLStageBlit); \
    MTLStages _w = ce4_bar_accel | _x; \
    if (_w) { \
        MTL4VisibilityOptions _v = (_x || ce4_vis_accel) ? (MTL4VisibilityOptionDevice | alias_vis) : MTL4VisibilityOptionNone; \
        [ce4 barrierAfterEncoderStages:_w \
                   beforeEncoderStages:MTLStageAccelerationStructure \
                     visibilityOptions:_v]; \
        if (ce4_bar_accel && profile_cpu) atomic_fetch_add(&bar_sent, 1); \
        ce4_bar_accel = 0; ce4_vis_accel = 0; \
        if (_w & MTLStageDispatch) { ce4_stages_dirty &= ~MTLStageDispatch; compute_dirty = 0; } \
        if (_w & MTLStageBlit) { ce4_stages_dirty &= ~MTLStageBlit; M4_BLIT_RESET(); } \
        if (_w & MTLStageAccelerationStructure) { acc_n = 0; acc_has_blas = 0; acc_has_tlas = 0; } \
    } \
} while (0)
#define M4_BLIT_BARRIER() do { \
    [ce4 barrierAfterEncoderStages:MTLStageBlit beforeEncoderStages:MTLStageBlit \
                 visibilityOptions:MTL4VisibilityOptionDevice]; \
    M4_BLIT_RESET(); \
} while (0)
#define M4_GT_OWN(tag) do { \
    if (gt_split && ce4 && gt_cur && gt_cur->calls > 0 && gt_cur->last_pipe != (tag)) { M4_END_CE4(); } \
} while (0)
#define M4_GT_OWNED(tag) do { \
    if (gt_cur && ce4) { \
        if (gt_cur->calls++ == 0) { gt_cur->pipe = (tag); gt_cur->pipes = 1; } \
        else if (gt_cur->last_pipe != (tag)) gt_cur->pipes++; \
        gt_cur->last_pipe = (tag); \
    } \
} while (0)
#define M4_MESH_DIRTY_WAR(with_obj) do { \
    if (mesh_war && mtl4_mesh_war_gpu) { \
        uint64_t _wa = mtl4_mesh_war_gpu + ((mtl4_mesh_war_tog++ & 1u) ? 16ull : 0ull); \
        if (!at_r_bound[2]) { [r4 setArgumentTable:at_r2 atStages:MTLRenderStageMesh]; at_r_bound[2] = 1; } \
        [at_r2 setAddress:_wa atIndex:30]; \
        if (with_obj) { \
            if (!at_r_bound[3]) { [r4 setArgumentTable:at_r3 atStages:MTLRenderStageObject]; at_r_bound[3] = 1; } \
            [at_r3 setAddress:_wa atIndex:30]; \
        } \
    } \
} while (0)
#define M4_FLUSH_MID_CB(wait_cpu) do { \
    M4_END_CE4(); \
    M4_END_R4(); \
    os_unfair_lock_lock(&residency_lock); \
    drain_pending_residency(); \
    if (residency_dirty) { pace_residency(residency); if (keep_ms() || detach_on()) keep_resident(); residency_dirty = 0; } \
    os_unfair_lock_unlock(&residency_lock); \
    [cb4 endCommandBuffer]; \
    cb_open = 0; \
    int _mid_slot = slot; \
    dispatch_semaphore_t _mid_sem = mtl4_sem[_mid_slot]; \
    NSMutableArray *_mid_ret = cb_retain; cb_retain = nil; \
    NSMutableArray *_mid_unres = unres_list; unres_list = nil; \
    NSMutableArray<void (^)(int)> *_mid_post = cb_post_done; cb_post_done = nil; \
    id _mid_gth = gt4_heap; gt4_heap = nil; \
    NativeSample *_mid_capture = capture; capture = NULL; \
    int _mid_gtn = gt_n; gt_n = 0; gt_cur = NULL; \
    struct gt_rec *_mid_gtr = NULL; \
    if (_mid_gth && _mid_gtn > 0) { \
        _mid_gtr = malloc((size_t)_mid_gtn * sizeof(struct gt_rec)); \
        if (_mid_gtr) memcpy(_mid_gtr, gt_rec, (size_t)_mid_gtn * sizeof(struct gt_rec)); \
    } \
    uint32_t _mid_qgen = atomic_load_explicit(&mtl4_queue_gen, memory_order_relaxed); \
    MTL4CommitOptions *_mopts = [MTL4CommitOptions new]; \
    u64 _mid_commit_ns = now_ns(); \
    [_mopts addFeedbackHandler:^(id<MTL4CommitFeedback> fb) { \
        atomic_fetch_sub(&cb_inflight, 1); \
        mtl4_slow_note("mid", _mid_commit_ns, 0, 0, fb.GPUStartTime, fb.GPUEndTime); \
        atomic_store(&cb_last_done_ns, now_ns()); \
        int _fb_ok = (fb.error == nil); \
        if (fb.error) { \
            if (error_word) atomic_fetch_add(error_word, 1); \
            mtl4_note_fault_gen("mid_cb", 0, _mid_qgen, fb.error); \
        } else if (gpu_word && fb.GPUEndTime > fb.GPUStartTime && (fb.GPUEndTime - fb.GPUStartTime) < 60.0) { \
            atomic_fetch_add(gpu_word, (u64)((fb.GPUEndTime - fb.GPUStartTime) * 1e9)); \
        } \
        if (_mid_gth) mtl4_gt_account_and_release(_mid_gth, _mid_gtr, _mid_gtr ? _mid_gtn : 0); \
        free(_mid_gtr); \
        if (_mid_post) { for (void (^blk)(int) in _mid_post) blk(_fb_ok); } \
        if (_mid_unres) { for (id<MTLAllocation> _al in _mid_unres) unresident(_al); } \
        (void)_mid_ret; \
        dispatch_semaphore_signal(_mid_sem); \
        if (_mid_capture) native_sample_done(_mid_capture, _fb_ok, fb.GPUEndTime - fb.GPUStartTime); \
    }]; \
    atomic_fetch_add(&cb_inflight, 1); \
    atomic_store(&cb_last_commit_ns, now_ns()); \
    [q4 commit:&cb4 count:1 options:_mopts]; \
    mid_committed = 1; \
    mtl4_last_on_m3 = 0; \
    if (wait_cpu) { \
        u64 _wv = ++mtl4_xval; \
        [q4 signalEvent:mtl4_xev value:_wv]; \
        [mtl4_xev waitUntilSignaledValue:_wv timeoutMS:(u64)mtl4_wait_secs() * 1000ull]; \
    } \
    slot = (int)(mtl4_ring_idx++ & (MTL4_CMD_RING - 1)); \
    if (!mtl4_wait_sem(mtl4_sem[slot], "mid_cb")) { ok = 0; break; } \
    alloc = (id<MTL4CommandAllocator>)mtl4_alloc[slot]; \
    cb4 = (id<MTL4CommandBuffer>)mtl4_cb[slot]; \
    [alloc reset]; \
    [cb4 beginCommandBufferWithAllocator:alloc]; \
    cb_open = 1; \
    if (!mtl4_tlab_buf[slot] || mtl4_tlab_cap[slot] < want_tlab) { \
        if (mtl4_tlab_buf[slot]) unresident(mtl4_tlab_buf[slot]); \
        id<MTLBuffer> _tb = [device newBufferWithLength:want_tlab \
                                                options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked]; \
        if (_tb) { \
            make_resident(_tb); \
            mtl4_tlab_buf[slot] = _tb; mtl4_tlab_ptr[slot] = (uint8_t *)_tb.contents; \
            mtl4_tlab_gpu[slot] = _tb.gpuAddress; mtl4_tlab_cap[slot] = _tb.length; \
        } \
    } \
    tlab_ptr = mtl4_tlab_ptr[slot]; tlab_gpu = mtl4_tlab_gpu[slot]; tlab_cap = mtl4_tlab_cap[slot]; tlab_used = 0; \
    memset(&roots,0,sizeof(roots)); \
    gt4_heap = mtl4_gt_acquire(a->words - at); \
    if (sampling && !gt4_heap) capture = native_sample_acquire(&sample_plan, ++sample_part); \
    blas_cb_count = 0; \
} while (0)

        // Main stream decode loop.
        while (at < a->words) {
            u64 header = w[at];
            u64 kind = header & 0xffff, len = (header >> 16) & 0xffff;
            if (!len || len > a->words - at) { ok = 0; break; }
            const u64 *o = w + at + 1;
            if (kind != K_RT_DECODE && kind != K_RT_POSITIONS) rt_run.buffer = 0;
            if (kind != K_PASS && kind != K_END_PASS) {
                if (adj && kind == K_BARRIER && profile_cpu) atomic_fetch_add(&bp_bar, 1);
                adj = 0;
            }
            if (r4 && (kind == K_DRAW || kind == K_DRAW_INDEXED || kind == K_DRAW_MESH || kind == K_DRAW_GEOMETRY)) {
                if (compact) {
                    if (kind == K_DRAW_GEOMETRY) ++batch.geometry;
                    else ++batch.direct;
                    if (native_empty_draw(kind, len, o)) {
                        ++batch.empty;
                        at += len;
                        continue;
                    }
                }
                if (gt_cur) gt_cur->calls++;
            }

            switch (kind) {
            case K_DISPATCH: {
                if (len != 12) { ok = 0; break; }
                if (cur_trail) { cur_trail->dispatches++; mtl4_trail_add_pipe(cur_trail, o[0]); }
                if (profile_cpu) atomic_fetch_add(&disp_n, 1);
                FP_COUNT(o[0]);
                M4_GT_OWN(o[0]);
                M4_PREP_DISPATCH();
                if (!ok) break;
                if (capture) native_sample_handle(capture, o[0]);
                if (compute_dirty) {
                    int need_bar = (serial_compute == 1)
                        || ((serial_compute == 2 || serial_compute == 3) && cur_cpipe && cur_cpipe != o[0]);
                    if (need_bar) {
                        [ce4 barrierAfterEncoderStages:MTLStageDispatch
                                   beforeEncoderStages:MTLStageDispatch
                                     visibilityOptions:MTL4VisibilityOptionDevice];
                        if (profile_cpu && serial_compute != 1) atomic_fetch_add(&bar_auto, 1);
                        compute_dirty = 0;
                    }
                }
                if (gt_cur) {
                    if (gt_cur->calls == 0) {
                        gt_cur->pipe = o[0]; gt_cur->pipes = 1; gt_cur->last_pipe = o[0];
                        gt_cur->gx = (uint32_t)o[5]; gt_cur->gy = (uint32_t)o[6]; gt_cur->gz = (uint32_t)o[7];
                        gt_cur->tx = (uint32_t)o[8]; gt_cur->ty = (uint32_t)o[9]; gt_cur->tz = (uint32_t)o[10];
                    } else if (gt_cur->last_pipe != o[0]) {
                        gt_cur->pipes++; gt_cur->last_pipe = o[0];
                    }
                    gt_cur->calls++;
                }
                if (cur_cpipe != o[0]) {
                    [ce4 setComputePipelineState:OBJ(o[0])];
                    cur_cpipe = o[0];
                }
                if (o[1] && cur_ch0 != o[1]) {
                    [at_c setAddress:native_heap_address(&heaps[0], o[1], compact ? &batch : NULL) atIndex:0];
                    cur_ch0 = o[1];
                }
                if (o[2] && cur_ch1 != o[2]) {
                    [at_c setAddress:native_heap_address(&heaps[1], o[2], compact ? &batch : NULL) atIndex:1];
                    cur_ch1 = o[2];
                }
                const void *cbytes = (const void *)(uintptr_t)o[3];
                if (!reuse_args || !cur_ctlab || !same_args(compute_args, cbytes, o[4], 1024)) {
                    uint64_t addr = M4_TLAB(cbytes, o[4]);
                    [at_c setAddress:addr atIndex:2];
                    if (reuse_args && o[4] <= 1024 && addr >= tlab_gpu && addr < tlab_gpu + tlab_cap) {
                        compute_args = (struct bound_args){ tlab_ptr + (addr - tlab_gpu), o[4] };
                        cur_ctlab = 1;
                    } else {
                        cur_ctlab = 0;
                    }
                }
                // Optional shadow-blur fast path (shadow-blur.h).
                int did_shadow = 0;
                if (o[0] && o[1] && o[8] == 8 && o[9] == 8 && o[5] == 32 && o[6] == 32) {
                    int sv = (o[0] == atomic_load(&shadowHandles[0])) ? 0 : ((o[0] == atomic_load(&shadowHandles[1])) ? 1 : -1);
                    if (sv >= 0 && shadowProbe((unsigned)sv) && shadowEligible(o, OBJ(o[1]))) {
                        did_shadow = mtl4_shadow_encode(ce4, at_c, OBJ(o[0]), OBJ(o[1]), (uint32_t)sv,
                                                        tlab_ptr, tlab_gpu, tlab_cap, &tlab_used,
                                                        &cb_retain, &unres_list, &cb_post_done);
                    }
                }
                if (!did_shadow) {
                    [ce4 dispatchThreadgroups:MTLSizeMake((NSUInteger)o[5], (NSUInteger)o[6], (NSUInteger)o[7])
                        threadsPerThreadgroup:MTLSizeMake((NSUInteger)o[8], (NSUInteger)o[9], (NSUInteger)o[10])];
                }
                ce4_stages_dirty |= MTLStageDispatch;
                compute_dirty = 1;
                compute_wrote_since_enc = 1;
                break;
            }
            case K_BARRIER: {
                if (len != 1 && len != 2) { ok = 0; break; }
                u64 bflags = (len == 2) ? o[0] : (0x0fULL | (0x0fULL << 4) | (1ULL << 8));
                MTLStages b_ce = 0, a_ce = 0;
                if (bflags & 1ULL) b_ce |= MTLStageDispatch;
                if (bflags & 2ULL) b_ce |= MTLStageBlit;
                if (bflags & 4ULL) b_ce |= MTLStageAccelerationStructure;
                if (bflags & 16ULL) a_ce |= MTLStageDispatch;
                if (bflags & 32ULL) a_ce |= MTLStageBlit;
                if (bflags & 64ULL) a_ce |= MTLStageAccelerationStructure;
                int vis_dev = (bflags & (1ULL << 8)) ? 1 : 0;
                if (ce4) {
                    if (a_ce & MTLStageDispatch) ind_c_saw_barrier = 1;
                    MTLStages bar_stages = ce4_stages_dirty & b_ce;
                    if (bar_stages && a_ce) {
                        int added = 0;
                        if (a_ce & MTLStageDispatch) {
                            if ((ce4_bar_disp & bar_stages) != bar_stages || (vis_dev && !ce4_vis_disp)) added = 1;
                            ce4_bar_disp |= bar_stages;
                            if (vis_dev) ce4_vis_disp = 1;
                            if (bar_stages & MTLStageDispatch) compute_dirty = 0;
                        }
                        if (a_ce & MTLStageBlit) {
                            if ((ce4_bar_blit & bar_stages) != bar_stages || (vis_dev && !ce4_vis_blit)) added = 1;
                            ce4_bar_blit |= bar_stages;
                            if (vis_dev) ce4_vis_blit = 1;
                        }
                        if (a_ce & MTLStageAccelerationStructure) {
                            if ((ce4_bar_accel & bar_stages) != bar_stages || (vis_dev && !ce4_vis_accel)) added = 1;
                            ce4_bar_accel |= bar_stages;
                            if (vis_dev) ce4_vis_accel = 1;
                        }
                        if (!added && profile_cpu) atomic_fetch_add(&bar_skipped, 1);
                    } else if (profile_cpu) {
                        atomic_fetch_add(&bar_skipped, 1);
                    }
                    if ((bflags & 8ULL) && (bflags & 128ULL)) render_bar_pending = 1;
                } else if (r4) {
                    if (((bflags & 8ULL) && (bflags & 128ULL)) && render_dirty && r_draws > 0) {
                        // Metal 4 TBDR forbids intra-pass fragment barriers; split the render pass.
                        u64 peek = at + len;
                        while (peek < a->words && (w[peek] & 0xffff) == K_BARRIER) {
                            u64 pl = (w[peek] >> 16) & 0xffff;
                            if (!pl || pl > a->words - peek) break;
                            peek += pl;
                        }
                        if (peek >= a->words || (w[peek] & 0xffff) == K_END_PASS || (w[peek] & 0xffff) == K_PASS) {
                            M4_END_R4();
                            render_bar_pending = 1;
                        } else if (cur_begin) {
                            const u64 *saved_begin = cur_begin;
                            u64 saved_pw = pass_w, saved_ph = pass_h;
                            u64 saved_rp = cur_rpipe, saved_rds = cur_rdstate;
                            int saved_hr = cur_has_raster, saved_hb = cur_has_blend, saved_hs = cur_has_sref;
                            u64 saved_ras[7], saved_bl[2], saved_sr[2];
                            memcpy(saved_ras, cur_raster, sizeof(saved_ras));
                            memcpy(saved_bl, cur_blend, sizeof(saved_bl));
                            memcpy(saved_sr, cur_sref, sizeof(saved_sr));
                            MTLViewport saved_vps[16];
                            u64 saved_vpn = cur_vp_n;
                            if (saved_vpn) memcpy(saved_vps, cur_vps, (size_t)saved_vpn * sizeof(MTLViewport));
                            MTLScissorRect saved_scs[16];
                            u64 saved_scn = cur_sc_n;
                            if (saved_scn) memcpy(saved_scs, cur_scs, (size_t)saved_scn * sizeof(MTLScissorRect));
                            int saved_bound[4];
                            memcpy(saved_bound, at_r_bound, sizeof(saved_bound));

                            // Close current sub-pass and reopen with MTLLoadActionLoad.
                            [r4 updateFence:mtl4_fence afterEncoderStages:M4_ALL_RENDER];
                            [r4 endEncoding];
                            M4_SAMPLE_END();
                            r4 = nil;
                            mtl4_rfence_armed = 0;
                            if (gt4_heap && gt_cur) {
                                [cb4 writeTimestampIntoHeap:(id<MTL4CounterHeap>)gt4_heap atIndex:(NSUInteger)(2 * gt_n + 1)];
                                gt_n++; gt_cur = NULL;
                            }
                            BOOL more_splits = mtl4_pass_has_inpass_split(w, peek, a->words) ? YES : NO;
                            MTL4RenderPassDescriptor *reopen = mtl4_make_render_pass_desc(saved_begin, YES, more_splits);
                            if (gt4_heap && gt_n < GT_MAX) {
                                [cb4 writeTimestampIntoHeap:(id<MTL4CounterHeap>)gt4_heap atIndex:(NSUInteger)(2 * gt_n)];
                                gt_cur = &gt_rec[gt_n]; memset(gt_cur, 0, sizeof(*gt_cur)); M4_GT_PRE();
                                gt_cur->kind = 1; gt_cur->w = (uint32_t)saved_pw; gt_cur->h = (uint32_t)saved_ph;
                            }
                            M4_SAMPLE_BEGIN(1u << NSM_RENDER);
                            r4 = [cb4 renderCommandEncoderWithDescriptor:reopen];
                            if (!r4) { ok = 0; break; }
                            [r4 waitForFence:mtl4_fence beforeEncoderStages:M4_ALL_RENDER];
                            if (alias_vis) {
                                [r4 barrierAfterQueueStages:M4_ALL_RENDER beforeStages:M4_ALL_RENDER
                                          visibilityOptions:MTL4VisibilityOptionDevice | alias_vis];
                            }
                            pass_waited_all_render = 1;
                            [r4 setArgumentTable:at_r0 atStages:MTLRenderStageVertex];
                            [r4 setArgumentTable:at_r1 atStages:MTLRenderStageFragment];
                            at_r_bound[0] = 1; at_r_bound[1] = 1;
                            if (saved_bound[2]) { [r4 setArgumentTable:at_r2 atStages:MTLRenderStageMesh]; at_r_bound[2] = 1; }
                            if (saved_bound[3]) { [r4 setArgumentTable:at_r3 atStages:MTLRenderStageObject]; at_r_bound[3] = 1; }
                            if (saved_rp) { [r4 setRenderPipelineState:OBJ(saved_rp)]; cur_rpipe = saved_rp; }
                            if (saved_rds != ~0ull) {
                                [r4 setDepthStencilState:saved_rds ? OBJ(saved_rds) : default_depth];
                                cur_rdstate = saved_rds;
                            }
                            if (saved_hr) {
                                [r4 setCullMode:(MTLCullMode)saved_ras[0]];
                                [r4 setFrontFacingWinding:(MTLWinding)saved_ras[1]];
                                [r4 setTriangleFillMode:(MTLTriangleFillMode)saved_ras[2]];
                                [r4 setDepthBias:as_float(saved_ras[3]) slopeScale:as_float(saved_ras[4]) clamp:as_float(saved_ras[5])];
                                [r4 setDepthClipMode:(MTLDepthClipMode)saved_ras[6]];
                            }
                            if (saved_vpn) [r4 setViewports:saved_vps count:(NSUInteger)saved_vpn];
                            if (saved_scn) [r4 setScissorRects:saved_scs count:(NSUInteger)saved_scn];
                            if (saved_hb) {
                                [r4 setBlendColorRed:as_float(saved_bl[0]) green:as_float(saved_bl[0] >> 32)
                                                blue:as_float(saved_bl[1]) alpha:as_float(saved_bl[1] >> 32)];
                            }
                            if (saved_hs) {
                                [r4 setStencilFrontReferenceValue:(uint32_t)saved_sr[0] backReferenceValue:(uint32_t)saved_sr[1]];
                            }
                            render_dirty = 0;
                            r_draws = 0;
                        }
                    } else if (((bflags & 8ULL) && (bflags & 128ULL)) && !pass_waited_all_render && mtl4_rfence_armed) {
                        [r4 waitForFence:mtl4_rfence beforeEncoderStages:M4_ALL_RENDER];
                        pass_waited_all_render = 1;
                    }
                } else {
                    if ((bflags & 8ULL) && (bflags & 128ULL)) render_bar_pending = 1;
                }
                break;
            }
            case K_COPY: {
                if (profile_cpu) atomic_fetch_add(&cmd_copy, 1);
                if (len != 6) { ok = 0; break; }
                FP_COUNT(o[2] | 1);
                gt_pre[0]++; gt_pre_bytes += o[4];
                if (!o[4]) break;
                __unsafe_unretained id<MTLBuffer> sb = OBJ(o[0]), db = OBJ(o[2]);
                M4_PREP_BLIT();
                if (!ok) break;
                u64 slo = sb.gpuAddress + o[1], shi = slo + o[4];
                u64 dlo = db.gpuAddress + o[3], dhi = dlo + o[4];
                if (!blit_coal || blit_untracked
                    || m4_buf_has_hazard(&m4_buf_st, slo, shi, 0)
                    || m4_buf_has_hazard(&m4_buf_st, dlo, dhi, 1)) {
                    if (ce4_stages_dirty & MTLStageBlit) M4_BLIT_BARRIER();
                }
                [ce4 copyFromBuffer:sb sourceOffset:(NSUInteger)o[1]
                           toBuffer:db destinationOffset:(NSUInteger)o[3] size:(NSUInteger)o[4]];
                if (blit_coal) {
                    if (!m4_buf_record(&m4_buf_st, slo, shi, 0) || !m4_buf_record(&m4_buf_st, dlo, dhi, 1))
                        blit_untracked = 1;
                }
                ce4_stages_dirty |= MTLStageBlit;
                break;
            }
            case K_FILL: {
                if (profile_cpu) atomic_fetch_add(&cmd_fill, 1);
                if (len != 5) { ok = 0; break; }
                FillRun run = compact ? native_fill_run(w+at, a->words-at, &batch.fill)
                                      : (FillRun){o[1], o[2], 0};
                at += run.extra_words;
                FP_COUNT(o[0] | 2);
                gt_pre[1]++; gt_pre_bytes += run.bytes;
                if (!run.bytes) break;
                __unsafe_unretained id<MTLBuffer> fb = OBJ(o[0]);
                M4_PREP_BLIT();
                if (!ok) break;
                u64 dlo = fb.gpuAddress + run.offset, dhi = dlo + run.bytes;
                if (!blit_coal || blit_untracked || m4_buf_has_hazard(&m4_buf_st, dlo, dhi, 1)) {
                    if (ce4_stages_dirty & MTLStageBlit) M4_BLIT_BARRIER();
                }
                [ce4 fillBuffer:fb range:NSMakeRange((NSUInteger)run.offset, (NSUInteger)run.bytes) value:(uint8_t)o[3]];
                if (blit_coal) {
                    if (!m4_buf_record(&m4_buf_st, dlo, dhi, 1)) blit_untracked = 1;
                }
                ce4_stages_dirty |= MTLStageBlit;
                break;
            }
            case K_UPLOAD: {
                if (profile_cpu) atomic_fetch_add(&cmd_upload, 1);
                if (len != 14) { ok = 0; break; }
                FP_COUNT(o[4] | 3);
                gt_pre[2]++;
                __unsafe_unretained id<MTLBuffer> ub = OBJ(o[0]);
                __unsafe_unretained id<MTLTexture> ut = OBJ(o[4]);
                M4_PREP_BLIT();
                if (!ok) break;
                u64 ubytes = o[3] ? o[3] * (o[12] ? o[12] : 1) : (o[2] * (o[11] ? o[11] : 1));
                u64 slo = ub.gpuAddress + o[1], shi = slo + (ubytes ? ubytes : (ub.length - o[1]));
                uintptr_t tb = 0; uint16_t tl = 0, ts = 0;
                int can_track = blit_coal && !blit_untracked && m4_tex_canon(ut, o[5], o[6], &tb, &tl, &ts);
                if (!can_track
                    || m4_buf_has_hazard(&m4_buf_st, slo, shi, 0)
                    || m4_tex_has_hazard(&m4_tex_st, blit_coal, tb, tl, ts, o[7], o[8], o[9], o[10], o[11], o[12], 1)) {
                    if (ce4_stages_dirty & MTLStageBlit) M4_BLIT_BARRIER();
                }
                [ce4 copyFromBuffer:ub sourceOffset:(NSUInteger)o[1]
                  sourceBytesPerRow:(NSUInteger)o[2] sourceBytesPerImage:(NSUInteger)o[3]
                         sourceSize:MTLSizeMake((NSUInteger)o[10], (NSUInteger)o[11], (NSUInteger)o[12])
                          toTexture:ut destinationSlice:(NSUInteger)o[6] destinationLevel:(NSUInteger)o[5]
                  destinationOrigin:MTLOriginMake((NSUInteger)o[7], (NSUInteger)o[8], (NSUInteger)o[9])
                            options:depth_plane_option(ut)];
                if (can_track) {
                    if (!m4_buf_record(&m4_buf_st, slo, shi, 0)
                        || !m4_tex_record(&m4_tex_st, blit_coal, tb, tl, ts, o[7], o[8], o[9], o[10], o[11], o[12], 1))
                        blit_untracked = 1;
                } else if (blit_coal) {
                    blit_untracked = 1;
                }
                ce4_stages_dirty |= MTLStageBlit;
                break;
            }
            case K_DOWNLOAD: {
                if (profile_cpu) atomic_fetch_add(&cmd_download, 1);
                if (len != 14) { ok = 0; break; }
                FP_COUNT(o[0] | 5);
                gt_pre[2]++;
                __unsafe_unretained id<MTLTexture> dt = OBJ(o[0]);
                __unsafe_unretained id<MTLBuffer> db = OBJ(o[9]);
                M4_PREP_BLIT();
                if (!ok) break;
                u64 dbytes = o[12] ? o[12] * (o[8] ? o[8] : 1) : (o[11] * (o[7] ? o[7] : 1));
                u64 dlo = db.gpuAddress + o[10], dhi = dlo + (dbytes ? dbytes : (db.length - o[10]));
                uintptr_t tb = 0; uint16_t tl = 0, ts = 0;
                int can_track = blit_coal && !blit_untracked && m4_tex_canon(dt, o[1], o[2], &tb, &tl, &ts);
                if (!can_track
                    || m4_tex_has_hazard(&m4_tex_st, blit_coal, tb, tl, ts, o[3], o[4], o[5], o[6], o[7], o[8], 0)
                    || m4_buf_has_hazard(&m4_buf_st, dlo, dhi, 1)) {
                    if (ce4_stages_dirty & MTLStageBlit) M4_BLIT_BARRIER();
                }
                [ce4 copyFromTexture:dt sourceSlice:(NSUInteger)o[2] sourceLevel:(NSUInteger)o[1]
                        sourceOrigin:MTLOriginMake((NSUInteger)o[3], (NSUInteger)o[4], (NSUInteger)o[5])
                          sourceSize:MTLSizeMake((NSUInteger)o[6], (NSUInteger)o[7], (NSUInteger)o[8])
                            toBuffer:db destinationOffset:(NSUInteger)o[10]
              destinationBytesPerRow:(NSUInteger)o[11] destinationBytesPerImage:(NSUInteger)o[12]
                             options:depth_plane_option(dt)];
                if (can_track) {
                    if (!m4_tex_record(&m4_tex_st, blit_coal, tb, tl, ts, o[3], o[4], o[5], o[6], o[7], o[8], 0)
                        || !m4_buf_record(&m4_buf_st, dlo, dhi, 1))
                        blit_untracked = 1;
                } else if (blit_coal) {
                    blit_untracked = 1;
                }
                ce4_stages_dirty |= MTLStageBlit;
                break;
            }
            case K_COPY_TEXTURE: {
                if (profile_cpu) atomic_fetch_add(&cmd_copytex, 1);
                if (len != 16) { ok = 0; break; }
                FP_COUNT(o[9] | 4);
                gt_pre[2]++;
                __unsafe_unretained id<MTLTexture> st = OBJ(o[0]), dt = OBJ(o[9]);
                M4_PREP_BLIT();
                if (!ok) break;
                uintptr_t sb = 0, db = 0; uint16_t sl = 0, ss = 0, dl = 0, ds = 0;
                int can_track = blit_coal && !blit_untracked
                    && m4_tex_canon(st, o[2], o[1], &sb, &sl, &ss)
                    && m4_tex_canon(dt, o[11], o[10], &db, &dl, &ds);
                if (!can_track
                    || m4_tex_has_hazard(&m4_tex_st, blit_coal, sb, sl, ss, o[3], o[4], o[5], o[6], o[7], o[8], 0)
                    || m4_tex_has_hazard(&m4_tex_st, blit_coal, db, dl, ds, o[12], o[13], o[14], o[6], o[7], o[8], 1)) {
                    if (ce4_stages_dirty & MTLStageBlit) M4_BLIT_BARRIER();
                }
                [ce4 copyFromTexture:st sourceSlice:(NSUInteger)o[1] sourceLevel:(NSUInteger)o[2]
                        sourceOrigin:MTLOriginMake((NSUInteger)o[3], (NSUInteger)o[4], (NSUInteger)o[5])
                          sourceSize:MTLSizeMake((NSUInteger)o[6], (NSUInteger)o[7], (NSUInteger)o[8])
                           toTexture:dt destinationSlice:(NSUInteger)o[10] destinationLevel:(NSUInteger)o[11]
                   destinationOrigin:MTLOriginMake((NSUInteger)o[12], (NSUInteger)o[13], (NSUInteger)o[14])];
                if (can_track) {
                    if (!m4_tex_record(&m4_tex_st, blit_coal, sb, sl, ss, o[3], o[4], o[5], o[6], o[7], o[8], 0)
                        || !m4_tex_record(&m4_tex_st, blit_coal, db, dl, ds, o[12], o[13], o[14], o[6], o[7], o[8], 1))
                        blit_untracked = 1;
                } else if (blit_coal) {
                    blit_untracked = 1;
                }
                ce4_stages_dirty |= MTLStageBlit;
                break;
            }
            case K_INDIRECT: {
                if (len != 17) { ok = 0; break; }
                if (compact && o[0] != 2) ++batch.indirect;
                if (o[0] != 2 && fg_pass_desc) {
                    fg_draw_writes |= fg_pipe_writes | (fg_pipe_rev_z >= 0 ? FG_DEPTH_WRITE : 0u);
                    if (fg_pipe_rev_z >= 0) fg_draw_rev_z = fg_pipe_rev_z;
                }
                FP_COUNT(o[0] == 2 ? o[8] : fp_rp);
                u64 k = indirect_seen++, records = o[4];
                if (!records) break;
                u64 off = ~0ull;
                if (o[0] == 2) {
                    M4_GT_OWN(o[8]);
                    M4_PREP_DISPATCH();
                    if (!ok) break;
                    int direct = direct_dispatch(o, direct_ind_c);
                    u64 ind_addr = 0;
                    if (direct) {
                        __unsafe_unretained id<MTLBuffer> ind_buf = OBJ(o[1]);
                        ind_addr = ind_buf ? (ind_buf.gpuAddress + o[2]) : o[1];
                        enum indirect_fence reason = indirect_fence_for(direct_ind_c, ind_c_saw_barrier,
                            cur_cpipe && cur_cpipe != o[8], previous_indirect_buffer, ind_addr);
                        if (compute_wrote_since_enc && reason != IND_NONE) {
                            M4_END_CE4();
                            M4_PREP_DISPATCH();
                            if (!ok) break;
                            if (profile_cpu) {
                                atomic_fetch_add(&ind_direct_splits, 1);
                                if (reason == IND_SWITCH) atomic_fetch_add(&ind_switch_splits, 1);
                            }
                        }
                        off = 0;
                    } else if (clamped_at && clamped_at[k]) {
                        off = clamped_at[k];
                    } else if (scratch && clamped_at) {
                        const NativeComputePlan plan = native_compute_plan(w, at, a->words, clamped_at,
                            k, indirect, direct_ind_c, plan_compute);
                        const u64 n_jobs = plan.jobs;
                        if (n_jobs > 0) {
                            const int packed = pack_pipe && plan.consecutive && native_pack_size(n_jobs);
                            // All records must pass native_compute_plan, including alignment
                            // and absence of dynamic counts. Preserve generic and diagnostic fallbacks.
                            // A single eligible job needs only the existing 16-byte CPU
                            // descriptor. Do not change any collective budget operation.
                            const int solo = native_solo_dense(plan, solo_dense && !dup_metrics &&
                                !capture && scratch_bytes <= UINT32_MAX);
                            // Mixed and long spans already validate the same single-record
                            // invariant. Only their descriptors change from 48 to 16 bytes.
                            // All mixed barriers and indirect consumers below remain intact.
                            const unsigned extra_width = native_extra_compute_width(n_jobs, plan.all_single,
                                plan.consecutive, extra_compute && plan_sync && pack_pipe && !capture &&
                                (plan.consecutive || clamp_mixed));
                            __unsafe_unretained id<MTLComputePipelineState> dense =
                                (extra_width || solo || (pack_pipe && plan.consecutive && n_jobs >= 9 && n_jobs <= 32))
                                ? mtl4_dense_compute_pipeline() : nil;
                            const NativeGridRun run = native_grid_run(n_jobs, plan.fixed_limit,
                                plan.common_limit, plan.limit, plan.all_single, grid_xyz, layout.descriptors,
                                scratch_used, dense && !packed && plan_sync && !capture && !rt_trace, pointer_mode);
                            __unsafe_unretained id<MTLComputePipelineState> pointer_pipe =
                                run.variant ? mtl4_dense_compute_variant(run.variant) : nil;
                            if (pointer_pipe) dense = pointer_pipe;
                            const u64 jobs_off = native_scratch_jobs(&layout, &scratch_used, pointer_pipe ? run.reservation :
                                n_jobs * (packed || dense ? sizeof(NativeSingleJob) : sizeof(struct clamp_job)));
                            // Compute this AFTER reserving descriptors: in interleaved
                            // scratch they precede the output, unlike a split layout.
                            const u64 output_base = pointer_pipe ? scratch_used : 0;
                            uint8_t *jobs = mtl4_scratch_cpu(&scratch_view, scratch) + jobs_off;
                            if (pointer_pipe && run.variant == 2) {
                                *(uint64_t *)jobs = run.header;
                                jobs += sizeof(run.header);
                            }
                            u64 ji = 0;
                            // A compact pipeline plus all_single proves that each saved
                            // offset has exactly one consumer record (r == 0). The
                            // generic multi-record consumer keeps its 20-byte stride.
                            const unsigned grid_stride = grid_xyz && plan.all_single && (packed || dense)
                                ? sizeof(MTLDispatchThreadgroupsIndirectArguments) : 20u;
                            for (u64 si = at, sk = k; si < plan.end && ji < n_jobs;) {
                                const u64 *co = w + si + 1;
                                if (!plan.consecutive && (w[si] & 0xffff) == K_DISPATCH) {
                                    si += 12;
                                    continue;
                                }
                                si += 17;
                                u64 job = sk++;
                                if (!plan.consecutive && (clamped_at[job] || !co[4] || !co[1] || direct_dispatch(co, direct_ind_c)))
                                    continue;
                                NativeClampAddresses addr = native_clamp_addresses(&clamp_cache, co,
                                    compact ? &batch : NULL, native_resolve_gpu);
                                if (pointer_pipe) {
                                    ((uint64_t *)jobs)[ji++] = addr.input;
                                } else if (packed || dense) {
                                    ((NativeSingleJob *)jobs)[ji++] = native_single_job(addr.input, (uint32_t)scratch_used, co);
                                } else {
                                    ((struct clamp_job *)jobs)[ji++] = (struct clamp_job){
                                        .in_gpu = addr.input, .count_gpu = addr.count,
                                        .out_off = (uint32_t)scratch_used, .kind = 2,
                                        .stride = (uint32_t)co[3], .records = (uint32_t)co[4],
                                        .counted = co[5] != 0, .widest = (uint32_t)co[7],
                                    };
                                }
                                clamped_at[job] = scratch_used;
                                scratch_used += native_scratch_output(&layout, co[4], grid_stride);
                            }
                            if (compute_dirty) {
                                [ce4 barrierAfterEncoderStages:MTLStageDispatch
                                           beforeEncoderStages:MTLStageDispatch
                                             visibilityOptions:MTL4VisibilityOptionDevice | alias_vis];
                                compute_dirty = 0;
                            }
                            // If compilation failed use the full descriptor and group count.
                            // Only large, prevalidated independent records already using the
                            // pointer ABI. Never combine command spans or change barriers.
                            __unsafe_unretained id<MTLComputePipelineState> team =
                                team_enabled && pointer_pipe && !packed && extra_width == 64 &&
                                ji == n_jobs && ji > 32 ? mtl4_team_pipeline(run.variant) : nil;
                            const int trim = trim_single && pointer_pipe && extra_width == 64 && !packed;
                            const unsigned lanes = dense && extra_width && !trim ? extra_width : 1;
                            if (trim) {
                                if (compact && !pack_totals.trimmed_jobs)
                                    fprintf(stderr, "winmac_metal: compute trim active groups=%llu\n", (unsigned long long)ji);
                                pack_totals.trimmed_jobs += ji;
                            }
                            if (team) {
                                if (compact && !pack_totals.team_jobs)
                                    fprintf(stderr, "winmac_metal: compute team active jobs=%llu width=32 variant=%u\n",
                                            (unsigned long long)ji, run.variant);
                                pack_totals.team_jobs += ji;
                                pack_totals.team_groups += (ji + 31) / 32;
                                did_pack = 1;
                                mtl4_dispatch_clamp_at(ce4, at_c, output_base, scratch, &scratch_view, jobs_off,
                                    ji, team, 32);
                            } else {
                                mtl4_dispatch_clamp_at(ce4, at_c, output_base, scratch, &scratch_view, jobs_off, ji * lanes,
                                    packed ? pack_pipe : dense, dense ? lanes : 32);
                            }
                            if (pointer_pipe) {
                                ++pack_totals.pointer_batches;
                                pack_totals.pointer_jobs += ji;
                                pack_totals.pointer_bytes_saved += ji * sizeof(NativeSingleJob) - run.bytes;
                                if (run.variant >= 2) {
                                    if (compact && !pack_totals.run_jobs)
                                        fprintf(stderr, "winmac_metal: compute runs active cap=%u stride=%u variant=%u\n",
                                                plan.limit, run.variant == 3 ? 12u : (unsigned)(run.header >> 32), run.variant);
                                    pack_totals.run_jobs += ji;
                                }
                                if (plan.limit == (1u << 20)) pack_totals.wide_jobs += ji;
                                if (!layout.descriptors) pack_totals.interleaved_jobs += ji;
                            } else if (rt_pack) {
                                pack_totals.skipped[run.reason] += ji;
                            }
                            if (packed) {
                                ++pack_totals.compute_batches;
                                pack_totals.compute_jobs += ji;
                                did_pack = 1;
                            }
                            // The gather starts on K_INDIRECT. With all_single set,
                            // only a direct dispatch in the span can clear consecutive.
                            // Keep split encoders around queue recovery and diagnostics.
                            const int join_mixed = plan_sync && clamp_mixed && ji == n_jobs && plan.all_single &&
                                !plan.consecutive && !mtl4_need_queue_bar &&
                                !mtl4_alias_due && !mtl4_alias_due_render &&
                                !atomic_load(&mtl4_post_fault_bar);
                            if (profile_cpu) atomic_fetch_add(&ind_clamp_batches, 1);
                            if (rt_stats) {
                                ++rt_stats->batches;
                                rt_stats->jobs += ji;
                                rt_stats->restarts_saved += plan.consecutive || join_mixed;
                                rt_stats->mixed_joins += join_mixed;
                                if (plan.consecutive) rt_stats->fast_jobs += ji;
                                if (dense && solo) {
                                    rt_stats->solo_jobs += ji;
                                    if (!plan.consecutive) rt_stats->solo_mixed += ji;
                                }
                            }
                            if (clamp_barrier || plan.consecutive) {
                                // The dispatches fetch their arguments as part of their own stage: a barrier puts the
                                // clamp before them, and the encoder goes on.
                                [ce4 barrierAfterEncoderStages:MTLStageDispatch
                                           beforeEncoderStages:MTLStageDispatch
                                             visibilityOptions:MTL4VisibilityOptionDevice | (plan.consecutive ? alias_vis : 0)];
                                M4_RESET_C();
                            } else if (join_mixed) {
                                // The open encoder has waited on its incoming fences and
                                // consumed the queue's alias debts. Replace a same-queue
                                // close + reopen by a full barrier for this encoder. Keep
                                // all three domains and ResourceAlias, not just Dispatch.
                                // Any deferred fences remain conservative. Invalidate the
                                // same argument cache as an encoder restart.
                                [ce4 barrierAfterEncoderStages:M4_CE_ALL3 beforeEncoderStages:M4_CE_ALL3
                                             visibilityOptions:MTL4VisibilityOptionDevice | alias_vis];
                                M4_RESET_C();
                            } else {
                                // End and restart compute encoder so the indirect command processor
                                // sees clamped arguments written to `scratch`.
                                M4_END_CE4();
                                M4_PREP_DISPATCH();
                                if (!ok) break;
                            }
                        }
                        off = clamped_at[k] ? clamped_at[k] : ~0ull;
                    }
                    if (off == ~0ull) break;
                    if (profile_cpu) atomic_fetch_add(direct ? &ind_direct : &ind_clamped, 1);
                    if (rt_split > 0 && ++rt_ind_count > rt_split) {
                        M4_END_CE4();
                        M4_PREP_DISPATCH();
                        if (!ok) break;
                        rt_ind_count = 1;
                    }
                    // Only after the final possible encoder restart. A clamp
                    // on its own is not evidence of a material dispatch.
                    if (capture) native_sample_handle(capture, o[8]);
                    if (gt_cur) {
                        if (gt_cur->calls == 0) {
                            gt_cur->pipe = o[8]; gt_cur->pipes = 1; gt_cur->last_pipe = o[8];
                            gt_cur->tx = (uint32_t)o[13]; gt_cur->ty = (uint32_t)o[14]; gt_cur->tz = (uint32_t)o[15];
                        } else if (gt_cur->last_pipe != o[8]) {
                            gt_cur->pipes++; gt_cur->last_pipe = o[8];
                        }
                        gt_cur->calls += (uint32_t)records;
                    }
                    if (compute_dirty && (serial_compute == 1 || (serial_compute == 2 && cur_cpipe && cur_cpipe != o[8]))) {
                        [ce4 barrierAfterEncoderStages:MTLStageDispatch
                                   beforeEncoderStages:MTLStageDispatch
                                     visibilityOptions:MTL4VisibilityOptionDevice];
                        if (profile_cpu && serial_compute == 2) atomic_fetch_add(&bar_auto, 1);
                        compute_dirty = 0;
                    }
                    if (cur_cpipe != o[8]) {
                        [ce4 setComputePipelineState:OBJ(o[8])];
                        cur_cpipe = o[8];
                    }
                    if (o[9] && cur_ch0 != o[9]) {
                        [at_c setAddress:native_heap_address(&heaps[0], o[9], compact ? &batch : NULL) atIndex:0];
                        cur_ch0 = o[9];
                    }
                    if (o[10] && cur_ch1 != o[10]) {
                        [at_c setAddress:native_heap_address(&heaps[1], o[10], compact ? &batch : NULL) atIndex:1];
                        cur_ch1 = o[10];
                    }
                    const void *ibytes = (const void *)(uintptr_t)o[11];
                    if (!reuse_args || !cur_ctlab || !same_args(compute_args, ibytes, o[12], 1024)) {
                        uint64_t addr = M4_TLAB(ibytes, o[12]);
                        [at_c setAddress:addr atIndex:2];
                        if (reuse_args && o[12] <= 1024 && addr >= tlab_gpu && addr < tlab_gpu + tlab_cap) {
                            compute_args = (struct bound_args){ tlab_ptr + (addr - tlab_gpu), o[12] };
                            cur_ctlab = 1;
                        } else {
                            cur_ctlab = 0;
                        }
                    }
                    MTLSize tg = MTLSizeMake((NSUInteger)o[13], (NSUInteger)o[14], (NSUInteger)o[15]);
                    if (direct) {
                        uint64_t iaddr = ind_addr;
                        if (compact && o[1]) ++batch.direct_addr_reuses;
                        else iaddr = ((id<MTLBuffer>)OBJ(o[1])).gpuAddress + o[2];
                        [ce4 dispatchThreadgroupsWithIndirectBuffer:iaddr threadsPerThreadgroup:tg];
                    } else {
                        uint64_t sgpu = mtl4_scratch_gpu(&scratch_view, scratch);
                        for (u64 r = 0; r < records; r++) {
                            [ce4 dispatchThreadgroupsWithIndirectBuffer:(sgpu + off + 20 * r)
                                                  threadsPerThreadgroup:tg];
                        }
                    }
                    ce4_stages_dirty |= MTLStageDispatch;
                    compute_dirty = 1;
                    previous_indirect_buffer = direct ? ind_addr : 0;
                    compute_wrote_since_enc = 1;
                    break;
                }
                // Render indirect draws (kinds 0, 1, 3, 4, 5).
                if (!r4) { ok = 0; break; }
                off = clamped_at ? clamped_at[k] : 0;
                if (!off || off == ~0ull) break;
                render_dirty = 1;
                r_draws += records;
                uint64_t sgpu = mtl4_scratch_gpu(&scratch_view, scratch);
                if (o[0] == 4 || o[0] == 5) {
                    uint32_t vertices = (uint32_t)o[8], prims = (uint32_t)o[9];
                    if (!vertices || !prims) break;
                    struct draw_info info = {
                        .index_type = (uint16_t)(o[0] == 5 ? o[11] : 0), .topology = 3,
                        .primitives_per_mesh_group = (uint16_t)prims, .object_group_vertices = (uint16_t)vertices,
                        .mesh_group_primitives = (uint16_t)prims, .geometry_instances = (uint16_t)(o[10] ? o[10] : 1),
                        .index_buffer = o[0] == 5 ? o[12] : 0,
                    };
                    if (!at_r_bound[2]) { [r4 setArgumentTable:at_r2 atStages:MTLRenderStageMesh]; at_r_bound[2] = 1; }
                    if (!at_r_bound[3]) { [r4 setArgumentTable:at_r3 atStages:MTLRenderStageObject]; at_r_bound[3] = 1; }
                    if (!reuse_args || !has_info || memcmp(&last_info, &info, sizeof(info))) {
                        uint64_t ia = M4_TLAB(&info, sizeof(info));
                        [at_r3 setAddress:ia atIndex:5];
                        [at_r2 setAddress:ia atIndex:5];
                        last_info = info;
                        has_info = true;
                    }
                    for (u64 r = 0; r < records; r++) {
                        u64 rec = off + 32 * r;
                        [at_r3 setAddress:sgpu + rec atIndex:4];
                        M4_MESH_DIRTY_WAR(1);
                        [r4 drawMeshThreadgroupsWithIndirectBuffer:(sgpu + rec + 20)
                                       threadsPerObjectThreadgroup:MTLSizeMake(vertices, 1, 1)
                                         threadsPerMeshThreadgroup:MTLSizeMake(prims, 1, 1)];
                        ++size_draws;
                    }
                    break;
                }
                // Only the indirect record changes within this indexed command.
                // Never cache the handle, offset or address across commands.
                if (compact && o[0] == 1 && !rect_expanded_next) {
                    __unsafe_unretained id<MTLBuffer> ib = OBJ(o[10]);
                    const int wide = o[9] != 0;
                    const u64 bytes = native_index_bytes(ib ? ib.length : 0, o[11], wide);
                    if (bytes) {
                        const u64 address = ib.gpuAddress + o[11];
                        for (u64 r = 0; r < records; ++r) {
                            [r4 drawIndexedPrimitives:(MTLPrimitiveType)o[8]
                                            indexType:wide ? MTLIndexTypeUInt32 : MTLIndexTypeUInt16
                                          indexBuffer:address
                                    indexBufferLength:(NSUInteger)bytes
                                       indirectBuffer:(sgpu + off + 20 * r)];
                            ++size_draws;
                        }
                    }
                    break; // rect_expanded_next is already zero.
                }
                for (u64 r = 0; r < records; r++) {
                    u64 rec = off + 20 * r;
                    if (o[0] == 0 || (o[0] == 1 && rect_expanded_next)) {
                        [r4 drawPrimitives:(MTLPrimitiveType)o[8] indirectBuffer:(sgpu + rec)];
                        ++size_draws;
                    } else if (o[0] == 1) {
                        __unsafe_unretained id<MTLBuffer> ib = OBJ(o[10]);
                        int is_u32 = o[9] != 0;
                        u64 ib_align = is_u32 ? 3ull : 1ull;
                        u64 ib_len = (ib && o[11] < ib.length) ? ((ib.length - o[11]) & ~ib_align) : 0;
                        if (ib_len) {
                            [r4 drawIndexedPrimitives:(MTLPrimitiveType)o[8]
                                            indexType:is_u32 ? MTLIndexTypeUInt32 : MTLIndexTypeUInt16
                                          indexBuffer:(ib.gpuAddress + o[11])
                                    indexBufferLength:(NSUInteger)ib_len
                                       indirectBuffer:(sgpu + rec)];
                            ++size_draws;
                        }
                    } else {
                        M4_MESH_DIRTY_WAR(0);
                        [r4 drawMeshThreadgroupsWithIndirectBuffer:(sgpu + rec)
                                       threadsPerObjectThreadgroup:MTLSizeMake(1, 1, 1)
                                         threadsPerMeshThreadgroup:MTLSizeMake((NSUInteger)o[8], (NSUInteger)o[9], (NSUInteger)o[10])];
                        ++size_draws;
                    }
                }
                rect_expanded_next = 0;
                break;
            }
            case K_PASS: {
                if (len != 53) { ok = 0; break; }
                if (profile_cpu) {
                    atomic_fetch_add(&bp_passes, 1);
                    if (prev_begin && adj) {
                        atomic_fetch_add(&bp_pairs, 1);
                        if (prev_begin[0] == o[0] && prev_begin[40] == o[40]) atomic_fetch_add(&bp_same, 1);
                    }
                }
                // Optional FG single-plane UI split / projection composite snapshot (before pass writes composite).
                if ((fg_ui_split_enabled || (fg_multiplier > 2 && !fg_project_failed)) && mfx_fg_enabled
                    && (atomic_load_explicit(&fg_snap_valid, memory_order_acquire)
                        || atomic_load_explicit(&fg_pass_ready, memory_order_acquire))) {
                    u64 cph = fg_composite_pipeline(o, w, at + len, a->words);
                    if (cph && objc_getAssociatedObject(OBJ(cph), &fg_composite_tag) && o[0]) {
                        __unsafe_unretained id<MTLTexture> t = OBJ(o[0]);
                        if (t && t.width && t.height) {
                            if (!cb_retain) cb_retain = [NSMutableArray new];
                            id<MTLTexture> cur_c = mfx_ensure_private_tex(
                                &fg_curr_color, &fg_curr_w, &fg_curr_h, &fg_curr_fmt, &fg_curr_usage,
                                t.width, t.height, t.pixelFormat,
                                MTLTextureUsageShaderRead | fg_ui_color_extra_usage, cb_retain);
                            if (cur_c) {
                                M4_PREP_BLIT();
                                if (ok) {
                                    if (ce4_stages_dirty & MTLStageBlit) M4_BLIT_BARRIER();
                                    [ce4 copyFromTexture:t sourceSlice:0 sourceLevel:0
                                            sourceOrigin:MTLOriginMake(0, 0, 0)
                                              sourceSize:MTLSizeMake(t.width, t.height, 1)
                                               toTexture:cur_c destinationSlice:0 destinationLevel:0
                                       destinationOrigin:MTLOriginMake(0, 0, 0)];
                                    ce4_stages_dirty |= MTLStageBlit;
                                    [cb_retain addObject:cur_c];
                                    fg_composite_target = t;
                                }
                            }
                        }
                    }
                }
                M4_END_R4();
                // Pre-overwrite render-pass depth/MV snapshot for opt-in FG pass capture.
                {
                    struct fg_pass_targets *ow_slot = NULL;
                    if (fg_pass_will_overwrite(o, &ow_slot) && ow_slot) {
                        id<MTLComputePipelineState> spso = mfx_fg_snap_pipeline(0);
                        NSUInteger sw = ow_slot->width, sh = ow_slot->height;
                        if (spso && sw >= 64 && sh >= 64) {
                            if (!cb_retain) cb_retain = [NSMutableArray new];
                            id<MTLTexture> snap_d = mfx_ensure_private_tex(
                                &fg_depth_r32f, &fg_depth_w, &fg_depth_h, &fg_depth_fmt, &fg_depth_usage,
                                sw, sh, MTLPixelFormatR32Float,
                                MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, cb_retain);
                            id<MTLTexture> snap_m = mfx_ensure_private_tex(
                                &fg_motion_snap, &fg_mv_w, &fg_mv_h, &fg_mv_fmt, &fg_mv_usage,
                                sw, sh, ow_slot->motion.pixelFormat,
                                MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, cb_retain);
                            if (snap_d && snap_m) {
                                int ov = fg_pass_reverse_z_override();
                                int rev = (ov >= 0) ? ov : (ow_slot->depth_reversed == 1 ? 1 : 0);
                                float smv_sx = fg_mv_scale_custom ? fg_mv_sx : 1.0f;
                                float smv_sy = fg_mv_scale_custom ? fg_mv_sy : 1.0f;
                                struct fg_snap_args sa = {
                                    (uint32_t)sw, (uint32_t)sh, smv_sx, smv_sy,
                                    (uint32_t)(rev ? 1u : 0u), fg_clean() ? 1u : 0u,
                                };
                                M4_PREP_DISPATCH();
                                if (ok) {
                                    if (compute_dirty) {
                                        [ce4 barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                                                     visibilityOptions:MTL4VisibilityOptionDevice];
                                    }
                                    [ce4 setComputePipelineState:spso];
                                    M4_RESET_C();
                                    [at_c setTexture:ow_slot->depth.gpuResourceID atIndex:0];
                                    [at_c setTexture:ow_slot->motion.gpuResourceID atIndex:1];
                                    [at_c setTexture:snap_d.gpuResourceID atIndex:2];
                                    [at_c setTexture:snap_m.gpuResourceID atIndex:3];
                                    [at_c setAddress:M4_TLAB(&sa, sizeof(sa)) atIndex:0];
                                    [ce4 dispatchThreadgroups:MTLSizeMake((sw + 15) / 16, (sh + 15) / 16, 1)
                                        threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
                                    ce4_stages_dirty |= MTLStageDispatch;
                                    compute_dirty = 1;
                                    if (fg_project_enabled && !fg_project_failed && fg_risk_pso) {
                                        [ce4 barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                                                     visibilityOptions:MTL4VisibilityOptionDevice];
                                        id<MTLBuffer> rbuf = [device newBufferWithLength:sizeof(uint32_t)
                                                                                 options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
                                        if (rbuf) {
                                            make_resident(rbuf);
                                            [cb_retain addObject:rbuf];
                                            if (!unres_list) unres_list = [NSMutableArray new];
                                            [unres_list addObject:rbuf];
                                            float rscale[2] = { sa.mv_sx, sa.mv_sy };
                                            [ce4 setComputePipelineState:fg_risk_pso];
                                            M4_RESET_C();
                                            [at_c setTexture:snap_m.gpuResourceID atIndex:0];
                                            [at_c setAddress:M4_TLAB(rscale, sizeof(rscale)) atIndex:0];
                                            [at_c setAddress:rbuf.gpuAddress atIndex:1];
                                            [ce4 dispatchThreadgroups:MTLSizeMake(1, 1, 1)
                                                threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
                                            if (!cb_post_done) cb_post_done = [NSMutableArray new];
                                            [cb_post_done addObject:[^(int ok_done) {
                                                fg_motion_result(!ok_done || *(const uint32_t *)rbuf.contents != 0);
                                            } copy]];
                                        } else {
                                            fg_motion_result(YES);
                                        }
                                    }
                                    [cb_retain addObject:ow_slot->depth];
                                    [cb_retain addObject:ow_slot->motion];
                                    fg_pass_populate_snap_meta(ow_slot, rev);
                                    atomic_store_explicit(&fg_snap_valid, 1, memory_order_release);
                                    fg_pass_log_once("m4-pre-overwrite", ow_slot->depth, ow_slot->motion, rev, smv_sx, smv_sy);
                                }
                            }
                        }
                    }
                }
                // Pre-pass batched indirect draw clamping & rectangle expansion.
                // When WINMAC_MTL4_HOIST_DRAW_CLAMPS=1 (default), hoist indirect draw clamps
                // across consecutive render passes with no intervening buffer writers so back-to-back
                // render passes stay TBDR-pipelined without compute encoder interruptions.
                if (has_indirect_draws && clamped_at && scratch) {
                    static int hoist_draws = -1;
                    if (hoist_draws < 0) {
                        const char *e = getenv("WINMAC_MTL4_HOIST_DRAW_CLAMPS");
                        hoist_draws = (!e || strcmp(e, "0") != 0) ? 1 : 0;
                    }
                    u64 n_rects_pass = 0;
                    // Count only once. At the first pass boundary n_jobs is
                    // exactly the old pre-scan count. Never cross a barrier
                    // or an empty first pass without an existing encoder.
                    u64 n_jobs = 0, scan_end = at + len;
                    // The original scratch allocation budgets 48 bytes per job.
                    // A complete validated draw range uses 16. Never mix layouts.
                    int simple_draws = pack_pipe != nil;
                    uint64_t stream_handle = 0;
                    int stream_ok = simple_draws && !rt_trace;
                    int sources_ok = stream_ok && draw_sources;
                    int runs_ok = stream_ok && (runs_mode || short_mode);
                    NativeDrawRuns runs;
                    native_draw_runs_init(&runs);
                    int range_ok = runs_ok;
                    NativeShortRange range = {0};
                    NativeDrawKeys sources;
                    sources.count = 0;
                    unsigned short_width = simple_draws ? 1u : 0u;
                    int no_counts = short_width != 0;
                    {
                        int in_first = 1, first_saw_barrier = 0;
                        for (u64 i = at + len, k = indirect_seen; i < a->words;) {
                            u64 h = w[i], l = (h >> 16) & 0xffff, kk = h & 0xffff;
                            if (l == 0 || l > a->words - i) break;
                            if (in_first) {
                                if (kk == K_EXPAND_RECTS_INDIRECT && l >= 9) ++n_rects_pass;
                                if (kk == K_END_PASS || kk == K_PASS) {
                                    if (!hoist_draws || first_saw_barrier || (!n_jobs && ce4 == nil)) { scan_end = i; break; }
                                    in_first = 0;
                                    if (kk == K_END_PASS) { i += l; scan_end = i; continue; }
                                } else if (kk == K_BARRIER) {
                                    u64 bf = (l == 2) ? w[i + 1] : (0x0fULL | (0x0fULL << 4) | (1ULL << 8));
                                    if ((bf & 8ULL) && (bf & (16ULL | 128ULL)) && (bf & (1ULL << 8)))
                                        first_saw_barrier = 1;
                                }
                            } else {
                                if (kk == K_DISPATCH || kk == K_COPY || kk == K_FILL || kk == K_UPLOAD
                                    || kk == K_DOWNLOAD || kk == K_COPY_TEXTURE || kk == K_CLEAR_UAV
                                    || kk == K_BUILD_BOTTOM || kk == K_BUILD_TOP || kk == K_RT_VIEW
                                    || kk == K_RT_COPY || kk == K_RT_SIZE || kk == K_RT_DECODE
                                    || kk == K_RT_POSITIONS || kk == K_SYNC_DEPTH || kk == K_AMBIENT
                                    || kk == K_TEMPORAL_UPSCALE || kk == K_SPATIAL_UPSCALE
                                    || kk == K_EXPAND_RECTS_INDIRECT || kk == K_DRAIN || kk == K_RESOLVE
                                    || kk == K_CLEAR_RECT || kk == K_WIRE_RESOLVE || kk == K_RAIN_RESOLVE) {
                                    break;
                                }
                                if (kk == K_BARRIER) {
                                    u64 bf = (l == 2) ? w[i + 1] : (0x0fULL | (0x0fULL << 4) | (1ULL << 8));
                                    if ((bf & 8ULL) && (bf & (16ULL | 128ULL)) && (bf & (1ULL << 8))) break;
                                }
                            }
                            if (kk == K_INDIRECT && l == 17) {
                                if (w[i + 1] == 2) {
                                    if (!in_first) break;
                                } else if (!clamped_at[k] && w[i + 5] && w[i + 2]) {
                                    simple_draws &= native_can_pack_draw(w + i + 1);
                                    stream_ok = stream_ok && simple_draws && native_stream_accept(&stream_handle, w + i + 1);
                                    sources_ok = sources_ok && simple_draws &&
                                        native_draw_collect(&sources, stream_handle, stream_ok, w + i + 1);
                                    if (runs_ok) {
                                        const uint64_t *cmd=w+i+1;
                                        if (range_ok && ((range.handle && range.handle!=cmd[1]) || cmd[2]>UINT32_MAX)) {
                                            range_ok=0;
                                            if (n_jobs) runs_ok=native_draw_runs_seed(&runs,range.handle,range.low,
                                                range.high,range.kind,n_jobs);
                                        }
                                        if (range_ok) runs_ok=range_ok=native_short_range_note(&range,cmd);
                                        else if (runs_ok) runs_ok=native_draw_runs_short_note(&runs,cmd);
                                    }
                                    short_width = native_short_draw_width(short_width, w + i + 1);
                                    no_counts &= native_short_uncounted(w + i + 1);
                                    n_jobs++;
                                }
                                k++;
                            }
                            i += l;
                            scan_end = i;
                        }
                    }
                    if (n_jobs > 0) {
                        id<MTLComputePipelineState> draw_pack =
                            (simple_draws && n_jobs >= 64) ? mtl4_draw_pipeline() : nil;
                        id<MTLComputePipelineState> short_draw =
                            (short_width && !(simple_draws && n_jobs >= 64) && n_jobs <= UINT32_MAX / 32)
                            ? mtl4_short_draw_pipeline() : nil;
                        // An unavailable compact pipeline must keep the V20 descriptor.
                        // In interleaved layouts retain the reservation and all output offsets.
                        id<MTLComputePipelineState> uncounted = short_draw && no_counts
                            ? mtl4_uncounted_draw_pipeline() : nil;
                        const u64 job_size = draw_pack ? sizeof(NativeDrawJob) :
                            (uncounted && layout.descriptors ? sizeof(NativeShortJob) : sizeof(struct clamp_job));
                        // The output cursor advances uniformly by 20 or 32 bytes for
                        // each of these singleton 0/1 draws. Keep the full interleaved
                        // reservation to preserve all offsets, even for a later job.
                        const int as_stream = draw_pack && stream_ok && native_stream_pso && n_jobs <= UINT32_MAX;
                        // Only specialize V22's packed fallback. Never split, sort, or
                        // change the groups competing for this command buffer's budget.
                        int as_runs = runs_mode && draw_pack && !stream_ok && runs_ok && native_stream_pso &&
                            native_draw_runs_eligible(&runs,n_jobs,layout.descriptors,scratch_used);
                        int as_short_runs = short_mode && !range_ok && runs_ok && uncounted &&
                            short_width==1 && native_draw_runs_short_eligible(&runs,n_jobs,layout.descriptors,scratch_used);
                        if (as_runs || as_short_runs) {
                            for (uint32_t j=0; j<runs.count; ++j)
                                runs.base[j]=native_cached_address(&clamp_cache.input,runs.key[j],
                                    &batch.clamp_input,native_resolve_gpu);
                            if (!native_draw_runs_prepare(&runs)) {
                                run_unfit+=n_jobs;
                                as_runs=as_short_runs=0;
                            }
                        }
                        uint64_t short_base=0;
                        __unsafe_unretained id<MTLComputePipelineState> ss_pipe=nil;
                        if (as_short_runs) {
                            short_base=runs.origin;
                            ss_pipe=mtl4_short_stream_pipeline();
                        } else if (short_mode && range_ok && uncounted && short_width==1 && n_jobs>=8) {
                            short_base=native_cached_address(&clamp_cache.input,range.handle,
                                &batch.clamp_input,native_resolve_gpu);
                            if (native_short_stream_ok(&range,n_jobs,short_base,scratch_used,layout.descriptors))
                                ss_pipe=mtl4_short_stream_pipeline();
                        }
                        if (compact && short_mode && !draw_pack && !ss_pipe) {
                            if (!uncounted || short_width!=1) ss_other+=n_jobs;
                            else if (n_jobs<8) ss_small+=n_jobs;
                            else if (!range_ok) ss_diverse+=n_jobs;
                            else ss_skipped+=n_jobs;
                        }
                        int as_sources = draw_pack && !as_runs && !stream_ok && sources_ok &&
                            sources.count >= 2 && native_table_pso && n_jobs <= UINT32_MAX;
                        if (as_sources) {
                            for (uint32_t j = 0; j < sources.count; ++j) {
                                uint64_t base = native_cached_address(&clamp_cache.input, sources.key[j],
                                    &batch.clamp_input, native_resolve_gpu);
                                if (!native_draw_base_ok(base)) { as_sources = 0; break; }
                                sources.base[j] = base;
                            }
                        }
                        if (draw_pack && !stream_ok && !as_runs && !rt_trace) source_candidates += n_jobs;
                        const u64 bytes = (as_stream || as_runs) && layout.descriptors ? native_stream_bytes(n_jobs) :
                            ss_pipe && layout.descriptors ? native_short_stream_bytes(n_jobs) :
                            as_sources && layout.descriptors ? native_draw_table_bytes(n_jobs) : n_jobs * job_size;
                        const u64 jobs_off = native_scratch_jobs(&layout, &scratch_used, bytes);
                        struct clamp_job *jobs = (struct clamp_job *)(mtl4_scratch_cpu(&scratch_view, scratch) + jobs_off);
                        uint32_t *codes = NULL;
                        uint64_t *source_words = NULL;
                        NativeShortCode *short_codes=NULL;
                        if (as_stream || as_runs) {
                            NativeDrawStream *header = (NativeDrawStream *)jobs;
                            *header = (NativeDrawStream){
                                as_runs ? runs.origin :
                                    native_cached_address(&clamp_cache.input, stream_handle, &batch.clamp_input, native_resolve_gpu),
                                (uint32_t)scratch_used, (uint32_t)native_scratch_output(&layout, 1, 20)
                            };
                            codes = (uint32_t *)(header + 1);
                            draw_pack = native_stream_pso;
                            if (as_runs) {
                                if (!run_batches) fprintf(stderr,"winmac_metal: draw runs active jobs=%llu keys=%u longest=%u\n",
                                    (unsigned long long)n_jobs,runs.count,runs.longest);
                                ++run_batches;
                                run_jobs+=n_jobs;
                                run_saved+=n_jobs*sizeof(NativeDrawJob)-native_stream_bytes(n_jobs);
                            } else {
                                ++stream_batches;
                                stream_jobs += n_jobs;
                                stream_saved += n_jobs * sizeof(NativeDrawJob) - native_stream_bytes(n_jobs);
                            }
                        } else if (ss_pipe) {
                            const uint32_t stride = layout.descriptors ? 20u : 32u;
                            NativeShortStream *hdr=(NativeShortStream *)jobs;
                            *hdr=(NativeShortStream){short_base,(uint32_t)scratch_used,stride};
                            short_codes=(NativeShortCode *)(hdr+1);
                            if (!ss_batches) fprintf(stderr,"winmac_metal: short stream active jobs=%llu stride=%u\n",
                                (unsigned long long)n_jobs,stride);
                            ++ss_batches;
                            ss_jobs+=n_jobs;
                            ss_saved+=n_jobs*sizeof(NativeShortJob)-native_short_stream_bytes(n_jobs);
                            if (!simple_draws) ss_geometry+=n_jobs;
                            if (as_short_runs) ss_rebased+=n_jobs;
                            uncounted=ss_pipe;
                        } else if (as_sources) {
                            NativeDrawTable *table = (NativeDrawTable *)jobs;
                            *table = (NativeDrawTable){0};
                            table->output = (uint32_t)scratch_used;
                            table->stride = (uint32_t)native_scratch_output(&layout, 1, 20);
                            source_words = (uint64_t *)(table + 1);
                            draw_pack = native_table_pso;
                            if (compact && !source_batches)
                                fprintf(stderr, "winmac_metal: draw sources active slots=%u jobs=%llu\n",
                                        sources.count, (unsigned long long)n_jobs);
                            ++source_batches;
                            source_jobs += n_jobs;
                            source_saved += n_jobs * sizeof(NativeDrawJob) - native_draw_table_bytes(n_jobs);
                        }
                        NativeMixPlan mix = {0};
                        const int track_mix = !draw_pack && n_jobs >= 64 && !rt_trace && (mixed_mode || compact);
                        u64 ji = 0;
                        for (u64 i = at + len, k = indirect_seen; i < scan_end && ji < n_jobs;) {
                            u64 h = w[i], l = (h >> 16) & 0xffff, kk = h & 0xffff;
                            if (l == 0) break;
                            if (kk == K_INDIRECT && l == 17) {
                                const u64 *c = w + i + 1;
                                if (c[0] != 2 && !clamped_at[k] && c[4] && c[1]) {
                                    if (track_mix) native_mix_note(&mix,c);
                                    u64 rec_bytes = c[0] >= 4 ? 32 : 20;
                                    u64 out_off = scratch_used;
                                    scratch_used += native_scratch_output(&layout, c[4], rec_bytes);
                                    NativeClampAddresses addr = {0};
                                    if (!codes && !source_words && !short_codes) addr = native_clamp_addresses(&clamp_cache, c,
                                        compact ? &batch : NULL, native_resolve_gpu);
                                    if (short_codes) {
                                        NativeShortCode code=native_short_stream_code(c);
                                        if (as_short_runs && !native_draw_runs_short_code(&runs,c,&code.offset)) {
                                            ok=0; break;
                                        }
                                        short_codes[ji++]=code;
                                    } else if (as_runs) {
                                        if (!native_draw_runs_code(&runs,c,&codes[ji])) { ok=0; break; }
                                        ++ji;
                                    } else if (as_stream) {
                                        codes[ji++] = native_stream_code(c);
                                    } else if (as_sources) {
                                        if (!native_draw_table_code(&sources, c, &source_words[ji])) { ok = 0; break; }
                                        ++ji;
                                    } else if (draw_pack) {
                                        ((NativeDrawJob *)jobs)[ji++] = (NativeDrawJob){
                                            addr.input, (uint32_t)out_off, (uint32_t)c[0] };
                                    } else if (uncounted) {
                                        ((NativeShortJob *)jobs)[ji++] = native_short_encode(addr.input, (uint32_t)out_off, c);
                                    } else jobs[ji++] = (struct clamp_job){
                                        .in_gpu = addr.input,
                                        .count_gpu = addr.count,
                                        .out_off = (uint32_t)out_off,
                                        .kind = (uint32_t)c[0],
                                        .stride = (uint32_t)c[3],
                                        .records = (uint32_t)c[4],
                                        .counted = c[5] != 0,
                                        .widest = (uint32_t)c[7],
                                        .vertices = (uint32_t)(c[0] >= 4 ? c[8] : 0),
                                        ._pad = 0,
                                    };
                                    clamped_at[k] = out_off;
                                }
                                k++;
                            }
                            i += l;
                        }
                        if ((as_sources || as_runs || short_codes) && (!ok || ji != n_jobs)) { ok = 0; break; }
                        M4_PREP_DISPATCH();
                        if (!ok) break;
                        if (compute_dirty) {
                            [ce4 barrierAfterEncoderStages:MTLStageDispatch
                                       beforeEncoderStages:MTLStageDispatch
                                         visibilityOptions:MTL4VisibilityOptionDevice | alias_vis];
                            compute_dirty = 0;
                        }
                        // Retain all command boundaries, addresses, per-job budgets and barriers.
                        // The extra path uses the same descriptors and a single dispatch.
                        const unsigned mix_width = native_mix_width(&mix, ji,
                            track_mix && ji == n_jobs && plan_sync && !capture && pack_pipe);
                        __unsafe_unretained id<MTLComputePipelineState> mp =
                            mix_width && mixed_mode ? mtl4_mixed_pipeline(uncounted != nil) : nil;
                        if (compact && track_mix && mix.one && mix.one < ji) {
                            ++mix_candidates; mix_jobs+=ji; mix_one+=mix.one;
                            if (mix.peak>mix_peak) mix_peak=mix.peak;
                            if (mix.longest>mix_longest) mix_longest=mix.longest;
                            if (!mix_width) ++mix_ineligible;
                            else if (mixed_mode && !mp) ++mix_no_ps;
                        }
                        if (mp) {
                            if (compact) {
                                if (!mix_runs)
                                    fprintf(stderr, "winmac_metal: mixed draw active jobs=%llu peak=%llu width=%u compact=%u\n",
                                        (unsigned long long)ji,(unsigned long long)mix.peak,mix_width,uncounted!=nil);
                                ++mix_runs;
                                if (short_draw) ++mix_short; else ++mix_generic;
                                mix_saved+=ji*((short_draw?short_width:64)-mix_width);
                            }
                            mtl4_dispatch_clamp_batch(ce4, at_c, scratch, &scratch_view, jobs_off, ji*mix_width, mp, mix_width);
                        } else {
                            // Exactly one group per job, as in clamp_batch. The packed ABI
                            // uses one thread per job and keeps its original 256-wide groups.
                            mtl4_dispatch_clamp_batch(ce4, at_c, scratch, &scratch_view, jobs_off,
                                short_draw ? ji * short_width : ji, draw_pack ?: (uncounted ?: short_draw),
                                short_draw ? short_width : 256);
                        }
                        ce4_stages_dirty |= MTLStageDispatch;
                        M4_RESET_C();
                    }
                    if (rect_scratch && rect_offs) {
                        if (n_rects_pass > 0) {
                            id<MTLComputePipelineState> ep = expand_rects_pipeline(0);
                            id<MTLComputePipelineState> rp = expand_rects_pipeline(1);
                            M4_PREP_DISPATCH();
                            if (!ok) break;
                            [ce4 barrierAfterEncoderStages:MTLStageDispatch
                                       beforeEncoderStages:MTLStageDispatch
                                         visibilityOptions:MTL4VisibilityOptionDevice | alias_vis];
                            for (u64 i = at + len, k = indirect_seen; i < a->words;) {
                                u64 h = w[i], l = (h >> 16) & 0xffff;
                                if (l == 0 || (h & 0xffff) == K_END_PASS || (h & 0xffff) == K_PASS) break;
                                if ((h & 0xffff) == K_EXPAND_RECTS_INDIRECT && l >= 9) {
                                    u64 group_start = i, group_end = i, min_max_rects = ~0ull;
                                    uint32_t group_indexed = 0;
                                    while (group_end < a->words) {
                                        u64 gh = w[group_end], gl = (gh >> 16) & 0xffff;
                                        if (gl == 0 || (gh & 0xffff) != K_EXPAND_RECTS_INDIRECT || gl < 9) break;
                                        if (w[group_end + 5] < min_max_rects) min_max_rects = w[group_end + 5];
                                        if ((w[group_end + 1] >> 33) & 1u) group_indexed = 1;
                                        group_end += gl;
                                    }
                                    u64 args_off = (k < indirect) ? clamped_at[k] : 0;
                                    for (u64 gi = group_start; gi < group_end;) {
                                        u64 gl = (w[gi] >> 16) & 0xffff;
                                        const u64 *ro = w + gi + 1;
                                        u64 stride = ro[3] & 0xffffffffu, src_verts = ro[3] >> 32;
                                        u64 max_rects = ro[4], elen = ro[5];
                                        uint32_t is_idx = (uint32_t)((ro[0] >> 33) & 1u);
                                        uint32_t wide_idx = (uint32_t)((ro[0] >> 32) & 1u);
                                        if (elen > 16) elen = 16;
                                        u64 out_b = (max_rects * 6ull * stride + 15) & ~15ull;
                                        u64 out_off = rect_scratch_used;
                                        rect_scratch_used += out_b;
                                        if (rect_prepped < rect_expands) rect_offs[rect_prepped++] = out_off;
                                        if (ep && args_off && ro[1] && (!is_idx || ro[6]) && max_rects > 0 && stride > 0) {
                                            struct rect_expand_params prm = {0};
                                            prm.stride = (uint32_t)stride;
                                            prm.max_rects = (uint32_t)max_rects;
                                            prm.elems_len = (uint32_t)elen;
                                            prm.indexed = is_idx ? (wide_idx ? 2u : 1u) : 0u;
                                            prm.src_verts = (uint32_t)src_verts;
                                            for (u64 ei = 0; ei < elen; ei++) {
                                                u64 ew = ro[8 + ei];
                                                prm.elem_off[ei] = (uint32_t)(ew & 0xffffffffu);
                                                prm.elem_kind[ei] = (uint32_t)((ew >> 32) & 0xffu);
                                                prm.elem_n[ei] = (uint32_t)((ew >> 40) & 0xffu);
                                            }
                                            [ce4 setComputePipelineState:ep];
                                            [at_c setAddress:mtl4_scratch_gpu(&scratch_view, scratch) + args_off atIndex:0];
                                            [at_c setAddress:((id<MTLBuffer>)OBJ(ro[1])).gpuAddress + ro[2] atIndex:1];
                                            [at_c setAddress:rect_scratch.gpuAddress + out_off atIndex:2];
                                            [at_c setAddress:M4_TLAB(&prm, sizeof(prm)) atIndex:3];
                                            [at_c setAddress:(is_idx ? (((id<MTLBuffer>)OBJ(ro[6])).gpuAddress + ro[7]) : mtl4_scratch_gpu(&scratch_view, scratch)) atIndex:4];
                                            // This kernel has only a grid index, no collective or group scratch.
                                            [ce4 dispatchThreads:MTLSizeMake((NSUInteger)max_rects, 1, 1)
                                                threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                                            if (compact) {
                                                ++rect_calls; rect_capacity+=max_rects;
                                                rect_tail+=(-max_rects)&63u;
                                            }
                                        }
                                        gi += gl;
                                    }
                                    if (rp && args_off && min_max_rects != ~0ull) {
                                        struct rect_rewrite_params rw = { (uint32_t)min_max_rects, group_indexed };
                                        [ce4 barrierAfterEncoderStages:MTLStageDispatch
                                                   beforeEncoderStages:MTLStageDispatch
                                                     visibilityOptions:MTL4VisibilityOptionDevice];
                                        [ce4 setComputePipelineState:rp];
                                        [at_c setAddress:mtl4_scratch_gpu(&scratch_view, scratch) + args_off atIndex:0];
                                        [at_c setAddress:M4_TLAB(&rw, sizeof(rw)) atIndex:1];
                                        [ce4 dispatchThreadgroups:MTLSizeMake(1, 1, 1)
                                            threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
                                        [ce4 barrierAfterEncoderStages:MTLStageDispatch
                                                   beforeEncoderStages:MTLStageDispatch
                                                     visibilityOptions:MTL4VisibilityOptionDevice];
                                    }
                                    ce4_stages_dirty |= MTLStageDispatch;
                                    M4_RESET_C();
                                    i = group_end;
                                    continue;
                                }
                                if ((h & 0xffff) == K_INDIRECT && l == 17) k++;
                                i += l;
                            }
                        }
                    }
                }
                M4_END_CE4();
                BOOL will_split = mtl4_pass_has_inpass_split(w, at + len, a->words) ? YES : NO;
                MTL4RenderPassDescriptor *rpd4 = mtl4_make_render_pass_desc(o, NO, will_split);
                if (gt4_heap && gt_n < GT_MAX) {
                    [cb4 writeTimestampIntoHeap:(id<MTL4CounterHeap>)gt4_heap atIndex:(NSUInteger)(2 * gt_n)];
                    gt_cur = &gt_rec[gt_n]; memset(gt_cur, 0, sizeof(*gt_cur)); M4_GT_PRE();
                    gt_cur->kind = 1; gt_cur->w = (uint32_t)o[48]; gt_cur->h = (uint32_t)o[49];
                } else {
                    gt_cur = NULL;
                }
                M4_SAMPLE_BEGIN(1u << NSM_RENDER);
                r4 = [cb4 renderCommandEncoderWithDescriptor:rpd4];
                if (!r4) { ok = 0; break; }
                M4_RESET_R();
                [r4 waitForFence:mtl4_fence beforeEncoderStages:M4_ALL_RENDER];
                if (tbdr_pipe && mtl4_last_was_render && mtl4_rfence_armed && !render_bar_pending) {
                    // TBDR fragment-only wait on prior render pass; vertex/mesh/object still wait on mtl4_fence.
                    [r4 waitForFence:mtl4_rfence beforeEncoderStages:MTLStageFragment];
                    pass_waited_all_render = 0;
                } else {
                    if (mtl4_rfence_armed) [r4 waitForFence:mtl4_rfence beforeEncoderStages:M4_ALL_RENDER];
                    pass_waited_all_render = 1;
                }
                render_bar_pending = 0;
                if (mtl4_need_queue_bar || atomic_exchange(&mtl4_post_fault_bar, 0)) {
                    [r4 barrierAfterQueueStages:MTLStageAll beforeStages:M4_ALL_RENDER
                              visibilityOptions:MTL4VisibilityOptionDevice | MTL4VisibilityOptionResourceAlias];
                    mtl4_need_queue_bar = 0;
                    mtl4_alias_due = 0; mtl4_alias_due_pass = 0;
                }
                if (alias_vis && (mtl4_alias_due || mtl4_alias_due_pass)) {
                    [r4 barrierAfterQueueStages:M4_CE_ALL3 | (mtl4_alias_due_pass ? M4_ALL_RENDER : 0) beforeStages:M4_ALL_RENDER
                              visibilityOptions:MTL4VisibilityOptionDevice | alias_vis];
                    mtl4_alias_due = 0; mtl4_alias_due_pass = 0;
                }
                [r4 setArgumentTable:at_r0 atStages:MTLRenderStageVertex];
                [r4 setArgumentTable:at_r1 atStages:MTLRenderStageFragment];
                at_r_bound[0] = 1; at_r_bound[1] = 1;
                pass_w = o[48];
                pass_h = o[49];
                cur_begin = o;
                r_draws = 0;
                if (fg_pass_capture_enabled() && !fg_temporal_seen) {
                    fg_pass_desc = will_split ? mtl4_make_render_pass_desc(o, NO, NO) : rpd4;
                    fg_pass_w = (NSUInteger)o[48];
                    fg_pass_h = (NSUInteger)o[49];
                    fg_pass_arr = o[51] > 1 ? (NSUInteger)o[51] : 1;
                    fg_draw_writes = 0;
                    fg_draw_rev_z = -1;
                }
                break;
            }
            case K_END_PASS:
                if (cur_begin) { prev_begin = cur_begin; adj = 1; }
                M4_END_R4();
                if (len > 1 && o[0]) mtl4_alias_due_render = mtl4_alias_due_pass = 1;
                break;
            case K_RENDER_PIPELINE:
                if (len != 3 || !r4) { ok = 0; break; }
                if (cur_trail) mtl4_trail_add_pipe(cur_trail, o[0]);
                fp_rp = o[0];
                if (cur_rpipe != o[0]) { [r4 setRenderPipelineState:OBJ(o[0])]; cur_rpipe = o[0]; }
                if (cur_rdstate != o[1]) {
                    [r4 setDepthStencilState:o[1] ? OBJ(o[1]) : default_depth];
                    cur_rdstate = o[1];
                }
                if (fg_pass_desc) {
                    NSNumber *cw = objc_getAssociatedObject(OBJ(o[0]), &fg_color_writes_key);
                    fg_pipe_writes = cw ? cw.unsignedIntValue : 0u;
                    NSNumber *dc = o[1] ? objc_getAssociatedObject(OBJ(o[1]), &fg_depth_compare_key) : nil;
                    fg_pipe_rev_z = dc ? fg_pass_reverse_for_compare(dc.unsignedIntegerValue) : -1;
                }
                break;
            case K_RASTER: {
                if (len != 8 || !r4) { ok = 0; break; }
                unsigned fields = NB_ALL;
                if (cur_has_raster) {
                    fields = native_raster_changes(cur_raster, o);
                    if (!fields) break; // Already skipped by the stock bridge.
                    if (compact) {
                        ++batch.raster_changed;
                        batch.setters_saved += 5 - __builtin_popcount(fields);
                    } else fields = NB_ALL;
                }
                memcpy(cur_raster, o, sizeof(cur_raster));
                cur_has_raster = 1;
                if (fields & NB_CULL) [r4 setCullMode:(MTLCullMode)o[0]];
                if (fields & NB_WIND) [r4 setFrontFacingWinding:(MTLWinding)o[1]];
                if (fields & NB_FILL) [r4 setTriangleFillMode:(MTLTriangleFillMode)o[2]];
                if (fields & NB_BIAS) [r4 setDepthBias:as_float(o[3]) slopeScale:as_float(o[4]) clamp:as_float(o[5])];
                if (fields & NB_CLIP) [r4 setDepthClipMode:(MTLDepthClipMode)o[6]];
                break;
            }
            case K_VIEWPORTS: {
                if (len < 2 || !r4 || len != 2 + 3 * o[0] || o[0] > 16) { ok = 0; break; }
                M4_SIZE_FLUSH();
                for (u64 i = 0; i < o[0]; i++) {
                    const u64 *x = o + 1 + 3 * i;
                    cur_vps[i] = (MTLViewport){
                        as_float(x[0]), as_float(x[0] >> 32),
                        as_float(x[1]), as_float(x[1] >> 32),
                        as_float(x[2]), as_float(x[2] >> 32),
                    };
                }
                cur_vp_n = o[0];
                [r4 setViewports:cur_vps count:(NSUInteger)o[0]];
                break;
            }
            case K_SCISSORS: {
                if (len < 2 || !r4 || len != 2 + 2 * o[0] || o[0] > 16) { ok = 0; break; }
                M4_SIZE_FLUSH();
                for (u64 i = 0; i < o[0]; i++) {
                    const u64 *x = o + 1 + 2 * i;
                    NSUInteger sx = (NSUInteger)(x[0] & 0xffffffff), sy = (NSUInteger)(x[0] >> 32);
                    NSUInteger sw = (NSUInteger)(x[1] & 0xffffffff), sh = (NSUInteger)(x[1] >> 32);
                    if (pass_w && sx > pass_w) sx = (NSUInteger)pass_w;
                    if (pass_h && sy > pass_h) sy = (NSUInteger)pass_h;
                    if (pass_w && sx + sw > pass_w) sw = (NSUInteger)pass_w - sx;
                    if (pass_h && sy + sh > pass_h) sh = (NSUInteger)pass_h - sy;
                    cur_scs[i] = (MTLScissorRect){ sx, sy, sw, sh };
                }
                cur_sc_n = o[0];
                [r4 setScissorRects:cur_scs count:(NSUInteger)o[0]];
                break;
            }
            case K_BLEND_COLOR:
                if (len != 3 || !r4) { ok = 0; break; }
                if (!cur_has_blend || cur_blend[0] != o[0] || cur_blend[1] != o[1]) {
                    cur_blend[0] = o[0]; cur_blend[1] = o[1]; cur_has_blend = 1;
                    [r4 setBlendColorRed:as_float(o[0]) green:as_float(o[0] >> 32)
                                    blue:as_float(o[1]) alpha:as_float(o[1] >> 32)];
                }
                break;
            case K_STENCIL_REF:
                if (len != 3 || !r4) { ok = 0; break; }
                if (!cur_has_sref || cur_sref[0] != o[0] || cur_sref[1] != o[1]) {
                    cur_sref[0] = o[0]; cur_sref[1] = o[1]; cur_has_sref = 1;
                    [r4 setStencilFrontReferenceValue:(uint32_t)o[0] backReferenceValue:(uint32_t)o[1]];
                }
                break;
            case K_ARGS: {
                if (len != 6 || !r4) { ok = 0; break; }
                u64 stage = o[0];
                if (stage >= 4) { ok = 0; break; }
                const void *bytes = (const void *)(uintptr_t)o[1];
                const int intern=share_roots && stage<2 && tlab_ptr && tlab_gpu &&
                    bytes && o[2]>=16 && o[2]<=256 && native_root_probe(&roots);
                const int reuse_render=intern || reuse_args;
                if (reuse_render && cur_rtlab[stage]
                    && (!o[3] || cur_rh[stage][0] == o[3])
                    && (!o[4] || cur_rh[stage][1] == o[4])
                    && bytes && same_args(render_args[stage], bytes, o[2], 256)) {
                    if (intern) { ++roots.hits; ++batch.root_bound; batch.root_bytes+=o[2]; }
                    break;
                }
                id<MTL4ArgumentTable> tbl = (id<MTL4ArgumentTable>)mtl4_at_r[stage];
                if (!at_r_bound[stage]) {
                    static const MTLRenderStages st_map[4] = {
                        MTLRenderStageVertex, MTLRenderStageFragment,
                        MTLRenderStageMesh, MTLRenderStageObject
                    };
                    [r4 setArgumentTable:tbl atStages:st_map[stage]];
                    at_r_bound[stage] = 1;
                }
                if (o[3] && cur_rh[stage][0] != o[3]) {
                    [tbl setAddress:native_heap_address(&heaps[0], o[3], compact ? &batch : NULL) atIndex:0];
                    cur_rh[stage][0] = o[3];
                }
                if (o[4] && cur_rh[stage][1] != o[4]) {
                    [tbl setAddress:native_heap_address(&heaps[1], o[4], compact ? &batch : NULL) atIndex:1];
                    cur_rh[stage][1] = o[4];
                }
                // The heap addresses above may have changed independently.
                // Reuse only the immutable root bytes, never the binding table.
                NativeRootEntry *entry=intern ? native_root_slot(&roots,bytes,o[2]) : NULL;
                uint64_t addr;
                if (native_root_hit(entry,bytes,o[2],tlab_ptr,tlab_used)) {
                    addr=tlab_gpu+entry->off;
                    ++roots.hits; ++batch.root_hits; batch.root_bytes+=o[2];
                } else {
                    addr=M4_TLAB(bytes,o[2]);
                    native_root_publish(entry,addr,tlab_gpu,tlab_used,o[2]);
                }
                [tbl setAddress:addr atIndex:2];
                if (reuse_render && bytes && o[2] && o[2] <= 256 && addr >= tlab_gpu && addr-tlab_gpu <= tlab_used && o[2] <= tlab_used-(addr-tlab_gpu)) {
                    render_args[stage] = (struct bound_args){ tlab_ptr + (addr - tlab_gpu), o[2] };
                    cur_rtlab[stage] = 1;
                } else {
                    cur_rtlab[stage] = 0;
                }
                break;
            }
            case K_VERTEX_BUFFERS: {
                if (len < 2 || !r4 || len != 2 + 4 * o[0]) { ok = 0; break; }
                for (u64 i = 0; i < o[0]; i++) {
                    const u64 *b = o + 1 + 4 * i;
                    if (b[0] >= 25) continue;
                    // The command words are CPU-owned and live for this submit.
                    // Keep the binding only. Vertex contents remain on the GPU.
                    // M4_RESET_R clears every slot. Rectangle expansion explicitly
                    // invalidates the one slot it overrides.
                    if (vertex_reuse || reuse_args) {
                        const u64 *prev = vertex_slots[b[0]];
                        if (prev && prev[1] == b[1] && prev[2] == b[2] && prev[3] == b[3]) {
                            ++batch.vertex_saved;
                            continue;
                        }
                        vertex_slots[b[0]] = b;
                    }
                    __unsafe_unretained id<MTLBuffer> vb = b[1] ? OBJ(b[1]) : nil;
                    [at_r0 setAddress:(vb ? (vb.gpuAddress + b[2]) : 0ull)
                      attributeStride:(NSUInteger)b[3]
                              atIndex:(NSUInteger)(6 + b[0])];
                }
                break;
            }
            case K_DRAW:
                if (len != 6 || !r4) { ok = 0; break; }
                if (fg_pass_desc) {
                    fg_draw_writes |= fg_pipe_writes | (fg_pipe_rev_z >= 0 ? FG_DEPTH_WRITE : 0u);
                    if (fg_pipe_rev_z >= 0) fg_draw_rev_z = fg_pipe_rev_z;
                }
                if (cur_trail) cur_trail->draws++;
                render_dirty = 1; r_draws++;
                FP_COUNT(fp_rp); FP_ADD(fp_rp, o[3]);
                [r4 drawPrimitives:(MTLPrimitiveType)o[0]
                       vertexStart:(NSUInteger)o[1]
                       vertexCount:(NSUInteger)o[2]
                     instanceCount:(NSUInteger)o[3]
                      baseInstance:(NSUInteger)o[4]];
                ++size_draws;
                break;
            case K_DRAW_INDEXED: {
                if (len != 9 || !r4) { ok = 0; break; }
                if (fg_pass_desc) {
                    fg_draw_writes |= fg_pipe_writes | (fg_pipe_rev_z >= 0 ? FG_DEPTH_WRITE : 0u);
                    if (fg_pipe_rev_z >= 0) fg_draw_rev_z = fg_pipe_rev_z;
                }
                if (cur_trail) cur_trail->draws++;
                render_dirty = 1; r_draws++;
                FP_COUNT(fp_rp); FP_ADD(fp_rp, o[5]);
                int is_u32 = o[2] != 0;
                if (compact) ++batch.index_queries;
                if (compact && native_buffer_hit(&index_buffer, o[3])) {
                    ++batch.index_hits;
                } else {
                    __unsafe_unretained id<MTLBuffer> ib = OBJ(o[3]);
                    index_buffer = (NativeBuffer){o[3], ib.gpuAddress, ib.length};
                }
                u64 ib_len = native_index_bytes(index_buffer.length, o[4], is_u32);
                if (ib_len) {
                    [r4 drawIndexedPrimitives:(MTLPrimitiveType)o[0]
                                   indexCount:(NSUInteger)o[1]
                                    indexType:is_u32 ? MTLIndexTypeUInt32 : MTLIndexTypeUInt16
                                  indexBuffer:(index_buffer.address + o[4])
                            indexBufferLength:(NSUInteger)ib_len
                                instanceCount:(NSUInteger)o[5]
                                   baseVertex:(NSInteger)o[6]
                                 baseInstance:(NSUInteger)o[7]];
                    ++size_draws;
                }
                break;
            }
            case K_DRAW_MESH:
                if (len != 7 || !r4) { ok = 0; break; }
                if (fg_pass_desc) {
                    fg_draw_writes |= fg_pipe_writes | (fg_pipe_rev_z >= 0 ? FG_DEPTH_WRITE : 0u);
                    if (fg_pipe_rev_z >= 0) fg_draw_rev_z = fg_pipe_rev_z;
                }
                if (cur_trail) cur_trail->draws++;
                render_dirty = 1; r_draws++;
                FP_COUNT(fp_rp); FP_ADD(fp_rp, o[0] * o[1] * o[2]);
                M4_MESH_DIRTY_WAR(0);
                [r4 drawMeshThreadgroups:MTLSizeMake((NSUInteger)o[0], (NSUInteger)o[1], (NSUInteger)o[2])
             threadsPerObjectThreadgroup:MTLSizeMake(1, 1, 1)
               threadsPerMeshThreadgroup:MTLSizeMake((NSUInteger)o[3], (NSUInteger)o[4], (NSUInteger)o[5])];
                ++size_draws;
                break;
            case K_DRAW_GEOMETRY: {
                if (len != 11 || !r4) { ok = 0; break; }
                if (fg_pass_desc) {
                    fg_draw_writes |= fg_pipe_writes | (fg_pipe_rev_z >= 0 ? FG_DEPTH_WRITE : 0u);
                    if (fg_pipe_rev_z >= 0) fg_draw_rev_z = fg_pipe_rev_z;
                }
                if (cur_trail) cur_trail->draws++;
                render_dirty = 1; r_draws++;
                FP_COUNT(fp_rp); FP_ADD(fp_rp, o[3]);
                uint32_t vertices = (uint32_t)o[7], prims = (uint32_t)o[8];
                if (!vertices || !prims || !o[2] || !o[3]) break;
                uint32_t gargs[5] = {
                    (uint32_t)o[2], (uint32_t)o[3], (uint32_t)o[4],
                    (uint32_t)(o[0] ? o[5] : o[6]), (uint32_t)(o[0] ? o[6] : 0)
                };
                struct draw_info info = {
                    .index_type = (uint16_t)o[0], .topology = 3,
                    .primitives_per_mesh_group = (uint16_t)prims,
                    .object_group_vertices = (uint16_t)vertices,
                    .mesh_group_primitives = (uint16_t)prims,
                    .geometry_instances = (uint16_t)(o[9] ? o[9] : 1),
                    .index_buffer = o[1],
                };
                if (!at_r_bound[2]) { [r4 setArgumentTable:at_r2 atStages:MTLRenderStageMesh]; at_r_bound[2] = 1; }
                if (!at_r_bound[3]) { [r4 setArgumentTable:at_r3 atStages:MTLRenderStageObject]; at_r_bound[3] = 1; }
                [at_r3 setAddress:M4_TLAB(gargs, sizeof(gargs)) atIndex:4];
                if (!reuse_args || !has_info || memcmp(&last_info, &info, sizeof(info))) {
                    uint64_t ia = M4_TLAB(&info, sizeof(info));
                    [at_r3 setAddress:ia atIndex:5];
                    [at_r2 setAddress:ia atIndex:5];
                    last_info = info;
                    has_info = true;
                }
                M4_MESH_DIRTY_WAR(1);
                u64 groups_x = (o[2] + vertices - 1) / vertices;
                [r4 drawMeshThreadgroups:MTLSizeMake((NSUInteger)groups_x, (NSUInteger)o[3], 1)
             threadsPerObjectThreadgroup:MTLSizeMake(vertices, 1, 1)
               threadsPerMeshThreadgroup:MTLSizeMake(prims, 1, 1)];
                ++size_draws;
                break;
            }
            case K_EXPAND_RECTS_INDIRECT: {
                if (len < 9 || !r4) { ok = 0; break; }
                if (rect_scratch && rect_offs && rect_seen < rect_expands) {
                    u64 rslot = o[0] & 0xffffffffu;
                    if (rslot < 25) {
                        vertex_slots[rslot] = NULL;
                        u64 stride = o[3] & 0xffffffffu;
                        [at_r0 setAddress:rect_scratch.gpuAddress + rect_offs[rect_seen++]
                          attributeStride:(NSUInteger)stride
                                  atIndex:(NSUInteger)(6 + rslot)];
                        rect_expanded_next = 1;
                    }
                }
                break;
            }
            case K_RESOLVE: {
                if (len != 7 || !o[0] || !o[3]) { ok = 0; break; }
                __unsafe_unretained id<MTLTexture> ms = OBJ(o[0]), one = OBJ(o[3]);
                if (ms.sampleCount < 2 || one.sampleCount != 1 || ms.pixelFormat != one.pixelFormat) { ok = 0; break; }
                M4_END_CE4();
                M4_END_R4();
                MTL4RenderPassDescriptor *rpd = [MTL4RenderPassDescriptor new];
                __unsafe_unretained MTLRenderPassColorAttachmentDescriptor *ra = rpd.colorAttachments[0];
                ra.texture = ms;
                ra.slice = (NSUInteger)o[1];
                ra.level = (NSUInteger)o[2];
                ra.loadAction = MTLLoadActionLoad;
                ra.storeAction = MTLStoreActionStoreAndMultisampleResolve;
                ra.resolveTexture = one;
                ra.resolveSlice = (NSUInteger)o[4];
                ra.resolveLevel = (NSUInteger)o[5];
                M4_SAMPLE_BEGIN(1u << NSM_RENDER);
                id<MTL4RenderCommandEncoder> renc = [cb4 renderCommandEncoderWithDescriptor:rpd];
                if (!renc) { ok = 0; break; }
                [renc waitForFence:mtl4_fence beforeEncoderStages:M4_ALL_RENDER];
                if (mtl4_rfence_armed) [renc waitForFence:mtl4_rfence beforeEncoderStages:M4_ALL_RENDER];
                if (mtl4_need_queue_bar || atomic_exchange(&mtl4_post_fault_bar, 0)) {
                    [renc barrierAfterQueueStages:MTLStageAll beforeStages:M4_ALL_RENDER
                                visibilityOptions:MTL4VisibilityOptionDevice | MTL4VisibilityOptionResourceAlias];
                    mtl4_need_queue_bar = 0;
                }
                [renc updateFence:mtl4_fence afterEncoderStages:M4_ALL_RENDER];
                [renc endEncoding];
                M4_SAMPLE_END();
                mtl4_rfence_armed = 0;
                mtl4_last_was_render = 0;
                break;
            }
            case K_CLEAR_RECT: {
                if (len != 10 || !o[0] || o[4] > 2) { ok = 0; break; }
                __unsafe_unretained id<MTLTexture> ct = OBJ(o[0]);
                if (o[2] >= ct.mipmapLevelCount) { ok = 0; break; }
                u64 cw = MAX(ct.width >> o[2], 1), ch = MAX(ct.height >> o[2], 1);
                u64 cx = o[5] & 0xffffffff, cy = o[5] >> 32, rw = o[6] & 0xffffffff, rh = o[6] >> 32;
                if (cx >= cw || cy >= ch || !rw || !rh) break;
                if (rw > cw - cx) rw = cw - cx;
                if (rh > ch - cy) rh = ch - cy;
                id<MTLRenderPipelineState> cp = clear_rect_pipeline(ct.pixelFormat, ct.sampleCount, o[4]);
                if (!cp) break;
                uint32_t cv[4] = { (uint32_t)o[7], (uint32_t)(o[7] >> 32), (uint32_t)o[8], (uint32_t)(o[8] >> 32) };
                uint64_t cv_gpu = M4_TLAB(cv, sizeof(cv));
                M4_END_CE4();
                M4_END_R4();
                for (u64 cs = 0; cs < (o[3] ? o[3] : 1); cs++) {
                    MTL4RenderPassDescriptor *rpd = [MTL4RenderPassDescriptor new];
                    __unsafe_unretained MTLRenderPassColorAttachmentDescriptor *ra = rpd.colorAttachments[0];
                    ra.texture = ct;
                    ra.level = (NSUInteger)o[2];
                    if (ct.textureType == MTLTextureType3D) ra.depthPlane = (NSUInteger)(o[1] + cs);
                    else ra.slice = (NSUInteger)(o[1] + cs);
                    ra.loadAction = MTLLoadActionLoad;
                    ra.storeAction = MTLStoreActionStore;
                    M4_SAMPLE_BEGIN(1u << NSM_RENDER);
                    id<MTL4RenderCommandEncoder> renc = [cb4 renderCommandEncoderWithDescriptor:rpd];
                    if (!renc) { ok = 0; break; }
                    [renc waitForFence:mtl4_fence beforeEncoderStages:M4_ALL_RENDER];
                    if (mtl4_rfence_armed) [renc waitForFence:mtl4_rfence beforeEncoderStages:M4_ALL_RENDER];
                    if (mtl4_need_queue_bar || atomic_exchange(&mtl4_post_fault_bar, 0)) {
                        [renc barrierAfterQueueStages:MTLStageAll beforeStages:M4_ALL_RENDER
                                    visibilityOptions:MTL4VisibilityOptionDevice | MTL4VisibilityOptionResourceAlias];
                        mtl4_need_queue_bar = 0;
                    }
                    [renc setRenderPipelineState:cp];
                    [renc setScissorRect:(MTLScissorRect){ (NSUInteger)cx, (NSUInteger)cy, (NSUInteger)rw, (NSUInteger)rh }];
                    [at_clear setAddress:cv_gpu atIndex:0];
                    [renc setArgumentTable:at_clear atStages:MTLRenderStageFragment];
                    [renc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                    [renc updateFence:mtl4_fence afterEncoderStages:M4_ALL_RENDER];
                    [renc endEncoding];
                    M4_SAMPLE_END();
                    mtl4_rfence_armed = 0;
                    mtl4_last_was_render = 0;
                }
                break;
            }
            case K_SYNC_DEPTH: {
                if (len != 6 || !o[1] || !o[2] || !o[3] || !o[4]) { ok = 0; break; }
                u64 mode = o[0], sw = o[3], sh = o[4];
                __unsafe_unretained id<MTLTexture> sv = OBJ(o[1]), dv = OBJ(o[2]);
                // The 3 or 6 shadow slices share no pixels. Retain the two
                // outer device barriers. A barrier or incomplete run between
                // slices disqualifies the batch before opening the encoder.
                if (mode == 1 && depth_reverse && !r4 && !sample_plan.rate &&
                    !gt_level && !rt_split && alias_vis && sv.parentTexture && dv.parentTexture) {
                    id<MTLTexture> depth = sv.parentTexture, twin = dv.parentTexture;
                    unsigned layers = native_shadow_read_run(w + at, a->words - at, depth, twin);
                    id<MTLComputePipelineState> sp = layers ? native_shadow_read_pipeline() : nil;
                    if (sp) {
                        M4_PREP_DISPATCH();
                        if (!ok) break;
                        if (compute_dirty)
                            [ce4 barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                                         visibilityOptions:MTL4VisibilityOptionDevice];
                        [ce4 setComputePipelineState:sp];
                        M4_RESET_C();
                        [at_c setTexture:depth.gpuResourceID atIndex:0];
                        [at_c setTexture:twin.gpuResourceID atIndex:1];
                        [ce4 dispatchThreads:MTLSizeMake(sw,sh,layers) threadsPerThreadgroup:MTLSizeMake(16,8,1)];
                        [ce4 barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                                     visibilityOptions:MTL4VisibilityOptionDevice];
                        ce4_stages_dirty |= MTLStageDispatch;
                        compute_dirty = 0;
                        ++rt_totals.shadow_reads;
                        static int noted;
                        if (!noted) { noted = 1; fprintf(stderr, "winmac_metal: shadow array read active\n"); }
                        at += (layers - 1) * 6;
                        break;
                    }
                }
                if (mode == 1 || mode == 3 || mode == 5) {
                    id<MTLComputePipelineState> sp = nil;
                    int dual = 0;
                    if (mode != 5 && read_pair && !r4 && !sample_plan.rate && !gt_level && !rt_split &&
                        alias_vis && native_read_pair_ok(w + at, a->words - at)) {
                        if (depth_dual && native_depth_dual_shape(mode, sw, sh)) {
                            sp = native_depth_dual_pipeline();
                            dual = sp != nil;
                        }
                        if (!sp) sp = native_read_pair_pipeline(mode == 3);
                    }
                    const int paired = sp != nil;
                    if (!paired) sp = sync_depth_pipeline(mode == 1 ? 1 : (mode == 3 ? 2 : 3));
                    if (!sp) break;
                    M4_PREP_DISPATCH();
                    if (!ok) break;
                    if (compute_dirty) {
                        [ce4 barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                                     visibilityOptions:MTL4VisibilityOptionDevice];
                    }
                    [ce4 setComputePipelineState:sp];
                    M4_RESET_C();
                    [at_c setTexture:sv.gpuResourceID atIndex:0];
                    [at_c setTexture:dv.gpuResourceID atIndex:1];
                    if (paired) {
                        __unsafe_unretained id<MTLTexture> stencilView = OBJ(w[at + 8]), stencilOut = OBJ(w[at + 9]);
                        [at_c setTexture:stencilView.gpuResourceID atIndex:2];
                        [at_c setTexture:stencilOut.gpuResourceID atIndex:3];
                        [ce4 dispatchThreads:MTLSizeMake(dual ? sw / 2 : sw, sh, 1) threadsPerThreadgroup:MTLSizeMake(16, 8, 1)];
                        static unsigned noted;
                        if (dual && !(noted & 1u)) {
                            noted |= 1u;
                            fprintf(stderr,"winmac_metal: depth dual active %llux%llu\n",
                                    (unsigned long long)sw, (unsigned long long)sh);
                        }
                        if (!(noted & (1u << mode))) {
                            noted |= 1u << mode;
                            fprintf(stderr,"winmac_metal: depth read pair active mode=%u\n",(unsigned)mode);
                        }
                        at += 6;
                    } else {
                        [ce4 dispatchThreadgroups:MTLSizeMake((NSUInteger)((sw + 7) / 8), (NSUInteger)((sh + 7) / 8), 1)
                            threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
                    }
                    [ce4 barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                                 visibilityOptions:MTL4VisibilityOptionDevice];
                    ce4_stages_dirty |= MTLStageDispatch;
                    compute_dirty = 0;
                } else if (mode == 0 || mode == 2 || mode == 4) {
                    id<MTLTexture> st = sv.parentTexture ?: sv;
                    NSUInteger sl = sv.parentRelativeLevel, ss = sv.parentRelativeSlice;
                    id<MTLTexture> dt = dv.parentTexture ?: dv;
                    NSUInteger dl = dv.parentRelativeLevel, ds = dv.parentRelativeSlice;
                    MTLPixelFormat dfmt = dt.pixelFormat;
                    MTLBlitOption bopt = MTLBlitOptionNone;
                    if (dfmt == MTLPixelFormatDepth32Float_Stencil8) {
                        bopt = (mode == 4) ? MTLBlitOptionStencilFromDepthStencil : MTLBlitOptionDepthFromDepthStencil;
                    }
                    // Only complete, non-aliased mode-0 copies. Preserve every
                    // original command on failure or diagnostic submissions.
                    if (mode == 0 && depth_direct && !r4 && !sample_plan.rate && !gt_level && !rt_split && alias_vis) {
                        int route = native_depth_route(w + at, a->words - at, st, dt);
                        id<MTLDepthStencilState> ds = nil;
                        id<MTL4ArgumentTable> table = nil;
                        id<MTLTexture> stencil = route == NATIVE_D32S8 && depth_pair ?
                            native_pair_stencil(w + at, a->words - at, dt) : nil;
                        id<MTLRenderPipelineState> pipe = stencil ? native_pair_pipeline(&ds, &table) : nil;
                        const int paired = pipe != nil;
                        if (!paired && route >= 0) pipe = native_depth_pipeline(route, &ds, &table);
                        if (pipe) {
                            NSUInteger layers = st.arrayLength;
                            MTL4RenderPassDescriptor *pass = [MTL4RenderPassDescriptor new];
                            pass.renderTargetWidth = st.width;
                            pass.renderTargetHeight = st.height;
                            pass.renderTargetArrayLength = layers;
                            pass.depthAttachment.texture = dt;
                            pass.depthAttachment.loadAction = MTLLoadActionDontCare;
                            pass.depthAttachment.storeAction = MTLStoreActionStore;
                            if (route == NATIVE_D32S8) {
                                pass.stencilAttachment.texture = dt;
                                pass.stencilAttachment.loadAction = paired ? MTLLoadActionDontCare : MTLLoadActionLoad;
                                pass.stencilAttachment.storeAction = MTLStoreActionStore;
                            }
                            // The next standalone pass overwrites every byte.
                            // Keep both encoders, every fence, queue barrier and
                            // alias transition. Skip only the dead draw and stores.
                            const u64 next = at + (paired ? 12 : 6 * layers);
                            const int overwritten = depth_drop_clear && (route != NATIVE_D32S8 || paired) &&
                                native_depth_clear_after(w + next, a->words - next, (uintptr_t)(__bridge void *)dt,
                                                         st.width, st.height, layers, paired) &&
                                !mfx_fg_enabled && !fg_pass_capture_enabled() && !capture && !gt4_heap &&
                                (!dt.heap || (dt.heap.type == MTLHeapTypeAutomatic && !dt.isAliasable));
                            if (overwritten) {
                                pass.depthAttachment.storeAction = MTLStoreActionDontCare;
                                if (paired) pass.stencilAttachment.storeAction = MTLStoreActionDontCare;
                            }
                            M4_END_CE4();
                            id<MTL4RenderCommandEncoder> enc = [cb4 renderCommandEncoderWithDescriptor:pass];
                            if (enc) {
                                [enc waitForFence:mtl4_fence beforeEncoderStages:M4_ALL_RENDER];
                                if (mtl4_rfence_armed) [enc waitForFence:mtl4_rfence beforeEncoderStages:M4_ALL_RENDER];
                                [enc barrierAfterQueueStages:MTLStageAll beforeStages:M4_ALL_RENDER
                                           visibilityOptions:MTL4VisibilityOptionDevice | MTL4VisibilityOptionResourceAlias];
                                if (!overwritten) {
                                    [enc setRenderPipelineState:pipe];
                                    [enc setDepthStencilState:ds];
                                    [table setTexture:st.gpuResourceID atIndex:0];
                                    if (paired) [table setTexture:stencil.gpuResourceID atIndex:1];
                                    [enc setArgumentTable:table atStages:MTLRenderStageFragment];
                                    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:layers];
                                } else {
                                    static unsigned dropped;
                                    if (!(dropped & (1u << route))) {
                                        dropped |= 1u << route;
                                        fprintf(stderr,"winmac_metal: depth before full clear elided route=%d\n",route);
                                    }
                                }
                                [enc updateFence:mtl4_fence afterEncoderStages:M4_ALL_RENDER];
                                [enc endEncoding];
                                mtl4_last_was_render = mtl4_rfence_armed = 0;
                                mtl4_alias_due_render = mtl4_alias_due_pass = 1;
                                if (!overwritten) {
                                    if (route == NATIVE_D32S8) ++rt_totals.depth32;
                                    else ++rt_totals.depth16;
                                }
                                static unsigned announced;
                                if (!overwritten && !(announced & (1u << route))) {
                                    announced |= 1u << route;
                                    fprintf(stderr, "winmac_metal: direct depth route=%d layers=%lu\n", route, (unsigned long)layers);
                                }
                                // Consume mode 4 only after successful encoding.
                                if (paired) {
                                    if (!overwritten && !(announced & 8u)) {
                                        announced |= 8u;
                                        fprintf(stderr,"winmac_metal: depth pair active\n");
                                    }
                                    at += 6;
                                } else at += (layers - 1) * 6;
                                break;
                            }
                        }
                    }
                    if (mode == 0 && dfmt != MTLPixelFormatDepth16Unorm) {
                        id<MTLComputePipelineState> sp = sync_depth_pipeline(0);
                        u64 bpr = ((sw * 4ull) + 255ull) & ~255ull;
                        u64 bytes = bpr * sh;
                        id<MTLBuffer> sbuf = sync_depth_scratch_buf(bytes, &cb_retain);
                        if (!sp || !sbuf) break;
                        uint32_t stride_u32 = (uint32_t)(bpr / 4ull);
                        M4_PREP_DISPATCH();
                        if (!ok) break;
                        if (compute_dirty) {
                            [ce4 barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                                         visibilityOptions:MTL4VisibilityOptionDevice];
                        }
                        [ce4 setComputePipelineState:sp];
                        M4_RESET_C();
                        [at_c setTexture:sv.gpuResourceID atIndex:0];
                        [at_c setAddress:sbuf.gpuAddress atIndex:0];
                        [at_c setAddress:M4_TLAB(&stride_u32, sizeof(stride_u32)) atIndex:1];
                        [ce4 dispatchThreadgroups:MTLSizeMake((NSUInteger)((sw + 7) / 8), (NSUInteger)((sh + 7) / 8), 1)
                            threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
                        ce4_stages_dirty |= MTLStageDispatch;
                        M4_PREP_BLIT();
                        if (!ok) break;
                        [ce4 copyFromBuffer:sbuf sourceOffset:0 sourceBytesPerRow:(NSUInteger)bpr sourceBytesPerImage:(NSUInteger)bytes
                                 sourceSize:MTLSizeMake((NSUInteger)sw, (NSUInteger)sh, 1)
                                  toTexture:dt destinationSlice:ds destinationLevel:dl
                          destinationOrigin:MTLOriginMake(0, 0, 0) options:bopt];
                        ce4_stages_dirty |= MTLStageBlit;
                        blit_untracked = 1;
                    } else {
                        u64 bpp = (mode == 0) ? 2 : (mode == 2 ? 4 : 1);
                        u64 bpr = ((sw * bpp) + 255ull) & ~255ull;
                        u64 bytes = bpr * sh;
                        id<MTLBuffer> sbuf = sync_depth_scratch_buf(bytes, &cb_retain);
                        if (!sbuf) break;
                        M4_PREP_BLIT();
                        if (!ok) break;
                        if (ce4_stages_dirty & MTLStageBlit) M4_BLIT_BARRIER();
                        [ce4 copyFromTexture:st sourceSlice:ss sourceLevel:sl
                                sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake((NSUInteger)sw, (NSUInteger)sh, 1)
                                    toBuffer:sbuf destinationOffset:0
                      destinationBytesPerRow:(NSUInteger)bpr destinationBytesPerImage:(NSUInteger)bytes];
                        M4_BLIT_BARRIER();
                        [ce4 copyFromBuffer:sbuf sourceOffset:0 sourceBytesPerRow:(NSUInteger)bpr sourceBytesPerImage:(NSUInteger)bytes
                                 sourceSize:MTLSizeMake((NSUInteger)sw, (NSUInteger)sh, 1)
                                  toTexture:dt destinationSlice:ds destinationLevel:dl
                          destinationOrigin:MTLOriginMake(0, 0, 0) options:bopt];
                        ce4_stages_dirty |= MTLStageBlit;
                        blit_untracked = 1;
                    }
                }
                break;
            }
            case K_AMBIENT: {
                if (len != 10) { ok = 0; break; }
                __unsafe_unretained id<MTLComputePipelineState> ap = ambient_pipeline(o[0]);
                if (!ap || !ambient_cells || !ambient_points || !o[4] || !o[5] || !o[6]) break;
                bool store_depth = ambient_depth && o[0] == 3 && o[2] && o[4] == 20 && o[5] == 45 && o[6] == 1;
                bool use_depth = o[0] == 4 && depth_gather && o == depth_gather + 10
                    && o[2] == depth_gather[2] && o[8] && o[8] == depth_gather[8]
                    && !memcmp((const void *)(uintptr_t)o[7], (const void *)(uintptr_t)depth_gather[7], (size_t)o[8]);
                depth_gather = store_depth ? o : NULL;
                if (store_depth) ap = cached_gather;
                if (use_depth) ap = cached_raise;
                static const MTLSize tgs[8] = {
                    {8, 4, 1}, {1, 1, 1}, {8, 4, 1}, {8, 2, 1}, {8, 8, 1}, {8, 8, 2}, {8, 8, 1}, {8, 8, 1}
                };
                MTLSize groups = MTLSizeMake((NSUInteger)o[4], (NSUInteger)o[5], (NSUInteger)o[6]);
                MTLSize threads = tgs[o[0]];
                if (use_depth && cached_raise_threads.width) {
                    threads = cached_raise_threads;
                    groups.width = (groups.width * 8 + threads.width - 1) / threads.width;
                    groups.height = (groups.height * 8 + threads.height - 1) / threads.height;
                } else if (o[0] == 4 && ambient_large_groups) {
                    groups.width = (groups.width + 3) / 4;
                    groups.height = (groups.height + 3) / 4;
                    threads = MTLSizeMake(32, 32, 1);
                }
                // `WINMAC_METAL_AMBIENT_SMOOTH`: the shade first, into a texture of its own; ambient_raise reads it smoothed.
                id<MTLTexture> opened = nil;
                if (o[0] == 4 && ambient_open && o[1] && o[2]) {
                    __unsafe_unretained id<MTLTexture> lit = OBJ(o[1]);
                    if (!cb_retain) cb_retain = [NSMutableArray new];
                    opened = mfx_ensure_private_tex(&ambient_open_tex, &ambient_open_w, &ambient_open_h, &ambient_open_fmt, &ambient_open_usage,
                        lit.width, lit.height, MTLPixelFormatR8Unorm, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, cb_retain);
                    if (opened) { // its groups are the plain ones: the limits of the larger were asked of the other pipelines
                        ap = use_depth ? smooth_cached_raise : smooth_raise;
                        threads = tgs[4]; groups = MTLSizeMake((NSUInteger)o[4], (NSUInteger)o[5], 1);
                    }
                }
                M4_GT_OWN(GT_AMBIENT + o[0]);
                M4_PREP_DISPATCH();
                if (!ok) break;
                M4_GT_OWNED(GT_AMBIENT + o[0]);
                if (opened) {
                    if (compute_dirty) {
                        [ce4 barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                                     visibilityOptions:MTL4VisibilityOptionDevice];
                    }
                    [ce4 setComputePipelineState:ambient_open];
                    M4_RESET_C();
                    [at_c setAddress:ambient_cells.gpuAddress atIndex:0];
                    [at_c setAddress:M4_TLAB((const void *)(uintptr_t)o[7], o[8]) atIndex:2];
                    [at_c setTexture:((id<MTLTexture>)OBJ(o[1])).gpuResourceID atIndex:0];
                    [at_c setTexture:((id<MTLTexture>)OBJ(o[2])).gpuResourceID atIndex:1];
                    [at_c setTexture:opened.gpuResourceID atIndex:3];
                    [ce4 dispatchThreadgroups:MTLSizeMake((opened.width + 7) / 8, (opened.height + 7) / 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
                    compute_dirty = 1;
                }
                if (compute_dirty) {
                    [ce4 barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                                 visibilityOptions:MTL4VisibilityOptionDevice];
                }
                [ce4 setComputePipelineState:ap];
                M4_RESET_C();
                [at_c setAddress:ambient_cells.gpuAddress atIndex:0];
                [at_c setAddress:ambient_points.gpuAddress atIndex:1];
                [at_c setAddress:M4_TLAB((const void *)(uintptr_t)o[7], o[8]) atIndex:2];
                if (ambient_unroll_ao && o[0] == 4) {
                    const float spiral[2] = { 2.399963f, 12.0f };
                    [at_c setAddress:M4_TLAB(spiral, sizeof(spiral)) atIndex:4];
                }
                if (store_depth || use_depth) [at_c setAddress:ambient_depth.gpuAddress atIndex:3];
                if (o[1]) [at_c setTexture:((id<MTLTexture>)OBJ(o[1])).gpuResourceID atIndex:0];
                if (o[2]) [at_c setTexture:((id<MTLTexture>)OBJ(o[2])).gpuResourceID atIndex:1];
                if (o[3]) [at_c setTexture:((id<MTLTexture>)OBJ(o[3])).gpuResourceID atIndex:2];
                if (opened) [at_c setTexture:opened.gpuResourceID atIndex:3];
                [ce4 dispatchThreadgroups:groups threadsPerThreadgroup:threads];
                [ce4 barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                             visibilityOptions:MTL4VisibilityOptionDevice];
                ce4_stages_dirty |= MTLStageDispatch;
                compute_dirty = 0;
                break;
            }
            case K_CLEAR_UAV: {
                if (profile_cpu) atomic_fetch_add(&cmd_clearuav, 1);
                if (len != 8) { ok = 0; break; }
                if (compact && o[0] == 10) ++batch.scaled;
                if (compact) at += native_duplicate_clear_words(w+at, a->words-at, &batch.clear);
                FP_COUNT(o[1] | 6);
                u64 mode = o[0];
                id<MTLComputePipelineState> cp = mode <= 10 ? clear_uav_pipeline(mode) : nil;
                if (!cp || !o[1]) break;
                struct clear_uav_args ca = {
                    { (uint32_t)o[5], (uint32_t)(o[5] >> 32), (uint32_t)o[6], (uint32_t)(o[6] >> 32) },
                    (uint32_t)o[2], (uint32_t)(o[2] >> 32),
                    (uint32_t)o[3], (uint32_t)(o[3] >> 32),
                    (uint32_t)o[4], (uint32_t)(o[3] >> 32)
                };
                if (mode == 0) {
                    if (!ca.w) break;
                    M4_PREP_DISPATCH();
                    if (!ok) break;
                    if (compute_dirty) {
                        [ce4 barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                                     visibilityOptions:MTL4VisibilityOptionDevice];
                    }
                    const uint64_t addr = ((id<MTLBuffer>)OBJ(o[1])).gpuAddress + o[2];
                    if (compact && ca.w >= 4096) {
                        id<MTLComputePipelineState> wide = clear_uav_pipeline(11);
                        if (wide && m4_clear_vector(addr, &ca)) cp = wide;
                    }
                    [ce4 setComputePipelineState:cp];
                    M4_RESET_C();
                    [at_c setAddress:addr atIndex:0];
                    [at_c setAddress:M4_TLAB(&ca, sizeof(ca)) atIndex:1];
                    [ce4 dispatchThreadgroups:MTLSizeMake((NSUInteger)((ca.w + 63) / 64), 1, 1)
                        threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                    // Preserve buffer-to-typed-texture coherence for aliased buffer clears.
                    [ce4 barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                                 visibilityOptions:MTL4VisibilityOptionDevice | MTL4VisibilityOptionResourceAlias];
                    ce4_stages_dirty |= MTLStageDispatch;
                    compute_dirty = 1;
                } else if (mode <= 10) {
                    if (!ca.w || !ca.h) break;
                    u64 z = (mode >= 4) ? (ca.slices ? ca.slices : 1) : 1;
                    M4_PREP_DISPATCH();
                    if (!ok) break;
                    if (compute_dirty) {
                        [ce4 barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                                     visibilityOptions:MTL4VisibilityOptionDevice];
                    }
                    [ce4 setComputePipelineState:cp];
                    M4_RESET_C();
                    [at_c setTexture:((id<MTLTexture>)OBJ(o[1])).gpuResourceID atIndex:0];
                    [at_c setAddress:M4_TLAB(&ca, sizeof(ca)) atIndex:0];
                    // Large typed texture clears use one independent write per grid point.
                    // Keep 3D clears, read-modify-write scaling, small jobs and diagnostics unchanged.
                    if (rt_batch && !gt_level && !rt_split && mode <= 6 && ca.w >= 16 && ca.h >= 16 &&
                        (uint64_t)ca.w * ca.h >= 262144 && cp.threadExecutionWidth == 32 &&
                        cp.maxTotalThreadsPerThreadgroup >= 256) {
                        [ce4 dispatchThreads:MTLSizeMake(ca.w, ca.h, (NSUInteger)z)
                            threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
                    } else {
                        [ce4 dispatchThreadgroups:MTLSizeMake((NSUInteger)((ca.w + 7) / 8), (NSUInteger)((ca.h + 7) / 8), (NSUInteger)z)
                            threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
                    }
                    ce4_stages_dirty |= MTLStageDispatch;
                    compute_dirty = 1;
                }
                break;
            }
            case K_BUILD_BOTTOM: {
                if (len < 6 || len != 6 + o[3] * RT_GEOMETRY_WORDS || !o[0] || !o[3] || !rt_scratch) { ok = 0; break; }
                if (cur_trail) cur_trail->rt_ops++;
                u64 rt_need = (o[2] + 255ull) & ~255ull;
                if (rt_scratch_used + rt_need > rt_scratch.length) {
                    M4_END_CE4();
                    rt_scratch_used = 0;
                }
                u64 rt_at = rt_scratch_used;
                rt_scratch_used += rt_need;
                u64 build_tag = (o[1] & 0x100) ? GT_ACCEL + 1 : GT_ACCEL;
                M4_GT_OWN(build_tag);
                M4_PREP_ACCEL();
                if (!ok) break;
                M4_GT_OWNED(build_tag);
                int acc_haz = acc_has_tlas;
                if (!acc_haz) {
                    for (int i = 0; i < acc_n; i++) {
                        if (acc_dst[i] == o[0] || acc_src[i] == o[0] || (rt_at < acc_se[i] && acc_sb[i] < rt_at + rt_need)) { acc_haz = 1; break; }
                    }
                }
                if (acc_haz || acc_n >= 256) {
                    [ce4 barrierAfterEncoderStages:MTLStageAccelerationStructure
                               beforeEncoderStages:MTLStageAccelerationStructure
                                 visibilityOptions:MTL4VisibilityOptionDevice];
                    acc_n = 0;
                    acc_has_blas = 0;
                    acc_has_tlas = 0;
                }
                MTL4PrimitiveAccelerationStructureDescriptor *desc = rt_bottom4(o + 5, o[3], o[1], o[4]);
                MTL4BufferRange srange = MTL4BufferRangeMake(rt_scratch.gpuAddress + rt_at, rt_need);
                if (o[1] & 0x100) {
                    [ce4 refitAccelerationStructure:OBJ(o[0]) descriptor:desc destination:nil
                                      scratchBuffer:srange options:MTLAccelerationStructureRefitOptionVertexData];
                } else {
                    [ce4 buildAccelerationStructure:OBJ(o[0]) descriptor:desc scratchBuffer:srange];
                }
                acc_dst[acc_n] = o[0]; acc_src[acc_n] = 0; acc_sb[acc_n] = rt_at; acc_se[acc_n] = rt_at + rt_need; acc_n++;
                acc_has_blas = 1;
                ce4_stages_dirty |= MTLStageAccelerationStructure;
                if (++blas_cb_count >= 128) {
                    M4_FLUSH_MID_CB(0);
                    rt_scratch_used = 0;
                }
                break;
            }
            case K_BUILD_TOP: {
                if (len != 9 || !o[0] || !o[3] || !o[5] || !rt_scratch) { ok = 0; break; }
                if (cur_trail) cur_trail->rt_ops++;
                u64 rt_need = (o[2] + 255ull) & ~255ull;
                if (rt_scratch_used + rt_need > rt_scratch.length) {
                    M4_END_CE4();
                    rt_scratch_used = 0;
                }
                u64 rt_at = rt_scratch_used;
                rt_scratch_used += rt_need;
                u64 top_tag = (o[1] & 0x100) ? GT_ACCEL + 3 : GT_ACCEL + 2;
                M4_GT_OWN(top_tag);
                M4_PREP_ACCEL();
                if (!ok) break;
                M4_GT_OWNED(top_tag);
                // TLAS reads previously built BLASes; barrier after BLAS builds/copies or overlapping TLAS destination/scratch.
                int top_haz = acc_has_blas;
                if (!top_haz) {
                    for (int i = 0; i < acc_n; i++) {
                        if (acc_dst[i] == o[0] || acc_src[i] == o[0] || (rt_at < acc_se[i] && acc_sb[i] < rt_at + rt_need)) {
                            top_haz = 1; break;
                        }
                    }
                }
                if ((top_haz || acc_n >= 256) && (ce4_stages_dirty & MTLStageAccelerationStructure)) {
                    [ce4 barrierAfterEncoderStages:MTLStageAccelerationStructure
                               beforeEncoderStages:MTLStageAccelerationStructure
                                 visibilityOptions:MTL4VisibilityOptionDevice];
                    acc_n = 0;
                    acc_has_blas = 0;
                    acc_has_tlas = 0;
                }
                MTL4IndirectInstanceAccelerationStructureDescriptor *tdesc =
                    rt_top4(o[3], o[4], o[5], o[6], o[7], o[1] & 0xff);
                MTL4BufferRange tscratch = MTL4BufferRangeMake(rt_scratch.gpuAddress + rt_at, rt_need);
                // RT_REFIT, as for a bottom level: as many entries as it was built with, read again; the tree keeps its shape.
                if (o[1] & 0x100) {
                    [ce4 refitAccelerationStructure:OBJ(o[0]) descriptor:tdesc destination:nil scratchBuffer:tscratch];
                } else {
                    [ce4 buildAccelerationStructure:OBJ(o[0]) descriptor:tdesc scratchBuffer:tscratch];
                }
                if (acc_n < 256) {
                    acc_dst[acc_n] = o[0]; acc_src[acc_n] = 0; acc_sb[acc_n] = rt_at; acc_se[acc_n] = rt_at + rt_need; acc_n++;
                }
                acc_has_tlas = 1;
                ce4_stages_dirty |= MTLStageAccelerationStructure;
                break;
            }
            case K_RT_COPY: {
                if (len != 4 || !o[0] || !o[1] || o[0] == o[1]) { ok = 0; break; }
                if (cur_trail) cur_trail->rt_ops++;
                M4_GT_OWN(GT_ACCEL);
                M4_PREP_ACCEL();
                if (!ok) break;
                M4_GT_OWNED(GT_ACCEL);
                int copy_haz = acc_has_tlas;
                if (!copy_haz) {
                    for (int i = 0; i < acc_n; i++) {
                        if (acc_dst[i] == o[0] || acc_dst[i] == o[1] || acc_src[i] == o[0]) { copy_haz = 1; break; }
                    }
                }
                if (copy_haz || acc_n >= 256) {
                    [ce4 barrierAfterEncoderStages:MTLStageAccelerationStructure
                               beforeEncoderStages:MTLStageAccelerationStructure
                                 visibilityOptions:MTL4VisibilityOptionDevice];
                    acc_n = 0;
                    acc_has_blas = 0;
                    acc_has_tlas = 0;
                }
                if (o[2]) [ce4 copyAndCompactAccelerationStructure:OBJ(o[1]) toAccelerationStructure:OBJ(o[0])];
                else [ce4 copyAccelerationStructure:OBJ(o[1]) toAccelerationStructure:OBJ(o[0])];
                acc_dst[acc_n] = o[0]; acc_src[acc_n] = o[1]; acc_sb[acc_n] = 0; acc_se[acc_n] = 0; acc_n++;
                acc_has_blas = 1;
                ce4_stages_dirty |= MTLStageAccelerationStructure;
                break;
            }
            case K_RT_SIZE: {
                if (len != 4 || !o[0] || !o[1] || o[2] % 4 || o[2] + 4 > ((id<MTLBuffer>)OBJ(o[1])).length) { ok = 0; break; }
                if (!mtl4_rt_size_buf) { ok = 0; break; }
                M4_GT_OWN(GT_ACCEL);
                M4_PREP_ACCEL();
                if (!ok) break;
                if (mtl4_rt_size_off + 8 > MTL4_RT_SIZE_BUF_BYTES) {
                    M4_END_CE4();
                    mtl4_rt_size_off = 0;
                    M4_PREP_ACCEL();
                    if (!ok) break;
                }
                // Batch consecutive K_RT_SIZE commands so all compacted-size writes run in parallel
                // behind one Accel->Accel barrier, followed by one Accel->Blit barrier and parallel 4-byte copies.
                u64 avail = (MTL4_RT_SIZE_BUF_BYTES - mtl4_rt_size_off) / 8ull;
                if (avail > 256ull) avail = 256ull;
                u64 batch_n = 1;
                while (batch_n < avail && at + batch_n * 4ull < a->words) {
                    u64 nh = w[at + batch_n * 4ull];
                    if ((nh & 0xffff) != K_RT_SIZE || ((nh >> 16) & 0xffff) != 4) break;
                    const u64 *no = w + at + batch_n * 4ull + 1;
                    if (!no[0] || !no[1] || no[2] % 4 || no[2] + 4 > ((id<MTLBuffer>)OBJ(no[1])).length) break;
                    batch_n++;
                }
                if (ce4_stages_dirty & MTLStageAccelerationStructure) {
                    [ce4 barrierAfterEncoderStages:MTLStageAccelerationStructure
                               beforeEncoderStages:MTLStageAccelerationStructure
                                 visibilityOptions:MTL4VisibilityOptionDevice];
                    acc_n = 0;
                    acc_has_blas = 0;
                    acc_has_tlas = 0;
                }
                u64 base_sz_off = mtl4_rt_size_off;
                mtl4_rt_size_off += batch_n * 8ull;
                u64 sz_gpu = mtl4_rt_size_buf.gpuAddress;
                for (u64 bi = 0; bi < batch_n; bi++) {
                    const u64 *bo = w + at + bi * 4ull + 1;
                    [ce4 writeCompactedAccelerationStructureSize:OBJ(bo[0])
                                                        toBuffer:MTL4BufferRangeMake(sz_gpu + base_sz_off + bi * 8ull, 8)];
                }
                [ce4 barrierAfterEncoderStages:MTLStageAccelerationStructure
                           beforeEncoderStages:MTLStageBlit
                             visibilityOptions:MTL4VisibilityOptionDevice];
                for (u64 bi = 0; bi < batch_n; bi++) {
                    const u64 *bo = w + at + bi * 4ull + 1;
                    __unsafe_unretained id<MTLBuffer> db = OBJ(bo[1]);
                    u64 dlo = db.gpuAddress + bo[2], dhi = dlo + 4ull;
                    if (!blit_coal || blit_untracked || m4_buf_has_hazard(&m4_buf_st, dlo, dhi, 1)) {
                        if (ce4_stages_dirty & MTLStageBlit) M4_BLIT_BARRIER();
                    }
                    [ce4 copyFromBuffer:mtl4_rt_size_buf sourceOffset:(NSUInteger)(base_sz_off + bi * 8ull)
                               toBuffer:db destinationOffset:(NSUInteger)bo[2] size:4];
                    if (blit_coal) {
                        if (!m4_buf_record(&m4_buf_st, dlo, dhi, 1)) blit_untracked = 1;
                    }
                    ce4_stages_dirty |= MTLStageBlit;
                }
                at += (batch_n - 1ull) * 4ull;
                break;
            }
            case K_RT_VIEW: {
                if (len != 8 || !o[0]) { ok = 0; break; }
                id<MTLComputePipelineState> vp = rt_view_pipeline();
                uint32_t vw = (uint32_t)o[3], vh = (uint32_t)(o[3] >> 32);
                id<MTLTexture> vt = vp && vw && vh && vw <= 2048 && vh <= 2048 ? rt_view_texture(vw, vh, &cb_retain) : nil;
                if (!vt) break;
                struct rt_view_args va = {
                    as_float(o[4]), as_float(o[4] >> 32), as_float(o[5]), as_float(o[5] >> 32),
                    as_float(o[6]), as_float(o[6] >> 32), vw, vh
                };
                M4_GT_OWN(GT_VIEW);
                M4_PREP_DISPATCH();
                if (!ok) break;
                M4_GT_OWNED(GT_VIEW);
                if (compute_dirty) {
                    [ce4 barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                                 visibilityOptions:MTL4VisibilityOptionDevice];
                }
                [ce4 setComputePipelineState:vp];
                M4_RESET_C();
                [at_c setTexture:vt.gpuResourceID atIndex:0];
                [at_c setResource:((id<MTLAccelerationStructure>)OBJ(o[0])).gpuResourceID atBufferIndex:0];
                [at_c setAddress:M4_TLAB(&va, sizeof(va)) atIndex:1];
                __unsafe_unretained id<MTLBuffer> cbuf = o[1] ? OBJ(o[1]) : rt_view_counts;
                [at_c setAddress:cbuf.gpuAddress + (o[1] ? o[2] : 0) atIndex:2];
                [ce4 dispatchThreadgroups:MTLSizeMake((NSUInteger)((vw + 7) / 8), (NSUInteger)((vh + 7) / 8), 1)
                    threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
                [ce4 barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                             visibilityOptions:MTL4VisibilityOptionDevice];
                ce4_stages_dirty |= MTLStageDispatch;
                compute_dirty = 0;
                break;
            }
            case K_RT_DECODE: {
#ifdef WINMAC_HAVE_RT_DIAG
                if (len != 10 || o[0] > 4 || !o[1] || !o[3]) { ok = 0; break; }
#else
                if (len != 10 || o[0] > 1 || !o[1] || !o[3]) { ok = 0; break; }
#endif
                // Zero work needs no pipeline. Reject a nonrepresentable
                // count before pair rounding can turn UINT64_MAX into zero.
                if (!o[5]) break;
                if (o[5] > UINT32_MAX) { ok = 0; break; }
                __unsafe_unretained id<MTLBuffer> dsrc = OBJ(o[1]), dout = OBJ(o[3]);
                u64 dthreads = (o[0] == 0 || o[0] == 2) ? (o[5] + 1) / 2 : o[5];
#ifdef WINMAC_HAVE_RT_DIAG
                id<MTLBuffer> rdiag = rt_diag_buffer();
                if (!rdiag) { ok = 0; break; }
#endif
                u64 dat = o[2] & ~15ull;
                const u64 decode_bytes = dout.length;
                if (o[2] >= dsrc.length || o[4] % 4 || o[4] > decode_bytes ||
                    dthreads > (decode_bytes - o[4]) / 12) { ok = 0; break; }
                u64 dlimit = (o[8] && o[1] == o[8]) ? 0 : (dsrc.length - dat) / 4;
                if (!dlimit) {
                    u64 rk = atomic_fetch_add(&rt_emptied, 1);
                    if (rk < 20 || rk % 1000 == 0)
                        fprintf(stderr, "winmac_metal: a decode pass's title memory is no longer mapped: decoded as zeros (%llu so far)\n", rk + 1);
                }
                struct rt_decode_args da = {
                    (uint32_t)o[5], (uint32_t)o[6], (uint32_t)(o[2] & 15),
                    (uint32_t)(dlimit > 0x3fffffffull ? 0x3fffffffull : dlimit), (uint32_t)o[7]
                };
                // Plain indices only. Reuse the unused argument for an inclusive bound.
                // Unsigned wrap maps most == 0 (unlimited) to UINT32_MAX.
                if (o[0] == 2 || o[0] == 3) da.arg = da.most - 1u;
                M4_GT_OWN(GT_DECODE + o[0]);
                M4_PREP_DISPATCH();
                if (!ok) break;
                M4_GT_OWNED(GT_DECODE + o[0]);
#ifdef WINMAC_HAVE_RT_DIAG
                // Restrict lookahead to complete adjacent commands from one private
                // decode pass. A new pass key forces the normal pipeline transition
                // and barrier on either side, including singleton fallbacks.
                if (float3_on && rt_overlap && !gt_level && !rt_split && !dup_metrics &&
                    !capture && (o[0] == 2 || o[0] == 3) && a->words - at >= 20 &&
                    w[at+10] == header && w[at+11] == o[0] && w[at+14] == o[3]) {
                    NativeIndexWork tiles[NativeTileCapacity];
                    NativeIndexPlan plan = native_index_plan(w+at, a->words-at, dout.length, tiles, native_index_source);
                    __unsafe_unretained id<MTLComputePipelineState> tp =
                        plan.jobs >= 2 ? native_index_pipeline(device, (unsigned)o[0]-2) : nil;
                    if (tp) {
                        ++decode_totals.tile_batches;
                        decode_totals.tile_jobs += plan.jobs;
                        decode_totals.tile_multi += (plan.sources > 1);
                        decode_totals.plain += plan.jobs;
                        int reuse = rt_independent(&rt_run, GT_DECODE + 16 + o[0], o[3], o[4], plan.end, 0);
                        if (!reuse) {
                            if (compute_dirty)
                                [ce4 barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                                             visibilityOptions:MTL4VisibilityOptionDevice];
                            [ce4 setComputePipelineState:tp];
                            M4_RESET_C();
                        }
                        mtl4_rt_bind(at_c, rt_slots, rt_stats, reuse, 1, dout, 0);
                        [at_c setAddress:M4_TLAB(tiles, plan.groups*sizeof(*tiles)) atIndex:2];
                        mtl4_rt_bind(at_c, rt_slots, rt_stats, reuse, 3, rdiag, 0);
                        const unsigned ix_width = fit_index
                            ? native_index_trim(tiles,plan.groups,o[0]==3) : NativeTileTriangles;
                        [ce4 dispatchThreadgroups:MTLSizeMake(plan.groups, 1, 1)
                            threadsPerThreadgroup:MTLSizeMake(ix_width, 1, 1)];
                        if (compact) {
                            ix_groups+=plan.groups;
                            ix_bins[ix_width<=32?0:ix_width<=64?1:ix_width<=128?2:ix_width<=256?3:ix_width<512?4:5]+=plan.groups;
                            if (ix_width<NativeTileTriangles) {
                                if (!ix_runs) fprintf(stderr,"winmac_metal: index fit active width=%u\n",ix_width);
                                ++ix_runs;
                                ix_saved+=(NativeTileTriangles-ix_width)*plan.groups;
                            }
                        }
                        ce4_stages_dirty |= MTLStageDispatch;
                        compute_dirty = 1;
                        at += (plan.jobs-1) * 10;
                        break;
                    }
                }
#endif
                id<MTLComputePipelineState> dp = rt_decode_pipeline(o[0]);
                if (!dp) { ok = 0; break; }
                if (o[0] == 2 || o[0] == 3) ++decode_totals.plain;
                int independent = rt_overlap && rt_independent(&rt_run, GT_DECODE + o[0], o[3],
                    o[4], o[4] + 12 * dthreads, o[1] == o[3]);
                if (dup_metrics)
                    native_decode_note(&decode_recent, &decode_totals, o, da.limit, dthreads, independent);
                if (!independent) {
                    if (compute_dirty) {
                        [ce4 barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                                     visibilityOptions:MTL4VisibilityOptionDevice];
                    }
                    [ce4 setComputePipelineState:dp];
                    M4_RESET_C();
                }
                mtl4_rt_bind(at_c, rt_slots, rt_stats, independent, 0, dsrc, dat);
                mtl4_rt_bind(at_c, rt_slots, rt_stats, independent, 1, dout, o[4]);
                [at_c setAddress:M4_TLAB(&da, sizeof(da)) atIndex:2];
#ifdef WINMAC_HAVE_RT_DIAG
                mtl4_rt_bind(at_c, rt_slots, rt_stats, independent, 3, rdiag, 0);
#endif
                NSUInteger width = 64;
                if (float3_on && !gt_level && !rt_split && (o[0] == 2 || o[0] == 3))
                    width = m4_rt_index_group_size(dp, &rt_width[o[0]-2], dthreads);
                unsigned grid = 0;
                if (o[0] == 0 && dthreads > 64 && float3_on && rt_overlap && alias_vis &&
                    o[1]!=o[3] && o[1]!=o[8] && o[3]!=o[8] && dlimit &&
                    !gt_level && !rt_split && !dup_metrics && !capture && !sample_plan.rate)
                    grid = native_as_grid(dthreads, native_as_cap(dp));
                if (grid) {
                    ++batch.grid_calls;
                    batch.grid_padding += (64u - (dthreads & 63u)) & 63u;
                    [ce4 dispatchThreads:MTLSizeMake((NSUInteger)dthreads, 1, 1)
                        threadsPerThreadgroup:MTLSizeMake(grid, 1, 1)];
                } else {
                    [ce4 dispatchThreadgroups:MTLSizeMake((NSUInteger)((dthreads + width-1) / width), 1, 1)
                        threadsPerThreadgroup:MTLSizeMake(width, 1, 1)];
                }
                ce4_stages_dirty |= MTLStageDispatch;
                compute_dirty = 1;
                break;
            }
            case K_RT_POSITIONS: {
                if (len != 7 + RT_GEOMETRY_WORDS || !o[0]) { ok = 0; break; }
                const u64 *g = o + 6;
                u64 ptriangles = g[7];
                if (!ptriangles) break;
                if (!g[0] || !o[4] || o[4] > UINT32_MAX || o[2] > UINT32_MAX ||
                    o[3] > UINT32_MAX || ptriangles > UINT32_MAX ||
                    o[3] + ptriangles > (UINT32_MAX - o[2]) / 36u) { ok = 0; break; }
                id<MTLComputePipelineState> pp = nil;
                __unsafe_unretained id<MTLBuffer> pvb = OBJ(g[0]), pib = (g[6] && g[4]) ? OBJ(g[4]) : nil, ppool = OBJ(o[0]);
                if (o[1] % 16 || o[2] % 4 || o[1] > ppool.length || o[2] > ppool.length-o[1] ||
                    o[3] > (ppool.length-o[1]-o[2])/36 || ptriangles > (ppool.length-o[1]-o[2])/36-o[3]
                    || g[1] >= pvb.length || (pib && g[5] >= pib.length)) { ok = 0; break; }
                int pgone = o[5] && (g[0] == o[5] || (pib && g[4] == o[5]));
                u64 pvat = g[1] & ~15ull, piat = g[5] & ~15ull;
                u64 pvlimit = pgone ? 0 : (pvb.length - pvat) / 4;
                u64 pilimit = (pgone || !pib) ? 0 : (pib.length - piat) / 4;
                struct rt_positions_args pa = {
                    (uint32_t)ptriangles, (uint32_t)o[3], (uint32_t)o[2], (uint32_t)g[3], (uint32_t)g[2], (uint32_t)o[4],
                    (uint32_t)(g[1] & 15), (uint32_t)(pvlimit > 0x3fffffffull ? 0x3fffffffull : pvlimit),
                    g[6] == 0 ? 0u : (g[6] == 2 ? 4u : 2u),
                    (uint32_t)(g[5] & 15), (uint32_t)(pilimit > 0x3fffffffull ? 0x3fffffffull : pilimit), g[9] != 0
                };
                M4_GT_OWN(GT_POSITIONS);
                M4_PREP_DISPATCH();
                if (!ok) break;
                M4_GT_OWNED(GT_POSITIONS);
#ifdef WINMAC_HAVE_RT_DIAG
                // The caller keeps the pool private. Check source bounds and the
                // whole output interval before consuming any additional command.
                if (float3_on && rt_overlap && alias_vis && !gt_level && !rt_split &&
                    !dup_metrics && !capture && a->words-at >= 2*NativePosWords &&
                    w[at+NativePosWords] == header && w[at+NativePosWords+1] == o[0]) {
                    NativePositionTile tiles[NativePosCapacity];
                    NativePositionPlan plan = native_position_plan(w+at, a->words-at,
                        ppool.length, tiles, native_index_source);
                    __unsafe_unretained id<MTLComputePipelineState> tp =
                        plan.jobs >= 2 && tlab_ptr && tlab_gpu && tlab_used <= tlab_cap &&
                        plan.groups*sizeof(*tiles) <= tlab_cap - tlab_used ? native_position_pipeline(device) : nil;
                    if (tp) {
                        id<MTLBuffer> diag = rt_diag_buffer();
                        if (!diag) { ok = 0; break; }
                        int reuse = rt_independent(&rt_run, GT_POSITIONS, o[0], plan.lo, plan.hi, 0);
                        if (!reuse) {
                            if (compute_dirty)
                                [ce4 barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                                             visibilityOptions:MTL4VisibilityOptionDevice];
                            // Slots 0..2 are not written by a tiled run. Force the
                            // first later single dispatch to bind all its inputs.
                            memset(rt_slots, 0, 3*sizeof(*rt_slots));
                        }
                        // All source bounds, output disjointness and TLAB space have
                        // already been checked by native_position_plan and its caller.
                        NativePositionGrid grid = {plan.groups, native_position_width};
                        if (compact) {
                            pos_full+=plan.full;
                            pos_all+=plan.groups;
                            pos_tails+=plan.groups-plan.full;
                            pos_mixed+=plan.full && plan.full<plan.groups;
                            pos_ideal+=plan.segments*32u;
                        }
                        if (native_position_fit_on && grid.width == NativePosQuadWidth) {
                            if (native_position_fit_on == 4 && native_position_packed_pipeline)
                                grid=native_position_select(tiles,plan);
                            else if (native_position_fit_on == 3 && native_position_packed_pipeline)
                                grid=native_position_pack(tiles,plan.groups);
                            else if (native_position_fit_on == 2)
                                grid=native_position_fit(tiles,plan.groups,tlab_cap-tlab_used);
                            else grid=native_position_trim(tiles,plan.groups);
                        }
                        const int combined = grid.groups<plan.groups;
                        const int route = combined ? 4 : 3;
                        if (!reuse || last_fast_position != route) {
                            [ce4 setComputePipelineState:combined ? native_position_packed_pipeline : tp];
                            M4_RESET_C();
                        }
                        last_fast_position=route;
                        mtl4_rt_bind(at_c, rt_slots, rt_stats, reuse, 3, ppool, 0);
                        if (compact) {
                            const unsigned z=grid.width;
                            pos_groups+=grid.groups;
                            pos_bins[z<=32?0:z<=64?1:z<=128?2:z<=256?3:z<384?4:5]+=grid.groups;
                            if (combined) {
                                if (!packed_runs) fprintf(stderr,"winmac_metal: position pack active tiles=%u groups=%u width=%u\n",
                                    plan.groups,grid.groups,grid.width);
                                ++packed_runs;
                                packed_tiles+=plan.groups;
                                packed_groups+=grid.groups;
                                // Additional savings over the V23 trim, not the full-width base.
                                packed_saved+=(plan.groups-grid.groups)*grid.width;
                            }
                            if (grid.width < native_position_width) {
                                if (!fitted_runs) fprintf(stderr,"winmac_metal: position fit active width=%u\n",grid.width);
                                ++fitted_runs;
                                const unsigned baseline=combined ? plan.groups : grid.groups;
                                fitted_saved+=plan.groups*native_position_width-baseline*grid.width;
                                fitted_extra+=baseline-plan.groups;
                            }
                        }
                        // Packed leaders can reference every follower, even though
                        // there are fewer threadgroups. Never truncate the upload.
                        const unsigned uploaded = combined ? plan.groups : grid.groups;
                        [at_c setAddress:M4_TLAB(tiles, uploaded*sizeof(*tiles)) atIndex:4];
                        mtl4_rt_bind(at_c, rt_slots, rt_stats, reuse, 5, diag, 0);
                        [ce4 dispatchThreadgroups:MTLSizeMake(grid.groups, 1, 1)
                            threadsPerThreadgroup:MTLSizeMake(grid.width, 1, 1)];
                        ce4_stages_dirty |= MTLStageDispatch;
                        compute_dirty = 1;
                        rt_totals.position_jobs += plan.jobs;
                        ++rt_totals.position_runs;
                        native_position_account(&decode_totals, w+at, plan.jobs);
                        at += (plan.jobs-1)*NativePosWords;
                        break;
                    }
                }
#endif
                int independent = rt_overlap && rt_independent(&rt_run, GT_POSITIONS, o[0],
                    o[1] + o[2] + 36 * o[3], o[1] + o[2] + 36 * (o[3] + ptriangles),
                    g[0] == o[0] || g[4] == o[0] || g[9] == o[0]);
                int use_fast_position = 0;
#ifdef WINMAC_HAVE_RT_DIAG
                if (float3_on || dup_metrics) {
                    ++decode_totals.positions;
                    decode_totals.triangles += ptriangles;
                    if (native_float3_route(ptriangles, g[6]) && native_float3_eligible(o, pa.vlimit, pa.ilimit)) {
                        ++decode_totals.eligible;
                        decode_totals.eligible_triangles += ptriangles;
                        if (float3_on && !gt_level && !rt_split) {
                            // The CPU has proved the complete source range for this stride.
                            // Keep the original packed pipeline free of runtime format tests.
                            unsigned padded = (g[2] == 16);
                            id<MTLComputePipelineState> f3 = native_xyz_variant(device, padded);
                            if (f3) {
                                pp = f3;
                                use_fast_position = 1 + padded;
                                ++decode_totals.fast;
                                decode_totals.fast_triangles += ptriangles;
                                // Attribute actual small and large batches without another GPU query or log event.
                                if (ptriangles < 1536) {
                                    ++decode_totals.small;
                                    decode_totals.small_triangles += ptriangles;
                                } else if (ptriangles > 4096) {
                                    ++decode_totals.large;
                                    decode_totals.large_triangles += ptriangles;
                                }
                            }
                        }
                    }
                }
#endif
                if (!pp) pp = rt_positions_pipeline();
                if (!pp) { ok = 0; break; }
                if (!independent) {
                    if (compute_dirty) {
                        [ce4 barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                                     visibilityOptions:MTL4VisibilityOptionDevice];
                    }
                }
                // Keep the original range dependency and all six bindings.
                // A different specialization only needs a pipeline switch.
                if (!independent || last_fast_position != use_fast_position) {
                    [ce4 setComputePipelineState:pp];
                    M4_RESET_C();
                }
                last_fast_position = use_fast_position;
#ifdef WINMAC_HAVE_RT_DIAG
                id<MTLBuffer> rdiag = rt_diag_buffer();
                if (!rdiag) { ok = 0; break; }
#endif
                mtl4_rt_bind(at_c, rt_slots, rt_stats, independent, 0, pvb, pvat);
                mtl4_rt_bind(at_c, rt_slots, rt_stats, independent, 1, pib ?: pvb, pib ? piat : pvat);
                mtl4_rt_bind(at_c, rt_slots, rt_stats, independent, 2, g[9] ? OBJ(g[9]) : pvb, g[9] ? g[10] : pvat);
                mtl4_rt_bind(at_c, rt_slots, rt_stats, independent, 3, ppool, o[1]);
                [at_c setAddress:M4_TLAB(&pa, sizeof(pa)) atIndex:4];
#ifdef WINMAC_HAVE_RT_DIAG
                mtl4_rt_bind(at_c, rt_slots, rt_stats, independent, 5, rdiag, 0);
#endif
                NSUInteger width = 64;
                if (float3_on && !gt_level && !rt_split)
                    width = m4_rt_group_size(pp, &rt_width[2+use_fast_position], use_fast_position ? 1024 : 512, ptriangles);
                [ce4 dispatchThreadgroups:MTLSizeMake((NSUInteger)((ptriangles + width-1) / width), 1, 1)
                    threadsPerThreadgroup:MTLSizeMake(width, 1, 1)];
                ce4_stages_dirty |= MTLStageDispatch;
                compute_dirty = 1;
                break;
            }
            case K_RAIN_RESOLVE: {
                // WINMAC_RAIN_LAYER (wire-overlay.h): the layer of the raindrops over the upscaled output.
                if (len != 9) { ok = 0; break; }
                id<MTLTexture> layer_tex = o[0] ? OBJ(o[0]) : nil;
                id<MTLTexture> dst_tex = o[1] ? OBJ(o[1]) : nil;
                id<MTLComputePipelineState> rp_pipe = dst_tex ? over_pipeline(1, dst_tex.pixelFormat == MTLPixelFormatR32Uint) : nil;
                if (!layer_tex || !rp_pipe) break;
                struct rain_resolve_params rp = rain_resolve_args(o);
                M4_PREP_DISPATCH();
                if (!ok) break;
                if (compute_dirty) {
                    [ce4 barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                                 visibilityOptions:MTL4VisibilityOptionDevice];
                }
                [ce4 setComputePipelineState:rp_pipe];
                M4_RESET_C();
                [at_c setTexture:layer_tex.gpuResourceID atIndex:0];
                [at_c setTexture:dst_tex.gpuResourceID atIndex:1];
                [at_c setAddress:M4_TLAB(&rp, sizeof(rp)) atIndex:0];
                [ce4 dispatchThreadgroups:MTLSizeMake((rp.size[0] + 7) / 8, (rp.size[1] + 7) / 8, 1)
                    threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
                [ce4 barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                             visibilityOptions:MTL4VisibilityOptionDevice];
                ce4_stages_dirty |= MTLStageDispatch;
                compute_dirty = 0;
                break;
            }
            case K_WIRE_RESOLVE: {
                // WINMAC_WIRE_OVERLAY (wire-overlay.h): darkens the upscaled output by the wire coverage.
                if (len != 12) { ok = 0; break; }
                id<MTLTexture> cov_tex = o[0] ? OBJ(o[0]) : nil;
                id<MTLTexture> wire_tex = o[1] ? OBJ(o[1]) : nil;
                id<MTLTexture> dst_tex = o[2] ? OBJ(o[2]) : nil;
                id<MTLComputePipelineState> wp_pipe = dst_tex ? wire_resolve_pipeline(dst_tex.pixelFormat == MTLPixelFormatR32Uint) : nil;
                if (!cov_tex || !wire_tex || !wp_pipe) break;
                struct wire_resolve_params wp = wire_resolve_args(o);
                M4_PREP_DISPATCH();
                if (!ok) break;
                if (compute_dirty) {
                    [ce4 barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                                 visibilityOptions:MTL4VisibilityOptionDevice];
                }
                [ce4 setComputePipelineState:wp_pipe];
                M4_RESET_C();
                [at_c setTexture:cov_tex.gpuResourceID atIndex:0];
                [at_c setTexture:dst_tex.gpuResourceID atIndex:1];
                [at_c setTexture:wire_tex.gpuResourceID atIndex:2];
                [at_c setAddress:M4_TLAB(&wp, sizeof(wp)) atIndex:0];
                [ce4 dispatchThreadgroups:MTLSizeMake((wp.size[0] + 7) / 8, (wp.size[1] + 7) / 8, 1)
                    threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
                [ce4 barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                             visibilityOptions:MTL4VisibilityOptionDevice];
                ce4_stages_dirty |= MTLStageDispatch;
                compute_dirty = 0;
                break;
            }
            case K_SPATIAL_UPSCALE: {
                if (len != 7) { ok = 0; break; }
                id<MTLTexture> src_tex = o[0] ? OBJ(o[0]) : nil;
                id<MTLTexture> dst_tex = o[1] ? OBJ(o[1]) : nil;
                if (!src_tex || !dst_tex) { ok = 0; break; }
                int dst_rgb9e5 = (dst_tex.pixelFormat == MTLPixelFormatR32Uint);
                id<MTLTexture> src_view = (src_tex.pixelFormat == MTLPixelFormatR32Uint)
                    ? [src_tex newTextureViewWithPixelFormat:MTLPixelFormatRGB9E5Float]
                    : src_tex;
                if (!src_view) { ok = 0; break; }
                if (src_view != src_tex) {
                    if (!cb_retain) cb_retain = [NSMutableArray new];
                    [cb_retain addObject:src_view];
                }
                id<MTLComputePipelineState> sp = spatial_upscale_pipeline(dst_rgb9e5);
                if (!sp) { ok = 0; break; }
                uint32_t sizes[4] = { (uint32_t)o[2], (uint32_t)o[3], (uint32_t)o[4], (uint32_t)o[5] };
                M4_PREP_DISPATCH();
                if (!ok) break;
                if (compute_dirty) {
                    [ce4 barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                                 visibilityOptions:MTL4VisibilityOptionDevice];
                }
                [ce4 setComputePipelineState:sp];
                M4_RESET_C();
                [at_c setTexture:src_view.gpuResourceID atIndex:0];
                [at_c setTexture:dst_tex.gpuResourceID atIndex:1];
                [at_c setAddress:M4_TLAB(sizes, sizeof(sizes)) atIndex:0];
                [ce4 dispatchThreadgroups:MTLSizeMake((NSUInteger)((o[4] + 7) / 8), (NSUInteger)((o[5] + 7) / 8), 1)
                    threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
                [ce4 barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                             visibilityOptions:MTL4VisibilityOptionDevice];
                ce4_stages_dirty |= MTLStageDispatch;
                compute_dirty = 0;
                break;
            }
            case K_TEMPORAL_UPSCALE: {
                if (len != 16) { ok = 0; break; }
                if (fg_pass_capture_enabled()) {
                    fg_temporal_seen = 1;
                    fg_snap_from_pass = 0;
                    atomic_store_explicit(&fg_pass_ready, 0, memory_order_release);
                }
                id<MTLTexture> color_tex = o[0] ? OBJ(o[0]) : nil;
                id<MTLTexture> depth_tex = o[1] ? OBJ(o[1]) : nil;
                id<MTLTexture> motion_tex = o[2] ? OBJ(o[2]) : nil;
                id<MTLTexture> exp_tex = o[3] ? OBJ(o[3]) : nil;
                id<MTLTexture> reactive_tex = o[4] ? OBJ(o[4]) : nil;
                id<MTLTexture> dst_tex = o[5] ? OBJ(o[5]) : nil;
                if (!color_tex || !dst_tex) { ok = 0; break; }
                uint32_t in_w = (uint32_t)(o[6] & 0xffffffffull);
                uint32_t in_h = (uint32_t)(o[6] >> 32);
                uint32_t out_w = (uint32_t)(o[7] & 0xffffffffull);
                uint32_t out_h = (uint32_t)(o[7] >> 32);
                float jx = as_float(o[9] & 0xffffffffull), jy = as_float(o[9] >> 32);
                float mvx = as_float(o[10] & 0xffffffffull), mvy = as_float(o[10] >> 32);
                float pre_exp = as_float(o[11] & 0xffffffffull), sharpness = as_float(o[11] >> 32);
                u64 uflags = o[12];
                if (size_enabled) {
                    M4_SIZE_FLUSH();
                    NativeSizeSample s = {in_w, in_h, out_w, out_h, (unsigned)color_tex.width, (unsigned)color_tex.height};
                    if (native_size_tick(&size_log, s, uflags)) {
                        native_size_report(&size_log, (unsigned)depth_tex.width, (unsigned)depth_tex.height,
                                           (unsigned)motion_tex.width, (unsigned)motion_tex.height);
                    }
                }
                if (compact && batch.dispatches++ % 120 == 0) {
                    native_batch_report(&batch);
                    fprintf(stderr,"winmac_metal: position pack runs=%llu tiles=%llu groups=%llu saved=%llu input_tiles=%llu full=%llu tails=%llu mixed=%llu ideal_quad_lanes=%llu\n",
                        packed_runs,packed_tiles,packed_groups,packed_saved,pos_all,pos_full,pos_tails,pos_mixed,pos_ideal);
                    fprintf(stderr,"winmac_metal: draw runs batches=%llu jobs=%llu saved=%llu unfit=%llu\n",
                        run_batches,run_jobs,run_saved,run_unfit);
                    fprintf(stderr,"winmac_metal: short stream batches=%llu jobs=%llu saved=%llu rebased=%llu nonsimple=%llu small=%llu diverse=%llu other=%llu skipped=%llu\n",
                        ss_batches,ss_jobs,ss_saved,ss_rebased,ss_geometry,ss_small,ss_diverse,ss_other,ss_skipped);
                    fprintf(stderr, "winmac_metal: mixed draw candidate_batches=%llu jobs=%llu single=%llu peak=%llu longest=%llu"
                        " short=%llu generic=%llu ineligible=%llu pso_fallback=%llu slots_saved=%llu\n",
                        mix_candidates,mix_jobs,mix_one,mix_peak,mix_longest,mix_short,mix_generic,mix_ineligible,mix_no_ps,mix_saved);
                    fprintf(stderr, "winmac_metal: tile widths index_groups=%llu fitted=%llu slots_saved=%llu"
                        " index_bins=%llu,%llu,%llu,%llu,%llu,%llu position_groups=%llu position_bins=%llu,%llu,%llu,%llu,%llu,%llu\n",
                        ix_groups,ix_runs,ix_saved,ix_bins[0],ix_bins[1],ix_bins[2],ix_bins[3],ix_bins[4],ix_bins[5],
                        pos_groups,pos_bins[0],pos_bins[1],pos_bins[2],pos_bins[3],pos_bins[4],pos_bins[5]);
                    fprintf(stderr,"winmac_metal: rectangle expansion calls=%llu capacity=%llu slots_saved=%llu\n",
                        rect_calls,rect_capacity,rect_tail);
                    fprintf(stderr, "winmac_metal: draw stream batches=%" PRIu64 " jobs=%" PRIu64
                        " descriptor_bytes_saved=%" PRIu64 "\n", stream_batches, stream_jobs, stream_saved);
                    fprintf(stderr, "winmac_metal: draw sources batches=%" PRIu64 " jobs=%" PRIu64
                        " descriptor_bytes_saved=%" PRIu64 " packed_fallback_jobs=%" PRIu64 "\n",
                        source_batches, source_jobs, source_saved, source_candidates);
                    fprintf(stderr, "winmac_metal: position fit runs=%" PRIu64 " lanes_saved=%" PRIu64
                        " extra_tiles=%" PRIu64 "\n", fitted_runs, fitted_saved, fitted_extra);
                    if (rt_stats) native_rt_report(rt_stats);
                    if (rt_pack) native_pack_report(&pack_totals);
                    if (float3_on || dup_metrics) native_decode_report(&decode_totals, dup_metrics);
                }
                native_probe_tick();
                float cam_near = as_float(o[13] & 0xffffffffull), cam_far = as_float(o[13] >> 32);
                float cam_fov = as_float(o[14] & 0xffffffffull), cam_dt = as_float(o[14] >> 32);
                int umode = (int)((uflags >> 18) & 3ull);
                int reset = (uflags & (1ull << 16)) != 0;
                int enable_sharpen = (uflags & (1ull << 17)) != 0;
                static int env_init = 0;
                static float env_j_sign_x = 1.0f, env_j_sign_y = 1.0f;
                static float env_mv_sign_x = 1.0f, env_mv_sign_y = 1.0f;
                static float env_sharp = -1.0f;
                static int env_auto_exp = 0, env_preserve_motion = 0;
                if (!env_init) {
                    env_init = 1;
                    const char *pm = getenv("WINMAC_METALFX_FG_PRESERVE");
                    env_preserve_motion = pm && strcmp(pm, "1") == 0;
                    const char *s = getenv("WINMAC_METALFX_SHARPNESS");
                    if (s && s[0]) env_sharp = strtof(s, NULL);
                    const char *ae = getenv("WINMAC_METALFX_AUTO_EXPOSURE");
                    if (ae && strcmp(ae, "1") == 0) env_auto_exp = 1;
                    const char *js = getenv("WINMAC_METALFX_JITTER_SIGN");
                    if (js && js[0]) {
                        if (strcmp(js, "-1") == 0 || strcmp(js, "--") == 0) { env_j_sign_x = -1.0f; env_j_sign_y = -1.0f; }
                        else if (strcmp(js, "+-") == 0) { env_j_sign_x = 1.0f; env_j_sign_y = -1.0f; }
                        else if (strcmp(js, "-+") == 0) { env_j_sign_x = -1.0f; env_j_sign_y = 1.0f; }
                    }
                    const char *ms = getenv("WINMAC_METALFX_MV_SIGN");
                    if (ms && ms[0]) {
                        if (strcmp(ms, "-1") == 0 || strcmp(ms, "--") == 0) { env_mv_sign_x = -1.0f; env_mv_sign_y = -1.0f; }
                        else if (strcmp(ms, "+-") == 0) { env_mv_sign_x = 1.0f; env_mv_sign_y = -1.0f; }
                        else if (strcmp(ms, "-+") == 0) { env_mv_sign_x = -1.0f; env_mv_sign_y = 1.0f; }
                    }
                }
                float use_sharp = (env_sharp >= 0.0f) ? env_sharp : (enable_sharpen ? sharpness : 0.0f);
                if (!isfinite(use_sharp) || use_sharp < 0.0f) use_sharp = 0.0f;
                if (use_sharp > 1.0f) use_sharp = 1.0f;
                int dst_rgb9e5 = (dst_tex.pixelFormat == MTLPixelFormatR32Uint);
                id<MTLTexture> color_view = (color_tex.pixelFormat == MTLPixelFormatR32Uint)
                    ? [color_tex newTextureViewWithPixelFormat:MTLPixelFormatRGB9E5Float]
                    : color_tex;
                if (!color_view) { ok = 0; break; }
                if (color_view != color_tex) {
                    if (!cb_retain) cb_retain = [NSMutableArray new];
                    [cb_retain addObject:color_view];
                }
                int did_mfx = 0;
                if (umode == 0 && depth_tex && motion_tex && [MTLFXTemporalScalerDescriptor supportsDevice:device]
                    && mfx_temporal_allowed()) {
                    int title_wants_auto = ((uflags & 0x20ull) != 0) || !exp_tex;
                    id<MTLTexture> unit_exp = (!env_auto_exp && title_wants_auto) ? ensure_mfx_unit_exp() : nil;
                    int auto_exp = title_wants_auto && (env_auto_exp || !unit_exp);
                    int disp_mv = (uflags & 0x2ull) != 0;
                    int jit_mv = (uflags & 0x4ull) != 0;
                    int dyn_res = ((uflags & 0x40ull) != 0) || in_w != color_view.width || in_h != color_view.height;
                    int use_reactive = reactive_tex != nil && reactive_tex.width >= in_w && reactive_tex.height >= in_h;
                    struct mfx_temporal_key want;
                    memset(&want, 0, sizeof(want));
                    want.color_fmt = color_view.pixelFormat;
                    want.depth_fmt = depth_tex.pixelFormat;
                    want.motion_fmt = motion_tex.pixelFormat;
                    want.reactive_fmt = use_reactive ? reactive_tex.pixelFormat : MTLPixelFormatInvalid;
                    want.in_w = color_view.width;
                    want.in_h = color_view.height;
                    want.out_w = out_w;
                    want.out_h = out_h;
                    want.cfg_flags = (uint64_t)((auto_exp ? 1u : 0u) | (disp_mv ? 2u : 0u) | (jit_mv ? 4u : 0u) | (dyn_res ? 8u : 0u) | (use_reactive ? 16u : 0u));
                    int just_created = 0;
                    int want_fsr4 = 0;
#ifdef WINMAC_HAVE_FSR4
                    want_fsr4 = fsr4_requested() && !atomic_load(&fsr4_failed);
#endif
#ifdef WINMAC_HAVE_FSR4
                    // FSR 4 in line on this command buffer, as the Metal 4 MetalFX scaler below: no Metal 3 command
                    // buffer, so no shared-event hand-off to the Metal 3 queue and back, which is where a frame stopped
                    // for about 4 s (#452). WINMAC_FSR4_MTL4_INLINE=0 keeps the hand-off. A reactive mask, or a frame
                    // the port refuses, takes the hand-off path below as before.
                    static int fsr4_inline = -1;
                    if (fsr4_inline < 0) { const char *e = getenv("WINMAC_FSR4_MTL4_INLINE"); fsr4_inline = !(e && strcmp(e, "0") == 0); }
                    if (want_fsr4 && fsr4_inline && !use_reactive) {
                        if (!cb_retain) cb_retain = [NSMutableArray new];
                        id<MTLTexture> out_tex = ensure_mfx_out(out_w, out_h, MTLTextureUsageShaderWrite, cb_retain);
                        if (out_tex) {
                            id<MTLTexture> exp_r16 = nil;
                            if (!auto_exp) {
                                if (!title_wants_auto && exp_tex) {
                                    if (exp_tex.pixelFormat == MTLPixelFormatR16Float) {
                                        exp_r16 = exp_tex;
                                    } else {
                                        exp_r16 = ensure_mfx_exp();
                                        id<MTLComputePipelineState> ep = mfx_finish_pipeline(2);
                                        if (exp_r16 && ep) {
                                            M4_PREP_DISPATCH();
                                            if (ok) {
                                                if (compute_dirty) {
                                                    [ce4 barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                                                                 visibilityOptions:MTL4VisibilityOptionDevice];
                                                }
                                                [ce4 setComputePipelineState:ep];
                                                M4_RESET_C();
                                                [at_c setTexture:exp_tex.gpuResourceID atIndex:0];
                                                [at_c setTexture:exp_r16.gpuResourceID atIndex:1];
                                                [ce4 dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
                                                ce4_stages_dirty |= MTLStageDispatch;
                                                compute_dirty = 1;
                                            }
                                        }
                                    }
                                } else {
                                    exp_r16 = unit_exp;
                                }
                            }
                            // WINMAC_METALFX_TEMPORAL_CLAMP=1 here too: FSR 4 in line reads the same colour.
                            id<MTLTexture> temporal_color = color_view;
                            if (mfx_temporal_clamp_enabled()
                                && color_view.pixelFormat == MTLPixelFormatRGBA16Float
                                && (color_view.usage & MTLTextureUsageShaderRead) != 0) {
                                id<MTLComputePipelineState> cpso = mfx_temporal_clamp_pipeline();
                                id<MTLTexture> clamp_color = cpso ? mfx_ensure_private_tex(
                                    &mfx_clamp_tex, &mfx_clamp_w, &mfx_clamp_h, &mfx_clamp_fmt, &mfx_clamp_usage,
                                    color_view.width, color_view.height, MTLPixelFormatRGBA16Float,
                                    MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite,
                                    cb_retain) : nil;
                                if (clamp_color) {
                                    M4_PREP_DISPATCH();
                                    if (ok) {
                                        if (compute_dirty) {
                                            [ce4 barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                                                         visibilityOptions:MTL4VisibilityOptionDevice];
                                        }
                                        [ce4 setComputePipelineState:cpso];
                                        M4_RESET_C();
                                        [at_c setTexture:color_view.gpuResourceID atIndex:0];
                                        [at_c setTexture:clamp_color.gpuResourceID atIndex:1];
                                        [ce4 dispatchThreadgroups:mfx_clamp_groups(color_view.width, color_view.height)
                                            threadsPerThreadgroup:mfx_clamp_threads];
                                        ce4_stages_dirty |= MTLStageDispatch;
                                        compute_dirty = 1;
                                        [cb_retain addObject:clamp_color];
                                        temporal_color = clamp_color;
                                    }
                                }
                            }
                            M4_END_CE4();
                            M4_END_R4();
                            static u64 previous_f4i;
                            static int previous_fsr4_i;
                            static char fsr4_stream;
                            u64 current_f4i = atomic_load(&fsr4_presents);
                            if (!previous_fsr4_i || current_f4i != previous_f4i + 1) winmac_fsr4_invalidate();
                            WinMacFSR4Frame ff;
                            memset(&ff, 0, sizeof(ff));
                            ff.owner = &fsr4_stream;
                            ff.color = temporal_color;
                            ff.depth = depth_tex;
                            ff.motion = motion_tex;
                            ff.output = out_tex;
                            ff.exposure = ((uflags & 0x20ull) != 0 || auto_exp) ? nil : exp_r16;
                            ff.inWidth = (uint32_t)in_w;
                            ff.inHeight = (uint32_t)in_h;
                            ff.outWidth = (uint32_t)out_w;
                            ff.outHeight = (uint32_t)out_h;
                            ff.jitterX = (isfinite(jx) ? jx : 0.0f) * env_j_sign_x;
                            ff.jitterY = (isfinite(jy) ? jy : 0.0f) * env_j_sign_y;
                            ff.mvScaleX = (isfinite(mvx) ? mvx : 1.0f) * env_mv_sign_x;
                            ff.mvScaleY = (isfinite(mvy) ? mvy : 1.0f) * env_mv_sign_y;
                            ff.preExposure = (isfinite(pre_exp) && pre_exp > 0.0f) ? pre_exp : 1.0f;
                            ff.reset = reset ? 1 : 0;
                            ff.depthReversed = (uflags & 0x8ull) != 0;
                            ff.outputResMV = (uflags & 0x2ull) != 0;
                            ff.jitteredMV = (uflags & 0x4ull) != 0;
                            ff.autoExposure = ff.exposure == nil;
                            if (gt4_heap && gt_n < GT_MAX) {
                                [cb4 writeTimestampIntoHeap:(id<MTL4CounterHeap>)gt4_heap atIndex:(NSUInteger)(2 * gt_n)];
                                gt_cur = &gt_rec[gt_n]; memset(gt_cur, 0, sizeof(*gt_cur)); M4_GT_PRE();
                                gt_cur->kind = 0; gt_cur->calls = 1;
                                gt_cur->pipe = GT_MFX_TEMPORAL; gt_cur->pipes = 1; gt_cur->last_pipe = GT_MFX_TEMPORAL;
                            }
                            M4_SAMPLE_BEGIN(1u << NSM_POST);
                            int inline_fsr4 = winmac_fsr4_encode_mtl4(cb4, mtl4_queue, device, &ff);
                            M4_SAMPLE_END();
                            if (gt4_heap && gt_cur) {
                                [cb4 writeTimestampIntoHeap:(id<MTL4CounterHeap>)gt4_heap atIndex:(NSUInteger)(2 * gt_n + 1)];
                                gt_n++; gt_cur = NULL;
                            }
                            previous_fsr4_i = inline_fsr4;
                            previous_f4i = current_f4i;
                            // The port's encoder ran on this buffer whether or not it finished a frame.
                            mtl4_need_queue_bar = 1;
                            mtl4_rfence_armed = 0;
                            mtl4_last_was_render = 0;
                            if (inline_fsr4) {
                                if (atomic_fetch_add(&fsr4_encoded, 1) == 0)
                                    fprintf(stderr, "winmac_metal: first FSR 4 frame encoded %ux%u -> %ux%u (in line on the Metal 4 queue)\n",
                                            in_w, in_h, out_w, out_h);
                                id<MTLComputePipelineState> fp = mfx_finish_pipeline(dst_rgb9e5 ? 1 : 0);
                                if (fp) {
                                    struct mfx_finish_args fa = { out_w, out_h, use_sharp, 0.0f };
                                    M4_PREP_DISPATCH();
                                    if (ok) {
                                        [ce4 setComputePipelineState:fp];
                                        M4_RESET_C();
                                        [at_c setTexture:out_tex.gpuResourceID atIndex:0];
                                        [at_c setTexture:dst_tex.gpuResourceID atIndex:1];
                                        [at_c setAddress:M4_TLAB(&fa, sizeof(fa)) atIndex:0];
                                        [ce4 dispatchThreadgroups:MTLSizeMake((out_w + 7) / 8, (out_h + 7) / 8, 1)
                                            threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
                                        [ce4 barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                                                     visibilityOptions:MTL4VisibilityOptionDevice];
                                        ce4_stages_dirty |= MTLStageDispatch;
                                        compute_dirty = 0;
                                        did_mfx = 1;
                                    }
                                }
                            }
                        }
                    }
#endif
                    // Prefer inline MTL4FXTemporalScaler (zero cross-queue hops) unless FSR 4 is requested.
#if WINMAC_HAVE_MTL4FX
                    if (!want_fsr4 && mtl4_fx_enabled()) {
                        id<MTL4FXTemporalScaler> ts4 = (id<MTL4FXTemporalScaler>)mtl4_get_temporal_scaler(want, &cb_retain, &just_created);
                        if (ts4) {
                            MTLTextureUsage req_reactive = 0;
                            if (use_reactive) {
                                if ([ts4 respondsToSelector:@selector(reactiveMaskTextureUsage)]) {
                                    req_reactive = ((MTLTextureUsage (*)(id, SEL))objc_msgSend)(ts4, @selector(reactiveMaskTextureUsage));
                                } else if ([ts4 respondsToSelector:@selector(reactiveTextureUsage)]) {
                                    req_reactive = ((MTLTextureUsage (*)(id, SEL))objc_msgSend)(ts4, @selector(reactiveTextureUsage));
                                }
                            }
                            int usage_ok = ((color_view.usage & ts4.colorTextureUsage) == ts4.colorTextureUsage)
                                && ((depth_tex.usage & ts4.depthTextureUsage) == ts4.depthTextureUsage)
                                && ((motion_tex.usage & ts4.motionTextureUsage) == ts4.motionTextureUsage)
                                && (!use_reactive || (reactive_tex.usage & req_reactive) == req_reactive);
                            if (!cb_retain) cb_retain = [NSMutableArray new];
                            id<MTLTexture> out_tex = usage_ok ? ensure_mfx_out(out_w, out_h, ts4.outputTextureUsage, cb_retain) : nil;
                            if (out_tex) {
                                id<MTLTexture> exp_r16 = nil;
                                if (!auto_exp) {
                                    if (!title_wants_auto && exp_tex) {
                                        if (exp_tex.pixelFormat == MTLPixelFormatR16Float) {
                                            exp_r16 = exp_tex;
                                        } else {
                                            exp_r16 = ensure_mfx_exp();
                                            id<MTLComputePipelineState> ep = mfx_finish_pipeline(2);
                                            if (exp_r16 && ep) {
                                                M4_PREP_DISPATCH();
                                                if (ok) {
                                                    if (compute_dirty) {
                                                        [ce4 barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                                                                     visibilityOptions:MTL4VisibilityOptionDevice];
                                                    }
                                                    [ce4 setComputePipelineState:ep];
                                                    M4_RESET_C();
                                                    [at_c setTexture:exp_tex.gpuResourceID atIndex:0];
                                                    [at_c setTexture:exp_r16.gpuResourceID atIndex:1];
                                                    [ce4 dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
                                                    ce4_stages_dirty |= MTLStageDispatch;
                                                    compute_dirty = 1;
                                                }
                                            }
                                        }
                                    } else {
                                        exp_r16 = unit_exp;
                                    }
                                }
                                id<MTLTexture> temporal_color = color_view;
                                if (mfx_temporal_clamp_enabled()
                                    && color_view.pixelFormat == MTLPixelFormatRGBA16Float
                                    && (color_view.usage & MTLTextureUsageShaderRead) != 0) {
                                    id<MTLComputePipelineState> cpso = mfx_temporal_clamp_pipeline();
                                    id<MTLTexture> clamp_color = cpso ? mfx_ensure_private_tex(
                                        &mfx_clamp_tex, &mfx_clamp_w, &mfx_clamp_h, &mfx_clamp_fmt, &mfx_clamp_usage,
                                        color_view.width, color_view.height, MTLPixelFormatRGBA16Float,
                                        MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | ts4.colorTextureUsage,
                                        cb_retain) : nil;
                                    if (clamp_color) {
                                        M4_PREP_DISPATCH();
                                        if (ok) {
                                            if (compute_dirty) {
                                                [ce4 barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                                                             visibilityOptions:MTL4VisibilityOptionDevice];
                                            }
                                            [ce4 setComputePipelineState:cpso];
                                            M4_RESET_C();
                                            [at_c setTexture:color_view.gpuResourceID atIndex:0];
                                            [at_c setTexture:clamp_color.gpuResourceID atIndex:1];
                                            [ce4 dispatchThreadgroups:mfx_clamp_groups(color_view.width, color_view.height)
                                                threadsPerThreadgroup:mfx_clamp_threads];
                                            ce4_stages_dirty |= MTLStageDispatch;
                                            compute_dirty = 1;
                                            [cb_retain addObject:clamp_color];
                                            temporal_color = clamp_color;
                                        }
                                    }
                                }
                                M4_END_CE4();
                                M4_END_R4();
                                ts4.colorTexture = temporal_color;
                                ts4.depthTexture = depth_tex;
                                ts4.motionTexture = motion_tex;
                                ts4.outputTexture = out_tex;
                                ts4.exposureTexture = auto_exp ? nil : exp_r16;
                                ts4.reactiveMaskTexture = use_reactive ? reactive_tex : nil;
                                ts4.inputContentWidth = in_w;
                                ts4.inputContentHeight = in_h;
                                ts4.jitterOffsetX = (isfinite(jx) ? jx : 0.0f) * env_j_sign_x;
                                ts4.jitterOffsetY = (isfinite(jy) ? jy : 0.0f) * env_j_sign_y;
                                ts4.motionVectorScaleX = (isfinite(mvx) ? mvx : 1.0f) * env_mv_sign_x;
                                ts4.motionVectorScaleY = (isfinite(mvy) ? mvy : 1.0f) * env_mv_sign_y;
                                ts4.depthReversed = (uflags & 0x8ull) != 0 ? YES : NO;
                                ts4.preExposure = (isfinite(pre_exp) && pre_exp > 0.0f) ? pre_exp : 1.0f;
                                ts4.reset = (reset || just_created) ? YES : NO;
                                mtl4_sync_before_fx(cb4);
                                ts4.fence = mtl4_fence;
                                if (gt4_heap && gt_n < GT_MAX) {
                                    [cb4 writeTimestampIntoHeap:(id<MTL4CounterHeap>)gt4_heap atIndex:(NSUInteger)(2 * gt_n)];
                                    gt_cur = &gt_rec[gt_n]; memset(gt_cur, 0, sizeof(*gt_cur)); M4_GT_PRE();
                                    gt_cur->kind = 0; gt_cur->calls = 1;
                                    gt_cur->pipe = GT_MFX_TEMPORAL; gt_cur->pipes = 1; gt_cur->last_pipe = GT_MFX_TEMPORAL;
                                }
                                M4_SAMPLE_BEGIN(1u << NSM_MFX);
                                [ts4 encodeToCommandBuffer:cb4];
                                M4_SAMPLE_END();
                                ts4.colorTexture = nil; ts4.depthTexture = nil;
                                ts4.motionTexture = nil; ts4.outputTexture = nil;
                                ts4.exposureTexture = nil; ts4.reactiveMaskTexture = nil;
                                if (gt4_heap && gt_cur) {
                                    [cb4 writeTimestampIntoHeap:(id<MTL4CounterHeap>)gt4_heap atIndex:(NSUInteger)(2 * gt_n + 1)];
                                    gt_n++; gt_cur = NULL;
                                }
                                mtl4_need_queue_bar = 1;
                                mtl4_rfence_armed = 0;
                                mtl4_last_was_render = 0;
                                // `WINMAC_METALFX_CALM` (mfx-calm.h): what blinks is held, then the rest goes on as before.
                                static u64 upscaled4, calmed4;
                                upscaled4++;
                                // Use the content extent, not the possibly oversized allocation.
                                // Do not reuse the extra history after a native/scaled transition.
                                id<MTLComputePipelineState> native_finish = nil;
                                bool sky_depth = false;
                                if (!mfx_fg_enabled && in_w == out_w && in_h == out_h &&
                                    out_w == 1920 && out_h == 1080 && out_tex.pixelFormat == MTLPixelFormatRGBA16Float) {
                                    if (color_tex.width == in_w && color_tex.height == in_h &&
                                        native_aa_sky_depth(depth_tex, uflags, in_w, in_h)) {
                                        native_finish = native_aa_variant(dst_rgb9e5, true);
                                        sky_depth = native_finish != nil;
                                    }
                                    if (!native_finish) native_finish = native_aa_pipeline(dst_rgb9e5);
                                }
                                // CALM normalizes both guides by the active colour extent.
                                // Mismatched allocations would reproject the wrong pixels.
                                float calm = !native_finish && (uflags & 0x8ull) != 0 &&
                                    depth_tex.width == in_w && depth_tex.height == in_h &&
                                    motion_tex.width == in_w && motion_tex.height == in_h &&
                                    (depth_tex.usage & MTLTextureUsageShaderRead) != 0
                                    && (motion_tex.usage & MTLTextureUsageShaderRead) != 0 ? mfx_calm_amount() : 0.0f;
                                float rim = calm > 0.0f ? mfx_rim_amount() : 0.0f;
                                int packs = dst_rgb9e5 && use_sharp <= 0.001f && rim <= 0.0f;
                                id<MTLComputePipelineState> find = calm > 0.0f ? mfx_calm_pipeline(0) : nil, hold = find ? mfx_calm_pipeline(packs ? 2 : 1) : nil;
                                struct mfx_calm_tex ct;
                                __unsafe_unretained id<MTLTexture> rim_tex = nil;
                                int fresh = reset || just_created || calmed4 + 1 != upscaled4;
                                if (hold && mfx_calm_textures(out_w, out_h, cb_retain, &ct, &fresh)) {
                                    struct mfx_calm_args ca = { { out_w, out_h }, { in_w, in_h },
                                        { (isfinite(mvx) ? mvx : 1.0f) * env_mv_sign_x, (isfinite(mvy) ? mvy : 1.0f) * env_mv_sign_y }, calm, 0.85f, (uint32_t)fresh, mfx_calm_edges() };
                                    M4_PREP_DISPATCH();
                                    if (ok) {
                                        id<MTLTexture> use[2][7] = { { out_tex, depth_tex, motion_tex, ct.state, ct.state_dst, ct.guide, rim > 0.0f ? ct.rim : nil },
                                                                     { out_tex, ct.guide, ct.hist, ct.dst, packs ? dst_tex : nil, nil, nil } };
                                        for (int k = 0; k < 2; k++) {
                                            [ce4 setComputePipelineState:k ? hold : find];
                                            M4_RESET_C();
                                            for (int i = 0; i < 7; i++) if (use[k][i]) [at_c setTexture:use[k][i].gpuResourceID atIndex:(NSUInteger)i];
                                            [at_c setAddress:M4_TLAB(&ca, sizeof(ca)) atIndex:0];
                                            NSUInteger w = k ? out_w : ct.guide.width, h = k ? out_h : ct.guide.height;
                                            [ce4 dispatchThreadgroups:MTLSizeMake((w + 7) / 8, (h + 7) / 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
                                            [ce4 barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                                                         visibilityOptions:MTL4VisibilityOptionDevice];
                                        }
                                        ce4_stages_dirty |= MTLStageDispatch;
                                        calmed4 = upscaled4;
                                        if (packs) { compute_dirty = 0; did_mfx = 1; } else out_tex = ct.dst;
                                        if (rim > 0.0f) rim_tex = ct.rim;
                                    }
                                }
                                id<MTLComputePipelineState> fp = native_finish;
                                if (!fp && !did_mfx && rim_tex) fp = mfx_calm_pipeline(dst_rgb9e5 ? 4 : 3);
                                if (!fp) rim_tex = nil;
                                if (!fp && !did_mfx) fp = mfx_finish_pipeline(dst_rgb9e5 ? 1 : 0);
                                if (fp) {
                                    struct { struct mfx_finish_args a; float soft; } fa = { { out_w, out_h, use_sharp, rim_tex ? rim : 0.0f }, rim_tex ? mfx_soft_amount() : 0.0f };
                                    if (native_finish) fa.a.pad = native_daylight();
                                    M4_PREP_DISPATCH();
                                    if (ok) {
                                        [ce4 setComputePipelineState:fp];
                                        M4_RESET_C();
                                        [at_c setTexture:out_tex.gpuResourceID atIndex:0];
                                        [at_c setTexture:dst_tex.gpuResourceID atIndex:1];
                                        if (native_finish) {
                                            [at_c setTexture:native_grade_table().gpuResourceID atIndex:2];
                                            if (sky_depth) [at_c setTexture:depth_tex.gpuResourceID atIndex:3];
                                            static dispatch_once_t once[2];
                                            dispatch_once(&once[sky_depth], ^{
                                                fprintf(stderr, "winmac_metal: native AA 1920x1080, single finish, packed=%d daylight=%.2f sky_depth=%d sharp=%.2f\n",
                                                        (int)dst_rgb9e5, fa.a.pad, (int)sky_depth, use_sharp);
                                            });
                                        }
                                        if (rim_tex) {
                                            static dispatch_once_t detail_once;
                                            dispatch_once(&detail_once, ^{
                                                fprintf(stderr, "winmac_metal: detail-v3 active, %ux%u -> %ux%u, packed=%d, sharp=%.2f\n",
                                                    (unsigned)in_w, (unsigned)in_h, (unsigned)out_w, (unsigned)out_h,
                                                    (int)dst_rgb9e5, use_sharp);
                                            });
                                            [at_c setTexture:rim_tex.gpuResourceID atIndex:2];
                                        }
                                        [at_c setAddress:M4_TLAB(&fa, sizeof(fa)) atIndex:0];
                                        [ce4 dispatchThreadgroups:MTLSizeMake((out_w + 7) / 8, (out_h + 7) / 8, 1)
                                            threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
                                        [ce4 barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                                                     visibilityOptions:MTL4VisibilityOptionDevice];
                                        ce4_stages_dirty |= MTLStageDispatch;
                                        compute_dirty = 0;
                                        did_mfx = 1;
                                    }
                                }
                            }
                        }
                    }
#endif
                    if (!did_mfx && (!mfx_temporal || memcmp(&mfx_temporal_k, &want, sizeof(want)) != 0)) {
                        if (mfx_temporal) {
                            if (!cb_retain) cb_retain = [NSMutableArray new];
                            [cb_retain addObject:mfx_temporal];
                            mfx_temporal = nil;
                        }
                        MTLFXTemporalScalerDescriptor *md = mfx_descriptor(want);
                        mfx_temporal = mfx_take_prewarmed(want) ?: [md newTemporalScalerWithDevice:device];
                        if (mfx_temporal) {
                            mfx_temporal_k = want;
                            just_created = 1;
                            mfx_remember(want);
                        }
                    }
                    if (!did_mfx && mfx_temporal) {
                        MTLTextureUsage req_reactive = 0;
                        if (use_reactive) {
                            if ([mfx_temporal respondsToSelector:@selector(reactiveMaskTextureUsage)]) {
                                req_reactive = ((MTLTextureUsage (*)(id, SEL))objc_msgSend)(mfx_temporal, @selector(reactiveMaskTextureUsage));
                            } else if ([mfx_temporal respondsToSelector:@selector(reactiveTextureUsage)]) {
                                req_reactive = ((MTLTextureUsage (*)(id, SEL))objc_msgSend)(mfx_temporal, @selector(reactiveTextureUsage));
                            }
                        }
                        int usage_ok = ((color_view.usage & mfx_temporal.colorTextureUsage) == mfx_temporal.colorTextureUsage)
                            && ((depth_tex.usage & mfx_temporal.depthTextureUsage) == mfx_temporal.depthTextureUsage)
                            && ((motion_tex.usage & mfx_temporal.motionTextureUsage) == mfx_temporal.motionTextureUsage)
                            && (!use_reactive || (reactive_tex.usage & req_reactive) == req_reactive);
                        if (!cb_retain) cb_retain = [NSMutableArray new];
                        MTLTextureUsage out_usage = mfx_temporal.outputTextureUsage;
#ifdef WINMAC_HAVE_FSR4
                        int try_fsr4 = fsr4_requested() && !atomic_load(&fsr4_failed);
                        if (try_fsr4) out_usage |= MTLTextureUsageShaderWrite;
#endif
                        id<MTLTexture> out_tex = usage_ok ? ensure_mfx_out(out_w, out_h, out_usage, cb_retain) : nil;
                        if (out_tex) {
                            id<MTLTexture> exp_r16 = nil;
                            if (!auto_exp) {
                                if (!title_wants_auto && exp_tex) {
                                    if (exp_tex.pixelFormat == MTLPixelFormatR16Float) {
                                        exp_r16 = exp_tex;
                                    } else {
                                        exp_r16 = ensure_mfx_exp();
                                        id<MTLComputePipelineState> ep = mfx_finish_pipeline(2);
                                        if (exp_r16 && ep) {
                                            M4_PREP_DISPATCH();
                                            if (ok) {
                                                if (compute_dirty) {
                                                    [ce4 barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                                                                 visibilityOptions:MTL4VisibilityOptionDevice];
                                                }
                                                [ce4 setComputePipelineState:ep];
                                                M4_RESET_C();
                                                [at_c setTexture:exp_tex.gpuResourceID atIndex:0];
                                                [at_c setTexture:exp_r16.gpuResourceID atIndex:1];
                                                [ce4 dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
                                                ce4_stages_dirty |= MTLStageDispatch;
                                                compute_dirty = 1;
                                            }
                                        }
                                    }
                                } else {
                                    exp_r16 = unit_exp;
                                }
                            }
                            id<MTLTexture> temporal_color = color_view;
                            if (mfx_temporal_clamp_enabled()
                                && color_view.pixelFormat == MTLPixelFormatRGBA16Float
                                && (color_view.usage & MTLTextureUsageShaderRead) != 0) {
                                id<MTLComputePipelineState> cpso = mfx_temporal_clamp_pipeline();
                                id<MTLTexture> clamp_color = cpso ? mfx_ensure_private_tex(
                                    &mfx_clamp_tex, &mfx_clamp_w, &mfx_clamp_h, &mfx_clamp_fmt, &mfx_clamp_usage,
                                    color_view.width, color_view.height, MTLPixelFormatRGBA16Float,
                                    MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | mfx_temporal.colorTextureUsage,
                                    cb_retain) : nil;
                                if (clamp_color) {
                                    M4_PREP_DISPATCH();
                                    if (ok) {
                                        if (compute_dirty) {
                                            [ce4 barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                                                         visibilityOptions:MTL4VisibilityOptionDevice];
                                        }
                                        [ce4 setComputePipelineState:cpso];
                                        M4_RESET_C();
                                        [at_c setTexture:color_view.gpuResourceID atIndex:0];
                                        [at_c setTexture:clamp_color.gpuResourceID atIndex:1];
                                        [ce4 dispatchThreadgroups:mfx_clamp_groups(color_view.width, color_view.height)
                                            threadsPerThreadgroup:mfx_clamp_threads];
                                        ce4_stages_dirty |= MTLStageDispatch;
                                        compute_dirty = 1;
                                        [cb_retain addObject:clamp_color];
                                        temporal_color = clamp_color;
                                    }
                                }
                            }
                            // Flush Metal 4 work, run MetalFX Temporal / FSR 4 on retained Metal 3 CB via MTLSharedEvent, resume Metal 4.
                            M4_FLUSH_MID_CB(0);
                            if (!ok) break;
                            mfx_temporal.colorTexture = temporal_color;
                            mfx_temporal.depthTexture = depth_tex;
                            mfx_temporal.motionTexture = motion_tex;
                            mfx_temporal.outputTexture = out_tex;
                            mfx_temporal.exposureTexture = auto_exp ? nil : exp_r16;
                            mfx_temporal.reactiveMaskTexture = use_reactive ? reactive_tex : nil;
                            mfx_temporal.inputContentWidth = in_w;
                            mfx_temporal.inputContentHeight = in_h;
                            mfx_temporal.jitterOffsetX = (isfinite(jx) ? jx : 0.0f) * env_j_sign_x;
                            mfx_temporal.jitterOffsetY = (isfinite(jy) ? jy : 0.0f) * env_j_sign_y;
                            mfx_temporal.motionVectorScaleX = (isfinite(mvx) ? mvx : 1.0f) * env_mv_sign_x;
                            mfx_temporal.motionVectorScaleY = (isfinite(mvy) ? mvy : 1.0f) * env_mv_sign_y;
                            mfx_temporal.depthReversed = (uflags & 0x8ull) != 0 ? YES : NO;
                            mfx_temporal.preExposure = (isfinite(pre_exp) && pre_exp > 0.0f) ? pre_exp : 1.0f;
                            mfx_temporal.reset = (reset || just_created) ? YES : NO;
                            mfx_temporal.fence = nil; // Ordering handled by mtl4_xev shared event.
                            id<MTLCommandBuffer> mfx_cb = [queue commandBuffer];
                            mtl4_sync_to_m3(mfx_cb);
                            int encoded_fsr4 = 0;
#ifdef WINMAC_HAVE_FSR4
                            static u64 previous_f4;
                            static int previous_fsr4_m4;
                            u64 current_f4 = atomic_load(&fsr4_presents);
                            if (try_fsr4) {
                                if (!previous_fsr4_m4 || current_f4 != previous_f4 + 1) winmac_fsr4_invalidate();
                                encoded_fsr4 = winmac_fsr4_encode(mfx_cb, mfx_temporal, uflags);
                                if (encoded_fsr4 && atomic_fetch_add(&fsr4_encoded, 1) == 0)
                                    fprintf(stderr, "winmac_metal: first FSR 4 frame encoded %ux%u -> %ux%u\n", in_w, in_h, out_w, out_h);
                            }
                            if (!encoded_fsr4 && previous_fsr4_m4) mfx_temporal.reset = YES;
                            previous_fsr4_m4 = encoded_fsr4;
                            previous_f4 = current_f4;
#endif
                            if (!encoded_fsr4) [mfx_temporal encodeToCommandBuffer:mfx_cb];
                            mfx_temporal.colorTexture = nil; mfx_temporal.depthTexture = nil;
                            mfx_temporal.motionTexture = nil; mfx_temporal.outputTexture = nil;
                            mfx_temporal.exposureTexture = nil; mfx_temporal.reactiveMaskTexture = nil;
                            mtl4_sync_from_m3(mfx_cb);
                            u64 mfx_commit_ns = now_ns();
                            [mfx_cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
                                atomic_fetch_sub(&cb_inflight, 1);
                                mtl4_slow_note(encoded_fsr4 ? "fsr4 on the Metal 3 queue" : "metalfx on the Metal 3 queue", mfx_commit_ns,
                                               done.kernelStartTime, done.kernelEndTime, done.GPUStartTime, done.GPUEndTime);
                                if (done.status == MTLCommandBufferStatusError) {
#ifdef WINMAC_HAVE_FSR4
                                    if (encoded_fsr4) atomic_store(&fsr4_failed, 1);
#endif
                                    if (error_word) atomic_fetch_add(error_word, 1);
                                } else if (gpu_word && done.status == MTLCommandBufferStatusCompleted
                                           && done.GPUEndTime > done.GPUStartTime && (done.GPUEndTime - done.GPUStartTime) < 60.0) {
                                    atomic_fetch_add(gpu_word, (u64)((done.GPUEndTime - done.GPUStartTime) * 1e9));
                                }
                            }];
                            atomic_fetch_add(&cb_inflight, 1);
                            commit_timed(mfx_cb);
                            id<MTLComputePipelineState> fp = mfx_finish_pipeline(dst_rgb9e5 ? 1 : 0);
                            if (fp) {
                                struct mfx_finish_args fa = { out_w, out_h, use_sharp, 0.0f };
                                M4_PREP_DISPATCH();
                                if (ok) {
                                    [ce4 setComputePipelineState:fp];
                                    M4_RESET_C();
                                    [at_c setTexture:out_tex.gpuResourceID atIndex:0];
                                    [at_c setTexture:dst_tex.gpuResourceID atIndex:1];
                                    [at_c setAddress:M4_TLAB(&fa, sizeof(fa)) atIndex:0];
                                    [ce4 dispatchThreadgroups:MTLSizeMake((out_w + 7) / 8, (out_h + 7) / 8, 1)
                                        threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
                                    [ce4 barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                                                 visibilityOptions:MTL4VisibilityOptionDevice];
                                    ce4_stages_dirty |= MTLStageDispatch;
                                    compute_dirty = 0;
                                    did_mfx = 1;
                                }
                            }
                        }
                    }
                }
                // Snapshot depth & motion vectors for MetalFX Frame Generation natively on Metal 4.
                mfx_fg_init();
                if (mfx_fg_enabled && mfx_fg_ok && depth_tex && motion_tex
                    && depth_tex.width == motion_tex.width && depth_tex.height == motion_tex.height
                    && (depth_tex.usage & MTLTextureUsageShaderRead) != 0
                    && (motion_tex.usage & MTLTextureUsageShaderRead) != 0) {
                    NSUInteger sw = (in_w > 0 && (NSUInteger)in_w <= depth_tex.width) ? (NSUInteger)in_w : depth_tex.width;
                    NSUInteger sh = (in_h > 0 && (NSUInteger)in_h <= depth_tex.height) ? (NSUInteger)in_h : depth_tex.height;
                    int depth_is_r32f = (depth_tex.pixelFormat == MTLPixelFormatR32Float);
                    int depth_ok = depth_is_r32f || mfx_is_depth_format(depth_tex.pixelFormat);
                    int snap_active = atomic_load_explicit(&fg_snap_valid, memory_order_acquire);
                    if (depth_ok && sw >= 64 && sh >= 64
                        && (!snap_active || (u64)sw * (u64)sh >= (u64)fg_snap_w * (u64)fg_snap_h)) {
                        id<MTLComputePipelineState> spso = mfx_fg_snap_pipeline(depth_is_r32f);
                        if (spso) {
                            if (!cb_retain) cb_retain = [NSMutableArray new];
                            id<MTLTexture> snap_d = mfx_ensure_private_tex(
                                &fg_depth_r32f, &fg_depth_w, &fg_depth_h, &fg_depth_fmt, &fg_depth_usage,
                                sw, sh, MTLPixelFormatR32Float,
                                MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, cb_retain);
                            id<MTLTexture> snap_m = mfx_ensure_private_tex(
                                &fg_motion_snap, &fg_mv_w, &fg_mv_h, &fg_mv_fmt, &fg_mv_usage,
                                sw, sh, motion_tex.pixelFormat,
                                MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, cb_retain);
                            if (snap_d && snap_m) {
                                float smv_sx = (isfinite(mvx) ? mvx : 1.0f) * env_mv_sign_x;
                                float smv_sy = (isfinite(mvy) ? mvy : 1.0f) * env_mv_sign_y;
                                struct fg_snap_args sa = {
                                    (uint32_t)sw, (uint32_t)sh,
                                    fg_mv_scale_custom ? fg_mv_sx : smv_sx,
                                    fg_mv_scale_custom ? fg_mv_sy : smv_sy,
                                    (uflags & 0x8ull) != 0 ? 1u : 0u,
                                    fg_clean() ? (env_preserve_motion ? 2u : 1u) : 0u,
                                };
                                M4_PREP_DISPATCH();
                                if (ok) {
                                    if (compute_dirty) {
                                        [ce4 barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                                                     visibilityOptions:MTL4VisibilityOptionDevice];
                                    }
                                    [ce4 setComputePipelineState:spso];
                                    M4_RESET_C();
                                    [at_c setTexture:depth_tex.gpuResourceID atIndex:0];
                                    [at_c setTexture:motion_tex.gpuResourceID atIndex:1];
                                    [at_c setTexture:snap_d.gpuResourceID atIndex:2];
                                    [at_c setTexture:snap_m.gpuResourceID atIndex:3];
                                    [at_c setAddress:M4_TLAB(&sa, sizeof(sa)) atIndex:0];
                                    [ce4 dispatchThreadgroups:MTLSizeMake((sw + 15) / 16, (sh + 15) / 16, 1)
                                        threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
                                    ce4_stages_dirty |= MTLStageDispatch;
                                    compute_dirty = 1;
                                    if (fg_project_enabled && !fg_project_failed && fg_risk_pso && fg_risk_wanted()) {
                                        [ce4 barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                                                     visibilityOptions:MTL4VisibilityOptionDevice];
                                        id<MTLBuffer> rbuf = [device newBufferWithLength:sizeof(uint32_t)
                                                                                 options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
                                        if (rbuf) {
                                            make_resident(rbuf);
                                            if (!cb_retain) cb_retain = [NSMutableArray new];
                                            [cb_retain addObject:rbuf];
                                            if (!unres_list) unres_list = [NSMutableArray new];
                                            [unres_list addObject:rbuf];
                                            float rscale[2] = { sa.mv_sx, sa.mv_sy };
                                            [ce4 setComputePipelineState:fg_risk_pso];
                                            M4_RESET_C();
                                            [at_c setTexture:snap_m.gpuResourceID atIndex:0];
                                            [at_c setAddress:M4_TLAB(rscale, sizeof(rscale)) atIndex:0];
                                            [at_c setAddress:rbuf.gpuAddress atIndex:1];
                                            [ce4 dispatchThreadgroups:MTLSizeMake(1, 1, 1)
                                                threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
                                            if (!cb_post_done) cb_post_done = [NSMutableArray new];
                                            [cb_post_done addObject:[^(int ok_done) {
                                                fg_motion_result(!ok_done || *(const uint32_t *)rbuf.contents != 0);
                                            } copy]];
                                        } else {
                                            fg_motion_result(YES);
                                        }
                                    }
                                }
                                fg_snap_w = sw; fg_snap_h = sh;
                                fg_snap_mv_sx = smv_sx; fg_snap_mv_sy = smv_sy;
                                fg_snap_near = cam_near; fg_snap_far = cam_far;
                                fg_snap_fov = cam_fov; fg_snap_dt = cam_dt;
                                fg_snap_depth_rev = (uflags & 0x8ull) != 0 ? 1 : 0;
                                fg_snap_reset = reset ? 1 : 0;
                                atomic_store_explicit(&fg_snap_valid, 1, memory_order_release);
                            }
                        }
                    }
                }
                // MetalFX Spatial fallback (when mode == 1 or temporal unavailable).
                if (!did_mfx && umode != 2 && [MTLFXSpatialScalerDescriptor supportsDevice:device]) {
                    MTLFXSpatialScalerColorProcessingMode cm = (uflags & 1ull)
                        ? MTLFXSpatialScalerColorProcessingModeHDR
                        : MTLFXSpatialScalerColorProcessingModePerceptual;
                    struct mfx_spatial_key want;
                    memset(&want, 0, sizeof(want));
                    want.color_fmt = color_view.pixelFormat;
                    want.in_w = color_view.width; want.in_h = color_view.height;
                    want.out_w = out_w; want.out_h = out_h;
                    want.mode = cm;
#if WINMAC_HAVE_MTL4FX
                    if (mtl4_fx_enabled()) {
                        id<MTL4FXSpatialScaler> ss4 = (id<MTL4FXSpatialScaler>)mtl4_get_spatial_scaler(want, &cb_retain);
                        if (ss4 && (color_view.usage & ss4.colorTextureUsage) == ss4.colorTextureUsage) {
                            if (!cb_retain) cb_retain = [NSMutableArray new];
                            id<MTLTexture> out_tex = ensure_mfx_out(out_w, out_h, ss4.outputTextureUsage, cb_retain);
                            if (out_tex) {
                                M4_END_CE4();
                                M4_END_R4();
                                ss4.colorTexture = color_view;
                                ss4.outputTexture = out_tex;
                                ss4.inputContentWidth = in_w;
                                ss4.inputContentHeight = in_h;
                                mtl4_sync_before_fx(cb4);
                                ss4.fence = mtl4_fence;
                                if (gt4_heap && gt_n < GT_MAX) {
                                    [cb4 writeTimestampIntoHeap:(id<MTL4CounterHeap>)gt4_heap atIndex:(NSUInteger)(2 * gt_n)];
                                    gt_cur = &gt_rec[gt_n]; memset(gt_cur, 0, sizeof(*gt_cur)); M4_GT_PRE();
                                    gt_cur->kind = 0; gt_cur->calls = 1;
                                    gt_cur->pipe = GT_MFX_SPATIAL; gt_cur->pipes = 1; gt_cur->last_pipe = GT_MFX_SPATIAL;
                                }
                                M4_SAMPLE_BEGIN(1u << NSM_MFX);
                                [ss4 encodeToCommandBuffer:cb4];
                                M4_SAMPLE_END();
                                ss4.colorTexture = nil; ss4.outputTexture = nil;
                                if (gt4_heap && gt_cur) {
                                    [cb4 writeTimestampIntoHeap:(id<MTL4CounterHeap>)gt4_heap atIndex:(NSUInteger)(2 * gt_n + 1)];
                                    gt_n++; gt_cur = NULL;
                                }
                                mtl4_need_queue_bar = 1;
                                mtl4_rfence_armed = 0;
                                mtl4_last_was_render = 0;
                                id<MTLComputePipelineState> fp = mfx_finish_pipeline(dst_rgb9e5 ? 1 : 0);
                                if (fp) {
                                    struct mfx_finish_args fa = { out_w, out_h, use_sharp, 0.0f };
                                    M4_PREP_DISPATCH();
                                    if (ok) {
                                        [ce4 setComputePipelineState:fp];
                                        M4_RESET_C();
                                        [at_c setTexture:out_tex.gpuResourceID atIndex:0];
                                        [at_c setTexture:dst_tex.gpuResourceID atIndex:1];
                                        [at_c setAddress:M4_TLAB(&fa, sizeof(fa)) atIndex:0];
                                        [ce4 dispatchThreadgroups:MTLSizeMake((out_w + 7) / 8, (out_h + 7) / 8, 1)
                                            threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
                                        [ce4 barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                                                     visibilityOptions:MTL4VisibilityOptionDevice];
                                        ce4_stages_dirty |= MTLStageDispatch;
                                        compute_dirty = 0;
                                        did_mfx = 1;
                                    }
                                }
                            }
                        }
                    }
#endif
                    if (!did_mfx && (!mfx_spatial || memcmp(&mfx_spatial_k, &want, sizeof(want)) != 0)) {
                        if (mfx_spatial) {
                            if (!cb_retain) cb_retain = [NSMutableArray new];
                            [cb_retain addObject:mfx_spatial];
                            mfx_spatial = nil;
                        }
                        MTLFXSpatialScalerDescriptor *sd = [MTLFXSpatialScalerDescriptor new];
                        sd.colorTextureFormat = want.color_fmt;
                        sd.outputTextureFormat = MTLPixelFormatRGBA16Float;
                        sd.inputWidth = want.in_w; sd.inputHeight = want.in_h;
                        sd.outputWidth = want.out_w; sd.outputHeight = want.out_h;
                        sd.colorProcessingMode = want.mode;
                        mfx_spatial = [sd newSpatialScalerWithDevice:device];
                        if (mfx_spatial) mfx_spatial_k = want;
                    }
                    if (!did_mfx && mfx_spatial && (color_view.usage & mfx_spatial.colorTextureUsage) == mfx_spatial.colorTextureUsage) {
                        if (!cb_retain) cb_retain = [NSMutableArray new];
                        id<MTLTexture> out_tex = ensure_mfx_out(out_w, out_h, mfx_spatial.outputTextureUsage, cb_retain);
                        if (out_tex) {
                            M4_FLUSH_MID_CB(0);
                            if (!ok) break;
                            mfx_spatial.colorTexture = color_view;
                            mfx_spatial.outputTexture = out_tex;
                            mfx_spatial.inputContentWidth = in_w;
                            mfx_spatial.inputContentHeight = in_h;
                            mfx_spatial.fence = nil;
                            id<MTLCommandBuffer> mfx_cb = [queue commandBuffer];
                            mtl4_sync_to_m3(mfx_cb);
                            [mfx_spatial encodeToCommandBuffer:mfx_cb];
                            mfx_spatial.colorTexture = nil; mfx_spatial.outputTexture = nil;
                            mtl4_sync_from_m3(mfx_cb);
                            [mfx_cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
                                atomic_fetch_sub(&cb_inflight, 1);
                                if (done.status == MTLCommandBufferStatusError && error_word) atomic_fetch_add(error_word, 1);
                                else if (gpu_word && done.status == MTLCommandBufferStatusCompleted
                                         && done.GPUEndTime > done.GPUStartTime && (done.GPUEndTime - done.GPUStartTime) < 60.0) {
                                    atomic_fetch_add(gpu_word, (u64)((done.GPUEndTime - done.GPUStartTime) * 1e9));
                                }
                            }];
                            atomic_fetch_add(&cb_inflight, 1);
                            commit_timed(mfx_cb);
                            id<MTLComputePipelineState> fp = mfx_finish_pipeline(dst_rgb9e5 ? 1 : 0);
                            if (fp) {
                                struct mfx_finish_args fa = { out_w, out_h, use_sharp, 0.0f };
                                M4_PREP_DISPATCH();
                                if (ok) {
                                    [ce4 setComputePipelineState:fp];
                                    M4_RESET_C();
                                    [at_c setTexture:out_tex.gpuResourceID atIndex:0];
                                    [at_c setTexture:dst_tex.gpuResourceID atIndex:1];
                                    [at_c setAddress:M4_TLAB(&fa, sizeof(fa)) atIndex:0];
                                    [ce4 dispatchThreadgroups:MTLSizeMake((out_w + 7) / 8, (out_h + 7) / 8, 1)
                                        threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
                                    [ce4 barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                                                 visibilityOptions:MTL4VisibilityOptionDevice];
                                    ce4_stages_dirty |= MTLStageDispatch;
                                    compute_dirty = 0;
                                    did_mfx = 1;
                                }
                            }
                        }
                    }
                }
                if (!did_mfx) {
                    id<MTLComputePipelineState> sp = spatial_upscale_pipeline(dst_rgb9e5);
                    if (!sp) { ok = 0; break; }
                    uint32_t sizes[4] = { in_w, in_h, out_w, out_h };
                    M4_PREP_DISPATCH();
                    if (!ok) break;
                    if (compute_dirty) {
                        [ce4 barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                                     visibilityOptions:MTL4VisibilityOptionDevice];
                    }
                    [ce4 setComputePipelineState:sp];
                    M4_RESET_C();
                    [at_c setTexture:color_view.gpuResourceID atIndex:0];
                    [at_c setTexture:dst_tex.gpuResourceID atIndex:1];
                    [at_c setAddress:M4_TLAB(sizes, sizeof(sizes)) atIndex:0];
                    [ce4 dispatchThreadgroups:MTLSizeMake((out_w + 7) / 8, (out_h + 7) / 8, 1)
                        threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
                    [ce4 barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                                 visibilityOptions:MTL4VisibilityOptionDevice];
                    ce4_stages_dirty |= MTLStageDispatch;
                    compute_dirty = 0;
                }
                break;
            }
            case K_DRAIN: {
                if (len != 2) { ok = 0; break; }
                M4_FLUSH_MID_CB(o[0] != 0);
                break;
            }
            default:
                ok = 0;
            }
            if (!ok) break;
            at += len;
        }

        int stamped_mark = 0;
        if (ok && mtl4_gpu_trail_on() && mtl4_mark_buf && mtl4_mark_src) {
            u64 mark_val = last_serial + 1;
            ((u64 *)mtl4_mark_src.contents)[slot] = mark_val;
            M4_PREP_BLIT();
            if (ok) {
                if (ce4_stages_dirty & M4_CE_ALL3) {
                    [ce4 barrierAfterEncoderStages:(ce4_stages_dirty & M4_CE_ALL3)
                               beforeEncoderStages:MTLStageBlit
                                 visibilityOptions:MTL4VisibilityOptionDevice];
                }
                [ce4 copyFromBuffer:mtl4_mark_src sourceOffset:(NSUInteger)(slot * sizeof(u64))
                           toBuffer:mtl4_mark_buf destinationOffset:0 size:sizeof(u64)];
                ce4_stages_dirty |= MTLStageBlit;
                stamped_mark = 1;
            }
        }

        M4_END_CE4();
        M4_END_R4();
        free(clamped_at);
        free(rect_offs);

        if (!ok) {
            if (cb_open) [cb4 endCommandBuffer];
            if (mid_committed) {
                u64 err_serial = ++last_serial;
                atomic_store_explicit(&mtl4_last_serial_pub, err_serial, memory_order_release);
                if (scratch_used_slot >= 0) m4_scratch_serial[scratch_used_slot] = err_serial;
                if (rt_used_slot >= 0) m4_rt_serial[rt_used_slot] = err_serial;
                if (event) [q4 signalEvent:event value:err_serial];
            }
            if (gt4_heap) mtl4_gt_release(gt4_heap);
            if (capture) atomic_store_explicit(&capture->busy, 0, memory_order_release);
            if (unres_list) { for (id<MTLAllocation> al in unres_list) unresident(al); }
            if (cb_open) dispatch_semaphore_signal(mtl4_sem[slot]);
            a->bad = at;
            a->ok = 0;
            pthread_mutex_unlock(&submit_lock);
            return 0;
        }

        os_unfair_lock_lock(&residency_lock);
        drain_pending_residency();
        if (residency_dirty) {
            u64 t0 = commit_begin();
            pace_residency(residency);
            if (keep_ms() || detach_on()) keep_resident();
            residency_dirty = 0;
            commit_took(t0, "submit_mtl4");
        }
        os_unfair_lock_unlock(&residency_lock);

        [cb4 endCommandBuffer];
        u64 serial = ++last_serial;
        atomic_store_explicit(&mtl4_last_serial_pub, serial, memory_order_release);
        if (scratch_used_slot >= 0) {
            m4_scratch_serial[scratch_used_slot] = serial;
            pack_pending[scratch_used_slot] = did_pack && scratch != nil;
        }
        if (rt_used_slot >= 0) m4_rt_serial[rt_used_slot] = serial;

        dispatch_semaphore_t done_sem = mtl4_sem[slot];
        id done_gth = gt4_heap;
        int done_gtn = gt_n;
        struct gt_rec *done_gtr = NULL;
        if (done_gth && done_gtn > 0) {
            done_gtr = malloc((size_t)done_gtn * sizeof(struct gt_rec));
            if (done_gtr) memcpy(done_gtr, gt_rec, (size_t)done_gtn * sizeof(struct gt_rec));
        }

        NSMutableArray<id<MTLAllocation>> *sub4_defer_unres = defer_unresident_take();
        uint32_t cb_qgen = atomic_load_explicit(&mtl4_queue_gen, memory_order_relaxed);
        MTL4CommitOptions *opts = [MTL4CommitOptions new];
        u64 end_commit_ns = now_ns();
        [opts addFeedbackHandler:^(id<MTL4CommitFeedback> fb) {
            atomic_fetch_sub(&cb_inflight, 1);
            mtl4_slow_note("submit", end_commit_ns, 0, 0, fb.GPUStartTime, fb.GPUEndTime);
            atomic_store(&cb_last_done_ns, now_ns());
            int fb_ok = (fb.error == nil);
            if (fb.error) {
                if (error_word) atomic_fetch_add(error_word, 1);
                mtl4_note_fault_gen("submit", serial, cb_qgen, fb.error);
                mtl4_note_stall("submit", serial, cb_qgen, fb.GPUStartTime, fb.GPUEndTime);
            } else {
                mtl4_note_stall("submit", serial, cb_qgen, fb.GPUStartTime, fb.GPUEndTime);
                if (gpu_word && fb.GPUEndTime > fb.GPUStartTime && (fb.GPUEndTime - fb.GPUStartTime) < 60.0)
                    atomic_fetch_add(gpu_word, (u64)((fb.GPUEndTime - fb.GPUStartTime) * 1e9));
            }
            if (done_gth) mtl4_gt_account_and_release(done_gth, done_gtr, done_gtr ? done_gtn : 0);
            free(done_gtr);
            if (cb_post_done) { for (void (^blk)(int) in cb_post_done) blk(fb_ok); }
            if (unres_list) { for (id<MTLAllocation> al in unres_list) unresident(al); }
            defer_unresident_drain(sub4_defer_unres);
            (void)cb_retain;
            mtl4_comp_mark(serial);
            dispatch_semaphore_signal(done_sem);
            if (capture) native_sample_done(capture, fb_ok, fb.GPUEndTime - fb.GPUStartTime);
        }];

        atomic_fetch_add(&cb_inflight, 1);
        atomic_store(&cb_last_commit_ns, now_ns());
        [q4 commit:&cb4 count:1 options:opts];
        [q4 signalEvent:event value:serial];
        if (stamped_mark) mtl4_mark_expected = serial;
        mtl4_last_on_m3 = 0;

        // Offline submissions have no presentation callback.
        if (rt_trace) native_rt_report(&rt_totals);
        if (rt_trace && rt_pack) native_pack_report(&pack_totals);
        if (rt_trace && (float3_on || dup_metrics)) native_decode_report(&decode_totals, dup_metrics);
        a->serial = serial;
        a->ok = 1;
        pthread_mutex_unlock(&submit_lock);
        return 0;
    }

#undef M4_TLAB
#undef M4_SAMPLE_BEGIN
#undef M4_SAMPLE_END
#undef M4_GT_PRE
#undef M4_RESET_C
#undef M4_RESET_R
#undef M4_BLIT_RESET
#undef M4_END_R4
#undef M4_SIZE_FLUSH
#undef M4_END_CE4
#undef M4_OPEN_CE4
#undef M4_PREP_DISPATCH
#undef M4_PREP_BLIT
#undef M4_PREP_ACCEL
#undef M4_BLIT_BARRIER
#undef M4_GT_OWN
#undef M4_GT_OWNED
#undef M4_MESH_DIRTY_WAR
#undef M4_FLUSH_MID_CB
}

static NTSTATUS submit_mtl4(struct submit_args *a)
{
    if (@available(macOS 26.0, *)) return submit_mtl4_impl(a);
    return 0;
}

#else

static NTSTATUS submit_mtl4(struct submit_args *a) { (void)a; return 0; }

#endif
