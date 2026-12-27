#pragma once
#include <stdint.h>
#include <inttypes.h>
#include <stdio.h>

// Only for CPU-validated single-record compute jobs without a count buffer.
// The argument address points to live GPU data, never read back by the CPU.
typedef struct {
    uint64_t input;
    uint32_t offset, limit;
} NativeSingleJob;
_Static_assert(sizeof(NativeSingleJob) == 16, "SingleJob ABI");

static inline NativeSingleJob native_single_job(uint64_t input, uint32_t offset, const uint64_t *op)
{
    return (NativeSingleJob){input, offset, (uint32_t)op[7]};
}

// For a dense batch with a fixed cap the only variable input is its GPU
// address. The dispatch table carries the output base. The CPU still
// resolves every handle separately, retaining aliases and the full 64 bits.
static inline uint64_t native_pointer_bytes(uint64_t n, int fixed, int single, int xyz,
                                             uint64_t descriptors, uint64_t first, int eligible)
{
    if (!eligible || !fixed || !single || !xyz || !descriptors || n < 9 ||
        (first & 3) || first < 16 || first > UINT32_MAX ||
        n > (UINT32_MAX - first) / 12u) return 0;
    return (n * sizeof(uint64_t) + 15u) & ~UINT64_C(15);
}

// V22's table is still used for narrow, tightly packed XYZ. A second
// variant prefixes the same full-width address list with one 64-bit word
// containing the shared uint cap and output stride. No pointer tagging.
// A third PSO specializes exactly (1<<20,12), removing the header
// load and dynamic stride multiply. Only after checking every command.
// mode 0 disables all, 1 selects V22 only, 2 enables the new variants.
enum {
    NativeGridSmall, NativeGridRecord, NativeGridMixed, NativeGridXYZ,
    NativeGridRoute, NativeGridOff, NativeGridRange, NativeGridPipeline, NativeGridReasons
};
typedef struct {
    uint64_t bytes, reservation, header;
    unsigned variant, reason;
} NativeGridRun;

static inline NativeGridRun native_grid_run(uint64_t n, int fixed, int common, uint32_t limit,
    int single, int xyz, uint64_t descriptors, uint64_t used, int eligible, int mode)
{
    NativeGridRun run = {0};
    if (n < 9) run.reason = NativeGridSmall;
    else if (!single) run.reason = NativeGridRecord;
    else if (!common) run.reason = NativeGridMixed;
    else if (!xyz) run.reason = NativeGridXYZ;
    else if (!eligible) run.reason = NativeGridRoute;
    else if (!mode || (mode == 1 && (!fixed || !descriptors))) run.reason = NativeGridOff;
    else {
        const uint64_t stride = descriptors ? 12u : 16u;
        // Interleaved jobs reserve the exact same 16*n descriptor prefix
        // as V22. No indirect argument moves, including later consumers.
        const uint64_t per_job = descriptors ? stride : stride + sizeof(NativeSingleJob);
        if ((used & (descriptors ? 3u : 15u)) || used < 16 || used > UINT32_MAX ||
            n > (UINT32_MAX - used) / per_job ||
            (descriptors && ((descriptors & 15u) || descriptors > UINT32_MAX ||
                used + n * stride > descriptors || n > (UINT32_MAX - descriptors) / sizeof(NativeSingleJob)))) {
            run.reason = NativeGridRange;
            return run;
        }
        run.reason = NativeGridPipeline; // Count this only if the PSO is unavailable.
        if ((fixed || limit == (1u << 20)) && descriptors) {
            run.variant = fixed ? 1 : 3;
            run.bytes = native_pointer_bytes(n, 1, single, xyz, descriptors, used, eligible);
        } else {
            run.variant = 2;
            run.header = (stride << 32) | limit;
            run.bytes = ((n + 1) * sizeof(uint64_t) + 15u) & ~UINT64_C(15);
        }
        run.reservation = descriptors ? run.bytes : n * sizeof(NativeSingleJob);
    }
    return run;
}

typedef struct {
    uint64_t compute_batches, compute_jobs, retired, rejects;
    uint64_t pointer_batches, pointer_jobs, pointer_bytes_saved;
    uint64_t run_jobs, wide_jobs, interleaved_jobs, trimmed_jobs, team_jobs, team_groups;
    uint64_t skipped[NativeGridReasons];
} NativePackStats;

