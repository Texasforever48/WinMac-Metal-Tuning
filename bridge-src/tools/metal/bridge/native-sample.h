#pragma once
// Sparse, submission-based Metal 4 diagnostics. Keep the regular profiler
// completely separate: its enabled state changes batching and encoder splits.
#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>

enum { NSM_SLOTS = 4, NSM_MAX = 512, NSM_LOG_MAX = 4096,
       NSM_HANDLES = 8, NSM_PIPE_LIMIT = 16, NSM_TOO_MANY = NSM_HANDLES + 1, NSM_MISSING };
enum NativeSampleKind {
    NSM_RENDER, NSM_COMPUTE, NSM_INDIRECT, NSM_BLIT, NSM_BLAS, NSM_TLAS,
    NSM_RT_AUX, NSM_RT_GEOM, NSM_POST, NSM_MFX, NSM_MIXED, NSM_MIXED_RT,
    NSM_MIXED_INDIRECT, NSM_COUNT
};

typedef struct {
    uint64_t submit, seq;
    unsigned rate, index, pick, seed, pipe_left;
} NativeSamplePlan;

// Pick one submission per block, avoiding phase lock with repeated CB patterns.
// Called only under submit_lock. Zero, malformed and out-of-range values are off.
static inline unsigned native_sample_rate(const char *v)
{
    if (!v) return 0;
    unsigned n = 0;
    for (; *v; ++v) {
        if (*v < '0' || *v > '9') return 0;
        n = n * 10u + (unsigned)(*v - '0');
        if (n > 1000000) return 0;
    }
    return n;
}

static inline int native_sample_pick(NativeSamplePlan *p)
{
    if (!p->rate) return 0;
    if (!p->index) {
        p->seed = p->seed * 1664525u + 1013904223u;
        p->pick = (unsigned)(((uint64_t)p->seed * p->rate) >> 32);
    }
    int selected = p->index == p->pick;
    if (++p->index == p->rate) p->index = 0;
    ++p->submit;
    p->seq += selected;
    if (selected) p->pipe_left = NSM_PIPE_LIMIT;
    return selected;
}

typedef struct {
    _Atomic int busy;
    unsigned slot, part, rate, used, overflow, mask, dropped;
    uint64_t submit, seq, hz;
    uint8_t kinds[NSM_MAX];
    uint8_t counts[NSM_MAX];
    uint64_t handles[NSM_MAX][NSM_HANDLES];
    NativeSamplePlan *plan; // submit thread only; callbacks use the frozen budget
    unsigned pipe_budget;
} NativeSample;

// Record distinct shader handles in order. One missing identity invalidates
// the entire set. Never resolve the handles to objects or inspect their data.
static inline void native_sample_handle(NativeSample *s, uint64_t handle)
{
    if (!s || s->used >= NSM_MAX) return;
    unsigned i = s->used, n = s->counts[i];
    if (n > NSM_HANDLES) return;
    if (!handle) { s->counts[i] = NSM_MISSING; return; }
    for (unsigned j = 0; j < n; ++j) if (s->handles[i][j] == handle) return;
    if (n == NSM_HANDLES) { s->counts[i] = NSM_TOO_MANY; return; }
    s->handles[i][n] = handle;
    ++s->counts[i];
}

// The indirect path includes its argument clamp, when present. A shader
// name or a reflection pass cannot be inferred from the dispatch dimensions.
static inline unsigned native_sample_dispatch(uint64_t kind)
{
    switch (kind) {
    case K_INDIRECT: return NSM_INDIRECT;
    case K_RT_VIEW: case K_RT_DECODE: case K_RT_POSITIONS: return NSM_RT_GEOM;
    case K_TEMPORAL_UPSCALE: case K_SPATIAL_UPSCALE:
    case K_RAIN_RESOLVE: case K_WIRE_RESOLVE: return NSM_POST;
    default: return NSM_COMPUTE;
    }
}

