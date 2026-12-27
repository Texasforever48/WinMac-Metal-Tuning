#pragma once
#include <inttypes.h>
#include <stdio.h>

// Compute the clamp batch from CPU-owned command metadata only. The argument
// values and the command-buffer work budget are still checked on the GPU.
typedef struct {
    uint64_t jobs, end;
    int consecutive, all_single, fixed_limit, common_limit;
    uint32_t limit;
} NativeComputePlan;

static inline NativeComputePlan native_compute_plan(const uint64_t *w, uint64_t at, uint64_t words,
    const uint64_t *offsets, uint64_t k, uint64_t indirect, int direct_mode, int eligible)
{
    NativeComputePlan p = {0, at, eligible, eligible, eligible, eligible, 0};
    while (p.end < words) {
        const uint64_t h = w[p.end], kind = h & 0xffff, n = (h >> 16) & 0xffff;
        if (!n || n > words - p.end) { p.consecutive = p.all_single = 0; break; }
        if (kind == K_INDIRECT && n == 17 && w[p.end+1] == 2) {
            if (k >= indirect) { p.consecutive = p.all_single = 0; break; }
            const uint64_t *op = w + p.end + 1;
            if (!offsets[k] && op[1] && op[4] && !direct_dispatch(op, direct_mode)) {
                ++p.jobs;
                p.fixed_limit &= op[7] == 65535u;
                // WinMac's widest() may yield 2^20, not 65535. Never infer
                // the transmitted cap from the host or narrow a wide grid.
                if (p.jobs == 1) p.limit = (uint32_t)op[7];
                p.common_limit &= op[7] == p.limit;
                if (op[4] != 1 || op[5] || (op[2] & 3) || !op[8] || !op[13] || !op[14] || !op[15])
                    p.consecutive = p.all_single = 0;
            } else {
                p.consecutive = p.all_single = 0;
            }
            ++k;
        } else if (kind == K_DISPATCH && n == 12) {
            // A direct dispatch changes encoder sequencing, never the indirect
            // descriptors already gathered by the ordinary path. Require a
            // full inter-stage dependency or a restart for a mixed span.
            p.consecutive = 0;
        } else {
            break;
        }
        p.end += n;
    }
    return p;
}

// A one-job group has no competitors in clamp_batch's shared budget.
// Never move a new multi-job group, even if all records are singletons.
// A direct dispatch in the gather span does not consume this budget or
// count as a job. The caller enforces the full mixed-span dependency.
static inline int native_solo_dense(NativeComputePlan p, int enabled)
{
    return enabled && p.all_single && p.jobs == 1;
}

typedef struct {
    uint64_t batches, jobs, restarts_saved, fast_jobs, bindings, setters_saved;
    uint64_t solo_jobs, solo_mixed;
    // Piggyback on the existing 120-frame totals, no extra device reads.
    uint64_t depth16, depth32, shadow_reads, position_jobs, position_runs, mixed_joins;
} NativeRTStats;

// These are identities, not references to buffer contents. Only the preceding
// independent dispatch of the same RT pass can supply a binding. A new run
// always writes every slot it uses, including after an encoder boundary.
typedef struct { uint64_t handle, offset; } NativeRTBinding;
static inline int native_rt_rebind(NativeRTBinding *slot, uint64_t handle, uint64_t offset,
                                    int independent, NativeRTStats *stats)
{
    if (!stats) return 1;
    ++stats->bindings;
    if (independent && handle && slot->handle == handle && slot->offset == offset) {
        ++stats->setters_saved;
        return 0;
    }
    *slot = (NativeRTBinding){handle, offset};
    return 1;
}

static inline void native_rt_report(const NativeRTStats *s)
{
    fprintf(stderr, "winmac_metal: CPU RT totals compute_batches=%" PRIu64 " compute_jobs=%" PRIu64
        " encoder_restarts_saved=%" PRIu64 " fast_jobs=%" PRIu64 " geometry_bindings_saved=%" PRIu64 "/%" PRIu64
        " solo_jobs=%" PRIu64 " solo_mixed=%" PRIu64
        " d16=%" PRIu64 " d32=%" PRIu64 " shadow_reads=%" PRIu64
        " position_jobs=%" PRIu64 " position_runs=%" PRIu64 " mixed_joins=%" PRIu64 "\n",
        s->batches, s->jobs, s->restarts_saved, s->fast_jobs, s->setters_saved, s->bindings,
        s->solo_jobs, s->solo_mixed, s->depth16, s->depth32, s->shadow_reads,
        s->position_jobs, s->position_runs, s->mixed_joins);
}
