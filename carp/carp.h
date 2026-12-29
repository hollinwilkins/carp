/*
 * carp.h - carp, in one file.
 *
 * carp runs graphs of stages joined by bounded queues on a HammerBlade
 * manycore (docs/planning/overview.md). A program is one C file: its stage
 * functions run on the tiles, and its main() runs on a host (BlackParrot
 * on the board, x86 on the workstation or over cuda-lite) and builds and
 * runs the graph.
 *
 * Include this header in every carp program. carpcc (carp/driver/carpcc)
 * reads each program twice:
 *   - by the device pass (__CARP_DEVICE__ under Clang, for the tiles), where
 *     the keywords are annotations the carp plugin (carp/plugin) checks, and
 *     where host-only code is blanked out;
 *   - by the host pass, where the keywords are plain C.
 *
 * Keywords:
 *   __stage__   a stage function: void f(State *s, carp_io *io), run as a
 *               coroutine until it returns (milestone6.md)
 *   __device__  a mutable global with one copy per tile (per worker thread
 *               on x86)
 *   __host__    host only (the plugin rejects calls from device code)
 *
 * This one file is the whole of carp's C side: the public API (stages,
 * queues, the graph, ordered queues), the tiles' primitives and queues,
 * and, after CARP_IMPLEMENTATION, the runtime for every platform. Programs
 * just include it. carpcc compiles the implementation itself, once per
 * target, from carp/carp.c, and links it, so programs never define
 * CARP_IMPLEMENTATION.
 *
 * Platforms (chosen from the target; carpcc defines CARP_PLATFORM_HB):
 *   tiles                RV32 (__riscv_xlen == 32): the worker loop, the
 *                        blocking stages' coroutines, the tiles' main
 *   CARP_PLATFORM_BP     RV64: BlackParrot drives the board's tiles
 *   CARP_PLATFORM_X86    x86-64 or AArch64: carp_run is the CPU runtime
 *                        (the tiles' worker loop and queues on threads),
 *                        carp_run_host one thread
 *   CARP_PLATFORM_HB     x86 over cuda-lite: several cells in simulation
 *
 * Other macros:
 *   CARP_CUDA            tiles: the run is a cuda-lite kernel (carp_kernel),
 *                        with bridges between cells
 *   CARP_STATS           queues keep a high-water mark
 *   CARP_IMPL_WORKER, CARP_IMPL_BRIDGE, CARP_IMPL_MAIN
 *                        tiles: compile only those parts of the
 *                        implementation (default: all). carpcc builds them
 *                        as separate objects so the link order keeps the
 *                        worker loop and the stages apart in the 4 KB
 *                        I-cache (bringup.md B18)
 *
 * Contents:
 *   public:          platform, keywords, descriptor, tile primitives, queues,
 *                    the stage API (tiles, host), shared words, the host API,
 *                    ordered queues, BlackParrot helpers
 *   implementation:  tiles (worker, bridges, main); host (graph,
 *                    carp_run_host, coroutines); BlackParrot; x86 (buffers,
 *                    the CPU runtime); cuda-lite (several cells)
 */
#ifndef CARP_H
#define CARP_H

/* ================================================================
 * Platform
 * ================================================================ */
#if defined(__riscv_xlen) && __riscv_xlen == 32
#  define CARP__TILE 1
#elif defined(CARP_PLATFORM_HB)
#elif defined(__riscv_xlen) && __riscv_xlen == 64
#  ifndef CARP_PLATFORM_BP
#    define CARP_PLATFORM_BP 1
#  endif
#elif defined(__x86_64__) || defined(__aarch64__)
#  ifndef CARP_PLATFORM_X86
#    define CARP_PLATFORM_X86 1
#  endif
#endif
// x86's runtime runs the tiles' queues on threads (the CPU runtime): their
// primitives become compiler atomics (CARP_CPU, below)
#if defined(CARP_IMPLEMENTATION) && defined(CARP_PLATFORM_X86)
#  ifndef _GNU_SOURCE
#    define _GNU_SOURCE 1          // pthread_timedjoin_np
#  endif
#  define CARP_CPU 1
#  ifndef CARP_STATS
#    define CARP_STATS 1
#  endif
#endif

#include <stdint.h>

/* ================================================================
 * Keywords
 * In the plugin pass (__CARP_DEVICE__ under Clang) they become
 * annotations the plugin reads; otherwise they disappear.
 * ================================================================ */
#if defined(__CARP_DEVICE__) && defined(__clang__)
#define __stage__  __attribute__((annotate("carp_stage")))
#define __host__   __attribute__((annotate("carp_host")))
#define __device__ __attribute__((annotate("carp_device")))
#elif defined(__x86_64__) || defined(__aarch64__)
// x86: carp_run's CPU runtime runs each worker on its own thread, so a
// __device__ global (one copy per tile on the board) is one per thread.
#define __stage__
#define __host__
#define __device__ _Thread_local
#else
#define __stage__
#define __host__
#define __device__
#endif

/* ================================================================
 * The graph descriptor (docs/planning/milestone2.md, 4.3)
 * ================================================================ */
// The graph descriptor BlackParrot writes into DRAM and the tiles read
// (docs/planning/milestone2.md, 4.3). Only uint32_t fields, so RV64
// (BlackParrot) and RV32 (tiles) lay it out the same way.

#define CARP_DESC_MAGIC 0xca4b0004u
#define CARP_MAX_STAGES 12          // the worker's local stage cache (the worker loop)
#define CARP_MAX_QUEUES 32
#define CARP_STAGE_IO 4             // inputs or outputs per stage (the worker loop's CARP_LOCAL_IO)
#define CARP_TILES 4
#define CARP_BRIDGE_WORDS 256      // carp_kernel's DMEM arena for bridge rings between cells (milestone4.md 4.3)
#define CARP_OUT_BUF_WORDS 128      // the worker's output buffer: a stage's bounds must fit (CARP_BUF_WORDS)

// Sizes of device structs the host allocates (checked on the device side
// with _Static_assert in the tiles' main).
#define CARP_RT_STAGE_BYTES 192u    // carp_rt_stage
#define CARP_MPMC_HEADER_BYTES 224u // carp_mpmc before slot[]
#define CARP_MPMC_HWM_OFFSET 160u   // carp_mpmc.hwm
#define carp_mpmc_bytes_rv32(cap) (CARP_MPMC_HEADER_BYTES + 8u * (uint32_t)(cap))

typedef struct {
    uint32_t eva;          // carp_mpmc in DRAM
    uint32_t cap;
    uint32_t producers;    // stages that output to it
    uint32_t init;         // 1: tile 0's setup initializes it; 0: the host did
                           // (a bridge between cells, in a tile's DMEM)
} carp_desc_queue;

typedef struct {
    uint32_t kind;         // index into the tiles' carp__kinds[]
    uint32_t state;        // State in DRAM
    uint32_t n_in, n_out;
    uint32_t in[CARP_STAGE_IO], out[CARP_STAGE_IO];   // queue indices
    uint32_t bound[CARP_STAGE_IO];
    uint32_t batch;
    uint32_t coro;         // a blocking stage: its carp_coro in DRAM; 0: a step function
    uint32_t _pad;
} carp_desc_stage;

// A blocking stage instance (milestone6.md): it runs as a coroutine, and a
// step resumes it until it waits. Two kinds of stack:
//   CARP_CORO_DMEM_MODE  it runs on the tile's coroutine area in DMEM (the
//       same address on every tile); when it waits, the area's live part is
//       copied to `stack` in DRAM, and copied back when another tile, or
//       another stage, has used the area since. For stages whose depth fits.
//   CARP_CORO_DRAM_MODE  it runs on `stack` in DRAM, and stays there.
// The host lays this out with the stack; sp 0 means not started.
typedef struct {
    uint32_t state;        // the instance's State
    uint32_t stack, bytes; // its stack (DRAM mode) or save area (DMEM mode)
    uint32_t fn;           // the tiles' stage function (tile 0's setup writes it)
    uint32_t mode;
    uint32_t sp;           // its stack pointer while it waits; 0 not started
    uint32_t gen;          // DMEM mode: times it has waited (which copy is current)
    uint32_t _pad;
} carp_coro;
#define CARP_CORO_BYTES 32u
#define CARP_CORO_DRAM_MODE 0u
#define CARP_CORO_DMEM_MODE 1u
// The tiles' coroutine area in DMEM, bytes: 0, none (the default), so every
// blocking stage runs in DRAM mode, which measured faster (milestone6.md:
// a wait in DMEM mode copies the live stack out, and that costs more than
// the DRAM locals save). -DCARP_CORO_DMEM=1024 gives DMEM mode to the
// stages whose need fits.
#ifndef CARP_CORO_DMEM
#define CARP_CORO_DMEM 0u
#endif
#define CARP_CORO_STACK 8192u       // a blocking stage's need when carpcc has no depth for it

typedef struct {
    uint32_t magic;
    uint32_t n_stages, n_queues;
    uint32_t bulk, workers;
    uint32_t rt_stages;    // carp_rt_stage[n_stages] (tile 0 fills it)
    uint32_t done_count;   // a DRAM word on its own line
    uint32_t steps;        // steps run, summed by the workers
    uint32_t error;        // carp_kernel (cuda-lite): 0, or CARP_ERR_*
    carp_desc_queue q[CARP_MAX_QUEUES];
    carp_desc_stage s[CARP_MAX_STAGES];   // downstream first
} carp_desc;

// Bridges between cells (the tiles' bridges, below): stage kinds the host inserts, and
// their States.
#define CARP_KIND_SEND 0x8000u
#define CARP_KIND_RECV 0x8001u
#define CARP_RING_WORDS 112        // a bridge ring's data words (header: 8 words)
#ifndef CARP_HOST_RING_WORDS
#define CARP_HOST_RING_WORDS 1024  // a host queue's ring in DRAM (milestone7.md 4.2)
#endif
#define CARP_BRIDGE_MAX_BATCH 64   // q_p's capacity: a frame is at most this many items
typedef struct { uint32_t ring, size, tail, head, split; } carp_send_state;   // ring: global or DRAM address; split: a send to the host
typedef struct { uint32_t ring, size, head, _pad; } carp_recv_state;

// The tiles' mailbox (carp_mbox, in each tile's memory):
#define CARP_MB_GO     0   // sequence number; BlackParrot writes it last; < 0 stops
#define CARP_MB_DESC   1   // carp_desc address
#define CARP_MB_DONE   2   // tile 0: the sequence number when the run is over
#define CARP_MB_ERROR  3   // tile 0: 0, or an error code
#define CARP_MB_WORDS  8

#define CARP_ERR_MAGIC 1
#define CARP_ERR_KIND  2

typedef uint32_t carp_dptr;    // a manycore address (DRAM or tile memory)

// A step's status (both sides): CARP_CONTINUE, run me again; CARP_DONE, I'm
// finished (after flushing on io->final); CARP_BLOCKED, I made no progress
// (popped nothing, emitted nothing): the worker keeps scanning instead of
// counting it as a step (milestone3.md 4.5). A stage that waits for one
// input in particular, as an ordered merge does, returns CARP_BLOCKED.
typedef enum { CARP_CONTINUE = 0, CARP_DONE = 1, CARP_BLOCKED = 2 } carp_status;
// A blocking stage's pending word: 0 waits for any input, 1 for room or after
// carp_yield, 2 + i for input i, CARP__WAIT_WORD for a word to change
// (carp_yield_on).
#define CARP__WAIT_WORD (-2)

#if defined(CARP__TILE) || defined(CARP_CPU)
/* ================================================================
 * Tile primitives (docs/research/r3-tile-execution-model.md)
 * ================================================================ */
// Tile primitives for the carp device runtime (docs/research/r3-tile-execution-model.md).
// All have a "memory" clobber so the compiler keeps them in program order
// with ordinary loads and stores.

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
// The CPU runtime (x86, below) runs these queues on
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

/* ================================================================
 * Queues (docs/research/r5-queues.md)
 * ================================================================ */
// carp queues (docs/research/r5-queues.md). Header-only so every call inlines.
// Items are 32-bit words. Counters are free-running ints compared by
// subtraction; capacities are powers of two.
//
//   Q1 ring  : one producer, one consumer; the buffer lives in the
//              consumer's tile memory. Producer: remote stores, then the
//              tail. Consumer: local loads, sleeps on its tail word.
//   Q3 mpmc  : many producers and consumers; slots in DRAM. amoadd credits
//              (with refund) bound the producers, amoadd tickets claim slots,
//              a per-slot sequence word marks a slot filled.
//   Q4 count : amoadd work counter over an index range.
// Q2 (lanes) is several Q1 rings plus a doorbell word; see bench/manycore/q_lanes.


/* ------------------------------------------------------------ Q1 ring */

// In the consumer's memory. Declare one per queue as a global (the same
// address on every tile, since all tiles run one program image).
#define CARP_RING_DECLARE(name, cap) \
    struct { volatile int tail; volatile int data[(cap)]; } name

typedef struct {
    volatile int *rtail;      // consumer's tail word, remote
    volatile int *rdata;      // consumer's data[0], remote
    volatile int *head;       // this tile's copy of the consumer's head (consumer writes it)
    int tail, cap, fence;
} carp_ring_prod;

typedef struct {
    volatile int *tail;       // local
    volatile int *data;       // local
    volatile int *rhead;      // producer's head copy, remote
    int head, cap, published, publish_every;
} carp_ring_cons;

// ring: the CARP_RING_DECLARE'd global; head_word: a global int in the
// producer's memory; (cx, cy) the consumer tile, (px, py) the producer.
#define carp_ring_prod_init(p, ring, cap_, cx, cy, head_word, fence_) do { \
    (p)->rtail = carp_tile_ptr((cx), (cy), &(ring).tail);                  \
    (p)->rdata = carp_tile_ptr((cx), (cy), &(ring).data[0]);               \
    (p)->head = &(head_word); (p)->tail = 0; (p)->cap = (cap_);            \
    (p)->fence = (fence_); } while (0)
#define carp_ring_cons_init(c, ring, cap_, px, py, head_word, every) do {  \
    (c)->tail = &(ring).tail; (c)->data = &(ring).data[0];                 \
    (c)->rhead = carp_tile_ptr((px), (py), &(head_word));                  \
    (c)->head = 0; (c)->cap = (cap_); (c)->published = 0;                  \
    (c)->publish_every = (every); } while (0)

static inline int carp_ring_space(const carp_ring_prod *p) {
    return p->cap - (p->tail - *p->head);
}
// Pushes k items; the caller has checked carp_ring_space() >= k.
static inline void carp_ring_push(carp_ring_prod *p, const int *items, int k) {
    int m = p->cap - 1;
    for (int j = 0; j < k; j++) p->rdata[(p->tail + j) & m] = items[j];
    if (p->fence) carp_fence();
    p->tail += k;
    *p->rtail = p->tail;
}
// Waits (sleeping) for space, then pushes.
static inline void carp_ring_push_wait(carp_ring_prod *p, const int *items, int k) {
    int h;
    while ((h = *p->head), p->cap - (p->tail - h) < k) carp_wait_change(p->head, h);
    carp_ring_push(p, items, k);
}
static inline int carp_ring_avail(const carp_ring_cons *c) { return *c->tail - c->head; }
static inline int carp_ring_peek(const carp_ring_cons *c, int j) {
    return c->data[(c->head + j) & (c->cap - 1)];
}
// Consumes n items (after reading them with carp_ring_peek).
static inline void carp_ring_pop(carp_ring_cons *c, int n) {
    c->head += n;
    if (c->head - c->published >= c->publish_every) {
        *c->rhead = c->head;
        c->published = c->head;
    }
}
static inline void carp_ring_flush(carp_ring_cons *c) {
    if (c->published != c->head) { *c->rhead = c->head; c->published = c->head; }
}
// Sleeps until at least one item is there; returns how many.
static inline int carp_ring_wait(carp_ring_cons *c) {
    int t;
    while ((t = *c->tail) == c->head) {
        carp_ring_flush(c);             // the producer may be waiting for space
        carp_wait_change(c->tail, t);
    }
    return t - c->head;
}

/* ------------------------------------------------------------ Q3 mpmc */

// In DRAM: the counters each on their own line (their own bank, too, when
// the struct starts on a 128-byte boundary), then cap slots of
// {seq, value}. Slot t & (cap - 1) is free for ticket t when seq == t and
// filled for it when seq == t + 1; the consumer of t sets seq = t + cap
// after reading it. Credits alone bound how many items are in flight, not
// which slots: without the free mark, a consumer slow between taking
// ticket t and reading it lets the other consumers refund cap credits and a
// producer overwrite slot t with ticket t + cap (found on the CPU runtime,
// bringup.md B27). A producer with a reservation waits for that mark only
// as long as the consumer of t - cap takes to read: that ticket is taken.
typedef struct {
    volatile int credits;  int _p0[7];
    volatile int tail;     int _p1[7];
    volatile int ready;    int _p2[7];
    volatile int head;     int _p3[7];
    volatile int open;     int _p5[7];   // producer instances still running
    volatile int hwm;      int _p6[7];   // most slots reserved or filled at once (approximate)
    int cap;               int _p4[7];
    volatile int slot[];   // 2 * cap words
} carp_mpmc;

static inline unsigned carp_mpmc_bytes(int cap) { return sizeof(carp_mpmc) + 8u * cap; }

// One tile initializes, then fences before anyone uses it.
static inline void carp_mpmc_init(carp_mpmc *q, int cap) {
    q->credits = cap; q->tail = 0; q->ready = 0; q->head = 0; q->cap = cap; q->open = 0; q->hwm = 0;
    for (int i = 0; i < cap; i++) { q->slot[2 * i] = i; q->slot[2 * i + 1] = 0; }   // free for ticket i
    carp_fence();
}

// Waits until slots t..t+n-1 are free (seq == ticket). The four loads of a
// group go out before any is compared, so their round trips overlap.
static inline void carp_mpmc_wait_free(carp_mpmc *q, int t, int n, int m) {
    int j = 0;
    for (; j + 4 <= n; j += 4) {
        volatile int *s0 = &q->slot[2 * ((t + j) & m)], *s1 = &q->slot[2 * ((t + j + 1) & m)];
        volatile int *s2 = &q->slot[2 * ((t + j + 2) & m)], *s3 = &q->slot[2 * ((t + j + 3) & m)];
        int q0 = s0[0], q1 = s1[0], q2 = s2[0], q3 = s3[0];
        if ((q0 ^ (t + j)) | (q1 ^ (t + j + 1)) | (q2 ^ (t + j + 2)) | (q3 ^ (t + j + 3)))
            while (s0[0] != t + j || s1[0] != t + j + 1 || s2[0] != t + j + 2 || s3[0] != t + j + 3) { }
    }
    for (; j < n; j++) { volatile int *s = &q->slot[2 * ((t + j) & m)]; while (s[0] != t + j) { } }
}
// Marks slots t..t+n-1 free for the next round, after their values are
// read. On the tiles a load whose data has come back has been performed, and
// the caller has stored every value to out[] already (which waits for it), so
// a compiler barrier keeps the marks after the reads; no fence. The CPU's
// memory model needs the fence (it is free on x86).
static inline void carp_mpmc_free(carp_mpmc *q, int t, int n, int m) {
#ifdef CARP_CPU
    carp_fence();
#else
    __asm__ __volatile__("" ::: "memory");
#endif
    for (int j = 0; j < n; j++) q->slot[2 * ((t + j) & m)] = t + j + q->cap;
}

// Tries to push k items. Returns k, or 0 if there wasn't room (nothing done).
static inline int carp_mpmc_try_push(carp_mpmc *q, const int *items, int k) {
    if (carp_amoadd(&q->credits, -k) < k) { carp_amoadd(&q->credits, k); return 0; }
    int t = carp_amoadd(&q->tail, k);
    int m = q->cap - 1;
    carp_mpmc_wait_free(q, t, k, m);
    for (int j = 0; j < k; j++) q->slot[2 * ((t + j) & m) + 1] = items[j];
    carp_fence();
    for (int j = 0; j < k; j++) q->slot[2 * ((t + j) & m)] = t + j + 1;
    carp_fence();
    carp_amoadd(&q->ready, k);
    return k;
}

// Tries to pop up to k items into out. Returns how many (0 if none ready).
// Loads go out four at a time so their round trips overlap.
static inline int carp_mpmc_try_pop(carp_mpmc *q, int *out, int k) {
    int r = carp_amoadd(&q->ready, -k);
    int got = r < k ? (r > 0 ? r : 0) : k;
    if (got < k) carp_amoadd(&q->ready, k - got);
    if (got == 0) return 0;
    int t = carp_amoadd(&q->head, got);
    int m = q->cap - 1, j = 0;
    for (; j + 4 <= got; j += 4) {
        volatile int *s0 = &q->slot[2 * ((t + j) & m)], *s1 = &q->slot[2 * ((t + j + 1) & m)];
        volatile int *s2 = &q->slot[2 * ((t + j + 2) & m)], *s3 = &q->slot[2 * ((t + j + 3) & m)];
        int q0 = s0[0], q1 = s1[0], q2 = s2[0], q3 = s3[0];
        int v0 = s0[1], v1 = s1[1], v2 = s2[1], v3 = s3[1];
        if (q0 != t + j + 1 || q1 != t + j + 2 || q2 != t + j + 3 || q3 != t + j + 4) {
            // a producer is mid-commit: bounded wait, then read again
            while (s0[0] != t + j + 1 || s1[0] != t + j + 2 || s2[0] != t + j + 3 || s3[0] != t + j + 4) { }
            v0 = s0[1]; v1 = s1[1]; v2 = s2[1]; v3 = s3[1];
        }
        out[j] = v0; out[j + 1] = v1; out[j + 2] = v2; out[j + 3] = v3;
    }
    for (; j < got; j++) {
        volatile int *s = &q->slot[2 * ((t + j) & m)];
        while (s[0] != t + j + 1) { }
        out[j] = s[1];
    }
    carp_mpmc_free(q, t, got, m);
    carp_amoadd(&q->credits, got);
    return got;
}

// Reserve before run (docs/research/r4-forward-progress.md, rule 2): take b
// credits, or none. A reservation guarantees the commit below never waits.
static inline int carp_mpmc_reserve(carp_mpmc *q, int b) {
    if (b == 0) return 1;
    int c = carp_amoadd(&q->credits, -b);
    if (c < b) { carp_amoadd(&q->credits, b); return 0; }
#ifdef CARP_STATS
    int used = q->cap - (c - b);              // racy max: a statistic only
    if (used > q->hwm) q->hwm = used;
#endif
    return 1;
}
static inline void carp_mpmc_unreserve(carp_mpmc *q, int b) {
    if (b) carp_amoadd(&q->credits, b);
}
// Commits n <= b items under a reservation of b, and returns the rest.
static inline void carp_mpmc_commit(carp_mpmc *q, const int *items, int n, int b, int cap) {
    if (n > 0) {
        int t = carp_amoadd(&q->tail, n);
        int m = cap - 1;
        carp_mpmc_wait_free(q, t, n, m);
        for (int j = 0; j < n; j++) q->slot[2 * ((t + j) & m) + 1] = items[j];
        carp_fence();
        for (int j = 0; j < n; j++) q->slot[2 * ((t + j) & m)] = t + j + 1;
        carp_fence();
        carp_amoadd(&q->ready, n);
    }
    if (b > n) carp_amoadd(&q->credits, b - n);
}

/* ------------------------------------------------------------ Q4 counter */

// Claims [*begin, *end) of up to k indices below n; returns 0 when done.
static inline int carp_count_claim(volatile int *next, int k, int n, int *begin, int *end) {
    int b = carp_amoadd(next, k);
    if (b >= n) return 0;
    *begin = b;
    *end = b + k < n ? b + k : n;
    return 1;
}
#endif

#ifdef CARP__TILE
/* ================================================================
 * The stage API on the tiles, and the worker (milestone1.md section 4,
 * milestone6.md)
 * ================================================================ */
// A stage function, void f(State *s, carp_io *io), runs as a coroutine
// until it returns: carp_pop waits for input, carp_emit for room,
// carp_yield and carp_yield_on for other stages. A graph is an array of
// stage instances in DRAM, sorted downstream first. Every worker tile runs
// carp_worker(): it claims a stage instance (amoswap on its claim word),
// checks that it can run (the input or room it waits for, or closed inputs)
// and reserves `bound[o]` slots on each output queue, runs one step (resumes
// the stage until it waits), commits what it emitted, and goes back to the
// most downstream stage. A step never waits on other stages: a stage that
// must wait gives its tile back (docs/research/r4-forward-progress.md,
// rules 1-3). Internally a step is a carp_step_fn: the bridges between cells
// and M1's tests (tests/g1) are written as such.


#define CARP_MAX_IO 8
#define CARP_BUF_WORDS 128          // tile-memory buffer shared by a step's outputs: sum of bounds
#define CARP_WORKER_MAX_STAGES 12   // stages the worker caches in tile memory
#define CARP_LOCAL_IO 4             // inputs or outputs per stage it caches


typedef struct carp_io {
    int n_in, n_out;
    carp_mpmc *in[CARP_MAX_IO];
    int final;                       // every input is closed and empty: flush
    int pending;                     // set by the step: it holds buffered work and
                                     // can run again without new input
    carp_mpmc *out[CARP_MAX_IO];
    int bound[CARP_MAX_IO];          // reserved slots per output this step
    int count[CARP_MAX_IO];          // emitted so far this step
    int *buf[CARP_MAX_IO];           // local buffers, bound[o] words each
    int cap[CARP_MAX_IO];            // output capacities (cached)
    int in_cap[CARP_MAX_IO];
    int coro;                        // a blocking stage: carp_pop and carp_emit wait
    int popped;                      // items popped this step
    int emitted;                     // items committed during this step (a blocking stage)
    int held;                        // outputs whose room is reserved (a bit each)
    int wait;                        // a blocking stage's wait, as `pending` (CARP__WAIT_WORD)
    const volatile int32_t *watch;   // wait CARP__WAIT_WORD: the word, and what it held
    int32_t seen;
} carp_io;

typedef carp_status (*carp_step_fn)(void *state, carp_io *io);

