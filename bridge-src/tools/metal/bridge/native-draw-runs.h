#pragma once
#include <stdint.h>

// Several MTLBuffers can fit in a single 32-bit *relative* address range.
// Collect aligned offsets on the original CPU pass, resolving one immutable
// gpuAddress per distinct handle only after the batch has qualified. Even
// handles wrapping the same pages retain their own GPU addresses.
//
// Packed draws use the existing DRAW_STREAM kernel. Single-record short
// draws retain their own kernel and independent per-job budget operation.
// The shared origin is an integer. The kernel adds the offset in ulong before
// converting to a pointer, so no pointer arithmetic crosses resource bounds.
enum { NativeDrawRunKeys = 32 };
typedef struct {
    uint64_t key[NativeDrawRunKeys], base[NativeDrawRunKeys];
    uint64_t low[NativeDrawRunKeys], high[NativeDrawRunKeys];
    uint64_t origin, span, occupied;
    uint32_t count, last, jobs, current, longest, transitions, max_kind;
    uint8_t slots[64];
} NativeDrawRuns;

static inline void native_draw_runs_init(NativeDrawRuns *p)
{
    // Never clear an entire dictionary for an empty or single-source pass.
    p->count = p->last = p->jobs = p->current = p->longest = p->transitions = 0;
    p->max_kind = 0;
    p->origin = p->span = p->occupied = 0;
}

// Repeat hits need one handle comparison. On a transition use a half-full
// table with full-key equality, including handles sharing the same low bits.
static inline uint32_t native_draw_runs_find(const NativeDrawRuns *p, uint64_t key, uint32_t *slot)
{
    if (p->count && p->key[p->last] == key) return p->last;
    uint32_t i = (uint32_t)((key * UINT64_C(0x9e3779b97f4a7c15)) >> 58);
    while (p->occupied & (UINT64_C(1) << i)) {
        const uint32_t j = p->slots[i];
        if (p->key[j] == key) return j;
        i = (i + 1u) & 63u;
    }
    if (slot) *slot = i;
    return p->count;
}

// The caller stops on the first failure. Never inspect argument buffers.
// Offset extrema are per handle, not a conservative window over whole buffers.
static inline int native_draw_runs_short_note(NativeDrawRuns *p, const uint64_t *op)
{
    if (op[0] == 2 || op[0] > 5 || (op[0] >= 4 && op[8] > 4095) ||
        !op[1] || (op[2] & 3u) || op[4] != 1 || op[5] ||
        p->jobs == UINT32_MAX) return 0;
    uint32_t slot = 0;
    const uint32_t j = native_draw_runs_find(p, op[1], &slot);
    if (j == p->count) {
        if (j == NativeDrawRunKeys) return 0;
        p->slots[slot] = (uint8_t)j;
        p->occupied |= UINT64_C(1) << slot;
        p->key[j] = op[1];
        p->low[j] = p->high[j] = op[2];
        ++p->count;
    } else {
        if (op[2] < p->low[j]) p->low[j] = op[2];
        if (op[2] > p->high[j]) p->high[j] = op[2];
    }
    if (j != p->last) {
        ++p->transitions;
        p->last = j;
        p->current = 0;
    }
    if (op[0] > p->max_kind) p->max_kind = (uint32_t)op[0];
    ++p->jobs;
    if (++p->current > p->longest) p->longest = p->current;
    return 1;
}

static inline int native_draw_runs_note(NativeDrawRuns *p, const uint64_t *op)
{
    return op[0] <= 1 && native_draw_runs_short_note(p, op);
}

static inline int native_draw_runs_eligible(const NativeDrawRuns *p, uint64_t n,
                                            uint64_t descriptors, uint64_t used)
{
    // Keep short and single-source jobs on their existing routes. Demand
    // evidence of a contiguous run before looking up any GPU address.
    if (n < 64 || n != p->jobs || p->count < 2 || p->max_kind > 1 || p->longest < 8 ||
        used < 16 || used > UINT32_MAX || (used & (descriptors ? 3u : 15u))) return 0;
    // Interleaved scratch still reserves 16*n bytes before 32*n outputs.
    if (!descriptors) return n <= (UINT32_MAX - used) / 48u;
    // Separate scratch retains 20-byte outputs. Require room for the whole
    // fixed 16-byte stream header and a padded four-byte code per lane.
    const uint64_t bytes = 16u + ((4u * n + 15u) & ~UINT64_C(15));
    return !(descriptors & 15u) && descriptors <= UINT32_MAX && descriptors >= used &&
           n <= (descriptors - used) / 20u && bytes <= UINT32_MAX - descriptors;
}