static inline unsigned native_sample_kind(unsigned mask)
{
    if (!mask) return NSM_MIXED;
    if (!(mask & (mask - 1))) return (unsigned)__builtin_ctz(mask);
    // Exclusive buckets. RT data preparation takes precedence if a region
    // also contains indirect work. Neither bucket identifies a material.
    if (mask & ((1u << NSM_BLAS) | (1u << NSM_TLAS) | (1u << NSM_RT_AUX) | (1u << NSM_RT_GEOM)))
        return NSM_MIXED_RT;
    return mask & (1u << NSM_INDIRECT) ? NSM_MIXED_INDIRECT : NSM_MIXED;
}

typedef struct {
    uint64_t ticks[NSM_COUNT];
    unsigned valid;
    unsigned logged, overflow, missing, omitted;
    unsigned regions[NSM_PIPE_LIMIT];
} NativeSampleTotals;

static inline NativeSampleTotals native_sample_sum(const NativeSample *s, const uint64_t *ticks, size_t bytes)
{
    NativeSampleTotals t = {0};
    if (!ticks || bytes < 2 * s->used * sizeof(*ticks) || !s->hz) return t;
    for (unsigned i = 0; i < s->used; ++i) {
        uint64_t a = ticks[2*i], b = ticks[2*i+1];
        if (!a || b <= a || b == UINT64_MAX || b - a > 60.0 * s->hz) continue;
        t.ticks[s->kinds[i]] += b - a;
        ++t.valid;
        if (s->kinds[i] != NSM_COMPUTE && s->kinds[i] != NSM_INDIRECT) continue;
        if (s->counts[i] == NSM_TOO_MANY) ++t.overflow;
        else if (!s->counts[i] || s->counts[i] == NSM_MISSING) ++t.missing;
        else if (t.logged >= s->pipe_budget) ++t.omitted;
        else t.regions[t.logged++] = i;
    }
    return t;
}

#ifdef __OBJC__
// The submit thread owns acquisition. A feedback handler hands the slot
// back only after resolution. Never wait for a slot, dispatch or timestamp.
static id native_sample_heaps[NSM_SLOTS];
static NativeSample *native_sample_acquire(NativeSamplePlan *p, unsigned part)
    API_AVAILABLE(macos(26.0))
{
    static NativeSample slots[NSM_SLOTS];
    static unsigned issued, dropped;
    static uint64_t hz;
    if (issued >= NSM_LOG_MAX) return NULL;
    if (!hz && [device respondsToSelector:@selector(queryTimestampFrequency)])
        hz = [device queryTimestampFrequency];
    for (unsigned i = 0; hz && i < NSM_SLOTS; ++i) {
        NativeSample *s = &slots[i];
        if (atomic_load_explicit(&s->busy, memory_order_acquire)) continue;
        if (!native_sample_heaps[i]) {
            MTL4CounterHeapDescriptor *d = [MTL4CounterHeapDescriptor new];
            d.type = MTL4CounterHeapTypeTimestamp;
            d.count = 2 * NSM_MAX;
            native_sample_heaps[i] = [device newCounterHeapWithDescriptor:d error:nil];
            if (!native_sample_heaps[i]) { hz = 0; break; }
        }
        [(id<MTL4CounterHeap>)native_sample_heaps[i] invalidateCounterRange:NSMakeRange(0, 2 * NSM_MAX)];
        atomic_store_explicit(&s->busy, 1, memory_order_relaxed);
        s->slot = i; s->part = part; s->rate = p->rate; s->submit = p->submit;
        s->seq = p->seq; s->hz = hz; s->dropped = dropped;
        s->plan = p; s->pipe_budget = p->pipe_left;
        s->used = s->overflow = s->mask = 0;
        ++issued;
        return s;
    }
    if (!hz) {
        fprintf(stderr, "winmac_metal: native_sample_unavailable timestamp frequency or heap unavailable\n");
        issued = NSM_LOG_MAX;
    }
    ++dropped;
    return NULL;
}