typedef struct carp_rt_stage {
    volatile int claim;  int _p0[7];  // 0 free, 1 a worker has it
    volatile int done;   int _p1[7];
    volatile int pending;             // the stage's wait (low 16 bits, signed) and its
                                      // outputs closed with carp_close (a bit each, above)
    carp_step_fn step;
    void *state;                      // in DRAM; used in place
    int n_in, n_out;
    carp_mpmc *in[CARP_MAX_IO];
    carp_mpmc *out[CARP_MAX_IO];
    int bound[CARP_MAX_IO];
    int batch;                        // preferred input batch: a first scan only runs the
                                      // stage with this many ready (0 or 1: any); a second
                                      // scan takes any input, so no work is ever left idle
    const volatile int32_t *watch;    // pending CARP__WAIT_WORD: runs once *watch != seen
    int32_t seen;
} carp_rt_stage;

typedef struct {
    int n;                            // stage instances
    carp_rt_stage *stages;               // n, in DRAM, downstream first
    volatile int *done_count;         // DRAM word: instances finished
    int bulk;                         // 1: a stage runs only when all its inputs
                                      // are closed (one stage at a time, as on a GPU)
} carp_rt_graph;

// The out-of-line parts of the pop and emit calls (the worker loop, below):
// one copy of carp_mpmc_try_pop for every call site, so a stage's code stays
// small in the 4 KB I-cache, and the blocking calls' slow paths.
int carp__try_pop(carp_mpmc *q, int *out, int max);
int carp__pop_wait(carp_io *io, int i, int *out, int max);
void carp__emit_wait(carp_io *io, int o, int n);
extern void *carp__state;            // the running blocking stage's State

// Pops up to max items from input i without waiting. Returns how many.
static inline int carp_try_pop(carp_io *io, int i, int *out, int max) {
    int n = carp__try_pop(io->in[i], out, max);
    io->popped += n;
    return n;
}
// Pops up to max items from input i, waiting for at least one. 0 means the
// input is closed and empty: its producers are done. (A carp_step_fn
// never waits: there it is carp_try_pop.)
static inline int carp_pop(carp_io *io, int i, int *out, int max) {
    int n = carp_try_pop(io, i, out, max);
    return n || !io->coro ? n : carp__pop_wait(io, i, out, max);
}
// Emits one item on output o, waiting for room. (A carp_step_fn must stay
// within bound[o].)
static inline void carp_emit(carp_io *io, int o, int v) {
    if (io->count[o] == io->bound[o]) carp__emit_wait(io, o, 1);
    io->buf[o][io->count[o]++] = v;
}
// Emits n items on output o together: no other producer's items come
// between them (a record). n must be at most the output's bound.
static inline void carp_emit_n(carp_io *io, int o, const int *v, int n) {
    if (io->bound[o] - io->count[o] < n) carp__emit_wait(io, o, n);
    int *b = io->buf[o] + io->count[o];
    for (int k = 0; k < n; k++) b[k] = v[k];
    io->count[o] += n;
}
// Items the stage can emit on output o before the next carp_emit may wait.
static inline int carp_room(const carp_io *io, int o) { return io->bound[o] - io->count[o]; }
// Closes output o now (milestone7.md 4.5): what the stage emitted there is
// committed, and its consumers see end of stream once they have it all.
// Returning closes the outputs still open. Emitting on o afterwards is an error.
void carp_close(carp_io *io, int o);
// A blocking stage's State and carp_io (for code called without them, such
// as a hook inside a library the stage calls).
static inline void *carp_state(void) { return carp__state; }
carp_io *carp_stage_io(void);
// Pops exactly n items from input i, waiting for each; fewer only if the
// input closes. Returns how many.
int carp_pop_n(carp_io *io, int i, int *out, int n);
// Pops up to max items from whichever input has some, waiting for one;
// *in is the input. 0 means every input is closed and empty.
int carp_pop_any(carp_io *io, int *in, int *out, int max);

// Sets up a queue: capacity, number of producer instances.
static inline void carp_queue_init(carp_mpmc *q, int cap, int producers) {
    carp_mpmc_init(q, cap);
    q->open = producers;
    carp_fence();
}

// Runs the graph on this tile until every instance is done. Returns the
// number of steps this worker ran.
int carp_worker(carp_rt_graph *g);
// A blocking stage's step: resumes it (a carp_coro) until it waits.
carp_status carp__coro_step(void *coro, carp_io *io);

// Simple synchronization for carp benchmarks and tests: a counting barrier
// on a DRAM word (amoadd, then poll). Not used by the scheduler itself.


// All n participants call it with the same counter; *round is each
// participant's own count of barriers passed (start at 0).
static inline void carp_barrier(volatile int *counter, int n, int *round) {
    *round += 1;
    carp_amoadd(counter, 1);
    while (*counter < n * *round) { }
}

// The tiles' main loop (the implementation's main part); the plugin's
// generated main() calls it with the stage table.
int carp_device_main(carp_step_fn const *kinds, int n_kinds);
// A carp_alloc'd address as a pointer.
static inline void *carp_ptr(carp_dptr d) { return (void *)(uintptr_t)d; }
// Lets other stages run: the stage goes on at a later step, perhaps on
// another tile (registers, locals and all).
void carp_yield(void);
// In a blocking stage: waits until *word != seen (a shared word in
// carp_alloc'd memory, such as a join's head or a pool's count). Like
// carp_yield, but the worker tests the word itself and resumes the stage
// only once it has changed: a stage waiting on another stage's progress
// costs a load per scan, not a switch.
void carp_yield_on(const volatile int32_t *word, int32_t seen);
#else
/* ================================================================
 * The stage API on a host (carp_run_host, and x86's CPU runtime)
 * The same calls as on the tiles. The first two fields of carp_io mean the
 * same as on the tiles (for a carp_step_fn).
 * ================================================================ */
typedef struct carp_io {
    int final;      // every input is closed and empty: flush
    int pending;    // set by the step: it holds buffered work
    struct carp_hio *h;
    int coro;       // a blocking stage: carp_pop and carp_emit wait
    int popped;     // items popped this step
    int emitted;    // items committed during this step (a blocking stage)
    int wait;       // a blocking stage's wait, as on the tiles
    const volatile int32_t *watch;   // wait CARP__WAIT_WORD (carp_yield_on)
    int32_t seen;
    struct carp__sess *host;         // the host's own io (carp_start): its run (milestone7.md 4.3)
} carp_io;
int carp_try_pop(carp_io *io, int i, int *out, int max);
int carp_pop(carp_io *io, int i, int *out, int max);
int carp_pop_n(carp_io *io, int i, int *out, int n);
int carp_pop_any(carp_io *io, int *in, int *out, int max);
void carp_emit(carp_io *io, int o, int v);
void carp_emit_n(carp_io *io, int o, const int *v, int n);
int carp_room(const carp_io *io, int o);
void carp_close(carp_io *io, int o);
void *carp_state(void);
carp_io *carp_stage_io(void);
// A carp_alloc'd address as a pointer: its host copy.
void *carp_ptr(carp_dptr d);
void carp_yield(void);
void carp_yield_on(const volatile int32_t *word, int32_t seen);
#endif

/* ================================================================
 * Shared words
 * Words in carp_alloc'd memory that several stage instances share (ticket
 * counters, chunk pools: ordered queues below). On the tiles an amoadd at
 * the word's vcache and a fence; compiler atomics on x86 (carp_run runs
 * several threads there), plain operations on BlackParrot (carp_run_host,
 * one thread).
 * ================================================================ */
#if defined(CARP__TILE)
static inline int32_t carp_atomic_add(volatile int32_t *p, int32_t v) { return carp_amoadd((volatile int *)p, v); }
static inline void carp_mem_fence(void) { carp_fence(); }
#elif defined(__x86_64__) || defined(__aarch64__)
static inline int32_t carp_atomic_add(volatile int32_t *p, int32_t v) { return __atomic_fetch_add(p, v, __ATOMIC_SEQ_CST); }
static inline void carp_mem_fence(void) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
#else
static inline int32_t carp_atomic_add(volatile int32_t *p, int32_t v) { int32_t o = *p; *p = o + v; return o; }
static inline void carp_mem_fence(void) { }
#endif

/* ================================================================
 * The host API
 * Declared on both sides so the plugin pass can parse host code; defined
 * by each host platform's implementation.
 * ================================================================ */
typedef struct carp_graph carp_graph;
typedef struct carp_stage carp_stage;
typedef struct carp_queue carp_queue;
typedef void (*carp_any_fn)(void);

typedef struct {
    int workers;    // tiles running the worker loop, 1..4 (threads on x86)
    int bulk;       // 1: a stage runs only when all its inputs are closed
} carp_run_opts;

typedef struct {
    uint64_t cycles;       // manycore cycles from launch to done (nanoseconds on x86)
    uint32_t steps;        // steps run on all tiles
    uint32_t error;        // 0, or CARP_ERR_*
} carp_run_stats;

__host__ carp_graph *carp_graph_new(void);
__host__ carp_queue *carp_queue_new(carp_graph *g, int cap);
__host__ carp_stage *carp_stage_new_(carp_graph *g, carp_any_fn fn, const void *state, uint32_t bytes);
// variadic so a compound literal State, (T){ a, b }, can be passed directly
#define carp_stage_new(g, fn, ...) carp_stage_new_((g), (carp_any_fn)(fn), __VA_ARGS__)
__host__ void carp_input(carp_stage *s, carp_queue *q);
__host__ void carp_output(carp_stage *s, carp_queue *q, int bound);
__host__ void carp_batch(carp_stage *s, int n);
// Cells (milestone4.md 4.2): 1 on the board and x86, where placement is ignored.
__host__ int carp_cells(void);
__host__ void carp_place(carp_stage *s, int cell);              // default cell 0
__host__ carp_dptr carp_alloc_in(int cell, uint32_t bytes);     // in that cell's DRAM
__host__ carp_run_stats carp_run(carp_graph *g, carp_run_opts opts);
__host__ carp_run_stats carp_run_host(carp_graph *g);
// The host as a stage (milestone7.md): carp_host_stage gives the host its
// place in g; carp_output and carp_input connect it to the queues it feeds
// and reads. carp_start launches g and returns the host's carp_io, on which
// the host calls carp_emit, carp_emit_n, carp_pop, carp_try_pop, carp_pop_n,
// carp_pop_any, carp_room and carp_close as a stage would. Each host emit
// up to the next wait, poll, pop or close is one commit; a host output's
// bound is the most it holds per commit. A host wait drains what the graph
// sent the host, so the host can't stall the graph for long. carp_poll lets
// the run go on without waiting, and says when it has ended; carp_wait
// closes the host's outputs, waits for the end, and returns the stats; what
// the graph sent after the host's last pop is still there for carp_pop.
// carp_run on a graph with a host stage is carp_start, then carp_wait.
// The host's buffer for an input is refilled from its ring only once the
// host has popped it empty (inside a wait, always), so a host that never
// pops an input holds at most its ring and one buffer of it. carp_try_pop
// returns 0 both when an input is empty and when it has ended: carp_pop
// (0 only at the end) tells them apart. A queue with several consumers
// splits commits between them, so records on it are best a fixed size.
// cuda-lite: the simulator runs only while the host talks to it; during a
// run carp_cycles lets it go on, so a host may wait on the clock.
__host__ carp_stage *carp_host_stage(carp_graph *g);
__host__ carp_io *carp_start(carp_graph *g, carp_run_opts opts);
__host__ int carp_poll(carp_io *io);
__host__ carp_run_stats carp_wait(carp_io *io);
__host__ void carp_state_read(carp_stage *s, void *dst, uint32_t bytes);
// Device memory for data the stages share (scenes, targets, scratch): DRAM
// on the board, host memory for carp_run_host. A State holds the carp_dptr;
// a stage turns it into a pointer with carp_ptr. Never freed. carp_write and
// carp_read copy to and from it (on the board, through the vcache window).
__host__ carp_dptr carp_alloc(uint32_t bytes);
__host__ void carp_write(carp_dptr d, const void *src, uint32_t bytes);
__host__ void carp_read(void *dst, carp_dptr d, uint32_t bytes);
__host__ uint32_t carp_queue_hwm(carp_queue *q);
__host__ void carp_stop(void);       // tiles leave their loop (end of program)

// Host conveniences, so a program needs only carp.h.
__host__ void carp_print(const char *s);
__host__ void carp_print_u(uint64_t v);
__host__ void carp_print_fix(uint64_t v, uint64_t d);   // v / d, two decimals
__host__ uint64_t carp_cycles(void);
__host__ void carp_exit(int code) __attribute__((noreturn));   // stops the tiles too

// Stage numbering, generated by the plugin (foo.carp.host.c / .dev.c).
typedef struct { carp_any_fn fn; const char *name; uint32_t state_bytes, coro; } carp_kind_info;   // coro: a blocking stage
extern const carp_kind_info carp__host_kinds[];
extern const int carp__n_kinds;

/* ================================================================
 * Ordered queues: out-of-order work and in-order joins
 * (docs/research/r15-ordered-queues.md)
 * ================================================================ */
// Tickets are an item's place in an order: 0, 1, 2, ... Producers take them
// from a counter (carp_ticket_take) and work on them in any order. A join
// releases what they made in ticket order. Two joins:
//
//   carp_cjoin  concatenation: each ticket makes a sequence of words, written
//               into chunks of a carp_pool; the join's owner reads the
//               oldest ticket's chunks as they come (the head streams).
//   CARP_MJOIN  a monoid: each ticket makes a value; the join keeps the
//               disjoint runs of tickets it has, each with the in-order
//               combination of its values. A ticket merges with its
//               neighbours' runs: at most two combines. Released in order as
//               an exclusive scan, or read as the head run's total.
//
// A join has one owner: the stage instance that inserts into it and reads
// from it (an instance runs on one tile at a time, so it needs no atomics).
// Producers send it descriptors through an ordinary carp queue. A join
// holds tickets h .. h + W - 1, h the oldest it hasn't released; a producer
// may write ticket s only once s < h + W (carp_join_admits).
//
// The pool's rule keeps it from deadlocking (R15 "Bounds and forward
// progress"): a chunk for a ticket younger than the head is taken only if
// more than `keep` chunks are free, so the head's producer always finds one.
// Every layout here is 32-bit words, so BlackParrot (RV64), the tiles and
// x86 agree on it.

/* ------------------------------------------------------------ tickets */

// The next ticket from a counter word (in the producers' cell's DRAM).
static inline uint32_t carp_ticket_take(carp_dptr counter) {
    return (uint32_t)carp_atomic_add((volatile int32_t *)carp_ptr(counter), 1);
}

/* ------------------------------------------------------------ chunk pool */

// cap chunks of `words` data words each. avail and take are shared (amoadd);
// put is the freeing owner's. The ring holds the free chunks' indices.
typedef struct {
    volatile int32_t avail;  int32_t _p0[7];
    volatile int32_t take;   int32_t _p1[7];
    int32_t put;             int32_t _p2[7];
    uint32_t cap, words;     int32_t _p3[6];
    volatile int32_t ring[];               // cap, then the chunks
} carp_pool;

_Static_assert(sizeof(carp_pool) == 128, "carp_pool_setup writes a 32-word header");

// A chunk: [0] words used, [1] next chunk in its ticket's list (-1: none),
// then the data.
#define CARP_CHUNK_HEAD 2u
static inline uint32_t carp_pool_bytes(uint32_t cap, uint32_t words) {
    return (uint32_t)sizeof(carp_pool) + 4u * cap + 4u * cap * (CARP_CHUNK_HEAD + words);
}
static inline uint32_t *carp_chunk(carp_pool *p, int32_t c) {
    return (uint32_t *)(p->ring + p->cap) + (uint32_t)c * (CARP_CHUNK_HEAD + p->words);
}
// A free chunk, or -1. keep: chunks that must stay free (0 for the head
// ticket's producer, the reserve for the others).
static inline int32_t carp_pool_take(carp_pool *p, uint32_t keep) {
    const int32_t r = carp_atomic_add(&p->avail, -1);
    if (r <= (int32_t)keep) { carp_atomic_add(&p->avail, 1); return -1; }
    const int32_t t = carp_atomic_add(&p->take, 1);
    return p->ring[(uint32_t)t & (p->cap - 1u)];
}
// The owner gives a chunk back (it is the only one that does).
static inline void carp_pool_give(carp_pool *p, int32_t c) {
    p->ring[(uint32_t)p->put & (p->cap - 1u)] = c;
    p->put++;
    carp_mem_fence();                      // the ring entry before the credit
    carp_atomic_add(&p->avail, 1);
}

/* ------------------------------------------------------------ join header */

// Every join starts with this. h is published for producers (carp_join_admits).
typedef struct {
    volatile int32_t h;      int32_t _p0[7];
    uint32_t W, off, error;   int32_t _p1[5];
} carp_join_head;

_Static_assert(sizeof(carp_join_head) == 64, "carp_join_head");

static inline int carp_join_admits(const carp_join_head *j, uint32_t s) { return s - (uint32_t)j->h < j->W; }
static inline uint32_t carp_join_h(const carp_join_head *j) { return (uint32_t)j->h; }

/* ------------------------------------------------------------ concatenation */

typedef struct { int32_t first, last; uint32_t closed, word; } carp_cslot;
typedef struct { carp_join_head hd; carp_cslot slot[]; } carp_cjoin;

static inline uint32_t carp_cjoin_bytes(uint32_t wn) { return (uint32_t)sizeof(carp_cjoin) + wn * (uint32_t)sizeof(carp_cslot); }
static inline carp_cslot *carp_cjoin_slot(carp_cjoin *j, uint32_t s) { return &j->slot[s & (j->hd.W - 1u)]; }

// Descriptors producers send the owner: {ticket, chunk} or {ticket, CLOSE | word}.
#define CARP_CJOIN_CLOSE 0x80000000u
static inline void carp_cjoin_insert(carp_cjoin *j, carp_pool *p, uint32_t s, uint32_t d) {
    if (s - (uint32_t)j->hd.h >= j->hd.W) { j->hd.error |= 1u; return; }   // outside the window
    carp_cslot *sl = carp_cjoin_slot(j, s);
    if (d & CARP_CJOIN_CLOSE) { sl->closed = 1; sl->word = d & ~CARP_CJOIN_CLOSE; return; }
    const int32_t c = (int32_t)d;
    carp_chunk(p, c)[1] = (uint32_t)-1;
    if (sl->first < 0) sl->first = c; else carp_chunk(p, sl->last)[1] = (uint32_t)c;
    sl->last = c;
}
// The head ticket's next words: a pointer and a count (0: none yet).
static inline const uint32_t *carp_cjoin_peek(carp_cjoin *j, carp_pool *p, uint32_t *n) {
    carp_cslot *sl = carp_cjoin_slot(j, (uint32_t)j->hd.h);
    if (sl->first < 0) { *n = 0; return 0; }
    const uint32_t *c = carp_chunk(p, sl->first);
    *n = c[0] - j->hd.off;
    return c + CARP_CHUNK_HEAD + j->hd.off;
}
// k of those words read; a chunk read to its end goes back to the pool.
static inline void carp_cjoin_consume(carp_cjoin *j, carp_pool *p, uint32_t k) {
    carp_cslot *sl = carp_cjoin_slot(j, (uint32_t)j->hd.h);
    const uint32_t *c = carp_chunk(p, sl->first);
    j->hd.off += k;
    if (j->hd.off < c[0]) return;
    const int32_t next = (int32_t)c[1], done = sl->first;
    j->hd.off = 0;
    sl->first = next;
    if (next < 0) sl->last = -1;
    carp_pool_give(p, done);
}
// 1 if the head ticket is closed and read to its end; *word: its close word.
static inline int carp_cjoin_head_done(carp_cjoin *j, uint32_t *word) {
    carp_cslot *sl = carp_cjoin_slot(j, (uint32_t)j->hd.h);
    if (sl->first >= 0 || !sl->closed) return 0;
    *word = sl->word;
    return 1;
}
// Releases the head ticket (after carp_cjoin_head_done).
static inline void carp_cjoin_release(carp_cjoin *j) {
    carp_cslot *sl = carp_cjoin_slot(j, (uint32_t)j->hd.h);
    sl->first = sl->last = -1;
    sl->closed = 0;
    j->hd.h = j->hd.h + 1;
}
// Owner's first step: an empty join (h = 0 was written by the host).
static inline void carp_cjoin_init(carp_cjoin *j, uint32_t wn) {
    j->hd.W = wn; j->hd.off = 0; j->hd.error = 0;
    for (uint32_t i = 0; i < wn; i++) j->slot[i] = (carp_cslot){ -1, -1, 0, 0 };
}

/* ------------------------------------------------------------ monoid join */

// CARP_MJOIN_DEFINE(name, T, op): a join for values of type T (32-bit words
// only) with associative T op(T a, T b) (a first). Each slot holds its own
// value (for the scan) and, at a run's first slot, the run's last ticket and
// value; at its last slot, its first ticket. The run that starts at h holds
// acc op (its values), acc being every released ticket's values combined, so
// popping the head never needs an inverse.
#define CARP_MJOIN_DEFINE(name, T, op)                                                         \
typedef struct { uint32_t done, start, end, _p; T own, run; } name##_slot;                    \
typedef struct { carp_join_head hd; T acc; name##_slot slot[]; } name##_join;                  \
static inline uint32_t name##_bytes(uint32_t wn) {                                              \
    return (uint32_t)sizeof(name##_join) + wn * (uint32_t)sizeof(name##_slot);                  \
}                                                                                              \
static inline name##_slot *name##_at(name##_join *j, uint32_t s) { return &j->slot[s & (j->hd.W - 1u)]; } \
static inline void name##_init(name##_join *j, uint32_t wn, T identity) {                       \
    j->hd.W = wn; j->hd.off = 0; j->hd.error = 0; j->acc = identity;                            \
    for (uint32_t i = 0; i < wn; i++) j->slot[i].done = 0;                                      \
}                                                                                              \
/* Ticket s's value: merged with the run ending at s - 1 and the run starting at s + 1. */    \
static inline void name##_insert(name##_join *j, uint32_t s, T v) {                            \
    const uint32_t h = (uint32_t)j->hd.h;                                                      \
    if (s - h >= j->hd.W || name##_at(j, s)->done) { j->hd.error |= 1u; return; }              \
    uint32_t a = s, b = s;                                                                     \
    T run;                                                                                     \
    if (s != h && name##_at(j, s - 1u)->done) {                                                \
        a = name##_at(j, s - 1u)->start;                                                       \
        run = op(name##_at(j, a)->run, v);                                                     \
    } else if (s == h) {                                                                       \
        run = op(j->acc, v);                                                                   \
    } else {                                                                                   \
        run = v;                                                                               \
    }                                                                                          \
    if (s + 1u - h < j->hd.W && name##_at(j, s + 1u)->done) {                                  \
        b = name##_at(j, s + 1u)->end;                                                         \
        run = op(run, name##_at(j, s + 1u)->run);                                              \
    }                                                                                          \
    name##_slot *x = name##_at(j, s);                                                          \
    x->done = 1; x->own = v;                                                                   \
    name##_at(j, a)->end = b; name##_at(j, a)->run = run;                                      \
    name##_at(j, b)->start = a;                                                                \
}                                                                                              \
/* Tickets ready to release: the head run's length (0 if the head is missing). */             \
static inline uint32_t name##_ready(name##_join *j) {                                          \
    const uint32_t h = (uint32_t)j->hd.h;                                                      \
    return name##_at(j, h)->done ? name##_at(j, h)->end - h + 1u : 0u;                         \
}                                                                                              \
/* The head run's value: every value up to its last ticket combined (needs _ready). */        \
static inline T name##_head_total(name##_join *j) { return name##_at(j, (uint32_t)j->hd.h)->run; } \
/* Releases the head ticket: returns its exclusive prefix (needs _ready). */                  \
static inline T name##_pop(name##_join *j) {                                                   \
    const uint32_t h = (uint32_t)j->hd.h;                                                      \
    name##_slot *x = name##_at(j, h);                                                          \
    const T prefix = j->acc;                                                                   \
    j->acc = op(j->acc, x->own);                                                               \
    if (x->end != h) {                         /* the rest of the run keeps acc op (its values) */ \
        name##_slot *n = name##_at(j, h + 1u);                                                 \
        n->end = x->end; n->run = x->run;                                                      \
        name##_at(j, x->end)->start = h + 1u;                                                  \
    }                                                                                          \
    x->done = 0;                                                                               \
    j->hd.h = j->hd.h + 1;                                                                     \
    return prefix;                                                                             \
}

/* ------------------------------------------------------------ host setup */

// Before a run: a pool with every chunk free (cap a power of two), and a
// join's header: h = 0 and its window wn, a power of two (its owner
// initializes the slots on its first step).
__host__ static inline void carp_pool_setup(carp_dptr pool, uint32_t cap, uint32_t words) {
    int32_t hd[32] = { 0 };
    hd[0] = (int32_t)cap;                  // avail
    hd[16] = (int32_t)cap;                 // put: the ring's first cap entries are filled
    hd[24] = (int32_t)cap;
    hd[25] = (int32_t)words;
    carp_write(pool, hd, sizeof hd);
    for (uint32_t i = 0; i < cap; i++) {
        const int32_t c = (int32_t)i;
        carp_write(pool + (uint32_t)sizeof hd + 4u * i, &c, 4);
    }
}
__host__ static inline void carp_join_setup(carp_dptr join, uint32_t wn) {
    int32_t hd[16] = { 0 };
    hd[8] = (int32_t)wn;                   // W: producers read it before the owner's first step
    carp_write(join, hd, sizeof hd);
}

#ifdef CARP_PLATFORM_BP
/* ================================================================
 * BlackParrot: reaching the tiles and their DRAM (milestone1.md, P6)
 * ================================================================ */
// carp host side on BlackParrot (docs/planning/milestone1.md, P6).
//
// BlackParrot reaches the tiles with uncached loads and stores. A physical
// address with its top two bits 0b11 becomes a manycore packet to a compute
// tile (bp_me_manycore_mmio.sv:231, 143-146):
//   bits [2, 18)   word EPA in the tile (the tile's local byte address >> 2)
//   bits [18, 25)  global x
//   bits [25, 32)  global y
// bp_pma.sv makes such addresses uncached. Only 32-bit accesses are useful:
// one packet carries one word.
//
// Tiles cannot store into BlackParrot's bridge scratchpad: an incoming
// packet's EPA keeps 12 address bits per device (bp_me_manycore_mmio.sv:
// 316-319, 345-353), and the scratchpad is at bridge offset 0x1000
// (bp_me_manycore_bridge.sv:46). So completion is signalled the other way:
// a tile writes a word in its own memory, and BlackParrot polls it.

#include "bp_utils.h"