static inline int native_draw_runs_short_eligible(const NativeDrawRuns *p, uint64_t n,
                                                  uint64_t descriptors, uint64_t used)
{
    if (n < 8 || n != p->jobs || p->count < 2 || used < 16 || used > UINT32_MAX ||
        (used & (descriptors ? 3u : 15u))) return 0;
    // Short jobs use the previous 48*n reservation in interleaved scratch,
    // preserving all 32-byte output offsets, including geometry arguments.
    if (!descriptors) return n <= (UINT32_MAX - used) / 80u;
    // Only ordinary and mesh draws may use the 20-byte output layout.
    const uint64_t bytes = 16u + ((8u * n + 15u) & ~UINT64_C(15));
    return p->max_kind < 4 && !(descriptors & 15u) && descriptors <= UINT32_MAX &&
           descriptors >= used && n <= (descriptors - used) / 20u &&
           bytes <= UINT32_MAX - descriptors;
}

// Called after the CPU resolves base[0..count) for an eligible batch and
// before allocating scratch. Check the last byte of a 20-byte indexed draw,
// even if the highest entry happens to be a non-indexed 16-byte draw.
static inline int native_draw_runs_prepare(NativeDrawRuns *p)
{
    uint64_t first = UINT64_MAX, last = 0;
    p->origin = p->span = 0;
    if (p->count < 2) return 0;
    for (uint32_t j = 0; j < p->count; ++j) {
        const uint64_t base = p->base[j];
        if (!base || (base & 3u) || base > UINT64_MAX - 19u ||
            p->high[j] > UINT64_MAX - 19u - base) return 0;
        const uint64_t lo = base + p->low[j], hi = base + p->high[j];
        if (lo < first) first = lo;
        if (hi > last) last = hi;
    }
    p->span = last - first;
    if (p->span > UINT32_MAX - 3u) return 0;
    p->origin = first;
    p->last = 0;
    return 1;
}

// Replay exactly the same immutable K_INDIRECT operands in producer order.
// Short records keep their kind and vertex count in a separate metadata word.
static inline int native_draw_runs_short_code(NativeDrawRuns *p, const uint64_t *op, uint32_t *offset)
{
    const uint32_t j = native_draw_runs_find(p, op[1], 0);
    if (j == p->count || !p->origin || op[2] < p->low[j] || op[2] > p->high[j] ||
        (op[2] & 3u)) return 0;
    p->last = j;
    *offset = (uint32_t)(p->base[j] + op[2] - p->origin);
    return 1;
}

// Packed records use bit 0 for the original indexed flag.
static inline int native_draw_runs_code(NativeDrawRuns *p, const uint64_t *op, uint32_t *code)
{
    if (op[0] > 1 || !native_draw_runs_short_code(p, op, code)) return 0;
    *code |= (uint32_t)op[0];
    return 1;
}

// Promote the previously checked single-source prefix without rescanning.
// Every admitted prefix is homogeneous in handle, not necessarily draw kind.
static inline int native_draw_runs_seed(NativeDrawRuns *p, uint64_t handle, uint32_t low,
                                       uint32_t high, uint32_t kind, uint64_t jobs)
{
    if (!handle || !jobs || jobs >= UINT32_MAX || low > high || ((low|high)&3u) ||
        kind>5 || kind==2 || p->count || p->jobs) return 0;
    uint32_t slot=0;
    native_draw_runs_find(p,handle,&slot);
    p->slots[slot]=0;
    p->occupied=UINT64_C(1)<<slot;
    p->key[0]=handle;
    p->low[0]=low;
    p->high[0]=high;
    p->max_kind=kind;
    p->count=1;
    p->jobs=p->current=p->longest=(uint32_t)jobs;
    return 1;
}