static inline void native_sample_stamp(NativeSample *s, __unsafe_unretained id<MTL4CommandBuffer> cb,
    int end, unsigned mask) API_AVAILABLE(macos(26.0))
{
    if (s->used == NSM_MAX) { s->overflow += end; return; }
    [cb writeTimestampIntoHeap:(id<MTL4CounterHeap>)native_sample_heaps[s->slot] atIndex:2 * s->used + end];
    if (!end) { s->mask = mask; s->counts[s->used] = 0; return; }
    unsigned kind = native_sample_kind(s->mask), count = s->counts[s->used];
    s->kinds[s->used++] = (uint8_t)kind;
    // Reserve the shared per-submission budget before any callbacks race.
    // Invalid timestamps can leave a reservation unused across a mid-CB flush.
    if ((kind == NSM_COMPUTE || kind == NSM_INDIRECT) && count && count <= NSM_HANDLES && s->plan->pipe_left)
        --s->plan->pipe_left;
}

// Each native_pipe line is a subset of a single category already counted
// above. Several handles in one region share one duration, not one each.
static inline void native_sample_pipe(const NativeSample *s, unsigned i, const uint64_t *ticks)
{
    char text[NSM_HANDLES * 19 + 1];
    size_t pos = 0;
    for (unsigned j = 0; j < s->counts[i]; ++j) {
        int n = snprintf(text + pos, sizeof text - pos, "%s0x%" PRIx64, j ? "," : "", s->handles[i][j]);
        if (n < 0 || (size_t)n >= sizeof text - pos) return;
        pos += (size_t)n;
    }
    fprintf(stderr, "winmac_metal: native_pipe id=%" PRIu64 " part=%u region=%u kind=%s handles=%s us=%.0f\n",
            s->seq, s->part, i + 1, s->kinds[i] == NSM_INDIRECT ? "indirect" : "compute",
            text, (ticks[2*i+1] - ticks[2*i]) * 1e6 / s->hz);
}

// A timestamp observes completion of earlier work, not exclusive GPU time.
// Report the CB duration separately. A gap is not an estimate of wait time.
static void native_sample_done(NativeSample *s, int ok, double duration) API_AVAILABLE(macos(26.0))
{
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        @autoreleasepool {
            id<MTL4CounterHeap> heap = native_sample_heaps[s->slot];
            NSData *d = ok && s->used ? [heap resolveCounterRange:NSMakeRange(0, 2 * s->used)] : nil;
            NativeSampleTotals t = native_sample_sum(s, d.bytes, d.length);
            static const char *const labels[NSM_COUNT] = {
                "render","compute","indirect","blit","blas","tlas","rt_aux","rt_geom",
                "post","mfx","mixed","mixed_rt","mixed_indirect"
            };
            char text[768];
            size_t pos = 0;
            for (unsigned i = 0; i < NSM_COUNT; ++i) {
                int n = snprintf(text + pos, sizeof text - pos, " %s_us=%.0f", labels[i], t.ticks[i] * 1e6 / s->hz);
                if (n < 0 || (size_t)n >= sizeof text - pos) break;
                pos += (size_t)n;
            }
            text[pos] = 0;
            fprintf(stderr, "winmac_metal: native_sample id=%" PRIu64 " submit=%" PRIu64
                " part=%u rate=%u unit=us ok=%d cb_us=%.0f regions=%u valid=%u invalid=%u overflow=%u dropped=%u%s"
                " pipe_logged=%u pipe_overflow=%u pipe_missing=%u pipe_omitted=%u\n",
                s->seq, s->submit, s->part, s->rate, ok,
                ok && duration > 0 && duration < 60 ? duration * 1e6 : 0,
                s->used + s->overflow, t.valid, s->used - t.valid, s->overflow, s->dropped, text,
                t.logged, t.overflow, t.missing, t.omitted);
            for (unsigned i = 0; i < t.logged; ++i) native_sample_pipe(s, t.regions[i], d.bytes);
            atomic_store_explicit(&s->busy, 0, memory_order_release);
        }
    });
}
#endif