// Tile (0, 0)'s global coordinates (bsg_bladerunner_pkg.sv:57-58,
// bsg_machine_origin_coord_{x,y}_gp).
#ifndef CARP_BP_ORIGIN_X
#define CARP_BP_ORIGIN_X 2
#endif
#ifndef CARP_BP_ORIGIN_Y
#define CARP_BP_ORIGIN_Y 2
#endif

#define CARP_BP_MMIO_TILE (3ull << 38)

// A pointer to the word at byte address `local` in tile (x, y)'s memory
// (x, y relative to the tile group origin).
static inline volatile uint32_t *carp_bp_tile_ptr(int x, int y, uint32_t local) {
    uint64_t a = CARP_BP_MMIO_TILE
               | ((uint64_t)(CARP_BP_ORIGIN_Y + y) << 25)
               | ((uint64_t)(CARP_BP_ORIGIN_X + x) << 18)
               | (local & 0x3fffcu);
    return (volatile uint32_t *)(uintptr_t)a;
}

// A pointer to the word at manycore DRAM address `eva` (bit 31 set, e.g. the
// carp heap at 0x81800000), through the vcache window: top bits 0b10, word
// EPA in bits [2, 29), vcache x in [29, 36), and bit 36 selecting the south
// vcache row (bp_me_manycore_mmio.sv:149-155). The EPA and vcache follow the
// tiles' own hash with IPOLY off (bsg_manycore_dram_hash_function.sv): bit 5
// picks the column, bit 6 north (0) or south (1), and the word EPA is
// {eva[30:7], eva[4:2]}. Loads and stores go to the same vcache lines the
// tiles use, so they are coherent with the tiles; BlackParrot's own caches
// are not involved.
static inline volatile uint32_t *carp_bp_dram_ptr(uint32_t eva) {
    uint64_t epa = ((uint64_t)((eva >> 7) & 0xffffffu) << 3) | ((eva >> 2) & 7u);
    uint64_t a = (2ull << 38)
               | ((uint64_t)((eva >> 6) & 1u) << 36)
               | ((uint64_t)(CARP_BP_ORIGIN_X + ((eva >> 5) & 1u)) << 29)
               | (epa << 2);
    return (volatile uint32_t *)(uintptr_t)a;
}
static inline void carp_bp_dram_write(uint32_t eva, const uint32_t *src, uint32_t words) {
    for (uint32_t i = 0; i < words; i++) *carp_bp_dram_ptr(eva + 4 * i) = src[i];
}
static inline void carp_bp_dram_read(uint32_t eva, uint32_t *dst, uint32_t words) {
    for (uint32_t i = 0; i < words; i++) dst[i] = *carp_bp_dram_ptr(eva + 4 * i);
}

static inline void carp_bp_store(int x, int y, uint32_t local, uint32_t v) {
    *carp_bp_tile_ptr(x, y, local) = v;
}
static inline uint32_t carp_bp_load(int x, int y, uint32_t local) {
    return *carp_bp_tile_ptr(x, y, local);
}
// BlackParrot and the manycore share one clock (bsg_hammerblade.sv: both
// take clk_i), so cycle counts are manycore cycles.
static inline uint64_t carp_bp_cycles(void) {
    uint64_t c;
    __asm__ __volatile__("rdcycle %0" : "=r"(c));
    return c;
}
static inline void carp_bp_fence(void) { __asm__ __volatile__("fence" ::: "memory"); }

// Poll a tile word until it equals `want`; returns the number of loads.
static inline uint32_t carp_bp_wait_eq(int x, int y, uint32_t local, uint32_t want) {
    uint32_t n = 1;
    while (carp_bp_load(x, y, local) != want) n++;
    return n;
}

// Printing without printf: through BlackParrot's putchar (host EPA 0x1000).
static inline void carp_bp_puts(const char *s) { while (*s) bp_cprint(*s++); }
static inline void carp_bp_putu(uint64_t v) {
    char b[24]; int i = 0;
    do { b[i++] = '0' + v % 10; v /= 10; } while (v);
    while (i) bp_cprint(b[--i]);
}
static inline void carp_bp_putx(uint32_t v) {
    carp_bp_puts("0x");
    for (int s = 28; s >= 0; s -= 4) bp_hprint((v >> s) & 0xf);
}
// v / d with two decimals
static inline void carp_bp_putfix(uint64_t v, uint64_t d) {
    uint64_t c = (v * 100 + d / 2) / d;
    carp_bp_putu(c / 100); bp_cprint('.');
    bp_cprint('0' + (c / 10) % 10); bp_cprint('0' + c % 10);
}
#endif

#endif /* CARP_H */

#if defined(CARP_IMPLEMENTATION) && !defined(CARP__IMPLEMENTED)
#define CARP__IMPLEMENTED

#ifdef CARP__TILE
#if !defined(CARP_IMPL_WORKER) && !defined(CARP_IMPL_BRIDGE) && !defined(CARP_IMPL_MAIN)
#define CARP_IMPL_WORKER 1
#define CARP_IMPL_BRIDGE 1
#define CARP_IMPL_MAIN 1
#endif

#ifdef CARP_IMPL_WORKER
/* ================================================================
 * Tiles: the worker loop
 * ================================================================ */
// carp worker loop (see the step API above).
//
// Each worker copies the static part of every stage descriptor (step,
// state, queues, bounds, capacities) into its own memory once, so a scan
// only loads the words that change: a stage's done, claim and pending flags
// and its queues' counters.
#include "bsg_set_tile_x_y.h"   // bsg_x, bsg_y for bsg_fail()




typedef struct {
    carp_rt_stage *s;                   // the DRAM descriptor (flags live there)
    carp_step_fn step;
    void *state;
    int n_in, n_out;
    carp_mpmc *in[CARP_LOCAL_IO], *out[CARP_LOCAL_IO];
    int bound[CARP_LOCAL_IO], cap[CARP_LOCAL_IO];
    int batch;
    int coro;                           // a blocking stage (step: carp__coro_step)
    int closed;                         // its closed outputs, as last read (bound 0 on each)
} local_stage;

static local_stage ls[CARP_WORKER_MAX_STAGES];       // this tile's memory
static int pool[CARP_BUF_WORDS];
// The step's carp_io, at the same DMEM address on every tile: a blocking
// stage keeps its io pointer while it moves between tiles.
static carp_io io;
void *carp__state;
static local_stage *cur;                // the stage whose step is running (carp_close)

// Can stage l run now? Sets io->final. Plain loads; no claim needed.
// want: the input count that counts as ready (1, or the stage's batch).
// The pending word has_work read last, for try_step: in DMEM, so the scan
// has no address-taken local (an int * out-parameter made carp_worker ~200
// bytes bigger and a switch ~16 cycles slower, tests/switch).
static int pend_word;
static int has_work(carp_rt_graph *g, local_stage *l, carp_io *io, int want) {
    io->final = 0;
    const int w = l->s->pending;
    const int p = (int16_t)w;                   // the wait; the closed outputs are above it
    pend_word = w;
    if (p == CARP__WAIT_WORD) return *l->s->watch != l->s->seen;   // carp_yield_on
    if (l->n_in == 0 || p == 1) return 1;           // a source, or buffered work
    if (p >= 2 && !g->bulk) {                       // a blocking stage waits on input p - 2
        carp_mpmc *q = l->in[p - 2];
        if (!q->open) return 1;                     // open before ready, as below
        return q->ready >= want;
    }
    int closed = 1, ready = 0;
    for (int i = 0; i < l->n_in; i++) {
        // open before ready: a producer commits (ready) before it closes
        // (open), with a fence between (finish_stage)
        if (l->in[i]->open) closed = 0;
        int r = l->in[i]->ready;
        if (r >= want || (r > 0 && closed)) ready = 1;
    }
    if (g->bulk) {
        if (!closed) return 0;
        io->final = !ready;
        return 1;
    }
    if (ready) return 1;
    if (closed) { io->final = 1; return 1; }
    return 0;
}

static int has_room(local_stage *l) {
    for (int o = 0; o < l->n_out; o++)
        if (l->out[o]->credits < l->bound[o]) return 0;
    return 1;
}

// Once per stage: out of the scan's I-cache sets.
static void __attribute__((noinline, section(".text.carp_cold"))) finish_stage(carp_rt_graph *g, local_stage *l) {
    carp_fence();                               // commits land before closing
    for (int o = 0; o < l->n_out; o++)
        if (!(l->closed >> o & 1)) carp_amoadd(&l->out[o]->open, -1);
    l->s->done = 1;
    carp_fence();
    carp_amoadd(g->done_count, 1);
}

// Tries one step of l (already claimed). Returns 1 if a step ran and made
// progress; a CARP_BLOCKED step counts as not run, so the scan goes on.
// One copy of the commit, for try_step and carp__emit_wait (I-cache).
static void __attribute__((noinline)) carp__commit(int o) {
    carp_mpmc_commit(io.out[o], io.buf[o], io.count[o], io.bound[o], io.cap[o]);
}

// Another tile closed outputs of l (carp_close): no room is reserved on them.
static void __attribute__((noinline, section(".text.carp_cold"))) closed_refresh(local_stage *l, int cl) {
    l->closed = cl;
    for (int o = 0; o < l->n_out; o++)
        if (cl >> o & 1) l->bound[o] = 0;
}

static void set_pending(local_stage *l) {
    if (io.pending == CARP__WAIT_WORD) { l->s->watch = io.watch; l->s->seen = io.seen; }
    // others read it after the claim's release fence
    l->s->pending = (int)((uint32_t)l->closed << 16 | ((uint32_t)io.pending & 0xffffu));
}

static int try_step(carp_rt_graph *g, local_stage *l) {
    if (!has_work(g, l, &io, 1)) return 0;
    const int word = pend_word;
    const int cl = (int)((uint32_t)word >> 16);  // closed outputs, from the pending word
    if (__builtin_expect(cl != l->closed, 0)) closed_refresh(l, cl);
    io.n_in = l->n_in;
    io.n_out = l->n_out;
    for (int i = 0; i < l->n_in; i++) io.in[i] = l->in[i];
    int o, used = 0;
    for (o = 0; o < l->n_out; o++) {
        io.out[o] = l->out[o];
        io.bound[o] = l->bound[o];
        io.count[o] = 0;
        io.buf[o] = pool + used;
        io.cap[o] = l->cap[o];
        used += l->bound[o];
        if (!carp_mpmc_reserve(io.out[o], io.bound[o])) break;
    }
    if (o < l->n_out) {                         // not enough room: undo, skip
        while (o-- > 0) carp_mpmc_unreserve(io.out[o], io.bound[o]);
        return 0;
    }
    io.pending = 0;
    io.coro = l->coro;
    io.popped = 0;
    io.emitted = 0;
    io.held = (1 << l->n_out) - 1;
    cur = l;
    carp_status st = l->step(l->state, &io);
    if (st == CARP_BLOCKED) {                   // no progress: give the room back
        for (o = 0; o < l->n_out; o++)
            if (io.held >> o & 1) carp_mpmc_unreserve(io.out[o], io.bound[o]);
        // a blocking stage's wait; a step's wait on a word (the bridges), or the end of one
        if (__builtin_expect(l->coro || io.pending == CARP__WAIT_WORD || (int16_t)word == CARP__WAIT_WORD, 1)) set_pending(l);
        return 0;
    }
    set_pending(l);
    for (o = 0; o < l->n_out; o++)
        if (io.held >> o & 1) carp__commit(o);
    if (__builtin_expect(st == CARP_DONE, 0)) finish_stage(g, l);
    return 1;
}

int carp_worker(carp_rt_graph *g) {
    if (g->n > CARP_WORKER_MAX_STAGES) bsg_fail();
    for (int j = 0; j < g->n; j++) {
        carp_rt_stage *s = &g->stages[j];
        local_stage *l = &ls[j];
        l->s = s; l->step = s->step; l->state = s->state;
        l->n_in = s->n_in; l->n_out = s->n_out;
        l->batch = s->batch > 1 ? s->batch : 1;
        l->coro = s->step == carp__coro_step;
        l->closed = 0;
        if (l->n_in > CARP_LOCAL_IO || l->n_out > CARP_LOCAL_IO) bsg_fail();
        int used = 0;
        for (int i = 0; i < l->n_in; i++) l->in[i] = s->in[i];
        for (int o = 0; o < l->n_out; o++) {
            l->out[o] = s->out[o]; l->bound[o] = s->bound[o]; l->cap[o] = s->out[o]->cap;
            used += l->bound[o];
        }
        if (used > CARP_BUF_WORDS) bsg_fail();     // the stage's bounds are too big
    }
    int ran_total = 0;
    while (*g->done_count < g->n) {
        int ran = 0;
        // pass 0 prefers full batches; pass 1 takes any work (work-conserving)
        for (int pass = 0; pass < 2 && !ran; pass++)
        for (int j = 0; j < g->n && !ran; j++) {
            local_stage *l = &ls[j];
            carp_rt_stage *s = l->s;
            if (s->done || s->claim) continue;
            carp_io probe;
            if (!has_room(l) || !has_work(g, l, &probe, pass ? 1 : l->batch)) continue;
            if (carp_amoswap(&s->claim, 1)) continue;               // another worker has it
            if (!s->done) ran = try_step(g, l);
            carp_fence();
            s->claim = 0;
        }
        ran_total += ran;
    }
    return ran_total;
}

// Blocking stages (milestone6.md). A blocking stage is a coroutine. A step
// resumes it, with this step's room reserved, until it waits: carp_pop on an
// empty input, carp_emit beyond the room, or carp_yield. io.wait says which,
// and becomes the stage's pending word, so a scan runs it again only when it
// can go on. What it emitted is committed when the step ends, as for a step
// function.
//
// DMEM mode (carp_coro): the stage runs on coro_area, at the same address on
// every tile, so the pointers in its frames stay right wherever it goes on.
// When it waits, the area's live part [sp, top) goes to its save area in
// DRAM; resuming copies it back unless this tile's area still holds that
// very copy (resident, gen). DRAM mode: the stage runs on its own stack in
// DRAM, and a switch only moves registers. Either way the worker's
// registers stay on its stack in DMEM (carp__coro_switch), and a resume
// loads the carp_coro's words at once, in one round trip to DRAM.
#define CORO_WORDS (CARP_CORO_DMEM ? CARP_CORO_DMEM / 4u : 1u)
#define CORO_CANARY 0xc0a0ca11u
#define CORO_FRAME 112                  // carp__coro_switch's saved registers
static uint32_t coro_area[CORO_WORDS] __attribute__((aligned(16)));
static uint32_t worker_sp, coro_sp;
static carp_coro *running;              // the coroutine this tile is running
static carp_coro *resident;             // whose stack coro_area holds
static uint32_t resident_gen;
#define CORO_DONE (-1)                  // io.wait: the stage function returned

// carp__coro_switch(save, sp): pushes the callee-saved registers, stores sp
// in *save, moves to sp and pops its registers there. In .text with the
// worker loop: every wait runs it, so it must not share I-cache sets with
// the loop (milestone6.md; .text.carp_deep, after libc, did).
void carp__coro_switch(uint32_t *save, uint32_t sp);
__asm__(".pushsection .text,\"ax\",@progbits\n"
        ".globl carp__coro_switch\n.type carp__coro_switch, @function\n"
        "carp__coro_switch:\n"
        "    addi sp, sp, -112\n"
        "    sw ra, 0(sp)\n   sw s0, 4(sp)\n   sw s1, 8(sp)\n   sw s2, 12(sp)\n"
        "    sw s3, 16(sp)\n  sw s4, 20(sp)\n  sw s5, 24(sp)\n  sw s6, 28(sp)\n"
        "    sw s7, 32(sp)\n  sw s8, 36(sp)\n  sw s9, 40(sp)\n  sw s10, 44(sp)\n"
        "    sw s11, 48(sp)\n"
        "    fsw fs0, 52(sp)\n  fsw fs1, 56(sp)\n  fsw fs2, 60(sp)\n  fsw fs3, 64(sp)\n"
        "    fsw fs4, 68(sp)\n  fsw fs5, 72(sp)\n  fsw fs6, 76(sp)\n  fsw fs7, 80(sp)\n"
        "    fsw fs8, 84(sp)\n  fsw fs9, 88(sp)\n  fsw fs10, 92(sp)\n fsw fs11, 96(sp)\n"
        "    sw sp, 0(a0)\n"
        "    mv sp, a1\n"
        "    lw ra, 0(sp)\n   lw s0, 4(sp)\n   lw s1, 8(sp)\n   lw s2, 12(sp)\n"
        "    lw s3, 16(sp)\n  lw s4, 20(sp)\n  lw s5, 24(sp)\n  lw s6, 28(sp)\n"
        "    lw s7, 32(sp)\n  lw s8, 36(sp)\n  lw s9, 40(sp)\n  lw s10, 44(sp)\n"
        "    lw s11, 48(sp)\n"
        "    flw fs0, 52(sp)\n  flw fs1, 56(sp)\n  flw fs2, 60(sp)\n  flw fs3, 64(sp)\n"
        "    flw fs4, 68(sp)\n  flw fs5, 72(sp)\n  flw fs6, 76(sp)\n  flw fs7, 80(sp)\n"
        "    flw fs8, 84(sp)\n  flw fs9, 88(sp)\n  flw fs10, 92(sp)\n flw fs11, 96(sp)\n"
        "    addi sp, sp, 112\n"
        "    ret\n"
        ".size carp__coro_switch, .-carp__coro_switch\n"
        ".popsection\n");

void carp__yield(void) {
    if (!running) bsg_fail();                   // a wait outside a blocking stage
    carp__coro_switch(&coro_sp, worker_sp);
}

void carp_yield(void) {
    io.wait = 1;
    carp__yield();
}

carp_io *carp_stage_io(void) { return &io; }    // one carp_io per tile, at the same address on each

void carp_yield_on(const volatile int32_t *word, int32_t seen) {
    if (!running) bsg_fail();                   // only a blocking stage waits
    io.wait = CARP__WAIT_WORD;
    io.watch = word;
    io.seen = seen;
    carp__yield();
}

static void coro_run(carp_coro *c) {
    ((void (*)(void *, carp_io *))(uintptr_t)c->fn)(carp_ptr(c->state), &io);
}

// The first frame a new stage's switch pops returns here.
static void __attribute__((noreturn, used, section(".text.carp_cold"))) coro_start(void) {
    coro_run(running);
    io.wait = CORO_DONE;
    carp__coro_switch(&coro_sp, worker_sp);   // never resumed
    __builtin_unreachable();
}

carp_status carp__coro_step(void *p, carp_io *iop) {
    carp_coro *c = p;
    (void)iop;                                  // == &io
    const carp_coro k = *c;                     // every word in one round trip
    const int dmem = CARP_CORO_DMEM && k.mode == CARP_CORO_DMEM_MODE;
    const uint32_t top = dmem ? (uint32_t)(uintptr_t)&coro_area[CORO_WORDS] : k.stack + k.bytes;
    const uint32_t lo = top - k.bytes;          // DMEM mode: its save area holds [lo, top)
    volatile uint32_t *save = (uint32_t *)(uintptr_t)k.stack;
    io.wait = 0;
    carp__state = carp_ptr(k.state);
    running = c;
    uint32_t sp = k.sp;
    if (!sp) {                                  // a new stage: a frame for carp__coro_switch to pop
        sp = top - CORO_FRAME;
        ((volatile uint32_t *)(uintptr_t)sp)[0] = (uint32_t)(uintptr_t)coro_start;
    } else if (dmem && (resident != c || resident_gen != k.gen)) {   // the area holds another copy
        volatile uint32_t *from = save + (sp - lo) / 4u, *to = (uint32_t *)(uintptr_t)sp;
        uint32_t n = (top - sp) / 4u, i = 0;
        for (; i + 8 <= n; i += 8) {            // eight loads out before any is used
            uint32_t w0 = from[i], w1 = from[i + 1], w2 = from[i + 2], w3 = from[i + 3];
            uint32_t w4 = from[i + 4], w5 = from[i + 5], w6 = from[i + 6], w7 = from[i + 7];
            to[i] = w0; to[i + 1] = w1; to[i + 2] = w2; to[i + 3] = w3;
            to[i + 4] = w4; to[i + 5] = w5; to[i + 6] = w6; to[i + 7] = w7;
        }
        for (; i < n; i++) to[i] = from[i];
    }
    if (dmem) {
        if (coro_area[0] != CORO_CANARY) coro_area[0] = CORO_CANARY;
        resident = 0;                           // the area is the stage's while it runs
    }
    carp__coro_switch(&worker_sp, sp);
    running = 0;
    if (dmem && coro_area[0] != CORO_CANARY) bsg_fail();   // it ran past the area
    if (io.wait == CORO_DONE) {
        c->sp = 0;
        return CARP_DONE;
    }
    sp = coro_sp;
    if (sp < lo + (dmem ? 0u : 16u)) bsg_fail();   // deeper than carpcc's depth
    if (dmem) {
        volatile uint32_t *to = save + (sp - lo) / 4u;
        const uint32_t *from = (const uint32_t *)(uintptr_t)sp;
        for (uint32_t i = 0, n = (top - sp) / 4u; i < n; i++) to[i] = from[i];
        c->gen = k.gen + 1u;
        resident = c;
        resident_gen = k.gen + 1u;
    }
    c->sp = sp;
    io.pending = io.wait;
    int progress = io.popped | io.emitted;
    for (int o = 0; o < io.n_out; o++) progress |= io.count[o];
    return progress ? CARP_CONTINUE : CARP_BLOCKED;
}

// A closed input is empty only once every committed item is claimed
// (head == tail; tail is final once the input closes). A try_pop can see
// none while another consumer's overshoot is still being refunded, so a
// closed input with head < tail is tried again.
#define CARP__COLD __attribute__((noinline, section(".text.carp_cold")))   // after libc (bringup.md B18)

int __attribute__((noinline)) carp__try_pop(carp_mpmc *q, int *out, int max) { return carp_mpmc_try_pop(q, out, max); }

static CARP__COLD int closed_pop(carp_io *iop, int i, int *out, int max) {
    carp_mpmc *q = iop->in[i];
    for (;;) {
        int n = carp_try_pop(iop, i, out, max);
        if (n || q->head == q->tail) return n;
    }
}

CARP__COLD int carp__pop_wait(carp_io *iop, int i, int *out, int max) {
    for (;;) {
        if (!iop->in[i]->open) return closed_pop(iop, i, out, max);   // open before ready
        iop->wait = 2 + i;
        carp__yield();
        int n = carp_try_pop(iop, i, out, max);
        if (n) return n;
    }
}

// Out of room on output o: commit what the step emitted there and reserve
// the next bound[o] at once, so the stage goes on without a switch; only a
// full queue makes it wait (and the next step reserves room again).
void carp__emit_wait(carp_io *iop, int o, int n) {
    if (!iop->coro || n > iop->bound[o]) bsg_fail();   // past a step's bound, or a record bigger than it
    carp__commit(o);
    iop->emitted += iop->count[o];
    iop->count[o] = 0;
    if (carp_mpmc_reserve(iop->out[o], iop->bound[o])) return;
    iop->held &= ~(1 << o);
    iop->wait = 1;
    carp__yield();                              // the next step has bound[o] free
}

// carp_close (milestone7.md 4.5): commit what o holds, give back the rest of
// its room, then close it; bound 0 from now on, so the worker reserves
// nothing there and an emit fails (carp__emit_wait).
CARP__COLD void carp_close(carp_io *iop, int o) {
    local_stage *l = cur;
    if (l->closed >> o & 1) return;
    if (iop->held >> o & 1) {
        carp__commit(o);
        iop->emitted += iop->count[o];
        iop->held &= ~(1 << o);
    }
    iop->count[o] = 0;
    iop->bound[o] = 0;
    carp_fence();                               // the commit lands before the close
    carp_amoadd(&iop->out[o]->open, -1);
    l->closed |= 1 << o;
    l->bound[o] = 0;
    // in the pending word, above the wait (set_pending keeps it there)
    l->s->pending = (int)((uint32_t)l->closed << 16 | ((uint32_t)l->s->pending & 0xffffu));
}

int carp_pop_n(carp_io *iop, int i, int *out, int n) {
    int got = 0;
    while (got < n) {
        int k = carp_pop(iop, i, out + got, n - got);
        if (!k) break;
        got += k;
    }
    return got;
}

int carp_pop_any(carp_io *iop, int *in, int *out, int max) {
    for (;;) {
        int open = 0, left = 0;
        for (int i = 0; i < iop->n_in; i++) {
            carp_mpmc *q = iop->in[i];
            const int o = q->open;              // open before ready
            int n = carp_try_pop(iop, i, out, max);
            if (n) { *in = i; return n; }
            if (o) open = 1;
            else if (q->head != q->tail) left = 1;   // closed, a refund in flight (closed_pop)
        }
        if (open) {
            iop->wait = 0;
            carp__yield();
        } else if (!left) {
            return 0;
        }
    }
}
#endif /* CARP_IMPL_WORKER */

#if defined(CARP_IMPL_BRIDGE)
/* ================================================================
 * Tiles: bridges between cells and host queues (milestone4.md 4.3, milestone7.md 4.2)
 * ================================================================ */
// Rings between two step functions, send and recv, or between one of them
// and the host. Two uses:
//   - Bridges between cells (docs/planning/milestone4.md 4.3; cuda-lite).
//   - Host queues (docs/planning/milestone7.md 4.2): the host is send for a
//     queue it feeds and recv for a queue it reads. The ring is in DRAM.
//
// A tile's memory takes remote loads and stores but no remote atomics: an
// amoswap is a lock, and amoadd is an error (bsg_manycore_endpoint_standard.sv:
// 232-273). carp's queues need amoadd, so a queue can't live in another
// tile's DMEM, and a tile's DRAM addresses only reach its own cell. So the
// host splits each queue whose producers and consumer are in different cells:
//
//   producers -> q_p (DRAM, cell p) -> send ==ring==> recv -> q (DRAM, cell C) -> consumer
//
// The ring is in the DMEM of a tile in cell C, named by global address.
// send writes it with remote stores, recv reads it (also by global address:
// its worker may be any tile of cell C). One send and one recv per ring, and
// a worker claims a stage before stepping it, so the ring is single-producer,
// single-consumer and needs no atomics. The host, on its end of a host
// queue's ring, is one more such writer or reader.
//
// Records: a producer's commit lands in q_p at once (ready += n), and send
// takes exactly `ready` items, so it only ever moves whole commits. It writes
// them as one frame, a length word then the items. recv emits whole frames,
// so the consumer of q sees the producer's commits unsplit, as without a
// bridge (milestone3.md 4.3 relies on this). A send to the host (split) may
// cut frames anywhere: the host sees items, not commits.
//
// Positions run modulo 2 * size, so they never wrap wrongly (the count of
// words used is t - h modulo 2 * size, and full and empty differ). The tail
// word holds the closed flag too, 2 * tail + closed: a reader waiting on
// that one word (CARP__WAIT_WORD) wakes for new frames and for the close.

