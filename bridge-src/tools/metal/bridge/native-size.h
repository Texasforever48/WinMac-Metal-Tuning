#pragma once
// CPU-side diagnostics only. The Metal 4 submit lock already serializes this
// stream. Count encoded draw calls, including indirect records, not GPU work.
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    unsigned w, h, target_w, target_h;
    uint64_t count;
} NativeSizeBin;

typedef struct {
    NativeSizeBin bins[32];
    unsigned used;
    uint64_t total, overflow;
} NativeSizeHistogram;

typedef struct {
    unsigned in_w, in_h, out_w, out_h, color_w, color_h;
} NativeSizeSample;

typedef struct {
    NativeSizeHistogram scene, other, active;
    uint64_t clipped;
    unsigned changes, resource_changes, dynamic_flag, subrect, below_output, resets;
} NativeSizeWindow;

typedef struct {
    NativeSizeWindow window;
    NativeSizeSample last;
    uint64_t dispatches;
} NativeSizeLog;

static inline void native_size_add(NativeSizeHistogram *h, NativeSizeBin b)
{
    h->total += b.count;
    for (unsigned i = 0; i < h->used; ++i) {
        NativeSizeBin *p = &h->bins[i];
        if (p->w == b.w && p->h == b.h && p->target_w == b.target_w && p->target_h == b.target_h) {
            p->count += b.count;
            return;
        }
    }
    if (h->used < sizeof h->bins / sizeof h->bins[0]) h->bins[h->used++] = b;
    else h->overflow += b.count;
}

// Single-layer colour + depth is a scene candidate, not proof a particular
// pass is the world. Keep the distribution rather than assuming a fixed size.
static inline int native_size_scene(const uint64_t *pass)
{
    if (!pass[40] || pass[51] > 1) return 0;
    for (int i = 0; i < 8; ++i) if (pass[5*i]) return 1;
    return 0;
}

static inline unsigned native_size_extent(double v)
{
    return v > 0 && v < 4294967295.0 ? (unsigned)(v + 0.5) : 0;
}

// Flush one run of draws sharing viewport 0, scissor 0 and pass attachments.
static inline void native_size_draws(NativeSizeWindow *w, int scene, uint64_t count,
    double vw, double vh, unsigned tw, unsigned th, unsigned sw, unsigned sh)
{
    NativeSizeBin b = {native_size_extent(vw), native_size_extent(vh), tw, th, count};
    if (scene && (sw < b.w || sh < b.h)) w->clipped += count;
    native_size_add(scene ? &w->scene : &w->other, b);
}

static inline int native_size_tick(NativeSizeLog *log, NativeSizeSample s, uint64_t flags)
{
    NativeSizeWindow *w = &log->window;
    NativeSizeSample last = log->last;
    if (log->dispatches) {
        w->changes += s.in_w != last.in_w || s.in_h != last.in_h;
        w->resource_changes += s.color_w != last.color_w || s.color_h != last.color_h;
    }
    w->dynamic_flag += !!(flags & 0x40);
    w->resets += !!(flags & (1u << 16));
    w->subrect += s.in_w < s.color_w || s.in_h < s.color_h;
    w->below_output += s.in_w < s.out_w || s.in_h < s.out_h;
    native_size_add(&w->active, (NativeSizeBin){s.in_w, s.in_h, s.out_w, s.out_h, 1});
    log->last = s;
    ++log->dispatches;
    return log->dispatches == 1 || w->active.total == 120;
}

// Top three sizes by count. Rare dimensions beyond the fixed bin budget are
// accounted for explicitly, so the summary never implies complete coverage.
static inline void native_size_top(const NativeSizeHistogram *h, char text[256])
{
    NativeSizeBin top[3] = {0};
    for (unsigned i = 0; i < h->used; ++i) {
        NativeSizeBin b = h->bins[i];
        for (int k = 0; k < 3; ++k) {
            if (b.count <= top[k].count) continue;
            NativeSizeBin tmp = top[k];
            top[k] = b;
            b = tmp;
        }
    }
    int n = snprintf(text, 256, "%" PRIu64 "(overflow=%" PRIu64 ")", h->total, h->overflow);
    for (int k = 0; k < 3 && top[k].count && n > 0 && n < 256; ++k) {
        NativeSizeBin b = top[k];
        n += snprintf(text+n, 256-n, ",%ux%u@%ux%u:%" PRIu64, b.w, b.h, b.target_w, b.target_h, b.count);
    }
}

static inline void native_size_report(NativeSizeLog *log, unsigned dw, unsigned dh, unsigned mw, unsigned mh)
{
    NativeSizeSample s = log->last;
    NativeSizeWindow *w = &log->window;
    char active[256], scene[256], other[256];
    native_size_top(&w->active, active);
    native_size_top(&w->scene, scene);
    native_size_top(&w->other, other);
    fprintf(stderr, "winmac_metal: native_size dispatch=%" PRIu64 " in=%ux%u out=%ux%u color=%ux%u depth=%ux%u motion=%ux%u"
        " active@output=%s active_changes=%u color_changes=%u dynamic_flag=%u subrect=%u below_output=%u resets=%u"
        " scene_candidate_vp@target=%s smaller_scissor=%" PRIu64 " other_vp@target=%s\n",
        log->dispatches, s.in_w, s.in_h, s.out_w, s.out_h, s.color_w, s.color_h, dw, dh, mw, mh,
        active, w->changes, w->resource_changes, w->dynamic_flag, w->subrect, w->below_output, w->resets,
        scene, w->clipped, other);
    *w = (NativeSizeWindow){0};
}
