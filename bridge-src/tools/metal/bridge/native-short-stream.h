#pragma once
#include <stdint.h>

// Preserve the original short kernel, its one-thread groups and shared budget.
// The CPU owns offsets, not the argument contents. A homogeneous batch needs
// one input base plus one eight-byte {byte offset, kind/vertices} code per job.
typedef struct { uint64_t input; uint32_t output, stride; } NativeShortStream;
typedef struct { uint32_t offset, bits; } NativeShortCode;
_Static_assert(sizeof(NativeShortStream)==16 && sizeof(NativeShortCode)==8, "short stream ABI");
typedef struct { uint64_t handle; uint32_t high, low, kind; } NativeShortRange;

static inline int native_short_range_note(NativeShortRange *s, const uint64_t *c)
{
    if (!c[1] || (s->handle && s->handle!=c[1]) || (c[2]&3) || c[2]>UINT32_MAX ||
        c[4]!=1 || c[5] || c[0]>5 || c[0]==2 || (c[0]>=4 && c[8]>4095)) return 0;
    if (!s->handle || c[2]<s->low) s->low=(uint32_t)c[2];
    if (s->kind<c[0]) s->kind=(uint32_t)c[0];
    s->handle=c[1];
    if (s->high<c[2]) s->high=(uint32_t)c[2];
    return 1;
}

static inline uint64_t native_short_stream_bytes(uint64_t n)
{
    return 16u + ((8u*n + 15u) & ~UINT64_C(15));
}

static inline int native_short_stream_ok(const NativeShortRange *r, uint64_t n,
        uint64_t address, uint64_t used, uint64_t descriptors)
{
    if (!r->handle || !address || (address&3) || address > UINT64_MAX-19u-r->high ||
        n<8 || n>UINT32_MAX/32u || used<16 || used>UINT32_MAX) return 0;
    // No geometry operands in separated layouts (native_scratch_note).
    // Keep the old 48-byte reservation per job otherwise, protecting all offsets.
    if (!descriptors) return !(used&15) && n<=(UINT32_MAX-used)/80u;
    return !(used&3) && !(descriptors&15) && descriptors>=used && descriptors<=UINT32_MAX &&
        n<=(descriptors-used)/20u && native_short_stream_bytes(n)<=UINT32_MAX-descriptors;
}

static inline NativeShortCode native_short_stream_code(const uint64_t *c)
{
    const uint32_t verts=c[0]>=4 ? (uint32_t)c[8] : 0;
    return (NativeShortCode){ (uint32_t)c[2], (uint32_t)c[0] | (verts<<20) };
}