#define R_TAIL   0      // 2 * position + closed (send stores it, after the frame)
#define R_HEAD   4      // position: words consumed (recv stores it; send reads it)
#define R_DATA   8

#define CARP__BRIDGE __attribute__((noinline, section(".text.carp_cold")))   // off the hot code's I-cache lines

static inline volatile int *ring_word(uint32_t ring, uint32_t i) { return (volatile int *)(ring + 4u * i); }
static inline uint32_t ring_adv(uint32_t p, uint32_t n, uint32_t size) { p += n; return p >= 2u * size ? p - 2u * size : p; }
static inline uint32_t ring_used(uint32_t t, uint32_t h, uint32_t size) { return t >= h ? t - h : t + 2u * size - h; }
static inline uint32_t ring_slot(uint32_t p, uint32_t size) { return R_DATA + (p >= size ? p - size : p); }

CARP__BRIDGE carp_status carp__send(carp_send_state *s, carp_io *io) {
    carp_mpmc *in = io->in[0];
    int r = in->ready;
    if (r == 0) {
        if (!io->final) return CARP_BLOCKED;
        carp_fence();                                   // every frame lands first
        *ring_word(s->ring, R_TAIL) = (int)(2u * s->tail + 1u);
        carp_fence();
        return CARP_DONE;
    }
    const uint32_t size = s->size, want = s->split ? 2u : (uint32_t)r + 1u;
    uint32_t room = size - ring_used(s->tail, s->head, size);
    if (room < want) {
        s->head = (uint32_t)*ring_word(s->ring, R_HEAD);   // a remote load: only when short
        room = size - ring_used(s->tail, s->head, size);
        if (room < want) {                              // wait for the reader to move the head
            io->pending = CARP__WAIT_WORD;
            io->watch = (const volatile int32_t *)ring_word(s->ring, R_HEAD);
            io->seen = (int32_t)s->head;
            return CARP_BLOCKED;
        }
    }
    if ((uint32_t)r + 1u > room) r = (int)room - 1; // split only: as much as fits
    uint32_t t = s->tail;
    *ring_word(s->ring, ring_slot(t, size)) = r;
    t = ring_adv(t, 1u, size);
    int buf[16];
    for (int done = 0; done < r;) {
        int k = carp_mpmc_try_pop(in, buf, r - done < 16 ? r - done : 16);
        for (int j = 0; j < k; j++) {
            *ring_word(s->ring, ring_slot(t, size)) = buf[j];
            t = ring_adv(t, 1u, size);
        }
        done += k;
    }
    carp_fence();                                       // the frame before the tail
    s->tail = t;
    *ring_word(s->ring, R_TAIL) = (int)(2u * t);
    return CARP_CONTINUE;
}

CARP__BRIDGE carp_status carp__recv(carp_recv_state *s, carp_io *io) {
    const uint32_t w = (uint32_t)*ring_word(s->ring, R_TAIL), t = w >> 1, size = s->size;
    uint32_t h = s->head;
    if (t == h) {
        if (w & 1u) return CARP_DONE;                   // closed, and everything taken
        io->pending = CARP__WAIT_WORD;                  // wait for a frame or the close
        io->watch = (const volatile int32_t *)ring_word(s->ring, R_TAIL);
        io->seen = (int32_t)w;
        return CARP_BLOCKED;
    }
    while (h != t) {
        int n = *ring_word(s->ring, ring_slot(h, size));
        if (n > carp_room(io, 0)) break;                // the next frame waits for a later step
        uint32_t p = ring_adv(h, 1u, size);
        for (int j = 0; j < n; j++) {
            carp_emit(io, 0, *ring_word(s->ring, ring_slot(p, size)));
            p = ring_adv(p, 1u, size);
        }
        h = p;
    }
    if (h == s->head) return CARP_BLOCKED;
    s->head = h;
    *ring_word(s->ring, R_HEAD) = (int)h;
    return CARP_CONTINUE;
}
#endif /* CARP_IMPL_BRIDGE */

#ifdef CARP_IMPL_MAIN
/* ================================================================
 * Tiles: main and setup (milestone2.md 4.3)
 * ================================================================ */
// carp_device_main: the tiles' side of carp_run (docs/planning/milestone2.md, 4.3).
// With CARP_CUDA, carp_kernel instead: the same run as a cuda-lite kernel
// (bsg_replicant, docs/planning/milestone4.md 4.1).
//
// Every tile sleeps on carp_mbox[CARP_MB_GO]. BlackParrot writes the
// descriptor address and then a new sequence number. Tile 0 turns the
// descriptor into the worker's stage table (stage number -> carp__kinds[])
// and sets up the queues; after a barrier, tiles below `workers` run
// carp_worker; after a second barrier tile 0 reports the sequence number.
#include "bsg_set_tile_x_y.h"

_Static_assert(sizeof(carp_rt_stage) == CARP_RT_STAGE_BYTES, "carp.h descriptor: CARP_RT_STAGE_BYTES");
_Static_assert(sizeof(carp_mpmc) == CARP_MPMC_HEADER_BYTES, "carp.h descriptor: CARP_MPMC_HEADER_BYTES");
_Static_assert(__builtin_offsetof(carp_mpmc, hwm) == CARP_MPMC_HWM_OFFSET, "carp.h descriptor: CARP_MPMC_HWM_OFFSET");
_Static_assert(CARP_LOCAL_IO >= CARP_STAGE_IO && CARP_WORKER_MAX_STAGES >= CARP_MAX_STAGES, "the worker caches less than carp_desc allows");

_Static_assert(CARP_BUF_WORDS == CARP_OUT_BUF_WORDS, "carp.h descriptor: CARP_OUT_BUF_WORDS");

#ifndef CARP_CUDA
volatile int carp_mbox[CARP_MB_WORDS];
static volatile int bar __attribute__((section(".dram")));
#endif

carp_status carp__send(carp_send_state *s, carp_io *io);   // bridges and host queues
carp_status carp__recv(carp_recv_state *s, carp_io *io);

// Tile 0: build the worker's stage table and initialize the queues.
static int setup(carp_desc *d, carp_step_fn const *kinds, int n_kinds) {
    if (d->magic != CARP_DESC_MAGIC) return CARP_ERR_MAGIC;
    carp_rt_stage *rs = (carp_rt_stage *)d->rt_stages;
    for (uint32_t q = 0; q < d->n_queues; q++)
        if (d->q[q].init) carp_queue_init((carp_mpmc *)d->q[q].eva, d->q[q].cap, d->q[q].producers);
    for (uint32_t i = 0; i < d->n_stages; i++) {
        carp_desc_stage *ds = &d->s[i];
        carp_step_fn step;
        if (ds->kind == CARP_KIND_SEND) step = (carp_step_fn)carp__send;
        else if (ds->kind == CARP_KIND_RECV) step = (carp_step_fn)carp__recv;
        else
        if (ds->kind >= (uint32_t)n_kinds) return CARP_ERR_KIND;
        else step = kinds[ds->kind];
        carp_rt_stage st = { .step = step, .state = (void *)ds->state,
                             .n_in = ds->n_in, .n_out = ds->n_out, .batch = ds->batch };
        if (ds->coro) {                    // a blocking stage: its step resumes it
            carp_coro *c = (carp_coro *)ds->coro;
            c->fn = (uint32_t)(uintptr_t)step;
            st.step = carp__coro_step;
            st.state = c;
        }
        for (uint32_t k = 0; k < ds->n_in; k++) st.in[k] = (carp_mpmc *)d->q[ds->in[k]].eva;
        for (uint32_t k = 0; k < ds->n_out; k++) {
            st.out[k] = (carp_mpmc *)d->q[ds->out[k]].eva;
            st.bound[k] = ds->bound[k];
        }
        rs[i] = st;
    }
    *(volatile int *)d->done_count = 0;
    d->steps = 0;
    carp_fence();
    return 0;
}

#ifdef CARP_CUDA
#include "bsg_cuda_lite_barrier.h"

// Bridge rings between cells (milestone4.md 4.3): the host
// lays them out here, in this tile's DMEM; tiles reach them by global address.
int carp_bridge_arena[CARP_BRIDGE_WORDS] __attribute__((used, aligned(32)));

// One run on this cell's tile group. cuda-lite has set __bsg_x, __bsg_y
// and __bsg_id; every tile of the group calls this with the same argument.
int carp_kernel(uint32_t desc_eva) {
    carp_desc *d = (carp_desc *)desc_eva;
    extern carp_step_fn const carp__kinds[];
    extern const int carp__n_kinds;
    bsg_barrier_tile_group_init();
    if (__bsg_id == 0) {
        d->error = setup(d, carp__kinds, carp__n_kinds);
        carp_fence();
    }
    bsg_barrier_tile_group_sync();
    if (!d->error && __bsg_id < (int)d->workers) {
        carp_rt_graph g = { d->n_stages, (carp_rt_stage *)d->rt_stages,
                            (volatile int *)d->done_count, d->bulk };
        int steps = carp_worker(&g);
        carp_amoadd((volatile int *)&d->steps, steps);
    }
    carp_fence();
    bsg_barrier_tile_group_sync();
    return 0;
}
#else
int carp_device_main(carp_step_fn const *kinds, int n_kinds) {
    bsg_set_tile_x_y();
    int id = __bsg_y * bsg_tiles_X + __bsg_x, ntiles = bsg_tiles_X * bsg_tiles_Y;
    int round = 0, seq = 0;
    for (int i = 0; i < CARP_MB_WORDS; i++) carp_mbox[i] = 0;
    carp_fence();
    // The ARM starts BlackParrot after one finish packet (ps.cpp,
    // NUM_MC_FINISH); send it without bsg_finish()'s halt.
    if (id == 0) bsg_remote_ptr_io_store(IO_X_INDEX, 0xEAD0, 0);
    for (;;) {
        seq = carp_wait_change(&carp_mbox[CARP_MB_GO], seq);
        if (seq < 0) break;
        carp_desc *d = (carp_desc *)carp_mbox[CARP_MB_DESC];
        if (id == 0) carp_mbox[CARP_MB_ERROR] = setup(d, kinds, n_kinds);
        carp_barrier(&bar, ntiles, &round);
        // a bad descriptor: every tile sees the error and skips the run
        int err = *carp_tile_ptr(0, 0, &carp_mbox[CARP_MB_ERROR]);
        if (!err && id < (int)d->workers) {
            carp_rt_graph g = { d->n_stages, (carp_rt_stage *)d->rt_stages,
                                (volatile int *)d->done_count, d->bulk };
            int steps = carp_worker(&g);
            carp_amoadd((volatile int *)&d->steps, steps);
        }
        carp_barrier(&bar, ntiles, &round);
        if (id == 0) {
            carp_fence();
            carp_mbox[CARP_MB_DONE] = seq;
        }
    }
    bsg_wait_while(1);
    return 0;
}
#endif
#endif /* CARP_IMPL_MAIN */

#else /* a host */

/* ================================================================
 * Host: graph objects, shared by every host platform
 * ================================================================ */
// Host-side graph objects, shared by graph building, carp_run_host and each
// platform's runtime: BlackParrot (runs on the tiles), x86 (carp_run_host
// and the multithreaded CPU runtime) and cuda-lite.

struct carp_hq;    // carp_run_host's queue in BlackParrot's memory
struct carp__co;   // a host coroutine (a blocking stage run on the host)

// What a host step's carp_io points at. carp_run_host leaves buf and pop
// NULL: emits go straight into its rings. The CPU runtime sets
// them: emits go to a reserved buffer, pops to a carp_mpmc. avail(i): 0
// input i is open, 1 closed with items left, 2 closed and empty.
// refill(o): a blocking stage is out of room on output o: commit, and
// reserve bound[o] again if there is room (1) or not (0, held loses o).
struct carp_hio {
    struct carp_stage *s;
    int count[CARP_STAGE_IO];               // emitted this step, per output
    int *buf[CARP_STAGE_IO];
    int held;                               // outputs whose room is reserved (a bit each)
    int (*pop)(struct carp_hio *h, int i, int *out, int max);
    int (*avail)(struct carp_hio *h, int i);
    int (*refill)(struct carp_hio *h, int o);
    void (*close)(struct carp_hio *h, int o);   // carp_close: commit o, then close it (NULL: carp_run_host)
    void *rt;
};

struct carp_queue {
    carp_graph *g;
    int idx;
    int cap;
    int producers, consumers;
    uint32_t eva;
    struct carp_hq *hq;          // carp_run_host's queue
    uint32_t cpu_hwm;            // the CPU runtime's high-water mark
};

struct carp_stage {
    carp_graph *g;
    int idx;
    int kind;
    uint32_t state_bytes;
    uint32_t *init;              // initial State, copied at carp_stage_new
    uint32_t state_eva;
    int n_in, n_out;
    carp_queue *in[CARP_STAGE_IO], *out[CARP_STAGE_IO];
    int bound[CARP_STAGE_IO];
    int batch;
    int cell;                    // carp_place: the cell whose workers run it
    uint32_t *host_state;        // carp_run_host's State
    int coro;                    // a blocking stage (milestone6.md)
    struct carp__co *co;         // its coroutine in a host run (NULL: not started)
    carp_io co_io;               // its carp_io in a host run: the same for its whole life
    struct carp_hio co_hio;
    volatile int closed;         // in a host run: outputs closed with carp_close (a bit each)
    carp_status (*ifn)(void *, carp_io *);   // a stage the run added (a host queue's send or recv)
    const char *iname;
};

struct carp_graph {
    int n_stages, n_queues;
    carp_stage stages[CARP_MAX_STAGES];
    carp_queue queues[CARP_MAX_QUEUES];
    int error;                   // a build error was reported
    int ran_on_host;             // the last run was carp_run_host or the CPU runtime
    int ran_cpu;                 // the last run was the CPU runtime (x86 carp_run)
    int has_host;                // carp_host_stage was called
    carp_stage host;             // the host stage (outside stages[]: never scheduled)
    int n_user;                  // stages the program made; a run may add more after them
    struct carp__sess *sess;     // the last carp_start's run
};

// Host coroutines (below) and blocking stages on a host.
struct carp__co *carp__co_new(void (*fn)(void *), void *arg);
int carp__co_resume(struct carp__co *c);     // 1: it suspended; 0: fn returned
void carp__co_suspend(void);                 // from inside: back to its resumer
void carp__co_free(struct carp__co *c);
// One step of a blocking stage: the runner has set s->co_io and s->co_hio
// for this step. Returns as a step function would.
carp_status carp__coro_resume(carp_stage *s);
void carp__coro_reset(carp_stage *s);        // drops a coroutine left from an earlier run
// A blocking stage's carp_coro, but for state, stack and fn: DMEM mode when
// carpcc's depth for it (carp__kind_stack) fits the coroutine area, else
// DRAM mode (CARP_CORO_STACK when there is no depth). Also gives the bytes
// to allocate for its stack or save area.
carp_coro carp__coro_plan(int kind);

int carp__order_stages(carp_graph *g, int *order);   // downstream first; 0 on a cycle
int carp__check(carp_graph *g);
// A stage's name and its host step (a stage the run added has its own).
static inline const char *carp__stage_name(const carp_stage *s) { return s->iname ? s->iname : carp__host_kinds[s->kind].name; }
static inline carp_status (*carp__stage_step(const carp_stage *s))(void *, carp_io *) {
    return s->ifn ? s->ifn : (carp_status (*)(void *, carp_io *))carp__host_kinds[s->kind].fn;
}
void carp__fail(carp_graph *g, const char *msg);     // reports a build error

// The host stage's calls (Host: the host stage, below): the host
// definitions of the stage API hand the host's io to these.
struct carp__sess;
int carp__h_try_pop(struct carp__sess *S, int i, int *out, int max);
int carp__h_pop(struct carp__sess *S, int i, int *out, int max);
int carp__h_pop_any(struct carp__sess *S, int *in, int *out, int max);
void carp__h_emit(struct carp__sess *S, int o, const int *v, int n);
int carp__h_room(struct carp__sess *S, int o);
void carp__h_close(struct carp__sess *S, int o);
carp_io *carp__start_host(carp_graph *g, int bulk);   // carp_start on carp_run_host

// Supplied by each platform.
void carp__puts(const char *s);
void carp__abort(void) __attribute__((noreturn));

// Buffers (carp_alloc): device address ranges, with a host copy for
// carp_run_host. carp_host_ptr finds a device address's host copy.
void *carp__host_ptr(carp_dptr d);
carp_run_stats carp__run_host(carp_graph *g, int bulk);  // carp_run_host, optionally in bulk mode
carp_run_stats carp__run_cpu(carp_graph *g, carp_run_opts opts);   // x86: the CPU runtime
extern int carp__ran_on_host;                        // the last run was carp_run_host

/* ================================================================
 * Host: building, checking and ordering a graph (milestone2.md, 4.2)
 * ================================================================ */
// carp's graph objects on the host: building, checking and ordering a
// graph (docs/planning/milestone2.md, 4.2). Portable: every host platform
// uses it and supplies carp__puts and carp__abort.
#include <stdlib.h>
#include <string.h>

void carp__fail(carp_graph *g, const char *msg) {
    carp__puts("carp: error: "); carp__puts(msg); carp__puts("\n");
    if (g) g->error = 1;
}

carp_graph *carp_graph_new(void) {
    carp_graph *g = calloc(1, sizeof *g);
    return g;
}

// cap is rounded up to a power of two: the queues index slots with cap - 1
// as a mask (the queues, above).
carp_queue *carp_queue_new(carp_graph *g, int cap) {
    if (g->n_queues == CARP_MAX_QUEUES) { carp__fail(g, "too many queues"); return NULL; }
    if (cap < 1 || cap > (1 << 24)) { carp__fail(g, "carp_queue_new: capacity out of range"); return NULL; }
    int p2 = 1;
    while (p2 < cap) p2 <<= 1;
    cap = p2;
    carp_queue *q = &g->queues[g->n_queues];
    *q = (carp_queue){ .g = g, .idx = g->n_queues++, .cap = cap };
    return q;
}

carp_stage *carp_stage_new_(carp_graph *g, carp_any_fn fn, const void *state, uint32_t bytes) {
    if (g->n_stages == CARP_MAX_STAGES) { carp__fail(g, "too many stages"); return NULL; }
    int kind = -1;
    for (int k = 0; k < carp__n_kinds; k++)
        if (carp__host_kinds[k].fn == fn) kind = k;
    if (kind < 0) { carp__fail(g, "carp_stage_new: not a __stage__ function"); return NULL; }
    // 0xffffffff: the stage's State is void *, so its size is unknown
    if (carp__host_kinds[kind].state_bytes != 0xffffffffu && bytes != carp__host_kinds[kind].state_bytes) {
        carp__puts("carp: stage "); carp__puts(carp__host_kinds[kind].name);
        carp__fail(g, ": State size differs from the stage function's");
    }
    carp_stage *s = &g->stages[g->n_stages];
    *s = (carp_stage){ .g = g, .idx = g->n_stages++, .kind = kind, .state_bytes = bytes,
                       .coro = (int)carp__host_kinds[kind].coro };
    uint32_t words = (bytes + 3) / 4;
    s->init = calloc(words ? words : 1, 4);
    if (state && bytes) memcpy(s->init, state, bytes);
    return s;
}

// carpcc's table of blocking stages' tile stacks (stage depth plus a
// margin), by kind; absent when the program wasn't built by carpcc.
extern const uint32_t carp__kind_stack[] __attribute__((weak));
carp_coro carp__coro_plan(int kind) {
    uint32_t need = carp__kind_stack ? carp__kind_stack[kind] : 0;
    if (!need) need = CARP_CORO_STACK;
    need = (need + 15u) & ~15u;
    if (need <= CARP_CORO_DMEM) return (carp_coro){ .mode = CARP_CORO_DMEM_MODE, .bytes = need };
    return (carp_coro){ .mode = CARP_CORO_DRAM_MODE, .bytes = need };
}

void carp_input(carp_stage *s, carp_queue *q) {
    if (s->n_in == CARP_STAGE_IO) { carp__fail(s->g, "too many inputs"); return; }
    s->in[s->n_in++] = q;
    q->consumers++;
}

void carp_output(carp_stage *s, carp_queue *q, int bound) {
    if (s->n_out == CARP_STAGE_IO) { carp__fail(s->g, "too many outputs"); return; }
    s->out[s->n_out] = q;
    s->bound[s->n_out++] = bound;
    q->producers++;
}

void carp_batch(carp_stage *s, int n) { s->batch = n; }

// The host stage (milestone7.md 4.1): outside stages[], so no runtime
// schedules it and the cycle check never sees it.
carp_stage *carp_host_stage(carp_graph *g) {
    if (!g->has_host) {
        g->host = (carp_stage){ .g = g, .idx = -1, .kind = -1, .iname = "host" };
        g->has_host = 1;
    }
    return &g->host;
}

void carp_place(carp_stage *s, int cell) {
    if (cell < 0 || cell >= carp_cells()) { carp__fail(s->g, "carp_place: no such cell"); return; }
    s->cell = cell;
}

// Downstream first: reverse topological order. Returns 0 on a cycle.
int carp__order_stages(carp_graph *g, int *order) {
    int indeg[CARP_MAX_STAGES] = {0}, n = 0, topo[CARP_MAX_STAGES];
    for (int t = 0; t < g->n_stages; t++)
        for (int i = 0; i < g->stages[t].n_in; i++)
            for (int s = 0; s < g->n_stages; s++)
                for (int o = 0; o < g->stages[s].n_out; o++)
                    if (g->stages[s].out[o] == g->stages[t].in[i]) indeg[t]++;
    int done[CARP_MAX_STAGES] = {0};
    for (int round = 0; round < g->n_stages; round++) {
        int pick = -1;
        for (int s = 0; s < g->n_stages && pick < 0; s++)
            if (!done[s] && indeg[s] == 0) pick = s;
        if (pick < 0) return 0;
        done[pick] = 1;
        topo[n++] = pick;
        carp_stage *p = &g->stages[pick];
        for (int o = 0; o < p->n_out; o++)
            for (int t = 0; t < g->n_stages; t++)
                for (int i = 0; i < g->stages[t].n_in; i++)
                    if (g->stages[t].in[i] == p->out[o]) indeg[t]--;
    }
    for (int i = 0; i < n; i++) order[i] = topo[n - 1 - i];
    return 1;
}

int carp__check(carp_graph *g) {
    if (g->error) return 0;
    if (g->has_host) {
        carp_stage *h = &g->host;
        for (int o = 0; o < h->n_out; o++)
            if (h->bound[o] < 1 || h->bound[o] > h->out[o]->cap || h->bound[o] > CARP_OUT_BUF_WORDS) {
                carp__fail(g, "the host stage: an output's bound is below 1 or above its queue's capacity or 128");
                return 0;
            }
    }
    for (int s = 0; s < g->n_stages; s++) {
        carp_stage *st = &g->stages[s];
        int sum = 0;
        for (int o = 0; o < st->n_out; o++) {
            if (st->bound[o] < 1 || st->bound[o] > st->out[o]->cap) {
                carp__puts("carp: stage "); carp__puts(carp__stage_name(st));
                carp__fail(g, ": an output's bound is below 1 or above its queue's capacity (R4 reserve rule)");
                return 0;
            }
            sum += st->bound[o];
        }
        if (sum > CARP_OUT_BUF_WORDS) {
            carp__puts("carp: stage "); carp__puts(carp__stage_name(st));
            carp__fail(g, ": the bounds of its outputs add up to more than the worker's output buffer");
            return 0;
        }
    }
    for (int q = 0; q < g->n_queues; q++)
        if (g->queues[q].producers == 0 || g->queues[q].consumers == 0) {
            carp__fail(g, "a queue has no producer or no consumer");
            return 0;
        }
    return 1;
}

/* ================================================================
 * Host: carp_run_host, one thread (milestone2.md, P4)
 * ================================================================ */
// carp_run_host: a graph on BlackParrot alone (docs/planning/milestone2.md,
// P4). The stage bodies are the ones the host pass compiled from the same
// source. The scheduler follows the tiles' rules (milestone1.md 4.1, R4):
// it scans downstream first, runs a stage only when it has work and room for
// `bound` items on every output, and never waits inside a step. With one
// "worker" there are no claims or fences; queues are rings in BlackParrot's
// memory. A step that returns CARP_BLOCKED made no progress (it popped and
// emitted nothing), so the scan goes on to the next stage.
#include <stdlib.h>
#include <string.h>

struct carp_hq {
    int32_t *slot;
    int cap, head, count;
    int open;            // producers still running
    uint32_t hwm;
};

uint32_t carp__hq_hwm(struct carp_hq *hq) { return hq ? hq->hwm : 0; }

int carp_try_pop(carp_io *io, int i, int *out, int max) {
    int n;
    if (io->host) return carp__h_try_pop(io->host, i, out, max);
    if (io->h->pop) {
        n = io->h->pop(io->h, i, out, max);
    } else {
        struct carp_hq *q = io->h->s->in[i]->hq;
        n = q->count < max ? q->count : max;
        for (int k = 0; k < n; k++) out[k] = q->slot[(q->head + k) % q->cap];
        q->head = (q->head + n) % q->cap;
        q->count -= n;
    }
    io->popped += n;
    return n;
}

// 0: input i is open; 1: closed, items left; 2: closed and empty.
static int in_avail(carp_io *io, int i) {
    if (io->h->avail) return io->h->avail(io->h, i);
    struct carp_hq *q = io->h->s->in[i]->hq;
    return q->open ? 0 : q->count ? 1 : 2;
}

// A blocking stage waits: back to the runner, which ends the step.
static void wait_for(carp_io *io, int why) {
    io->wait = why;
    carp__co_suspend();
}

