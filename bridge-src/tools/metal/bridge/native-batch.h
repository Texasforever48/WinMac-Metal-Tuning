#pragma once
#include <inttypes.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>

// All totals belong to the existing serial submission path. A stop reason is
// counted once per emitted run, including runs with just one input command.
typedef struct {
    uint64_t input, merged, end, barrier, other, invalid, handle, value, gap;
} NativeRuns;

typedef struct { uint64_t hits, queries; } NativeLookups;

typedef struct {
    NativeRuns fill, clear;
    uint64_t direct, empty, geometry, indirect, scaled;
    uint64_t raster_changed, setters_saved, index_hits, index_queries;
    NativeLookups heap, scratch, clamp_input, clamp_count;
    uint64_t scratch_map_reuses, direct_addr_reuses;
    uint64_t dispatches, root_bound, root_hits, root_bytes;
    uint64_t grid_calls, grid_padding, vertex_saved;
} NativeBatch;

static inline void native_batch_report(const NativeBatch *b)
{
    fprintf(stderr, "winmac_metal: CPU batch totals joined_fills=%" PRIu64 " duplicate_clears=%" PRIu64
        " empty_draws=%" PRIu64 " direct_checked=%" PRIu64 " geometry_passthrough=%" PRIu64
        " indirect_draw_commands=%" PRIu64 " scale_passthrough=%" PRIu64 " raster_changes=%" PRIu64
        " raster_setters_saved=%" PRIu64 " index_cache=%" PRIu64 "/%" PRIu64 " heap_cache=%" PRIu64 "/%" PRIu64 "\n",
        b->fill.merged, b->clear.merged, b->empty, b->direct, b->geometry, b->indirect, b->scaled,
        b->raster_changed, b->setters_saved, b->index_hits, b->index_queries, b->heap.hits, b->heap.queries);
    fprintf(stderr, "winmac_metal: CPU indirect totals scratch_gpu=%" PRIu64 "/%" PRIu64
        " clamp_input=%" PRIu64 "/%" PRIu64 " clamp_count=%" PRIu64 "/%" PRIu64
        " scratch_map_reuses=%" PRIu64 " direct_addr_reuses=%" PRIu64
        " root_bound=%" PRIu64 " root_hits=%" PRIu64 " root_bytes=%" PRIu64
        " grid_calls=%" PRIu64 " grid_padding=%" PRIu64 " vertex_saved=%" PRIu64 "\n",
        b->scratch.hits, b->scratch.queries, b->clamp_input.hits, b->clamp_input.queries,
        b->clamp_count.hits, b->clamp_count.queries, b->scratch_map_reuses, b->direct_addr_reuses,
        b->root_bound,b->root_hits,b->root_bytes,b->grid_calls,b->grid_padding,b->vertex_saved);
    for (int i = 0; i < 2; ++i) {
        const NativeRuns *r = i ? &b->clear : &b->fill;
        fprintf(stderr, "winmac_metal: batch %s inputs=%" PRIu64 " stops end=%" PRIu64 " barrier=%" PRIu64
            " other_op=%" PRIu64 " invalid=%" PRIu64 " handle=%" PRIu64 " value_or_shape=%" PRIu64 " gap=%" PRIu64 "\n",
            i ? "clear" : "fill", r->input, r->end, r->barrier, r->other, r->invalid, r->handle, r->value, r->gap);
    }
}

// Malformed lengths are left to the normal decoder's error handling.
static inline int native_empty_draw(uint64_t kind, uint64_t len, const uint64_t *o)
{
    switch (kind) {
    case K_DRAW:         return len==6 && (!o[2] || !o[3]);
    case K_DRAW_INDEXED: return len==9 && (!o[1] || !o[5]);
    case K_DRAW_MESH:    return len==7 && (!o[0] || !o[1] || !o[2]);
    default:             return 0;
    }
}

// Each bit corresponds to one Metal setter. Bias, slope and clamp share one.
enum { NB_CULL=1, NB_WIND=2, NB_FILL=4, NB_BIAS=8, NB_CLIP=16, NB_ALL=31 };
static inline unsigned native_raster_changes(const uint64_t *a, const uint64_t *b)
{
    return (a[0]!=b[0] ? NB_CULL : 0) | (a[1]!=b[1] ? NB_WIND : 0) |
           (a[2]!=b[2] ? NB_FILL : 0) | (a[3]!=b[3] || a[4]!=b[4] || a[5]!=b[5] ? NB_BIAS : 0) |
           (a[6]!=b[6] ? NB_CLIP : 0);
}

// Local to a single submit. The producer has already resolved all handles.
// Cache only immutable MTLBuffer properties, never contents or argument data.
typedef struct { uint64_t handle, address, length; } NativeBuffer;
static inline int native_buffer_hit(const NativeBuffer *cache, uint64_t handle)
{
    return handle && cache->handle == handle;
}