static inline void native_pack_report(const NativePackStats *s)
{
    fprintf(stderr, "winmac_metal: RT pack compute_batches=%" PRIu64 " compute_jobs=%" PRIu64
            " retired=%" PRIu64 " rejects=%" PRIu64 "\n",
            s->compute_batches, s->compute_jobs, s->retired, s->rejects);
    fprintf(stderr, "winmac_metal: compute pointer_batches=%" PRIu64 " pointer_jobs=%" PRIu64
            " pointer_bytes_saved=%" PRIu64 "\n",
            s->pointer_batches, s->pointer_jobs, s->pointer_bytes_saved);
    fprintf(stderr, "winmac_metal: compute team jobs=%" PRIu64 " groups=%" PRIu64 "\n",
            s->team_jobs, s->team_groups);
    // Expanded, wide and interleaved counts overlap. Skip reasons partition
    // the remaining jobs, in native_grid_run order, with no GPU queries.
    fprintf(stderr, "winmac_metal: compute runs expanded_jobs=%" PRIu64 " cap_1m_jobs=%" PRIu64
            " interleaved_jobs=%" PRIu64 " trimmed_jobs=%" PRIu64 " skip_small=%" PRIu64 " skip_record=%" PRIu64
            " skip_cap=%" PRIu64 " skip_xyz=%" PRIu64 " skip_route=%" PRIu64
            " skip_off=%" PRIu64 " skip_range=%" PRIu64 " skip_pso=%" PRIu64 "\n",
            s->run_jobs, s->wide_jobs, s->interleaved_jobs, s->trimmed_jobs,
            s->skipped[NativeGridSmall], s->skipped[NativeGridRecord], s->skipped[NativeGridMixed],
            s->skipped[NativeGridXYZ], s->skipped[NativeGridRoute], s->skipped[NativeGridOff],
            s->skipped[NativeGridRange], s->skipped[NativeGridPipeline]);
}

static inline int native_pack_size(uint64_t jobs)
{
    // Larger batches had no repeatable end-to-end win with real indirect consumers.
    return jobs >= 2 && jobs <= 8;
}

// 32 + 16 + 16 bits fit in ulong. Test XY separately even for zero Z.
// A group of eight records costs at most 8 * 2^26, which fits in uint.
static const char *NATIVE_PACK_SOURCE =
    "#include <metal_stdlib>\nusing namespace metal;\n"
    "struct SingleJob { ulong input; uint offset, limit; };\n"
    "static uint single_grid(device const uint *a, device uint *d, uint widest) {\n"
    "    uint x = a[0] <= widest ? a[0] : 65535u;\n"
    "    uint y = min(a[1], 65535u), z = min(a[2], 65535u);\n"
    "    ulong xy = ulong(x) * y, xyz = xy * z;\n"
    "    bool valid = max(xy, xyz) <= (1u << 20);\n"
    "    d[0] = valid ? x : 0u; d[1] = valid ? y : 0u; d[2] = valid ? z : 0u;\n"
    "#ifndef NATIVE_GRID_XYZ\n"
    "    d[3] = 0; d[4] = 0;\n"
    "#endif\n"
    "    return valid ? uint(xyz) * 64u : 0u;\n"
    "}\n"
    "static bool reserve_work(device atomic_uint *budget, uint cost) {\n"
    "    uint used = atomic_load_explicit(budget, memory_order_relaxed);\n"
    "    while (cost <= (1u << 27) - min(used, 1u << 27)) {\n"
    "        if (atomic_compare_exchange_weak_explicit(budget, &used, used + cost,\n"
    "                memory_order_relaxed, memory_order_relaxed)) return true;\n"
    "    }\n"
    "    return false;\n"
    "}\n"
    "kernel void native_single(device const SingleJob *jobs [[buffer(0)]],\n"
    "        device atomic_uint *budget [[buffer(1)]], device uchar *base [[buffer(2)]],\n"
    "        uint i [[thread_position_in_grid]], ushort lane [[thread_index_in_simdgroup]]) {\n"
    "    SingleJob r = jobs[i];\n"
    "    device uint *dst = (device uint *)(base + r.offset);\n"
    "    uint cost = single_grid((device const uint *)r.input, dst, r.limit);\n"
    "    uint total = simd_sum(cost);\n"
    "    if (!total) return;\n"
    "    uint paid = 0;\n"
    "    if (!lane) paid = reserve_work(budget, total);\n"
    "    if (simd_broadcast_first(paid) || !cost) return;\n"
    "    // A partial group must not reject smaller records that still fit.\n"
    "    if (!reserve_work(budget, cost)) {\n"
    "        atomic_fetch_add_explicit(budget + 1, 1u, memory_order_relaxed);\n"
    "        dst[0] = 0;\n"
    "    }\n"
    "}\n";