int carp_pop(carp_io *io, int i, int *out, int max) {
    if (io->host) return carp__h_pop(io->host, i, out, max);
    int n = carp_try_pop(io, i, out, max);
    if (n || !io->coro) return n;
    for (;;) {
        int a = in_avail(io, i);
        if (a) {                                // closed: what is left (the tiles' closed_pop)
            for (;;) {
                n = carp_try_pop(io, i, out, max);
                if (n || in_avail(io, i) == 2) return n;
            }
        }
        wait_for(io, 2 + i);
        n = carp_try_pop(io, i, out, max);
        if (n) return n;
    }
}

int carp_pop_n(carp_io *io, int i, int *out, int n) {
    int got = 0;
    while (got < n) {
        int k = carp_pop(io, i, out + got, n - got);
        if (!k) break;
        got += k;
    }
    return got;
}

int carp_pop_any(carp_io *io, int *in, int *out, int max) {
    if (io->host) return carp__h_pop_any(io->host, in, out, max);
    for (;;) {
        int open = 0, left = 0;
        for (int i = 0; i < io->h->s->n_in; i++) {
            int a = in_avail(io, i);           // open before ready
            int n = carp_try_pop(io, i, out, max);
            if (n) { *in = i; return n; }
            if (!a) open = 1;
            else if (in_avail(io, i) == 1) left = 1;
        }
        if (open) {
            if (!io->coro) return 0;
            wait_for(io, 0);
        } else if (!left) {
            return 0;
        }
    }
}

static void emit1(carp_io *io, int o, int v) {
    if (io->h->buf[o]) { io->h->buf[o][io->h->count[o]++] = v; return; }
    struct carp_hq *q = io->h->s->out[o]->hq;
    q->slot[(q->head + q->count) % q->cap] = v;
    q->count++;
    if ((uint32_t)q->count > q->hwm) q->hwm = q->count;
    io->h->count[o]++;
}

// carp_run_host's refill: the emits are in the ring already; more room if
// the ring has another bound free.
static int ring_refill(struct carp_hio *h, int o) {
    struct carp_hq *q = h->s->out[o]->hq;
    h->count[o] = 0;
    if (q->cap - q->count >= h->s->bound[o]) return 1;
    h->held &= ~(1 << o);
    return 0;
}

// Room for n more on output o. A blocking stage commits and takes more room
// at once (refill), and waits for the next step's only when the queue is full.
static void need_room(carp_io *io, int o, int n) {
    carp_stage *s = io->h->s;
    if (s->closed >> o & 1) { carp__puts("carp: an emit on an output closed with carp_close\n"); carp__abort(); }
    if (s->bound[o] - io->h->count[o] >= n) return;
    if (!io->coro || n > s->bound[o]) {
        carp__puts(io->coro ? "carp: a record is bigger than its output's bound\n"
                            : "carp_run_host: a step emitted more than its bound on an output\n");
        carp__abort();
    }
    io->emitted += io->h->count[o];
    if ((io->h->refill ? io->h->refill : ring_refill)(io->h, o)) return;
    wait_for(io, 1);
}

void carp_emit(carp_io *io, int o, int v) {
    if (io->host) { carp__h_emit(io->host, o, &v, 1); return; }
    need_room(io, o, 1);
    emit1(io, o, v);
}

void carp_emit_n(carp_io *io, int o, const int *v, int n) {
    if (io->host) { carp__h_emit(io->host, o, v, n); return; }
    need_room(io, o, n);
    for (int k = 0; k < n; k++) emit1(io, o, v[k]);
}

int carp_room(const carp_io *io, int o) {
    if (io->host) return carp__h_room(io->host, o);
    if (io->h->s->closed >> o & 1) return 0;
    return io->h->s->bound[o] - io->h->count[o];
}

// carp_close (milestone7.md 4.5). carp_run_host's emits are in the queue
// already; the CPU runtime commits them first (its close hook).
void carp_close(carp_io *io, int o) {
    if (io->host) { carp__h_close(io->host, o); return; }
    carp_stage *s = io->h->s;
    if (s->closed >> o & 1) return;
    if (io->h->close) io->h->close(io->h, o);
    else { io->h->held &= ~(1 << o); s->out[o]->hq->open--; }
    s->closed |= 1 << o;
}

// The running blocking stage's State and carp_io, per thread (the CPU
// runtime). Read through a call: a stage that waited may go on on another
// thread.
#if defined(__x86_64__) || defined(__aarch64__)
static _Thread_local void *cur_state;
static _Thread_local carp_io *cur_io;
__attribute__((noinline)) void *carp_state(void) { return cur_state; }
__attribute__((noinline)) carp_io *carp_stage_io(void) { return cur_io; }
#else
static void *cur_state;
static carp_io *cur_io;
void *carp_state(void) { return cur_state; }
carp_io *carp_stage_io(void) { return cur_io; }
#endif

static void coro_entry(void *p) {
    carp_stage *s = p;
    ((void (*)(void *, carp_io *))carp__host_kinds[s->kind].fn)(s->host_state, &s->co_io);
}

carp_status carp__coro_resume(carp_stage *s) {
    s->co_io.wait = 0;
    void *prev = cur_state;
    carp_io *prev_io = cur_io;
    cur_state = s->host_state;
    cur_io = &s->co_io;
    if (!s->co) s->co = carp__co_new(coro_entry, s);
    int suspended = carp__co_resume(s->co);
    cur_state = prev;
    cur_io = prev_io;
    if (!suspended) {
        carp__co_free(s->co);
        s->co = NULL;
        return CARP_DONE;
    }
    s->co_io.pending = s->co_io.wait;
    int progress = s->co_io.popped | s->co_io.emitted;
    for (int o = 0; o < s->n_out; o++) progress |= s->co_hio.count[o];
    return progress ? CARP_CONTINUE : CARP_BLOCKED;
}

void carp__coro_reset(carp_stage *s) {
    if (s->co) carp__co_free(s->co);
    s->co = NULL;
}

// A run of carp_run_host, split so the host stage's waits can run it a scan
// at a time (milestone7.md 4.6). bulk: a stage with inputs runs only once
// they are all closed (the tiles' bulk mode, one stage at a time as on a GPU).
struct carp__rh {
    carp_graph *g;
    int bulk, remaining;
    int order[CARP_MAX_STAGES], done[CARP_MAX_STAGES], pending[CARP_MAX_STAGES];
    const volatile int32_t *watch[CARP_MAX_STAGES];   // pending CARP__WAIT_WORD: the word
    int32_t seen[CARP_MAX_STAGES];
    uint64_t c0;
    carp_run_stats st;
};

// 0 if the graph doesn't check.
int carp__rh_start(struct carp__rh *rh, carp_graph *g, int bulk) {
    memset(rh, 0, sizeof *rh);
    rh->g = g;
    rh->bulk = bulk;
    if (!carp__check(g) || !carp__order_stages(g, rh->order)) {
        if (!g->error) carp__fail(g, "the graph has a cycle (R4: no progress guarantee)");
        rh->st.error = (uint32_t)-1;
        return 0;
    }
    g->ran_on_host = 1;
    g->ran_cpu = 0;
    carp__ran_on_host = 1;
    for (int q = 0; q < g->n_queues; q++) {
        carp_queue *cq = &g->queues[q];
        if (!cq->hq) cq->hq = calloc(1, sizeof *cq->hq);
        free(cq->hq->slot);
        *cq->hq = (struct carp_hq){ .slot = calloc(cq->cap, 4), .cap = cq->cap, .open = cq->producers };
    }
    for (int i = 0; i < g->n_stages; i++) {
        carp_stage *s = &g->stages[i];
        uint32_t words = (s->state_bytes + 3) / 4;
        free(s->host_state);
        s->host_state = calloc(words ? words : 1, 4);
        memcpy(s->host_state, s->init, s->state_bytes);
        s->closed = 0;
        carp__coro_reset(s);
    }
    rh->remaining = g->n_stages;
    rh->c0 = carp_cycles();
    return 1;
}

// Runs the first stage, downstream first, that can make progress. 1 if one did.
int carp__rh_scan(struct carp__rh *rh) {
    carp_graph *g = rh->g;
    for (int i = 0; i < g->n_stages; i++) {
        int si = rh->order[i];
        carp_stage *s = &g->stages[si];
        if (rh->done[si]) continue;
        int closed = 1, ready = 0;
        for (int k = 0; k < s->n_in; k++) {
            if (s->in[k]->hq->open) closed = 0;
            if (s->in[k]->hq->count) ready = 1;
        }
        int final = closed && !ready;
        const int p = rh->pending[si];       // a blocking stage: 2 + i waits on input i
        if (p == CARP__WAIT_WORD) {
            if (*rh->watch[si] == rh->seen[si]) continue;
        } else if (p >= 2 && !rh->bulk) {
            struct carp_hq *w = s->in[p - 2]->hq;
            if (w->open && !w->count) continue;
        } else {
            if (s->n_in && !ready && !closed && p != 1) continue;
            if (rh->bulk && s->n_in && !closed && p != 1) continue;
        }
        int room = 1;
        for (int o = 0; o < s->n_out; o++)
            if (!(s->closed >> o & 1) && s->out[o]->hq->cap - s->out[o]->hq->count < s->bound[o]) room = 0;
        if (!room) continue;
        carp_status r;
        carp_io *io;
        carp_io sio;
        struct carp_hio h;
        if (s->coro) {
            s->co_hio = (struct carp_hio){ .s = s, .held = (1 << s->n_out) - 1 };
            s->co_io = (carp_io){ .final = s->n_in ? final : 0, .h = &s->co_hio, .coro = 1 };
            r = carp__coro_resume(s);
            io = &s->co_io;
        } else {
            h = (struct carp_hio){ .s = s };
            sio = (carp_io){ .final = s->n_in ? final : 0, .pending = 0, .h = &h };
            r = carp__stage_step(s)(s->host_state, &sio);
            io = &sio;
        }
        const int next = io->pending;
        if (r != CARP_DONE && (s->coro || next == CARP__WAIT_WORD || p == CARP__WAIT_WORD)) {
            rh->pending[si] = next;
            if (next == CARP__WAIT_WORD) { rh->watch[si] = io->watch; rh->seen[si] = io->seen; }
        }
        if (r == CARP_BLOCKED) continue;     // no progress: try the next stage
        rh->pending[si] = next;
        rh->st.steps++;
        if (r == CARP_DONE) {
            rh->done[si] = 1;
            rh->remaining--;
            for (int o = 0; o < s->n_out; o++)
                if (!(s->closed >> o & 1)) s->out[o]->hq->open--;
        }
        return 1;
    }
    return 0;
}

carp_run_stats carp__rh_finish(struct carp__rh *rh) {
    rh->st.cycles = carp_cycles() - rh->c0;
    return rh->st;
}

carp_run_stats carp__run_host(carp_graph *g, int bulk) {
    if (g->has_host) return carp_wait(carp__start_host(g, bulk));
    struct carp__rh *rh = malloc(sizeof *rh);
    carp_run_stats st;
    if (carp__rh_start(rh, g, bulk)) {
        while (rh->remaining)
            if (!carp__rh_scan(rh)) {
                carp__puts("carp_run_host: no stage can run (deadlock)\n");
                rh->st.error = (uint32_t)-2;
                break;
            }
        st = carp__rh_finish(rh);
    } else {
        st = rh->st;
    }
    free(rh);
    return st;
}

carp_run_stats carp_run_host(carp_graph *g) { return carp__run_host(g, 0); }

/* ================================================================
 * Host: the host stage (milestone7.md)
 * ================================================================ */
// The host's end of its queues (milestone7.md 4.2-4.3), for every host
// platform. Each queue the host feeds or reads has a ring, the bridges'
// format (Tiles: bridges and host queues): a recv stage carries a ring the
// host writes into its queue, a send stage carries a queue into a ring the
// host reads. The platform's run supplies those stages, the ring's memory
// operations, and advance, which lets the run go on.
//
// The host builds one commit (a frame) per output and sends it at its next
// wait, poll, pop or close, or when it fills. Every host wait, poll and pop
// first drains every ring the host reads into a buffer that grows, so the
// graph never waits on the host for long (R17, forward progress).

#define CARP__RT 0u        // ring words (as the tiles' R_TAIL, R_HEAD, R_DATA)
#define CARP__RH 4u
#define CARP__RD 8u

static inline uint32_t hr_adv(uint32_t p, uint32_t n, uint32_t size) { p += n; return p >= 2u * size ? p - 2u * size : p; }
static inline uint32_t hr_used(uint32_t t, uint32_t h, uint32_t size) { return t >= h ? t - h : t + 2u * size - h; }
static inline uint32_t hr_slot(uint32_t p, uint32_t size) { return p >= size ? p - size : p; }

typedef struct {
    uintptr_t ring;        // the ring, as the platform's ops address it
    uint32_t size;         // data words
    uint32_t pos;          // fed: the tail written; read: the head consumed (modulo 2 size)
    uint32_t other;        // fed: the head last read
    int bound;             // fed: the most one commit holds
    int closed;            // fed: the host closed it; read: closed, and all of it drained
    int32_t *frame;        // fed: [0] the length, then the commit being built
    int nframe;
    int32_t *buf;          // read: drained, not popped yet: [bhead, btail)
    size_t bhead, btail, bcap;
    uint32_t *tmp;         // read: size words, for one drain
} carp__ring;

typedef struct {
    uint32_t (*load)(void *rt, uintptr_t a);
    void (*store)(void *rt, uintptr_t a, uint32_t v);
    void (*write)(void *rt, uintptr_t a, const uint32_t *src, uint32_t n);
    void (*read)(void *rt, uintptr_t a, uint32_t *dst, uint32_t n);
    void (*fence)(void *rt);
} carp__ring_ops;

struct carp__sess {
    carp_graph *g;
    carp_io io;                      // the host's: io.host is this run
    const carp__ring_ops *ops;
    // Lets the run go on (waiting: the host can do nothing until it does);
    // 1 once the run has ended.
    int (*advance)(struct carp__sess *S, int waiting);
    carp_run_stats (*finish)(struct carp__sess *S);   // after the end: frees the run
    void *rt;                        // the platform's run
    int n_out, n_in;
    int ended, waited;               // the run has ended; carp_wait has returned
    volatile uint64_t moved;         // ring words the host moved (the CPU runtime's watchdog)
    carp__ring out[CARP_STAGE_IO];   // the queues the host feeds (its outputs)
    carp__ring in[CARP_STAGE_IO];    // the queues the host reads (its inputs)
    carp_run_stats st;
};

static struct carp__sess *carp__active;   // the run carp_start started, until carp_wait

static void __attribute__((noreturn)) sess_fail(const char *msg) {
    carp__puts("carp: "); carp__puts(msg); carp__puts("\n");
    carp__abort();
}

// A run's host end, for g's host stage; the platform fills in the rings.
struct carp__sess *carp__sess_new(carp_graph *g) {
    if (carp__active && !carp__active->waited) sess_fail("carp_start: the last run hasn't ended (carp_wait)");
    if (g->sess) {                   // the last run's buffers
        struct carp__sess *o = g->sess;
        for (int k = 0; k < o->n_out; k++) free(o->out[k].frame);
        for (int k = 0; k < o->n_in; k++) { free(o->in[k].buf); free(o->in[k].tmp); }
        free(o);
    }
    struct carp__sess *S = calloc(1, sizeof *S);
    S->g = g;
    S->io.host = S;
    carp_stage *h = &g->host;
    S->n_out = g->has_host ? h->n_out : 0;
    S->n_in = g->has_host ? h->n_in : 0;
    for (int o = 0; o < S->n_out; o++) {
        S->out[o].bound = h->bound[o];
        S->out[o].frame = malloc(4u * (uint32_t)(h->bound[o] + 1));
    }
    g->sess = S;
    carp__active = S;
    return S;
}

// Sends the commit being built on R if its ring has room; 1 if none is left.
static int hr_flush(struct carp__sess *S, carp__ring *R) {
    if (!R->nframe) return 1;
    const uint32_t need = (uint32_t)R->nframe + 1u, size = R->size;
    uint32_t room = size - hr_used(R->pos, R->other, size);
    if (room < need) {
        R->other = S->ops->load(S->rt, R->ring + 4u * CARP__RH);
        room = size - hr_used(R->pos, R->other, size);
        if (room < need) return 0;
    }
    R->frame[0] = R->nframe;
    const uint32_t slot = hr_slot(R->pos, size), first = need < size - slot ? need : size - slot;
    S->ops->write(S->rt, R->ring + 4u * (CARP__RD + slot), (const uint32_t *)R->frame, first);
    if (need > first) S->ops->write(S->rt, R->ring + 4u * CARP__RD, (const uint32_t *)R->frame + first, need - first);
    S->ops->fence(S->rt);            // the frame before the tail
    R->pos = hr_adv(R->pos, need, size);
    S->ops->store(S->rt, R->ring + 4u * CARP__RT, 2u * R->pos);
    S->moved += need;
    R->nframe = 0;
    return 1;
}

// Room in R's buffer for n more items.
static void hr_reserve(carp__ring *R, size_t n) {
    if (R->bhead == R->btail) R->bhead = R->btail = 0;
    if (R->btail + n <= R->bcap) return;
    if (R->bhead) {
        memmove(R->buf, R->buf + R->bhead, 4u * (R->btail - R->bhead));
        R->btail -= R->bhead;
        R->bhead = 0;
        if (R->btail + n <= R->bcap) return;
    }
    size_t cap = R->bcap ? R->bcap : 256;
    while (cap < R->btail + n) cap *= 2;
    R->buf = realloc(R->buf, 4u * cap);
    R->bcap = cap;
#ifdef CARP_PLATFORM_BP
    // BlackParrot's malloc grows toward the carp heap (HEAP_BASE, 0x84000000)
    if (!R->buf || (uintptr_t)(R->buf + cap) > 0x84000000u) sess_fail("a host input's buffer ran into the carp heap");
#endif
}

// Takes what R's ring holds into R's buffer.
static void hr_drain(struct carp__sess *S, carp__ring *R) {
    if (R->closed) return;
    const uint32_t w = S->ops->load(S->rt, R->ring + 4u * CARP__RT), t = w >> 1, size = R->size;
    if (t != R->pos) {
        const uint32_t n = hr_used(t, R->pos, size), slot = hr_slot(R->pos, size);
        const uint32_t first = n < size - slot ? n : size - slot;
        S->ops->read(S->rt, R->ring + 4u * (CARP__RD + slot), R->tmp, first);
        if (n > first) S->ops->read(S->rt, R->ring + 4u * CARP__RD, R->tmp + first, n - first);
        hr_reserve(R, n);
        for (uint32_t k = 0; k < n;) {
            const uint32_t len = R->tmp[k];
            if (len > n - k - 1u) sess_fail("a ring the host reads holds a broken frame");
            memcpy(R->buf + R->btail, R->tmp + k + 1, 4u * len);
            R->btail += len;
            k += 1u + len;
        }
        R->pos = t;
        S->ops->fence(S->rt);        // read it all before giving the room back
        S->ops->store(S->rt, R->ring + 4u * CARP__RH, t);
        S->moved += n;
    }
    if (w & 1u) R->closed = 1;       // t was the last tail, and it is all taken
}

// Sends what the host has built, and takes what its rings hold. Outside a
// wait, an input is drained only once its buffer is empty, so buffers stay
// near a ring's size when the graph outruns the host (bringup.md B31). In a
// wait (wait = 1), every input is drained: the graph may be waiting on one
// the host isn't reading.
static void sess_service(struct carp__sess *S, int wait) {
    if (S->waited) return;           // the rings are gone
    for (int o = 0; o < S->n_out; o++) hr_flush(S, &S->out[o]);
    for (int i = 0; i < S->n_in; i++)
        if (wait || S->in[i].bhead == S->in[i].btail) hr_drain(S, &S->in[i]);
}

static void sess_advance(struct carp__sess *S, int waiting) {
    if (S->ended) return;
    if (S->advance(S, waiting)) {
        S->ended = 1;
        sess_service(S, 1);          // what the send stages left before they ended
    }
}

static void hr_flush_wait(struct carp__sess *S, carp__ring *R) {
    while (!hr_flush(S, R)) {
        for (int i = 0; i < S->n_in; i++) hr_drain(S, &S->in[i]);
        if (S->ended) sess_fail("the run ended while the host was still sending");
        sess_advance(S, 1);
    }
}

int carp__h_try_pop(struct carp__sess *S, int i, int *out, int max) {
    if (i < 0 || i >= S->n_in) sess_fail("carp_pop: the host stage has no such input");
    sess_service(S, 0);
    carp__ring *R = &S->in[i];
    size_t have = R->btail - R->bhead;
    int n = max < 0 ? 0 : (size_t)max < have ? max : (int)have;
    memcpy(out, R->buf + R->bhead, 4u * (uint32_t)n);
    R->bhead += (size_t)n;
    return n;
}

int carp__h_pop(struct carp__sess *S, int i, int *out, int max) {
    for (;;) {
        int n = carp__h_try_pop(S, i, out, max);
        if (n || S->in[i].closed || S->ended) return n;
        sess_service(S, 1);
        sess_advance(S, 1);
    }
}

int carp__h_pop_any(struct carp__sess *S, int *in, int *out, int max) {
    for (;;) {
        int open = 0;
        for (int i = 0; i < S->n_in; i++) {
            int n = carp__h_try_pop(S, i, out, max);
            if (n) { *in = i; return n; }
            if (!S->in[i].closed) open = 1;
        }
        if (!open || S->ended) return 0;
        sess_service(S, 1);
        sess_advance(S, 1);
    }
}

void carp__h_emit(struct carp__sess *S, int o, const int *v, int n) {
    if (o < 0 || o >= S->n_out) sess_fail("carp_emit: the host stage has no such output");
    carp__ring *R = &S->out[o];
    if (R->closed) sess_fail("carp_emit: the host's output is closed");
    if (n > R->bound) sess_fail("carp_emit_n: a record bigger than the host output's bound");
    if (R->nframe + n > R->bound) hr_flush_wait(S, R);
    memcpy(R->frame + 1 + R->nframe, v, 4u * (uint32_t)n);
    R->nframe += n;
}

int carp__h_room(struct carp__sess *S, int o) {
    if (o < 0 || o >= S->n_out) sess_fail("carp_room: the host stage has no such output");
    return S->out[o].closed ? 0 : S->out[o].bound - S->out[o].nframe;
}

void carp__h_close(struct carp__sess *S, int o) {
    if (o < 0 || o >= S->n_out) sess_fail("carp_close: the host stage has no such output");
    carp__ring *R = &S->out[o];
    if (R->closed) return;
    if (!S->waited) {
        hr_flush_wait(S, R);
        S->ops->fence(S->rt);
        S->ops->store(S->rt, R->ring + 4u * CARP__RT, 2u * R->pos + 1u);
    }
    R->closed = 1;
}

int carp_poll(carp_io *io) {
    struct carp__sess *S = io->host;
    if (!S) sess_fail("carp_poll: not the host's carp_io (carp_start)");
    sess_service(S, 0);
    sess_advance(S, 0);
    return S->ended;
}

carp_run_stats carp_wait(carp_io *io) {
    struct carp__sess *S = io->host;
    if (!S) sess_fail("carp_wait: not the host's carp_io (carp_start)");
    if (S->waited) return S->st;
    for (int o = 0; o < S->n_out; o++) carp__h_close(S, o);
    while (!S->ended) {
        sess_service(S, 1);
        sess_advance(S, 1);
    }
    S->st = S->finish(S);
    S->waited = 1;
    return S->st;
}

/* ------------------------------------------------------------ rings in host memory */

// carp_run_host and the CPU runtime: rings in host memory, carried by host
// send and recv steps that mirror the tiles' (Tiles: bridges and host
// queues). The fences are the CPU runtime's atomics; none on BlackParrot.
typedef struct { volatile int32_t *ring; uint32_t size, pos, other; } carp__hstate;

// A host output's recv takes whole frames, so its bound must hold the host's
// largest commit; more lets one step move several (up to 64 words).
static int carp__recv_bound(const carp_stage *h, int j) {
    const int cap = h->out[j]->cap, b = h->bound[j];
    const int more = cap < 64 ? cap : 64;
    return b > more ? b : more;
}

static inline uint32_t hm_load(const volatile int32_t *p) { uint32_t v = (uint32_t)*p; carp_mem_fence(); return v; }
static inline void hm_store(volatile int32_t *p, uint32_t v) { carp_mem_fence(); *p = (int32_t)v; }

static uint32_t hm_op_load(void *rt, uintptr_t a) { (void)rt; return hm_load((volatile int32_t *)a); }
static void hm_op_store(void *rt, uintptr_t a, uint32_t v) { (void)rt; hm_store((volatile int32_t *)a, v); }
static void hm_op_write(void *rt, uintptr_t a, const uint32_t *src, uint32_t n) {
    (void)rt;
    for (uint32_t k = 0; k < n; k++) ((volatile int32_t *)a)[k] = (int32_t)src[k];
}
static void hm_op_read(void *rt, uintptr_t a, uint32_t *dst, uint32_t n) {
    (void)rt;
    for (uint32_t k = 0; k < n; k++) dst[k] = (uint32_t)((volatile int32_t *)a)[k];
}
static void hm_op_fence(void *rt) { (void)rt; carp_mem_fence(); }
static const carp__ring_ops hm_ops = { hm_op_load, hm_op_store, hm_op_write, hm_op_read, hm_op_fence };

// The ring a host output feeds -> its queue (the tiles' carp__recv).
static carp_status carp__hrecv(void *p, carp_io *io) {
    carp__hstate *s = p;
    const uint32_t w = hm_load(&s->ring[CARP__RT]), t = w >> 1, size = s->size;
    uint32_t h = s->pos;
    if (t == h) {
        if (w & 1u) return CARP_DONE;
        io->pending = CARP__WAIT_WORD;
        io->watch = &s->ring[CARP__RT];
        io->seen = (int32_t)w;
        return CARP_BLOCKED;
    }
    while (h != t) {
        int n = s->ring[CARP__RD + hr_slot(h, size)];
        if (n > carp_room(io, 0)) break;
        uint32_t q = hr_adv(h, 1u, size);
        for (int j = 0; j < n; j++) {
            carp_emit(io, 0, s->ring[CARP__RD + hr_slot(q, size)]);
            q = hr_adv(q, 1u, size);
        }
        h = q;
    }
    if (h == s->pos) return CARP_BLOCKED;
    s->pos = h;
    hm_store(&s->ring[CARP__RH], h);
    return CARP_CONTINUE;
}

