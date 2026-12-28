// Tile primitives for the carp device runtime (docs/research/r3-tile-execution-model.md).
// All have a "memory" clobber so the compiler keeps them in program order
// with ordinary loads and stores.
#ifndef CARP_PRIM_H
#define CARP_PRIM_H

#include <stdint.h>
#ifndef CARP_CPU
#include "bsg_manycore.h"
#endif

// DRAM addresses have bit 31 set. A 32-byte line goes to vcache
// (addr >> 5) & 3: 0 north x0, 1 north x1, 2 south x0, 3 south x1
// (bsg_manycore_dram_hash_function.sv, IPOLY off).
#define CARP_LINE_BYTES 32u
#define CARP_NUM_BANKS 4u
#define carp_bank_of(addr) ((((uintptr_t)(addr)) >> 5) & 3u)

// Scratch DRAM that no program image uses: the top half of the manycore's
// 16 MB data region (0x81000000-0x82000000); BlackParrot starts at 0x82000000.
#define CARP_HEAP_BASE 0x81800000u
#define CARP_HEAP_BYTES 0x00800000u

#ifdef CARP_CPU
// The CPU runtime (carp/host/x86/carp_cpu.c) runs this file's queues on
// pthreads: the same operations as compiler atomics, every one sequentially
// consistent (the tiles' amo* and fence are no weaker in what carp relies on).
static inline int carp_amoadd(volatile int *p, int v) { return __atomic_fetch_add(p, v, __ATOMIC_SEQ_CST); }
static inline int carp_amoswap(volatile int *p, int v) { return __atomic_exchange_n(p, v, __ATOMIC_SEQ_CST); }
static inline int carp_amoor(volatile int *p, int v) { return __atomic_fetch_or(p, v, __ATOMIC_SEQ_CST); }
static inline void carp_fence(void) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
static inline int carp_wait_change(volatile int *p, int old) {
    int v;
    while ((v = *p) == old) { }
    return v;
}
#else
static inline int carp_amoadd(volatile int *p, int v) {
    int r;
    __asm__ __volatile__("amoadd.w %0, %2, 0(%1)" : "=r"(r) : "r"(p), "r"(v) : "memory");
    return r;
}
static inline int carp_amoswap(volatile int *p, int v) {
    int r;
    __asm__ __volatile__("amoswap.w %0, %2, 0(%1)" : "=r"(r) : "r"(p), "r"(v) : "memory");
    return r;
}
static inline int carp_amoor(volatile int *p, int v) {
    int r;
    __asm__ __volatile__("amoor.w %0, %2, 0(%1)" : "=r"(r) : "r"(p), "r"(v) : "memory");
    return r;
}
// Waits until every outstanding remote request is acknowledged (vanilla_core.sv:1416).
static inline void carp_fence(void) { __asm__ __volatile__("fence" ::: "memory"); }

// Sleep until *p (in this tile's own memory) != old; returns the new value.
// lr.w sets a reservation; lr.w.aq stalls until a remote store breaks it
// (bsg_cuda_lite_runtime.h:81-86 uses the same pair).
static inline int carp_wait_change(volatile int *p, int old) {
    int v;
    for (;;) {
        __asm__ __volatile__("lr.w %0, 0(%1)" : "=r"(v) : "r"(p) : "memory");
        if (v != old) return v;
        __asm__ __volatile__("lr.w.aq %0, 0(%1)" : "=r"(v) : "r"(p) : "memory");
        if (v != old) return v;
    }
}

#endif  // CARP_CPU

// A pointer to word `local` in tile (x, y)'s memory, from any tile.
#define carp_tile_ptr(x, y, local) ((volatile int *)bsg_remote_ptr((x), (y), (local)))

#endif
