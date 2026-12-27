#pragma once
#include <stdint.h>
#include <string.h>

// A render root block is copied into the shared argument arena and bound
// read-only at slot 2. The resources its entries reference remain live.
// Keep only byte offsets, never guest pointers or GPU-owned data. The
// direct-mapped index is a hint. Validate the whole block even on hash hits.
enum { NativeRootSlots=64 };
typedef struct { uint32_t off, length; } NativeRootEntry;
typedef struct {
    NativeRootEntry slots[NativeRootSlots];
    unsigned probes, hits, skip;
} NativeRootTable;

// New tables start sampling immediately. On streams that constantly change
// bindings (less than 25% hits), wait 512 root updates between 32-request samples. No change to
// GPU synchronization, command order or argument ownership while bypassed.
static inline int native_root_probe(NativeRootTable *t)
{
    if (t->skip) { --t->skip; return 0; }
    if (t->probes==32) {
        int cold=t->hits<8;
        t->hits=t->probes=0;
        if (cold) { t->skip=511; return 0; }
    }
    ++t->probes;
    return 1;
}

static inline NativeRootEntry *native_root_slot(NativeRootTable *t,
    const void *data, uint64_t n)
{
    if (!data || n<16 || n>256) return NULL;
    const uint8_t *p=data;
    uint64_t x,y,z;
    memcpy(&x,p,8);
    memcpy(&y,p+(n-8)/2,8);
    memcpy(&z,p+n-8,8);
    uint64_t key=(x+z*17u)^(y*31u+n);
    return &t->slots[(key*UINT64_C(0x9e3779b97f4a7c15))>>58];
}

static inline int native_root_hit(const NativeRootEntry *e, const void *bytes,
    size_t n, const uint8_t *arena, size_t used)
{
    return e && e->length==n && e->off<=used && n<=used-e->off &&
        arena && !memcmp(arena+e->off,bytes,n);
}

static inline void native_root_publish(NativeRootEntry *e, uint64_t addr,
    uint64_t gpu, size_t used, size_t n)
{
    // Spills have a different buffer and lifetime. Do not intern them.
    if (!e || !addr || !gpu || addr<gpu || addr-gpu>UINT32_MAX ||
        addr-gpu>used || n>used-(addr-gpu)) return;
    *e=(NativeRootEntry){(uint32_t)(addr-gpu),(uint32_t)n};
}