// A queue -> the ring a host input reads (the tiles' carp__send, split).
static carp_status carp__hsend(void *p, carp_io *io) {
    carp__hstate *s = p;
    const uint32_t size = s->size;
    uint32_t room = size - hr_used(s->pos, s->other, size);
    if (room < 2u) {
        s->other = hm_load(&s->ring[CARP__RH]);
        room = size - hr_used(s->pos, s->other, size);
        if (room < 2u) {
            io->pending = CARP__WAIT_WORD;
            io->watch = &s->ring[CARP__RH];
            io->seen = (int32_t)s->other;
            return CARP_BLOCKED;
        }
    }
    int buf[64];
    const int max = room - 1u < 64u ? (int)room - 1 : 64;
    const int n = carp_try_pop(io, 0, buf, max);
    if (!n) {
        if (!io->final) return CARP_BLOCKED;
        hm_store(&s->ring[CARP__RT], 2u * s->pos + 1u);
        return CARP_DONE;
    }
    uint32_t t = s->pos;
    s->ring[CARP__RD + hr_slot(t, size)] = n;
    t = hr_adv(t, 1u, size);
    for (int j = 0; j < n; j++) {
        s->ring[CARP__RD + hr_slot(t, size)] = buf[j];
        t = hr_adv(t, 1u, size);
    }
    s->pos = t;
    hm_store(&s->ring[CARP__RT], 2u * t);
    return CARP_CONTINUE;
}

// Adds the recv and send stages that carry g's host queues, with their rings
// in host memory, after the program's stages; S's rings are the same rings.
void carp__hm_setup(struct carp__sess *S) {
    carp_graph *g = S->g;
    carp_stage *h = &g->host;
    const uint32_t size = CARP_HOST_RING_WORDS;
    g->n_user = g->n_stages;
    if (g->n_stages + S->n_out + S->n_in > CARP_MAX_STAGES)
        sess_fail("carp_start: too many stages with the host queues' send and recv stages added");
    for (int o = 0; o < S->n_out; o++)
        if ((uint32_t)S->out[o].bound + 1u > size) sess_fail("carp_start: a host output's bound doesn't fit its ring (CARP_HOST_RING_WORDS)");
    for (int k = 0; k < S->n_out + S->n_in; k++) {
        const int fed = k < S->n_out, j = fed ? k : k - S->n_out;
        volatile int32_t *ring = calloc(CARP__RD + size, 4);
        carp__ring *R = fed ? &S->out[j] : &S->in[j];
        R->ring = (uintptr_t)ring;
        R->size = size;
        if (!fed) R->tmp = malloc(4u * size);
        carp__hstate *st = calloc(1, sizeof *st);
        *st = (carp__hstate){ ring, size, 0, 0 };
        carp_stage *s = &g->stages[g->n_stages];
        *s = (carp_stage){ .g = g, .idx = g->n_stages++, .kind = -1, .state_bytes = sizeof *st,
                           .init = (uint32_t *)st };
        if (fed) {
            s->ifn = carp__hrecv; s->iname = "recv (host)";
            s->n_out = 1; s->out[0] = h->out[j]; s->bound[0] = carp__recv_bound(h, j);
        } else {
            s->ifn = carp__hsend; s->iname = "send (host)";
            s->n_in = 1; s->in[0] = h->in[j];
        }
    }
    S->ops = &hm_ops;
}

// Takes the added stages and their rings away again (the run has ended).
void carp__hm_teardown(struct carp__sess *S) {
    carp_graph *g = S->g;
    for (int k = g->n_user; k < g->n_stages; k++) {
        carp_stage *s = &g->stages[k];
        free((void *)((carp__hstate *)s->init)->ring);
        free(s->init);
        free(s->host_state);
    }
    g->n_stages = g->n_user;
}

/* ------------------------------------------------------------ rings on the tiles */

// The board and cuda-lite: the tiles' send and recv steps (CARP_KIND_SEND,
// CARP_KIND_RECV) carry the host queues, with rings in device memory.
// ring_new lays out a ring of `words` data words for queue q (fed: the host
// feeds q) with its header zeroed, and returns its device address and the
// cell it is in.
void carp__dev_setup(struct carp__sess *S, uint32_t (*ring_new)(carp_queue *q, int fed, uint32_t words, int *cell)) {
    carp_graph *g = S->g;
    carp_stage *h = &g->host;
    const uint32_t size = CARP_HOST_RING_WORDS;
    g->n_user = g->n_stages;
    if (g->n_stages + S->n_out + S->n_in > CARP_MAX_STAGES)
        sess_fail("carp_start: too many stages with the host queues' send and recv stages added");
    for (int o = 0; o < S->n_out; o++)
        if ((uint32_t)S->out[o].bound + 1u > size) sess_fail("carp_start: a host output's bound doesn't fit its ring (CARP_HOST_RING_WORDS)");
    for (int k = 0; k < S->n_out + S->n_in; k++) {
        const int fed = k < S->n_out, j = fed ? k : k - S->n_out;
        carp_queue *q = fed ? h->out[j] : h->in[j];
        int cell = 0;
        const uint32_t ring = ring_new(q, fed, size, &cell);
        carp__ring *R = fed ? &S->out[j] : &S->in[j];
        R->ring = ring;
        R->size = size;
        if (!fed) R->tmp = malloc(4u * size);
        carp_stage *s = &g->stages[g->n_stages];
        *s = (carp_stage){ .g = g, .idx = g->n_stages++, .cell = cell };
        if (fed) {
            carp_recv_state *st = calloc(1, sizeof *st);
            *st = (carp_recv_state){ ring, size, 0, 0 };
            s->kind = CARP_KIND_RECV; s->iname = "recv (host)";
            s->init = (uint32_t *)st; s->state_bytes = sizeof *st;
            s->n_out = 1; s->out[0] = q; s->bound[0] = carp__recv_bound(h, j);
        } else {
            carp_send_state *st = calloc(1, sizeof *st);
            *st = (carp_send_state){ ring, size, 0, 0, 1 };
            s->kind = CARP_KIND_SEND; s->iname = "send (host)";
            s->init = (uint32_t *)st; s->state_bytes = sizeof *st;
            s->n_in = 1; s->in[0] = q;
        }
    }
}

void carp__dev_teardown(struct carp__sess *S) {
    carp_graph *g = S->g;
    for (int k = g->n_user; k < g->n_stages; k++) free(g->stages[k].init);
    g->n_stages = g->n_user;
}

/* ------------------------------------------------------------ carp_run_host */

static int rh_advance(struct carp__sess *S, int waiting) {
    struct carp__rh *rh = S->rt;
    if (!rh->remaining) return 1;
    const int ran = carp__rh_scan(rh);
    if (!rh->remaining) return 1;
    if (!ran && waiting) {           // the host waits on the graph, and the graph on nothing it has
        carp__puts("carp_run_host: no stage can run (deadlock)\n");
        rh->st.error = (uint32_t)-2;
        return 1;
    }
    return 0;
}

static carp_run_stats rh_finish(struct carp__sess *S) {
    carp_run_stats st = carp__rh_finish(S->rt);
    free(S->rt);
    carp__hm_teardown(S);
    return st;
}

carp_io *carp__start_host(carp_graph *g, int bulk) {
    struct carp__sess *S = carp__sess_new(g);
    if (!carp__check(g)) carp__abort();
    carp__hm_setup(S);
    struct carp__rh *rh = malloc(sizeof *rh);
    if (!carp__rh_start(rh, g, bulk)) carp__abort();
    S->rt = rh;
    S->advance = rh_advance;
    S->finish = rh_finish;
    return &S->io;
}

/* ================================================================
 * Host: coroutines for blocking stages (milestone6.md)
 * ================================================================ */
// A blocking stage run on a host (carp_run_host, the CPU runtime) is a
// coroutine on a host stack of its own. x86 uses ucontext; BlackParrot
// (RV64, lp64d) saves the callee-saved registers itself, as the tiles do.
#include <stdlib.h>
#include <string.h>

#if defined(__x86_64__)
#define HOST_STACK (1u << 20)
#else
#define HOST_STACK (32u << 10)      // BlackParrot: from a static pool (its malloc heap is small)
#define POOL_STACKS 16
static char pool[POOL_STACKS][HOST_STACK] __attribute__((aligned(16)));
#endif

#if defined(__x86_64__)
#include <ucontext.h>
typedef struct { ucontext_t co, caller; } deep_ctx;
#elif defined(__riscv) && __riscv_xlen == 64
// ra, sp, s0-s11 (14 x 8 bytes), then fs0-fs11 (12 x 8 bytes)
typedef struct { uint64_t co[26], caller[26]; } deep_ctx;
#else
#error "carp.h: blocking stages have no context switch for this host"
#endif

#ifdef POOL_STACKS
static char pool_used[POOL_STACKS];
static char *pool_get(void) {
    for (int i = 0; i < POOL_STACKS; i++)
        if (!pool_used[i]) { pool_used[i] = 1; return pool[i]; }
    return NULL;
}
static void pool_put(char *p) { pool_used[(p - pool[0]) / HOST_STACK] = 0; }
#endif

// Host coroutines: a blocking stage's life in a host run. carp__co_resume
// runs it until carp__co_suspend or its end; the next carp__co_resume goes
// on from there, on whichever thread calls it (the CPU runtime).
struct carp__co {
    deep_ctx ctx;
    char *stack;
    void (*fn)(void *);
    void *arg;                  // a blocking stage: its carp_stage
    int finished;
};

#if defined(__x86_64__)
static __thread struct carp__co *co_cur;
static __attribute__((noinline)) struct carp__co *co_current(void) { return co_cur; }

static void co_trampoline(void) {
    struct carp__co *c = co_current();
    c->fn(c->arg);
    c = co_current();           // it may have gone on on another thread
    c->finished = 1;
    swapcontext(&c->ctx.co, &c->ctx.caller);
}

struct carp__co *carp__co_new(void (*fn)(void *), void *arg) {
    struct carp__co *c = calloc(1, sizeof *c);
    if (c) c->stack = malloc(HOST_STACK);
    if (!c || !c->stack) { carp__puts("carp: no memory for a stage's stack\n"); carp__abort(); }
    c->fn = fn;
    c->arg = arg;
    getcontext(&c->ctx.co);
    c->ctx.co.uc_stack.ss_sp = c->stack;
    c->ctx.co.uc_stack.ss_size = HOST_STACK;
    c->ctx.co.uc_link = NULL;
    makecontext(&c->ctx.co, co_trampoline, 0);
    return c;
}

int carp__co_resume(struct carp__co *c) {
    struct carp__co *prev = co_cur;
    co_cur = c;
    swapcontext(&c->ctx.caller, &c->ctx.co);
    co_cur = prev;
    return !c->finished;
}

void carp__co_suspend(void) {
    struct carp__co *c = co_current();
    swapcontext(&c->ctx.co, &c->ctx.caller);
}

void carp__co_free(struct carp__co *c) {
    free(c->stack);
    free(c);
}

static void co_yield_why(int why) {
    ((carp_stage *)co_current()->arg)->co_io.wait = why;
    carp__co_suspend();
}
static void co_yield(void) { co_yield_why(1); }

void carp_yield_on(const volatile int32_t *word, int32_t seen) {
    if (!co_current()) { carp__puts("carp_yield_on: not in a blocking stage\n"); carp__abort(); }
    carp_io *io = &((carp_stage *)co_current()->arg)->co_io;
    io->watch = word; io->seen = seen;
    co_yield_why(CARP__WAIT_WORD);
}

void carp_yield(void) {
    if (!co_current()) { carp__puts("carp_yield: not in a blocking stage\n"); carp__abort(); }
    co_yield();                                 // run me again later
}

#else  // RV64

// carp__swap(save, load): saves the callee-saved state into save, loads it
// from load, and returns into load's ra (with a0 = the a1 it was given there
// is not needed: both sides return through their own calls).
void carp__swap(uint64_t *save, const uint64_t *load);
__asm__(".text\n.globl carp__swap\n.type carp__swap, @function\ncarp__swap:\n"
        "    sd ra, 0(a0)\n    sd sp, 8(a0)\n"
        "    sd s0, 16(a0)\n  sd s1, 24(a0)\n  sd s2, 32(a0)\n  sd s3, 40(a0)\n"
        "    sd s4, 48(a0)\n  sd s5, 56(a0)\n  sd s6, 64(a0)\n  sd s7, 72(a0)\n"
        "    sd s8, 80(a0)\n  sd s9, 88(a0)\n  sd s10, 96(a0)\n sd s11, 104(a0)\n"
        "    fsd fs0, 112(a0)\n fsd fs1, 120(a0)\n fsd fs2, 128(a0)\n fsd fs3, 136(a0)\n"
        "    fsd fs4, 144(a0)\n fsd fs5, 152(a0)\n fsd fs6, 160(a0)\n fsd fs7, 168(a0)\n"
        "    fsd fs8, 176(a0)\n fsd fs9, 184(a0)\n fsd fs10, 192(a0)\n fsd fs11, 200(a0)\n"
        "    ld ra, 0(a1)\n    ld sp, 8(a1)\n"
        "    ld s0, 16(a1)\n  ld s1, 24(a1)\n  ld s2, 32(a1)\n  ld s3, 40(a1)\n"
        "    ld s4, 48(a1)\n  ld s5, 56(a1)\n  ld s6, 64(a1)\n  ld s7, 72(a1)\n"
        "    ld s8, 80(a1)\n  ld s9, 88(a1)\n  ld s10, 96(a1)\n ld s11, 104(a1)\n"
        "    fld fs0, 112(a1)\n fld fs1, 120(a1)\n fld fs2, 128(a1)\n fld fs3, 136(a1)\n"
        "    fld fs4, 144(a1)\n fld fs5, 152(a1)\n fld fs6, 160(a1)\n fld fs7, 168(a1)\n"
        "    fld fs8, 176(a1)\n fld fs9, 184(a1)\n fld fs10, 192(a1)\n fld fs11, 200(a1)\n"
        "    ret\n.size carp__swap, .-carp__swap\n");

static struct carp__co *co_cur;
static struct carp__co *co_current(void) { return co_cur; }

static void co_trampoline(void) {
    co_cur->fn(co_cur->arg);
    co_cur->finished = 1;
    carp__swap(co_cur->ctx.co, co_cur->ctx.caller);
}

struct carp__co *carp__co_new(void (*fn)(void *), void *arg) {
    struct carp__co *c = calloc(1, sizeof *c);
    if (c) c->stack = pool_get();
    if (!c || !c->stack) { carp__puts("carp: no memory for a stage's stack\n"); carp__abort(); }
    c->fn = fn;
    c->arg = arg;
    c->ctx.co[0] = (uint64_t)(uintptr_t)co_trampoline;                       // ra
    c->ctx.co[1] = ((uint64_t)(uintptr_t)(c->stack + HOST_STACK)) & ~15ull;   // sp
    return c;
}

int carp__co_resume(struct carp__co *c) {
    struct carp__co *prev = co_cur;
    co_cur = c;
    carp__swap(c->ctx.caller, c->ctx.co);
    co_cur = prev;
    return !c->finished;
}

void carp__co_suspend(void) { carp__swap(co_cur->ctx.co, co_cur->ctx.caller); }

void carp__co_free(struct carp__co *c) {
    pool_put(c->stack);
    free(c);
}

static void co_yield_why(int why) {
    ((carp_stage *)co_cur->arg)->co_io.wait = why;
    carp__co_suspend();
}
static void co_yield(void) { co_yield_why(1); }

void carp_yield_on(const volatile int32_t *word, int32_t seen) {
    if (!co_cur) { carp__puts("carp_yield_on: not in a blocking stage\n"); carp__abort(); }
    carp_io *io = &((carp_stage *)co_cur->arg)->co_io;
    io->watch = word; io->seen = seen;
    co_yield_why(CARP__WAIT_WORD);
}

void carp_yield(void) {
    if (!co_cur) { carp__puts("carp_yield: not in a blocking stage\n"); carp__abort(); }
    co_yield();                                 // run me again later
}
#endif

#if defined(CARP_PLATFORM_BP)
/* ================================================================
 * BlackParrot: carp_run on the board's tiles (milestone2.md, 4.2-4.3)
 * ================================================================ */
// carp's host runtime on BlackParrot (docs/planning/milestone2.md, 4.2-4.3).
//
// A graph is built in BlackParrot's memory (graph building, above). carp_run checks it, orders the
// stages downstream first, lays out the descriptor, the States and the
// queues in the carp heap through the vcache window, and launches the tiles
// through their mailboxes (the tiles' main). CARP_MBOX, the tiles'
// mailbox address, comes from mbox.h, which the build generates from the
// tile ELF.
#include <stdlib.h>
#include <string.h>
#include "mbox.h"

// The carp heap (manycore DRAM addresses; milestone3.md 4.5). BlackParrot's
// own image starts at 0x82000000 and is a few MB; the vcache windows alias
// past 0x90000000 (bringup.md 3.5).
#define HEAP_BASE 0x84000000u   // each run's descriptor, States and queues
#define HEAP_END  0x88000000u
#define BUF_BASE  0x88000000u   // carp_alloc: program lifetime
#define BUF_END   0x8c000000u
#define MB(i) (CARP_MBOX + 4u * (i))

static uint32_t run_seq;
int carp__ran_on_host;

void carp__puts(const char *s) { carp_bp_puts(s); }
void carp__abort(void) { carp_stop(); bp_finish(1); __builtin_unreachable(); }
static void fail(carp_graph *g, const char *msg) { carp__fail(g, msg); }

/* ------------------------------------------------------------ buffers */

typedef struct { uint32_t d, bytes; void *host; } buffer;
static buffer bufs[64];
static int n_bufs;
static uint32_t buf_next = BUF_BASE;

int carp_cells(void) { return 1; }
carp_dptr carp_alloc_in(int cell, uint32_t bytes) { (void)cell; return carp_alloc(bytes); }

carp_dptr carp_alloc(uint32_t bytes) {
    uint32_t d = (buf_next + 127u) & ~127u;
    if (n_bufs == 64 || d + bytes > BUF_END) {
        carp_bp_puts("carp_alloc: out of buffer space (64 MB, 64 buffers)\n");
        carp__abort();
    }
    buf_next = d + bytes;
    bufs[n_bufs++] = (buffer){ d, bytes, NULL };
    return d;
}

static buffer *find(carp_dptr d) {
    for (int i = 0; i < n_bufs; i++)
        if (d >= bufs[i].d && d - bufs[i].d < bufs[i].bytes) return &bufs[i];
    return NULL;
}

// carp_run_host's copy, made on first use (BlackParrot's malloc heap is small).
void *carp__host_ptr(carp_dptr d) {
    buffer *b = find(d);
    if (!b) { carp_bp_puts("carp_ptr: not a carp_alloc address\n"); carp__abort(); }
    if (!b->host) {
        b->host = malloc(b->bytes);
        if (!b->host) { carp_bp_puts("carp_ptr: no BlackParrot memory for a host copy\n"); carp__abort(); }
        carp_read(b->host, b->d, b->bytes);
    }
    return (uint8_t *)b->host + (d - b->d);
}
void *carp_ptr(carp_dptr d) { return carp__host_ptr(d); }

// Words through the vcache window; a host copy, if there is one, is kept in step.
void carp_write(carp_dptr d, const void *src, uint32_t bytes) {
    buffer *b = find(d);
    if (b && b->host) memcpy((uint8_t *)b->host + (d - b->d), src, bytes);
    const uint8_t *p = src;
    uint32_t w;
    for (uint32_t i = 0; i < bytes; i += 4) {
        w = 0;
        memcpy(&w, p + i, bytes - i < 4 ? bytes - i : 4);
        *carp_bp_dram_ptr(d + i) = w;
    }
}

void carp_read(void *dst, carp_dptr d, uint32_t bytes) {
    buffer *b = find(d);
    if (carp__ran_on_host && b && b->host) { memcpy(dst, (uint8_t *)b->host + (d - b->d), bytes); return; }
    uint8_t *p = dst;
    for (uint32_t i = 0; i < bytes; i += 4) {
        uint32_t w = *carp_bp_dram_ptr(d + i);
        memcpy(p + i, &w, bytes - i < 4 ? bytes - i : 4);
    }
}

static uint32_t heap;
static uint32_t alloc(uint32_t bytes, uint32_t align) {
    heap = (heap + align - 1) & ~(align - 1);
    uint32_t p = heap;
    heap += bytes;
    return p;
}

static void window_write(uint32_t eva, const void *src, uint32_t bytes) {
    carp_bp_dram_write(eva, (const uint32_t *)src, (bytes + 3) / 4);
}

// Lays out g (and the host queues' stages, if carp_start added them) from
// `heap` on. Returns the descriptor's address, or 0 with st->error set.
static uint32_t bp_layout(carp_graph *g, carp_run_opts opts, carp_run_stats *st) {
    int order[CARP_MAX_STAGES];
    if (!carp__check(g) || !carp__order_stages(g, order)) {
        if (!g->error) fail(g, "the graph has a cycle (R4: no progress guarantee)");
        st->error = (uint32_t)-1;
        return 0;
    }
    if (opts.workers < 1 || opts.workers > CARP_TILES) opts.workers = CARP_TILES;
    g->ran_on_host = 0;
    carp__ran_on_host = 0;

    // Layout: descriptor, worker stage table, done counter, queues, States.
    static carp_desc d;
    memset(&d, 0, sizeof d);
    uint32_t desc_eva = alloc(sizeof d, 128);
    d.magic = CARP_DESC_MAGIC;
    d.n_stages = g->n_stages;
    d.n_queues = g->n_queues;
    d.bulk = opts.bulk;
    d.workers = opts.workers;
    d.rt_stages = alloc(CARP_RT_STAGE_BYTES * g->n_stages, 128);
    d.done_count = alloc(32, 32);
    for (int q = 0; q < g->n_queues; q++) {
        carp_queue *cq = &g->queues[q];
        cq->eva = alloc(carp_mpmc_bytes_rv32(cq->cap), 128);
        d.q[q] = (carp_desc_queue){ cq->eva, (uint32_t)cq->cap, (uint32_t)cq->producers, 1 };
    }
    for (int i = 0; i < g->n_stages; i++) {
        carp_stage *s = &g->stages[order[i]];
        s->state_eva = alloc(s->state_bytes ? s->state_bytes : 4, 128);
        carp_desc_stage *ds = &d.s[i];
        ds->kind = (uint32_t)s->kind;
        ds->state = s->state_eva;
        ds->n_in = s->n_in;
        ds->n_out = s->n_out;
        for (int k = 0; k < s->n_in; k++) ds->in[k] = s->in[k]->idx;
        for (int k = 0; k < s->n_out; k++) { ds->out[k] = s->out[k]->idx; ds->bound[k] = s->bound[k]; }
        ds->batch = s->batch;
        window_write(s->state_eva, s->init, s->state_bytes);
        if (s->coro) {                     // its carp_coro (sp 0: not started) and stack
            carp_coro c = carp__coro_plan(s->kind);
            c.state = s->state_eva;
            c.stack = alloc(c.bytes, 128);
            ds->coro = alloc(CARP_CORO_BYTES, 32);
            window_write(ds->coro, &c, sizeof c);
        }
    }
    if (heap > HEAP_END) { fail(g, "the graph doesn't fit in the carp heap (64 MB)"); st->error = (uint32_t)-1; return 0; }
    window_write(desc_eva, &d, sizeof d);
    carp_bp_fence();
    return desc_eva;
}

// Launch: descriptor address to every tile, then the sequence number.
static uint32_t bp_launch(uint32_t desc_eva) {
    uint32_t seq = ++run_seq;
    for (int t = 0; t < CARP_TILES; t++) carp_bp_store(t & 1, t >> 1, MB(CARP_MB_DESC), desc_eva);
    for (int t = 0; t < CARP_TILES; t++) carp_bp_store(t & 1, t >> 1, MB(CARP_MB_GO), seq);
    return seq;
}

static int bp_ended(uint32_t seq) { return carp_bp_load(0, 0, MB(CARP_MB_DONE)) == seq; }

static void bp_collect(uint32_t desc_eva, carp_run_stats *st) {
    st->error = carp_bp_load(0, 0, MB(CARP_MB_ERROR));
    st->steps = *carp_bp_dram_ptr(desc_eva + __builtin_offsetof(carp_desc, steps));
}

carp_run_stats carp_run(carp_graph *g, carp_run_opts opts) {
    if (g->has_host) return carp_wait(carp_start(g, opts));
    carp_run_stats st = { 0 };
    heap = HEAP_BASE;
    uint32_t desc_eva = bp_layout(g, opts, &st);
    if (!desc_eva) return st;
    uint64_t c0 = carp_bp_cycles();
    uint32_t seq = bp_launch(desc_eva);
    while (!bp_ended(seq)) {
        uint64_t t = carp_bp_cycles();
        while (carp_bp_cycles() - t < 256) { }
    }
    st.cycles = carp_bp_cycles() - c0;
    bp_collect(desc_eva, &st);
    return st;
}

/* ------------------------------------------------------------ the host stage */

// Host queues' rings in the carp heap, through the vcache window (coherent
// with the tiles: carp_bp_dram_ptr).
static uint32_t bp_op_load(void *rt, uintptr_t a) { (void)rt; return *carp_bp_dram_ptr((uint32_t)a); }
static void bp_op_store(void *rt, uintptr_t a, uint32_t v) { (void)rt; *carp_bp_dram_ptr((uint32_t)a) = v; }
static void bp_op_write(void *rt, uintptr_t a, const uint32_t *src, uint32_t n) { (void)rt; carp_bp_dram_write((uint32_t)a, src, n); }
static void bp_op_read(void *rt, uintptr_t a, uint32_t *dst, uint32_t n) { (void)rt; carp_bp_dram_read((uint32_t)a, dst, n); }
static void bp_op_fence(void *rt) { (void)rt; carp_bp_fence(); }
static const carp__ring_ops bp_ops = { bp_op_load, bp_op_store, bp_op_write, bp_op_read, bp_op_fence };

static uint32_t bp_ring_new(carp_queue *q, int fed, uint32_t words, int *cell) {
    (void)q; (void)fed;
    *cell = 0;
    uint32_t r = alloc(4u * (8u + words), 128);
    static const uint32_t zero[8];
    window_write(r, zero, sizeof zero);
    return r;
}

typedef struct { uint32_t desc_eva, seq; uint64_t c0; } bp_run;

static int bp_advance(struct carp__sess *S, int waiting) {
    bp_run *r = S->rt;
    if (bp_ended(r->seq)) return 1;
    if (waiting) {
        uint64_t t = carp_bp_cycles();
        while (carp_bp_cycles() - t < 64) { }
    }
    return 0;
}