// Never cache an offset, the data at an address, or an alias of another
// MTLBuffer, even when both buffers wrap the same CPU memory.
static inline uint64_t native_cached_address(NativeBuffer *cache, uint64_t handle, NativeLookups *stats,
                                              uint64_t (*resolve)(uint64_t))
{
    if (!stats || !handle) return resolve(handle);
    ++stats->queries;
    if (native_buffer_hit(cache, handle)) {
        ++stats->hits;
    } else {
        *cache = (NativeBuffer){handle, resolve(handle), 0};
    }
    return cache->address;
}

typedef struct { NativeBuffer input, count; } NativeClampCache;
typedef struct { uint64_t input, count; } NativeClampAddresses;

// Both compute and render use the same K_INDIRECT operand prefix. Reapply
// both offsets for every job, including when both buffers are unchanged.
static inline NativeClampAddresses native_clamp_addresses(NativeClampCache *cache, const uint64_t *op,
    NativeBatch *s, uint64_t (*resolve)(uint64_t))
{
    uint64_t input = native_cached_address(&cache->input, op[1], s ? &s->clamp_input : NULL, resolve);
    uint64_t count = op[5] ? native_cached_address(&cache->count, op[5], s ? &s->clamp_count : NULL, resolve) + op[6] : 0;
    return (NativeClampAddresses){input + op[2], count};
}

#ifdef __OBJC__
static inline uint64_t native_resolve_gpu(uint64_t handle)
{
    return ((id<MTLBuffer>)OBJ(handle)).gpuAddress;
}

static inline uint64_t native_gpu_address(NativeBuffer *cache, uint64_t handle, NativeLookups *stats)
{
    return native_cached_address(cache, handle, stats, native_resolve_gpu);
}

static inline uint64_t native_heap_address(NativeBuffer *cache, uint64_t handle, NativeBatch *s)
{
    return native_gpu_address(cache, handle, s ? &s->heap : NULL);
}
#endif

static inline uint64_t native_index_bytes(uint64_t length, uint64_t offset, int wide)
{
    return offset < length ? (length-offset) & ~(wide ? UINT64_C(3) : UINT64_C(1)) : 0;
}

// Never read past this submission, or cross even a scoped barrier.
static inline int native_run_next(const uint64_t *cmd, uint64_t left, uint64_t n, NativeRuns *s)
{
    if (left == n) ++s->end;
    else if ((cmd[n] & 0xffff) == K_BARRIER) ++s->barrier;
    else if ((cmd[n] & 0xffff) != (cmd[0] & 0xffff)) ++s->other;
    else if (left < 2*n || cmd[n] != cmd[0]) ++s->invalid;
    else return 1;
    return 0;
}

typedef struct {
    uint64_t offset, bytes, extra_words;
} FillRun;

// A union of touching or overlapping equal-byte intervals has no holes.
static inline FillRun native_fill_run(const uint64_t *cmd, uint64_t left, NativeRuns *s)
{
    FillRun run = {0};
    if (left < 5) return run;
    ++s->input;
    run.offset = cmd[2]; run.bytes = cmd[3];
    if (!cmd[1] || !run.bytes || cmd[4]>255 || cmd[2]>UINT64_MAX-run.bytes ||
        (cmd[0] >> 16) != 5) { ++s->invalid; return run; }
    uint64_t end = run.offset + run.bytes;
    while (native_run_next(cmd+run.extra_words, left-run.extra_words, 5, s)) {
        const uint64_t *next = cmd + run.extra_words + 5;
        if (next[1] != cmd[1]) { ++s->handle; break; }
        if (next[4] != cmd[4]) { ++s->value; break; }
        if (!next[3] || next[2] > UINT64_MAX-next[3]) { ++s->invalid; break; }
        uint64_t hi = next[2]+next[3];
        if (next[2] > end || hi < run.offset) { ++s->gap; break; }
        if (next[2] < run.offset) run.offset = next[2];
        if (hi > end) end = hi;
        run.bytes = end-run.offset;
        run.extra_words += 5;
        ++s->input; ++s->merged;
    }
    return run;
}

static inline uint64_t native_duplicate_clear_words(const uint64_t *cmd, uint64_t left, NativeRuns *s)
{
    // Mode 10 multiplies existing texels. Repeating it changes the result.
    if (left < 8 || cmd[1] >= 10) return 0;
    ++s->input;
    if ((cmd[0]>>16)!=8 || !cmd[2]) { ++s->invalid; return 0; }
    uint64_t extra=0;
    while (native_run_next(cmd+extra, left-extra, 8, s)) {
        const uint64_t *next = cmd+extra+8;
        if (next[2]!=cmd[2]) { ++s->handle; break; }
        if (next[1]!=cmd[1] || memcmp(cmd+3,next+3,5*sizeof *cmd)) { ++s->value; break; }
        extra+=8;
        ++s->input; ++s->merged;
    }
    return extra;
}
