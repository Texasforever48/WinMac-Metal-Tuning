#pragma once
#include <stdint.h>

// A submit has a single retired, CPU-mapped scratch allocation. For ordinary
// indirect commands, put the budget and all indirect outputs in a zeroed
// prefix. Append the CPU-written descriptors separately. No buffer alias,
// GPU readback or second pass through the commands is needed.
typedef struct {
    uint64_t records;
    uint64_t descriptors; // next descriptor byte, or zero for V17 layout
    unsigned unsupported;
} NativeScratch;

static inline void native_scratch_note(NativeScratch *s, uint64_t kind, uint64_t records)
{
    // Geometry also binds argument records as shader buffers. Preserve its
    // original alignment. Treat a malformed count as ineligible too.
    s->unsupported |= (kind >= 4) | (records > UINT32_MAX);
    s->records += records;
}

static inline uint64_t native_scratch_prefix(NativeScratch *s, uint64_t n, uint64_t bytes,
                                             uint64_t descriptor_size, int enabled)
{
    s->descriptors = 0;
    if (!enabled || s->unsupported || n < 16 || n > UINT32_MAX / 48 ||
        bytes > UINT32_MAX || descriptor_size != 48 ||
        s->records > (UINT32_MAX - 31) / 20) return bytes;
    // Same 20-byte, four-byte-aligned layout already used for successive
    // records in a multi-record draw or dispatch. Round only the final end.
    const uint64_t end = (16 + 20 * s->records + 15) & ~UINT64_C(15);
    if (end + descriptor_size * n > bytes) return bytes;
    s->descriptors = end;
    return end;
}

static inline uint64_t native_scratch_jobs(NativeScratch *s, uint64_t *used, uint64_t bytes)
{
    uint64_t *cursor = s->descriptors ? &s->descriptors : used;
    const uint64_t start = *cursor;
    *cursor += bytes;
    return start;
}

static inline uint64_t native_scratch_output(const NativeScratch *s, uint64_t records, uint64_t stride)
{
    uint64_t bytes = records * stride;
    return s->descriptors ? bytes : (bytes + 15) & ~UINT64_C(15);
}