static carp_run_stats bp_sess_finish(struct carp__sess *S) {
    bp_run *r = S->rt;
    carp_run_stats st = { 0 };
    st.cycles = carp_bp_cycles() - r->c0;
    bp_collect(r->desc_eva, &st);
    free(r);
    carp__dev_teardown(S);
    return st;
}

carp_io *carp_start(carp_graph *g, carp_run_opts opts) {
    struct carp__sess *S = carp__sess_new(g);
    if (!carp__check(g)) carp__abort();
    heap = HEAP_BASE;
    carp__dev_setup(S, bp_ring_new);
    S->ops = &bp_ops;
    carp_run_stats st = { 0 };
    bp_run *r = calloc(1, sizeof *r);
    r->desc_eva = bp_layout(g, opts, &st);
    if (!r->desc_eva) carp__abort();
    r->c0 = carp_bp_cycles();
    r->seq = bp_launch(r->desc_eva);
    S->rt = r;
    S->advance = bp_advance;
    S->finish = bp_sess_finish;
    return &S->io;
}

void carp_state_read(carp_stage *s, void *dst, uint32_t bytes) {
    if (s->g->ran_on_host) { memcpy(dst, s->host_state, bytes); return; }
    uint32_t words = (bytes + 3) / 4, tmp;
    uint8_t *d = dst;
    for (uint32_t i = 0; i < words; i++) {
        tmp = *carp_bp_dram_ptr(s->state_eva + 4 * i);
        uint32_t n = bytes - 4 * i < 4 ? bytes - 4 * i : 4;
        memcpy(d + 4 * i, &tmp, n);
    }
}

uint32_t carp__hq_hwm(struct carp_hq *hq);
uint32_t carp_queue_hwm(carp_queue *q) {
    if (q->g->ran_on_host) return carp__hq_hwm(q->hq);
    return *carp_bp_dram_ptr(q->eva + CARP_MPMC_HWM_OFFSET);
}

void carp_stop(void) {
    for (int t = 0; t < CARP_TILES; t++) carp_bp_store(t & 1, t >> 1, MB(CARP_MB_GO), (uint32_t)-1);
}

void carp_print(const char *s) { carp_bp_puts(s); }
void carp_print_u(uint64_t v) { carp_bp_putu(v); }
void carp_print_fix(uint64_t v, uint64_t d) { carp_bp_putfix(v, d ? d : 1); }
uint64_t carp_cycles(void) { return carp_bp_cycles(); }
void carp_exit(int code) {
    carp_stop();
    bp_finish(code ? 1 : 0);
}

#elif defined(CARP_PLATFORM_X86)
/* ================================================================
 * x86: buffers, printing, and carp_run (milestone3.md 3.2)
 * ================================================================ */
// carp's host runtime on x86 (docs/planning/milestone3.md 3.2): a carp
// program built natively runs on the workstation, so stage code can be
// checked (and debugged) before the board. carp_run is the CPU runtime
// (below: opts.workers threads, the tiles' worker loop and queues);
// carp_run_host the one-thread scheduler (above). Buffers are host
// memory with made-up device addresses in the board's buffer range.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

int carp__ran_on_host;

void carp__puts(const char *s) { fputs(s, stdout); }
void carp__abort(void) { fflush(stdout); exit(1); }

typedef struct { uint32_t d, bytes; uint8_t *host; } buffer;
static buffer bufs[64];
static int n_bufs;
static uint32_t buf_next = 0x88000000u;

int carp_cells(void) { return 1; }
carp_dptr carp_alloc_in(int cell, uint32_t bytes) { (void)cell; return carp_alloc(bytes); }

carp_dptr carp_alloc(uint32_t bytes) {
    uint32_t d = (buf_next + 127u) & ~127u;
    if (n_bufs == 64 || d + bytes > 0x8c000000u) { carp__puts("carp_alloc: out of buffer space\n"); carp__abort(); }
    buf_next = d + bytes;
    bufs[n_bufs++] = (buffer){ d, bytes, calloc(1, bytes ? bytes : 1) };
    return d;
}

void *carp__host_ptr(carp_dptr d) {
    for (int i = 0; i < n_bufs; i++)
        if (d >= bufs[i].d && d - bufs[i].d < bufs[i].bytes) return bufs[i].host + (d - bufs[i].d);
    fprintf(stdout, "carp_ptr: 0x%08x is not a carp_alloc address\n", d);
    carp__abort();
}
void *carp_ptr(carp_dptr d) { return carp__host_ptr(d); }
void carp_write(carp_dptr d, const void *src, uint32_t bytes) { if (bytes) memcpy(carp__host_ptr(d), src, bytes); }
void carp_read(void *dst, carp_dptr d, uint32_t bytes) { if (bytes) memcpy(dst, carp__host_ptr(d), bytes); }

// The CPU runtime (below): opts.workers threads; CARP_X86_SERIAL=1
// for carp_run_host instead.
carp_run_stats carp_run(carp_graph *g, carp_run_opts opts) {
    const char *serial = getenv("CARP_X86_SERIAL");
    if (serial && *serial && *serial != '0') { g->ran_cpu = 0; return carp__run_host(g, opts.bulk); }
    return carp__run_cpu(g, opts);
}

void carp_state_read(carp_stage *s, void *dst, uint32_t bytes) { memcpy(dst, s->host_state, bytes); }

uint32_t carp__hq_hwm(struct carp_hq *hq);
uint32_t carp_queue_hwm(carp_queue *q) { return q->g->ran_cpu ? q->cpu_hwm : carp__hq_hwm(q->hq); }

void carp_stop(void) {}
void carp_print(const char *s) { fputs(s, stdout); }
void carp_print_u(uint64_t v) { printf("%llu", (unsigned long long)v); }
void carp_print_fix(uint64_t v, uint64_t d) {
    if (!d) d = 1;
    const uint64_t c = (v * 100 + d / 2) / d;    // as carp_bp_putfix
    printf("%llu.%02llu", (unsigned long long)(c / 100), (unsigned long long)(c % 100));
}
uint64_t carp_cycles(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;   // nanoseconds on x86
}
void carp_exit(int code) { fflush(stdout); exit(code ? 1 : 0); }

/* ================================================================
 * x86: the CPU runtime (bringup.md B27)
 * ================================================================ */
// carp's CPU runtime: carp_run on x86 runs a graph on `workers` threads, the
// way the tiles do (the worker loop), so stage code meets the races it
// meets on the board before it gets there. carp_run_host stays the one-thread
// scheduler, whose fixed order hides them (bringup.md B27).
//
// The queues are the tiles' own: the Q3 mpmc (Queues, above), built
// with CARP_CPU, which turns its amoadd, amoswap and fence into compiler
// atomics (the tile primitives). The worker loop follows the tiles' line
// by line: scan the stages downstream first, claim one with an atomic swap, run a step only
// with input (or pending set, or closed inputs to flush) and `bound` credits
// reserved on every output, commit what it emitted, close the outputs when it
// returns CARP_DONE. A CARP_BLOCKED step gives its credits back.
//
// What it adds for testing:
//   - a watchdog: no step finishes for CARP_CPU_TIMEOUT seconds (default 5)
//     and the run stops with error -2 and a dump of every stage and queue
//     (a deadlock, such as a stage that holds work without setting pending);
//   - CARP_CPU_WORKERS=N: N threads whatever the program asks for (1..64);
//   - CARP_CPU_JITTER=1 (seed CARP_CPU_SEED): each scan starts at a random
//     stage and workers yield the CPU at random between steps, so other
//     interleavings come up;
//   - CARP_X86_SERIAL=1: carp_run is carp_run_host, as before.
// Stats: cycles are nanoseconds; steps counts steps that made progress.
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define MAX_THREADS 64

typedef struct {
    volatile int claim;    int _p0[15];   // own cache lines, as the tiles' own DRAM lines
    volatile int done;     int _p1[15];
    volatile int pending;  int _p2[15];
    const volatile int32_t *volatile watch;   // pending CARP__WAIT_WORD (carp_yield_on)
    volatile int32_t seen;
    carp_stage *s;
    carp_status (*step)(void *, carp_io *);
    int n_in, n_out, batch;
    int coro;                             // a blocking stage
    carp_mpmc *in[CARP_STAGE_IO], *out[CARP_STAGE_IO];
    int bound[CARP_STAGE_IO], cap[CARP_STAGE_IO];
} cstage;

typedef struct {
    int n, bulk, jitter, buf_words;
    cstage *st;                           // n, downstream first
    carp_mpmc *q[CARP_MAX_QUEUES];
    volatile int done_count;   int _p0[15];
    volatile int steps;        int _p1[15];
    volatile int stop;         int _p2[15];
    uint64_t end_ns;                      // when the last stage finished
    volatile uint64_t *host_moved;        // the host stage's ring traffic: progress too
    int threads, timeout;
    uint32_t error;                       // -2: the watchdog stopped the run
    uint64_t c0;
    pthread_t dog;
} crt;

// at: where the worker is, for the watchdog's report: -1 scanning, else
// stage * 8 + AT_STEP, AT_POP (in carp_pop), AT_COMMIT.
enum { AT_STEP = 1, AT_POP = 2, AT_COMMIT = 3 };
typedef struct { crt *r; int id; uint64_t rng; pthread_t th; volatile int at; } cworker;
static _Thread_local cworker *self;

static uint64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

static uint64_t rnd(uint64_t *s) {     // xorshift64*
    *s ^= *s >> 12; *s ^= *s << 25; *s ^= *s >> 27;
    return *s * 0x2545f4914f6cdd1dull;
}

static int cpu_pop(struct carp_hio *h, int i, int *out, int max) {
    cstage *c = h->rt;
    if (max <= 0) return 0;
    const int at = self->at;
    self->at = (at & ~7) | AT_POP;
    const int n = carp_mpmc_try_pop(c->in[i], out, max);
    self->at = at;
    return n;
}

// carp_close: commit what o holds, then close it.
static void cpu_close(struct carp_hio *h, int o) {
    cstage *c = h->rt;
    if (h->held >> o & 1) {
        carp_mpmc_commit(c->out[o], h->buf[o], h->count[o], c->bound[o], c->cap[o]);
        h->held &= ~(1 << o);
    }
    carp_fence();
    carp_amoadd(&c->out[o]->open, -1);
}

// Out of room on output o (a blocking stage): commit, then reserve again.
static int cpu_refill(struct carp_hio *h, int o) {
    cstage *c = h->rt;
    carp_mpmc_commit(c->out[o], h->buf[o], h->count[o], c->bound[o], c->cap[o]);
    h->count[o] = 0;
    if (carp_mpmc_reserve(c->out[o], c->bound[o])) return 1;
    h->held &= ~(1 << o);
    return 0;
}

// Input i: 0 open, 1 closed with items left, 2 closed and empty (every
// committed item claimed: the tiles' closed_pop).
static int cpu_avail(struct carp_hio *h, int i) {
    cstage *c = h->rt;
    carp_mpmc *q = c->in[i];
    if (q->open) return 0;
    return q->head == q->tail ? 2 : 1;
}

// the worker loop's has_work: can c run now? Sets *final.
static int has_work(crt *r, cstage *c, int *final, int want) {
    *final = 0;
    const int p = c->pending;
    if (p == CARP__WAIT_WORD) return *c->watch != c->seen;
    if (c->n_in == 0 || p == 1) return 1;
    if (p >= 2 && !r->bulk) {             // a blocking stage waits on input p - 2
        carp_mpmc *q = c->in[p - 2];
        if (!q->open) return 1;
        return q->ready >= want;
    }
    int closed = 1, ready = 0;
    for (int i = 0; i < c->n_in; i++) {
        if (c->in[i]->open) closed = 0;       // open before ready (finish_stage's fence)
        int k = c->in[i]->ready;
        if (k >= want || (k > 0 && closed)) ready = 1;
    }
    if (r->bulk) {
        if (!closed) return 0;
        *final = !ready;
        return 1;
    }
    if (ready) return 1;
    if (closed) { *final = 1; return 1; }
    return 0;
}

static int has_room(cstage *c) {
    const int cl = c->s->closed;
    for (int o = 0; o < c->n_out; o++)
        if (!(cl >> o & 1) && c->out[o]->credits < c->bound[o]) return 0;
    return 1;
}

static void finish_stage(crt *r, cstage *c) {
    carp_fence();
    const int cl = c->s->closed;
    for (int o = 0; o < c->n_out; o++)
        if (!(cl >> o & 1)) carp_amoadd(&c->out[o]->open, -1);
    c->done = 1;
    carp_fence();
    if (carp_amoadd(&r->done_count, 1) == r->n - 1) r->end_ns = now_ns();
}

static int try_step(crt *r, cstage *c, int *buf, cworker *w) {
    int final;
    if (!has_work(r, c, &final, 1)) return 0;
    // a blocking stage keeps one carp_io for its whole life (carp__coro_resume)
    struct carp_hio local, *h = c->coro ? &c->s->co_hio : &local;
    memset(h, 0, sizeof *h);
    h->s = c->s; h->pop = cpu_pop; h->avail = cpu_avail; h->refill = cpu_refill; h->close = cpu_close; h->rt = c;
    const int cl = c->s->closed;               // closed outputs: no room reserved
    h->held = ((1 << c->n_out) - 1) & ~cl;
    int o, used = 0;
    for (o = 0; o < c->n_out; o++) {
        h->buf[o] = buf + used;
        used += c->bound[o];
        if (!(cl >> o & 1) && !carp_mpmc_reserve(c->out[o], c->bound[o])) break;
    }
    if (o < c->n_out) {
        while (o-- > 0)
            if (!(cl >> o & 1)) carp_mpmc_unreserve(c->out[o], c->bound[o]);
        return 0;
    }
    if (r->jitter && (rnd(&w->rng) & 7) == 0) sched_yield();
    w->at = (int)(c - r->st) * 8 + AT_STEP;
    carp_status st;
    int pending;
    if (c->coro) {
        c->s->co_io = (carp_io){ .final = final, .h = h, .coro = 1 };
        st = carp__coro_resume(c->s);
        pending = c->s->co_io.pending;
        if (pending == CARP__WAIT_WORD) { c->watch = c->s->co_io.watch; c->seen = c->s->co_io.seen; }
    } else {
        carp_io io = { .final = final, .pending = 0, .h = h };
        st = c->step(c->s->host_state, &io);
        pending = io.pending;
        if (pending == CARP__WAIT_WORD) { c->watch = io.watch; c->seen = io.seen; }   // a step waits on a word (send, recv)
    }
    w->at = (int)(c - r->st) * 8 + AT_COMMIT;
    if (st == CARP_BLOCKED) {
        for (o = 0; o < c->n_out; o++)
            if (h->held >> o & 1) carp_mpmc_unreserve(c->out[o], c->bound[o]);
        if (c->coro || pending == CARP__WAIT_WORD || c->pending == CARP__WAIT_WORD) c->pending = pending;
        w->at = -1;
        return 0;
    }
    c->pending = pending;
    for (o = 0; o < c->n_out; o++)
        if (h->held >> o & 1) carp_mpmc_commit(c->out[o], h->buf[o], h->count[o], c->bound[o], c->cap[o]);
    if (st == CARP_DONE) finish_stage(r, c);
    carp_amoadd(&r->steps, 1);
    w->at = -1;
    return 1;
}

static void *worker(void *arg) {
    cworker *w = arg;
    crt *r = w->r;
    self = w;
    w->at = -1;
    int *buf = malloc(sizeof(int) * (size_t)(r->buf_words ? r->buf_words : 1));
    int idle = 0;
    while (r->done_count < r->n && !r->stop) {
        int ran = 0;
        const int start = r->jitter ? (int)(rnd(&w->rng) % (uint64_t)r->n) : 0;
        for (int pass = 0; pass < 2 && !ran; pass++)
        for (int k = 0; k < r->n && !ran; k++) {
            cstage *c = &r->st[(start + k) % r->n];
            if (c->done || c->claim) continue;
            int final;
            if (!has_room(c) || !has_work(r, c, &final, pass ? 1 : c->batch)) continue;
            if (carp_amoswap(&c->claim, 1)) continue;
            if (!c->done) ran = try_step(r, c, buf, w);
            carp_fence();
            c->claim = 0;
        }
        // Threads may outnumber cores: an idle scan gives the CPU away.
        if (ran) idle = 0;
        else if (++idle >= 16) { sched_yield(); idle = 0; }
        if (r->jitter && ran && (rnd(&w->rng) & 15) == 0) sched_yield();
    }
    free(buf);
    return NULL;
}

static int env_int(const char *name, int dflt) {
    const char *v = getenv(name);
    return v && *v ? atoi(v) : dflt;
}

static void dump(carp_graph *g, crt *r, cworker *w, int threads) {
    printf("carp_run (CPU): no step finished for %d s (deadlock); %d of %d stages done\n",
           env_int("CARP_CPU_TIMEOUT", 5), r->done_count, r->n);
    for (int i = 0; i < r->n; i++) {
        cstage *c = &r->st[i];
        printf("  stage %d %-16s done=%d pending=%d in=[", c->s->idx,
               carp__stage_name(c->s), c->done, c->pending);
        for (int k = 0; k < c->n_in; k++) printf("%sq%d", k ? " " : "", c->s->in[k]->idx);
        printf("] out=[");
        for (int k = 0; k < c->n_out; k++) printf("%sq%d/%d", k ? " " : "", c->s->out[k]->idx, c->bound[k]);
        printf("]\n");
    }
    for (int q = 0; q < g->n_queues; q++) {
        carp_mpmc *m = r->q[q];
        printf("  q%d cap=%d ready=%d credits=%d open=%d tail=%d head=%d\n", q, m->cap, m->ready,
               m->credits, m->open, m->tail, m->head);
    }
    static const char *const where[] = { "", "in a step", "in carp_pop", "committing" };
    for (int t = 0; t < threads; t++)
        if (w[t].at >= 0)
            printf("  worker %d: stage %d (%s), %s\n", t, r->st[w[t].at / 8].s->idx,
                   carp__stage_name(r->st[w[t].at / 8].s), where[w[t].at & 7]);
    fflush(stdout);
}

// The watchdog: no step finishes and the host moves nothing for
// CARP_CPU_TIMEOUT seconds, and it stops the run (error -2).
static void *watchdog(void *arg) {
    crt *r = arg;
    int last = -1;
    uint64_t last_moved = 0, since = now_ns();
    while (r->done_count < r->n && !r->stop) {
        struct timespec ts = { 0, 2000000 };       // 2 ms
        nanosleep(&ts, NULL);
        const int s = r->steps;
        const uint64_t m = r->host_moved ? *r->host_moved : 0;
        if (s != last || m != last_moved) { last = s; last_moved = m; since = now_ns(); continue; }
        if (now_ns() - since > (uint64_t)r->timeout * 1000000000u) {
            r->error = (uint32_t)-2;
            r->stop = 1;
        }
    }
    return NULL;
}

static cworker cpu_w[MAX_THREADS];

// Starts the workers and the watchdog; NULL if the graph doesn't check.
static crt *cpu_start(carp_graph *g, carp_run_opts opts) {
    int order[CARP_MAX_STAGES];
    if (!carp__check(g) || !carp__order_stages(g, order)) {
        if (!g->error) carp__fail(g, "the graph has a cycle (R4: no progress guarantee)");
        return NULL;
    }
    int threads = env_int("CARP_CPU_WORKERS", opts.workers);
    if (threads < 1) threads = CARP_TILES;
    if (threads > MAX_THREADS) threads = MAX_THREADS;

    crt *r = aligned_alloc(64, sizeof *r);
    memset(r, 0, sizeof *r);
    r->n = g->n_stages;
    r->bulk = opts.bulk;
    r->jitter = env_int("CARP_CPU_JITTER", 0);
    r->threads = threads;
    r->timeout = env_int("CARP_CPU_TIMEOUT", 5);
    r->st = aligned_alloc(64, sizeof(cstage) * (size_t)(g->n_stages ? g->n_stages : 1));
    memset(r->st, 0, sizeof(cstage) * (size_t)(g->n_stages ? g->n_stages : 1));
    for (int q = 0; q < g->n_queues; q++) {
        carp_queue *cq = &g->queues[q];
        size_t bytes = (carp_mpmc_bytes(cq->cap) + 63u) & ~(size_t)63u;
        r->q[q] = aligned_alloc(64, bytes);
        carp_mpmc_init(r->q[q], cq->cap);
        r->q[q]->open = cq->producers;
    }
    for (int i = 0; i < g->n_stages; i++) {
        carp_stage *s = &g->stages[order[i]];
        cstage *c = &r->st[i];
        uint32_t words = (s->state_bytes + 3) / 4;
        free(s->host_state);
        s->host_state = calloc(words ? words : 1, 4);
        memcpy(s->host_state, s->init, s->state_bytes);
        s->closed = 0;
        carp__coro_reset(s);
        c->s = s;
        c->step = carp__stage_step(s);
        c->coro = s->coro;
        c->n_in = s->n_in; c->n_out = s->n_out;
        c->batch = s->batch > 1 ? s->batch : 1;
        int used = 0;
        for (int k = 0; k < s->n_in; k++) c->in[k] = r->q[s->in[k]->idx];
        for (int k = 0; k < s->n_out; k++) {
            c->out[k] = r->q[s->out[k]->idx];
            c->bound[k] = s->bound[k];
            c->cap[k] = s->out[k]->cap;
            used += s->bound[k];
        }
        if (used > r->buf_words) r->buf_words = used;
    }
    g->ran_on_host = 1;
    g->ran_cpu = 1;
    carp__ran_on_host = 1;
    if (g->sess && !g->sess->waited) r->host_moved = &g->sess->moved;
    carp_fence();

    const uint64_t seed = (uint64_t)env_int("CARP_CPU_SEED", 1);
    r->c0 = now_ns();
    for (int t = 0; t < threads; t++) {
        cpu_w[t] = (cworker){ .r = r, .id = t, .rng = (seed * 0x9e3779b97f4a7c15ull) ^ (uint64_t)(t + 1) * 0xbf58476d1ce4e5b9ull };
        if (!cpu_w[t].rng) cpu_w[t].rng = 1;
        pthread_create(&cpu_w[t].th, NULL, worker, &cpu_w[t]);
    }
    pthread_create(&r->dog, NULL, watchdog, r);
    return r;
}

static int cpu_ended(crt *r) { return r->done_count >= r->n || r->stop; }

// After cpu_ended: joins the threads, and frees the run.
static carp_run_stats cpu_finish(carp_graph *g, crt *r) {
    carp_run_stats st = { 0 };
    const int threads = r->threads;
    cworker *w = cpu_w;
    pthread_join(r->dog, NULL);
    st.error = r->error;
    // A stopped worker leaves at its next scan; one stuck inside a step or a
    // queue operation never does: report it and give up on the process.
    for (int t = 0; t < threads; t++) {
        if (!st.error) { pthread_join(w[t].th, NULL); continue; }
        struct timespec dl;
        clock_gettime(CLOCK_REALTIME, &dl);
        dl.tv_sec += 2;
        if (pthread_timedjoin_np(w[t].th, NULL, &dl)) {
            dump(g, r, w, threads);
            printf("carp_run (CPU): worker %d did not stop (stuck in a step or a queue operation)\n", t);
            carp__abort();
        }
    }
    st.cycles = (st.error || !r->end_ns ? now_ns() : r->end_ns) - r->c0;
    st.steps = (uint32_t)r->steps;
    if (st.error) dump(g, r, w, threads);
    for (int q = 0; q < g->n_queues; q++) {
        g->queues[q].cpu_hwm = (uint32_t)r->q[q]->hwm;
        free(r->q[q]);
    }
    free(r->st);
    free(r);
    return st;
}

carp_run_stats carp__run_cpu(carp_graph *g, carp_run_opts opts) {
    if (g->has_host) return carp_wait(carp_start(g, opts));
    crt *r = cpu_start(g, opts);
    if (!r) return (carp_run_stats){ .error = (uint32_t)-1 };
    while (!cpu_ended(r)) {
        struct timespec ts = { 0, 1000000 };       // 1 ms
        nanosleep(&ts, NULL);
    }
    return cpu_finish(g, r);
}

/* ------------------------------------------------------------ the host stage */

static int cpu_advance(struct carp__sess *S, int waiting) {
    crt *r = S->rt;
    if (cpu_ended(r)) return 1;
    if (waiting) sched_yield();
    return cpu_ended(r);
}

static carp_run_stats cpu_sess_finish(struct carp__sess *S) {
    carp_run_stats st = cpu_finish(S->g, S->rt);
    carp__hm_teardown(S);
    return st;
}

// carp_start: the CPU runtime, or carp_run_host with CARP_X86_SERIAL=1.
carp_io *carp_start(carp_graph *g, carp_run_opts opts) {
    const char *serial = getenv("CARP_X86_SERIAL");
    if (serial && *serial && *serial != '0') { g->ran_cpu = 0; return carp__start_host(g, opts.bulk); }
    struct carp__sess *S = carp__sess_new(g);
    if (!carp__check(g)) carp__abort();
    carp__hm_setup(S);
    crt *r = cpu_start(g, opts);
    if (!r) carp__abort();
    S->rt = r;
    S->advance = cpu_advance;
    S->finish = cpu_sess_finish;
    return &S->io;
}

#elif defined(CARP_PLATFORM_HB)
/* ================================================================
 * cuda-lite: several cells in simulation (milestone4.md 4.1)
 * ================================================================ */
// carp's host runtime for bsg_replicant (docs/planning/milestone4.md 4.1):
// an x86 program drives the simulated multi-cell manycore through cuda-lite.
//
// The program's own main() is compiled as carp__user_main (carpcc --hb adds
// -Dmain=carp__user_main); cuda-lite's declare_program_main calls
// carp_hb_main, which loads the tile program on every cell, runs the
// program, and turns carp_exit into a return.
//
// Memory: each cell gets one arena in its own DRAM, at a different EVA range
// in every cell, so a carp_dptr alone says which cell it is in. Cell c's
// arena is the top CELL_BYTES of a (c + 1) * CELL_BYTES allocation.
// The lower half of an arena is for carp_alloc, the upper half for runs.
// Queues between cells are in tile memory instead (see bridges below).
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <bsg_manycore_regression.h>
#include <bsg_manycore_cuda.h>
#include <bsg_manycore_loader.h>

#ifndef CARP_HB_TG_X
#define CARP_HB_TG_X 4             // the cell's tile group: all of a 4x2 pod
#endif
#ifndef CARP_HB_TG_Y
#define CARP_HB_TG_Y 2
#endif
#define CARP_HB_WORKERS (CARP_HB_TG_X * CARP_HB_TG_Y)
#define CELL_BYTES (64u << 20)
#define BUF_BYTES  (CELL_BYTES / 2)
#define MAX_CELLS 16
#define CARP_BRIDGE_BYTES (4u * CARP_BRIDGE_WORDS)

int carp__ran_on_host;
int carp__user_main(void);

static hb_mc_device_t dev;
static jmp_buf exit_jb;
static int exit_code;

void carp__puts(const char *s) { fputs(s, stdout); fflush(stdout); }
void carp__abort(void) { exit_code = 1; longjmp(exit_jb, 1); }

/* ------------------------------------------------------------ cells */

typedef struct { uint32_t base, buf_next, run_next; } cell_t;
static cell_t cells[MAX_CELLS];
static int n_cells;

static void hb_check(int r, const char *what) {
    if (r != HB_MC_SUCCESS) {
        fprintf(stdout, "carp/hb: %s failed: %s\n", what, hb_mc_strerror(r));
        carp__abort();
    }
}

static cell_t *cell(int c) {
    if (c < 0 || c >= n_cells) { fprintf(stdout, "carp/hb: no cell %d\n", c); carp__abort(); }
    cell_t *k = &cells[c];
    if (!k->base) {
        hb_mc_eva_t eva;
        hb_check(hb_mc_device_pod_malloc(&dev, c, (uint32_t)(c + 1) * CELL_BYTES, &eva), "pod_malloc");
        k->base = (uint32_t)eva + (uint32_t)c * CELL_BYTES;
        k->buf_next = k->base;
        k->run_next = k->base + BUF_BYTES;
    }
    return k;
}

// The cell whose arena holds d.
static int cell_of(carp_dptr d) {
    for (int c = 0; c < n_cells; c++)
        if (cells[c].base && d - cells[c].base < CELL_BYTES) return c;
    fprintf(stdout, "carp/hb: 0x%08x is in no cell's arena\n", d);
    carp__abort();
}

int carp_cells(void) { return n_cells; }

/* ------------------------------------------------------------ buffers */

typedef struct { uint32_t d, bytes; void *host; } buffer;
static buffer bufs[256];
static int n_bufs;

carp_dptr carp_alloc_in(int c, uint32_t bytes) {
    cell_t *k = cell(c);
    uint32_t d = (k->buf_next + 127u) & ~127u;
    if (n_bufs == 256 || d + bytes > k->base + BUF_BYTES) {
        carp__puts("carp_alloc: out of buffer space\n");
        carp__abort();
    }
    k->buf_next = d + bytes;
    bufs[n_bufs++] = (buffer){ d, bytes, NULL };
    return d;
}
carp_dptr carp_alloc(uint32_t bytes) { return carp_alloc_in(0, bytes); }

static buffer *find(carp_dptr d) {
    for (int i = 0; i < n_bufs; i++)
        if (d >= bufs[i].d && d - bufs[i].d < bufs[i].bytes) return &bufs[i];
    return NULL;
}

static void dev_write(carp_dptr d, const void *src, uint32_t bytes) {
    if (bytes) hb_check(hb_mc_device_pod_memcpy_to_device(&dev, cell_of(d), d, src, bytes), "memcpy_to_device");
}
static void dev_read(void *dst, carp_dptr d, uint32_t bytes) {
    if (bytes) hb_check(hb_mc_device_pod_memcpy_to_host(&dev, cell_of(d), dst, d, bytes), "memcpy_to_host");
}

// carp_run_host's copy of a buffer, made on first use.
void *carp__host_ptr(carp_dptr d) {
    buffer *b = find(d);
    if (!b) { carp__puts("carp_ptr: not a carp_alloc address\n"); carp__abort(); }
    if (!b->host) {
        b->host = malloc(b->bytes ? b->bytes : 1);
        dev_read(b->host, b->d, b->bytes);
    }
    return (uint8_t *)b->host + (d - b->d);
}
void *carp_ptr(carp_dptr d) { return carp__host_ptr(d); }

void carp_write(carp_dptr d, const void *src, uint32_t bytes) {
    buffer *b = find(d);
    if (b && b->host) memcpy((uint8_t *)b->host + (d - b->d), src, bytes);
    dev_write(d, src, bytes);
}

void carp_read(void *dst, carp_dptr d, uint32_t bytes) {
    buffer *b = find(d);
    if (carp__ran_on_host && b && b->host) { memcpy(dst, (uint8_t *)b->host + (d - b->d), bytes); return; }
    dev_read(dst, d, bytes);
}

/* ------------------------------------------------------------ bridges */

// A queue whose producers and consumer are in different cells becomes a
// bridge (the tiles' bridges): in each producer cell p, the producers
// write a queue q_p in p's DRAM, and a send stage moves whole commits into a
// ring in the DMEM of a tile in the consumer's cell C; a recv stage in C
// moves them into q, in C's DRAM. Rings live in carp_bridge_arena
// (the tiles' main) and are named by global address {01, y[7], x[7], byte[16]}
// (bsg_manycore_arch.h:35-40), which reaches any tile from any cell.
static uint32_t arena_local;            // carp_bridge_arena's DMEM address
typedef struct { uint32_t next[64]; } arena_use;   // bytes used per tile
static arena_use arena[MAX_CELLS];
#define RING_BYTES (4u * (8u + CARP_RING_WORDS))

static void tile_xy(int c, int t, int *gx, int *gy) {
    const hb_mc_config_t *cfg = hb_mc_manycore_get_config(dev.mc);
    hb_mc_coordinate_t og = hb_mc_config_pod_vcore_origin(cfg, dev.pods[c].pod_coord);
    *gx = hb_mc_coordinate_get_x(og) + t % CARP_HB_TG_X;
    *gy = hb_mc_coordinate_get_y(og) + t / CARP_HB_TG_X;
}

static uint32_t global_addr(int gx, int gy, uint32_t local) {
    return (1u << 30) | ((uint32_t)gy << 23) | ((uint32_t)gx << 16) | (local & 0xffffu);
}
static hb_mc_npa_t global_npa(uint32_t a) {
    return hb_mc_npa_from_x_y((a >> 16) & 0x7f, (a >> 23) & 0x7f, a & 0xffffu);
}

// A ring in some tile of cell c, round robin, its header zeroed; 0 if no tile has room.
static uint32_t ring_new(int c) {
    static int rr[MAX_CELLS];
    for (int k = 0; k < CARP_HB_WORKERS; k++) {
        int t = (rr[c] + k) % CARP_HB_WORKERS;
        uint32_t off = arena[c].next[t];
        if (off + RING_BYTES <= CARP_BRIDGE_BYTES) {
            arena[c].next[t] = off + RING_BYTES;
            rr[c] = (t + 1) % CARP_HB_WORKERS;
            int gx, gy;
            tile_xy(c, t, &gx, &gy);
            uint32_t a = global_addr(gx, gy, arena_local + off);
            uint32_t hdr[8] = { 0 };
            hb_mc_npa_t npa = global_npa(a);
            hb_check(hb_mc_manycore_write_mem(dev.mc, &npa, hdr, sizeof hdr), "ring header write");
            return a;
        }
    }
    return 0;
}

/* ------------------------------------------------------------ runs */

static uint32_t run_alloc(int c, uint32_t bytes, uint32_t align) {
    cell_t *k = cell(c);
    uint32_t p = (k->run_next + align - 1) & ~(align - 1);
    if (p + bytes > k->base + CELL_BYTES) { carp__puts("carp_run: the graph doesn't fit in the run heap\n"); carp__abort(); }
    k->run_next = p + bytes;
    return p;
}

static carp_run_stats run_fail(carp_graph *g, const char *msg) {
    carp__fail(g, msg);
    return (carp_run_stats){ .error = (uint32_t)-1 };
}

// The queues and stage instances one run lays out: the graph's own, plus
// each bridge's q_p queues and send/recv stages.
typedef struct { uint32_t eva, cap, producers; int cell; } vqueue;
typedef struct { carp_desc_stage d; uint32_t state_bytes; const void *init; carp_stage *src; } vstage;

// Each run starts the run heaps over (the rings carp_start adds first, then the layout).
static void hb_reset_heaps(void) {
    for (int c = 0; c < n_cells; c++)
        if (cells[c].base) cells[c].run_next = cells[c].base + BUF_BYTES;
}

// The run being laid out or running: a descriptor per cell, and the pods launched.
static carp_desc hb_d[MAX_CELLS];
static uint32_t hb_desc_eva[MAX_CELLS];
static hb_mc_pod_id_t hb_podv[MAX_CELLS];
static int hb_npods;
static int hb_live;                     // a carp_start run's kernels are running (carp_cycles)

// Each cell that has stages gets a descriptor of its own stage instances
// (downstream first: sends, the graph's stages in order, recvs) and the
// whole queue table, of which it initializes the queues in its own DRAM.
// The kernels are enqueued, all cells to launch at once. Returns st with
// error set if g can't run.
static carp_run_stats hb_layout(carp_graph *g, carp_run_opts opts) {
    carp_run_stats st = { 0 };
    int order[CARP_MAX_STAGES];
    if (!carp__check(g) || !carp__order_stages(g, order)) {
        if (!g->error) carp__fail(g, "the graph has a cycle (R4: no progress guarantee)");
        st.error = (uint32_t)-1;
        return st;
    }
    if (opts.workers < 1 || opts.workers > CARP_HB_WORKERS) opts.workers = CARP_HB_WORKERS;
    g->ran_on_host = 0;
    carp__ran_on_host = 0;

    // Each queue lives in its consumers' cell (or, with none, its first producer's).
    int qcell[CARP_MAX_QUEUES], used[MAX_CELLS] = { 0 };
    int pc[CARP_MAX_QUEUES][MAX_CELLS];
    memset(pc, 0, sizeof pc);
    for (int q = 0; q < g->n_queues; q++) qcell[q] = -1;
    for (int i = 0; i < g->n_stages; i++) {
        carp_stage *s = &g->stages[i];
        if (s->cell >= n_cells) return run_fail(g, "carp_run: a stage is placed in a cell this machine lacks");
        used[s->cell] = 1;
        for (int j = 0; j < s->n_in; j++) {
            int q = s->in[j]->idx;
            if (qcell[q] >= 0 && qcell[q] != s->cell) return run_fail(g, "carp_run: a queue's consumers are in different cells");
            qcell[q] = s->cell;
        }
    }
    for (int i = 0; i < g->n_stages; i++) {
        carp_stage *s = &g->stages[i];
        for (int j = 0; j < s->n_out; j++) {
            int q = s->out[j]->idx;
            if (qcell[q] < 0) qcell[q] = s->cell;
            pc[q][s->cell]++;
            if (qcell[q] != s->cell && s->bound[j] > (int)CARP_BRIDGE_MAX_BATCH)
                return run_fail(g, "carp_run: a bound on a queue between cells is over CARP_BRIDGE_MAX_BATCH");
        }
    }
    for (int c = 0; c < n_cells; c++) {
        if (!used[c]) continue;
        (void)cell(c);                          // its arena, made on first use
        memset(&arena[c], 0, sizeof arena[c]);
    }

    // The queue table: the graph's queues, then one q_p per (bridged queue, producer cell).
    static vqueue vq[CARP_MAX_QUEUES];
    static vstage vs[MAX_CELLS][CARP_MAX_STAGES];
    static carp_send_state sends[CARP_MAX_QUEUES];
    static carp_recv_state recvs[CARP_MAX_QUEUES];
    int nvq = g->n_queues, nvs[MAX_CELLS] = { 0 }, nb = 0;
    int remap[CARP_MAX_QUEUES][MAX_CELLS];
    vstage recv_list[MAX_CELLS][CARP_MAX_STAGES];
    int nrecv[MAX_CELLS] = { 0 };
    for (int q = 0; q < g->n_queues; q++) {
        carp_queue *cq = &g->queues[q];
        int C = qcell[q] < 0 ? 0 : qcell[q], producers = pc[q][C];
        for (int p = 0; p < n_cells; p++) {
            remap[q][p] = q;
            if (p == C || !pc[q][p]) continue;
            if (opts.bulk) return run_fail(g, "carp_run: bulk mode can't run queues between cells");
            if (cq->cap < (int)CARP_BRIDGE_MAX_BATCH) return run_fail(g, "carp_run: a queue between cells needs a capacity of at least CARP_BRIDGE_MAX_BATCH");
            if (nvq == CARP_MAX_QUEUES) return run_fail(g, "carp_run: too many queues with the bridges' added");
            if (nvs[p] == CARP_MAX_STAGES || nrecv[C] == CARP_MAX_STAGES) return run_fail(g, "carp_run: too many stages in a cell with the bridges' added");
            uint32_t ring = ring_new(C);
            if (!ring) return run_fail(g, "carp_run: no tile memory left for a bridge ring");
            int qp = nvq++;
            vq[qp] = (vqueue){ 0, CARP_BRIDGE_MAX_BATCH, (uint32_t)pc[q][p], p };
            remap[q][p] = qp;
            producers++;
            sends[nb] = (carp_send_state){ ring, CARP_RING_WORDS, 0, 0 };
            recvs[nb] = (carp_recv_state){ ring, CARP_RING_WORDS, 0, 0 };
            vstage *sv = &vs[p][nvs[p]++];
            *sv = (vstage){ .d = { .kind = CARP_KIND_SEND, .n_in = 1, .in = { (uint32_t)qp } },
                            .state_bytes = sizeof sends[nb], .init = &sends[nb] };
            vstage *rv = &recv_list[C][nrecv[C]++];
            *rv = (vstage){ .d = { .kind = CARP_KIND_RECV, .n_out = 1, .out = { (uint32_t)q },
                                   .bound = { CARP_BRIDGE_MAX_BATCH } },
                            .state_bytes = sizeof recvs[nb], .init = &recvs[nb] };
            nb++;
            used[C] = used[p] = 1;
        }
        vq[q] = (vqueue){ 0, (uint32_t)cq->cap, (uint32_t)producers, C };
    }
    // The graph's stages, then the recvs, per cell.
    for (int i = 0; i < g->n_stages; i++) {
        carp_stage *s = &g->stages[order[i]];
        int c = s->cell;
        if (nvs[c] == CARP_MAX_STAGES) return run_fail(g, "carp_run: too many stages in a cell with the bridges' added");
        vstage *v = &vs[c][nvs[c]++];
        *v = (vstage){ .d = { .kind = (uint32_t)s->kind, .n_in = (uint32_t)s->n_in, .n_out = (uint32_t)s->n_out,
                              .batch = (uint32_t)s->batch },
                       .state_bytes = s->state_bytes, .init = s->init, .src = s };
        for (int j = 0; j < s->n_in; j++) v->d.in[j] = (uint32_t)s->in[j]->idx;
        for (int j = 0; j < s->n_out; j++) {
            v->d.out[j] = (uint32_t)remap[s->out[j]->idx][c];
            v->d.bound[j] = (uint32_t)s->bound[j];
        }
    }
    for (int c = 0; c < n_cells; c++)
        for (int k = 0; k < nrecv[c]; k++) {
            if (nvs[c] == CARP_MAX_STAGES) return run_fail(g, "carp_run: too many stages in a cell with the bridges' added");
            vs[c][nvs[c]++] = recv_list[c][k];
        }

    for (int q = 0; q < nvq; q++) vq[q].eva = run_alloc(vq[q].cell, carp_mpmc_bytes_rv32(vq[q].cap), 128);
    for (int q = 0; q < g->n_queues; q++) g->queues[q].eva = vq[q].eva;

    carp_desc *d = hb_d;
    uint32_t *desc_eva = hb_desc_eva;
    hb_mc_pod_id_t *podv = hb_podv;
    int npods = 0;
    for (int c = 0; c < n_cells; c++) {
        if (!used[c]) continue;
        carp_desc *dc = &d[c];
        memset(dc, 0, sizeof *dc);
        desc_eva[c] = run_alloc(c, sizeof *dc, 128);
        dc->magic = CARP_DESC_MAGIC;
        dc->n_queues = (uint32_t)nvq;
        dc->bulk = (uint32_t)opts.bulk;
        dc->workers = (uint32_t)opts.workers;
        dc->done_count = run_alloc(c, 32, 32);
        for (int q = 0; q < nvq; q++)
            dc->q[q] = (carp_desc_queue){ vq[q].eva, vq[q].cap, vq[q].producers, (uint32_t)(vq[q].cell == c) };
        for (int i = 0; i < nvs[c]; i++) {
            vstage *v = &vs[c][i];
            uint32_t eva = run_alloc(c, v->state_bytes ? v->state_bytes : 4, 128);
            if (v->src) v->src->state_eva = eva;
            dev_write(eva, v->init, v->state_bytes);
            dc->s[i] = v->d;
            dc->s[i].state = eva;
            if (v->src && v->src->coro) {  // its carp_coro (sp 0: not started) and stack
                carp_coro co = carp__coro_plan(v->src->kind);
                co.state = eva;
                co.stack = run_alloc(c, co.bytes, 128);
                dc->s[i].coro = run_alloc(c, CARP_CORO_BYTES, 32);
                dev_write(dc->s[i].coro, &co, sizeof co);
            }
        }
        dc->n_stages = (uint32_t)nvs[c];
        dc->rt_stages = run_alloc(c, CARP_RT_STAGE_BYTES * (nvs[c] ? nvs[c] : 1), 128);
        dev_write(desc_eva[c], dc, sizeof *dc);
        hb_mc_dimension_t grid = { .x = 1, .y = 1 }, tg = { .x = CARP_HB_TG_X, .y = CARP_HB_TG_Y };
        uint32_t argv[1] = { desc_eva[c] };
        hb_check(hb_mc_device_pod_kernel_enqueue(&dev, c, grid, tg, "carp_kernel", 1, argv), "kernel_enqueue");
        podv[npods++] = c;
    }

    hb_npods = npods;
    return st;
}

// After the kernels end: each cell's error and step count.
static void hb_collect(carp_run_stats *st) {
    for (int i = 0; i < hb_npods; i++) {
        int c = hb_podv[i];
        dev_read(&hb_d[c], hb_desc_eva[c], sizeof hb_d[c]);
        if (hb_d[c].error) st->error = hb_d[c].error;
        st->steps += hb_d[c].steps;
    }
}

carp_run_stats carp_run(carp_graph *g, carp_run_opts opts) {
    if (g->has_host) return carp_wait(carp_start(g, opts));
    hb_reset_heaps();
    carp_run_stats st = hb_layout(g, opts);
    if (st.error) return st;
    uint64_t c0 = carp_cycles();
    hb_check(hb_mc_device_podv_kernels_execute(&dev, hb_podv, hb_npods), "kernels_execute");
    st.cycles = carp_cycles() - c0;
    hb_collect(&st);
    return st;
}

/* ------------------------------------------------------------ the host stage */

// Host queues' rings in the DRAM of a cell, reached with packets through the
// network (hb_mc_manycore_eva_read/write), so coherent with the vcaches the
// tiles use. Host stores are posted: the fence waits until all are acked,
// so a ring's data lands before its tail.
static uint32_t hb_op_load(void *rt, uintptr_t a) { (void)rt; uint32_t v; dev_read(&v, (uint32_t)a, 4); return v; }
static void hb_op_store(void *rt, uintptr_t a, uint32_t v) { (void)rt; dev_write((uint32_t)a, &v, 4); }
static void hb_op_write(void *rt, uintptr_t a, const uint32_t *src, uint32_t n) { (void)rt; dev_write((uint32_t)a, src, 4u * n); }
static void hb_op_read(void *rt, uintptr_t a, uint32_t *dst, uint32_t n) { (void)rt; dev_read(dst, (uint32_t)a, 4u * n); }
static void hb_op_fence(void *rt) { (void)rt; hb_check(hb_mc_manycore_host_request_fence(dev.mc, -1), "host_request_fence"); }
static const carp__ring_ops hb_ops = { hb_op_load, hb_op_store, hb_op_write, hb_op_read, hb_op_fence };

// A host queue's ring goes in the cell of its stage on the device side: the
// recv stage of a queue the host feeds sits with the queue's consumers, the
// send stage of a queue the host reads with its first producer. A producer
// or consumer in another cell is then an ordinary bridge.
static uint32_t hb_ring_new(carp_queue *q, int fed, uint32_t words, int *cell_out) {
    carp_graph *g = q->g;
    int c = -1;
    for (int i = 0; i < g->n_user && c < 0; i++) {
        carp_stage *s = &g->stages[i];
        if (fed) { for (int j = 0; j < s->n_in; j++) if (s->in[j] == q) c = s->cell; }
        else     { for (int j = 0; j < s->n_out; j++) if (s->out[j] == q) c = s->cell; }
    }
    if (c < 0) c = 0;
    if (c >= n_cells) { carp__puts("carp_start: a stage is placed in a cell this machine lacks\n"); carp__abort(); }
    *cell_out = c;
    uint32_t r = run_alloc(c, 4u * (8u + words), 128);
    static const uint32_t zero[8];
    dev_write(r, zero, sizeof zero);
    return r;
}

typedef struct { uint64_t c0; } hb_run;

// The simulator runs only while the host talks to it: a poll evaluates the
// model (once, or up to CARP_HB_POLL_EVALS times when the host waits).
#ifndef CARP_HB_POLL_EVALS
#define CARP_HB_POLL_EVALS 256
#endif
static int hb_advance(struct carp__sess *S, int waiting) {
    (void)S;
    int done = 0;
    if (!hb_live) return 1;                     // carp_cycles saw the end
    hb_check(hb_mc_device_podv_kernels_poll(&dev, hb_podv, hb_npods, waiting ? CARP_HB_POLL_EVALS : 0, &done),
             "kernels_poll");
    if (done) hb_live = 0;
    return done;
}

static carp_run_stats hb_sess_finish(struct carp__sess *S) {
    hb_run *r = S->rt;
    carp_run_stats st = { 0 };
    st.cycles = carp_cycles() - r->c0;
    hb_collect(&st);
    free(r);
    carp__dev_teardown(S);
    return st;
}

carp_io *carp_start(carp_graph *g, carp_run_opts opts) {
    struct carp__sess *S = carp__sess_new(g);
    if (!carp__check(g)) carp__abort();
    hb_reset_heaps();
    carp__dev_setup(S, hb_ring_new);
    S->ops = &hb_ops;
    carp_run_stats st = hb_layout(g, opts);
    if (st.error) carp__abort();
    hb_run *r = calloc(1, sizeof *r);
    r->c0 = carp_cycles();
    hb_check(hb_mc_device_podv_kernels_start(&dev, hb_podv, hb_npods), "kernels_start");
    hb_live = 1;
    S->rt = r;
    S->advance = hb_advance;
    S->finish = hb_sess_finish;
    return &S->io;
}

void carp_state_read(carp_stage *s, void *dst, uint32_t bytes) {
    if (s->g->ran_on_host) { memcpy(dst, s->host_state, bytes); return; }
    dev_read(dst, s->state_eva, bytes);
}

uint32_t carp__hq_hwm(struct carp_hq *hq);
uint32_t carp_queue_hwm(carp_queue *q) {
    if (q->g->ran_on_host) return carp__hq_hwm(q->hq);
    uint32_t v;
    dev_read(&v, q->eva + CARP_MPMC_HWM_OFFSET, 4);
    return v;
}

void carp_stop(void) {}
void carp_print(const char *s) { carp__puts(s); }
void carp_print_u(uint64_t v) { printf("%llu", (unsigned long long)v); fflush(stdout); }
void carp_print_fix(uint64_t v, uint64_t d) {
    if (!d) d = 1;
    const uint64_t c = (v * 100 + d / 2) / d;    // as carp_bp_putfix
    printf("%llu.%02llu", (unsigned long long)(c / 100), (unsigned long long)(c % 100));
    fflush(stdout);
}
// Manycore clock cycles (the simulator's cycle counter). The simulator runs
// only while the host talks to it, so during a carp_start run reading the
// clock lets it go on one evaluation: a host that waits on carp_cycles
// (a stall) doesn't stop time.
uint64_t carp_cycles(void) {
    uint64_t t = 0;
    if (hb_live) {
        int done;
        hb_check(hb_mc_device_podv_kernels_poll(&dev, hb_podv, hb_npods, 0, &done), "kernels_poll");
        if (done) hb_live = 0;
    }
    hb_mc_manycore_get_cycle(dev.mc, &t);
    return t;
}
void carp_exit(int code) { exit_code = code ? 1 : 0; longjmp(exit_jb, 1); }

/* ------------------------------------------------------------ main */

static int carp_hb_main(int argc, char **argv) {
    struct arguments_path args = { NULL, NULL };
    int r = argp_parse(&argp_path, argc, argv, 0, 0, &args);
    if (r != HB_MC_SUCCESS) return r;
    r = hb_mc_device_init(&dev, args.name, HB_MC_DEVICE_ID);
    if (r != HB_MC_SUCCESS) return r;
    n_cells = dev.num_pods < MAX_CELLS ? dev.num_pods : MAX_CELLS;
    if (setjmp(exit_jb) == 0) {
        hb_mc_pod_id_t pod;
        hb_mc_device_foreach_pod_id(&dev, pod)
            hb_check(hb_mc_device_pod_program_init(&dev, pod, args.path), "program_init");
        unsigned char *bin;
        size_t sz;
        hb_mc_eva_t eva;
        hb_check(hb_mc_loader_read_program_file(args.path, &bin, &sz), "read_program_file");
        hb_check(hb_mc_loader_symbol_to_eva(bin, sz, "carp_bridge_arena", &eva), "symbol carp_bridge_arena");
        arena_local = (uint32_t)eva;
        free(bin);
        exit_code = carp__user_main() ? 1 : 0;
    }
    hb_mc_pod_id_t pod;
    hb_mc_device_foreach_pod_id(&dev, pod)
        if (hb_mc_device_pod_program_finish(&dev, pod) != HB_MC_SUCCESS) exit_code = 1;
    if (hb_mc_device_finish(&dev) != HB_MC_SUCCESS) exit_code = 1;
    return exit_code ? HB_MC_FAIL : HB_MC_SUCCESS;
}

declare_program_main("carp", carp_hb_main);
#else
#error "carp.h: no host platform (CARP_PLATFORM_BP, _X86 or _HB)"
#endif

#endif /* a host */
#endif /* CARP_IMPLEMENTATION */
