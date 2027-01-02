/*
 * koibl.h - koibl, in one file.
 *
 * koibl runs graphs of stages joined by bounded queues on a HammerBlade
 * manycore (docs/planning/overview.md). A program is one C file: its stage
 * functions run on the tiles, and its main() runs on a host (BlackParrot
 * on the board, x86 on the workstation or over cuda-lite) and builds and
 * runs the graph.
 *
 * Include this header in every koibl program. koiblcc (koibl/driver/koiblcc)
 * reads each program twice:
 *   - by the device pass (__KOIBL_DEVICE__ under Clang, for the tiles), where
 *     the keywords are annotations the koibl plugin (koibl/plugin) checks, and
 *     where host-only code is blanked out;
 *   - by the host pass, where the keywords are plain C.
 *
 * Keywords:
 *   __stage__   a stage function: void f(State *s, koibl_io *io), run as a
 *               coroutine until it returns (milestone6.md)
 *   __device__  a mutable global with one copy per tile (per worker thread
 *               on x86)
 *   __host__    host only (the plugin rejects calls from device code)
 *
 * This one file is the whole of koibl's C side: the public API (stages,
 * queues, the graph, ordered queues), the tiles' primitives and queues,
 * and, after KOIBL_IMPLEMENTATION, the runtime for every platform. Programs
 * just include it. koiblcc compiles the implementation itself, once per
 * target, from koibl/koibl.c, and links it, so programs never define
 * KOIBL_IMPLEMENTATION.
 *
 * Platforms (chosen from the target; koiblcc defines KOIBL_PLATFORM_HB):
 *   tiles                RV32 (__riscv_xlen == 32): the worker loop, the
 *                        blocking stages' coroutines, the tiles' main
 *   KOIBL_PLATFORM_BP     RV64, bare metal: BlackParrot drives the board's tiles
 *   KOIBL_PLATFORM_CPU    any other host (x86-64, AArch64, ...): the CPU backend
 *                        (the tiles' worker loop and queues on threads),
 *                        koibl_run_host one thread
 *   KOIBL_PLATFORM_HB     a host with the HammerBlade backend too (KOIBL_WITH_HB:
 *                        cuda-lite, on the ARM or in simulation); koibl_api
 *                        picks the backend when the program runs
 *
 * Backends (milestone12.md): koibl_api, after koivg's kvg_api. A host
 * program runs its graphs on the current api's backend: cpu (threads), hb
 * (the tiles through cuda-lite) or bp (BlackParrot's tiles, its only one).
 * A program that never names an api gets a default one on first use:
 * options.backend, else KOIBL_BACKEND=cpu|hb|bp (no fallback), else hb if
 * it starts, else cpu. koibl_api_init/_alloc make others, koibl_set_api
 * makes one current on this thread, koibl_get_backend says which ran. One
 * hb api at a time per process. Also: KOIBL_DEBUG=1 says why a backend was
 * passed over; KOIBL_HB_KERNEL is the kernel when options.hb_kernel is 0
 * (else the program's argv[1]).
 *
 * Other macros:
 *   KOIBL_CUDA            tiles: the run is a cuda-lite kernel (koibl_kernel),
 *                        with bridges between cells
 *   KOIBL_STATS           queues keep a high-water mark
 *   KOIBL_IMPL_WORKER, KOIBL_IMPL_BRIDGE, KOIBL_IMPL_MAIN
 *                        tiles: compile only those parts of the
 *                        implementation (default: all). koiblcc builds them
 *                        as separate objects so the link order keeps the
 *                        worker loop and the stages apart in the 4 KB
 *                        I-cache (bringup.md B18)
 *
 * Contents:
 *   public:          platform, keywords, descriptor, tile primitives, queues,
 *                    the stage API (tiles, host), shared words, the host API,
 *                    ordered queues, BlackParrot helpers
 *   implementation:  tiles (worker, bridges, main); host (graph,
 *                    koibl_run_host, coroutines); BlackParrot; x86 (buffers,
 *                    the CPU runtime); cuda-lite (several cells)
 */
#ifndef KOIBL_H
#define KOIBL_H

/* ================================================================
 * Platform
 * ================================================================ */
#if defined(__riscv_xlen) && __riscv_xlen == 32
#  define KOIBL__TILE 1
#elif defined(__riscv_xlen) && __riscv_xlen == 64 && !defined(__linux__) && !defined(KOIBL_PLATFORM_HB)
#  ifndef KOIBL_PLATFORM_BP
#    define KOIBL_PLATFORM_BP 1    // BlackParrot, bare metal
#  endif
#else
#  ifndef KOIBL_PLATFORM_CPU
#    define KOIBL_PLATFORM_CPU 1   // any other host: x86-64, aarch64, macOS, RISC-V Linux, ...
#  endif
// KOIBL_PLATFORM_HB (koiblcc --cuda/--hb, hb-arm.sh) adds the HammerBlade
// backend beside the CPU one (milestone12.md).
#  if defined(KOIBL_PLATFORM_HB) && !defined(KOIBL_WITH_HB)
#    define KOIBL_WITH_HB 1
#  endif
#endif
// A hosted platform (an OS with threads): the CPU runtime, and cuda-lite's
// x86 host (KOIBL_PLATFORM_HB).
#if !defined(KOIBL__TILE) && !defined(KOIBL_PLATFORM_BP)
#  define KOIBL__HOSTED 1
#endif
// The CPU runtime runs the tiles' queues on threads: their primitives
// become compiler atomics (KOIBL_CPU, below)
#if defined(KOIBL_IMPLEMENTATION) && defined(KOIBL_PLATFORM_CPU)
#  ifndef _GNU_SOURCE
#    define _GNU_SOURCE 1          // pthread_timedjoin_np
#  endif
#  define KOIBL_CPU 1
#  ifndef KOIBL_STATS
#    define KOIBL_STATS 1
#  endif
#endif

#include <stddef.h>
#include <stdint.h>

/* ================================================================
 * Keywords
 * In the plugin pass (__KOIBL_DEVICE__ under Clang) they become
 * annotations the plugin reads; otherwise they disappear.
 * ================================================================ */
#if defined(__KOIBL_DEVICE__) && defined(__clang__)
#define __stage__  __attribute__((annotate("koibl_stage")))
#define __host__   __attribute__((annotate("koibl_host")))
#define __device__ __attribute__((annotate("koibl_device")))
#elif defined(KOIBL__HOSTED)
// A host: koibl_run's CPU runtime runs each worker on its own thread, so a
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

#define KOIBL_DESC_MAGIC 0xca4b0007u
#define KOIBL_STAGE_IO 4             // inputs or outputs per stage (the worker loop's KOIBL_LOCAL_IO)
#define KOIBL_TILES 4
#define KOIBL_BRIDGE_WORDS 256      // koibl_kernel's DMEM arena for bridge rings between cells (milestone4.md 4.3)
#define KOIBL_OUT_BUF_WORDS 128      // the worker's output buffer: a stage's outputs share it evenly (KOIBL_BUF_WORDS)
#define KOIBL__SHARE(n_out) (KOIBL_OUT_BUF_WORDS / ((n_out) > 1 ? (n_out) : 1))

// Sizes of device structs the host allocates (checked on the device side
// with _Static_assert in the tiles' main).
#define KOIBL_RT_STAGE_BYTES 224u    // koibl_rt_stage
#define KOIBL_MPMC_HEADER_BYTES 224u // koibl_mpmc before slot[]
#define KOIBL_MPMC_HWM_OFFSET 160u   // koibl_mpmc.hwm
#define koibl_mpmc_bytes_rv32(cap) (KOIBL_MPMC_HEADER_BYTES + 8u * (uint32_t)(cap))
// -DKOIBL_HWCTX, after the slots: which producers wait for room (a bit each),
// three words per producer, then room for the items each waits with: so many
// buffer-fulls (koibl__wait_frames), each KOIBL__FRAME_HEAD words and the items
// (koibl__hand_out).
#define KOIBL__ROUND_WORDS(producers) (((uint32_t)(producers) + 31u) / 32u + 3u * (uint32_t)(producers))
#define KOIBL__WAIT_FRAMES_MAX 15u
#define KOIBL__WAIT_ITEMS_MAX 511u
#define KOIBL__FRAME_HEAD 5u
// How many buffer-fulls of a producer may wait beside a full queue: as many
// as hold want items (koibl_queue_wait_items; 0: one). full: its output's
// share of the buffer. For the host, which makes the room, and tile 0's
// setup, which shares it out.
static inline uint32_t koibl__wait_frames(uint32_t want, uint32_t full) {
    uint32_t n = 1;
    while (n * full < want && n < KOIBL__WAIT_FRAMES_MAX && (n + 1u) * full <= KOIBL__WAIT_ITEMS_MAX) n++;
    return n;
}
// A cell's control block (koibl_desc.done_count; milestone14.md P5), in
// 32-byte lines. Line w (one per 32 stages, KOIBL__CTL_W): word 0 the done
// count (line 0), then stages 32w..32w+31's ready, waiting, polled and
// batched masks. Line KOIBL__CTL_W: -DKOIBL_READY_STATS's counters. Then
// each worker tile's words of the stages its tile rectangles allow (tile t:
// KOIBL__CTL_W words from word 8 (KOIBL__CTL_W + 1) + t KOIBL__CTL_W).
#define KOIBL__CTL_W(n) ((n) > 32 ? ((uint32_t)(n) + 31u) / 32u : 1u)
// -DKOIBL_HWSCHED (milestone15.md H2): word 2 of each line is the home's
// running word, the waiting mask moves to word 5, and line 0's word 6 is the
// units' summary.
// -DKOIBL_HWCTX: the version for our HammerBlade (rtl/koibl_ctx: eight
// hardware contexts a tile and eight queue counters, lanes, a context;
// docs/research/r19-one-cycle-scheduling.md, design D). Without it, koibl
// runs on the stock machine. Each blocking stage gets a home, one context of
// one tile (1-7), while contexts and tile memory last, and a wait there is
// one instruction: the hardware runs the tile's first context whose lanes
// are ready. In a cell with more such stages than tiles, a tile with nothing
// to run takes a waiting stage's next steps from another tile, if the
// stage's tile rectangle allows it (ctx_run_away). A queue with one consumer
// instance, all of whose ends are such stages, has no counts in DRAM: each
// producer has a ring of its own and a lane at each end (items at the
// consumer, room at the producer). The rings are in the consumer's tile memory, or in the
// koibl_mpmc's slots when they don't fit, and hold the queue's capacity
// between them; a queue between cells needs no bridge then. The host decides
// all this (hctx_plan; in its environment KOIBL_HWCTX_MAP=1 prints it,
// KOIBL_HWCTX_NONE=1 leaves every stage to the workers, KOIBL_HWCTX_NOSTEAL=1
// keeps every stage on its tile, and KOIBL_HWCTX_DUMP=SECONDS prints the
// contexts of a run that hangs).
// koibl_queue_hwm of such a queue is 0 without -DKOIBL_HWCTX_HWM (it costs
// a few instructions a commit), and always between cells. Other queues
// stay koibl_mpmcs; lane 7, the stage's bell, stands for them: who
// changes such a queue rings the bells of the stages that may go on. When
// such a queue is full, its producers take turns (koibl__hand_out), and what
// its producers emit next waits beside the queue meanwhile. Two things
// a program can see of that: beside a full queue up to a buffer-full of each
// producer's items may wait (koibl_queue_wait_items), on top of its capacity,
// and what a producer emitted to one queue may be there before what it
// emitted to another one earlier. The remaining stages (bridges, host queues, step functions, bulk runs) run on
// the vanilla worker, in context 0.
#ifdef KOIBL_HWCTX
#if defined(KOIBL_HWSCHED) || defined(KOIBL_RERUN) || defined(KOIBL_SPMC)
#error "KOIBL_HWCTX: not with KOIBL_HWSCHED, KOIBL_RERUN or KOIBL_SPMC"
#endif
#if defined(__riscv_xlen) && __riscv_xlen == 32 && !defined(KOIBL_CUDA)
#error "KOIBL_HWCTX: cuda-lite kernels only (koiblcc --cuda)"
#endif
#define KOIBL__CTX_TILES 8u          // tiles of a cell with homes (koibl_mpmc.bell_c: a bit per context)
// Tile memory for contexts goes from the end of the program's data to here;
// above is context 0's stack (cuda-lite's from 0xffc: main, koibl_kernel,
// the worker). A word there tells whether it grew too far (KOIBL_ERR_CTX_STACK).
#define KOIBL__CTX_MEM_HI ((0xffcu - 576u) & ~15u)
#define KOIBL_ERR_CTX_STACK 6        // context 0's stack ran into the contexts' memory
#define KOIBL__BELL 7                // a context's lane for its koibl_mpmc ports
#define KOIBL__LANE_EPA 0x8400u      // lane i's word in a tile
#define KOIBL__LANE_CLOSE 0x80000000u
#define KOIBL__STEAL_EPA 0x8500u     // a load takes one of a tile's lendable contexts; a store at + 32 + 4 * context gives it back
#define KOIBL__CSRW(csr, v) __asm__ __volatile__("csrw " #csr ", %0" :: "rK"(v) : "memory")
#define KOIBL__CSRR(csr) ({ uint32_t v_; __asm__ __volatile__("csrr %0, " #csr : "=r"(v_) :: "memory"); v_; })
// The wait, and the context switch: until one of the lanes in bits 0-7 and
// all of those in bits 8-15 are ready; 0: a turn for every ready context.
#define KOIBL__CTX_WAIT(m) KOIBL__CSRW(0x7d0, (uint32_t)(m))
// A context's memory: its koibl_io with its n_out outputs, then a
// koibl_lane_sub for each producer of its inputs (the host lays it out;
// the tiles check the sizes).
#ifdef KOIBL_DEBUG_HANDLES
#define KOIBL__CTX_IO_BASE 136u
#else
#define KOIBL__CTX_IO_BASE 132u
#endif
#define KOIBL__CTX_OUT_BYTES 36u
#define KOIBL__CTX_SUB_BYTES 16u
#define KOIBL__CTX_IO_BYTES(n_out) ((KOIBL__CTX_IO_BASE + (uint32_t)(n_out) * KOIBL__CTX_OUT_BYTES + 15u) & ~15u)
// What the host decides for a stage (koibl_desc.ctx_homes: one per stage of
// the cell, in its order). By lane: the ring (in this stage's tile memory
// below 0x1000, in another tile's by global address, or in DRAM) and its
// size - 1, the other end's lane (its number if on the same tile, else the
// global address of its word), the port (an output: | 8), and an input's
// koibl_lane_sub.
typedef struct { uint32_t ring, mask, peer, port, sub; } koibl_ctx_lane;
typedef struct {
    uint32_t home;                   // 0: the workers run it; 256 | tile << 3 | context
    uint32_t mem, bytes;             // its context's memory, in that tile
    uint32_t n_lanes;                // from lane 0
    koibl_ctx_lane lane[KOIBL__BELL];
    uint32_t share;                  // the tiles that may run its steps too (CSR 0x7d8, in the tile group), or 0
} koibl_ctx_home;
// Cells with lanes between them wait for each other before anything runs
// (koibl_desc.ctx_sync; 0: none): each stores seq to flag[] of the others,
// the word of koibl_ctx_met in their tile 0 that is its own.
typedef struct { uint32_t n, seq, wait, flag[16]; } koibl_ctx_sync;   // wait: a bit for each cell to wait for
#endif
#ifdef KOIBL_HWSCHED
#ifdef KOIBL_RERUN
#error "KOIBL_HWSCHED: no KOIBL_RERUN (it reads the ready words)"
#endif
#define KOIBL__WAITW 5
#define KOIBL__SUMW 6
#else
#define KOIBL__WAITW 2
#endif
#define KOIBL__CTL_BYTES(n, workers) ((32u * (KOIBL__CTL_W(n) + 1u) + 4u * (uint32_t)(workers) * KOIBL__CTL_W(n) + 31u) & ~31u)

typedef struct {
    uint32_t eva;          // koibl_mpmc in DRAM
    uint32_t cap;
    uint32_t producers;    // stages that output to it
    uint32_t init;         // bit 0: tile 0's setup initializes it (a koibl_mpmc);
                           // bits 8-11: its kind here (KOIBL_DESC_*); an spsc
                           // side's eva is its koibl_spsc, which the host wrote;
                           // -DKOIBL_HWCTX: bit 2: its slots keep the group
                           // marks (koibl_mpmc.marks); bits 12-20:
                           // koibl__wait_frames' want
} koibl_desc_queue;
#define KOIBL_DESC_KIND(init) ((init) >> 8 & 15u)
#define KOIBL_DESC_SPSC 1u         // an spsc ring's side in this cell (milestone11.md 4.2)
#define KOIBL_DESC_SPMC 2u         // -DKOIBL_SPMC: a koibl_mpmc with one producer instance,
                                   // whose output writes in place (milestone11.md 4.12); its
                                   // consumers read it as an mpmc
#ifndef KOIBL_SPMC_AUTO             // 0: the host makes no queue spmc (for measuring the macro's code alone)
#define KOIBL_SPMC_AUTO 1
#endif

typedef struct {
    uint32_t kind;         // index into the tiles' koibl__kinds[]
    uint32_t state;        // State in DRAM
    uint32_t n_in, n_out;
    uint32_t in[KOIBL_STAGE_IO], out[KOIBL_STAGE_IO];   // queue indices
    uint32_t bound[KOIBL_STAGE_IO];
    uint32_t batch;
    uint32_t coro;         // a blocking stage: its koibl_coro in DRAM; 0: a step function
    uint32_t tiles;        // the tiles of its cell that may run it: x | y << 8 | w << 16 | h << 24 (0: all)
} koibl_desc_stage;
// koibl_desc_stage.tiles from a rectangle (w 0: all).
#define KOIBL__TILES_WORD(r) ((r).w > 0 ? (uint32_t)(r).x | (uint32_t)(r).y << 8 | (uint32_t)(r).w << 16 | (uint32_t)(r).h << 24 : 0u)

// A blocking stage instance (milestone6.md): it runs as a coroutine, and a
// step resumes it until it waits. Two kinds of stack:
//   KOIBL_CORO_DMEM_MODE  it runs on the tile's coroutine area in DMEM (the
//       same address on every tile); when it waits, the area's live part is
//       copied to `stack` in DRAM, and copied back when another tile, or
//       another stage, has used the area since. For stages whose depth fits.
//   KOIBL_CORO_DRAM_MODE  it runs on `stack` in DRAM, and stays there.
// The host lays this out with the stack; sp 0 means not started.
typedef struct {
    uint32_t state;        // the instance's State
    uint32_t stack, bytes; // its stack (DRAM mode) or save area (DMEM mode)
    uint32_t fn;           // the tiles' stage function (tile 0's setup writes it)
    uint32_t mode;
    uint32_t sp;           // its stack pointer while it waits; 0 not started
    uint32_t gen;          // DMEM mode: times it has waited (which copy is current)
    uint32_t dbg_gen;      // -DKOIBL_DEBUG_HANDLES: its waits and mid-step commits
                           // (koibl_io.gen while it runs, wherever it runs)
} koibl_coro;
#define KOIBL_CORO_BYTES 32u
#define KOIBL_CORO_DRAM_MODE 0u
#define KOIBL_CORO_DMEM_MODE 1u
// The tiles' coroutine area in DMEM, bytes: 0, none (the default), so every
// blocking stage runs in DRAM mode, which measured faster (milestone6.md:
// a wait in DMEM mode copies the live stack out, and that costs more than
// the DRAM locals save). -DKOIBL_CORO_DMEM=1024 gives DMEM mode to the
// stages whose need fits.
#ifndef KOIBL_CORO_DMEM
#define KOIBL_CORO_DMEM 0u
#endif
#define KOIBL_CORO_STACK 8192u       // a blocking stage's need when koiblcc has no depth for it

typedef struct {
    uint32_t magic;
    uint32_t n_stages, n_queues;
    uint32_t bulk, workers;
    uint32_t rt_stages;    // koibl_rt_stage[n_stages] (tile 0 fills it)
    uint32_t done_count;   // the cell's control block (KOIBL__CTL_BYTES): the done
                           // count and the ready masks (milestone14.md P5)
    uint32_t steps;        // steps run, summed by the workers
    uint32_t error;        // koibl_kernel (cuda-lite): 0, or KOIBL_ERR_*
    uint32_t stack_heap, stack_heap_bytes;  // the blocking stages' stacks (the host sizes it, tile 0 fills it)
    uint32_t stack_need;   // KOIBL_ERR_STACKS: the bytes the stages needed
    uint32_t q;            // koibl_desc_queue[n_queues], in DRAM
    uint32_t s;            // koibl_desc_stage[n_stages], downstream first, in DRAM
#ifdef KOIBL_HWCTX
    uint32_t ctx_homes, ctx_sync;   // koibl_ctx_home[n_stages], and a koibl_ctx_sync or 0
    uint32_t ctx_steal;             // the tiles that look for other tiles' stages to run, or 0
#else
    uint32_t _pad3[3];
#endif
} koibl_desc;

// Bridges between cells (the tiles' bridges, below): stage kinds the host inserts, and
// their States.
#define KOIBL_KIND_SEND 0x8000u    // a host queue's send (to the host): koibl__copy, input 0 to the ring; State: its koibl_spsc
#define KOIBL_KIND_RECV 0x8001u    // a host queue's recv (from the host): koibl__copy, the ring to output 0; State: its koibl_spsc
#define KOIBL_KIND_COPY 0x8002u    // a bridge's send or recv: koibl__copy, input 0 to output 0
#ifndef KOIBL_HOST_RING_WORDS
#define KOIBL_HOST_RING_WORDS 1024  // a host queue's ring in DRAM (milestone7.md 4.2)
#endif
#define KOIBL_BRIDGE_MAX_BATCH KOIBL_OUT_BUF_WORDS   // a frame is at most this many items: the copying stages' buffer
#ifndef KOIBL_BRIDGE_DIRECT
#define KOIBL_BRIDGE_DIRECT 3       // a single-instance producer (1) or consumer (2) uses the ring itself (no send or recv, milestone11.md P3)
#endif
#ifndef KOIBL_BRIDGE_SPILL
#define KOIBL_BRIDGE_SPILL 1        // a direct producer (KOIBL_BRIDGE_DIRECT & 1) spills to its own DRAM when the ring is full (milestone11.md 4.14)
#endif
#ifndef KOIBL_BRIDGE_SPILL_WORDS
#define KOIBL_BRIDGE_SPILL_WORDS 1024u   // its overflow ring's data words (at least two frames)
#endif
#ifndef KOIBL_HOST_DIRECT
#define KOIBL_HOST_DIRECT 3         // the same for host queues (milestone11.md 4.13): a producer to the host (1), a consumer from it (2)
#endif
#ifndef KOIBL_BRIDGE_QP_CAP
#define KOIBL_BRIDGE_QP_CAP 0       // q_p's capacity, a power of two; 0: koibl chooses (hb_layout)
#endif

// The ring's tail word: the position, and in the top bit whether the producer
// has closed it. Positions run modulo 2 * size, so they never reach that bit.
#define KOIBL_TAIL_CLOSED 0x80000000u
#define KOIBL_TAIL_POS(w) ((uint32_t)(w) & ~KOIBL_TAIL_CLOSED)

// An spsc queue's side (milestone11.md 4.2), in its own cell's DRAM; only the
// stage instance that claims it touches pos and aux. The ring (a bridge ring:
// R_TAIL, R_HEAD, then size data words) is in a tile's DMEM, named by global
// address; a frame of n items takes n + 1 words, modulo size.
typedef struct koibl_spsc {
    uint32_t ring;         // global address of the ring's header
    uint32_t size;         // its data words (the queue's capacity, with length words)
    uint32_t pos;          // producer: the tail; consumer: the current frame's start
    uint32_t aux;          // producer: the head last read; consumer: items taken from the current frame
#ifdef KOIBL_HWCTX
    uint32_t marks;        // 1: frames say which items belong together (koibl__copy)
#endif
} koibl_spsc;
#ifdef KOIBL_HWCTX
#define KOIBL_SPSC_BYTES 20u
#else
#define KOIBL_SPSC_BYTES 16u
#endif
// A direct producer's side of a bridge ring that spills (milestone11.md 4.5,
// 4.14): the ring's side, then the producer's side of an overflow ring in
// its own cell's DRAM, and the items in the overflow not yet in the ring.
// The producer writes the ring only while count is 0; a drain stage
// (koibl__copy) moves the overflow into the ring, and only it writes the
// ring while count is above 0.
typedef struct koibl_spill {
    koibl_spsc c;          // first: a koibl_spsc * to it is the ring's side
    koibl_spsc ovf;
    volatile int count;
#ifdef KOIBL_HWCTX
    int _pad[1];
#else
    int _pad[3];
#endif
} koibl_spill;
#define KOIBL_SPILL_BYTES 48u
#define KOIBL_DESC_SPILL 3u        // the producer's port of a ring that spills (KOIBL_KIND_SPILL)
#define KOIBL_DESC_DRAIN 5u        // the drain's port into that ring (KOIBL_KIND_DRAIN)

// The tiles' mailbox (koibl_mbox, in each tile's memory), at a fixed
// address: koiblcc's linker script (koibl/driver/koibl-tile.ld) places it
// right after crt.S's interrupt table, so a host needs nothing from the
// tile build to launch it (milestone8.md 4.2). A tile program linked some
// other way (tests/*/Makefile's bench.mk builds, with their own bsg_link.ld)
// has it elsewhere: its host passes -DKOIBL_MBOX_ADDR (scripts/hb-bench.sh).
#ifndef KOIBL_MBOX_ADDR
#define KOIBL_MBOX_ADDR 0x10u
#endif
#define KOIBL_MB_GO     0   // sequence number; BlackParrot writes it last; < 0 stops
#define KOIBL_MB_DESC   1   // koibl_desc address
#define KOIBL_MB_DONE   2   // tile 0: the sequence number when the run is over
#define KOIBL_MB_ERROR  3   // tile 0: 0, or an error code
#define KOIBL_MB_WORDS  8

#define KOIBL_ERR_MAGIC 1
#define KOIBL_ERR_KIND  2
#define KOIBL_ERR_STACKS 3  // the stack heap is too small (koibl_desc.stack_need has the bytes)
#define KOIBL_ERR_HANDLE 4  // -DKOIBL_DEBUG_HANDLES: a stage used a span after a wait (koibl_out_wrote)
#define KOIBL_ERR_TILES  5  // a stage's tile rectangle holds no worker tile (koibl_proto_tiles, koibl_run_opts.workers)

typedef uint32_t koibl_dptr;    // a manycore address (DRAM or tile memory)

// A step's status (both sides): KOIBL_CONTINUE, run me again; KOIBL_DONE, I'm
// finished (after flushing on io->final); KOIBL_BLOCKED, I made no progress
// (popped nothing, emitted nothing): the worker keeps scanning instead of
// counting it as a step (milestone3.md 4.5). A stage that waits for one
// input in particular, as an ordered merge does, returns KOIBL_BLOCKED.
typedef enum { KOIBL_CONTINUE = 0, KOIBL_DONE = 1, KOIBL_BLOCKED = 2 } koibl_status;
// A blocking stage's pending word: 0 waits for any input, 1 after
// koibl_yield, 2 + i for input i, KOIBL__WAIT_WORD for a word to change
// (koibl_yield_on), KOIBL__WAIT_ROOM(o, n) for room for n items on output o.
// (A worker's stage with KOIBL_HWCTX: 1 for room too.)
#define KOIBL__WAIT_WORD (-2)
#define KOIBL__ROOM 0x4000
#define KOIBL__WAIT_ROOM(o, n) (KOIBL__ROOM | (o) << 8 | (n))
#define KOIBL__ROOM_O(p) ((p) >> 8 & 15)
#define KOIBL__ROOM_N(p) ((p) & 255)

#if defined(KOIBL__TILE) || defined(KOIBL_CPU)
/* ================================================================
 * Tile primitives (docs/research/r3-tile-execution-model.md)
 * ================================================================ */
// Tile primitives for the koibl device runtime (docs/research/r3-tile-execution-model.md).
// All have a "memory" clobber so the compiler keeps them in program order
// with ordinary loads and stores.

#ifndef KOIBL_CPU
#include "bsg_manycore.h"
#endif

// DRAM addresses have bit 31 set. A 32-byte line goes to vcache
// (addr >> 5) & 3: 0 north x0, 1 north x1, 2 south x0, 3 south x1
// (bsg_manycore_dram_hash_function.sv, IPOLY off).
#define KOIBL_LINE_BYTES 32u
#define KOIBL_NUM_BANKS 4u
#define koibl_bank_of(addr) ((((uintptr_t)(addr)) >> 5) & 3u)

// Scratch DRAM that no program image uses: the top half of the manycore's
// 16 MB data region (0x81000000-0x82000000); BlackParrot starts at 0x82000000.
#define KOIBL_HEAP_BASE 0x81800000u
#define KOIBL_HEAP_BYTES 0x00800000u

#ifdef KOIBL_CPU
// The CPU runtime (x86, below) runs these queues on
// pthreads: the same operations as compiler atomics, every one sequentially
// consistent (the tiles' amo* and fence are no weaker in what koibl relies on).
static inline int koibl_amoadd(volatile int *p, int v) { return __atomic_fetch_add(p, v, __ATOMIC_SEQ_CST); }
static inline int koibl_amoswap(volatile int *p, int v) { return __atomic_exchange_n(p, v, __ATOMIC_SEQ_CST); }
static inline int koibl_amoor(volatile int *p, int v) { return __atomic_fetch_or(p, v, __ATOMIC_SEQ_CST); }
static inline void koibl_fence(void) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
static inline int koibl_wait_change(volatile int *p, int old) {
    int v;
    while ((v = *p) == old) { }
    return v;
}
#else
static inline int koibl_amoadd(volatile int *p, int v) {
    int r;
    __asm__ __volatile__("amoadd.w %0, %2, 0(%1)" : "=r"(r) : "r"(p), "r"(v) : "memory");
    return r;
}
static inline int koibl_amoswap(volatile int *p, int v) {
    int r;
    __asm__ __volatile__("amoswap.w %0, %2, 0(%1)" : "=r"(r) : "r"(p), "r"(v) : "memory");
    return r;
}
static inline int koibl_amoor(volatile int *p, int v) {
    int r;
    __asm__ __volatile__("amoor.w %0, %2, 0(%1)" : "=r"(r) : "r"(p), "r"(v) : "memory");
    return r;
}
// Waits until every outstanding remote request is acknowledged (vanilla_core.sv:1416).
static inline void koibl_fence(void) { __asm__ __volatile__("fence" ::: "memory"); }

// Sleep until *p (in this tile's own memory) != old; returns the new value.
// lr.w sets a reservation; lr.w.aq stalls until a remote store breaks it
// (bsg_cuda_lite_runtime.h:81-86 uses the same pair).
static inline int koibl_wait_change(volatile int *p, int old) {
    int v;
    for (;;) {
        __asm__ __volatile__("lr.w %0, 0(%1)" : "=r"(v) : "r"(p) : "memory");
        if (v != old) return v;
        __asm__ __volatile__("lr.w.aq %0, 0(%1)" : "=r"(v) : "r"(p) : "memory");
        if (v != old) return v;
    }
}

#endif  // KOIBL_CPU

// A pointer to word `local` in tile (x, y)'s memory, from any tile.
#define koibl_tile_ptr(x, y, local) ((volatile int *)bsg_remote_ptr((x), (y), (local)))

/* ================================================================
 * Queues (docs/research/r5-queues.md)
 * ================================================================ */
// koibl queues (docs/research/r5-queues.md). Header-only so every call inlines.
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
#define KOIBL_RING_DECLARE(name, cap) \
    struct { volatile int tail; volatile int data[(cap)]; } name

typedef struct {
    volatile int *rtail;      // consumer's tail word, remote
    volatile int *rdata;      // consumer's data[0], remote
    volatile int *head;       // this tile's copy of the consumer's head (consumer writes it)
    int tail, cap, fence;
} koibl_ring_prod;

typedef struct {
    volatile int *tail;       // local
    volatile int *data;       // local
    volatile int *rhead;      // producer's head copy, remote
    int head, cap, published, publish_every;
} koibl_ring_cons;

// ring: the KOIBL_RING_DECLARE'd global; head_word: a global int in the
// producer's memory; (cx, cy) the consumer tile, (px, py) the producer.
#define koibl_ring_prod_init(p, ring, cap_, cx, cy, head_word, fence_) do { \
    (p)->rtail = koibl_tile_ptr((cx), (cy), &(ring).tail);                  \
    (p)->rdata = koibl_tile_ptr((cx), (cy), &(ring).data[0]);               \
    (p)->head = &(head_word); (p)->tail = 0; (p)->cap = (cap_);            \
    (p)->fence = (fence_); } while (0)
#define koibl_ring_cons_init(c, ring, cap_, px, py, head_word, every) do {  \
    (c)->tail = &(ring).tail; (c)->data = &(ring).data[0];                 \
    (c)->rhead = koibl_tile_ptr((px), (py), &(head_word));                  \
    (c)->head = 0; (c)->cap = (cap_); (c)->published = 0;                  \
    (c)->publish_every = (every); } while (0)

static inline int koibl_ring_space(const koibl_ring_prod *p) {
    return p->cap - (p->tail - *p->head);
}
// Pushes k items; the caller has checked koibl_ring_space() >= k.
static inline void koibl_ring_push(koibl_ring_prod *p, const int *items, int k) {
    int m = p->cap - 1;
    for (int j = 0; j < k; j++) p->rdata[(p->tail + j) & m] = items[j];
    if (p->fence) koibl_fence();
    p->tail += k;
    *p->rtail = p->tail;
}
// Waits (sleeping) for space, then pushes.
static inline void koibl_ring_push_wait(koibl_ring_prod *p, const int *items, int k) {
    int h;
    while ((h = *p->head), p->cap - (p->tail - h) < k) koibl_wait_change(p->head, h);
    koibl_ring_push(p, items, k);
}
static inline int koibl_ring_avail(const koibl_ring_cons *c) { return *c->tail - c->head; }
static inline int koibl_ring_peek(const koibl_ring_cons *c, int j) {
    return c->data[(c->head + j) & (c->cap - 1)];
}
// Consumes n items (after reading them with koibl_ring_peek).
static inline void koibl_ring_pop(koibl_ring_cons *c, int n) {
    c->head += n;
    if (c->head - c->published >= c->publish_every) {
        *c->rhead = c->head;
        c->published = c->head;
    }
}
static inline void koibl_ring_flush(koibl_ring_cons *c) {
    if (c->published != c->head) { *c->rhead = c->head; c->published = c->head; }
}
// Sleeps until at least one item is there; returns how many.
static inline int koibl_ring_wait(koibl_ring_cons *c) {
    int t;
    while ((t = *c->tail) == c->head) {
        koibl_ring_flush(c);             // the producer may be waiting for space
        koibl_wait_change(c->tail, t);
    }
    return t - c->head;
}

/* ------------------------------------------------------------ Q3 mpmc */
#if defined(KOIBL_RT_OS) && defined(KOIBL__TILE)   // the runtime's queue code too (milestone15.md H0)
#pragma GCC push_options
#pragma GCC optimize("Os")
#endif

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
#ifdef KOIBL_HWCTX
    volatile int credits;                // less KOIBL__TURNS while a producer waits for room (koibl__hand_out)
    volatile int need, next;             // then: the free slots at which there are turns to hand out, and whose turn is next (-1: look)
    int _p0[5];
#else
    volatile int credits;  int _p0[7];
#endif
    volatile int tail;     int _p1[7];
    volatile int ready;    int _p2[7];
    volatile int head;     int _p3[7];
    volatile int open;                   // producer instances still running
#ifdef KOIBL_HWCTX
    volatile int gate, popping;          // tiles that hand out turns or want to; consumers taking items now (several producers only)
    volatile int turn, turns;            // the producer served last, and is KOIBL__TURNS taken off credits: the gate's holder's
    int marks;                           // a bridge's q_p: a slot whose item belongs with the one before it has seq == t + 2 (mq_fill_groups)
    int _p5[2];
#else
    int _p5[7];
#endif
    volatile int hwm;                    // most slots reserved or filled at once (approximate)
    int _p6[7];
    int cap;
    // tile 0's setup (milestone14.md P3, P5) writes the ranges of the
    // queue's consumers and producers in its cell (lo | hi << 16, as stage
    // numbers; none: 0xffff), the least and most room a producer may wait for
    // and its consumers' largest batch (min | max << 8 | batch << 16). The top
    // byte, without KOIBL_HWCTX: the groups its producers waited for so far,
    // or-ed (koibl__emit_wait), so at least the largest
    uint32_t wk_c, wk_p, wk_b;
#ifdef KOIBL_HWCTX
    volatile uint32_t bell_c[2];         // its consumers in contexts that wait now: bit tile * 8 + context
    int n_prod;                          // producers in the round
    int *park;                           // the items that wait: each producer's frames (KOIBL__AREA)
#else
    int _p4[4];
#endif
    volatile int slot[];   // 2 * cap words
} koibl_mpmc;

static inline unsigned koibl_mpmc_bytes(int cap) { return sizeof(koibl_mpmc) + 8u * cap; }
#ifdef KOIBL_HWCTX
#define KOIBL__TURNS (1 << 28)
static inline volatile uint32_t *round_of(koibl_mpmc *q) { return (volatile uint32_t *)&q->slot[2 * q->cap]; }   // KOIBL__ROUND_BYTES
#define KOIBL__FRAME 512u                // in a producer's word (koibl__hand_out): a frame
#define KOIBL__FRAMES(v) ((int)((uint32_t)(v) >> 9 & 15u))
#define KOIBL__HOME_WAY 0x2000u          // it lives in a context (to wake: its home, else its number)
#define KOIBL__SHUT 0x4000u              // it has closed the queue: who moves its last items does that
#define KOIBL__WAITS 0x8000u             // it waits for a frame, or did: its next frames' amoadd clears this
#define KOIBL__AREA(at, size, steps) ((uint32_t)(at) | (uint32_t)(size) << 20 | (uint32_t)(steps) << 28)   // the next word: its frames, from park + at: so many, each of `size` words (KOIBL__FRAME_HEAD and a buffer-full)
#define KOIBL__AREA_AT(a) ((a) & 0xfffffu)
#define KOIBL__AREA_SIZE(a) ((a) >> 20 & 255u)
#define KOIBL__AREA_STEPS(a) ((int)((a) >> 28))
#endif

// One tile initializes, then fences before anyone uses it.
static inline void koibl_mpmc_init(koibl_mpmc *q, int cap) {
    q->credits = cap; q->tail = 0; q->ready = 0; q->head = 0; q->cap = cap; q->open = 0; q->hwm = 0;
    for (int i = 0; i < cap; i++) { q->slot[2 * i] = i; q->slot[2 * i + 1] = 0; }   // free for ticket i
    koibl_fence();
}

// No use of a..d before here: so every load above goes out before one is waited for.
#define KOIBL__LOADED(a, b, c, d) __asm__ __volatile__("" : "+r"(a), "+r"(b), "+r"(c), "+r"(d))
// The slots t..t+n-1 in runs up to the array's end, so that the loops below
// need one pointer: with one per item and the masks, the compiler kept
// values on the stack, which for a stage is in DRAM (60 cycles per four items).
#define KOIBL__RUNS(q, t, n, m, p, run) \
    for (int left_ = (n), run = 0; left_ > 0 && (run = (m) + 1 - ((t) & (m)), run = run < left_ ? run : left_, 1); left_ -= run) \
        for (volatile int *p = &(q)->slot[2 * ((t) & (m))]; p; p = 0)
// Are q0..q3 t, t + 1, t + 2, t + 3? (Each in the register it is in.)
static inline __attribute__((always_inline)) int koibl__in_row(int q0, int q1, int q2, int q3, int t) {
    q1 -= 1; q2 -= 2; q3 -= 3;
    KOIBL__LOADED(q0, q1, q2, q3);
    return !((q0 ^ t) | (q1 ^ t) | (q2 ^ t) | (q3 ^ t));
}
// n items to slots t..: waits for each to be free (seq == ticket). Loads go
// out four items at a time, so their round trips overlap (the items may be
// in DRAM too).
static inline __attribute__((always_inline)) void koibl_mpmc_put(koibl_mpmc *q, const int *items, int t, int n, int m) {
    KOIBL__RUNS(q, t, n, m, p, run) {
        int k = run;
        for (; k >= 4; k -= 4, t += 4, p += 8, items += 4) {
            int q0 = p[0], q1 = p[2], q2 = p[4], q3 = p[6];
            int v0 = items[0], v1 = items[1], v2 = items[2], v3 = items[3];
            KOIBL__LOADED(v0, v1, v2, v3);
            KOIBL__LOADED(q0, q1, q2, q3);
            while (!koibl__in_row(q0, q1, q2, q3, t)) { q0 = p[0]; q1 = p[2]; q2 = p[4]; q3 = p[6]; }
            p[1] = v0; p[3] = v1; p[5] = v2; p[7] = v3;
        }
        for (; k > 0; k--, t++, p += 2) {
            const int v = *items++;
            while (p[0] != t) { }
            p[1] = v;
        }
    }
}
// Slots t.. each get their ticket + d as their mark.
static inline __attribute__((always_inline)) void koibl_mpmc_mark(koibl_mpmc *q, int t, int n, int m, int d) {
    KOIBL__RUNS(q, t, n, m, p, run)
        for (const int end = t + run; t != end; t++, p += 2) p[0] = t + d;
}
// The items of slots t.. to out, each once its producer has marked it (one
// may be in the middle of its commit: a bounded wait).
static inline __attribute__((always_inline)) void koibl_mpmc_get(koibl_mpmc *q, int *out, int t, int n, int m) {
    KOIBL__RUNS(q, t, n, m, p, run) {
        int k = run;
        for (; k >= 4; k -= 4, t += 4, p += 8, out += 4) {
            int q0, q1, q2, q3, v0, v1, v2, v3;
            do {
                q0 = p[0]; q1 = p[2]; q2 = p[4]; q3 = p[6];
                v0 = p[1]; v1 = p[3]; v2 = p[5]; v3 = p[7];
                KOIBL__LOADED(q0, q1, q2, q3);
            } while (!koibl__in_row(q0, q1, q2, q3, t + 1));
            out[0] = v0; out[1] = v1; out[2] = v2; out[3] = v3;
        }
        for (; k > 0; k--, t++, p += 2) {
            int q0, v0;
            do { q0 = p[0]; v0 = p[1]; __asm__ __volatile__("" : "+r"(q0)); } while (q0 != t + 1);
            *out++ = v0;
        }
    }
}
// Waits until slots t..t+n-1 are free (seq == ticket). The four loads of a
// group go out before any is compared, so their round trips overlap.
static inline void koibl_mpmc_wait_free(koibl_mpmc *q, int t, int n, int m) {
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
static inline void koibl_mpmc_free(koibl_mpmc *q, int t, int n, int m) {
#ifdef KOIBL_CPU
    koibl_fence();
#else
    __asm__ __volatile__("" ::: "memory");
#endif
    koibl_mpmc_mark(q, t, n, m, m + 1);
}

// Tries to push k items. Returns k, or 0 if there wasn't room (nothing done).
static inline int koibl_mpmc_try_push(koibl_mpmc *q, const int *items, int k) {
    if (koibl_amoadd(&q->credits, -k) < k) { koibl_amoadd(&q->credits, k); return 0; }
    int t = koibl_amoadd(&q->tail, k);
    int m = q->cap - 1;
    koibl_mpmc_put(q, items, t, k, m);
    koibl_fence();
    koibl_mpmc_mark(q, t, k, m, 1);
    koibl_fence();
    koibl_amoadd(&q->ready, k);
    return k;
}

// Tries to pop up to k items into out. Returns how many (0 if none ready).
// Loads go out four at a time so their round trips overlap. *oc: the credits
// before this pop gave its items' back, *orr: ready before a give-back of
// what it over-claimed (1 << 30: none), for the ready masks' wake-ups.
static inline int koibl_mpmc_try_pop_w(koibl_mpmc *q, int *out, int k, int *oc, int *orr) {
    int r = koibl_amoadd(&q->ready, -k);
    int got = r < k ? (r > 0 ? r : 0) : k;
    *orr = 1 << 30;
    if (got < k) *orr = koibl_amoadd(&q->ready, k - got);
    if (got == 0) return 0;
    int t = koibl_amoadd(&q->head, got);
    int m = q->cap - 1;
    koibl_mpmc_get(q, out, t, got, m);
    koibl_mpmc_free(q, t, got, m);
    *oc = koibl_amoadd(&q->credits, got);
    return got;
}
static inline int koibl_mpmc_try_pop(koibl_mpmc *q, int *out, int k) {
    int oc, orr;
    return koibl_mpmc_try_pop_w(q, out, k, &oc, &orr);
}

// Reserve before run (docs/research/r4-forward-progress.md, rule 2): take b
// credits, or none. A reservation guarantees the commit below never waits.
// *oc: on a failure, the credits before it gave them back.
static inline int koibl_mpmc_reserve_w(koibl_mpmc *q, int b, int *oc) {
    if (b == 0) return 1;
    int c = koibl_amoadd(&q->credits, -b);
    if (c < b) { *oc = koibl_amoadd(&q->credits, b); return 0; }
#ifdef KOIBL_STATS
    int used = q->cap - (c - b);              // racy max: a statistic only
    if (used > q->hwm) q->hwm = used;
#endif
    return 1;
}
// Up to b credits, but none if fewer than need (1 to b) are free. Returns how
// many. *oc: if not all b, the credits before the rest went back.
static inline int koibl_mpmc_take_w(koibl_mpmc *q, int b, int need, int *oc) {
    const int c = koibl_amoadd(&q->credits, -b);
    const int n = c >= b ? b : c >= need ? c : 0;
    if (n < b) *oc = koibl_amoadd(&q->credits, b - n);
#ifdef KOIBL_STATS
    if (n && q->cap - (c - n) > q->hwm) q->hwm = q->cap - (c - n);
#endif
    return n;
}
static inline int koibl_mpmc_reserve(koibl_mpmc *q, int b) { int oc; return koibl_mpmc_reserve_w(q, b, &oc); }
// Returns the credits before.
static inline int koibl_mpmc_unreserve(koibl_mpmc *q, int b) {
    return b ? koibl_amoadd(&q->credits, b) : q->credits;
}
// Commits n <= b items under a reservation of b, and returns the rest.
// *orr: ready before (1 << 30 if n is 0), *oc: the credits before the rest
// went back (1 << 30 if none did).
static inline void koibl_mpmc_commit_w(koibl_mpmc *q, const int *items, int n, int b, int cap, int *orr, int *oc) {
    *orr = 1 << 30;
    *oc = 1 << 30;
    if (n > 0) {
        int t = koibl_amoadd(&q->tail, n);
        int m = cap - 1;
        koibl_mpmc_put(q, items, t, n, m);
        koibl_fence();
        koibl_mpmc_mark(q, t, n, m, 1);
        koibl_fence();
        *orr = koibl_amoadd(&q->ready, n);
    }
    if (b > n) *oc = koibl_amoadd(&q->credits, b - n);
}
static inline void koibl_mpmc_commit(koibl_mpmc *q, const int *items, int n, int b, int cap) {
    int orr, oc;
    koibl_mpmc_commit_w(q, items, n, b, cap, &orr, &oc);
}

#if defined(KOIBL_RT_OS) && defined(KOIBL__TILE)
#pragma GCC pop_options
#endif
/* ------------------------------------------------------------ Q4 counter */

// Claims [*begin, *end) of up to k indices below n; returns 0 when done.
static inline int koibl_count_claim(volatile int *next, int k, int n, int *begin, int *end) {
    int b = koibl_amoadd(next, k);
    if (b >= n) return 0;
    *begin = b;
    *end = b + k < n ? b + k : n;
    return 1;
}
#endif

#ifdef KOIBL__TILE
/* ================================================================
 * The stage API on the tiles, and the worker (milestone1.md section 4,
 * milestone6.md)
 * ================================================================ */
// A stage function, void f(State *s, koibl_io *io), runs as a coroutine
// until it returns: koibl_pop waits for input, koibl_emit for room,
// koibl_yield and koibl_yield_on for other stages. A graph is an array of
// stage instances in DRAM, sorted downstream first. Every worker tile runs
// koibl_worker(): it claims a stage instance (amoswap on its claim word),
// checks that it can run (the input or room it waits for, or closed inputs),
// runs one step (resumes the stage until it waits), commits what it emitted,
// and goes back to the most downstream stage. No room is reserved before a
// step: an emit takes it, on its output only, up to `bound[o]` slots at once
// (the most a commit holds, koibl__commit_most), and a stage that waits holds
// none (koibl__emit_wait). A step never waits on other stages: a stage that
// must wait gives its tile back (docs/research/r4-forward-progress.md,
// rules 1-3). Internally a step is a koibl_step_fn: the bridges between cells
// and M1's tests (tests/g1) are written as such. Those can't wait half way, so
// they do get their room before the step.


#ifdef KOIBL_HWCTX
#define KOIBL_MAX_IO KOIBL_STAGE_IO  // a koibl_io per context, in tile memory
#else
#define KOIBL_MAX_IO 8
#endif
#define KOIBL_BUF_WORDS 128          // tile-memory buffer shared evenly by a stage's outputs (KOIBL__SHARE)
#define KOIBL_LOCAL_IO 4             // inputs or outputs per stage on the tiles (KOIBL_STAGE_IO)


// Queue kinds (milestone11.md): what the host chose for each input and
// output. Every output block starts with koibl_out_head, so koibl_emit is the
// same inline code on every kind: buf is where the next item goes.
//   mpmc  koibl_mpmc in DRAM; emits go to a DMEM buffer, copied at commit
//   spsc  a ring in a tile's DMEM (koibl_spsc); emits go straight into the
//         ring, as one frame, by remote stores, when the frame can't reach
//         the ring's end; else to the DMEM buffer, copied at commit
//   spmc  (-DKOIBL_SPMC, experimental, milestone11.md 4.12) a koibl_mpmc
//         with one producer instance: koibl_spmc_emit writes the slots in
//         place; koibl_emit goes to the DMEM buffer, copied at commit, as
//         mpmc. Only the producer's port is spmc; consumers see an mpmc.
// koibl_io.kinds holds each port's kind in 4 bits: input i at 4 * i, output
// o at KOIBL_KINDS_OUT + 4 * o; 0 (every port mpmc) keeps the mpmc paths.
enum { KOIBL_KIND_MPMC = 0, KOIBL_KIND_SPSC = 1, KOIBL_KIND_SPMC = 2,
       KOIBL_KIND_SPILL = 3, KOIBL_KIND_DRAIN = 5,   // spill, drain: spsc outputs (koibl_spill)
       KOIBL_KIND_LANE = 8 };   // -DKOIBL_HWCTX: a queue on lanes, in a context's koibl_io only
// Is a port of kind k (non-zero) an spsc? Without KOIBL_SPMC every non-zero
// kind is, and the tests compile as before.
#ifdef KOIBL_SPMC
#define KOIBL__SPSC(k) ((k) & 1)               // spsc, spill and drain are odd
#else
#define KOIBL__SPSC(k) ((k) != 0)
#endif
#define KOIBL_KINDS_OUT 16
#define KOIBL_IN_KIND(kinds, i) ((int)((uint32_t)(kinds) >> (4 * (i)) & 15u))
#define KOIBL_OUT_KIND(kinds, o) ((int)((uint32_t)(kinds) >> (KOIBL_KINDS_OUT + 4 * (o)) & 15u))
typedef struct { int *buf; int count, bound; } koibl_out_head;   // buf: bound words; count emitted this step
#ifdef KOIBL_HWCTX
// batch: of wk_b (a context's port). word: a context's, its word in the
// queue's round.
typedef struct { koibl_out_head h; koibl_mpmc *q; int cap; volatile uint32_t *word; uint32_t batch; } koibl_mpmc_out;
typedef struct { koibl_mpmc *q; uint32_t wk; } koibl_mpmc_in;
// pos: the next item's place; mask: the capacity - 1; peer: the other end's
// lane (lane_peer). buf points into the ring, and bound is how many of the
// free slots from there on the stage may fill before it looks again
// (lane_window); or to pool, its part of the output buffer, while a group
// reaches past the ring's end. thr: the lane's threshold, the largest group
// that had to wait for room.
typedef struct { koibl_out_head h; volatile int *ring; uint32_t pos, mask, peer; int *pool; int8_t ln; uint8_t thr; int16_t hwm; } koibl_lane_out;
// An input: a ring and a lane for each producer (lanes base .. base + n - 1).
// live: the lanes that may still bring items; left: what the stage may still
// take from producer cur before another's turn (lane_next).
typedef struct { volatile int *ring; uint32_t pos, mask, peer; } koibl_lane_sub;
typedef struct { uint32_t live; koibl_lane_sub *sub; int left; int8_t base, n, cur; } koibl_lane_in;
#define KOIBL__LANE_OUT ; koibl_lane_out lane
#define KOIBL__LANE_IN  ; koibl_lane_in lane
#else
typedef struct { koibl_out_head h; koibl_mpmc *q; int cap; } koibl_mpmc_out;   // buf: a DMEM buffer, copied at commit
typedef struct { koibl_mpmc *q; } koibl_mpmc_in;
#define KOIBL__LANE_OUT
#define KOIBL__LANE_IN
#endif
typedef struct { koibl_out_head h; koibl_spsc *c; int *pool; } koibl_spsc_out;   // buf: the frame's first item, in the ring or pool (its DMEM buffer)
typedef struct { koibl_spsc *c; } koibl_spsc_in;
#ifdef KOIBL_SPMC
// spmc: the reservation is end slots from ticket t (the producer owns the
// tail). lim: slots from t known free; koibl_spmc_emit writes in place
// below it. 0 means generic mode (koibl_emit into buf, as mpmc). Once an
// in-place emit has run, h.bound is 0, so a koibl_emit after it commits
// first (koibl__emit_wait) and the items stay in order.
// t is where spsc's pool is, which try_step stores: the reservation sets t
// and cap again.
typedef struct { koibl_out_head h; koibl_mpmc *q; int t, cap, lim, end; } koibl_spmc_out;
#define KOIBL__SPMC_OUT ; koibl_spmc_out spmc
#else
#define KOIBL__SPMC_OUT
#endif

typedef struct koibl_io {
#ifdef KOIBL_HWCTX
    uint32_t sp, tp;                 // a new context's (first: koibl__ctx_entry loads them)
    int ctx, j;                      // its context * 8 (its lanes' numbers; 0: the worker's; negative while it runs on another tile), its stage
    int closed;                      // its closed outputs: a bit each
#endif
    int n_in, n_out;
#ifdef KOIBL_HWCTX
    union { int final; uint32_t bell; };   // a context's: its home, tile * 8 + context (koibl_mpmc.bell_c)
#else
    int final;                       // every input is closed and empty: flush
#endif
#ifdef KOIBL_HWCTX
    union {
        int pending;                 // the worker's (below)
        int lend;                    // a context's: above 0, another tile may run it from its next waits on (ctx_flush)
    };
#else
    int pending;                     // set by the step: it holds buffered work and
                                     // can run again without new input
#endif
    uint32_t kinds;                  // each port's kind (KOIBL_IN_KIND, KOIBL_OUT_KIND)
    union { koibl_mpmc_in mpmc; koibl_spsc_in spsc KOIBL__LANE_IN; } in[KOIBL_MAX_IO];
#ifndef KOIBL_HWCTX
    union { koibl_out_head h; koibl_mpmc_out mpmc; koibl_spsc_out spsc KOIBL__SPMC_OUT; } out[KOIBL_MAX_IO];
#endif
    int coro;                        // a blocking stage: koibl_pop and koibl_emit wait
    int popped;                      // items popped this step
#ifdef KOIBL_HWCTX
    union { int emitted; int epoch; };      // a context's: how many times it ran on another tile
#else
    int emitted;                     // items committed during this step (a blocking stage)
#endif
    int held;                        // outputs whose items the step's end commits (a bit each); a context's: outputs with items beside a full queue, from bit 4 those with no room for another step's there, and from bit 16 inputs it counts itself popping (koibl_mpmc.popping)
#ifdef KOIBL_HWCTX
    union { int wait; int share; };  // a context's: the bytes of its memory if other tiles may run it, else 0
#else
    int wait;                        // a blocking stage's wait, as `pending` (KOIBL__WAIT_WORD)
#endif
#ifdef KOIBL_HWCTX
    union { const volatile int32_t *watch; int fixed; };   // a context's: it waits, and can't be lent
#else
    const volatile int32_t *watch;   // wait KOIBL__WAIT_WORD: the word, and what it held
#endif
#ifdef KOIBL_HWCTX
    union { int32_t seen; uint32_t away; }; // a context's, while it runs on another tile: its lanes' address
#else
    int32_t seen;
#endif
#ifdef KOIBL_DEBUG_HANDLES
    uint32_t gen;                    // waits and steps so far (koibl_out_span, koibl_out_wrote)
#endif
#ifdef KOIBL_HWCTX                   // last: a context's has only its n_out (KOIBL__CTX_IO_BYTES)
    union { koibl_out_head h; koibl_mpmc_out mpmc; koibl_spsc_out spsc KOIBL__LANE_OUT; } out[KOIBL_MAX_IO];
#endif
} koibl_io;

typedef koibl_status (*koibl_step_fn)(void *state, koibl_io *io);

// A stage's static words, as the tiles copy them (milestone14.md P5): two
// 16-word halves, each on its own two lines. The first is what a test of
// the stage reads (has_work, has_room): its ports. The second, what a step
// adds: its function, State, output capacities (0 for an spsc port), and
// per port (8 bits each) its queue's largest commit (in_max,
// out_max) and its consumers' largest batch (out_b). kinds: as
// koibl_io.kinds; coro: a blocking stage (step is koibl__coro_step). bound:
// how much room an emit takes at once (a step function: a step), if there is
// as much; share: each output's part of the output buffer, bit 8 if the stage
// needs its whole bound before a step (a step function can't wait half way),
// and bit 9 if it takes room only as it emits (KOIBL__ASKS: a blocking stage
// without KOIBL_HWCTX).
#define KOIBL__ASKS 512
#ifdef KOIBL_HWCTX
#define KOIBL__IMG_PAD uint32_t in_round; volatile uint32_t *word[4]; int img_p1;   // inputs with several producers (a bit each); each output's word in its queue's round (koibl__hand_out)
#else
#define KOIBL__IMG_PAD int copy; int img_p1[5];     // a bridge's stage (copy_need)
#endif
#define KOIBL__IMG_FIELDS \
    int n_in, n_out; uint32_t kinds; \
    koibl_mpmc *in[KOIBL_LOCAL_IO], *out[KOIBL_LOCAL_IO]; int bound[KOIBL_LOCAL_IO]; int share; \
    koibl_step_fn step; void *state; int coro; int cap[KOIBL_LOCAL_IO]; \
    uint32_t in_max, out_max, out_b; KOIBL__IMG_PAD
typedef struct { KOIBL__IMG_FIELDS } koibl_stage_img;
#define KOIBL__IMG_WORDS 32

typedef struct koibl_rt_stage {
    volatile int claim;               // 0 free, 1 a worker has it
#ifdef KOIBL_HWCTX
    uint32_t home;                    // 0: the workers run it; 256 | tile << 3 | context
    int _p0[6];
#else
    int _p0[7];
#endif
    volatile int done;   int tiles; int batch; int _p1[5];   // tiles: koibl_desc_stage's
    volatile int pending;             // the stage's wait (low 16 bits, signed) and its
                                      // outputs closed with koibl_close (a bit each, above)
    const volatile int32_t *watch;    // pending KOIBL__WAIT_WORD: runs once *watch != seen
    int32_t seen;
    int _p2[5];
    koibl_stage_img img;              // tile 0's setup writes it
} koibl_rt_stage;

typedef struct {
    int n;                            // stage instances
    koibl_rt_stage *stages;               // n, in DRAM, downstream first
    volatile int *done_count;         // DRAM word: instances finished
    int bulk;                         // 1: a stage runs only when all its inputs
                                      // are closed (one stage at a time, as on a GPU)
#ifdef KOIBL_DEBUG_HANDLES
    volatile uint32_t *error;         // the descriptor's error word (KOIBL_ERR_HANDLE)
#define KOIBL__RT_ERROR(p) , (p)
#else
#define KOIBL__RT_ERROR(p)
#endif
} koibl_rt_graph;

// The out-of-line parts of the pop and emit calls (the worker loop, below):
// one copy of koibl_mpmc_try_pop for every call site, so a stage's code stays
// small in the 4 KB I-cache, and the blocking calls' slow paths.
int koibl__try_pop(koibl_io *io, int i, int *out, int max);
int koibl__pop_wait(koibl_io *io, int i, int *out, int max);
void koibl__emit_wait(koibl_io *io, int o, int n);
#ifdef KOIBL_HWCTX
extern void *koibl__ctx_state[8];     // by context: its stage's State
extern koibl_io *koibl__ctx_io[8];
#define koibl__self() (KOIBL__CSRR(0x7d1) & 7u)
#define koibl__state koibl__ctx_state[koibl__self()]
#else
extern void *koibl__state;            // the running blocking stage's State
#endif

// Pops up to max items from input i without waiting. Returns how many.
static inline int koibl_try_pop(koibl_io *io, int i, int *out, int max) {
    int n = koibl__try_pop(io, i, out, max);
    io->popped += n;
    return n;
}
// Pops up to max items from input i, waiting for at least one. 0 means the
// input is closed and empty: its producers are done. (A koibl_step_fn
// never waits: there it is koibl_try_pop.)
static inline int koibl_pop(koibl_io *io, int i, int *out, int max) {
    int n = koibl_try_pop(io, i, out, max);
    return n || !io->coro ? n : koibl__pop_wait(io, i, out, max);
}
// Emits one item on output o, waiting for room. (A koibl_step_fn must stay
// within its room.)
static inline void koibl_emit(koibl_io *io, int o, int v) {
    koibl_out_head *h = &io->out[o].h;
#ifdef KOIBL_SPMC
    if (h->count >= h->bound) koibl__emit_wait(io, o, 1);   // spmc in place: bound 0
#else
    if (h->count == h->bound) koibl__emit_wait(io, o, 1);
#endif
    h->buf[h->count++] = v;
}
// Emits n items on output o together: no other producer's items come
// between them (a record). It must fit in the queue and in the output's part
// of the buffer (koibl_produce).
#ifdef KOIBL_HWCTX
// Where a commit may be split if it doesn't fit: bit p is set if item p of
// the output buffer belongs to the same group as the one
// before it. The commit clears them.
// koibl__pool is the output buffer; koibl__group_bits the marks, a word more
// (koibl__group may write a 0 there), and the outputs that have any.
#ifdef KOIBL__TILE
#define KOIBL__ADDR(p, sym) __asm__ __volatile__("lui %0, %%hi(" #sym ")\n\taddi %0, %0, %%lo(" #sym ")" : "=r"(p))
#else
#define KOIBL__ADDR(p, sym) ((p) = 0)    // never runs there
#endif
void koibl__group_k(const koibl_io *io, int o, int n);
// The n > 1 items emitted last are a group. In place: a call here would put
// the stage's registers on its stack, in DRAM, at every group.
static inline __attribute__((always_inline)) void koibl__group(const koibl_io *io, int o, int n) {
    const koibl_out_head *h = &io->out[o].h;
    if (n > 33 || KOIBL_OUT_KIND(io->kinds, o)) { koibl__group_k(io, o, n); return; }   // another kind's buf may be in its ring
    const int *pool;
    uint32_t *b;                         // made here each time: in a loop the compiler would keep them on the stack
    KOIBL__ADDR(pool, koibl__pool);
    KOIBL__ADDR(b, koibl__group_bits);
    const uint32_t at = (uint32_t)(h->buf - pool + h->count - n) + 1u, s = at & 31u, m = 0xffffffffu >> (33 - n);
    b[KOIBL_OUT_BUF_WORDS / 32 + 1] |= 1u << o;
    b += at >> 5;
    b[0] |= m << s;
    b[1] |= m >> 1 >> (31u - s);
}
#endif
static inline void koibl_emit_n(koibl_io *io, int o, const int *v, int n) {
    koibl_out_head *h = &io->out[o].h;
    if (h->bound - h->count < n) koibl__emit_wait(io, o, n);
    int *b = h->buf + h->count, k = 0;
    for (; k + 4 <= n; k += 4) {                     // v is mostly on the stage's stack, in DRAM: four loads in flight
        const int v0 = v[k], v1 = v[k + 1], v2 = v[k + 2], v3 = v[k + 3];
        b[k] = v0; b[k + 1] = v1; b[k + 2] = v2; b[k + 3] = v3;
    }
    for (; k < n; k++) b[k] = v[k];
    h->count += n;
#ifdef KOIBL_HWCTX
    if (n > 1 && KOIBL_OUT_KIND(io->kinds, o) != KOIBL_KIND_LANE) koibl__group(io, o, n);
#endif
}
// Items the stage can emit on output o before the next koibl_emit may wait.
static inline int koibl_room(const koibl_io *io, int o) { return io->out[o].h.bound - io->out[o].h.count; }

// Handles (milestone11.md 4.1, 4.11; R18). A span of output o: where its next
// items go and how many fit before an emit would wait. Write up to `room`
// items at `at`, then call koibl_out_wrote with how many. Every output kind
// has one (on the tiles, the step's buffer or the ring itself), so a loop
// over a span runs at memory speed whatever the host chose. The field rule:
// no wait (koibl_pop, koibl_emit, koibl_yield, ...) between taking a span and
// koibl_out_wrote, since after one the stage may be on another tile with
// other room. -DKOIBL_DEBUG_HANDLES checks it: the run fails with
// KOIBL_ERR_HANDLE.
typedef struct { int *at; int room; uint32_t gen; } koibl_span;
void koibl__handle_fault(koibl_io *io, int o);
static inline koibl_span koibl_out_span(koibl_io *io, int o) {
    koibl_out_head *h = &io->out[o].h;
#ifdef KOIBL_DEBUG_HANDLES
    return (koibl_span){ h->buf + h->count, h->bound - h->count, io->gen };
#else
    return (koibl_span){ h->buf + h->count, h->bound - h->count, 0 };
#endif
}
static inline void koibl_out_wrote(koibl_io *io, int o, koibl_span s, int n) {
#ifdef KOIBL_DEBUG_HANDLES
    if (s.gen != io->gen || n > s.room) { koibl__handle_fault(io, o); return; }   // the items are dropped
#else
    (void)s;
#endif
    io->out[o].h.count += n;
}
// A port's typed block, or NULL if the host chose another kind for it.
static inline koibl_mpmc_out *koibl_io_get_out_mpmc(koibl_io *io, int o) { return KOIBL_OUT_KIND(io->kinds, o) == KOIBL_KIND_MPMC ? &io->out[o].mpmc : 0; }
static inline koibl_spsc_out *koibl_io_get_out_spsc(koibl_io *io, int o) { return KOIBL_OUT_KIND(io->kinds, o) == KOIBL_KIND_SPSC ? &io->out[o].spsc : 0; }
static inline koibl_mpmc_in *koibl_io_get_in_mpmc(koibl_io *io, int i) { return KOIBL_IN_KIND(io->kinds, i) == KOIBL_KIND_MPMC ? &io->in[i].mpmc : 0; }
static inline koibl_spsc_in *koibl_io_get_in_spsc(koibl_io *io, int i) { return KOIBL_IN_KIND(io->kinds, i) == KOIBL_KIND_SPSC ? &io->in[i].spsc : 0; }
#ifdef KOIBL_SPMC
// spmc (milestone11.md 4.12): an output's block if the host made it spmc,
// else NULL; then koibl_spmc_emit(x, v) writes v straight into the queue's
// slot. Keep x across waits; it is io's block. Out of line every
// KOIBL_SPMC_CHECK items (it checks that many slots are free) and when the
// reservation is full (commit, reserve, perhaps wait).
#ifndef KOIBL_SPMC_CHECK
#define KOIBL_SPMC_CHECK 8
#endif
void koibl__spmc_more(koibl_spmc_out *x);
static inline koibl_spmc_out *koibl_io_get_out_spmc(koibl_io *io, int o) { return KOIBL_OUT_KIND(io->kinds, o) == KOIBL_KIND_SPMC ? &io->out[o].spmc : 0; }
static inline void koibl_spmc_emit(koibl_spmc_out *x, int v) {
    if (__builtin_expect(x->h.count >= x->lim, 0)) koibl__spmc_more(x);
    x->q->slot[2 * ((x->t + x->h.count) & (x->cap - 1)) + 1] = v;
    x->h.count++;
}
#endif
// Closes output o now (milestone7.md 4.5): what the stage emitted there is
// committed, and its consumers see end of stream once they have it all.
// Returning closes the outputs still open. Emitting on o afterwards is an error.
void koibl_close(koibl_io *io, int o);
// A blocking stage's State and koibl_io (for code called without them, such
// as a hook inside a library the stage calls).
static inline void *koibl_state(void) { return koibl__state; }
koibl_io *koibl_stage_io(void);
// Pops exactly n items from input i, waiting for each; fewer only if the
// input closes. Returns how many.
int koibl_pop_n(koibl_io *io, int i, int *out, int n);
// Pops up to max items from whichever input has some, waiting for one;
// *in is the input. 0 means every input is closed and empty.
int koibl_pop_any(koibl_io *io, int *in, int *out, int max);

// Sets up a queue: capacity, number of producer instances.
static inline void koibl_queue_init(koibl_mpmc *q, int cap, int producers) {
    koibl_mpmc_init(q, cap);
    q->open = producers;
    koibl_fence();
}

// Runs the graph on this tile until every instance is done. Returns the
// number of steps this worker ran.
int koibl_worker(koibl_rt_graph *g);
#ifdef KOIBL_HWCTX
void koibl__ctx_build(koibl_rt_graph *g, const koibl_ctx_home *homes, uint32_t steal, uint32_t workers);
#endif
// A blocking stage's step: resumes it (a koibl_coro) until it waits.
koibl_status koibl__coro_step(void *coro, koibl_io *io);

// Simple synchronization for koibl benchmarks and tests: a counting barrier
// on a DRAM word (amoadd, then poll). Not used by the scheduler itself.


// All n participants call it with the same counter; *round is each
// participant's own count of barriers passed (start at 0).
static inline void koibl_barrier(volatile int *counter, int n, int *round) {
    *round += 1;
    koibl_amoadd(counter, 1);
    while (*counter < n * *round) { }
}

// The tiles' main loop (the implementation's main part); the plugin's
// generated main() calls it with the stage table.
int koibl_device_main(koibl_step_fn const *kinds, int n_kinds);
// A koibl_alloc'd address as a pointer.
static inline void *koibl_ptr(koibl_dptr d) { return (void *)(uintptr_t)d; }
// Lets other stages run: the stage goes on at a later step, perhaps on
// another tile (registers, locals and all).
void koibl_yield(void);
// In a blocking stage: waits until *word != seen (a shared word in
// koibl_alloc'd memory, such as a join's head or a pool's count). Like
// koibl_yield, but the worker tests the word itself and resumes the stage
// only once it has changed: a stage waiting on another stage's progress
// costs a load per scan, not a switch.
void koibl_yield_on(const volatile int32_t *word, int32_t seen);
// The tile of its cell running this step (a stage may move between steps):
// for checking koibl_proto_tiles.
static inline int koibl_tile_x(void) { extern int __bsg_x; return __bsg_x; }
static inline int koibl_tile_y(void) { extern int __bsg_y; return __bsg_y; }
#else
/* ================================================================
 * The stage API on a host (koibl_run_host, and x86's CPU runtime)
 * The same calls as on the tiles. The first two fields of koibl_io mean the
 * same as on the tiles (for a koibl_step_fn).
 * ================================================================ */
typedef struct koibl_io {
    int final;      // every input is closed and empty: flush
    int pending;    // set by the step: it holds buffered work
    struct koibl_hio *h;
    int coro;       // a blocking stage: koibl_pop and koibl_emit wait
    int popped;     // items popped this step
    int emitted;    // items committed during this step (a blocking stage)
    int wait;       // a blocking stage's wait, as on the tiles
    const volatile int32_t *watch;   // wait KOIBL__WAIT_WORD (koibl_yield_on)
    int32_t seen;
    struct koibl__sess *host;         // the host's own io (koibl_start): its run (milestone7.md 4.3)
    uint32_t gen;                     // a blocking stage's waits (koibl_out_span, -DKOIBL_DEBUG_HANDLES)
} koibl_io;
int koibl_try_pop(koibl_io *io, int i, int *out, int max);
int koibl_pop(koibl_io *io, int i, int *out, int max);
int koibl_pop_n(koibl_io *io, int i, int *out, int n);
int koibl_pop_any(koibl_io *io, int *in, int *out, int max);
void koibl_emit(koibl_io *io, int o, int v);
void koibl_emit_n(koibl_io *io, int o, const int *v, int n);
int koibl_room(const koibl_io *io, int o);
// Handles, as on the tiles. A host's span is a buffer that koibl_out_wrote
// emits; a host's ports have no typed blocks, so the getters give NULL.
typedef struct { int *at; int room; uint32_t gen; } koibl_span;
koibl_span koibl_out_span(koibl_io *io, int o);
void koibl_out_wrote(koibl_io *io, int o, koibl_span s, int n);
typedef struct koibl_mpmc_out koibl_mpmc_out;
typedef struct koibl_spsc_out koibl_spsc_out;
typedef struct koibl_mpmc_in koibl_mpmc_in;
typedef struct koibl_spsc_in koibl_spsc_in;
static inline koibl_mpmc_out *koibl_io_get_out_mpmc(koibl_io *io, int o) { (void)io; (void)o; return 0; }
static inline koibl_spsc_out *koibl_io_get_out_spsc(koibl_io *io, int o) { (void)io; (void)o; return 0; }
static inline koibl_mpmc_in *koibl_io_get_in_mpmc(koibl_io *io, int i) { (void)io; (void)i; return 0; }
static inline koibl_spsc_in *koibl_io_get_in_spsc(koibl_io *io, int i) { (void)io; (void)i; return 0; }
#ifdef KOIBL_SPMC
typedef struct koibl_spmc_out koibl_spmc_out;   // a host's ports are never spmc
static inline koibl_spmc_out *koibl_io_get_out_spmc(koibl_io *io, int o) { (void)io; (void)o; return 0; }
static inline void koibl_spmc_emit(koibl_spmc_out *x, int v) { (void)x; (void)v; }
#endif
void koibl_close(koibl_io *io, int o);
void *koibl_state(void);
koibl_io *koibl_stage_io(void);
// A koibl_alloc'd address as a pointer: its host copy.
void *koibl_ptr(koibl_dptr d);
void koibl_yield(void);
void koibl_yield_on(const volatile int32_t *word, int32_t seen);
// The CPU runtime's worker: the tile it stands for (0, 0 elsewhere on a host).
extern _Thread_local int koibl__tile_xy;
static inline int koibl_tile_x(void) { return koibl__tile_xy & 0xffff; }
static inline int koibl_tile_y(void) { return koibl__tile_xy >> 16; }
#endif

// A stage instance's indexes (milestone14.md): 32 bytes just before its
// State, on the tiles and on a host, so koibl_state() finds them. cell is
// the cell's index in the graph's grid, row-major (y * cells_w + x); inst
// its index among the proto's instances in that cell; global its index
// among all of them, cell by cell in that order. A stage made with
// koibl_stage_new is instance 0 of 1.
typedef struct {
    uint32_t cell, cell_x, cell_y;
    uint32_t inst, n_inst;
    uint32_t global, n_global;
    uint32_t _pad;
} koibl_inst_info;
#define KOIBL_INST_INFO_BYTES 32u
static inline const koibl_inst_info *koibl__inst_info(void) { return (const koibl_inst_info *)koibl_state() - 1; }
#define koibl_cell_index()      ((int)koibl__inst_info()->cell)
#define koibl_cell_x()          ((int)koibl__inst_info()->cell_x)
#define koibl_cell_y()          ((int)koibl__inst_info()->cell_y)
#define koibl_instance_index()  ((int)koibl__inst_info()->inst)
#define koibl_instance_count()  ((int)koibl__inst_info()->n_inst)
#define koibl_global_index()    ((int)koibl__inst_info()->global)
#define koibl_global_count()    ((int)koibl__inst_info()->n_global)

/* ================================================================
 * Shared words
 * Words in koibl_alloc'd memory that several stage instances share (ticket
 * counters, chunk pools: ordered queues below). On the tiles an amoadd at
 * the word's vcache and a fence; compiler atomics on x86 (koibl_run runs
 * several threads there), plain operations on BlackParrot (koibl_run_host,
 * one thread).
 * ================================================================ */
#if defined(KOIBL__TILE)
static inline int32_t koibl_atomic_add(volatile int32_t *p, int32_t v) { return koibl_amoadd((volatile int *)p, v); }
static inline void koibl_mem_fence(void) { koibl_fence(); }
#elif defined(KOIBL__HOSTED)
static inline int32_t koibl_atomic_add(volatile int32_t *p, int32_t v) { return __atomic_fetch_add(p, v, __ATOMIC_SEQ_CST); }
static inline void koibl_mem_fence(void) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
#else
static inline int32_t koibl_atomic_add(volatile int32_t *p, int32_t v) { int32_t o = *p; *p = o + v; return o; }
static inline void koibl_mem_fence(void) { }
#endif

/* ================================================================
 * The host API
 * Declared on both sides so the plugin pass can parse host code; defined
 * by each host platform's implementation.
 * ================================================================ */
typedef struct koibl_graph koibl_graph;
typedef struct koibl_stage koibl_stage;
typedef struct koibl_queue koibl_queue;
typedef void (*koibl_any_fn)(void);

typedef struct {
    int workers;    // tiles running the worker loop, 1..4 (threads on x86)
    int bulk;       // 1: a stage runs only when all its inputs are closed
    uint32_t stack_heap;   // bytes for the blocking stages' tile stacks, per cell
                           // (0: KOIBL_STACK_HEAP_DEFAULT); tile 0 assigns them at setup
    int wait_items;        // -DKOIBL_HWCTX: koibl_queue_wait_items for the queues that don't say (0: koibl chooses)
} koibl_run_opts;
#define KOIBL_STACK_HEAP_DEFAULT (1u << 20)

typedef struct {
    uint64_t cycles;       // manycore cycles from launch to done (nanoseconds on x86)
    uint32_t steps;        // steps run on all tiles
    uint32_t error;        // 0, or KOIBL_ERR_*
} koibl_run_stats;

__host__ koibl_graph *koibl_graph_new(void);
__host__ koibl_queue *koibl_queue_new(koibl_graph *g, int cap);
__host__ koibl_stage *koibl_stage_new_(koibl_graph *g, koibl_any_fn fn, const void *state, uint32_t bytes);
// variadic so a compound literal State, (T){ a, b }, can be passed directly
#define koibl_stage_new(g, fn, ...) koibl_stage_new_((g), (koibl_any_fn)(fn), __VA_ARGS__)
// Wiring, before the run: koibl_consume makes s a consumer of q (its next
// input, numbered from 0 for koibl_pop*), koibl_produce a producer (its next
// output, for koibl_emit*). Emits go to the tile's output buffer first (128
// words, which a stage's outputs share evenly) and from there to q together:
// when its part is full (or holds as many as q), when the stage waits, and
// at its end. A stage may emit any number of items. Only a group
// (koibl_emit_n) has a limit: it stays together, so it must fit in the
// output's part of the buffer and in q; with -DKOIBL_HWCTX and several
// producers, in a producer's part of q, which has 16 items at least (or as
// many as q); in a bridge's ring if q is between cells (no limit of its own
// with up to one ring a tile of the consumers' cell, 115 items with two, 67
// with three; vanilla 64 with two or three); and in 64 items if q is the
// host's.
// Consumers of one queue split its items; it ends when every producer has
// closed it or returned.
__host__ void koibl_consume(koibl_stage *s, koibl_queue *q);
__host__ void koibl_produce(koibl_stage *s, koibl_queue *q);
// -DKOIBL_HWCTX: how many items a producer of q may have waiting beside it
// while q is full, at least (a buffer-full is the least and the default; at
// most 511). They don't count in q's capacity. With more, a producer runs
// longer before it waits; nothing leaves q sooner. 0: the run's
// (koibl_run_opts.wait_items, or KOIBL_WAIT_ITEMS in the program's
// environment), else koibl chooses. To a graph it is as if q were larger: one
// that runs only because some group does not fit in q yet may stop with
// another n, as with another capacity (tests/ctxturns, join). Elsewhere (the
// vanilla tiles, the CPU backend) it does nothing.
__host__ void koibl_queue_wait_items(koibl_queue *q, int n);
__host__ void koibl_batch(koibl_stage *s, int n);
// Cells (milestone4.md 4.2): 1 on the board and x86, where placement is ignored.
__host__ int koibl_cells(void);
__host__ void koibl_place(koibl_stage *s, int cell);              // default cell 0
__host__ koibl_dptr koibl_alloc_in(int cell, uint32_t bytes);     // in that cell's DRAM
__host__ koibl_run_stats koibl_run(koibl_graph *g, koibl_run_opts opts);
__host__ koibl_run_stats koibl_run_host(koibl_graph *g);

// Stage protos (milestone14.md, *from user*): a graph has a grid of cells,
// so many wide and high (koibl_graph_new: the machine's cells in a row). A
// stage_proto is a stage function and its initial State, which koibl copies
// for each instance. Its instances run in every cell of its cell rectangle
// (default: the whole grid), so many per cell (default: the tiles in a
// cell, koibl_cell_tiles), on the tiles of its tile rectangle (default: the
// whole cell). A queue binds two ends, each a proto, a cell and an instance
// (KOIBL_ANY: every instance of the proto in that cell); its consumers are
// always in one cell. Ports are added in binding order, and every instance
// of a proto must end with the same ports (koibl_run checks). The grid's
// cells are the machine's, row-major (on x86 any grid runs, on one cell).
typedef struct { int x, y, w, h; } koibl_rect;
typedef struct { int x, y; } koibl_cell;
typedef struct koibl_stage_proto koibl_stage_proto;
#define KOIBL_ANY (-1)
typedef struct { koibl_stage_proto *p; koibl_cell cell; int inst; } koibl_end;
__host__ koibl_graph *koibl_graph_new_grid(int cells_w, int cells_h);
__host__ void koibl_cell_tiles(int *x, int *y);        // a cell's tiles, wide and high
__host__ koibl_stage_proto *koibl_stage_proto_new_(koibl_graph *g, koibl_any_fn fn, const void *state, uint32_t bytes);
#define koibl_stage_proto_new(g, fn, ...) koibl_stage_proto_new_((g), (koibl_any_fn)(fn), __VA_ARGS__)
__host__ void koibl_proto_cells(koibl_stage_proto *p, koibl_rect cells);
__host__ void koibl_proto_tiles(koibl_stage_proto *p, koibl_rect tiles);
__host__ void koibl_proto_instances(koibl_stage_proto *p, koibl_cell c, int n);
__host__ void koibl_proto_batch(koibl_stage_proto *p, int n);
// The instance count in cell c (0 outside the cell rectangle), and an
// instance's stage (its State, koibl_state_read, after a run). Either fixes
// the proto's cells and counts, as its first binding does.
__host__ int koibl_proto_count(koibl_stage_proto *p, koibl_cell c);
__host__ koibl_stage *koibl_proto_stage(koibl_stage_proto *p, koibl_cell c, int inst);
// Binding: an end produces into or consumes from a queue made with
// koibl_queue_new; koibl_bind makes the queue and binds both ends.
__host__ void koibl_proto_produce(koibl_end e, koibl_queue *q);
__host__ void koibl_proto_consume(koibl_end e, koibl_queue *q);
__host__ koibl_queue *koibl_bind(koibl_graph *g, koibl_end from, koibl_end to, int cap);
// Binding patterns: each makes ordinary bindings. The ends' inst is ignored
// (each pattern says which instances it binds). They return the number of
// queues made, into qs (which may be NULL), and 0 on an error.
//   all:   every producer instance to every consumer instance, a queue each,
//          row-major by producer instance
//   each:  producer instance i to consumer instance i (equal counts)
//   split: every producer instance gets one output per cell of `cells`, in
//          row-major order, into a queue that every `to` instance in that
//          cell consumes (one queue per producer instance and cell)
//   merge: every producer instance in from.cell into one queue, consumed by
//          to.inst (or every `to` instance in to.cell, KOIBL_ANY)
__host__ int koibl_bind_all(koibl_graph *g, koibl_end from, koibl_end to, int cap, koibl_queue **qs);
__host__ int koibl_bind_each(koibl_graph *g, koibl_end from, koibl_end to, int cap, koibl_queue **qs);
__host__ int koibl_bind_split(koibl_graph *g, koibl_end from, koibl_stage_proto *to, koibl_rect cells, int cap, koibl_queue **qs);
__host__ koibl_queue *koibl_bind_merge(koibl_graph *g, koibl_end from, koibl_end to, int cap);
// The host as a stage (milestone7.md): koibl_host_stage gives the host its
// place in g; koibl_produce and koibl_consume connect it to the queues it feeds
// and reads. koibl_start launches g and returns the host's koibl_io, on which
// the host calls koibl_emit, koibl_emit_n, koibl_pop, koibl_try_pop, koibl_pop_n,
// koibl_pop_any, koibl_room and koibl_close as a stage would. Each host emit
// up to the next wait, poll, pop or close is one commit, of 64 items at most
// (KOIBL__HOST_COMMIT; then it starts another). A host wait drains what the graph
// sent the host, so the host can't stall the graph for long. koibl_poll lets
// the run go on without waiting, and says when it has ended; koibl_wait
// closes the host's outputs, waits for the end, and returns the stats; what
// the graph sent after the host's last pop is still there for koibl_pop.
// koibl_run on a graph with a host stage is koibl_start, then koibl_wait.
// The host's buffer for an input is refilled from its ring only once the
// host has popped it empty (inside a wait, always), so a host that never
// pops an input holds at most its ring and one buffer of it. koibl_try_pop
// returns 0 both when an input is empty and when it has ended: koibl_pop
// (0 only at the end) tells them apart. A queue with several consumers
// splits commits between them, so records on it are best a fixed size.
// cuda-lite: the simulator runs only while the host talks to it; during a
// run koibl_cycles lets it go on, so a host may wait on the clock.
__host__ koibl_stage *koibl_host_stage(koibl_graph *g);
__host__ koibl_io *koibl_start(koibl_graph *g, koibl_run_opts opts);
__host__ int koibl_poll(koibl_io *io);
__host__ koibl_run_stats koibl_wait(koibl_io *io);
__host__ void koibl_state_read(koibl_stage *s, void *dst, uint32_t bytes);
// Device memory for data the stages share (scenes, targets, scratch): DRAM
// on the board, host memory for koibl_run_host. A State holds the koibl_dptr;
// a stage turns it into a pointer with koibl_ptr. Never freed. koibl_write and
// koibl_read copy to and from it (on the board, through the vcache window).
__host__ koibl_dptr koibl_alloc(uint32_t bytes);
__host__ void koibl_write(koibl_dptr d, const void *src, uint32_t bytes);
__host__ void koibl_read(void *dst, koibl_dptr d, uint32_t bytes);
__host__ uint32_t koibl_queue_hwm(koibl_queue *q);
__host__ void koibl_stop(void);       // tiles leave their loop (end of program)

// Host conveniences, so a program needs only koibl.h.
__host__ void koibl_print(const char *s);
__host__ void koibl_print_u(uint64_t v);
__host__ void koibl_print_fix(uint64_t v, uint64_t d);   // v / d, two decimals
__host__ uint64_t koibl_cycles(void);
__host__ void koibl_exit(int code) __attribute__((noreturn));   // stops the tiles too

// Backends (milestone12.md, after koivg's kvg_api): a hosted program built
// with the HammerBlade backend (KOIBL_WITH_HB) carries it and the CPU one, and
// picks one when it runs; every call above goes to the current api's backend.
// A program that never names koibl_api gets a default one on first use:
// options.backend, else KOIBL_BACKEND=cpu|hb (no fallback), else hb if it
// starts, then cpu. One run is all on one backend. BlackParrot has only bp.
typedef enum koibl_backend_enum {
    koibl_backend_default = 0,  // resolved at init
    koibl_backend_cpu = 1,      // threads on this host
    koibl_backend_hb = 2,       // HammerBlade tiles through bsg_replicant's cuda-lite
    koibl_backend_bp = 3,       // BlackParrot's tiles through the mailbox (bare metal only)
} koibl_backend_enum;
typedef uint32_t koibl_backend;

typedef struct koibl_options {
    int is_initialized;
    koibl_backend backend;
    koibl_run_opts run;          // defaults for a run's fields left 0
    int cpu_threads;             // cpu: worker threads when a run says 0 (0: KOIBL_TILES)
    const char *hb_kernel;       // hb: the kernel (NULL: KOIBL_HB_KERNEL, else the program's argv[1])
    int hb_device_id;
    int hb_tg_x, hb_tg_y;        // hb: a cell's tile group (0: the whole pod, from the machine's ROM)
} koibl_options;

typedef struct koibl_api koibl_api;
__host__ void koibl_options_init(koibl_options *o);   // fills what is 0
// koibl_api_init builds an api in the caller's buffer (NULL or too short:
// *required_size says how much, and it returns KOIBL_API_NEED_BUFFER).
// 0 on success; otherwise the backend didn't start (koibl prints why).
#define KOIBL_API_NEED_BUFFER 1
#define KOIBL_API_NO_BACKEND  2
__host__ int koibl_api_init(koibl_api **api, const koibl_options *o,
                            size_t buffer_len, void *buffer, size_t *required_size);
__host__ int koibl_api_init_alloc(koibl_api **api, const koibl_options *o);
__host__ void koibl_api_deinit(koibl_api *api);       // releases its device
__host__ void koibl_set_api(koibl_api *api);          // this thread's current api
__host__ koibl_api *koibl_get_api(void);              // made with defaults on first use
__host__ koibl_backend koibl_get_backend(void);
__host__ const char *koibl_backend_name(koibl_backend b);

// Stage numbering, generated by the plugin (foo.koibl.host.c / .dev.c).
typedef struct { koibl_any_fn fn; const char *name; uint32_t state_bytes, coro; } koibl_kind_info;   // coro: a blocking stage
extern const koibl_kind_info koibl__host_kinds[];
extern const int koibl__n_kinds;

/* ================================================================
 * Ordered queues: out-of-order work and in-order joins
 * (docs/research/r15-ordered-queues.md)
 * ================================================================ */
// Tickets are an item's place in an order: 0, 1, 2, ... Producers take them
// from a counter (koibl_ticket_take) and work on them in any order. A join
// releases what they made in ticket order. Two joins:
//
//   koibl_cjoin  concatenation: each ticket makes a sequence of words, written
//               into chunks of a koibl_pool; the join's owner reads the
//               oldest ticket's chunks as they come (the head streams).
//   KOIBL_MJOIN  a monoid: each ticket makes a value; the join keeps the
//               disjoint runs of tickets it has, each with the in-order
//               combination of its values. A ticket merges with its
//               neighbours' runs: at most two combines. Released in order as
//               an exclusive scan, or read as the head run's total.
//
// A join has one owner: the stage instance that inserts into it and reads
// from it (an instance runs on one tile at a time, so it needs no atomics).
// Producers send it descriptors through an ordinary koibl queue. A join
// holds tickets h .. h + W - 1, h the oldest it hasn't released; a producer
// may write ticket s only once s < h + W (koibl_join_admits).
//
// The pool's rule keeps it from deadlocking (R15 "Bounds and forward
// progress"): a chunk for a ticket younger than the head is taken only if
// more than `keep` chunks are free, so the head's producer always finds one.
// Every layout here is 32-bit words, so BlackParrot (RV64), the tiles and
// x86 agree on it.

/* ------------------------------------------------------------ tickets */

// The next ticket from a counter word (in the producers' cell's DRAM).
static inline uint32_t koibl_ticket_take(koibl_dptr counter) {
    return (uint32_t)koibl_atomic_add((volatile int32_t *)koibl_ptr(counter), 1);
}

/* ------------------------------------------------------------ chunk pool */

// cap chunks of `words` data words each. avail and take are shared (amoadd);
// put is the freeing owner's. The ring holds the free chunks' indices.
// gen goes up on every give and every failed take: a producer that found no
// chunk waits on it (koibl_yield_on(&p->gen, seen), seen read before the
// take), not on avail, whose failed takes lower and restore it (an ABA: the
// waiter could sleep through a chunk coming free; milestone14.md Q10).
typedef struct {
    volatile int32_t avail;
    volatile int32_t gen;    int32_t _p0[6];
    volatile int32_t take;   int32_t _p1[7];
    int32_t put;             int32_t _p2[7];
    uint32_t cap, words;     int32_t _p3[6];
    volatile int32_t ring[];               // cap, then the chunks
} koibl_pool;

_Static_assert(sizeof(koibl_pool) == 128, "koibl_pool_setup writes a 32-word header");

// A chunk: [0] words used, [1] next chunk in its ticket's list (-1: none),
// then the data.
#define KOIBL_CHUNK_HEAD 2u
static inline uint32_t koibl_pool_bytes(uint32_t cap, uint32_t words) {
    return (uint32_t)sizeof(koibl_pool) + 4u * cap + 4u * cap * (KOIBL_CHUNK_HEAD + words);
}
static inline uint32_t *koibl_chunk(koibl_pool *p, int32_t c) {
    return (uint32_t *)(p->ring + p->cap) + (uint32_t)c * (KOIBL_CHUNK_HEAD + p->words);
}
// A free chunk, or -1. keep: chunks that must stay free (0 for the head
// ticket's producer, the reserve for the others).
static inline int32_t koibl_pool_take(koibl_pool *p, uint32_t keep) {
    const int32_t r = koibl_atomic_add(&p->avail, -1);
    if (r <= (int32_t)keep) {
        koibl_atomic_add(&p->avail, 1);
        koibl_atomic_add(&p->gen, 1);           // avail went down and up: wake the waiters
        return -1;
    }
    const int32_t t = koibl_atomic_add(&p->take, 1);
    return p->ring[(uint32_t)t & (p->cap - 1u)];
}
// The owner gives a chunk back (it is the only one that does).
static inline void koibl_pool_give(koibl_pool *p, int32_t c) {
    p->ring[(uint32_t)p->put & (p->cap - 1u)] = c;
    p->put++;
    koibl_mem_fence();                      // the ring entry before the credit
    koibl_atomic_add(&p->avail, 1);
    koibl_atomic_add(&p->gen, 1);
}

/* ------------------------------------------------------------ join header */

// Every join starts with this. h is published for producers (koibl_join_admits).
typedef struct {
    volatile int32_t h;      int32_t _p0[7];
    uint32_t W, off, error;   int32_t _p1[5];
} koibl_join_head;

_Static_assert(sizeof(koibl_join_head) == 64, "koibl_join_head");

static inline int koibl_join_admits(const koibl_join_head *j, uint32_t s) { return s - (uint32_t)j->h < j->W; }
static inline uint32_t koibl_join_h(const koibl_join_head *j) { return (uint32_t)j->h; }

/* ------------------------------------------------------------ concatenation */

typedef struct { int32_t first, last; uint32_t closed, word; } koibl_cslot;
typedef struct { koibl_join_head hd; koibl_cslot slot[]; } koibl_cjoin;

static inline uint32_t koibl_cjoin_bytes(uint32_t wn) { return (uint32_t)sizeof(koibl_cjoin) + wn * (uint32_t)sizeof(koibl_cslot); }
static inline koibl_cslot *koibl_cjoin_slot(koibl_cjoin *j, uint32_t s) { return &j->slot[s & (j->hd.W - 1u)]; }

// Descriptors producers send the owner: {ticket, chunk} or {ticket, CLOSE | word}.
#define KOIBL_CJOIN_CLOSE 0x80000000u
static inline void koibl_cjoin_insert(koibl_cjoin *j, koibl_pool *p, uint32_t s, uint32_t d) {
    if (s - (uint32_t)j->hd.h >= j->hd.W) { j->hd.error |= 1u; return; }   // outside the window
    koibl_cslot *sl = koibl_cjoin_slot(j, s);
    if (d & KOIBL_CJOIN_CLOSE) { sl->closed = 1; sl->word = d & ~KOIBL_CJOIN_CLOSE; return; }
    const int32_t c = (int32_t)d;
    koibl_chunk(p, c)[1] = (uint32_t)-1;
    if (sl->first < 0) sl->first = c; else koibl_chunk(p, sl->last)[1] = (uint32_t)c;
    sl->last = c;
}
// The head ticket's next words: a pointer and a count (0: none yet).
static inline const uint32_t *koibl_cjoin_peek(koibl_cjoin *j, koibl_pool *p, uint32_t *n) {
    koibl_cslot *sl = koibl_cjoin_slot(j, (uint32_t)j->hd.h);
    if (sl->first < 0) { *n = 0; return 0; }
    const uint32_t *c = koibl_chunk(p, sl->first);
    *n = c[0] - j->hd.off;
    return c + KOIBL_CHUNK_HEAD + j->hd.off;
}
// k of those words read; a chunk read to its end goes back to the pool.
static inline void koibl_cjoin_consume(koibl_cjoin *j, koibl_pool *p, uint32_t k) {
    koibl_cslot *sl = koibl_cjoin_slot(j, (uint32_t)j->hd.h);
    const uint32_t *c = koibl_chunk(p, sl->first);
    j->hd.off += k;
    if (j->hd.off < c[0]) return;
    const int32_t next = (int32_t)c[1], done = sl->first;
    j->hd.off = 0;
    sl->first = next;
    if (next < 0) sl->last = -1;
    koibl_pool_give(p, done);
}
// 1 if the head ticket is closed and read to its end; *word: its close word.
static inline int koibl_cjoin_head_done(koibl_cjoin *j, uint32_t *word) {
    koibl_cslot *sl = koibl_cjoin_slot(j, (uint32_t)j->hd.h);
    if (sl->first >= 0 || !sl->closed) return 0;
    *word = sl->word;
    return 1;
}
// Releases the head ticket (after koibl_cjoin_head_done).
static inline void koibl_cjoin_release(koibl_cjoin *j) {
    koibl_cslot *sl = koibl_cjoin_slot(j, (uint32_t)j->hd.h);
    sl->first = sl->last = -1;
    sl->closed = 0;
    j->hd.h = j->hd.h + 1;
}
// Owner's first step: an empty join (h = 0 was written by the host).
static inline void koibl_cjoin_init(koibl_cjoin *j, uint32_t wn) {
    j->hd.W = wn; j->hd.off = 0; j->hd.error = 0;
    for (uint32_t i = 0; i < wn; i++) j->slot[i] = (koibl_cslot){ -1, -1, 0, 0 };
}

/* ------------------------------------------------------------ monoid join */

// KOIBL_MJOIN_DEFINE(name, T, op): a join for values of type T (32-bit words
// only) with associative T op(T a, T b) (a first). Each slot holds its own
// value (for the scan) and, at a run's first slot, the run's last ticket and
// value; at its last slot, its first ticket. The run that starts at h holds
// acc op (its values), acc being every released ticket's values combined, so
// popping the head never needs an inverse.
#define KOIBL_MJOIN_DEFINE(name, T, op)                                                         \
typedef struct { uint32_t done, start, end, _p; T own, run; } name##_slot;                    \
typedef struct { koibl_join_head hd; T acc; name##_slot slot[]; } name##_join;                  \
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
__host__ static inline void koibl_pool_setup(koibl_dptr pool, uint32_t cap, uint32_t words) {
    int32_t hd[32] = { 0 };
    hd[0] = (int32_t)cap;                  // avail
    hd[16] = (int32_t)cap;                 // put: the ring's first cap entries are filled
    hd[24] = (int32_t)cap;
    hd[25] = (int32_t)words;
    koibl_write(pool, hd, sizeof hd);
    for (uint32_t i = 0; i < cap; i++) {
        const int32_t c = (int32_t)i;
        koibl_write(pool + (uint32_t)sizeof hd + 4u * i, &c, 4);
    }
}
__host__ static inline void koibl_join_setup(koibl_dptr join, uint32_t wn) {
    int32_t hd[16] = { 0 };
    hd[8] = (int32_t)wn;                   // W: producers read it before the owner's first step
    koibl_write(join, hd, sizeof hd);
}

/* ------------------------------------------------------------ look-back scan */

// Decoupled look-back (milestone10.md 4.1, R15 "Parallel scans"): an
// exclusive scan with no owner. Ticket s publishes its block's total (A),
// walks back over its predecessors' descriptors, combining totals until it
// meets an inclusive prefix (P), then publishes its own inclusive prefix.
// A predecessor that has published nothing yet is waited for with
// koibl_yield_on on its state word; the oldest ticket without a total
// never waits, so the walk can't deadlock.
//
// One descriptor per ticket, [state, aggregate[mw], inclusive[mw]] words,
// for at most `tickets` tickets: each field is written once, before the state
// that announces it, so a reader that sees the state reads a settled value.
// (A ring of descriptors reused by ticket s + W needs more care: a slow walker
// may still be reading slot s; milestone10.md M10-Q4.) Values are mw 32-bit
// words; one tile in a cell, or a CPU thread, may be any ticket.
typedef struct {
    uint32_t tickets, mw;    int32_t _p[6];
    volatile int32_t w[];                  // tickets descriptors
} koibl_lookback;

#define KOIBL_LB_EMPTY 0
#define KOIBL_LB_AGG 1
#define KOIBL_LB_INCL 2
static inline uint32_t koibl_lookback_bytes(uint32_t tickets, uint32_t mw) {
    return (uint32_t)sizeof(koibl_lookback) + 4u * tickets * (1u + 2u * mw);
}
static inline volatile int32_t *koibl__lb_desc(koibl_lookback *lb, uint32_t s) {
    return lb->w + s * (1u + 2u * lb->mw);
}
// Ticket s's field (KOIBL_LB_AGG or _INCL) := the value at v, then its state.
static inline void koibl__lb_publish(koibl_lookback *lb, uint32_t s, int32_t state, const void *v) {
    volatile int32_t *d = koibl__lb_desc(lb, s);
    const int32_t *src = (const int32_t *)v;
    volatile int32_t *f = d + 1 + (state == KOIBL_LB_INCL ? lb->mw : 0u);
    for (uint32_t i = 0; i < lb->mw; i++) f[i] = src[i];
    koibl_mem_fence();                     // the value before the state that announces it
    d[0] = state;
}
// Ticket t's state, once it has one (waits on its word), and its value: the
// inclusive prefix if the state is KOIBL_LB_INCL, else the block's total.
static inline int32_t koibl__lb_read(koibl_lookback *lb, uint32_t t, void *v) {
    volatile int32_t *d = koibl__lb_desc(lb, t);
    int32_t st;
    while ((st = d[0]) == KOIBL_LB_EMPTY) koibl_yield_on(d, KOIBL_LB_EMPTY);
    koibl_mem_fence();                     // the state before the value (CPU threads)
    volatile int32_t *f = d + 1 + (st == KOIBL_LB_INCL ? lb->mw : 0u);
    int32_t *dst = (int32_t *)v;
    for (uint32_t i = 0; i < lb->mw; i++) dst[i] = f[i];
    return st;
}
// KOIBL_LOOKBACK_SCAN(lb, s, T, op, identity, total, prefix): ticket s with
// block total `total` (T, an associative op(a, b), a first) sets prefix to
// op of every earlier ticket's total, and publishes its inclusive prefix.
#define KOIBL_LOOKBACK_SCAN(lb, s, T, op, identity, total, prefix)                    \
    do {                                                                               \
        koibl_lookback *lb_ = (lb);                                                    \
        const uint32_t s_ = (s);                                                       \
        const T tot_ = (total);                                                        \
        T agg_ = (identity);                                                           \
        if (s_ == 0) {                                                                 \
            koibl__lb_publish(lb_, 0, KOIBL_LB_INCL, &tot_);                           \
        } else {                                                                       \
            koibl__lb_publish(lb_, s_, KOIBL_LB_AGG, &tot_);                           \
            for (uint32_t t_ = s_ - 1u;; t_--) {                                       \
                T v_;                                                                  \
                const int32_t st_ = koibl__lb_read(lb_, t_, &v_);                      \
                agg_ = op(v_, agg_);                                                   \
                if (st_ == KOIBL_LB_INCL) break;                                       \
            }                                                                          \
            const T inc_ = op(agg_, tot_);                                             \
            koibl__lb_publish(lb_, s_, KOIBL_LB_INCL, &inc_);                          \
        }                                                                              \
        (prefix) = agg_;                                                               \
    } while (0)

// Before a run: every descriptor empty.
__host__ static inline void koibl_lookback_setup(koibl_dptr lb, uint32_t tickets, uint32_t mw) {
    int32_t hd[8] = { (int32_t)tickets, (int32_t)mw };
    koibl_write(lb, hd, sizeof hd);
    static const int32_t zero[64];
    const uint32_t words = tickets * (1u + 2u * mw);
    for (uint32_t i = 0; i < words; i += 64) {
        const uint32_t n = words - i < 64 ? words - i : 64;
        koibl_write(lb + (uint32_t)sizeof hd + 4u * i, zero, 4u * n);
    }
}

#ifdef KOIBL_PLATFORM_BP
/* ================================================================
 * BlackParrot: reaching the tiles and their DRAM (milestone1.md, P6)
 * ================================================================ */
// koibl host side on BlackParrot (docs/planning/milestone1.md, P6).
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
#ifndef KOIBL_BP_ORIGIN_X
#define KOIBL_BP_ORIGIN_X 2
#endif
#ifndef KOIBL_BP_ORIGIN_Y
#define KOIBL_BP_ORIGIN_Y 2
#endif

#define KOIBL_BP_MMIO_TILE (3ull << 38)

// A pointer to the word at byte address `local` in tile (x, y)'s memory
// (x, y relative to the tile group origin).
static inline volatile uint32_t *koibl_bp_tile_ptr(int x, int y, uint32_t local) {
    uint64_t a = KOIBL_BP_MMIO_TILE
               | ((uint64_t)(KOIBL_BP_ORIGIN_Y + y) << 25)
               | ((uint64_t)(KOIBL_BP_ORIGIN_X + x) << 18)
               | (local & 0x3fffcu);
    return (volatile uint32_t *)(uintptr_t)a;
}

// A pointer to the word at manycore DRAM address `eva` (bit 31 set, e.g. the
// koibl heap at 0x81800000), through the vcache window: top bits 0b10, word
// EPA in bits [2, 29), vcache x in [29, 36), and bit 36 selecting the south
// vcache row (bp_me_manycore_mmio.sv:149-155). The EPA and vcache follow the
// tiles' own hash with IPOLY off (bsg_manycore_dram_hash_function.sv): bit 5
// picks the column, bit 6 north (0) or south (1), and the word EPA is
// {eva[30:7], eva[4:2]}. Loads and stores go to the same vcache lines the
// tiles use, so they are coherent with the tiles; BlackParrot's own caches
// are not involved.
static inline volatile uint32_t *koibl_bp_dram_ptr(uint32_t eva) {
    uint64_t epa = ((uint64_t)((eva >> 7) & 0xffffffu) << 3) | ((eva >> 2) & 7u);
    uint64_t a = (2ull << 38)
               | ((uint64_t)((eva >> 6) & 1u) << 36)
               | ((uint64_t)(KOIBL_BP_ORIGIN_X + ((eva >> 5) & 1u)) << 29)
               | (epa << 2);
    return (volatile uint32_t *)(uintptr_t)a;
}
static inline void koibl_bp_dram_write(uint32_t eva, const uint32_t *src, uint32_t words) {
    for (uint32_t i = 0; i < words; i++) *koibl_bp_dram_ptr(eva + 4 * i) = src[i];
}
static inline void koibl_bp_dram_read(uint32_t eva, uint32_t *dst, uint32_t words) {
    for (uint32_t i = 0; i < words; i++) dst[i] = *koibl_bp_dram_ptr(eva + 4 * i);
}

static inline void koibl_bp_store(int x, int y, uint32_t local, uint32_t v) {
    *koibl_bp_tile_ptr(x, y, local) = v;
}
static inline uint32_t koibl_bp_load(int x, int y, uint32_t local) {
    return *koibl_bp_tile_ptr(x, y, local);
}
// BlackParrot and the manycore share one clock (bsg_hammerblade.sv: both
// take clk_i), so cycle counts are manycore cycles.
static inline uint64_t koibl_bp_cycles(void) {
    uint64_t c;
    __asm__ __volatile__("rdcycle %0" : "=r"(c));
    return c;
}
static inline void koibl_bp_fence(void) { __asm__ __volatile__("fence" ::: "memory"); }

// Poll a tile word until it equals `want`; returns the number of loads.
static inline uint32_t koibl_bp_wait_eq(int x, int y, uint32_t local, uint32_t want) {
    uint32_t n = 1;
    while (koibl_bp_load(x, y, local) != want) n++;
    return n;
}

// Printing without printf: through BlackParrot's putchar (host EPA 0x1000).
static inline void koibl_bp_puts(const char *s) { while (*s) bp_cprint(*s++); }
static inline void koibl_bp_putu(uint64_t v) {
    char b[24]; int i = 0;
    do { b[i++] = '0' + v % 10; v /= 10; } while (v);
    while (i) bp_cprint(b[--i]);
}
static inline void koibl_bp_putx(uint32_t v) {
    koibl_bp_puts("0x");
    for (int s = 28; s >= 0; s -= 4) bp_hprint((v >> s) & 0xf);
}
// v / d with two decimals
static inline void koibl_bp_putfix(uint64_t v, uint64_t d) {
    uint64_t c = (v * 100 + d / 2) / d;
    koibl_bp_putu(c / 100); bp_cprint('.');
    bp_cprint('0' + (c / 10) % 10); bp_cprint('0' + c % 10);
}
#endif

#endif /* KOIBL_H */

#if defined(KOIBL_IMPLEMENTATION) && !defined(KOIBL__IMPLEMENTED)
#define KOIBL__IMPLEMENTED

#ifdef KOIBL__TILE
// -DKOIBL_RT_OS (milestone15.md H0): the tile runtime at -Os, the program's
// stages as built (koiblcc: -O2). The I-cache, not the instruction count,
// sets these programs' speed (milestone14.md 4.5).
#ifdef KOIBL_RT_OS
#pragma GCC push_options
#pragma GCC optimize("Os")
#endif
#if !defined(KOIBL_IMPL_WORKER) && !defined(KOIBL_IMPL_BRIDGE) && !defined(KOIBL_IMPL_MAIN)
#define KOIBL_IMPL_WORKER 1
#define KOIBL_IMPL_BRIDGE 1
#define KOIBL_IMPL_MAIN 1
#endif

// A ring's words (the bridges and spsc queues, below; the format is in the
// bridges' comment).
#define R_TAIL   0      // position, and KOIBL_TAIL_CLOSED (the producer stores it, after the frame)
#define R_HEAD   4      // position: words consumed (the consumer stores it; the producer reads it)
#define R_DATA   8
static inline volatile int *ring_word(uint32_t ring, uint32_t i) { return (volatile int *)(ring + 4u * i); }
static inline uint32_t ring_adv(uint32_t p, uint32_t n, uint32_t size) { p += n; return p >= 2u * size ? p - 2u * size : p; }
static inline uint32_t ring_used(uint32_t t, uint32_t h, uint32_t size) { return t >= h ? t - h : t + 2u * size - h; }
static inline uint32_t ring_slot(uint32_t p, uint32_t size) { return R_DATA + (p >= size ? p - size : p); }

#ifdef KOIBL_IMPL_WORKER
/* ================================================================
 * Tiles: the worker loop
 * ================================================================ */
// koibl worker loop (see the step API above).
//
// The cell's ready masks in DRAM say which stages may run (milestone14.md
// P3-P5). A worker claims one, copies its descriptor's static words
// (fetch) into DMEM, and runs a step; it keeps no table of the stages.
#include "bsg_set_tile_x_y.h"   // bsg_x, bsg_y for bsg_fail()




typedef struct {
    KOIBL__IMG_FIELDS                   // the stage's koibl_stage_img, copied (fetch)
    koibl_rt_stage *s;                  // the DRAM descriptor (flags live there)
    int j;                              // its number in the cell (its mask bit)
    int closed;                         // its closed outputs, as last read (bound 0 on each)
} local_stage;

// The running stage's descriptor (milestone14.md P5: no per-stage table in
// DMEM), fetched from DRAM when the tile claims it; kept while the tile
// runs it again (cl_j). pl: a polled stage's, for its test.
static local_stage cl, pl;
static int cl_j;
#ifdef KOIBL_HWCTX
int pool[KOIBL_BUF_WORDS] __asm__("koibl__pool");   // koibl_emit_n needs to know where it is
#else
static int pool[KOIBL_BUF_WORDS];
#endif
// The step's koibl_io, at the same DMEM address on every tile: a blocking
// stage keeps its io pointer while it moves between tiles.
static koibl_io io;
#ifndef KOIBL_HWCTX
void *koibl__state;
#endif
static local_stage *cur;                // the stage whose step is running (koibl_close)
static uint32_t mine0;                  // stages 0-31 this tile may run (their tile rectangles)
static volatile int *mymask;            // all its words (the control block)
#ifdef KOIBL_HWCTX
static uint32_t mine_any;               // 0: every stage it may run lives in a context
#endif
#ifdef KOIBL_HWSCHED
// this tile's design C unit (rtl/koibl_sched/koibl_sched_c.sv): tile EPA
// words 0x2000-0x20ff, by koibl_tile's switch
#define KOIBL__HU_BYTE 0x8000
enum { KOIBL__HU_TAKE = 0, KOIBL__HU_RELEASE = 1, KOIBL__HU_WAKE = 2, KOIBL__HU_BASE = 8, KOIBL__HU_STRIDE = 9,
       KOIBL__HU_WORDS = 10, KOIBL__HU_ALLOW = 11, KOIBL__HU_SUMMARY = 12, KOIBL__HU_DONE = 13, KOIBL__HU_N = 14,
       KOIBL__HU_ME = 15, KOIBL__HU_TILES = 16, KOIBL__HU_STAT = 24 };
static volatile int *hu;
#endif
// -DKOIBL_READY_STATS (milestone14.md P4): per tile, then summed into words 3-7
// of the done_count line: rounds, claims, claims that ran no step, clears of
// a bit (idle_bit), wake-ups (amoor on the ready word); the hb host prints them.
#ifdef KOIBL_READY_STATS
static uint32_t st_n[5];
#define KOIBL__ST(k) (st_n[k]++)
#else
#define KOIBL__ST(k) ((void)0)
#endif
// Ready masks (milestone14.md P3, P5): bit j & 31 of ready word j >> 5 is
// the cell's stage j.
// A set bit says "test it"; the events that may make a stage runnable set
// the bits of the stages they may wake, read from the atomics' old values
// (as the x86 runtime, 4.3). Stages with an spsc, spill, drain or spmc port
// (the bridges, host queues) are polled, and so are the stages waiting on a
// word (koibl_yield_on), through the waiting word.
static volatile int *ctl;                // the control block (KOIBL__CTL_BYTES)
static int nw;                           // its mask words
static int rbulk;
// -DKOIBL_HWSCHED (milestone15.md H2): each tile's design C unit takes
// and releases the stages (koibl_tile, hetero type 9). Its home words are
// the ready masks: home v is mask word v, its ready word line v's word 1 and
// its running word word 2 (so the waiting word moves to word 5); the
// summary is line 0's word 6, and a wake-up sets the home's summary bit too.
#ifdef KOIBL_HWSCHED
#define KOIBL__SUM(w) koibl_amoor(ctl + KOIBL__SUMW, (int)(1u << (w)))
#else
#define KOIBL__SUM(w) ((void)0)
#endif
#ifdef KOIBL_HWCTX
#define KOIBL__HOT14 ".text.koibl_wk.14"
#else
#define KOIBL__HOT14 ".text.koibl_hot.14"
#endif
static inline void wake_j(int j) { KOIBL__ST(4); koibl_amoor(ctl + 8 * (j >> 5) + 1, (int)(1u << (j & 31))); KOIBL__SUM(j >> 5); }
// Stages lo..hi (r: lo | hi << 16; lo > hi: none).
static void __attribute__((noinline, section(KOIBL__HOT14))) wake_r(uint32_t r) {
    int lo = (int)(r & 0xffffu);
    const int hi = (int)(r >> 16);
    while (lo <= hi) {
        const int w = lo >> 5, e = (w << 5) + 31 < hi ? (w << 5) + 31 : hi;
        KOIBL__ST(4);
        koibl_amoor(ctl + 8 * w + 1, (int)((0xffffffffu << (lo & 31)) & (0xffffffffu >> (31 - (e & 31)))));
        KOIBL__SUM(w);
        lo = e + 1;
    }
}
// The lowest set bit of v != 0. Not __builtin_ctz: without Zbb it calls
// libgcc's __ctzsi2, out in the program's text, where it evicted the hot
// runtime's lines from the I-cache (switch 0.99x to 1.30x of the scan as
// the build moved it).
static inline __attribute__((always_inline)) int low_bit(uint32_t v) {
    int j = 0;
    while (!(v & 1u)) { v >>= 1; j++; }
    return j;
}
// q's consumers may run (out of line, after the hot runtime: commit and pop
// only test whether to call it).
#ifdef KOIBL_HWCTX
static void ring_bells(volatile uint32_t *m);
static void ctx_all_done(void);
// The workers' stages in range r, and the contexts that wait in m. Mostly
// there are none of either, on every pop of a full queue: that much is short,
// and sits beside the pop (KOIBL__MQ_SET).
static void __attribute__((noinline, section(".text.koibl_mq.0"))) wake_q(uint32_t r, volatile uint32_t *m) {
    const uint32_t any = m[0] | m[1];
    if ((r & 0xffffu) <= r >> 16) wake_r(r);
    if (any) ring_bells(m);
}
static inline void wake_c(koibl_mpmc *q) { wake_q(q->wk_c, q->bell_c); }
static inline void wake_closed(koibl_mpmc *q) { koibl_fence(); wake_c(q); }    // the change before the look (ring_bells)
#else
static inline void wake_c(koibl_mpmc *q) { wake_r(q->wk_c); }
static inline void wake_closed(koibl_mpmc *q) { wake_c(q); }
#endif
// ready on q went from old to old + n (a commit, or a pop's give-back; pops
// in flight take it below 0): did it reach its consumers' batch b (Q2)? A
// partial batch waits for an idle tile (poll). Bulk: only the close wakes.
static inline void wake_ready(koibl_mpmc *q, int old, int n, int b) {
    if (old < b && old + n >= b && !rbulk) wake_c(q);
}
// Credits on q went from oc to oc + n: past what a producer waits for? max:
// the most it could be (local_stage.in_max, out_max, from wk_b); what the
// producers did wait for so far is in wk_b itself.
#ifndef KOIBL_HWCTX
static void __attribute__((noinline, section(".text.koibl_cold"))) wake_p(koibl_mpmc *q, int oc, int n) {
    const uint32_t b = q->wk_b;                 // after the credits (an amoadd); a stage that waits: koibl__emit_wait
    if (oc < (int)(b >> 24) && oc + n >= (int)(b & 255u)) wake_r(q->wk_p);
}
static inline void wake_credits(koibl_mpmc *q, int oc, int n, int max) {
    if (__builtin_expect(n > 0 && oc < max, 0)) wake_p(q, oc, n);
}
#else
/* A producer asks for room once it knows how much (*from user*: "producers,
 * instead of over reserving room, should write their data into a buffer,
 * then request an exact amount in the queue"): its step's items are in the
 * tile's output buffer, and the commit takes exactly their number of slots.
 * No step waits for room first, and none is reserved and given back.
 *
 * The producers of a full koibl_mpmc take turns (*from user*: "take producer
 * output in order and stall until there is enough room in the queue for the
 * next producer"). One whose items don't fit leaves them beside the queue
 * (park: the output buffer is every stage's) and joins the round. Its stage
 * goes on, and what it emits next goes there too, until no frame is free
 * for another buffer-full: then it waits. Who makes room moves them: of the
 * next producer's, after the one served last, as many as fit without
 * splitting a group (koibl_emit_n); if not even its first group does,
 * everybody waits for that. What is left waits for its next turn. So no room
 * is held for a stage that isn't running, and none wakes for nothing. These
 * items don't count in the queue's capacity. How many frames a producer has
 * is the host's choice (koibl_queue_wait_items).
 *
 * A frame is what a commit left: how many items (bits 0-7), how many of them
 * have gone already (8-15), where they were in the output buffer (16-23),
 * and whether some belong together (24); then the group marks (group_bits),
 * as they were; then the items.
 *
 * A producer's word: its items there (bits 0-8), its frames in use (9-12),
 * KOIBL__HOME_WAY, KOIBL__SHUT, KOIBL__WAITS, whom to wake (16-27), and its
 * first frame in use (28-31). The producer adds its frames in
 * one amoadd; the gate's holder takes items and frames, in one amoadd. So
 * neither waits for the other, and each amoadd's result tells who has to set
 * the producer's bit in the round: the producer, if it had no frame there;
 * the gate's holder, who cleared the bit first, if something is left or came
 * meanwhile. Only the gate's holder touches a frame in use.
 *
 * While someone waits, credits is KOIBL__TURNS less than the free slots:
 * every commit then fails by itself, and a newcomer joins the round too;
 * and who gives room back sees it in the amoadd's result. Nothing else
 * changes on the path of a queue that isn't full.
 *
 * One tile hands out turns at a time (gate); another that comes adds one
 * and leaves, and the first looks again. Who changes something looks for
 * waiting producers after it, and who waits looks at the room after it said
 * so, so no turn is lost.
 *
 * Two cases where a stalled round could stop the graph:
 * - A producer with several outputs waits in each one's round at once, with
 *   nothing reserved, so two such can't wait for each other.
 * - A consumer may wait elsewhere for a producer that is stalled here behind
 *   a larger one. So while no consumer is popping (koibl_mpmc.popping: from
 *   a pop to its next wait or the end of its step), whoever's first group
 *   fits goes. */
static void lane_ring(uint32_t home);
// What runs when a queue is full is seldom in the I-cache, so its bytes cost
// more than its instructions: each 16 are a round trip.
#define KOIBL__SMALL(n) __attribute__((noinline, optimize("Os"), section(".text.koibl_mq." #n)))
// No frame free for a producer's next step (w: its word)? Then who takes one wakes it.
static int __attribute__((noinline, section(".text.koibl_mq.9"))) no_frame(volatile uint32_t *w) {
    const int f = KOIBL__FRAMES(w[0]), steps = KOIBL__AREA_STEPS(w[1]);
    return f >= steps && KOIBL__FRAMES(koibl_amoor((volatile int *)w, (int)KOIBL__WAITS)) >= steps;
}
// The next producer that waits, after `last`; -1: none.
#ifndef KOIBL__HELP
#define KOIBL__HELP 1
#endif
static KOIBL__SMALL(4) int round_next(const volatile uint32_t *m, int nw, int last) {
    const int s = last + 1;
    int w = s >> 5;
    uint32_t some = 0xffffffffu << (s & 31);
    for (int k = 0; k <= nw; k++, w++) {
        if (w >= nw) w -= nw;
        const uint32_t v = m[w] & some;
        if (v) return 32 * w + low_bit(v);
        some = 0xffffffffu;
    }
    return -1;
}
// Output o's items (x) are in the queue or beside it: its group marks go.
uint32_t koibl__group_bits[KOIBL_BUF_WORDS / 32 + 2];
#define group_bits koibl__group_bits
#define group_outs koibl__group_bits[KOIBL_BUF_WORDS / 32 + 1]   // the outputs that have any
static inline void group_done(int n_out, int n, int o) {
    if (__builtin_expect(!(group_outs >> o & 1u), 1)) return;
    group_outs &= ~(1u << o);
    if (!group_outs) {                    // nobody else's
        for (int i = 0; i < KOIBL_BUF_WORDS / 32; i++) group_bits[i] = 0;
        return;
    }
    const uint32_t at = (uint32_t)(o * KOIBL__SHARE(n_out)), end = at + (uint32_t)n;
    for (uint32_t i = at >> 5; 32u * i < end; i++) {
        uint32_t v = 0xffffffffu;
        if (32u * i < at) v <<= at & 31u;
        if (end - 32u * i < 32u) v &= ~(0xffffffffu << (end & 31u));
        group_bits[i] &= ~v;
    }
}
static inline void mq_shut(koibl_mpmc *q) {
    koibl_amoadd(&q->open, -1);
    wake_closed(q);
}
// n items into q, their room taken: ready before. The items' room is free or
// about to be (koibl_mpmc_put); a consumer that claims one before its
// mark lands waits for it, so one fence is enough: what the stage wrote,
// and the values, before the marks.
static int __attribute__((noinline, section(".text.koibl_mq.7"))) mq_fill(koibl_mpmc *q, const int *items, int n, int cap) {
    const int t = koibl_amoadd(&q->tail, n), m = cap - 1;
    koibl_mpmc_put(q, items, t, n, m);
    koibl_fence();
    koibl_mpmc_mark(q, t, n, m, 1);
    return koibl_amoadd(&q->ready, n);
}
// The same, for a commit with groups (bits: its marks; at: where its first
// item was in the output buffer): a bridge's q_p keeps them, in its slots.
static int __attribute__((noinline, section(".text.koibl_cold"))) mq_fill_groups(koibl_mpmc *q, const int *items, int n, int cap, const uint32_t *bits, uint32_t at) {
    if (!q->marks) return mq_fill(q, items, n, cap);
    const int t = koibl_amoadd(&q->tail, n), m = cap - 1;
    volatile int *const slot = q->slot;
    koibl_mpmc_put(q, items, t, n, m);
    koibl_fence();
    uint32_t v = bits[at >> 5] >> (at & 31u);        // a load a word: it may be in DRAM
    for (int i = 0; i < n; i++) {
        slot[2 * ((t + i) & m)] = t + i + 1 + (int)(v & 1u);
        v >>= 1;
        if (!(++at & 31u)) v = bits[at >> 5];
    }
    return koibl_amoadd(&q->ready, n);
}
// After the producers' words: the size of the first group each has waiting,
// valid while its bit is set. So whether a turn is of use is one load away.
static inline volatile uint32_t *round_first(volatile uint32_t *m, int n_prod) { return m + ((n_prod + 31) >> 5) + 2 * n_prod; }
// n of a commit's items fit: how many go without splitting a group. bits:
// its marks; at: where its first item was in the output buffer.
static KOIBL__SMALL(4) int whole_groups(const uint32_t *bits, uint32_t at, int n) {
    uint32_t i = at + (uint32_t)n, v = bits[i >> 5];
    while (n && v >> (i & 31u) & 1u) { n--; if (!(i-- & 31u)) v = bits[i >> 5]; }
    return n;
}
// The size of the group at item at, of n items (bits: in the tile, or in DRAM: a load a word).
static inline __attribute__((always_inline)) int first_group(const uint32_t *bits, uint32_t at, int n) {
    int size = 1;
    uint32_t i = at + 1u, v = bits[i >> 5] >> (i & 31u);
    while (size < n && v & 1u) { size++; v >>= 1; if (!(++i & 31u)) v = bits[i >> 5]; }
    return size;
}
// How much of what a producer (w, a) has waiting fits in `free` slots, its
// first group at least: whole frames | items << 4.
// (Nothing through pointers: a stage's stack is in DRAM.)
static KOIBL__SMALL(4) int round_take(const koibl_mpmc *q, uint32_t w, uint32_t a, int free) {
    int k = 0, sum = 0;
    for (uint32_t h = w >> 28; k < KOIBL__FRAMES(w); k++) {
        const uint32_t *const p = (const uint32_t *)q->park + KOIBL__AREA_AT(a) + h * KOIBL__AREA_SIZE(a);
        const uint32_t f = p[0];
        const int c = (int)(f & 255u);
        if (sum + c > free) {                        // the groups of this one that fit
            const int n = free - sum;
            sum += n && f >> 24 ? whole_groups(p + 1, (f >> 16 & 255u) + (f >> 8 & 255u), n) : n;
            break;
        }
        sum += c;
        if ((int)++h == KOIBL__AREA_STEPS(a)) h = 0;
    }
    return k | sum << 4;
}
#ifndef KOIBL__TEST_STRICT                           // tests/ctxturns hangs without this
// Producer j's first group doesn't fit (need: its size), and no consumer is
// popping: the next producer with one that does; or, negative, the smallest
// first group.
static int __attribute__((noinline, section(".text.koibl_cold"))) round_any(koibl_mpmc *q, int j, int free, int need) {
    if (!free) return -1;                        // full: no need to look at them all
    const int np = q->n_prod, nw = (np + 31) >> 5;
    volatile uint32_t *const m = round_of(q), *const first = round_first(m, np);
    for (int i = round_next(m, nw, j); i != j; i = round_next(m, nw, i)) {
        const int size = (int)first[i];
        if (size <= free) return i;
        if (size < need) need = size;
    }
    return -need;
}
#endif
#define KOIBL__ASKED (1 << 29)
static KOIBL__SMALL(4) void koibl__hand_out(koibl_mpmc *q) {
    if (koibl_amoadd(&q->gate, 1)) return;           // whoever is inside looks again
    volatile uint32_t *const m = round_of(q);
    const int np = q->n_prod, nw = (np + 31) >> 5;
    volatile uint32_t *const first = round_first(m, np);
    int seen;
    do {
        // Mostly a consumer comes for one turn, so round trips are what this
        // costs: loads go out together, and what the last one here knew of
        // the next turn is kept (need, next).
        int last = q->turn, turns = q->turns, free = q->credits, j = q->next;
        const uint32_t b = q->wk_b;
        const int cap = q->cap, popping = q->popping;
        seen = q->gate;
        koibl_fence();
        free += KOIBL__TURNS;                        // at least so many slots are: only the gate's holder takes room now
        if (!turns) j = -1;
        for (;;) {
            if (j < 0) {
                j = round_next(m, nw, last);
                if (j < 0) {
                    if (!turns) break;
                    koibl_amoadd(&q->credits, KOIBL__TURNS);
                    turns = 0;
                    q->turn = last;
                    q->turns = 0;
                    koibl_fence();
                    continue;                        // one that joined before that may count on the round
                }
                if (!turns) { free = koibl_amoadd(&q->credits, -KOIBL__TURNS); turns = 1; }
            }
            int k = j;                                   // whose items go
            const int size = (int)first[j];
            if (size <= free) last = j;
            else {
                int need = size;
#ifndef KOIBL__TEST_STRICT
                if (!popping && (k = round_any(q, j, free, size)) < 0) need = -k;   // who stops popping comes here after that
#else
                k = -1;
#endif
                if (popping || k < 0) {
                    q->need = need;
                    q->next = j;
                    q->turn = last;
                    q->turns = turns;
                    koibl_fence();
                    free = q->credits + KOIBL__TURNS;
                    if (free < need) break;
                    j = -1;
                    continue;
                }
            }
            const uint32_t w = m[nw + 2 * k], a = m[nw + 2 * k + 1];
            int n = (int)(w & 511u), take = KOIBL__FRAMES(w);   // how many, and the frames that empties
            if (n > free) { n = round_take(q, w, a, free); take = n & 15; n >>= 4; }
            free -= n;
            koibl_amoadd(&q->credits, -n);
#ifdef KOIBL_STATS
            if (cap - free > q->hwm) q->hwm = cap - free;
#endif
            // Frame by frame: nobody else puts items in now, so they stay together.
            uint32_t h = w >> 28;
            for (int left = n;;) {
                int *const p = q->park + KOIBL__AREA_AT(a) + h * KOIBL__AREA_SIZE(a);
                const int f = p[0];
                int c = f & 255;
                const int whole = c <= left;
                if (!whole) { c = left; p[0] = f - c + (c << 8); }   // the rest of it stays
                const int *const from = p + KOIBL__FRAME_HEAD + (f >> 8 & 255);
                wake_ready(q, f >> 24 ? mq_fill_groups(q, from, c, cap, (const uint32_t *)p + 1, (uint32_t)((f >> 16 & 255) + (f >> 8 & 255))) : mq_fill(q, from, c, cap), c, (int)(b >> 16 & 255u));
                if (whole && (int)++h == KOIBL__AREA_STEPS(a)) h = 0;
                if (!(left -= c)) break;
            }
            const uint32_t bit = 1u << (k & 31), v = (uint32_t)koibl_amoadd((volatile int *)&m[k >> 5], (int)(0u - bit)) & ~bit;
            j = -1;
            if (nw == 1 && v) {                      // the next one, from the same word
                const uint32_t up = v & (0xfffffffeu << (last & 31));
                j = low_bit(last >= 0 && up ? up : v);
            }                                        // v is here: the bit is clear before the producer may set it again
            const uint32_t was = (uint32_t)koibl_amoadd((volatile int *)&m[nw + 2 * k],
                                                        (int)(((h - (w >> 28)) << 28) - (uint32_t)take * KOIBL__FRAME - (uint32_t)n));
            const int more = KOIBL__FRAMES(was) - take;
            if (more) {                              // some are left, or came meanwhile: to the round's end
                const uint32_t *const p = (const uint32_t *)q->park + KOIBL__AREA_AT(a) + h * KOIBL__AREA_SIZE(a);
                const uint32_t f = p[0];
                first[k] = f >> 24 ? (uint32_t)first_group(p + 1, (f >> 16 & 255u) + (f >> 8 & 255u), (int)(f & 255u)) : 1u;
                koibl_fence();
                koibl_amoor((volatile int *)&m[k >> 5], (int)bit);
            }
            if ((was & KOIBL__WAITS) && take) {
                if (was & KOIBL__HOME_WAY) lane_ring(was >> 16 & 0xfffu);
                else wake_j((int)(was >> 16 & 0xfffu));
            }
            if ((was & KOIBL__SHUT) && !more) { koibl_fence(); mq_shut(q); }
        }
    } while (koibl_amoadd(&q->gate, -seen) != seen);
}
// Room came back: is it enough for the next turn?
/* A turn costs whoever hands it out some 600 cycles, and the consumer that
 * made the room is often what the graph waits for, while a full queue gives
 * it work for much longer than another tile's step takes. So it leaves the
 * turn to another tile: the queue's address goes into its mailbox (help_q,
 * a word per asking tile), which its worker looks into between two steps.
 * Until the helper comes, need is KOIBL__ASKED. The consumer hands out itself
 * when the queue is three quarters empty and the helper isn't there yet (it
 * asks another tile the next time), and always when it stops popping
 * (round_leave): so no turn is lost, whatever the helper does. That holds
 * only for those that are counted as popping: a queue with one producer has
 * no such count, and a producer that gives room back doesn't pop, so there
 * whoever makes the room hands out (ask 0). */
static koibl_mpmc *volatile help_q[KOIBL__CTX_TILES];   // by asking tile: a queue with turns to hand out
static volatile int help_any;            // one of them is set
static uint32_t help_tiles, help_t;      // tiles with a worker, and the one this tile asks
static inline void lane_kick(uint32_t peer, uint32_t n);
static uint32_t lane_peer(uint32_t tile, uint32_t id);
static void __attribute__((noinline, section(".text.koibl_mq.5"))) help_do(void) {
    help_any = 0;
    for (uint32_t t = 0; t < help_tiles; t++) {
        koibl_mpmc *const q = help_q[t];
        if (!q) continue;
        help_q[t] = 0;
        koibl__hand_out(q);
    }
}
static void __attribute__((noinline, section(".text.koibl_cold"))) help_next(void) {
    const uint32_t me = (uint32_t)(__bsg_y * bsg_tiles_X + __bsg_x);
    if (++help_t >= help_tiles) help_t = 0;
    if (help_t == me && ++help_t >= help_tiles) help_t = 0;
}
static void __attribute__((noinline, section(".text.koibl_mq.5"))) help_ask(koibl_mpmc *q) {
    const uint32_t t = help_t, x = t % (uint32_t)bsg_tiles_X, y = t / (uint32_t)bsg_tiles_X;
    *(volatile uint32_t *)bsg_remote_ptr(x, y, &help_q[__bsg_y * bsg_tiles_X + __bsg_x]) = (uint32_t)(uintptr_t)q;
    *(volatile int *)bsg_remote_ptr(x, y, &help_any) = 1;
    lane_kick(lane_peer(t, KOIBL__BELL), 1);
}
static void __attribute__((noinline, section(".text.koibl_mq.0"))) room_back(koibl_mpmc *q, int free, int ask) {
    const int need = q->need;
    free += KOIBL__TURNS;
    if (free < need) {
        if (need != KOIBL__ASKED || free < q->cap - (q->cap >> 2)) return;
        if (help_tiles > 1u) help_next();        // late
    } else if (KOIBL__HELP && ask) {
        q->need = KOIBL__ASKED;
        if (KOIBL__HELP == 1 && help_tiles > 1u) help_ask(q);   // 2: left to the producers, and to the consumer's fallbacks
        return;
    }
    koibl__hand_out(q);
}
// max: here, whether the caller is counted as popping q.
static inline void wake_credits(koibl_mpmc *q, int oc, int n, int max) {
    if (__builtin_expect(oc < -(KOIBL__TURNS / 2), 0)) room_back(q, oc + n, max);
}
// Commits n > 0 items if they fit: 0. Else: only c > -2^31 slots were free
// (too few; 0 or fewer: none, or others take turns), all n are still taken
// off credits, and mq_park goes on. b: the consumers' batch; k: the output.
#define KOIBL__SHORT(c) ((c) - (1 << 30))        // below 0
static inline __attribute__((always_inline)) int mq_commit(koibl_mpmc *q, const int *items, int n, int cap, int b, int k) {
    const int c = koibl_amoadd(&q->credits, -n);
    if (__builtin_expect(c < n, 0)) return KOIBL__SHORT(c);
#ifdef KOIBL_STATS
    const int used = q->cap - (c - n);
    if (used > q->hwm) q->hwm = used;
#endif
    wake_ready(q, __builtin_expect(group_outs >> k & 1u, 0) && q->marks ? mq_fill_groups(q, items, n, cap, group_bits, (uint32_t)(items - pool)) : mq_fill(q, items, n, cap), n, b);
    return 0;
}
// A producer (w: its word) whose last items may still wait beside the queue, closes it.
static void __attribute__((noinline, section(".text.koibl_cold"))) round_shut(koibl_mpmc *q, volatile uint32_t *w) {
    if (!KOIBL__FRAMES(koibl_amoor((volatile int *)w, (int)KOIBL__SHUT))) mq_shut(q);
}
// Output k's (x) items for a queue that had room for some of them at most
// (on < 0: what mq_commit returned), or that had some of its earlier ones
// beside it (on 1: then these go there too, so that they stay in order).
// Whole groups that fit go in, the rest waits. Returns what is beside it
// now: 0: nothing; 1: something; 3: and no frame is free. All in one
// function: a call more is registers saved on the stage's stack, which is
// in DRAM.
static int __attribute__((noinline, section(".text.koibl_mq.9"))) mq_park(koibl_mpmc_out *x, volatile uint32_t *w, int b, int on, int k) {
    koibl_mpmc *const q = x->q;
    const int np = q->n_prod, marks = (int)(group_outs >> k & 1u);
    int n = x->h.count;
    const int *items = x->h.buf;
    uint32_t v = w[0];
    const uint32_t a = w[1];
    int *const park = q->park;
    const int steps = KOIBL__AREA_STEPS(a), f = KOIBL__FRAMES(v);
    if (!n) return 1;
    if (on > 0 && !f) on = KOIBL__SHORT(koibl_amoadd(&q->credits, -n));
    if (on < 0) {
        int go = on + (1 << 30);                     // free slots
        if (go > n) go = n;
        if (go < 0) go = 0;
        if (go && go < n && marks) go = whole_groups(group_bits, (uint32_t)(items - pool), go);
        if (go < n) wake_credits(q, koibl_amoadd(&q->credits, n - go), n - go, 0);
        if (go) wake_ready(q, marks ? mq_fill_groups(q, items, go, x->cap, group_bits, (uint32_t)(items - pool)) : mq_fill(q, items, go, x->cap), go, b);
        if (!(n -= go)) return 0;
        items += go;
    }
    uint32_t add = KOIBL__FRAME + (uint32_t)n;
    int at = (int)(v >> 28) + f;
    if (at >= steps) at -= steps;
    int *const p = park + KOIBL__AREA_AT(a) + (uint32_t)at * KOIBL__AREA_SIZE(a);
    p[0] = n | (int)(items - pool) << 16 | marks << 24;
    if (marks) for (int i = 0; i < KOIBL_BUF_WORDS / 32; i++) p[1 + i] = (int)group_bits[i];
#pragma GCC unroll 1
    for (int i = 0; i < n; i++) p[KOIBL__FRAME_HEAD + i] = items[i];
    // what is there now, in its word
    if (f) {
        koibl_fence();
        add -= v & KOIBL__WAITS;
        v = (uint32_t)koibl_amoadd((volatile int *)w, (int)add);
    } else {                                         // nobody else looks at it until its bit is set
        v &= ~KOIBL__WAITS;
        w[0] = v + add;
        koibl_fence();
    }
    if (!KOIBL__FRAMES(v)) {
        volatile uint32_t *const m = round_of(q);
        const int j = (int)(w - m - ((np + 31) >> 5)) >> 1;
        const int size = marks ? first_group(group_bits, (uint32_t)(items - pool), n) : 1;
        round_first(m, np)[j] = (uint32_t)size;
        koibl_fence();
        koibl_amoor((volatile int *)&m[j >> 5], (int)(1u << (j & 31)));
        koibl_fence();
        // Others wait already, and there is no room for the next, or none
        // at all: whoever makes it sees this one. Nor is a round of use if
        // this one's first group doesn't fit either, and a smaller one is
        // waited for (need). That holds if nobody hands out now (gate, read
        // first): who starts later sees this one's bit.
        const int idle = !q->gate;
        koibl_fence();
        const int free = q->credits + KOIBL__TURNS, need = q->need;
        if (!(free < KOIBL__TURNS / 2 && free < need)) koibl__hand_out(q);
        else if (free >= 1 && !(idle && free < size && need <= size)) koibl__hand_out(q);
    }
    return KOIBL__FRAMES(v + add) < steps ? 1 : 3;
}
// The inputs in m of a consumer stop now (a wait, or the step's end).
static void __attribute__((noinline, section(".text.koibl_mq.3"))) round_leave(const koibl_io *o, int m) {
    for (int i = 0; m; i++, m >>= 1)
        if (m & 1) {
            koibl_mpmc *q = o->in[i].mpmc.q;
            koibl_amoadd(&q->popping, -1);
            koibl_fence();
            if (q->credits < -(KOIBL__TURNS / 2)) koibl__hand_out(q);
        }
}
static uint8_t wk_parked;                // outputs of the worker's step with items beside the queue (a bit each)
static uint8_t wk_full;                      // those of them with no frame free
static uint8_t wk_popping;                   // the inputs the worker's step counts itself popping
#endif
#define KOIBL__IN_MAX(l, i) ((int)((l)->in_max >> (8 * (i)) & 255u))
#define KOIBL__OUT_MAX(l, o) ((int)((l)->out_max >> (8 * (o)) & 255u))
#define KOIBL__OUT_B(l, o) ((int)((l)->out_b >> (8 * (o)) & 255u))
// After a commit of k items to q, output o (ready from orr), and the leftover
// (n credits from oc) going back.
static void __attribute__((noinline, section(KOIBL__HOT14))) commit_wake(koibl_mpmc *q, int orr, int k, int oc, int n, int o) {
    if (k) wake_ready(q, orr, k, KOIBL__OUT_B(cur, o));
    wake_credits(q, oc, n, KOIBL__OUT_MAX(cur, o));
}
#ifdef KOIBL_DEBUG_HANDLES
static volatile uint32_t *run_error;    // the descriptor's error word
#endif

// spsc ports (milestone11.md 4.2), out of line: a stage whose ports are all
// mpmc never runs this code. The ring's format is in the bridges' comment;
// koibl_spsc says which side keeps what.
#define KOIBL__COLD __attribute__((noinline, section(".text.koibl_cold")))   // after libc (bringup.md B18)
// The hot runtime, in a fixed order (koibl-tile.ld sorts .text.koibl_hot.NN
// first). gcc's own order follows the call graph, so a change anywhere could
// swap these and move the hot code in the 4 KB direct-mapped I-cache
// (milestone11.md 4.15-4.16).
#ifdef KOIBL_HWCTX
// The worker's code goes after the stages (koibl-tile.ld): the hot code is
// the contexts' (KOIBL__CTX), whose versions of the stage calls are the
// public ones and pass the worker's own stages on to these.
// Both follow the stages, so in the 4 KB direct-mapped I-cache they land
// anywhere: a pop on the sets of the stages that call it cost ctxmix 30-70%.
// So what the worker runs per item starts at the set where koibl__try_pop
// ends: it shares sets with contexts' code that the worker's stages never
// run, not with the stages. And the contexts' koibl_mpmc ports start where
// each function shares sets with its counterpart for lanes, pop with pop and
// commit with commit (g1_koibl: 10-15% against other places).
#define KOIBL__WK_SET "0x3f0"
#define KOIBL__MQ_SET "0x100"
__asm__(".weak koibl_wk_set\n    .set koibl_wk_set, " KOIBL__WK_SET "\n"
        ".weak koibl_mq_set\n    .set koibl_mq_set, " KOIBL__MQ_SET "\n");    // for koibl-tile.ld
#define KOIBL__HOT(n) __attribute__((section(".text.koibl_wk." #n)))
#define KOIBL__WK(name) koibl__wk_##name
#define KOIBL__WK_API static __attribute__((noinline))
KOIBL__WK_API int koibl__wk_try_pop(koibl_io *iop, int i, int *out, int max);
KOIBL__WK_API int koibl__wk_pop_wait(koibl_io *iop, int i, int *out, int max);
KOIBL__WK_API int koibl__wk_pop_any(koibl_io *iop, int *in, int *out, int max);
KOIBL__WK_API void koibl__wk_emit_wait(koibl_io *iop, int o, int n);
KOIBL__WK_API void koibl__wk_yield(void);
#else
#define KOIBL__HOT(n) __attribute__((section(".text.koibl_hot." #n)))
#endif

// An input's state for a scan: ready items * 2 + open. spsc: items from the
// tail word (a remote load), which carries the close too; ready counts the
// later frames' length words, but is above 0 exactly when an item is there.
static KOIBL__COLD int in_state(void *q, int kind) {
    if (!kind) {
        koibl_mpmc *m = (koibl_mpmc *)q;
        const int open = m->open != 0;          // open before ready
        return m->ready * 2 + open;
    }
    koibl_spsc *c = (koibl_spsc *)q;
    const uint32_t w = (uint32_t)*ring_word(c->ring, R_TAIL);
    const uint32_t u = ring_used(KOIBL_TAIL_POS(w), c->pos, c->size);
    return (int)(u ? u - 1u - c->aux : 0u) * 2 + !(w & KOIBL_TAIL_CLOSED);
}

// Room for a frame on c (a length word, its items and their marks): how many items, at
// most bound; 0 if fewer than need. The producer's last read of the head
// first; the head itself (a remote load) only when that is short of bound.
// claimed: the caller holds the stage, so it may keep what it read.
static KOIBL__COLD int spsc_room(koibl_spsc *c, int bound, int need, int claimed) {
    const uint32_t size = c->size;
#ifdef KOIBL_HWCTX
    const int more = c->marks ? 1 + KOIBL_BUF_WORDS / 32 : 1;
#else
    const int more = 1;
#endif
    int n = (int)(size - ring_used(c->pos, c->aux, size)) - more;
    if (n < bound) {
        const uint32_t h = (uint32_t)*ring_word(c->ring, R_HEAD);
        if (claimed) c->aux = h;
        n = (int)(size - ring_used(c->pos, h, size)) - more;
    }
    if (n > bound) n = bound;
    return n >= need ? n : 0;
}
// How much room a step function l must have on output o before a step: none if
// it is closed (koibl_close), any, or its whole bound (koibl_stage_img.share). A
// bridge's stage: room for what it can't split (koibl__copy): send and a drain
// by spsc_need, recv by has_work_k, so that step_need, which the worker's hot
// code has twice, stays as it is.
#ifndef KOIBL_HWCTX
static KOIBL__COLD int copy_need(const local_stage *l) {
    int n;
    if (!KOIBL_IN_KIND(l->kinds, 0)) n = l->in[0]->tail - l->in[0]->head;      // send: all that is there
    else {                                                                 // recv, drain: the next frame
        const koibl_spsc *c = (const koibl_spsc *)l->in[0];
        if (KOIBL_TAIL_POS(*ring_word(c->ring, R_TAIL)) == c->pos) return 1;
        n = *ring_word(c->ring, ring_slot(c->pos, c->size)) - (int)c->aux;
    }
    return n < 1 ? 1 : n > l->bound[0] ? l->bound[0] : n;
}
#endif
static inline __attribute__((always_inline)) int step_need(const local_stage *l, int o) {
    const int b = l->bound[o];
    return l->share >> 8 ? b : b != 0;
}
// The same for an spsc output.
static inline int spsc_need(const local_stage *l, int o) {
#ifndef KOIBL_HWCTX
    if (l->copy) return copy_need(l);
#endif
    return step_need(l, o);
}

// Output o of the running step: room for a frame, and buf at its first item:
// in the ring when a frame of that many can't reach its end, else pool
// (a global address has bit 30 set; pool's doesn't).
#ifdef KOIBL_SPMC
static KOIBL__COLD int spmc_reserve(int o, int need);
static KOIBL__COLD void spmc_commit(int o);
#endif
static KOIBL__COLD int spsc_reserve(int o, int need) {
    koibl_spsc_out *x = &io.out[o].spsc;
    koibl_spsc *c = x->c;
    const int k = KOIBL_OUT_KIND(io.kinds, o), b = cur->bound[o];
    int n = 0;
    x->h.bound = 0;
    if (!b) return 1;                           // closed (koibl_close)
#ifndef KOIBL_HWCTX
    if (cur->copy) need = copy_need(cur);
#endif
    if (__builtin_expect(k != KOIBL_KIND_SPSC, 0)) {
#ifdef KOIBL_SPMC
        if (k == KOIBL_KIND_SPMC) return spmc_reserve(o, need);   // not an spsc: here, so mpmc's path is the release code (4.15)
#endif
        koibl_spill *sp = (koibl_spill *)c;      // x->c is the koibl_spill outside a reservation
        if (k == KOIBL_KIND_DRAIN) {
            // only while the overflow holds items: then the producer leaves the ring alone
            if (sp->count <= 0) return 1;       // room for nothing (a close still runs)
            n = spsc_room(c, b, need, 1);
        } else if (!(sp->count == 0 && (n = spsc_room(c, b, b, 1)))) {
            c = &sp->ovf;                        // the ring is the drain's, or full: the overflow
            if (!(n = spsc_room(c, b, need, 1))) return 0;
            x->c = c;
        }
    } else n = spsc_room(c, b, need, 1);
    if (!n) return 0;
    x->h.bound = n;
    const uint32_t sl = ring_slot(c->pos, c->size);
    x->h.buf = sl + 1u + (uint32_t)n <= R_DATA + c->size
        ? (int *)(uintptr_t)(c->ring + 4u * (sl + 1u)) : x->pool;
    return 1;
}

// The frame o holds (from pool, wrapping at the ring's end), its length
// word, then (after a fence) the tail.
static KOIBL__COLD void spill_commit(int o, int n);
static KOIBL__COLD void spsc_frame(koibl_spsc_out *x, int n, int o);
static KOIBL__COLD void spsc_commit(int o) {
    koibl_spsc_out *x = &io.out[o].spsc;
    const int n = x->h.count;
    if (__builtin_expect(KOIBL_OUT_KIND(io.kinds, o) != KOIBL_KIND_SPSC, 0)) {
#ifdef KOIBL_SPMC
        if (KOIBL_OUT_KIND(io.kinds, o) == KOIBL_KIND_SPMC) { spmc_commit(o); return; }
#endif
        spill_commit(o, n);
        return;
    }
    if (n) spsc_frame(x, n, o);
}
static KOIBL__COLD void spsc_frame(koibl_spsc_out *x, int n, int o) {
    koibl_spsc *c = x->c;
    uint32_t p = c->pos;
    const uint32_t sl = ring_slot(p, c->size);
    if (!((uintptr_t)x->h.buf >> 30)) {         // in pool
        uint32_t at = sl + 1u;
        for (int j = 0; j < n; j++) {
            if (at == R_DATA + c->size) at = R_DATA;
            *ring_word(c->ring, at++) = x->h.buf[j];
        }
    }
    int w = n;
#ifdef KOIBL_HWCTX
    if (group_outs >> o & 1u) {
        if (c->marks) {                         // n's word says so, and they follow the items
            const uint32_t from = (uint32_t)(o * KOIBL__SHARE(io.n_out));
            for (int j = 0; j < n; j += 32) {
                const uint32_t i = (from + (uint32_t)j) >> 5, s = from & 31u;
                uint32_t v = group_bits[i] >> s;
                if (s && i + 1u < KOIBL_BUF_WORDS / 32u) v |= group_bits[i + 1u] << (32u - s);
                *ring_word(c->ring, ring_slot(ring_adv(p, 1u + (uint32_t)(n + (j >> 5)), c->size), c->size)) = (int)v;
            }
            w |= 1 << 16;
        }
        group_done(io.n_out, n, o);
    }
#endif
    *ring_word(c->ring, sl) = w;
    koibl_fence();                              // the frame before the tail
    p = ring_adv(p, (uint32_t)n + 1u + (w >> 16 ? ((uint32_t)n + 31u) >> 5 : 0u), c->size);
    c->pos = p;
    *ring_word(c->ring, R_TAIL) = (int)p;
}

// Closes an spsc output (after a fence: its frames land first). A spill
// output closes its overflow: the drain closes the ring once that is empty.
static KOIBL__COLD void spsc_close(void *q, int kind) {
    koibl_spsc *c = kind == KOIBL_KIND_SPILL ? &((koibl_spill *)q)->ovf : (koibl_spsc *)q;
    *ring_word(c->ring, R_TAIL) = (int)(c->pos | KOIBL_TAIL_CLOSED);
}

// The commit of a spill or drain output: the frame (on the ring or the
// overflow, as spsc_reserve chose), then the count, after a fence: the
// producer adds what it put in the overflow, the drain takes off what it
// moved into the ring. x->c is the koibl_spill again afterwards.
static KOIBL__COLD void spill_commit(int o, int n) {
    koibl_spsc_out *x = &io.out[o].spsc;
    koibl_spill *sp = (koibl_spill *)cur->out[o];
    const int k = KOIBL_OUT_KIND(io.kinds, o);
    if (n) {
        spsc_frame(x, n, o);                    // the frame and the tail, as any spsc
        if (k == KOIBL_KIND_DRAIN || x->c == &sp->ovf) {
            koibl_fence();                      // the frame before the count
            koibl_amoadd(&sp->count, k == KOIBL_KIND_DRAIN ? -n : n);
        }
    }
    x->c = &sp->c;
}

#ifdef KOIBL_SPMC
// spmc outputs (milestone11.md 4.12): a koibl_mpmc whose one producer owns
// the tail, so it knows its tickets before it emits. Reserve takes end
// credits, as mpmc, and reads the tail; nothing is claimed until commit.
static KOIBL__COLD int spmc_reserve(int o, int need) {
    koibl_spmc_out *x = &io.out[o].spmc;
    int oc;
    x->end = koibl_mpmc_take_w(x->q, cur->bound[o], need, &oc);   // its producer is polled
    if (!x->end) return 0;
    const int t = x->q->tail, cap = x->q->cap;   // one round trip
    x->t = t;
    x->cap = cap;
    x->lim = 0;
    x->h.bound = x->end;
    return 1;
}
// The items [0, count) in the slots from t: copied from buf in generic mode
// (lim 0), already there in place. Then the sequence words, the tail and
// ready, as koibl_mpmc_commit; the credits not used go back.
static KOIBL__COLD void spmc_commit(int o) {
    koibl_spmc_out *x = &io.out[o].spmc;
    koibl_mpmc *q = x->q;
    const int n = x->h.count, t = x->t, m = x->cap - 1;
    if (n > 0) {
        if (!x->lim) {
            koibl_mpmc_wait_free(q, t, n, m);
            for (int j = 0; j < n; j++) q->slot[2 * ((t + j) & m) + 1] = x->h.buf[j];
        }
        koibl_fence();                          // the values before the sequence words
        for (int j = 0; j < n; j++) q->slot[2 * ((t + j) & m)] = t + j + 1;
        q->tail = t + n;                        // only this producer writes it
        koibl_fence();
        wake_ready(q, koibl_amoadd(&q->ready, n), n, (int)(q->wk_b >> 16 & 255u));
    }
    if (x->end > n) koibl_amoadd(&q->credits, x->end - n);   // its producer is polled
    x->t = t + n;
    x->lim = 0;
}
// koibl_spmc_emit's slow path: at the reservation's end, commit and reserve
// again (perhaps waiting), as koibl__emit_wait; in generic mode, first move
// the items koibl_emit buffered into their slots; then check the next
// KOIBL_SPMC_CHECK slots are free (their last consumers have read them).
void KOIBL__COLD koibl__spmc_more(koibl_spmc_out *x) {
    const int o = (int)(((char *)x - (char *)io.out) / (int)sizeof io.out[0]);
    if (x->h.count >= x->end) {
        koibl__emit_wait(&io, o, 1);            // generic mode again, count 0
    }
    koibl_mpmc *q = x->q;
    const int m = x->cap - 1;
    if (!x->lim && x->h.count) {                // koibl_emit's items first, in order
        koibl_mpmc_wait_free(q, x->t, x->h.count, m);
        for (int j = 0; j < x->h.count; j++) q->slot[2 * ((x->t + j) & m) + 1] = x->h.buf[j];
        x->lim = x->h.count;
    }
    int k = x->end - x->lim;
    if (k > KOIBL_SPMC_CHECK) k = KOIBL_SPMC_CHECK;
    koibl_mpmc_wait_free(q, x->t + x->lim, k, m);
    x->lim += k;
    x->h.bound = 0;                             // a koibl_emit now commits first
}
#endif

#ifdef KOIBL_HWCTX
// Takes room on output o again (koibl__wk_emit_wait), for n items at least, whatever its kind.
static inline int out_reserve(koibl_io *iop, int o, int n) {
    if (KOIBL_OUT_KIND(iop->kinds, o)) return spsc_reserve(o, n);
    if (iop->out[o].h.bound < n) iop->out[o].h.bound = n;   // a larger group than it holds before a commit
    return !(wk_full >> o & 1);                  // the commit took what it needed; is there a frame for the next?
}
#endif

// n items of a ring (size) from word at, four loads in flight at a time
// (remote loads: their round trips overlap).
static inline __attribute__((always_inline)) void ring_items(const koibl_spsc *c, uint32_t at, int *o, int n, uint32_t size) {
    if (at >= R_DATA + size) at -= size;
    for (int left = n; left > 0;) {
        int run = (int)(R_DATA + size - at);        // up to the ring's end
        if (run > left) run = left;
        const volatile int *src = ring_word(c->ring, at);
        int j = 0;
        for (; j + 4 <= run; j += 4) {
            const int v0 = src[j], v1 = src[j + 1], v2 = src[j + 2], v3 = src[j + 3];
            o[j] = v0; o[j + 1] = v1; o[j + 2] = v2; o[j + 3] = v3;
        }
        for (; j < run; j++) o[j] = src[j];
        o += run;
        left -= run;
        at = R_DATA;
    }
}
// Up to max items from c: whole frames while they fit, and part of one only
// when the first doesn't. The head moves past each finished frame.
static KOIBL__COLD int spsc_pop(koibl_spsc *c, int *out, int max) {
    const uint32_t size = c->size, t = KOIBL_TAIL_POS(*ring_word(c->ring, R_TAIL));
    uint32_t h = c->pos, k = c->aux;
    int n = 0;
    while (h != t && n < max) {
        const uint32_t sl = ring_slot(h, size);
        const int len = *ring_word(c->ring, sl);
        int take = len - (int)k;
        if (take > max - n) {
            if (n) break;
            take = max - n;
        }
        ring_items(c, sl + 1u + k, out + n, take, size);
        n += take;
        k += (uint32_t)take;
        if ((int)k == len) { h = ring_adv(h, (uint32_t)len + 1u, size); k = 0; }
    }
    if (n) {
        c->aux = k;
        if (h != c->pos) { c->pos = h; *ring_word(c->ring, R_HEAD) = (int)h; }
    }
    return n;
}

// Is input i of the running step open? Its producers aren't all done.
static KOIBL__COLD int in_open(koibl_io *iop, int i) {
    if (!KOIBL_IN_KIND(iop->kinds, i)) return iop->in[i].mpmc.q->open;
    return !((uint32_t)*ring_word(iop->in[i].spsc.c->ring, R_TAIL) & KOIBL_TAIL_CLOSED);
}

// has_work below, for a stage with an spsc input.
static KOIBL__COLD int has_work_k(koibl_rt_graph *g, local_stage *l, koibl_io *io, int want, int p) {
    if (p >= 2 && !g->bulk) {                   // a blocking stage waits on input p - 2
        const int st = in_state(l->in[p - 2], KOIBL_IN_KIND(l->kinds, p - 2));
        return !(st & 1) || st >> 1 >= want;
    }
    int closed = 1, ready = 0;
    for (int i = 0; i < l->n_in; i++) {
        const int st = in_state(l->in[i], KOIBL_IN_KIND(l->kinds, i));
        if (st & 1) closed = 0;
        const int r = st >> 1;
        if (r >= want || (r > 0 && closed)) ready = 1;
    }
#ifndef KOIBL_HWCTX
    if (ready && l->copy && !KOIBL_OUT_KIND(l->kinds, 0) && l->out[0]->credits < copy_need(l)) return 0;   // a recv: its next frame stays whole
#endif
    if (ready) return 1;
    if (closed) { io->final = 1; return 1; }
    return 0;
}

// has_room below, for a stage with an spsc output.
static KOIBL__COLD int has_room_k(local_stage *l) {
    for (int o = 0; o < l->n_out; o++) {
        if (KOIBL__SPSC(KOIBL_OUT_KIND(l->kinds, o))) {
            if (__builtin_expect(KOIBL_OUT_KIND(l->kinds, o) == KOIBL_KIND_SPILL, 0)) {
                koibl_spill *sp = (koibl_spill *)l->out[o];
                const int b = l->bound[o];
                if (b && !(sp->count == 0 && spsc_room(&sp->c, b, b, 0)) && !spsc_room(&sp->ovf, b, spsc_need(l, o), 0)) return 0;
            } else if (KOIBL_OUT_KIND(l->kinds, o) == KOIBL_KIND_DRAIN) {
                // no test: spsc_reserve gives it no room while count is 0
            } else
            if (l->bound[o] && !spsc_room((koibl_spsc *)l->out[o], l->bound[o], spsc_need(l, o), 0)) return 0;
#ifdef KOIBL_HWCTX
        }
#else
        } else if (l->out[o]->credits < step_need(l, o)) return 0;
#endif
    }
    return 1;
}

// Can stage l run now? Sets io->final. Plain loads; no claim needed.
// want: the input count that counts as ready (1, or the stage's batch).
// The pending word has_work read last, for try_step: in DMEM, so the scan
// has no address-taken local (an int * out-parameter made koibl_worker ~200
// bytes bigger and a switch ~16 cycles slower, tests/switch).
static int pend_word;
#ifndef KOIBL_HWCTX
// Is the room there that l waits for (p: KOIBL__WAIT_ROOM)? On that output
// only, and for all the items it has to emit together.
static KOIBL__COLD int room_came(local_stage *l, int p) {
    const int o = KOIBL__ROOM_O(p), n = KOIBL__ROOM_N(p), k = KOIBL_OUT_KIND(l->kinds, o), b = l->bound[o];
    if (!KOIBL__SPSC(k)) return l->out[o]->credits >= n;
    if (k != KOIBL_KIND_SPILL) return spsc_room((koibl_spsc *)l->out[o], b, n, 0) != 0;
    koibl_spill *sp = (koibl_spill *)l->out[o];
    return (sp->count == 0 && spsc_room(&sp->c, b, b, 0)) || spsc_room(&sp->ovf, b, n, 0);
}
#endif
static int KOIBL__HOT(03) has_work(koibl_rt_graph *g, local_stage *l, koibl_io *io, int want) {
    io->final = 0;
    const int w = l->s->pending;
    const int p = (int16_t)w;                   // the wait; the closed outputs are above it
    pend_word = w;
    if (p == KOIBL__WAIT_WORD) return *l->s->watch != l->s->seen;   // koibl_yield_on
#ifndef KOIBL_HWCTX
    if (__builtin_expect(p >= KOIBL__ROOM, 0)) return room_came(l, p);
#endif
    if (l->n_in == 0 || p == 1) return 1;           // a source, or buffered work
    if (__builtin_expect((l->kinds & 0xffffu) != 0, 0)) return has_work_k(g, l, io, want, p);
    if (p >= 2 && !g->bulk) {                       // a blocking stage waits on input p - 2
        koibl_mpmc *q = l->in[p - 2];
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
#ifdef KOIBL_HWCTX
    // A frame free beside each koibl_mpmc that had no room for its last steps.
    for (uint32_t k = (uint32_t)pend_word >> 24, o = 0; k; o++, k >>= 1)
        if ((k & 1u) && no_frame(l->s->img.word[o])) return 0;
    return (l->kinds >> KOIBL_KINDS_OUT) == 0 || has_room_k(l);
#endif
    if (__builtin_expect(l->share & KOIBL__ASKS, 1)) return 1;   // has_work looked at the output it waits for
    if ((l->kinds >> KOIBL_KINDS_OUT) != 0) return has_room_k(l);
    for (int o = 0; o < l->n_out; o++)
        if (l->out[o]->credits < step_need(l, o)) return 0;
    return 1;
}

// Once per stage: out of the worker's I-cache sets.
static void __attribute__((noinline, section(".text.koibl_cold"))) finish_stage(koibl_rt_graph *g, local_stage *l) {
    koibl_fence();                               // commits land before closing
    for (int o = 0; o < l->n_out; o++)
        if (!(l->closed >> o & 1)) {
            if (KOIBL__SPSC(KOIBL_OUT_KIND(l->kinds, o))) spsc_close(l->out[o], KOIBL_OUT_KIND(l->kinds, o));
#ifdef KOIBL_HWCTX
            else if (wk_parked >> o & 1) round_shut(l->out[o], l->s->img.word[o]);
#endif
            else {
                koibl_amoadd(&l->out[o]->open, -1);
                wake_closed(l->out[o]);
            }
        }
    l->s->done = 1;
    koibl_fence();
#ifdef KOIBL_HWCTX
    if (koibl_amoadd(g->done_count, 1) + 1 == g->n) ctx_all_done();
#else
    koibl_amoadd(g->done_count, 1);
#endif
}

// Tries one step of l (already claimed). Returns 1 if a step ran and made
// progress; a KOIBL_BLOCKED step counts as not run, so the scan goes on.
// One copy of the commit, for try_step and koibl__emit_wait (I-cache).
#ifdef KOIBL_HWCTX
static KOIBL__SMALL(9) void wk_park(int o, int on) {
    koibl_mpmc_out *m = &io.out[o].mpmc;
    const int r = mq_park(m, cur->s->img.word[o], KOIBL__OUT_B(cur, o), on, o);
    wk_parked = (uint8_t)((wk_parked & ~(1 << o)) | (r & 1) << o);
    wk_full |= (uint8_t)((r >> 1) << o);
}
#endif
static void __attribute__((noinline)) KOIBL__HOT(02) koibl__commit(int o) {
    if (__builtin_expect(KOIBL_OUT_KIND(io.kinds, o) != 0, 0)) { spsc_commit(o); return; }   // spsc, spmc
    koibl_mpmc_out *m = &io.out[o].mpmc;
#ifdef KOIBL_HWCTX
    int on = wk_parked >> o & 1;
    if (!on && m->h.count) on = mq_commit(m->q, m->h.buf, m->h.count, m->cap, KOIBL__OUT_B(cur, o), o);
    if (on) wk_park(o, on);
    group_done(io.n_out, m->h.count, o);
    return;
#endif
    int orr, oc;
    koibl_mpmc_commit_w(m->q, m->h.buf, m->h.count, m->h.bound, m->cap, &orr, &oc);
    if (__builtin_expect(orr < 255 || oc < 255, 0)) commit_wake(m->q, orr, m->h.count, oc, m->h.bound - m->h.count, o);
}

// Another tile closed outputs of l (koibl_close): no room is reserved on them.
static void __attribute__((noinline, section(".text.koibl_cold"))) closed_refresh(local_stage *l, int cl) {
    l->closed = cl;
    for (int o = 0; o < l->n_out; o++)
        if (cl >> o & 1) l->bound[o] = 0;
}

// Stage j starts or stops waiting on a word: its bit in the waiting word
// (the claim's holder sets and clears it, as idle_bit; set exactly while its
// pending word says it waits). At the end of the wait its ready bit is set
// too: mostly poll did that, but this tile may have read the ready word before
// another cleared the bit for the wait, and then nobody else sets it.
static void __attribute__((noinline, section(".text.koibl_cold"))) wait_bit(int j, int waits) {
    volatile int *w = ctl + 8 * (j >> 5) + KOIBL__WAITW;
    const uint32_t b = 1u << (j & 31);
    if (waits) koibl_amoor(w, (int)b);
    else { wake_j(j); koibl_amoadd(w, (int)(0u - b)); }
}
static inline __attribute__((always_inline)) void set_pending(local_stage *l) {
    if (io.pending == KOIBL__WAIT_WORD) { l->s->watch = io.watch; l->s->seen = io.seen; }
    // others read it after the claim's release fence
    l->s->pending = (int)((uint32_t)l->closed << 16 | ((uint32_t)io.pending & 0xffffu));
    // from the pending word the step started with (pend_word)
    const int was = (int16_t)pend_word == KOIBL__WAIT_WORD, waits = io.pending == KOIBL__WAIT_WORD;
    if (__builtin_expect(was != waits, 0)) wait_bit(l->j, waits);
}

// Gives back output o's room (an spsc output reserved none: only its producer writes).
// -DKOIBL_READY: out of line (with its wake-up it made try_step's two loops
// over the outputs ~300 bytes bigger), after the hot runtime.
#ifdef KOIBL_HWCTX
#define KOIBL__GIVE_BACK KOIBL__HOT(13)
#else
#define KOIBL__GIVE_BACK __attribute__((section(".text.koibl_cold")))   // only step functions have room to give back
#endif
static void __attribute__((noinline)) KOIBL__GIVE_BACK give_back(int o) {
#ifdef KOIBL_SPMC
    if (KOIBL_OUT_KIND(io.kinds, o) == KOIBL_KIND_SPMC) { koibl_mpmc_unreserve(io.out[o].spmc.q, io.out[o].spmc.end); return; }
#endif
#ifndef KOIBL_HWCTX
    if (!KOIBL_OUT_KIND(io.kinds, o)) wake_credits(io.out[o].mpmc.q, koibl_mpmc_unreserve(io.out[o].mpmc.q, io.out[o].h.bound), io.out[o].h.bound, KOIBL__OUT_MAX(cur, o));
#endif
}

#ifndef KOIBL_HWCTX
// A step function's room, on every output before the step. 0: not enough, and nothing is held.
static KOIBL__COLD int step_rooms(local_stage *l) {
    int o;
    for (o = 0; o < l->n_out; o++) {
        if (KOIBL_OUT_KIND(io.kinds, o)) {
            if (!spsc_reserve(o, step_need(l, o))) break;
            continue;
        }
        const int b = l->bound[o];
        int oc;
        if (!b) continue;
        const int n = io.out[o].h.bound = koibl_mpmc_take_w(l->out[o], b, step_need(l, o), &oc);
        if (n < b) wake_credits(l->out[o], oc, b - n, KOIBL__OUT_MAX(l, o));
        if (!n) break;
    }
    if (o < l->n_out) {
        while (o-- > 0) give_back(o);
        return 0;
    }
    io.held = (1 << l->n_out) - 1;
    return 1;
}
#endif

// One step for every kind: the spsc tests are a load and a branch each, and
// the bridges' send and recv then share the worker's I-cache lines (a cold
// copy of this for stages with an spsc port made g1_koibl across cells 20%
// slower).
#ifdef KOIBL_HWCTX
// Into the stage's pending word (its top byte): the outputs with items beside the queue.
static KOIBL__COLD void wk_wait(local_stage *l) {
    l->s->pending = (int)(((uint32_t)l->s->pending & 0xffffffu) | (uint32_t)wk_parked << 24);
    wk_parked = wk_full = 0;
}
// A frame free beside each? Then which still have items there (wk_parked).
static KOIBL__COLD int wk_landed(local_stage *l) {
    int on = 0;
    for (uint32_t k = (uint32_t)pend_word >> 24, o = 0; k; o++, k >>= 1)
        if (k & 1u) {
            volatile uint32_t *const w = l->s->img.word[o];
            const int f = KOIBL__FRAMES(w[0]);
            if (f >= KOIBL__AREA_STEPS(w[1])) return 0;
            if (f) on |= 1 << o;
        }
    wk_parked = on;
    wk_wait(l);
    wk_parked = on;
    return 1;
}
#endif
static int try_step(koibl_rt_graph *g, local_stage *l) {
#ifdef KOIBL_HWCTX
    const int work = has_work(g, l, &io, 1);
    if (!work) return 0;
    if (__builtin_expect((uint32_t)pend_word >> 24, 0) && !wk_landed(l)) return 0;
#else
    if (!has_work(g, l, &io, 1)) return 0;
#endif
    cur = l;                                    // give_back's too (-DKOIBL_READY: its bounds)
    const int word = pend_word;
#ifdef KOIBL_HWCTX
    const int cl = (int)((uint32_t)word >> 16 & 255u);
#else
    const int cl = (int)((uint32_t)word >> 16);  // closed outputs, from the pending word
#endif
    if (__builtin_expect(cl != l->closed, 0)) closed_refresh(l, cl);
    io.n_in = l->n_in;
    io.n_out = l->n_out;
    const uint32_t kinds = l->kinds;
    io.kinds = kinds;
    for (int i = 0; i < l->n_in; i++) io.in[i].mpmc.q = l->in[i];   // spsc: the koibl_spsc
#ifdef KOIBL_HWCTX
    int o, used = 0;
    for (o = 0; o < l->n_out; o++) {
        koibl_mpmc_out *m = &io.out[o].mpmc;
        m->q = l->out[o];
        m->h.bound = l->bound[o];
        m->h.count = 0;
        m->h.buf = pool + used;
        m->cap = l->cap[o];
        used += l->share & 255;
        if (__builtin_expect(KOIBL_OUT_KIND(kinds, o) != 0, 0)) {   // an mpmc's commit asks for its room
            io.out[o].spsc.pool = m->h.buf;     // spsc over cap: its buffer, for a frame that wraps
            if (!spsc_reserve(o, step_need(l, o))) break;
        }
    }
    if (o < l->n_out) {                         // not enough room: undo, skip
        while (o-- > 0) give_back(o);
        wk_parked = 0;                          // still in its pending word
        return 0;
    }
#else
    // no room yet: a blocking stage's comes with its emits (koibl__emit_wait)
    int o, used = 0;
    for (o = 0; o < l->n_out; o++) {
        koibl_mpmc_out *m = &io.out[o].mpmc;
        m->q = l->out[o];
        m->h.bound = 0;
        m->h.count = 0;
        m->h.buf = pool + used;
        m->cap = l->cap[o];
        used += l->share & 255;
        if (__builtin_expect(KOIBL_OUT_KIND(kinds, o) != 0, 0)) {
            io.out[o].spsc.pool = m->h.buf;     // spsc over cap: its buffer, for a frame that wraps (spmc: t, set again)
#ifdef KOIBL_SPMC
            if (KOIBL_OUT_KIND(kinds, o) == KOIBL_KIND_SPMC) io.out[o].spmc.lim = io.out[o].spmc.end = 0;
#endif
        }
    }
    io.held = 0;
    if (!(l->share & KOIBL__ASKS) && !step_rooms(l)) return 0;
#endif
    io.pending = 0;
    io.coro = l->coro;
    io.popped = 0;
    io.emitted = 0;
#ifdef KOIBL_HWCTX
    io.held = (1 << l->n_out) - 1;
#endif
    koibl_status st = l->step(l->state, &io);
    const int blocked = st == KOIBL_BLOCKED;
    if (blocked) {                               // no progress: give the room back
        for (o = 0; o < l->n_out; o++)
            if (io.held >> o & 1) give_back(o);
    }
    // a blocking stage's wait; a step's wait on a word (the bridges), or the
    // end of one; after any step that ran (one copy of set_pending: I-cache)
    if (__builtin_expect(!blocked || l->coro || io.pending == KOIBL__WAIT_WORD || (int16_t)word == KOIBL__WAIT_WORD, 1)) set_pending(l);
#ifdef KOIBL_HWCTX
    for (o = 0; !blocked && o < l->n_out; o++)
        if (io.held >> o & 1) koibl__commit(o);
    if (wk_popping) { round_leave(&io, wk_popping); wk_popping = 0; }   // after the commits: others may wait for those
    if (__builtin_expect(st == KOIBL_DONE, 0)) finish_stage(g, l);
    if (__builtin_expect(wk_parked, 0)) wk_wait(l);
    return !blocked;
#endif
    if (blocked) return 0;
    for (o = 0; o < l->n_out; o++)
        if (io.held >> o & 1) koibl__commit(o);
    if (__builtin_expect(st == KOIBL_DONE, 0)) finish_stage(g, l);
    return 1;
}

// Once a run, out of line (cold): this tile's words of the stages it may
// run (their tile rectangles), in the control block.
static void __attribute__((noinline, section(".text.koibl_cold"))) worker_init(koibl_rt_graph *g) {
    const int id = __bsg_y * bsg_tiles_X + __bsg_x;
    mymask = ctl + 8 * (nw + 1) + id * nw;
#ifdef KOIBL_HWCTX
    mine_any = 0;
#endif
    for (int w = 0; w < nw; w++) {
        uint32_t m = 0;
        for (int b = 0; b < 32 && 32 * w + b < g->n; b++) {
            const uint32_t t = (uint32_t)g->stages[32 * w + b].tiles, x = t & 255u, y = t >> 8 & 255u;
#ifdef KOIBL_HWCTX
            if (g->stages[32 * w + b].home) continue;      // it lives in a context
#endif
            if (!t || ((uint32_t)__bsg_x >= x && (uint32_t)__bsg_x < x + (t >> 16 & 255u) &&
                       (uint32_t)__bsg_y >= y && (uint32_t)__bsg_y < y + (t >> 24))) m |= 1u << b;
        }
        mymask[w] = (int)m;
#ifdef KOIBL_HWCTX
        mine_any |= m;
#endif
        if (!w) mine0 = m;
    }
    cl_j = -1;
#ifdef KOIBL_HWSCHED
    // this tile's unit: home v is mask word v (one ready word, the running
    // word after it, 8 words to the next home), allow[v] is mymask[v]
    koibl_fence();                               // mymask in DRAM before the unit reads it
    hu = (volatile int *)bsg_remote_ptr(__bsg_x, __bsg_y, KOIBL__HU_BYTE);
    hu[KOIBL__HU_BASE] = (int)((uint32_t)(ctl + 1) >> 2);
    hu[KOIBL__HU_STRIDE] = 8;
    hu[KOIBL__HU_WORDS] = 1;
    hu[KOIBL__HU_ALLOW] = (int)((uint32_t)mymask >> 2);
    hu[KOIBL__HU_SUMMARY] = (int)((uint32_t)(ctl + KOIBL__SUMW) >> 2);
    hu[KOIBL__HU_DONE] = (int)((uint32_t)ctl >> 2);
    hu[KOIBL__HU_N] = g->n;
    hu[KOIBL__HU_ME] = id % nw;
    hu[KOIBL__HU_TILES] = nw;
    (void)hu[KOIBL__HU_TILES];                   // a load: the unit has taken the stores
#endif
}

// Stage j's descriptor into l: the first half of its image (its ports,
// what poll's test reads), or all of it (all = 1, for a step); and the
// outputs it has closed (its pending word). Eight loads in flight, then
// their stores (a store waits for its data): a round trip per eight words,
// in a loop, since on a step's path its bytes cost more than the trips
// (tests/switch, milestone14.md 4.6).
static void __attribute__((noinline, section(KOIBL__HOT14))) fetch(local_stage *l, koibl_rt_stage *s, int j, int all) {
    const uint32_t *src = (const uint32_t *)&s->img;
    uint32_t *dst = (uint32_t *)l;
    const int pend = s->pending, n = all ? KOIBL__IMG_WORDS - 8 : 16;   // the last 6 words are padding
#pragma GCC unroll 1
    for (int k = 0; k < n; k += 8) {
        const uint32_t a0 = src[k], a1 = src[k + 1], a2 = src[k + 2], a3 = src[k + 3],
                       a4 = src[k + 4], a5 = src[k + 5], a6 = src[k + 6], a7 = src[k + 7];
        __asm__ __volatile__("" ::: "memory");
        dst[k] = a0; dst[k + 1] = a1; dst[k + 2] = a2; dst[k + 3] = a3;
        dst[k + 4] = a4; dst[k + 5] = a5; dst[k + 6] = a6; dst[k + 7] = a7;
    }
#ifdef KOIBL_HWCTX
    if (all) { dst[24] = src[24]; dst[25] = src[25]; dst[26] = src[26]; }   // out_max, out_b, in_round
#else
    if (all) { dst[24] = src[24]; dst[25] = src[25]; }   // out_max, out_b
#endif
    l->s = s;
    l->j = j;
    l->closed = 0;
#ifdef KOIBL_HWCTX
    if ((uint32_t)pend >> 16 & 255u) closed_refresh(l, (int)((uint32_t)pend >> 16 & 255u));   // above: try_step's round
#else
    if ((uint32_t)pend >> 16) closed_refresh(l, (int)((uint32_t)pend >> 16));
#endif
}

// Stage l (this tile holds its claim) made no progress: clear its bit and
// test it again. Only a claim's holder clears a bit and wakers only set
// them, so a bit read set after the claim is still set at the amoadd, and
// the amoadd clears exactly it. A wake-up between the step and the clear
// changed what the test after it sees.
// One copy of the test for idle_bit and poll (the I-cache: P4 found every
// byte on a step's path costs, milestone14.md 4.5).
static int __attribute__((noinline, section(KOIBL__HOT14))) runnable(koibl_rt_graph *g, local_stage *l) {
#ifdef KOIBL_HWCTX
    // has_work writes io->final alone: no room for the ports (KOIBL__CTX_MEM_HI)
    _Alignas(koibl_io) char part[__builtin_offsetof(koibl_io, final) + sizeof(int)];
    return !l->s->done && has_work(g, l, (koibl_io *)part, 1) && has_room(l);
#else
    koibl_io probe;
    return !l->s->done && has_work(g, l, &probe, 1) && has_room(l);
#endif
}
static void __attribute__((noinline, section(KOIBL__HOT14))) idle_bit(koibl_rt_graph *g, local_stage *l) {
    // still runnable by its own state (a yield, pending 1): the bit stays
    if (runnable(g, l)) return;
    volatile int *r = ctl + 8 * (l->j >> 5) + 1;
    const uint32_t b = 1u << (l->j & 31);
    if (!((uint32_t)*r & b)) return;
    KOIBL__ST(3);
    koibl_amoadd(r, (int)(0u - b));
    koibl_fence();
    if (runnable(g, l)) wake_j(l->j);
}

// The polled stages (any port of another kind, or waiting on a word: their
// bit in the waiting word, which set_pending keeps), and when the tile ran
// nothing (ran 0) those with a batch (Q2): set the ready bit of those that
// can run.
static void __attribute__((noinline, section(".text.koibl_cold"))) poll(koibl_rt_graph *g, int ran) {
    for (int w = 0; w < nw; w++) {
        const volatile int *c = ctl + 8 * w;
        const uint32_t v = (uint32_t)c[1], wv = (uint32_t)c[KOIBL__WAITW], pol = (uint32_t)c[3], bat = (uint32_t)c[4];
#ifdef KOIBL_HWSCHED
        const uint32_t m = (uint32_t)mymask[w] & ~v & ~(uint32_t)c[2];   // not set, not running
#else
        const uint32_t m = (uint32_t)mymask[w] & ~v;   // and not already set
#endif
        uint32_t p = (pol | wv | (ran ? 0u : bat)) & m;
        while (p) {
            const int j = 32 * w + low_bit(p);
            p &= p - 1u;
            koibl_rt_stage *s = &g->stages[j];
#ifndef KOIBL_HWSCHED
            if (s->claim) continue;
#endif
            fetch(&pl, s, j, 0);
            if (runnable(g, &pl)) wake_j(j);
        }
    }
}

#ifdef KOIBL_HWCTX
/* ----------------------------------------------------------------
 * -DKOIBL_HWCTX: stages in hardware contexts (the comment at KOIBL_HWCTX,
 * above; docs/planning/milestone16.md)
 *
 * Contexts switch only where a stage waits, and every wait first commits
 * what the stage emitted, so all of a tile's contexts share the worker's
 * one output buffer (pool), and a tile's own code never races itself.
 *
 * What holds whenever a stage's code runs: a frame is free beside each full
 * koibl_mpmc, so what the stage emits before its next wait has a place. An
 * output on a lane needs none: its bound is never more than the free slots,
 * and the stage waits only when it emits what doesn't fit.
 * ---------------------------------------------------------------- */
#define KOIBL__CTX(n) __attribute__((noinline, section(".text.koibl_hot.0" #n)))   // the contexts' hot code: first, then the stages (koibl-tile.ld)
#define KOIBL__CTX_MQ(n) __attribute__((noinline, section(".text.koibl_mq." #n)))   // their koibl_mpmc ports: after the stages
koibl_io *koibl__ctx_io[8];
void *koibl__ctx_state[8];
static koibl_rt_graph *ctx_g;
static int ctx_steps;                    // waits of this tile's contexts, for the run's step count
static uint32_t ctx_tp;                  // crt.S's tp, for a new context
static uint32_t ctx_last;                // when this tile's last step ended (ctx_flush)
static int ctx_long;                     // how many waits of this tile's stages may be lendable (KOIBL__LEND_SHIFT)
static uint32_t ctx_thief_sp, ctx_back;  // context 0 while it runs another tile's stage, and the wait it gives that back at
static uint32_t ctx_steal_on;            // tiles that may run each other's stages (koibl_desc.ctx_steal), or 0
static int ctx_pops;                     // pops of the stage context 0 took, since then
#define KOIBL__AWAY_POPS 64              // after so many it goes home: there they cost half (its rings are there)
static uint32_t ctx_next, ctx_next_c;    // what context 0 runs next: a stage's home and context there (0: nothing)
#define KOIBL__LEND_SHIFT 11             // a step of 2048 cycles pays for one lendable wait (~120 cycles)
#define KOIBL__LEND_MAX 4096
#define KOIBL__LEND_FIRST 64             // a run's first waits: nobody knows yet
void koibl__coro_switch(uint32_t *save, uint32_t sp);
void koibl__ctx_lend(koibl_io *o, uint32_t mask);
void koibl__ctx_lend_word(koibl_io *o, const volatile int32_t *word, int32_t seen);
static koibl_coro *running;              // the coroutine the worker is running (below)
static void ctx_main(koibl_io *o);

// Lane k (0-7) of the running context: its count, bit 31 once closed. The
// lane is in the CSR's number, so a branch per bit.
static inline uint32_t lane_count(int k) {
    if (k < 4) {
        if (k < 2) return k ? KOIBL__CSRR(0x7c1) : KOIBL__CSRR(0x7c0);
        return k & 1 ? KOIBL__CSRR(0x7c3) : KOIBL__CSRR(0x7c2);
    }
    if (k < 6) return k & 1 ? KOIBL__CSRR(0x7c5) : KOIBL__CSRR(0x7c4);
    return k & 1 ? KOIBL__CSRR(0x7c7) : KOIBL__CSRR(0x7c6);
}
// Adds n to one of this tile's lanes (id: context * 8 + lane; n is 16 bits, so -n takes).
static inline void lane_add(uint32_t id, uint32_t n) { KOIBL__CSRW(0x7d6, (n & 0xffffu) | id << 16); }
// A lane as another end sees it: its number when it is on this tile (below
// 64), else the address of its word there.
static uint32_t lane_peer(uint32_t tile, uint32_t id) {
    if (tile == (uint32_t)(__bsg_y * bsg_tiles_X + __bsg_x)) return id;
    return (uint32_t)bsg_remote_ptr(tile % (uint32_t)bsg_tiles_X, tile / (uint32_t)bsg_tiles_X, KOIBL__LANE_EPA + 4u * id);
}
// Adds n to it, and closes it if n has KOIBL__LANE_CLOSE.
static inline void lane_kick(uint32_t peer, uint32_t n) {
    if (peer < 64u) KOIBL__CSRW(0x7d6, n | peer << 16);
    else *(volatile uint32_t *)(uintptr_t)peer = n;
}
static void lane_ring(uint32_t home) { lane_kick(lane_peer(home >> 3 & 31u, (home & 7u) << 3 | KOIBL__BELL), 1); }   // a context's bell
// Lane l of o's context, here or (away) on its home tile.
static KOIBL__COLD uint32_t ctx_lane(const koibl_io *o, int l) {
    return o->ctx > 0 ? lane_count(l) : *(volatile uint32_t *)(uintptr_t)(o->away + 4u * (uint32_t)l);
}
static inline void ctx_take(const koibl_io *o, int l, uint32_t n) {
    if (o->ctx > 0) lane_add((uint32_t)(o->ctx + l), 0u - n);
    else *(volatile uint32_t *)(uintptr_t)(o->away + 4u * (uint32_t)l) = (0u - n) & 0xffffu;
}
static KOIBL__COLD void bell_take_away(const koibl_io *o) {
    const uint32_t b = ctx_lane(o, KOIBL__BELL) & 0xffffu;
    if (b) ctx_take(o, KOIBL__BELL, b);
}
static inline void bell_take(const koibl_io *o) {
    if (o->ctx < 0) { bell_take_away(o); return; }
    const uint32_t b = KOIBL__CSRR(0x7c7) & 0xffffu;
    if (b) KOIBL__CSRW(0x7c7, b);
}
// Rings the bells of the contexts in m (koibl_mpmc.bell_c), and
// takes them out. A stage that finds its queue empty, or without room, puts
// itself in, looks again, and only then waits (bell_on; a bell that came
// since then must end the wait, for its ringer took the stage out). Who
// changes the queue looks here after the change. So nobody is missed, and a
// change costs one round trip when nobody waits, not a store per stage and
// a turn for each of them.
static void __attribute__((noinline, section(".text.koibl_mq.5"))) ring_bells(volatile uint32_t *m) {
    const uint32_t v0 = m[0], v1 = m[1];
    for (uint32_t w = 0; w < KOIBL__CTX_TILES / 4u; w++) {
        uint32_t v = w ? v1 : v0;
        if (v) v = (uint32_t)koibl_amoswap((volatile int *)&m[w], 0);
        for (uint32_t t = 4u * w; v; t++, v >>= 8)
            for (uint32_t b = v & 255u, c = 0; b; b >>= 1, c++)
                if (b & 1u) lane_kick(lane_peer(t, c << 3 | KOIBL__BELL), 1);
    }
}
static inline void bell_on(const koibl_io *o, volatile uint32_t *m) { koibl_amoor((volatile int *)&m[o->bell >> 5], (int)(1u << (o->bell & 31u))); }
/* A stage's steps on another tile than its home (work stealing: unit
 * koibl_ctx, docs/planning/milestone16.md). At a wait nothing of a stage is
 * left on its tile but its registers and its koibl_io: its state and its
 * stack are in DRAM, what it emitted is committed. So a wait that may be
 * lent (lend) saves the registers on the stack first, and an idle tile's
 * context 0 (ctx_steal) takes the context, copies the koibl_io to the same
 * address in its own memory, where the stage's frames expect it (the host
 * gives such stages addresses of their own in the cell), and goes on with
 * the stage until it waits for something that isn't there. Then the
 * koibl_io goes home, and the context back with that wait.
 *
 * A lendable wait costs ~120 cycles, any other 2-15, so a tile's steps pay
 * for them by their length (ctx_flush). A tile must not block its own
 * stages with one it took: if one of them waits and can't be lent (fixed),
 * context 0 declines, and rings its bell, which every such wait listens to,
 * so that it waits again, lendable (ctx_ask). */
static KOIBL__COLD int ctx_ready_away(const koibl_io *o, uint32_t mask) {
    for (int k = 0; k < o->n_out; k++)
        if (KOIBL_OUT_KIND(o->kinds, k) == KOIBL_KIND_LANE && (mask >> (8 + o->out[k].lane.ln) & 1u) &&
            (int)(ctx_lane(o, o->out[k].lane.ln) & 0xffffu) < (int)o->out[k].lane.thr) return 0;
    if (!(mask & 255u)) return 1;
    for (int l = 0; l < 8; l++)
        if (mask >> l & 1u) {
            const uint32_t c = ctx_lane(o, l);
            if ((c & 0xffffu) || c >> 31) return 1;
        }
    return 0;
}
static int ctx_ask(uint32_t t);
// Would a yield of context 0 give the tile to one of its own stages? The
// contexts don't preempt each other, so that may be for the rest of the run,
// while a stage taken from an idle tile waits here. A stage that can't be
// lent counts as ready; for the others, the tile asks itself as a thief does.
static KOIBL__COLD int ctx_own_ready(void) {
    for (uint32_t c = 1; c < 8; c++)
        if (koibl__ctx_io[c] && koibl__ctx_io[c]->fixed) return 1;
    volatile uint32_t *const s = (volatile uint32_t *)bsg_remote_ptr(__bsg_x, __bsg_y, KOIBL__STEAL_EPA);
    koibl_fence();                                   // the unit lends a context once the tile has no request in flight
    const uint32_t got = *s;
    if (!(got >> 31)) return 0;
    s[got & 7u] = 0;                                 // back as it was
    return 1;
}
static KOIBL__COLD void ctx_wait_slow(koibl_io *o, uint32_t mask) {
    if (o->ctx > 0) { koibl__ctx_lend(o, mask | 1u << 16); return; }
    KOIBL__ST(2);
    if (ctx_pops < KOIBL__AWAY_POPS && ctx_ready_away(o, mask) && !ctx_own_ready()) return;   // on, here
    ctx_back = mask;
    koibl__coro_switch(&o->sp, ctx_thief_sp);        // to ctx_run_away; comes back at home, or on another thief
}
// The wait of a stage that other tiles may run. Not lendable, it waits for
// one thing at a time (its inputs, then each output's room), or its bell.
static void KOIBL__CTX(3a) ctx_wait_shared(koibl_io *o, uint32_t mask) {
    do {
        if (o->lend) { ctx_wait_slow(o, mask); return; }
        const uint32_t any = mask & 255u, all = mask & (0u - mask), part = any ? any : all >> 8;
        o->fixed = 1;
        KOIBL__CTX_WAIT(mask ? part | 1u << KOIBL__BELL : 0);
        o->fixed = 0;
        const uint32_t b = KOIBL__CSRR(0x7c7) & 0xffffu;
        if (b) {
            KOIBL__CSRW(0x7c7, b);
            if (any >> KOIBL__BELL) return;      // a koibl_mpmc's: the caller looks again
            o->lend = ctx_long;
            continue;
        }
        mask = any ? mask & ~255u : mask & ~all;
    } while (mask);
}
// koibl_yield_on's wait, once it takes a while: at home lendable, the
// registers saved once. A thief looks for other work between its looks at
// the word, and drops this for it.
static KOIBL__COLD void ctx_wait_word(koibl_io *o, const volatile int32_t *word, int32_t seen) {
    if (o->ctx > 0) { koibl__ctx_lend_word(o, word, seen); return; }
    const uint32_t me = (uint32_t)(__bsg_y * bsg_tiles_X + __bsg_x);
    for (uint32_t t = me; *word == seen;) {
        if (++t >= ctx_steal_on) t = 0;
        if (t == me ? ctx_own_ready() : ctx_ask(t)) {
            ctx_back = 0;
            koibl__coro_switch(&o->sp, ctx_thief_sp);
            return;
        }
    }
}
// What follows must run at home.
static KOIBL__COLD void ctx_go_home(koibl_io *o) {
    if (o->ctx > 0) return;
    ctx_back = KOIBL__LANE_CLOSE;                    // a yield there, not lendable
    koibl__coro_switch(&o->sp, ctx_thief_sp);
}
// Every wait of a stage in a context.
static inline __attribute__((always_inline)) void ctx_wait(koibl_io *o, uint32_t mask) {
    if (o->share) ctx_wait_shared(o, mask);
    else KOIBL__CTX_WAIT(mask);
}
// koibl__ctx_lend(o, mask): the registers on the stack, in koibl__coro_switch's
// frame, then the wait. If another tile ran the stage meanwhile (epoch), the
// registers are now what it left at o->sp, else still here.
#define KOIBL__CTX_EPOCH "112"           // koibl_io.epoch's offset
_Static_assert(__builtin_offsetof(koibl_io, epoch) == 112, "KOIBL__CTX_EPOCH");
_Static_assert(__builtin_offsetof(koibl_io, sp) == 0, "koibl__ctx_lend");
#define KOIBL__SAVED_REGS \
        "    sw ra, 0(sp)\n sw s0, 4(sp)\n sw s1, 8(sp)\n sw s2, 12(sp)\n" \
        "    sw s3, 16(sp)\n sw s4, 20(sp)\n sw s5, 24(sp)\n sw s6, 28(sp)\n" \
        "    sw s7, 32(sp)\n sw s8, 36(sp)\n sw s9, 40(sp)\n sw s10, 44(sp)\n" \
        "    sw s11, 48(sp)\n fsw fs0, 52(sp)\n fsw fs1, 56(sp)\n fsw fs2, 60(sp)\n" \
        "    fsw fs3, 64(sp)\n fsw fs4, 68(sp)\n fsw fs5, 72(sp)\n fsw fs6, 76(sp)\n" \
        "    fsw fs7, 80(sp)\n fsw fs8, 84(sp)\n fsw fs9, 88(sp)\n fsw fs10, 92(sp)\n" \
        "    fsw fs11, 96(sp)\n"
#define KOIBL__LOAD_REGS \
        "    lw ra, 0(sp)\n lw s0, 4(sp)\n lw s1, 8(sp)\n lw s2, 12(sp)\n" \
        "    lw s3, 16(sp)\n lw s4, 20(sp)\n lw s5, 24(sp)\n lw s6, 28(sp)\n" \
        "    lw s7, 32(sp)\n lw s8, 36(sp)\n lw s9, 40(sp)\n lw s10, 44(sp)\n" \
        "    lw s11, 48(sp)\n flw fs0, 52(sp)\n flw fs1, 56(sp)\n flw fs2, 60(sp)\n" \
        "    flw fs3, 64(sp)\n flw fs4, 68(sp)\n flw fs5, 72(sp)\n flw fs6, 76(sp)\n" \
        "    flw fs7, 80(sp)\n flw fs8, 84(sp)\n flw fs9, 88(sp)\n flw fs10, 92(sp)\n" \
        "    flw fs11, 96(sp)\n"
__asm__(".pushsection .text.koibl_wk.00,\"ax\",@progbits\n"
        ".globl koibl__ctx_lend\n.type koibl__ctx_lend, @function\n"
        "koibl__ctx_lend:\n"
        "    addi sp, sp, -112\n" KOIBL__SAVED_REGS
        "    sw sp, 0(a0)\n"
        "    lw a2, " KOIBL__CTX_EPOCH "(a0)\n"
        "    fence\n"                           // the hardware lends it only once the tile has no request in
        "    csrw 0x7d0, a1\n"                  // flight, which a long step after this may never have
        "    lw a3, " KOIBL__CTX_EPOCH "(a0)\n"
        "    beq a2, a3, 1f\n"
        "2:  lw sp, 0(a0)\n" KOIBL__LOAD_REGS
        "1:  addi sp, sp, 112\n"
        "    ret\n"
        ".globl koibl__ctx_lend_word\n"
        "koibl__ctx_lend_word:\n"               // (o, word, seen): lendable turns until *word != seen
        "    addi sp, sp, -112\n" KOIBL__SAVED_REGS
        "    sw sp, 0(a0)\n"
        "    lw a4, " KOIBL__CTX_EPOCH "(a0)\n"
        "    li a5, 0x10000\n"
        "    fence\n"
        "3:  csrw 0x7d0, a5\n"
        "    lw a3, " KOIBL__CTX_EPOCH "(a0)\n"
        "    bne a3, a4, 2b\n"
        "    lw t0, 0(a1)\n"
        "    beq t0, a2, 3b\n"
        "    j 1b\n"
        ".size koibl__ctx_lend, .-koibl__ctx_lend\n"
        ".popsection\n");
// Every stage is done: the workers asleep on their bells look again.
static KOIBL__COLD void ctx_all_done(void) {
    for (uint32_t t = 0; t < (uint32_t)(bsg_tiles_X * bsg_tiles_Y); t++) lane_kick(lane_peer(t, KOIBL__BELL), 1);
}

// koibl_mpmc ports of a stage in a context: x->batch is from the queue's wk_b.
static KOIBL__SMALL(9) void ctx_mq_park(koibl_io *o, int k, int on) {
    koibl_mpmc_out *x = &o->out[k].mpmc;
    const int r = mq_park(x, x->word, (int)x->batch, on, k);
    o->held = (o->held & ~(1 << k)) | (r & 1) << k | (r >> 1) << (4 + k);
}
static KOIBL__CTX_MQ(2) void ctx_mq_commit(koibl_io *o, int k) {
    koibl_mpmc_out *x = &o->out[k].mpmc;
    int on = o->held >> k & 1;
    if (!on && x->h.count) on = mq_commit(x->q, x->h.buf, x->h.count, x->cap, (int)x->batch, k);
    if (on) ctx_mq_park(o, k, on);
    group_done(o->n_out, x->h.count, k);
    x->h.count = 0;
}

// How much of output k's lane the stage may fill now, for a group of n: the
// free slots up to the ring's end, or, if the group reaches past it, through
// pool. Only whole groups go in, so no commit splits one.
static void KOIBL__CTX(5) lane_window(const koibl_io *o, koibl_lane_out *x, int n) {
    const int free = (int)((o->ctx > 0 ? lane_count(x->ln) : ctx_lane(o, x->ln)) & 0xffffu), run = (int)(x->mask + 1u - x->pos);
    int most = KOIBL__SHARE(o->n_out);           // no more than it could hold before a commit elsewhere
    x->h.buf = (int *)x->ring + x->pos;
    if (n > run) x->h.buf = x->pool;
    else if (most > run) most = run;
    x->h.bound = free < most ? free : most;
}
// Commits output k. A lane: the items go to the ring (they are there
// already, unless a group crosses its end), a fence, so that
// whatever the stage wrote before them is there too, then the count.
static void KOIBL__CTX(2) ctx_commit(koibl_io *o, int k) {
    if (KOIBL_OUT_KIND(o->kinds, k) != KOIBL_KIND_LANE) { ctx_mq_commit(o, k); return; }
    koibl_lane_out *x = &o->out[k].lane;
    const uint32_t n = (uint32_t)x->h.count;
    if (!n) return;
    uint32_t p = x->pos;
    const uint32_t mask = x->mask;
    if (x->h.buf == x->pool) {
        const int *b = x->pool;
        for (uint32_t j = 0; j < n; j++) x->ring[(p + j) & mask] = b[j];
    }
    koibl_fence();
    lane_kick(x->peer, n);
    ctx_take(o, x->ln, n);
#ifdef KOIBL_HWCTX_HWM                          // koibl_queue_hwm of a queue on lanes
    { const int used = (int)(mask + 1u - (ctx_lane(o, x->ln) & 0xffffu)); if (used > x->hwm) x->hwm = (int16_t)used; }
#endif
    p = (p + n) & mask;
    x->pos = p;
    x->h.count = 0;
    x->h.buf = (int *)x->ring + p;               // what is left of the window
    x->h.bound -= (int)n;
}
// Before a wait: every output's items are committed, or beside a full koibl_mpmc (held).
static void KOIBL__CTX(3) ctx_flush(koibl_io *o) {
    ctx_steps++;
    if (o->share) {                              // long steps pay for lendable waits
        const uint32_t now = KOIBL__CSRR(0x7d4);
        int l = ctx_long + (int)((now - ctx_last) >> KOIBL__LEND_SHIFT);
        ctx_last = now;
        if (l > KOIBL__LEND_MAX) l = KOIBL__LEND_MAX;
        if (o->ctx > 0) o->lend = l;
        ctx_long = l ? l - 1 : 0;
    }
#ifdef KOIBL_DEBUG_HANDLES
    o->gen++;
#endif
    for (int k = 0; k < o->n_out; k++) ctx_commit(o, k);
    if (o->held >> 16) { round_leave(o, o->held >> 16); o->held &= 0xffff; }
}
// It waits until a frame is free beside each full queue.
static __attribute__((noinline, section(".text.koibl_mq.5"))) void ctx_room_mq(koibl_io *o) {
    if (o->held >> 16) { round_leave(o, o->held >> 16); o->held &= 0xffff; }
    for (int k = 0; k < o->n_out; k++)
        if (o->held >> (4 + k) & 1)
            for (;;) {
                bell_take(o);                    // before the test: a later bell ends the wait
                if (!no_frame(o->out[k].mpmc.word)) break;
                ctx_wait(o, 1u << KOIBL__BELL);
            }
    o->held &= ~0xf0;
}
// After a wait: a frame free beside every full koibl_mpmc.
static inline void ctx_room(koibl_io *o) { if (o->held & 0xf0) ctx_room_mq(o); }
// Output k on a lane has no room for a group of n: waits for it. The lane's
// threshold is the largest group that did, and only its home can set it.
static KOIBL__SMALL(9) void ctx_lane_room(koibl_io *o, int k, int n) {
    koibl_lane_out *x = &o->out[k].lane;
    if (n > (int)x->mask + 1 || n > KOIBL__SHARE(o->n_out)) bsg_fail();   // it would never fit
    ctx_flush(o);
    if (n > (int)x->thr) {
        ctx_go_home(o);
        KOIBL__CSRW(0x7c8, (uint32_t)n | 1u << 17 | (uint32_t)(o->ctx + x->ln) << 24);   // the count stays
        x->thr = (uint8_t)n;
    }
    do { ctx_wait(o, 256u << x->ln); lane_window(o, x, n); } while (x->h.bound < n);
    ctx_room(o);
}

// A lane input's next producer with items: x->left becomes how many it has
// now. Its count grows by whole commits, so once `left` items are taken the
// stage is between two commits, and only there may another producer's
// items come (koibl_emit_n: a record stays together).
static inline __attribute__((always_inline)) int lane_next(const koibl_io *o, koibl_lane_in *x, const int away) {
    uint32_t live = x->live;
    int l = x->cur;
    for (int k = x->n; k > 0; k--) {
        if (++l == x->base + x->n) l = x->base;
        if (!(live >> l & 1u)) continue;
        const uint32_t c = away ? ctx_lane(o, l) : lane_count(l);
        if (c & 0xffffu) { x->cur = l; return (int)(c & 0xffffu); }
        if (c >> 31) x->live = live &= ~(1u << l);   // closed after its last items
    }
    return 0;
}
static KOIBL__CTX_MQ(1) int ctx_mq_pop(koibl_io *o, int i, int *out, int max) {
    koibl_mpmc *q = o->in[i].mpmc.q;
    const uint32_t wk = o->in[i].mpmc.wk;
    int oc, orr;
    const int n = koibl_mpmc_try_pop_w(q, out, max, &oc, &orr);
    if (n) {
        if ((wk >> 24) && !(o->held >> (16 + i) & 1)) { o->held |= 0x10000 << i; koibl_amoadd(&q->popping, 1); }
        wake_credits(q, oc, n, (int)(wk >> 24));
    }
    if (n < max && orr < 255) wake_ready(q, orr, max - n, (int)(wk >> 16 & 255u));
    return n;
}
// Up to max items from input i, without waiting.
static inline __attribute__((always_inline)) int ctx_lane_pop(koibl_io *o, int i, int *out, int max, const int away) {
    koibl_lane_in *x = &o->in[i].lane;
    int left = x->left;
    if (!left) {
        left = lane_next(o, x, away);
        if (!left) return 0;
    }
    const int n = left < max ? left : max;
    x->left = left - n;
    koibl_lane_sub *s = &x->sub[x->cur - x->base];
    uint32_t p = s->pos;
    const uint32_t mask = s->mask;
    const volatile int *ring = s->ring;
    int j = 0;
    for (; j + 4 <= n && p + 4u <= mask + 1u; j += 4) {     // a ring in DRAM: four loads in flight
        const int v0 = ring[p], v1 = ring[p + 1], v2 = ring[p + 2], v3 = ring[p + 3];
        out[j] = v0; out[j + 1] = v1; out[j + 2] = v2; out[j + 3] = v3;
        p = (p + 4u) & mask;
    }
    for (; j < n; j++) { out[j] = ring[p]; p = (p + 1u) & mask; }
    s->pos = p;
    __asm__ __volatile__("" ::: "memory");        // the values are here before their room goes back
    if (away) ctx_take(o, x->cur, (uint32_t)n);
    else lane_add((uint32_t)(o->ctx + x->cur), 0u - (uint32_t)n);
    lane_kick(s->peer, (uint32_t)n);
    return n;
}
static KOIBL__COLD int ctx_pop_away(koibl_io *o, int i, int *out, int max) {
    // then they find nothing, for as many as koibl_pop_any tries, so that a
    // stage that never waits comes to a wait (ctx_wait_slow)
    if ((uint32_t)(++ctx_pops - KOIBL__AWAY_POPS) < KOIBL_MAX_IO) return 0;
    return ctx_lane_pop(o, i, out, max, 1);
}
int KOIBL__CTX(0) koibl__try_pop(koibl_io *o, int i, int *out, int max) {
    if (!o->ctx) return koibl__wk_try_pop(o, i, out, max);
    if (KOIBL_IN_KIND(o->kinds, i) != KOIBL_KIND_LANE) return ctx_mq_pop(o, i, out, max);
    if (o->ctx < 0) return ctx_pop_away(o, i, out, max);
    return ctx_lane_pop(o, i, out, max, 0);
}
// Input i was empty: may it still get items (0: it is closed and drained)?
// Then *m gets the lanes that tell. A koibl_mpmc: as closed_pop, 2 while a
// refund is in flight. `open` is from before the try.
static inline __attribute__((always_inline)) int ctx_more(koibl_io *o, int i, int open, uint32_t *m) {
    if (KOIBL_IN_KIND(o->kinds, i) == KOIBL_KIND_LANE) { *m |= o->in[i].lane.live; return o->in[i].lane.live != 0; }
    if (open) { *m |= 1u << KOIBL__BELL; return 1; }
    return o->in[i].mpmc.q->head != o->in[i].mpmc.q->tail ? 2 : 0;
}
static inline int ctx_mq_open(koibl_io *o, int i) {     // before the try; a lane tells after it
    return KOIBL_IN_KIND(o->kinds, i) != KOIBL_KIND_LANE && o->in[i].mpmc.q->open;
}
static __attribute__((noinline, section(".text.koibl_mq.8"))) int ctx_mq_pop_wait(koibl_io *o, int i, int *out, int max) {
    int n;
    ctx_flush(o);
    for (int on = 0;;) {
        if (!on) bell_take(o);
        const int open = ctx_mq_open(o, i);       // open before ready
        uint32_t m = 0;
        n = ctx_mq_pop(o, i, out, max);
        if (n || !ctx_more(o, i, open, &m)) break;
        if (!m) continue;
        if (!on) { bell_on(o, o->in[i].mpmc.q->bell_c); koibl_fence(); on = 1; continue; }   // a second look
        ctx_wait(o, m);
        on = 0;
    }
    ctx_room(o);
    return n;
}
int KOIBL__CTX(1) koibl__pop_wait(koibl_io *o, int i, int *out, int max) {
    if (!o->ctx) return koibl__wk_pop_wait(o, i, out, max);
    if (KOIBL_IN_KIND(o->kinds, i) != KOIBL_KIND_LANE) return ctx_mq_pop_wait(o, i, out, max);
    if (!o->in[i].lane.live) return 0;            // the try that failed saw every producer closed
    ctx_flush(o);
    int n;
    do {
        ctx_wait(o, o->in[i].lane.live);
        n = koibl__try_pop(o, i, out, max);
    } while (!n && o->in[i].lane.live);
    if (o->held & 0xf0) ctx_room(o);
    return n;
}
int KOIBL__CTX_MQ(8) koibl_pop_any(koibl_io *o, int *in, int *out, int max) {
    if (!o->ctx) return koibl__wk_pop_any(o, in, out, max);
    int flushed = 0, n = 0, on = 0;
    for (;;) {
        if (!on) bell_take(o);
        uint32_t m = 0;
        int more = 0;
        for (int i = 0; i < o->n_in; i++) {
            const int open = ctx_mq_open(o, i);
            n = koibl__try_pop(o, i, out, max);
            if (n) { *in = i; break; }
            more |= ctx_more(o, i, open, &m);
        }
        if (n || !more) break;
        if (!flushed) { ctx_flush(o); flushed = 1; }
        if (!m) continue;
        if (m >> KOIBL__BELL && !on) {           // a koibl_mpmc: a second look
            for (int i = 0; i < o->n_in; i++)
                if (KOIBL_IN_KIND(o->kinds, i) != KOIBL_KIND_LANE) bell_on(o, o->in[i].mpmc.q->bell_c);
            koibl_fence();
            on = 1;
            continue;
        }
        ctx_wait(o, m);
        on = 0;
    }
    if (flushed) ctx_room(o);
    return n;
}
int KOIBL__CTX(5) koibl_pop_n(koibl_io *iop, int i, int *out, int n) {
    int got = 0;
    while (got < n) {
        const int k = koibl_pop(iop, i, out + got, n - got);
        if (!k) break;
        got += k;
    }
    return got;
}
void KOIBL__COLD koibl__group_k(const koibl_io *io, int o, int n) {
    uint32_t at = (uint32_t)(o * KOIBL__SHARE(io->n_out) + io->out[o].h.count - n) + 1u;   // an spsc output's buf may be in its ring
    for (n--; n > 0; n -= 32, at += 32u) {
        const uint32_t m = n < 32 ? (1u << n) - 1u : 0xffffffffu, s = at & 31u;
        uint32_t *const b = &group_bits[at >> 5];
        b[0] |= m << s;
        if (s && m >> (32u - s)) b[1] |= m >> (32u - s);
    }
    group_outs |= 1u << o;
}
// Out of room on a koibl_mpmc output, which is committed: a group of n next.
static KOIBL__SMALL(9) void ctx_mq_room(koibl_io *o, int k, int n) {
    if (n > o->out[k].h.bound) {                 // a larger group than it holds before a commit: then it holds that
        if (n > KOIBL__SHARE(o->n_out) || n > o->out[k].mpmc.cap) bsg_fail();   // bigger than its part of the buffer, or the queue
        o->out[k].h.bound = n;
    }
    if (!(o->held >> (4 + k) & 1)) return;
    ctx_flush(o);
    ctx_room(o);
}
void KOIBL__CTX(4) koibl__emit_wait(koibl_io *o, int k, int n) {
    if (!o->ctx) { koibl__wk_emit_wait(o, k, n); return; }
    if (o->closed >> k & 1) bsg_fail();
    ctx_commit(o, k);
#ifdef KOIBL_DEBUG_HANDLES
    o->gen++;
#endif
    if (KOIBL_OUT_KIND(o->kinds, k) != KOIBL_KIND_LANE) ctx_mq_room(o, k, n);
    else {
        lane_window(o, &o->out[k].lane, n);
        if (o->out[k].h.bound < n) ctx_lane_room(o, k, n);
    }
}
void KOIBL__CTX(6) koibl_yield(void) {
    if (running) { koibl__wk_yield(); return; }
    koibl_io *o = koibl__ctx_io[koibl__self()];
    ctx_flush(o);
    ctx_wait(o, 0);                               // once a round of the ready contexts
    ctx_room(o);
}
static KOIBL__COLD void ctx_yield_on(koibl_io *o, const volatile int32_t *word, int32_t seen) {
    ctx_flush(o);
    // At least one turn for the others, as the worker gives: a stage that
    // changed the word itself may come here again and again, for what they do.
    int k = 0;
    do {
        if (o->share && k >= 4) ctx_wait_word(o, word, seen);
        else KOIBL__CTX_WAIT(0);
        k++;
    } while (*word == seen);
    ctx_room(o);
}

// Closes output k: its items are committed, and a fence has passed.
static KOIBL__COLD void ctx_close_out(koibl_io *o, int k) {
    koibl_mpmc *q = ctx_g->stages[o->j].img.out[k];
    if (KOIBL_OUT_KIND(o->kinds, k) == KOIBL_KIND_LANE) {
#ifdef KOIBL_HWCTX_HWM
        if (o->out[k].lane.peer >> 30 != 1u) {       // a queue in another cell: its DRAM is out of reach
            koibl_amoadd(&q->hwm, o->out[k].lane.hwm);   // each producer's own ring
            koibl_fence();
        }
#endif
        lane_kick(o->out[k].lane.peer, KOIBL__LANE_CLOSE);
    } else if (o->held >> k & 1) round_shut(q, o->out[k].mpmc.word);
    else mq_shut(q);
    o->out[k].h.bound = 0;
}
static KOIBL__COLD void ctx_close(koibl_io *o, int k) {
    if (o->closed >> k & 1) return;
    o->closed |= 1 << k;
    ctx_commit(o, k);
#ifdef KOIBL_DEBUG_HANDLES
    o->gen++;
#endif
    koibl_fence();
    ctx_close_out(o, k);
}

// A context's life: the stage's function, then its outputs close. It never
// switches after counting itself done, so once the worker runs, the
// contexts of finished stages are gone.
static KOIBL__COLD __attribute__((used)) void ctx_main(koibl_io *o) {
    koibl_rt_stage *s = &ctx_g->stages[o->j];
    koibl_coro *c = s->img.state;
    void *state = koibl_ptr(c->state);
    koibl__state = state;
    ctx_room(o);
    ((void (*)(void *, koibl_io *))(uintptr_t)c->fn)(state, o);
    ctx_flush(o);
    ctx_go_home(o);
    koibl_fence();
    for (int k = 0; k < o->n_out; k++)
        if (!(o->closed >> k & 1)) ctx_close_out(o, k);
    s->done = 1;
    koibl_fence();
    if (koibl_amoadd(ctx_g->done_count, 1) + 1 == ctx_g->n) ctx_all_done();
}
// Where a new context starts: gp, tp, its koibl_io and stack, ctx_main; then it exits.
extern char koibl__ctx_entry[];
__asm__(".pushsection .text.koibl_cold,\"ax\",@progbits\n"
        ".globl koibl__ctx_entry\nkoibl__ctx_entry:\n"
        "    .option push\n    .option norelax\n    lui gp, %hi(_gp)\n    addi gp, gp, %lo(_gp)\n    .option pop\n"
        "    csrr t0, 0x7d1\n    andi t0, t0, 7\n    slli t0, t0, 2\n"
        "    lui t1, %hi(koibl__ctx_io)\n    addi t1, t1, %lo(koibl__ctx_io)\n    add t0, t0, t1\n"
        "    lw a0, 0(t0)\n    lw sp, 0(a0)\n"
        "    lw tp, 4(a0)\n"
        "    call koibl__ctx_main\n"
        "    csrw 0x7d3, x0\n"
        ".popsection\n");
__attribute__((used)) KOIBL__COLD void koibl__ctx_main(koibl_io *o) { ctx_main(o); }

// This tile's contexts: their koibl_ios and lanes, from what tile 0's setup
// chose. Every tile does this before a barrier, and only after it may
// anybody add to a lane.
static void lane_open(uint32_t id, uint32_t thr, int input) { KOIBL__CSRW(0x7c8, thr | (uint32_t)input << 16 | id << 24); }
_Static_assert(__builtin_offsetof(koibl_io, out) == KOIBL__CTX_IO_BASE, "KOIBL__CTX_IO_BASE");
_Static_assert(sizeof ((koibl_io *)0)->out[0] == KOIBL__CTX_OUT_BYTES, "KOIBL__CTX_OUT_BYTES");
_Static_assert(sizeof(koibl_lane_sub) == KOIBL__CTX_SUB_BYTES, "KOIBL__CTX_SUB_BYTES");
KOIBL__COLD void koibl__ctx_build(koibl_rt_graph *g, const koibl_ctx_home *homes, uint32_t steal, uint32_t workers) {
    const uint32_t me = (uint32_t)(__bsg_y * bsg_tiles_X + __bsg_x);
    ctx_g = g;
    ctx_steps = 0;
    ctx_steal_on = steal;
    help_tiles = workers < KOIBL__CTX_TILES ? workers : KOIBL__CTX_TILES;
    help_t = me;
    if (help_tiles > 1u) help_next();
    help_any = 0;
    for (uint32_t i = 0; i < KOIBL__CTX_TILES; i++) help_q[i] = 0;
    ctx_long = KOIBL__LEND_FIRST;
    ctx_next = 0;
    __asm__("mv %0, tp" : "=r"(ctx_tp));
    for (int c = 1; c < 8; c++) koibl__ctx_io[c] = 0;
    koibl__ctx_io[0] = &io;
    lane_open(KOIBL__BELL, 1, 0);
    for (int j = 0; j < g->n; j++) {
        const koibl_ctx_home *h = &homes[j];
        const uint32_t home = h->home;
        if (!home || (home >> 3 & 31u) != me) continue;
        const koibl_rt_stage *s = &g->stages[j];
        const uint32_t id = (home & 7u) << 3;
        const koibl_coro *c = s->img.state;
        koibl_io *o = (koibl_io *)(uintptr_t)h->mem;
        for (uint32_t w = 0; w < h->bytes / 4u; w++) ((int *)o)[w] = 0;
        o->sp = c->stack + c->bytes;
        o->tp = ctx_tp;
        o->n_in = s->img.n_in;
        o->n_out = s->img.n_out;
        o->ctx = (int)id;
        o->j = j;
        o->bell = me << 3 | (home & 7u);
        o->coro = 1;
        if (h->share) {                                    // o->lend: its first flush sets it
            const uint32_t org = (uint32_t)__bsg_grp_org_x | (uint32_t)__bsg_grp_org_y << 6;
            KOIBL__CSRW(0x7d8, (h->share + (org | org << 12)) | (home & 7u) << 24 | 1u << 31);
            o->share = (int)h->bytes;
        } else KOIBL__CSRW(0x7d8, (home & 7u) << 24);
        uint32_t lanes = 0;                                // ports on lanes: input k bit k, output k bit 8 + k
        for (int l = 0; l < (int)h->n_lanes; l++) {
            const uint32_t p = h->lane[l].port;
            lanes |= p & 8u ? 256u << (p & 7u) : 1u << p;
        }
        for (int k = 0; k < o->n_in; k++)
            if (!(lanes >> k & 1u)) { o->in[k].mpmc.q = s->img.in[k]; o->in[k].mpmc.wk = s->img.in[k]->wk_b; }
        for (int k = 0; k < o->n_out; k++) {
            koibl_mpmc_out *x = &o->out[k].mpmc;
            x->h.buf = pool + k * (s->img.share & 255);
            if (lanes >> (8 + k) & 1u) continue;
            x->q = s->img.out[k];
            x->cap = x->q->cap;
            x->h.bound = (int)s->img.bound[k];
            x->batch = x->q->wk_b >> 16 & 255u;
            x->word = s->img.word[k];
        }
        for (int l = 0; l < (int)h->n_lanes; l++) {
            const koibl_ctx_lane *a = &h->lane[l];
            const int k = (int)(a->port & 7u);
            if (a->port & 8u) {                            // an output
                koibl_lane_out *x = &o->out[k].lane;
                x->pool = x->h.buf;
                x->ring = (volatile int *)(uintptr_t)a->ring;
                x->mask = a->mask;
                x->peer = a->peer;
                x->ln = (int8_t)l;
                x->thr = 1;
                x->h.buf = (int *)(uintptr_t)a->ring;
                o->kinds |= (uint32_t)KOIBL_KIND_LANE << (KOIBL_KINDS_OUT + 4 * k);
                lane_open(id + (uint32_t)l, x->thr, 0);
                lane_add(id + (uint32_t)l, a->mask + 1u);
            } else {
                koibl_lane_in *x = &o->in[k].lane;
                koibl_lane_sub *b = (koibl_lane_sub *)(uintptr_t)a->sub;
                if (!x->n) {                               // its first producer
                    o->kinds |= (uint32_t)KOIBL_KIND_LANE << (4 * k);
                    x->base = x->cur = (int8_t)l;
                    x->sub = b;
                }
                x->live |= 1u << l;
                x->n++;
                *b = (koibl_lane_sub){ (volatile int *)(uintptr_t)a->ring, 0, a->mask, a->peer };
                const uint32_t t = s->batch < 1 ? 1u : (uint32_t)s->batch;
                lane_open(id + (uint32_t)l, t > a->mask ? a->mask + 1u : t, 1);
            }
        }
        lane_open(id + KOIBL__BELL, 1, 0);
        koibl__ctx_io[home & 7u] = o;
    }
}
static KOIBL__COLD void ctx_spawn_all(void) {
    for (uint32_t c = 1; c < 8; c++)
        if (koibl__ctx_io[c]) KOIBL__CSRW(0x7d2, ((uint32_t)(uintptr_t)koibl__ctx_entry & 0xffffffu) | c << 24);
}
// Context 0 runs the stage in context c of the tile at home (its memory's
// address here) until it waits, and gives it back: the steal was granted.
static KOIBL__COLD void ctx_words(volatile int *to, const volatile int *from, uint32_t n) {
    uint32_t w = 0;
    for (; w + 4u <= n; w += 4u) {               // four loads in flight
        const int v0 = from[w], v1 = from[w + 1], v2 = from[w + 2], v3 = from[w + 3];
        to[w] = v0; to[w + 1] = v1; to[w + 2] = v2; to[w + 3] = v3;
    }
    for (; w < n; w++) to[w] = from[w];
}
static uint32_t ctx_from(uint32_t home, uint32_t peer) { return peer < 64u ? home + KOIBL__LANE_EPA + 4u * peer : peer; }
static KOIBL__COLD void ctx_run_away(uint32_t home, uint32_t c) {
    koibl_io *const o = *(koibl_io *volatile *)(uintptr_t)(home + (uint32_t)(uintptr_t)&koibl__ctx_io[c]);
    void *const state = *(void *volatile *)(uintptr_t)(home + (uint32_t)(uintptr_t)&koibl__ctx_state[c]);
    volatile int *const there = (volatile int *)(uintptr_t)(home + (uint32_t)(uintptr_t)o);
    ctx_words((int *)o, there, (uint32_t)there[__builtin_offsetof(koibl_io, share) / 4] / 4u);
    // what is local to the home, seen from here
    volatile int *ring[KOIBL_MAX_IO];
    for (int i = 0; i < o->n_in; i++)
        if (KOIBL_IN_KIND(o->kinds, i) == KOIBL_KIND_LANE)
            for (int k = 0; k < o->in[i].lane.n; k++) {
                koibl_lane_sub *s = &o->in[i].lane.sub[k];
                if ((uint32_t)(uintptr_t)s->ring < 0x1000u) s->ring = (volatile int *)(uintptr_t)(home + (uint32_t)(uintptr_t)s->ring);
                s->peer = ctx_from(home, s->peer);
            }
    for (int k = 0; k < o->n_out; k++)
        if (KOIBL_OUT_KIND(o->kinds, k) == KOIBL_KIND_LANE) {
            koibl_lane_out *x = &o->out[k].lane;
            ring[k] = x->ring;
            if ((uint32_t)(uintptr_t)x->ring < 0x1000u) {
                x->ring = (volatile int *)(uintptr_t)(home + (uint32_t)(uintptr_t)x->ring);
                if (x->h.buf != x->pool) x->h.buf = (int *)(uintptr_t)(home + (uint32_t)(uintptr_t)x->h.buf);
            }
            x->peer = ctx_from(home, x->peer);
        }
    o->away = home + KOIBL__LANE_EPA + 4u * (uint32_t)o->ctx;
    o->ctx = -o->ctx;
    o->lend = 1;
    ctx_pops = 0;
    koibl__ctx_io[0] = o;
    koibl__ctx_state[0] = state;
    ctx_last = KOIBL__CSRR(0x7d4);
    koibl__coro_switch(&ctx_thief_sp, o->sp);
    koibl__ctx_io[0] = &io;
    // back: what a step changes
    o->ctx = -o->ctx;
    o->epoch++;
    ctx_words(there, (int *)o, KOIBL__CTX_IO_BASE / 4u);
    koibl_io *const h = (koibl_io *)(uintptr_t)there;
    for (int i = 0; i < o->n_in; i++)
        if (KOIBL_IN_KIND(o->kinds, i) == KOIBL_KIND_LANE)
            for (int k = 0; k < o->in[i].lane.n; k++) {
                const koibl_lane_sub *s = &o->in[i].lane.sub[k];
                ((koibl_lane_sub *)(uintptr_t)(home + (uint32_t)(uintptr_t)s))->pos = s->pos;
            }
    for (int k = 0; k < o->n_out; k++) {
        if (KOIBL_OUT_KIND(o->kinds, k) == KOIBL_KIND_LANE) {
            koibl_lane_out *x = &o->out[k].lane;
            if (x->h.buf != x->pool) x->h.buf = (int *)ring[k] + (x->h.buf - (int *)x->ring);
            h->out[k].lane.h = x->h;
            h->out[k].lane.pos = x->pos;
            h->out[k].lane.hwm = x->hwm;
        } else ctx_words((volatile int *)&h->out[k], (int *)&o->out[k], KOIBL__CTX_OUT_BYTES / 4u);
    }
    koibl_fence();
    *(volatile uint32_t *)(uintptr_t)(home + KOIBL__STEAL_EPA + 32u + 4u * c) = ctx_back;
}
// The worker's loop on a tile that has only contexts to run: asleep until
// every stage is done, or, where stages may run on other tiles, looking for
// one whenever this tile has had nothing to run for a while.
// Has tile t a stage for context 0 to run? Then it is lent, to ctx_next.
static KOIBL__COLD int ctx_ask(uint32_t t) {
    const uint32_t home = (uint32_t)bsg_remote_ptr(t % (uint32_t)bsg_tiles_X, t / (uint32_t)bsg_tiles_X, 0);
    const uint32_t got = *(volatile uint32_t *)(uintptr_t)(home + KOIBL__STEAL_EPA);
    KOIBL__ST(0);
    if (!(got >> 31)) return 0;
    int fixed = 0;
    for (uint32_t c = 1; c < 8; c++)
        if (koibl__ctx_io[c] && koibl__ctx_io[c]->fixed) { fixed = 1; lane_add(c << 3 | KOIBL__BELL, 1); }
    if (fixed) {                                 // not yet: back as it was
        if (ctx_long < 8) ctx_long = 8;
        *(volatile uint32_t *)(uintptr_t)(home + KOIBL__STEAL_EPA + 4u * (got & 7u)) = 0;
        return 0;
    }
    ctx_next = home;
    ctx_next_c = got & 7u;
    return 1;
}
static KOIBL__COLD void ctx_sleep(koibl_rt_graph *g, uint32_t tiles) {
    uint32_t idle = 64, t = (uint32_t)(__bsg_y * bsg_tiles_X + __bsg_x);
    const uint32_t me = t;
    for (;;) {
        const uint32_t b = KOIBL__CSRR(0x7c7) & 0xffffu;
        if (b) KOIBL__CSRW(0x7c7, b);
        if (ctl[0] >= g->n) return;
        if (help_any) help_do();
        if (!ctx_steal_on) { KOIBL__CTX_WAIT(1u << KOIBL__BELL); continue; }
        do {
            KOIBL__CTX_WAIT(1u << 17 | (idle >> 2) << 18);
            for (uint32_t k = 1; k < tiles; k++) {
                if (++t >= tiles) t = 0;
                if (t == me) continue;
                if (!ctx_ask(t)) continue;
                while (ctx_next) {
                    const uint32_t home = ctx_next;
                    ctx_next = 0;
                    KOIBL__ST(1);
                    ctx_run_away(home, ctx_next_c);
                }
                idle = 32;
                break;
            }
            idle = idle < 512u ? 2u * idle : 1020u;
        } while (!(KOIBL__CSRR(0x7c7) & 0xffffu));
    }
}
#endif /* KOIBL_HWCTX */

// The scan over the set bits only: a bit says "maybe runnable", and stays set
// while the stage runs; the claim keeps two tiles off one stage.
int KOIBL__HOT(04) koibl_worker(koibl_rt_graph *g) {
    ctl = g->done_count;
    rbulk = g->bulk;
    nw = (int)KOIBL__CTL_W(g->n);
    worker_init(g);
#ifdef KOIBL_DEBUG_HANDLES
    run_error = g->error;
#endif
    int ran_total = 0;
    uint32_t round = 0;
#ifdef KOIBL_HWCTX
    ctx_spawn_all();
    if (!mine_any) {
        ctx_sleep(g, ctx_steal_on);
#ifdef KOIBL_READY_STATS                         // here rounds: asks of other tiles; claims: steals; empty: waits of stolen stages
        for (int k = 0; k < 5; k++) { koibl_amoadd(ctl + 8 * nw + k, (int)st_n[k]); st_n[k] = 0; }
#endif
        return ctx_steps;
    }
#endif
#ifdef KOIBL_HWSCHED
    // the unit takes a stage (claimed in its home's ready word, marked in
    // its running word), or answers -1 (none), or -2 (every stage done); the
    // release sets the ready bit again (rerun) when the stage can go on, as
    // idle_bit would have kept it, then clears the running bit. A wake-up
    // during the step sets the ready bit, so the stage runs again after it.
    for (;;) {
        const int t = hu[KOIBL__HU_TAKE];
        if (t == -2) break;
        int ran = 0;
        if (t != -1) {
            const int j = (t >> 16 << 5) + (t & 31);
            koibl_rt_stage *s = &g->stages[j];
            if (j != cl_j) { fetch(&cl, s, j, 1); cl_j = j; }
            io.pending = 0x7fff;                  // try_step leaves it so if no step ran
            if (!s->done) ran = try_step(g, &cl);
            KOIBL__ST(1);
            if (!ran) KOIBL__ST(2);
            const int idle = ran ? io.pending >= 2 || io.pending == KOIBL__WAIT_WORD : io.pending != 1;
            const int rerun = !s->done && (!idle || runnable(g, &cl));
            koibl_fence();                        // the step's writes before another tile takes it
            hu[KOIBL__HU_RELEASE] = (t & 0xffffff) | rerun << 24;
        }
        ran_total += ran;
        KOIBL__ST(0);
        if (!ran || !(++round & 7u)) poll(g, ran);
    }
#else
    for (;;) {
        // one line: the done count and the first ready word (loads in flight)
        const int done = ctl[0];
        uint32_t v = (uint32_t)ctl[1], m = mine0;
        if (done >= g->n) break;
        int ran = 0;
        for (int w = 0;;) {
            v &= m;
            while (v && !ran) {                   // downstream first
                const int j = (w << 5) + low_bit(v);
                v &= v - 1u;
                koibl_rt_stage *s = &g->stages[j];
                if (s->claim || koibl_amoswap(&s->claim, 1)) continue;   // another tile has it
                if (j != cl_j) { fetch(&cl, s, j, 1); cl_j = j; }
                // -DKOIBL_RERUN (milestone15.md H0): run it again in place (its
                // claim and copy kept) while it can go on and no more downstream
                // stage of this word is ready, at most 16 times; one call site,
                // so try_step stays inline
                int last = 0;                     // the last step's result, for the clear below
                for (int k = 0;; k++) {
                    io.pending = 0x7fff;          // try_step leaves it so if no step ran
                    if (!s->done) last = try_step(g, &cl);
                    ran |= last;
#ifdef KOIBL_RERUN
                    if (last && k < 15 && (unsigned)io.pending < 2u && !s->done &&
                        !((uint32_t)ctl[8 * w + 1] & m & ((1u << (j & 31)) - 1u))) continue;
#endif
                    break;
                }
                KOIBL__ST(1);
                if (!ran) KOIBL__ST(2);
                // A step that yielded (pending 1) can run again: its bit stays. One
                // that now waits on an input or a word clears it while it holds the
                // claim (else the next round claims it for nothing, which the scan's
                // test before the claim never did); one that made no progress too.
                if (last ? io.pending >= 2 || io.pending == KOIBL__WAIT_WORD : io.pending != 1) idle_bit(g, &cl);
                koibl_fence();
                s->claim = 0;
            }
            if (ran || ++w >= nw) break;
            v = (uint32_t)ctl[8 * w + 1];
            m = (uint32_t)mymask[w];
        }
        ran_total += ran;
        KOIBL__ST(0);
        if (!ran || !(++round & 7u)) poll(g, ran);
#ifdef KOIBL_HWCTX
        KOIBL__CTX_WAIT(0);                       // the contexts' turn
        if (help_any) help_do();
#endif
    }
#endif
#ifdef KOIBL_READY_STATS
    for (int k = 0; k < 5; k++) { koibl_amoadd(ctl + 8 * nw + k, (int)st_n[k]); st_n[k] = 0; }
#endif
#ifdef KOIBL_HWCTX
    ran_total += ctx_steps;
#endif
    return ran_total;
}

// Blocking stages (milestone6.md). A blocking stage is a coroutine. A step
// resumes it until it waits: koibl_pop on an empty input, koibl_emit without
// room in the queue, or koibl_yield. io.wait says which,
// and becomes the stage's pending word, so a scan runs it again only when it
// can go on. What it emitted is committed when the step ends, as for a step
// function.
//
// DMEM mode (koibl_coro): the stage runs on coro_area, at the same address on
// every tile, so the pointers in its frames stay right wherever it goes on.
// When it waits, the area's live part [sp, top) goes to its save area in
// DRAM; resuming copies it back unless this tile's area still holds that
// very copy (resident, gen). DRAM mode: the stage runs on its own stack in
// DRAM, and a switch only moves registers. Either way the worker's
// registers stay on its stack in DMEM (koibl__coro_switch), and a resume
// loads the koibl_coro's words at once, in one round trip to DRAM.
#define CORO_WORDS (KOIBL_CORO_DMEM ? KOIBL_CORO_DMEM / 4u : 1u)
#define CORO_CANARY 0xc0a0ca11u
#define CORO_FRAME 112                  // koibl__coro_switch's saved registers
static uint32_t coro_area[CORO_WORDS] __attribute__((aligned(16)));
static uint32_t worker_sp, coro_sp;
static koibl_coro *running;              // the coroutine this tile is running

// -DKOIBL_DEBUG_HANDLES: a wait, or a commit inside a step, makes the spans
// taken before it stale. The count is the stage's own (in its koibl_coro),
// so it follows the stage to whichever tile resumes it; a per-tile count
// can come back to the same value there.
static inline void gen_bump(void) {
#ifdef KOIBL_DEBUG_HANDLES
    if (running) io.gen = ++running->dbg_gen;
    else io.gen++;
#endif
}
static koibl_coro *resident;             // whose stack coro_area holds
static uint32_t resident_gen;
#define CORO_DONE (-1)                  // io.wait: the stage function returned

// koibl__coro_switch(save, sp): pushes the callee-saved registers, stores sp
// in *save, moves to sp and pops its registers there. In .text with the
// worker loop: every wait runs it, so it must not share I-cache sets with
// the loop (milestone6.md; .text.koibl_deep, after libc, did).
void koibl__coro_switch(uint32_t *save, uint32_t sp);
#ifdef KOIBL_HWCTX
#define KOIBL__SWITCH_SECTION ".text.koibl_wk.00"
#else
#define KOIBL__SWITCH_SECTION ".text.koibl_hot.00"
#endif
__asm__(".pushsection " KOIBL__SWITCH_SECTION ",\"ax\",@progbits\n"
        ".globl koibl__coro_switch\n.type koibl__coro_switch, @function\n"
        "koibl__coro_switch:\n"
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
        ".size koibl__coro_switch, .-koibl__coro_switch\n"
        ".popsection\n");

// -DKOIBL_READY: these four after the pop (09a-09d): the bigger worker had
// pushed the pop's end round the 4 KB I-cache onto the coroutine switch.
#define KOIBL__HOT_Y(n, r) KOIBL__HOT(r)
void KOIBL__HOT_Y(05, 09a) koibl__yield(void) {
    if (!running) bsg_fail();                   // a wait outside a blocking stage
    gen_bump();                                  // every wait: spans taken before it are stale
    koibl__coro_switch(&coro_sp, worker_sp);
}

// koibl_out_wrote on a stale span (-DKOIBL_DEBUG_HANDLES): the run fails.
#ifdef KOIBL_DEBUG_HANDLES
KOIBL__COLD void koibl__handle_fault(koibl_io *iop, int o) {
    (void)iop; (void)o;
    if (run_error) *run_error = KOIBL_ERR_HANDLE;
    koibl_fence();
}
#endif

#ifdef KOIBL_HWCTX
KOIBL__WK_API void KOIBL__HOT_Y(06, 09b) koibl__wk_yield(void) {
#else
void KOIBL__HOT_Y(06, 09b) koibl_yield(void) {
#endif
    io.wait = 1;
    koibl__yield();
}

#ifdef KOIBL_HWCTX
koibl_io * KOIBL__HOT_Y(07, 09c) koibl_stage_io(void) { return koibl__ctx_io[koibl__self()]; }
#else
koibl_io * KOIBL__HOT_Y(07, 09c) koibl_stage_io(void) { return &io; }    // one koibl_io per tile, at the same address on each
#endif

void KOIBL__HOT_Y(08, 09d) koibl_yield_on(const volatile int32_t *word, int32_t seen) {
#ifdef KOIBL_HWCTX
    if (!running) { ctx_yield_on(koibl__ctx_io[koibl__self()], word, seen); return; }
#endif
    if (!running) bsg_fail();                   // only a blocking stage waits
    io.wait = KOIBL__WAIT_WORD;
    io.watch = word;
    io.seen = seen;
    koibl__yield();
}

static void coro_run(koibl_coro *c) {
    ((void (*)(void *, koibl_io *))(uintptr_t)c->fn)(koibl_ptr(c->state), &io);
}

// The first frame a new stage's switch pops returns here.
static void __attribute__((noreturn, used, section(".text.koibl_cold"))) coro_start(void) {
    coro_run(running);
    io.wait = CORO_DONE;
    koibl__coro_switch(&coro_sp, worker_sp);   // never resumed
    __builtin_unreachable();
}

koibl_status KOIBL__HOT(01) koibl__coro_step(void *p, koibl_io *iop) {
    koibl_coro *c = p;
    (void)iop;                                  // == &io
    const koibl_coro k = *c;                     // every word in one round trip
    const int dmem = KOIBL_CORO_DMEM && k.mode == KOIBL_CORO_DMEM_MODE;
    const uint32_t top = dmem ? (uint32_t)(uintptr_t)&coro_area[CORO_WORDS] : k.stack + k.bytes;
    const uint32_t lo = top - k.bytes;          // DMEM mode: its save area holds [lo, top)
    volatile uint32_t *save = (uint32_t *)(uintptr_t)k.stack;
    io.wait = 0;
    koibl__state = koibl_ptr(k.state);
    running = c;
#ifdef KOIBL_DEBUG_HANDLES
    io.gen = k.dbg_gen;
#endif
    uint32_t sp = k.sp;
    if (!sp) {                                  // a new stage: a frame for koibl__coro_switch to pop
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
    koibl__coro_switch(&worker_sp, sp);
    running = 0;
    if (dmem && coro_area[0] != CORO_CANARY) bsg_fail();   // it ran past the area
    if (io.wait == CORO_DONE) {
        c->sp = 0;
        return KOIBL_DONE;
    }
    sp = coro_sp;
    if (sp < lo + (dmem ? 0u : 16u)) bsg_fail();   // deeper than koiblcc's depth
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
    for (int o = 0; o < io.n_out; o++) progress |= io.out[o].h.count;
    return progress ? KOIBL_CONTINUE : KOIBL_BLOCKED;
}

// A closed input is empty only once every committed item is claimed
// (head == tail; tail is final once the input closes). A try_pop can see
// none while another consumer's overshoot is still being refunded, so a
// closed input with head < tail is tried again.
#ifdef KOIBL_HWCTX
KOIBL__WK_API int KOIBL__HOT(09) koibl__wk_try_pop(koibl_io *iop, int i, int *out, int max) {
#else
int __attribute__((noinline)) KOIBL__HOT(09) koibl__try_pop(koibl_io *iop, int i, int *out, int max) {
#endif
    if (__builtin_expect(KOIBL_IN_KIND(iop->kinds, i) != 0, 0)) return spsc_pop(iop->in[i].spsc.c, out, max);
    koibl_mpmc *q = iop->in[i].mpmc.q;
    int oc, orr;
    const int n = koibl_mpmc_try_pop_w(q, out, max, &oc, &orr);
#ifdef KOIBL_HWCTX
    if (n) {
        if (cur->in_round & ~wk_popping & 1 << i) { wk_popping |= 1 << i; koibl_amoadd(&q->popping, 1); }
        wake_credits(q, oc, n, wk_popping >> i & 1);
    }
#else
    if (n) wake_credits(q, oc, n, KOIBL__IN_MAX(cur, i));
#endif
    if (n < max && orr < 255) wake_ready(q, orr, max - n, (int)(q->wk_b >> 16 & 255u));   // its give-back
    return n;
}

#ifdef KOIBL_HWCTX
// koibl__copy's two halves where groups matter.
// The marks v of output 0's n (1 to 32) items from p on.
static inline void copy_marks(int p, uint32_t v, int n) {
    const uint32_t s = (uint32_t)p & 31u;
    v &= 0xffffffffu >> (32 - n);
    group_bits[p >> 5] |= v << s;
    group_bits[(p >> 5) + 1] |= v >> 1 >> (31u - s);
    group_outs |= 1u;
}
// send, from a q_p that keeps the groups: as many whole ones as fit in
// `room` items at out, and their marks. This stage is q's only consumer, so
// it looks before it takes.
KOIBL__COLD int koibl__copy_send(koibl_mpmc *q, int *out, int room) {
    const int t = q->head, have = q->tail - t, m = q->cap - 1;   // up to the end of a commit
    int n = have < room ? have : room, i = 0;
    volatile int *const slot = q->slot;
    if (n <= 0) return 0;
    KOIBL__RUNS(q, t + i, n, m, p, run) {
        const int end = i + run;
        for (; i + 4 <= end; i += 4, p += 8) {
            uint32_t q0, q1, q2, q3;
            int v0, v1, v2, v3;
            do {                                     // again if its producer is still at it
                q0 = (uint32_t)p[0]; q1 = (uint32_t)p[2]; q2 = (uint32_t)p[4]; q3 = (uint32_t)p[6];
                v0 = p[1]; v1 = p[3]; v2 = p[5]; v3 = p[7];
                KOIBL__LOADED(q0, q1, q2, q3);
                const uint32_t x = (uint32_t)(t + i + 1);
                q0 -= x; q1 -= x + 1u; q2 -= x + 2u; q3 -= x + 3u;
            } while (__builtin_expect((q0 | q1 | q2 | q3) > 1u, 0));
            out[i] = v0; out[i + 1] = v1; out[i + 2] = v2; out[i + 3] = v3;
            const uint32_t g = q0 | q1 << 1 | q2 << 2 | q3 << 3, s = (uint32_t)i & 31u;   // a run may start anywhere
            group_bits[i >> 5] |= g << s;
            if (s > 28u) group_bits[(i >> 5) + 1] |= g >> (32u - s);
        }
        for (; i < end; i++, p += 2) {
            uint32_t q0;
            do q0 = (uint32_t)(p[0] - (t + i + 1)); while (q0 > 1u);
            out[i] = p[1];
            group_bits[i >> 5] |= q0 << (i & 31);
        }
    }
    if (n < have) {                                  // does the last one go on?
        volatile int *const s = slot + 2 * ((t + n) & m);
        uint32_t q0;
        do q0 = (uint32_t)(s[0] - (t + n + 1)); while (q0 > 1u);
        if (q0) {
            int k = n - 1;
            while (k > 0 && group_bits[k >> 5] >> (k & 31) & 1u) k--;
            for (i = k; i < n; i++) group_bits[i >> 5] &= ~(1u << (i & 31));
            n = k;
        }
    }
    for (i = 0; i < KOIBL_BUF_WORDS / 32; i++) if (group_bits[i]) group_outs |= 1u;
    if (!n) {
        if (room == cur->bound[0]) bsg_fail();       // all the room there ever is, and not one group: too large for the ring
        return 0;
    }
    while (q->ready < n) { }                         // the slots are written before it says so
    koibl_amoadd(&q->ready, -n);
    koibl_amoadd(&q->head, n);
    koibl_mpmc_free(q, t, n, m);
    const int oc = koibl_amoadd(&q->credits, n);
    if (cur->in_round & ~wk_popping & 1) { wk_popping |= 1; koibl_amoadd(&q->popping, 1); }
    wake_credits(q, oc, n, wk_popping & 1);
    return n;
}
// recv or a drain, from ring c: as many whole groups as fit. all: nobody
// said what belongs together (the host's frames), so a frame stays whole.
KOIBL__COLD int koibl__copy_recv(koibl_spsc *c, int *out, int room, int all) {
    const uint32_t size = c->size, t = KOIBL_TAIL_POS(*ring_word(c->ring, R_TAIL));
    uint32_t h = c->pos, k = c->aux;
    int n = 0;
    while (h != t && n < room) {
        const uint32_t sl = ring_slot(h, size);
        const int w = *ring_word(c->ring, sl), len = w & 0xffff;
        uint32_t mk[KOIBL_BUF_WORDS / 32 + 2] = { 0 };
        if (w >> 16) for (int j = 0; j < len; j += 32) mk[j >> 5] = (uint32_t)*ring_word(c->ring, ring_slot(ring_adv(h, 1u + (uint32_t)(len + (j >> 5)), size), size));
        int take = len - (int)k;
        if (take > room - n) {
            take = room - n;
            if (all) take = 0;
            while (take && mk[(k + (uint32_t)take) >> 5] >> ((k + (uint32_t)take) & 31u) & 1u) take--;
            if (!take) break;
        }
        ring_items(c, sl + 1u + k, out + n, take, size);
        if (all || w >> 16)                          // the first one starts a group
            for (int j = 1; j < take; j += 32) {
                const uint32_t at = k + (uint32_t)j, *const b = &mk[at >> 5], s = at & 31u;
                const uint32_t v = all ? 0xffffffffu : b[0] >> s | (s ? b[1] << (32u - s) : 0u);
                copy_marks(n + j, v, take - j < 32 ? take - j : 32);
            }
        n += take;
        k += (uint32_t)take;
        if ((int)k == len) { h = ring_adv(h, (uint32_t)len + 1u + (w >> 16 ? ((uint32_t)len + 31u) >> 5 : 0u), size); k = 0; }
    }
    if (n) {
        c->aux = k;
        if (h != c->pos) { c->pos = h; *ring_word(c->ring, R_HEAD) = (int)h; }
    }
    return n;
}
#endif
// spsc: once closed, one pop takes what is left (the tail is final).
static KOIBL__COLD int closed_pop(koibl_io *iop, int i, int *out, int max) {
    koibl_mpmc *q = iop->in[i].mpmc.q;
    for (;;) {
        int n = koibl_try_pop(iop, i, out, max);
        if (n || KOIBL_IN_KIND(iop->kinds, i) || q->head == q->tail) return n;
    }
}

#ifdef KOIBL_HWCTX
KOIBL__WK_API KOIBL__COLD int koibl__wk_pop_wait(koibl_io *iop, int i, int *out, int max) {
#else
KOIBL__COLD int koibl__pop_wait(koibl_io *iop, int i, int *out, int max) {
#endif
    for (;;) {
        if (!in_open(iop, i)) return closed_pop(iop, i, out, max);   // open before ready
        iop->wait = 2 + i;
        koibl__yield();
        int n = koibl_try_pop(iop, i, out, max);
        if (n) return n;
    }
}

// No room on output o for the next n items: commit what the step emitted
// there and take room again at once, so the stage goes on without a switch;
// only a full queue makes it wait. Without KOIBL_HWCTX this is also how a step
// gets its first room: it starts with none on any output, and what it has
// (held: the outputs) is committed or given back when it waits. So a stage
// holds room only while it runs, on the outputs it emits to (*from user*: "get
// rid of the automatic allocation"). When each step reserved some on every
// output, three producers of groups of 3 could keep each other out of queues of
// 4 for good: one slot each in every queue, and never 3 free (bringup.md B54).
#ifdef KOIBL_HWCTX
KOIBL__WK_API void KOIBL__HOT(10) koibl__wk_emit_wait(koibl_io *iop, int o, int n) {
    // past a step's room; closed; or a group bigger than the queue or its part of the buffer
    if (!iop->coro || !cur->bound[o] || n > (KOIBL_OUT_KIND(iop->kinds, o) ? cur->bound[o] : iop->out[o].mpmc.cap) || n > (cur->share & 255)) bsg_fail();
    do {
        koibl__commit(o);
        iop->emitted += iop->out[o].h.count;
        iop->out[o].h.count = 0;
        gen_bump();                              // o's buffer starts over: spans are stale
        if (out_reserve(iop, o, n)) return;
        iop->held &= ~(1 << o);
        iop->wait = 1;
        koibl__yield();
    } while (iop->out[o].h.bound < n);
}
#else
// A full queue: the stage waits until n more items fit on o, holding nothing.
static KOIBL__COLD void room_wait(koibl_io *iop, int o, int n) {
    // who makes room must know how much is enough (wake_p), before this
    // tile looks at the credits again (runnable)
    if (n > 1 && !KOIBL_OUT_KIND(iop->kinds, o)) koibl_amoor((volatile int *)&iop->out[o].mpmc.q->wk_b, (int)((uint32_t)n << 24));
    iop->wait = KOIBL__WAIT_ROOM(o, n);
    koibl__yield();
}
// Less than b credits were there (c): takes those if they are enough for n,
// else gives all back and waits. 1: it has room.
static KOIBL__COLD int room_less(koibl_io *iop, int o, int n, int b, int c) {
    koibl_mpmc *q = iop->out[o].mpmc.q;
    const int got = c >= n ? c : 0, oc = koibl_amoadd(&q->credits, b - got);
    wake_credits(q, oc, b - got, KOIBL__OUT_MAX(cur, o));
    iop->out[o].h.bound = got;
    if (!got) { room_wait(iop, o, n); return 0; }
    iop->held |= 1 << o;
    return 1;
}
// An output of another kind: the same, but its room is a frame's.
static KOIBL__COLD void emit_wait_k(koibl_io *iop, int o, int n) {
    while (!spsc_reserve(o, n)) room_wait(iop, o, n);
    iop->held |= 1 << o;
}
// Every step's first emit comes here, so between koibl_yield and the next
// function there are I-cache sets for it that nothing else hot is on.
void KOIBL__HOT(09b1) koibl__emit_wait(koibl_io *iop, int o, int n) {
    const int k = KOIBL_OUT_KIND(iop->kinds, o);
    int b = cur->bound[o];
    // past a step's room; closed; or a group bigger than the queue or its part of the buffer
    if (!iop->coro || !b || n > (k ? b : iop->out[o].mpmc.cap) || n > (cur->share & 255)) bsg_fail();
    if (iop->held >> o & 1) {
        koibl__commit(o);
        iop->emitted += iop->out[o].h.count;
        iop->out[o].h.count = 0;
        iop->held &= ~(1 << o);
    }
    gen_bump();                                  // o's buffer starts over: spans are stale
    if (k) { emit_wait_k(iop, o, n); return; }
    if (b < n) b = n;
    koibl_mpmc *q = iop->out[o].mpmc.q;
    for (;;) {
        const int c = koibl_amoadd(&q->credits, -b);
        if (c < b) {
            if (room_less(iop, o, n, b, c)) return;
            continue;
        }
        iop->out[o].h.bound = b;
        iop->held |= 1 << o;
#ifdef KOIBL_STATS
        if (q->cap - (c - b) > q->hwm) q->hwm = q->cap - (c - b);
#endif
        return;
    }
}
#endif

// koibl_close (milestone7.md 4.5): commit what o holds, give back the rest of
// its room, then close it; bound 0 from now on, so a step function gets no
// room there and an emit fails (koibl__emit_wait).
KOIBL__COLD void koibl_close(koibl_io *iop, int o) {
#ifdef KOIBL_HWCTX
    if (iop->ctx) { ctx_close(iop, o); return; }
#endif
    local_stage *l = cur;
    if (l->closed >> o & 1) return;
    if (iop->held >> o & 1) {
        koibl__commit(o);
        iop->emitted += iop->out[o].h.count;
        iop->held &= ~(1 << o);
    }
    iop->out[o].h.count = 0;
    iop->out[o].h.bound = 0;
#ifdef KOIBL_SPMC
    if (KOIBL_OUT_KIND(iop->kinds, o) == KOIBL_KIND_SPMC) iop->out[o].spmc.end = iop->out[o].spmc.lim = 0;
#endif
    gen_bump();
    koibl_fence();                               // the commit lands before the close
    if (KOIBL__SPSC(KOIBL_OUT_KIND(iop->kinds, o))) spsc_close(l->out[o], KOIBL_OUT_KIND(iop->kinds, o));
#ifdef KOIBL_HWCTX
    else if (wk_parked >> o & 1) round_shut(l->out[o], l->s->img.word[o]);
#endif
    else {
        koibl_amoadd(&iop->out[o].mpmc.q->open, -1);
        wake_closed(iop->out[o].mpmc.q);
    }
    l->closed |= 1 << o;
    l->bound[o] = 0;
    // in the pending word, above the wait (set_pending keeps it there)
    l->s->pending = (int)((uint32_t)l->closed << 16 | ((uint32_t)l->s->pending & 0xffffu));
}

#ifndef KOIBL_HWCTX
int KOIBL__HOT(11) koibl_pop_n(koibl_io *iop, int i, int *out, int n) {
    int got = 0;
    while (got < n) {
        int k = koibl_pop(iop, i, out + got, n - got);
        if (!k) break;
        got += k;
    }
    return got;
}
#endif

#ifdef KOIBL_HWCTX
KOIBL__WK_API int KOIBL__HOT(12) koibl__wk_pop_any(koibl_io *iop, int *in, int *out, int max) {
#else
int KOIBL__HOT(12) koibl_pop_any(koibl_io *iop, int *in, int *out, int max) {
#endif
    for (;;) {
        int open = 0, left = 0;
        for (int i = 0; i < iop->n_in; i++) {
            koibl_mpmc *q = iop->in[i].mpmc.q;
            const int k = KOIBL_IN_KIND(iop->kinds, i);
            const int o = in_open(iop, i);      // open before ready
            int n = koibl_try_pop(iop, i, out, max);
            if (n) { *in = i; return n; }
            if (o) open = 1;
            else if (!k && q->head != q->tail) left = 1;   // closed, a refund in flight (closed_pop)
        }
        if (open) {
            iop->wait = 0;
            koibl__yield();
        } else if (!left) {
            return 0;
        }
    }
}
#endif /* KOIBL_IMPL_WORKER */

#if defined(KOIBL_IMPL_BRIDGE)
/* ================================================================
 * Tiles: bridges between cells and host queues (milestone4.md 4.3, milestone7.md 4.2)
 * ================================================================ */
// spsc rings (milestone11.md 4.2; the worker's spsc ports carry them). Two uses:
//   - Bridges between cells (docs/planning/milestone4.md 4.3; cuda-lite).
//   - Host queues (docs/planning/milestone7.md 4.2): the host is the producer
//     of a queue it feeds and the consumer of one it reads. The ring is in
//     DRAM, the tiles' side is a send or recv step (KOIBL_KIND_SEND, _RECV),
//     and the host's own code (koibl__ring) keeps the same format.
//
// A tile's memory takes remote loads and stores but no remote atomics: an
// amoswap is a lock, and amoadd is an error (bsg_manycore_endpoint_standard.sv:
// 232-273). koibl_mpmc needs amoadd, so it can't live in another tile's DMEM,
// and a tile's DRAM addresses only reach its own cell. So the host splits
// each queue whose producers and consumer are in different cells:
//
//   producers -> q_p (DRAM, cell p) -> send ==ring==> recv -> q (DRAM, cell C) -> consumer
//
// The ring is in the DMEM of a tile in cell C, named by global address. Its
// producer writes it with remote stores, its consumer reads it (also by
// global address: its worker may be any tile of cell C). One producer and
// one consumer instance per ring, and a worker claims a stage before
// stepping it, so it needs no atomics. A producer alone in its cell writes
// the ring itself, without q_p and send; a consumer alone on q, fed by this
// ring only, reads it without recv if the ring holds q's capacity
// (milestone11.md P3).
//
// A frame is a length word, then the items, modulo the ring's size. Send
// writes as many items as are ready and fit in the ring, in one frame, and
// recv moves as many as its buffer holds. What belongs together (koibl_emit_n)
// stays together:
//   - Vanilla: nobody knows the groups, so a commit stays whole. Send waits for
//     room for everything in q_p, recv for room for the next frame.
//   - -DKOIBL_HWCTX: if q has other producers too, the marks go along: in the
//     slots of q_p (koibl_mpmc.marks), then behind a frame's items, a bit
//     each (bit 16 of the length word: there are some). So only groups
//     stay whole. If this ring alone feeds q, nobody can come between, and
//     there are no marks.
// A group must fit in the ring. A send to the host may split it: the host
// sees items.
//
// Positions run modulo 2 * size, so they never wrap wrongly (the count of
// words used is t - h modulo 2 * size, and full and empty differ). The tail
// word holds the closed flag too, in its top bit, so the one word a
// consumer polls shows new frames and the close.
//
// The producer's emits go straight into the ring when the frame can't reach
// its end, else to its DMEM buffer, copied into the ring at commit.

#define KOIBL__BRIDGE __attribute__((noinline, section(".text.koibl_cold")))   // off the hot code's I-cache lines

// Send (an mpmc queue to an spsc ring), recv (the ring to an mpmc queue) or
// a drain (ring to ring), for bridges and host queues (milestone11.md 4.2,
// P4): an ordinary step over the kinds. It pops straight into the output's
// buf (send: the ring itself), as much as there is and has room, without
// splitting a group.
#ifdef KOIBL_HWCTX
int koibl__copy_send(koibl_mpmc *q, int *out, int room);           // with the worker
int koibl__copy_recv(koibl_spsc *c, int *out, int room, int all);
#endif
KOIBL__BRIDGE koibl_status koibl__copy(void *s, koibl_io *io) {
    (void)s;
    koibl_out_head *h = &io->out[0].h;
    int n, room = h->bound - h->count;
    if (KOIBL_IN_KIND(io->kinds, 0) == KOIBL_KIND_MPMC) {
        koibl_mpmc *q = io->in[0].mpmc.q;
#ifdef KOIBL_HWCTX
        if (q->marks) n = koibl__copy_send(q, h->buf, room);
        else
#endif
        {
            // Up to the tail as it is now: the end of a commit. ready alone may
            // end inside one: it counts the commits that are complete, and of two
            // at the same time the later one may be complete first. The rest is
            // on its way (its producer is between the tail and ready).
            const int whole = q->tail - q->head;
#ifndef KOIBL_HWCTX
            if (whole > room && !(io->out[0].spsc.c->ring >> 31)) room = 0;   // a bridge's: where its commits end, nobody knows. The next step has room for them all
#endif
            if (whole < room) room = whole;
            n = room > 0 ? koibl_try_pop(io, 0, h->buf + h->count, room) : 0;
            if (n) while (n < room) n += koibl_try_pop(io, 0, h->buf + h->count + n, room - n);
        }
    }
#ifdef KOIBL_HWCTX
    else {
        koibl_spsc *c = io->in[0].spsc.c;
        // q's only producer: what doesn't fit stays on the ring. Else it waits
        // beside q for its turn, as any producer's (koibl__commit)
        if (!KOIBL_OUT_KIND(io->kinds, 0) && io->out[0].mpmc.q->n_prod == 1) {
            const int free = io->out[0].mpmc.q->credits;
            if (free < room) room = free > 0 ? free : 0;
        }
        n = koibl__copy_recv(c, h->buf, room, !c->marks && !KOIBL_OUT_KIND(io->kinds, 0) && io->out[0].mpmc.q->n_prod > 1);
    }
#else
    else {
        // A bridge's frame stays whole. It may have come, or others may have
        // taken room, since the step's room was chosen (copy_need): then later.
        const koibl_spsc *c = io->in[0].spsc.c;
        int fits = 1;
        if (!(c->ring >> 31) || KOIBL_OUT_KIND(io->kinds, 0) == KOIBL_KIND_DRAIN)   // not a host queue's recv
            fits = KOIBL_TAIL_POS(*ring_word(c->ring, R_TAIL)) != c->pos && *ring_word(c->ring, ring_slot(c->pos, c->size)) - (int)c->aux <= room;
        n = fits ? koibl_try_pop(io, 0, h->buf + h->count, room) : 0;
    }
#endif
    h->count += n;
    // A host queue's recv (its ring in DRAM) that has emptied the ring waits
    // on the tail word, which the scan tests inline (has_work), not with
    // has_work_k (milestone11.md 4.13). Closed: no wait; the next scan sees the close.
    if (KOIBL_IN_KIND(io->kinds, 0) == KOIBL_KIND_SPSC) {
        const koibl_spsc *c = io->in[0].spsc.c;
        if (c->ring >> 31) {                    // DRAM
            const uint32_t w = (uint32_t)*ring_word(c->ring, R_TAIL);
            if (w == c->pos && !c->aux) {
                io->pending = KOIBL__WAIT_WORD;
                io->watch = (const volatile int32_t *)ring_word(c->ring, R_TAIL);
                io->seen = (int32_t)w;
            }
        }
    }
    if (n) return KOIBL_CONTINUE;
    return io->final ? KOIBL_DONE : KOIBL_BLOCKED;
}

#endif /* KOIBL_IMPL_BRIDGE */
#ifdef KOIBL_RT_OS
#pragma GCC pop_options
#endif

#ifdef KOIBL_IMPL_MAIN
/* ================================================================
 * Tiles: main and setup (milestone2.md 4.3)
 * ================================================================ */
// koibl_device_main: the tiles' side of koibl_run (docs/planning/milestone2.md, 4.3).
// With KOIBL_CUDA, koibl_kernel instead: the same run as a cuda-lite kernel
// (bsg_replicant, docs/planning/milestone4.md 4.1).
//
// Every tile sleeps on koibl_mbox[KOIBL_MB_GO]. BlackParrot writes the
// descriptor address and then a new sequence number. Tile 0 turns the
// descriptor into the worker's stage table (stage number -> koibl__kinds[])
// and sets up the queues; after a barrier, tiles below `workers` run
// koibl_worker; after a second barrier tile 0 reports the sequence number.
#include "bsg_set_tile_x_y.h"

_Static_assert(sizeof(koibl_rt_stage) == KOIBL_RT_STAGE_BYTES, "koibl.h descriptor: KOIBL_RT_STAGE_BYTES");
_Static_assert(sizeof(koibl_spsc) == KOIBL_SPSC_BYTES, "koibl.h descriptor: KOIBL_SPSC_BYTES");
_Static_assert(sizeof(koibl_spill) == KOIBL_SPILL_BYTES, "koibl.h descriptor: KOIBL_SPILL_BYTES");
_Static_assert(sizeof(koibl_mpmc) == KOIBL_MPMC_HEADER_BYTES, "koibl.h descriptor: KOIBL_MPMC_HEADER_BYTES");
_Static_assert(__builtin_offsetof(koibl_mpmc, hwm) == KOIBL_MPMC_HWM_OFFSET, "koibl.h descriptor: KOIBL_MPMC_HWM_OFFSET");
_Static_assert(KOIBL_LOCAL_IO >= KOIBL_STAGE_IO, "the worker holds fewer ports than a stage may have");

_Static_assert(KOIBL_BUF_WORDS == KOIBL_OUT_BUF_WORDS, "koibl.h descriptor: KOIBL_OUT_BUF_WORDS");

#ifndef KOIBL_CUDA
volatile int koibl_mbox[KOIBL_MB_WORDS] __attribute__((section(".dmem.koibl_mbox")));
static volatile int bar __attribute__((section(".dram")));
#endif

koibl_status koibl__copy(void *s, koibl_io *io);               // bridges and host queues

// koiblcc's table of each stage kind's coroutine stack, bytes (koibl-stack.py:
// the stage's depth plus a margin), linked into the tile program; absent
// (weak) when koiblcc didn't build it, and a blocking stage then gets
// KOIBL_CORO_STACK.
extern const uint32_t koibl__kind_stack[] __attribute__((weak));

// A range of stages (lo | hi << 16; 0xffff: none) with stage i added.
static uint32_t range_add(uint32_t r, uint32_t i) {
    uint32_t lo = r & 0xffffu, hi = r >> 16;
    if (lo == 0xffffu) lo = hi = i;
    else { if (i < lo) lo = i; if (i > hi) hi = i; }
    return lo | hi << 16;
}

#ifdef KOIBL_HWCTX
// The context at home gets a bit in m.
static void ctx_bell(volatile uint32_t *m, uint32_t home) { m[(home & 255u) >> 5] |= 1u << (home & 31u); }
extern char __dmem_end[];                // koibl-tile.ld: where the tiles' data ends
volatile uint16_t koibl_ctx_met[16] __attribute__((used));   // by cell: the last run it was ready for (koibl_ctx_sync)
// Tile 0: every cell this one has lanes to or from has opened its lanes too.
static __attribute__((noinline, section(".text.koibl_cold"))) void ctx_meet(const koibl_ctx_sync *y) {
    const uint32_t n = y->n, seq = y->seq, wait = y->wait;
    for (uint32_t c = 0; c < n; c++)
        if (y->flag[c]) *(volatile uint16_t *)(uintptr_t)y->flag[c] = (uint16_t)seq;
    for (uint32_t c = 0; c < n; c++)
        if (wait >> c & 1u) while (koibl_ctx_met[c] != (uint16_t)seq) { }
}
#endif

// Tile 0: build the worker's stage table, initialize the queues, and give
// each blocking stage its stack from the stack heap (milestone8.md 4.3): DMEM
// mode when its need fits the coroutine area (KOIBL_CORO_DMEM), else DRAM
// mode; `bytes` is its save area or its stack.
#ifdef KOIBL_HWCTX
__attribute__((noinline))                // its frame must be gone when the contexts' memory is in use
#endif
static int setup(koibl_desc *d, koibl_step_fn const *kinds, int n_kinds) {
    if (d->magic != KOIBL_DESC_MAGIC) return KOIBL_ERR_MAGIC;
    koibl_rt_stage *rs = (koibl_rt_stage *)d->rt_stages;
    uint32_t heap = d->stack_heap, used = 0;
    const koibl_desc_queue *dq = (const koibl_desc_queue *)(uintptr_t)d->q;
    koibl_desc_stage *dsv = (koibl_desc_stage *)(uintptr_t)d->s;
    for (uint32_t q = 0; q < d->n_queues; q++)
        if (dq[q].init & 1u) koibl_queue_init((koibl_mpmc *)dq[q].eva, dq[q].cap, dq[q].producers);
    for (uint32_t i = 0; i < d->n_stages; i++) {
        koibl_desc_stage *ds = &dsv[i];
        koibl_step_fn step;
        if (ds->kind == KOIBL_KIND_SEND || ds->kind == KOIBL_KIND_RECV || ds->kind == KOIBL_KIND_COPY) step = koibl__copy;
        else
        if (ds->kind >= (uint32_t)n_kinds) return KOIBL_ERR_KIND;
        else step = kinds[ds->kind];
        if (ds->n_in > KOIBL_LOCAL_IO || ds->n_out > KOIBL_LOCAL_IO) return KOIBL_ERR_KIND;
        koibl_rt_stage st = { .img.step = step, .img.state = (void *)ds->state,
                             .img.n_in = ds->n_in, .img.n_out = ds->n_out, .batch = ds->batch, .tiles = (int)ds->tiles };
        if (ds->tiles) {                   // a worker tile in its rectangle (tile t: t % width, t / width)
            const uint32_t x = ds->tiles & 255u, y = ds->tiles >> 8 & 255u, w = ds->tiles >> 16 & 255u, h = ds->tiles >> 24;
            uint32_t t = 0;
            for (; t < d->workers; t++) {
                const uint32_t tx = t % (uint32_t)bsg_tiles_X, ty = t / (uint32_t)bsg_tiles_X;
                if (tx >= x && tx < x + w && ty >= y && ty < y + h) break;
            }
            if (t == d->workers) return KOIBL_ERR_TILES;
        }
        if (ds->coro) {                    // a blocking stage: its step resumes it
            koibl_coro *c = (koibl_coro *)ds->coro;
            uint32_t need = koibl__kind_stack && ds->kind < (uint32_t)n_kinds ? koibl__kind_stack[ds->kind] : 0;
            if (!need) need = KOIBL_CORO_STACK;
            need = (need + 15u) & ~15u;
            c->mode = need <= KOIBL_CORO_DMEM ? KOIBL_CORO_DMEM_MODE : KOIBL_CORO_DRAM_MODE;
            used = (used + 127u) & ~127u;  // each stack starts on a 128-byte line
            c->stack = heap + used;
            c->bytes = need;
            used += need;
            c->fn = (uint32_t)(uintptr_t)step;
            st.img.step = koibl__coro_step;
            st.img.state = c;
        }
        for (uint32_t k = 0; k < ds->n_in; k++) {
            st.img.in[k] = (koibl_mpmc *)dq[ds->in[k]].eva;
#ifdef KOIBL_SPMC
            const uint32_t ik = KOIBL_DESC_KIND(dq[ds->in[k]].init);
            st.img.kinds |= (int)((ik == KOIBL_DESC_SPMC ? 0u : ik) << (4u * k));   // an spmc's consumers read an mpmc
#else
            st.img.kinds |= (int)(KOIBL_DESC_KIND(dq[ds->in[k]].init) << (4u * k));
#endif
        }
        for (uint32_t k = 0; k < ds->n_out; k++) {
            st.img.out[k] = (koibl_mpmc *)dq[ds->out[k]].eva;
            st.img.bound[k] = ds->bound[k];
            st.img.kinds |= (int)(KOIBL_DESC_KIND(dq[ds->out[k]].init) << (KOIBL_KINDS_OUT + 4u * k));
        }
        // A host queue's ring is the stage's own spsc port (milestone11.md
        // P4): its State is the koibl_spsc, and the ring is in DRAM. Sends to
        // the host take frames of up to the step buffer's size; the host
        // sees items, not commits.
        if (ds->kind == KOIBL_KIND_RECV) {
            st.img.n_in = 1;
            st.img.in[0] = (koibl_mpmc *)ds->state;
            st.img.kinds |= KOIBL_KIND_SPSC;
        } else if (ds->kind == KOIBL_KIND_SEND) {
            const koibl_spsc *c = (const koibl_spsc *)ds->state;
            st.img.n_out = 1;
            st.img.out[0] = (koibl_mpmc *)ds->state;
            st.img.bound[0] = c->size - 1u < (uint32_t)KOIBL_BUF_WORDS ? (int)c->size - 1 : KOIBL_BUF_WORDS;
            st.img.kinds |= KOIBL_KIND_SPSC << KOIBL_KINDS_OUT;
        }
        st.img.share = KOIBL__SHARE(st.img.n_out) | (st.img.step != koibl__coro_step) << 8;
#ifndef KOIBL_HWCTX
        if (ds->coro) st.img.share |= KOIBL__ASKS;
#endif
#ifdef KOIBL_HWCTX
        if (step == koibl__copy) st.img.share &= 255;             // any room will do
#else
        if (ds->kind == KOIBL_KIND_COPY) { st.img.share &= 255; st.img.copy = 1; }   // copy_need
#endif
        for (int k = 0; k < st.img.n_out; k++) {
            if (st.img.bound[k] > (st.img.share & 255)) return KOIBL_ERR_KIND;
            st.img.cap[k] = KOIBL__SPSC(KOIBL_OUT_KIND((uint32_t)st.img.kinds, k)) ? 0 : (int)dq[ds->out[k]].cap;
        }
        st.img.coro = st.img.step == koibl__coro_step;
        rs[i] = st;
    }
    if (used > d->stack_heap_bytes) { d->stack_need = used; koibl_fence(); return KOIBL_ERR_STACKS; }
    // The ready masks (milestone14.md P3, P5): bit i & 31 of word i >> 5 is
    // stage i. Each mpmc queue of the cell (init bit 0: the table lists other
    // cells' queues too) gets its consumers' and producers' ranges and its
    // producers' commit sizes, for the wake-ups; every bit starts set.
    for (uint32_t q = 0; q < d->n_queues; q++) {
        const uint32_t k = KOIBL_DESC_KIND(dq[q].init);
        if ((dq[q].init & 1u) && (k == 0 || k == KOIBL_DESC_SPMC)) {
            koibl_mpmc *m = (koibl_mpmc *)dq[q].eva;
            m->wk_c = m->wk_p = 0xffffu; m->wk_b = 0xffu | 1u << 16;   // none; min 255, max 0, batch 1
#ifdef KOIBL_HWCTX
            m->bell_c[0] = m->bell_c[1] = 0;
            m->need = m->gate = m->popping = m->turns = m->n_prod = 0;
            m->park = (int *)(uintptr_t)&round_of(m)[KOIBL__ROUND_WORDS(dq[q].producers)];
            m->next = 0;                                  // here: how much of it has an owner
            m->marks = (int)(dq[q].init >> 2 & 1u);
            m->turn = -1;
            for (uint32_t w = 0; w < (dq[q].producers + 31u) / 32u; w++) round_of(m)[w] = 0;
#endif
        }
    }
#ifdef KOIBL_HWCTX
    for (uint32_t i = 0; i < d->n_stages; i++) rs[i].home = ((const koibl_ctx_home *)(uintptr_t)d->ctx_homes)[i].home;
#endif
    for (uint32_t i = 0; i < d->n_stages; i++) {
        const koibl_desc_stage *ds = &dsv[i];
        if (ds->kind == KOIBL_KIND_SEND || ds->kind == KOIBL_KIND_RECV) continue;   // their ring is their State
        for (uint32_t k = 0; k < ds->n_in; k++) {
            const koibl_desc_queue *e = &dq[ds->in[k]];
            const uint32_t qk = KOIBL_DESC_KIND(e->init);
            if ((e->init & 1u) && (qk == 0 || qk == KOIBL_DESC_SPMC)) {
                koibl_mpmc *m = (koibl_mpmc *)e->eva;
#ifdef KOIBL_HWCTX
                if (rs[i].home) ctx_bell(m->bell_c, rs[i].home);
                else
#endif
                m->wk_c = range_add(m->wk_c, i);
                if (ds->batch > (m->wk_b >> 16 & 255u)) m->wk_b = (m->wk_b & 0xffffu) | (ds->batch & 255u) << 16;
            }
        }
        for (uint32_t k = 0; k < ds->n_out; k++) {
            const koibl_desc_queue *e = &dq[ds->out[k]];
            const uint32_t qk = KOIBL_DESC_KIND(e->init);
            if (!(e->init & 1u) || (qk != 0 && qk != KOIBL_DESC_SPMC)) continue;
            koibl_mpmc *m = (koibl_mpmc *)e->eva;
            uint32_t lo = m->wk_b & 255u, hi = m->wk_b >> 8 & 255u;
#ifdef KOIBL_HWCTX
            lo = hi = 1u;
            if (!rs[i].home)
#else
            // a blocking stage: one item, up to a group of its whole part of the
            // buffer; a step function its bound (a bridge's: any)
            const uint32_t share = (uint32_t)rs[i].img.share & 255u, b = ds->kind == KOIBL_KIND_COPY ? 1u : ds->bound[k];
            const uint32_t least = ds->coro ? 1u : b, most = !ds->coro ? b : share < e->cap ? share : e->cap, now = ds->coro ? 1u : b;
            if (least < lo) lo = least;
            if (most > hi) hi = most;
#endif
            m->wk_p = range_add(m->wk_p, i);
#ifdef KOIBL_HWCTX
            m->wk_b = lo | hi << 8 | (m->wk_b & 0xff0000u);
#else
            m->wk_b = lo | hi << 8 | (m->wk_b & 0xffff0000u) | now << 24;   // or-ed: at least the largest
#endif
        }
    }
#ifdef KOIBL_HWCTX
    for (uint32_t q = 0; q < d->n_queues; q++)
        if ((dq[q].init & 1u) && !KOIBL_DESC_KIND(dq[q].init)) {      // a bell for the first item
            koibl_mpmc *m = (koibl_mpmc *)dq[q].eva;
            if (m->bell_c[0] | m->bell_c[1]) m->wk_b = (m->wk_b & 0xffffu) | 1u << 16;
            m->bell_c[0] = m->bell_c[1] = 0;      // nobody waits yet
        }
#endif
#ifdef KOIBL_HWCTX
    // Every producer's place in its queues' rounds, and whether a queue has several.
    for (uint32_t i = 0; i < d->n_stages; i++) {
        const koibl_desc_stage *ds = &dsv[i];
        for (uint32_t k = 0; ds->kind != KOIBL_KIND_SEND && k < ds->n_out; k++) {
            const koibl_desc_queue *e = &dq[ds->out[k]];
            if (!(e->init & 1u) || KOIBL_DESC_KIND(e->init)) continue;
            koibl_mpmc *m = (koibl_mpmc *)e->eva;
            const uint32_t j = (uint32_t)m->n_prod++;
            if (j >= e->producers || ds->bound[k] > KOIBL_OUT_BUF_WORDS || i > 0xfffu) return KOIBL_ERR_KIND;
            volatile uint32_t *const who = round_of(m) + (e->producers + 31u) / 32u;
            who[2u * j] = rs[i].home ? KOIBL__HOME_WAY | (rs[i].home & 255u) << 16 : i << 16;
            const uint32_t full = KOIBL__SHARE(ds->n_out), steps = koibl__wait_frames(e->init >> 12, full), size = full + KOIBL__FRAME_HEAD;
            if ((uint32_t)m->next + steps * size > 0xfffffu) return KOIBL_ERR_KIND;
            who[2u * j + 1u] = KOIBL__AREA(m->next, size, steps);
            m->next += (int)(steps * size);
            rs[i].img.word[k] = who + 2u * j;
            if (j) m->wk_b |= 1u << 24;
        }
    }
    for (uint32_t q = 0; q < d->n_queues; q++)          // the round's words are laid out for so many
        if ((dq[q].init & 1u) && !KOIBL_DESC_KIND(dq[q].init)) ((koibl_mpmc *)dq[q].eva)->n_prod = (int)dq[q].producers;
#endif
    // Each stage's ports: their queues' largest producer bound and batch
    // (the wake-ups' thresholds), and the polled and batched masks.
    volatile int *c = (volatile int *)d->done_count;
    const uint32_t nw = KOIBL__CTL_W(d->n_stages);
    for (uint32_t w = 0; w < nw; w++) {
        const uint32_t n = d->n_stages - 32u * w;
        c[8 * w + 1] = (int)(n >= 32 ? 0xffffffffu : (1u << n) - 1u);
        c[8 * w + 2] = c[8 * w + 3] = c[8 * w + 4] = c[8 * w + 5] = 0;
    }
#ifdef KOIBL_HWSCHED
    c[KOIBL__SUMW] = (int)((1u << nw) - 1u);   // every home may hold work
#endif
    for (uint32_t i = 0; i < d->n_stages; i++) {
        koibl_rt_stage *s = &rs[i];
        const uint32_t kinds = (uint32_t)s->img.kinds;
        uint32_t in_max = 0, out_max = 0, out_b = 0;
        for (int k = 0; k < s->img.n_in; k++)
            if (!KOIBL_IN_KIND(kinds, k)) in_max |= (s->img.in[k]->wk_b >> 8 & 255u) << (8 * k);
#ifdef KOIBL_HWCTX
        s->img.in_round = 0;
        for (int k = 0; k < s->img.n_in; k++)
            if (!KOIBL_IN_KIND(kinds, k)) s->img.in_round |= (s->img.in[k]->wk_b >> 24) << k;
#endif
        for (int k = 0; k < s->img.n_out; k++)
            if (!KOIBL_OUT_KIND(kinds, k)) {
                const uint32_t b = s->img.out[k]->wk_b;
                out_max |= (b >> 8 & 255u) << (8 * k);
                out_b |= (b >> 16 & 255u) << (8 * k);
            }
        s->img.in_max = in_max; s->img.out_max = out_max; s->img.out_b = out_b;
        if (kinds) c[8 * (i >> 5) + 3] |= (int)(1u << (i & 31));
        if (s->batch > 1) c[8 * (i >> 5) + 4] |= (int)(1u << (i & 31));
    }
#ifdef KOIBL_READY_STATS
    for (uint32_t k = 0; k < 8; k++) c[8 * nw + k] = 0;
#endif
    *(volatile int *)d->done_count = 0;
    d->steps = 0;
    koibl_fence();
    return 0;
}

#ifdef KOIBL_CUDA
#include "bsg_cuda_lite_barrier.h"

// Bridge rings between cells (milestone4.md 4.3): the host
// lays them out here, in this tile's DMEM; tiles reach them by global address.
int koibl_bridge_arena[KOIBL_BRIDGE_WORDS] __attribute__((used, aligned(32)));

// One run on this cell's tile group. cuda-lite has set __bsg_x, __bsg_y
// and __bsg_id; every tile of the group calls this with the same argument.
// -DKOIBL_TILE_TRACE: each tile records how far its kernel got in its DMEM
// (koibl_tile_trace), for a host to read after a hang (the tiles' DMEM
// outlives a reset).
#ifdef KOIBL_TILE_TRACE
volatile int koibl_tile_trace __attribute__((used));
#define KOIBL_TRACE(n) (koibl_tile_trace = (n))
#else
#define KOIBL_TRACE(n) ((void)0)
#endif

int koibl_kernel(uint32_t desc_eva) {
    koibl_desc *d = (koibl_desc *)desc_eva;
    extern koibl_step_fn const koibl__kinds[];
    extern const int koibl__n_kinds;
    KOIBL_TRACE(1);
    bsg_barrier_tile_group_init();
    KOIBL_TRACE(2);
#ifdef KOIBL_HWCTX
    volatile uint32_t *guard = 0;        // the word below context 0's stack, if this tile has contexts
#endif
    if (__bsg_id == 0) {
        d->error = setup(d, koibl__kinds, koibl__n_kinds);
        koibl_fence();
        KOIBL_TRACE(3);
    }
    bsg_barrier_tile_group_sync();
    KOIBL_TRACE(4);
#ifdef KOIBL_HWCTX
    // each worker tile opens its lanes; after the barrier others may add to them
    koibl_rt_graph g;
    const int run = !d->error && __bsg_id < (int)d->workers;
    if (run) {
        g = (koibl_rt_graph){ d->n_stages, (koibl_rt_stage *)d->rt_stages,
                              (volatile int *)d->done_count, d->bulk KOIBL__RT_ERROR(&d->error) };
        koibl__ctx_build(&g, (const koibl_ctx_home *)(uintptr_t)d->ctx_homes, d->ctx_steal, d->workers);
        for (int c = 1; c < 8; c++) if (koibl__ctx_io[c]) guard = (volatile uint32_t *)(uintptr_t)KOIBL__CTX_MEM_HI;
        if (guard) *guard = 0x5afeu;
    }
    bsg_barrier_tile_group_sync();
    if (d->ctx_sync) {
        if (__bsg_id == 0) ctx_meet((const koibl_ctx_sync *)(uintptr_t)d->ctx_sync);
        bsg_barrier_tile_group_sync();
    }
    if (run) {
#else
    if (!d->error && __bsg_id < (int)d->workers) {
        koibl_rt_graph g = { d->n_stages, (koibl_rt_stage *)d->rt_stages,
                            (volatile int *)d->done_count, d->bulk KOIBL__RT_ERROR(&d->error) };
#endif
        int steps = koibl_worker(&g);
        KOIBL_TRACE(5);
        koibl_amoadd((volatile int *)&d->steps, steps);
    }
#ifdef KOIBL_HWCTX
    if (guard && *guard != 0x5afeu) d->error = KOIBL_ERR_CTX_STACK;
#endif
    koibl_fence();
    KOIBL_TRACE(6);
    bsg_barrier_tile_group_sync();
    KOIBL_TRACE(7);
    return 0;
}
#else
int koibl_device_main(koibl_step_fn const *kinds, int n_kinds) {
    bsg_set_tile_x_y();
    int id = __bsg_y * bsg_tiles_X + __bsg_x, ntiles = bsg_tiles_X * bsg_tiles_Y;
    int round = 0, seq = 0;
    for (int i = 0; i < KOIBL_MB_WORDS; i++) koibl_mbox[i] = 0;
    koibl_fence();
    // The ARM starts BlackParrot after one finish packet (ps.cpp,
    // NUM_MC_FINISH); send it without bsg_finish()'s halt.
    if (id == 0) bsg_remote_ptr_io_store(IO_X_INDEX, 0xEAD0, 0);
    for (;;) {
        seq = koibl_wait_change(&koibl_mbox[KOIBL_MB_GO], seq);
        if (seq < 0) break;
        koibl_desc *d = (koibl_desc *)koibl_mbox[KOIBL_MB_DESC];
        if (id == 0) koibl_mbox[KOIBL_MB_ERROR] = setup(d, kinds, n_kinds);
        koibl_barrier(&bar, ntiles, &round);
        // a bad descriptor: every tile sees the error and skips the run
        int err = *koibl_tile_ptr(0, 0, &koibl_mbox[KOIBL_MB_ERROR]);
        if (!err && id < (int)d->workers) {
            koibl_rt_graph g = { d->n_stages, (koibl_rt_stage *)d->rt_stages,
                                (volatile int *)d->done_count, d->bulk KOIBL__RT_ERROR(&d->error) };
            int steps = koibl_worker(&g);
            koibl_amoadd((volatile int *)&d->steps, steps);
        }
        koibl_barrier(&bar, ntiles, &round);
        if (id == 0) {
            koibl_fence();
            koibl_mbox[KOIBL_MB_DONE] = seq;
        }
    }
    bsg_wait_while(1);
    return 0;
}
#endif
#endif /* KOIBL_IMPL_MAIN */

#else /* a host */

/* ================================================================
 * Host: graph objects, shared by every host platform
 * ================================================================ */
// Host-side graph objects, shared by graph building, koibl_run_host and each
// platform's runtime: BlackParrot (runs on the tiles), x86 (koibl_run_host
// and the multithreaded CPU runtime) and cuda-lite.

struct koibl_hq;    // koibl_run_host's queue in BlackParrot's memory
struct koibl__co;   // a host coroutine (a blocking stage run on the host)

// What a host step's koibl_io points at. koibl_run_host leaves buf and pop
// NULL: emits go straight into its rings. The CPU runtime sets
// them: emits go to a reserved buffer, pops to a koibl_mpmc. avail(i): 0
// input i is open, 1 closed with items left, 2 closed and empty.
// refill(o, n): a blocking stage is out of room on output o: commit, and
// take room again, for n items at least, if there is as much (1) or not (0,
// held loses o).
struct koibl_hio {
    struct koibl_stage *s;
    int count[KOIBL_STAGE_IO];               // emitted this step, per output
    int room[KOIBL_STAGE_IO];                // of so many at most
    int *buf[KOIBL_STAGE_IO];
    int held;                               // outputs whose room is reserved (a bit each)
    int (*pop)(struct koibl_hio *h, int i, int *out, int max);
    int (*avail)(struct koibl_hio *h, int i);
    int (*refill)(struct koibl_hio *h, int o, int n);
    void (*close)(struct koibl_hio *h, int o);   // koibl_close: commit o, then close it (NULL: koibl_run_host)
    void *rt;
};

struct koibl_queue {
    koibl_graph *g;
    int idx;
    int cap;
    int producers, consumers;
    uint32_t eva;
    struct koibl_hq *hq;          // koibl_run_host's queue
    uint32_t cpu_hwm;            // the CPU runtime's high-water mark
    uint32_t spsc_eva;           // a host queue its one stage uses directly: the tiles' koibl_spsc
                                 // on its ring (koibl__dev_setup); 0: an mpmc
    int wait_items;              // koibl_queue_wait_items
};

struct koibl_stage {
    koibl_graph *g;
    int idx;
    int kind;
    uint32_t state_bytes;
    uint32_t *init;              // initial State, copied at koibl_stage_new
    uint32_t state_eva;
    int n_in, n_out;
    koibl_queue *in[KOIBL_STAGE_IO], *out[KOIBL_STAGE_IO];
    int bound[KOIBL_STAGE_IO];   // the room taken at once on each output, if there is as much (koibl__bounds)
    int batch;
    int cell;                    // koibl_place: the cell whose workers run it
    uint32_t *host_state;        // koibl_run_host's State
    int coro;                    // a blocking stage (milestone6.md)
    struct koibl__co *co;         // its coroutine in a host run (NULL: not started)
    koibl_io co_io;               // its koibl_io in a host run: the same for its whole life
    struct koibl_hio co_hio;
    volatile int closed;         // in a host run: outputs closed with koibl_close (a bit each)
    koibl_status (*ifn)(void *, koibl_io *);   // a stage the run added (a host queue's send or recv)
    const char *iname;
    struct koibl_stage_proto *proto;   // the proto it is an instance of (NULL: koibl_stage_new)
    koibl_inst_info info;            // its indexes (koibl__prepare fills them for koibl_stage_new's)
    koibl_rect tiles;                // the tiles of its cell that may run it (w 0: all)
};

// A stage proto (milestone14.md): its instances are made when its cells and
// counts are fixed (its first binding, koibl_proto_count/_stage, or the run).
struct koibl_stage_proto {
    koibl_graph *g;
    int idx;
    int kind;
    uint32_t state_bytes;
    uint32_t *init;              // the initial State, copied per instance
    int batch;
    koibl_rect cells;            // in the graph's grid (w 0: the whole grid)
    koibl_rect tiles;            // in a cell (w 0: the whole cell)
    int *count;                  // per grid cell: instances (0: the default, tiles in a cell)
    int made;                    // its instances exist: cells and counts are fixed
    int *first;                  // per grid cell: its instance 0's index in g->stages (-1: none)
};

struct koibl_graph {
    int n_stages, n_queues;
    koibl_stage **stages;          // n_stages of them, each allocated on its own (pointers stay valid)
    koibl_queue **queues;
    int stage_cap, queue_cap;    // the arrays' lengths
    int error;                   // a build error was reported
    int ran_on_host;             // the last run was koibl_run_host or the CPU runtime
    int ran_cpu;                 // the last run was the CPU runtime (x86 koibl_run)
    int has_host;                // koibl_host_stage was called
    koibl_stage host;             // the host stage (outside stages[]: never scheduled)
    int n_user;                  // stages the program made; a run may add more after them
    struct koibl__sess *sess;     // the last koibl_start's run
    int grid_w, grid_h;          // cells wide and high (0: koibl_cells() by 1, fixed on first use)
    struct koibl_stage_proto **protos;
    int n_protos, proto_cap;
};

// Host coroutines (below) and blocking stages on a host.
struct koibl__co *koibl__co_new(void (*fn)(void *), void *arg);
int koibl__co_resume(struct koibl__co *c);     // 1: it suspended; 0: fn returned
void koibl__co_suspend(void);                 // from inside: back to its resumer
void koibl__co_free(struct koibl__co *c);
// One step of a blocking stage: the runner has set s->co_io and s->co_hio
// for this step. Returns as a step function would.
koibl_status koibl__coro_resume(koibl_stage *s);
void koibl__coro_reset(koibl_stage *s);        // drops a coroutine left from an earlier run
// The stack heap a run gives each cell's blocking stages (koibl_run_opts.stack_heap,
// rounded to 128 bytes, or KOIBL_STACK_HEAP_DEFAULT); tile 0's setup assigns
// the stacks in it (milestone8.md 4.3), and fails with KOIBL_ERR_STACKS, the
// bytes needed in koibl_desc.stack_need, when it is short.
uint32_t koibl__stack_heap_bytes(koibl_run_opts opts);
void koibl__report_stacks(uint32_t need, uint32_t have);

int koibl__order_stages(koibl_graph *g, int *order);   // downstream first; 0 on a cycle
int koibl__check(koibl_graph *g);
// A stage's name and its host step (a stage the run added has its own).
static inline const char *koibl__stage_name(const koibl_stage *s) { return s->iname ? s->iname : koibl__host_kinds[s->kind].name; }
static inline koibl_status (*koibl__stage_step(const koibl_stage *s))(void *, koibl_io *) {
    return s->ifn ? s->ifn : (koibl_status (*)(void *, koibl_io *))koibl__host_kinds[s->kind].fn;
}
void koibl__fail(koibl_graph *g, const char *msg);     // reports a build error

// The host stage's calls (Host: the host stage, below): the host
// definitions of the stage API hand the host's io to these.
struct koibl__sess;
int koibl__h_try_pop(struct koibl__sess *S, int i, int *out, int max);
int koibl__h_pop(struct koibl__sess *S, int i, int *out, int max);
int koibl__h_pop_any(struct koibl__sess *S, int *in, int *out, int max);
void koibl__h_emit(struct koibl__sess *S, int o, const int *v, int n);
int koibl__h_room(struct koibl__sess *S, int o);
void koibl__h_close(struct koibl__sess *S, int o);
koibl_io *koibl__start_host(koibl_graph *g, int bulk);   // koibl_start on koibl_run_host

// Supplied by each platform.
void koibl__puts(const char *s);
void koibl__abort(void) __attribute__((noreturn));

// Buffers (koibl_alloc): device address ranges, with a host copy for
// koibl_run_host. koibl_host_ptr finds a device address's host copy.
void *koibl__host_ptr(koibl_dptr d);
koibl_run_stats koibl__run_host(koibl_graph *g, int bulk);  // koibl_run_host, optionally in bulk mode
koibl_run_stats koibl__run_cpu(koibl_graph *g, koibl_run_opts opts);   // x86: the CPU runtime
extern int koibl__ran_on_host;                        // the last run was koibl_run_host

/* ================================================================
 * Host: building, checking and ordering a graph (milestone2.md, 4.2)
 * ================================================================ */
// koibl's graph objects on the host: building, checking and ordering a
// graph (docs/planning/milestone2.md, 4.2). Portable: every host platform
// uses it and supplies koibl__puts and koibl__abort.
#include <stdlib.h>
#include <string.h>

void koibl__fail(koibl_graph *g, const char *msg) {
    koibl__puts("koibl: error: "); koibl__puts(msg); koibl__puts("\n");
    if (g) g->error = 1;
}

// "koibl: error: WHO: MSG"
static void koibl__failw(koibl_graph *g, const char *who, const char *msg) {
    koibl__puts("koibl: error: "); koibl__puts(who); koibl__puts(": "); koibl__puts(msg); koibl__puts("\n");
    if (g) g->error = 1;
}

koibl_graph *koibl_graph_new(void) {
    koibl_graph *g = calloc(1, sizeof *g);
    return g;
}

// Grows a pointer array to hold at least n + 1 entries.
static void **koibl__grow(void **a, int *cap, int n) {
    if (n < *cap) return a;
    int c = *cap ? 2 * *cap : 16;
    while (c <= n) c *= 2;
    void **b = realloc(a, (size_t)c * sizeof *b);
    if (!b) { koibl__puts("koibl: out of host memory\n"); koibl__abort(); }
    for (int i = *cap; i < c; i++) b[i] = NULL;
    *cap = c;
    return b;
}

// The next stage (queue) of g, zeroed, at index n_stages (n_queues); the
// caller counts it. Each is allocated once and kept, so a pointer to it stays
// valid, and a slot freed by a run's teardown is used again.
koibl_stage *koibl__stage_slot(koibl_graph *g) {
    g->stages = (koibl_stage **)koibl__grow((void **)g->stages, &g->stage_cap, g->n_stages);
    if (!g->stages[g->n_stages]) g->stages[g->n_stages] = malloc(sizeof(koibl_stage));
    memset(g->stages[g->n_stages], 0, sizeof(koibl_stage));
    return g->stages[g->n_stages];
}

koibl_queue *koibl__queue_slot(koibl_graph *g) {
    g->queues = (koibl_queue **)koibl__grow((void **)g->queues, &g->queue_cap, g->n_queues);
    if (!g->queues[g->n_queues]) g->queues[g->n_queues] = malloc(sizeof(koibl_queue));
    memset(g->queues[g->n_queues], 0, sizeof(koibl_queue));
    return g->queues[g->n_queues];
}

// cap is rounded up to a power of two: the queues index slots with cap - 1
// as a mask (the queues, above).
koibl_queue *koibl_queue_new(koibl_graph *g, int cap) {
    if (cap < 1 || cap > (1 << 24)) { koibl__fail(g, "koibl_queue_new: capacity out of range"); return NULL; }
    int p2 = 1;
    while (p2 < cap) p2 <<= 1;
    cap = p2;
    koibl_queue *q = koibl__queue_slot(g);
    *q = (koibl_queue){ .g = g, .idx = g->n_queues++, .cap = cap };
    return q;
}

// fn's kind (its index in koibl__host_kinds), or -1.
static int kind_of(koibl_graph *g, koibl_any_fn fn, uint32_t bytes, const char *who) {
    int kind = -1;
    for (int k = 0; k < koibl__n_kinds; k++)
        if (koibl__host_kinds[k].fn == fn) kind = k;
    if (kind < 0) { koibl__failw(g, who, "not a __stage__ function"); return -1; }
    // 0xffffffff: the stage's State is void *, so its size is unknown
    if (koibl__host_kinds[kind].state_bytes != 0xffffffffu && bytes != koibl__host_kinds[kind].state_bytes) {
        koibl__puts("koibl: stage "); koibl__puts(koibl__host_kinds[kind].name);
        koibl__fail(g, ": State size differs from the stage function's");
    }
    return kind;
}

koibl_stage *koibl_stage_new_(koibl_graph *g, koibl_any_fn fn, const void *state, uint32_t bytes) {
    const int kind = kind_of(g, fn, bytes, "koibl_stage_new");
    if (kind < 0) return NULL;
    koibl_stage *s = koibl__stage_slot(g);
    *s = (koibl_stage){ .g = g, .idx = g->n_stages++, .kind = kind, .state_bytes = bytes,
                       .coro = (int)koibl__host_kinds[kind].coro };
    uint32_t words = (bytes + 3) / 4;
    s->init = calloc(words ? words : 1, 4);
    if (state && bytes) memcpy(s->init, state, bytes);
    return s;
}

uint32_t koibl__stack_heap_bytes(koibl_run_opts opts) {
    return opts.stack_heap ? (opts.stack_heap + 127u) & ~127u : KOIBL_STACK_HEAP_DEFAULT;
}

void koibl__report_stacks(uint32_t need, uint32_t have) {
    koibl__puts("koibl_run: the stack heap is too small for the blocking stages: ");
    koibl_print_u(need); koibl__puts(" bytes needed, "); koibl_print_u(have);
    koibl__puts(" given (koibl_run_opts.stack_heap)\n");
}

void koibl_consume(koibl_stage *s, koibl_queue *q) {
    if (s->n_in == KOIBL_STAGE_IO) { koibl__fail(s->g, "too many inputs"); return; }
    s->in[s->n_in++] = q;
    q->consumers++;
}

void koibl_produce(koibl_stage *s, koibl_queue *q) {
    if (s->n_out == KOIBL_STAGE_IO) { koibl__fail(s->g, "too many outputs"); return; }
    s->out[s->n_out++] = q;                       // its bound: koibl__bounds
    q->producers++;
}

void koibl_batch(koibl_stage *s, int n) { s->batch = n; }

void koibl_queue_wait_items(koibl_queue *q, int n) {
    if (n < 0 || n > (int)KOIBL__WAIT_ITEMS_MAX) { koibl__fail(q->g, "koibl_queue_wait_items: 0 to 511"); return; }
    q->wait_items = n;
}

// The host stage (milestone7.md 4.1): outside stages[], so no runtime
// schedules it and the cycle check never sees it.
koibl_stage *koibl_host_stage(koibl_graph *g) {
    if (!g->has_host) {
        g->host = (koibl_stage){ .g = g, .idx = -1, .kind = -1, .iname = "host" };
        g->has_host = 1;
    }
    return &g->host;
}

void koibl_place(koibl_stage *s, int cell) {
    if (cell < 0 || cell >= koibl_cells()) { koibl__fail(s->g, "koibl_place: no such cell"); return; }
    s->cell = cell;
}

// A host run's State for s: its instance info, then a copy of its initial
// State (koibl_state()[-1] is the info, as on the tiles).
void koibl__state_free(koibl_stage *s) {
    if (s->host_state) free((char *)s->host_state - KOIBL_INST_INFO_BYTES);
    s->host_state = NULL;
}

void koibl__state_new(koibl_stage *s) {
    koibl__state_free(s);
    uint32_t words = (s->state_bytes + 3) / 4;
    char *b = calloc(1, KOIBL_INST_INFO_BYTES + 4u * (words ? words : 1));
    memcpy(b, &s->info, sizeof s->info);
    if (s->state_bytes) memcpy(b + KOIBL_INST_INFO_BYTES, s->init, s->state_bytes);
    s->host_state = (uint32_t *)(b + KOIBL_INST_INFO_BYTES);
}

/* ------------------------------------------------------------ stage protos */

// Stage protos (milestone14.md P1). A proto's instances are ordinary stages
// in g->stages, made in one block per grid cell when its cells and counts
// are fixed, so every runtime runs them as it runs koibl_stage_new's.

static void grid_fix(koibl_graph *g) {
    if (!g->grid_w) { g->grid_w = koibl_cells() > 0 ? koibl_cells() : 1; g->grid_h = 1; }
}

koibl_graph *koibl_graph_new_grid(int cells_w, int cells_h) {
    if (cells_w < 1 || cells_h < 1) { koibl__fail(NULL, "koibl_graph_new_grid: the grid needs a cell"); return NULL; }
    koibl_graph *g = koibl_graph_new();
    g->grid_w = cells_w;
    g->grid_h = cells_h;
    return g;
}

static int rect_has(koibl_rect r, int x, int y) { return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h; }
static koibl_rect proto_cells_of(const koibl_stage_proto *p) {
    return p->cells.w ? p->cells : (koibl_rect){ 0, 0, p->g->grid_w, p->g->grid_h };
}
static int cell_in_grid(koibl_graph *g, koibl_cell c) { return c.x >= 0 && c.x < g->grid_w && c.y >= 0 && c.y < g->grid_h; }

koibl_stage_proto *koibl_stage_proto_new_(koibl_graph *g, koibl_any_fn fn, const void *state, uint32_t bytes) {
    const int kind = kind_of(g, fn, bytes, "koibl_stage_proto_new");
    if (kind < 0) return NULL;
    grid_fix(g);
    const int nc = g->grid_w * g->grid_h;
    koibl_stage_proto *p = calloc(1, sizeof *p);
    *p = (koibl_stage_proto){ .g = g, .idx = g->n_protos, .kind = kind, .state_bytes = bytes };
    uint32_t words = (bytes + 3) / 4;
    p->init = calloc(words ? words : 1, 4);
    if (state && bytes) memcpy(p->init, state, bytes);
    p->count = calloc((size_t)nc, sizeof *p->count);
    p->first = malloc((size_t)nc * sizeof *p->first);
    for (int c = 0; c < nc; c++) p->first[c] = -1;
    g->protos = (koibl_stage_proto **)koibl__grow((void **)g->protos, &g->proto_cap, g->n_protos);
    g->protos[g->n_protos++] = p;
    return p;
}

static int proto_fixed(koibl_stage_proto *p, const char *who) {
    if (!p) { koibl__failw(NULL, who, "no proto"); return 1; }
    if (!p->made) return 0;
    koibl__failw(p->g, who, "the proto's instances are made (it is bound): set its cells, tiles and counts first");
    return 1;
}

void koibl_proto_cells(koibl_stage_proto *p, koibl_rect r) {
    if (proto_fixed(p, "koibl_proto_cells")) return;
    koibl_graph *g = p->g;
    if (r.w < 1 || r.h < 1 || r.x < 0 || r.y < 0 || r.x + r.w > g->grid_w || r.y + r.h > g->grid_h) {
        koibl__fail(g, "koibl_proto_cells: the rectangle is empty or leaves the graph's grid");
        return;
    }
    p->cells = r;
}

void koibl_proto_tiles(koibl_stage_proto *p, koibl_rect r) {
    if (proto_fixed(p, "koibl_proto_tiles")) return;
    int tx, ty;
    koibl_cell_tiles(&tx, &ty);
    if (r.w < 1 || r.h < 1 || r.x < 0 || r.y < 0 || r.x + r.w > tx || r.y + r.h > ty) {
        koibl__fail(p->g, "koibl_proto_tiles: the rectangle is empty or leaves the cell (koibl_cell_tiles)");
        return;
    }
    p->tiles = r;
}

void koibl_proto_instances(koibl_stage_proto *p, koibl_cell c, int n) {
    if (proto_fixed(p, "koibl_proto_instances")) return;
    koibl_graph *g = p->g;
    if (!cell_in_grid(g, c) || !rect_has(proto_cells_of(p), c.x, c.y)) {
        koibl__fail(g, "koibl_proto_instances: the cell is outside the proto's cell rectangle");
        return;
    }
    if (n < 1) { koibl__fail(g, "koibl_proto_instances: a cell needs at least one instance"); return; }
    p->count[c.y * g->grid_w + c.x] = n;
}

void koibl_proto_batch(koibl_stage_proto *p, int n) {
    p->batch = n;
    for (int c = 0; c < p->g->grid_w * p->g->grid_h; c++)
        if (p->first[c] >= 0)
            for (int i = 0; i < p->g->stages[p->first[c]]->info.n_inst; i++) p->g->stages[p->first[c] + i]->batch = n;
}

// p's instances in grid cell ci (0 outside its cell rectangle).
static int proto_n(const koibl_stage_proto *p, int ci) {
    const koibl_graph *g = p->g;
    if (!rect_has(proto_cells_of(p), ci % g->grid_w, ci / g->grid_w)) return 0;
    if (p->count[ci]) return p->count[ci];
    int tx, ty;
    koibl_cell_tiles(&tx, &ty);
    return tx * ty;
}

// Makes p's instances, once: a block of stages per cell, row-major.
static void proto_make(koibl_stage_proto *p) {
    if (p->made) return;
    p->made = 1;
    koibl_graph *g = p->g;
    const int nc = g->grid_w * g->grid_h;
    int total = 0, global = 0;
    for (int c = 0; c < nc; c++) total += proto_n(p, c);
    for (int c = 0; c < nc; c++) {
        const int n = proto_n(p, c);
        if (!n) continue;
        p->first[c] = g->n_stages;
        for (int i = 0; i < n; i++) {
            koibl_stage *s = koibl__stage_slot(g);
            *s = (koibl_stage){ .g = g, .idx = g->n_stages++, .kind = p->kind, .state_bytes = p->state_bytes,
                               .init = p->init, .batch = p->batch, .cell = c, .proto = p, .tiles = p->tiles,
                               .coro = (int)koibl__host_kinds[p->kind].coro };
            s->info = (koibl_inst_info){ (uint32_t)c, (uint32_t)(c % g->grid_w), (uint32_t)(c / g->grid_w),
                                         (uint32_t)i, (uint32_t)n, (uint32_t)global++, (uint32_t)total, 0 };
        }
    }
}

int koibl_proto_count(koibl_stage_proto *p, koibl_cell c) {
    if (!p || !cell_in_grid(p->g, c)) return 0;
    proto_make(p);
    return proto_n(p, c.y * p->g->grid_w + c.x);
}

koibl_stage *koibl_proto_stage(koibl_stage_proto *p, koibl_cell c, int inst) {
    const int n = koibl_proto_count(p, c);
    if (inst < 0 || inst >= n) { koibl__fail(p ? p->g : NULL, "koibl_proto_stage: no such instance"); return NULL; }
    return p->g->stages[p->first[c.y * p->g->grid_w + c.x] + inst];
}

// e's instances: their first index in g->stages and how many (0 on an error).
static int end_insts(koibl_end e, koibl_queue *q, const char *who, int *first) {
    if (!e.p || !q) { koibl__failw(e.p ? e.p->g : NULL, who, "no proto or no queue"); return 0; }
    koibl_graph *g = e.p->g;
    if (q->g != g) { koibl__failw(g, who, "the queue is in another graph"); return 0; }
    const int n = koibl_proto_count(e.p, e.cell);
    if (!n) { koibl__failw(g, who, "the proto has no instances in that cell"); return 0; }
    if (e.inst != KOIBL_ANY && (e.inst < 0 || e.inst >= n)) {
        koibl__failw(g, who, "no such instance in that cell");
        return 0;
    }
    *first = e.p->first[e.cell.y * g->grid_w + e.cell.x] + (e.inst == KOIBL_ANY ? 0 : e.inst);
    return e.inst == KOIBL_ANY ? n : 1;
}

void koibl_proto_produce(koibl_end e, koibl_queue *q) {
    int first, n = end_insts(e, q, "koibl_proto_produce", &first);
    for (int i = 0; i < n; i++) koibl_produce(e.p->g->stages[first + i], q);
}

void koibl_proto_consume(koibl_end e, koibl_queue *q) {
    int first, n = end_insts(e, q, "koibl_proto_consume", &first);
    for (int i = 0; i < n; i++) koibl_consume(e.p->g->stages[first + i], q);
}

koibl_queue *koibl_bind(koibl_graph *g, koibl_end from, koibl_end to, int cap) {
    koibl_queue *q = koibl_queue_new(g, cap);
    if (!q) return NULL;
    koibl_proto_produce(from, q);
    koibl_proto_consume(to, q);
    return q;
}

// The patterns: ordinary bindings, in an order that gives every instance of
// a proto the same ports.
int koibl_bind_all(koibl_graph *g, koibl_end from, koibl_end to, int cap, koibl_queue **qs) {
    const int na = koibl_proto_count(from.p, from.cell), nb = koibl_proto_count(to.p, to.cell), e0 = g->error;
    if (!na || !nb) { koibl__fail(g, "koibl_bind_all: a proto has no instances in its cell"); return 0; }
    int k = 0;
    for (int a = 0; a < na; a++)
        for (int b = 0; b < nb; b++) {
            koibl_queue *q = koibl_bind(g, (koibl_end){ from.p, from.cell, a }, (koibl_end){ to.p, to.cell, b }, cap);
            if (qs) qs[k] = q;
            k++;
        }
    return g->error && !e0 ? 0 : k;
}

int koibl_bind_each(koibl_graph *g, koibl_end from, koibl_end to, int cap, koibl_queue **qs) {
    const int na = koibl_proto_count(from.p, from.cell), nb = koibl_proto_count(to.p, to.cell), e0 = g->error;
    if (!na || na != nb) { koibl__fail(g, "koibl_bind_each: the two cells' instance counts differ (or are 0)"); return 0; }
    for (int i = 0; i < na; i++) {
        koibl_queue *q = koibl_bind(g, (koibl_end){ from.p, from.cell, i }, (koibl_end){ to.p, to.cell, i }, cap);
        if (qs) qs[i] = q;
    }
    return g->error && !e0 ? 0 : na;
}

int koibl_bind_split(koibl_graph *g, koibl_end from, koibl_stage_proto *to, koibl_rect cells, int cap, koibl_queue **qs) {
    const int na = koibl_proto_count(from.p, from.cell), e0 = g->error;
    if (!na || !to) { koibl__fail(g, "koibl_bind_split: no producer instances, or no consumer proto"); return 0; }
    if (cells.w < 1 || cells.h < 1 || cells.x < 0 || cells.y < 0 || cells.x + cells.w > g->grid_w || cells.y + cells.h > g->grid_h) {
        koibl__fail(g, "koibl_bind_split: the rectangle is empty or leaves the graph's grid");
        return 0;
    }
    int k = 0;
    for (int a = 0; a < na; a++)
        for (int y = cells.y; y < cells.y + cells.h; y++)
            for (int x = cells.x; x < cells.x + cells.w; x++) {
                koibl_queue *q = koibl_bind(g, (koibl_end){ from.p, from.cell, a }, (koibl_end){ to, { x, y }, KOIBL_ANY }, cap);
                if (qs) qs[k] = q;
                k++;
            }
    return g->error && !e0 ? 0 : k;
}

koibl_queue *koibl_bind_merge(koibl_graph *g, koibl_end from, koibl_end to, int cap) {
    from.inst = KOIBL_ANY;
    return koibl_bind(g, from, to, cap);
}

// Before a run (koibl__check): the grid fixed, every proto's instances
// made, koibl_stage_new's stages given their indexes, and the protos'
// placements checked.
// Pinning (milestone15.md H0; H2's placement): every stage of a cell on one
// tile of its tile rectangle (w 0: the whole cell), as a 1x1 rectangle in
// out[i]. The worker tiles are t = y * tx + x < workers. An instance of a
// proto with several instances in the cell goes to tile inst mod the
// rectangle's worker tiles, so the default count puts one on each tile; a
// stage alone (koibl_stage_new, a bridge, a host queue's) goes to the
// least loaded tile of its rectangle, after them. KOIBL_PIN=1 turns it on.
static __attribute__((unused)) int koibl__pin_on(void) { const char *e = getenv("KOIBL_PIN"); return e && atoi(e) > 0; }
static __attribute__((unused)) void koibl__pin(int n, const koibl_rect *rect, const uint32_t *inst, const uint32_t *n_inst,
                       int tx, int ty, int workers, koibl_rect *out) {
    int load[tx * ty > 0 ? tx * ty : 1];
    memset(load, 0, sizeof load);
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < n; i++) {
            const koibl_rect r = rect[i];
            const int many = n_inst[i] > 1;
            if (many != !pass) continue;
            int cand[tx * ty > 0 ? tx * ty : 1], nc = 0;
            for (int y = 0; y < ty; y++)
                for (int x = 0; x < tx; x++)
                    if (y * tx + x < workers && (r.w <= 0 || (x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h)))
                        cand[nc++] = y * tx + x;
            if (!nc) { out[i] = r; continue; }      // koibl_run refuses it later (KOIBL_ERR_TILES)
            int t = cand[0];
            if (many) t = cand[inst[i] % (uint32_t)nc];
            else for (int k = 1; k < nc; k++) if (load[cand[k]] < load[t]) t = cand[k];
            load[t]++;
            out[i] = (koibl_rect){ t % tx, t / tx, 1, 1 };
        }
}

static int koibl__prepare(koibl_graph *g) {
    grid_fix(g);
    for (int i = 0; i < g->n_protos; i++) proto_make(g->protos[i]);
    if (koibl_cells() > 1 && g->grid_w * g->grid_h > koibl_cells()) {
        koibl__fail(g, "the graph's grid has more cells than the machine");
        return 0;
    }
    for (int i = 0; i < g->n_stages; i++) {
        koibl_stage *s = g->stages[i];
        if (s->proto) continue;
        s->info = (koibl_inst_info){ (uint32_t)s->cell, (uint32_t)(s->cell % g->grid_w), (uint32_t)(s->cell / g->grid_w), 0, 1, 0, 1, 0 };
    }
    for (int i = 0; i < g->n_protos; i++) {
        koibl_stage_proto *p = g->protos[i];
        koibl_stage *s0 = NULL;
        for (int c = 0; c < g->grid_w * g->grid_h; c++) {
            if (p->first[c] < 0) continue;
            for (int k = 0; k < proto_n(p, c); k++) {
                koibl_stage *s = g->stages[p->first[c] + k];
                if (!s0) { s0 = s; continue; }
                int same = s->n_in == s0->n_in && s->n_out == s0->n_out;
                if (!same) {
                    koibl__failw(g, koibl__host_kinds[p->kind].name, "the stage proto's instances have different ports (inputs or outputs)");
                    return 0;
                }
            }
        }
    }
    return 1;
}

// Downstream first: reverse topological order. Returns 0 on a cycle.
int koibl__order_stages(koibl_graph *g, int *order) {
    const int N = g->n_stages + 1;
    int indeg[N], n = 0, topo[N], done[N];
    memset(indeg, 0, sizeof indeg);
    memset(done, 0, sizeof done);
    for (int t = 0; t < g->n_stages; t++)
        for (int i = 0; i < g->stages[t]->n_in; i++)
            for (int s = 0; s < g->n_stages; s++)
                for (int o = 0; o < g->stages[s]->n_out; o++)
                    if (g->stages[s]->out[o] == g->stages[t]->in[i]) indeg[t]++;
    for (int round = 0; round < g->n_stages; round++) {
        int pick = -1;
        for (int s = 0; s < g->n_stages && pick < 0; s++)
            if (!done[s] && indeg[s] == 0) pick = s;
        if (pick < 0) return 0;
        done[pick] = 1;
        topo[n++] = pick;
        koibl_stage *p = g->stages[pick];
        for (int o = 0; o < p->n_out; o++)
            for (int t = 0; t < g->n_stages; t++)
                for (int i = 0; i < g->stages[t]->n_in; i++)
                    if (g->stages[t]->in[i] == p->out[o]) indeg[t]--;
    }
    for (int i = 0; i < n; i++) order[i] = topo[n - 1 - i];
    return 1;
}

// How many items a blocking stage may hold on each output before it commits:
// its part of the output buffer, if the queue can hold as many. The vanilla
// tiles and the CPU take that much room with an output's first emit, before
// they know how much the step needs, so there it is at most a quarter of the
// queue, for several producers to run at once. If less is free the emit takes
// what there is, if its group fits; and it takes more for a larger group. A stage the run added (a host queue's) has its own.
static int koibl__commit_most(int n_out, int cap) {
#ifndef KOIBL_HWCTX
    cap = cap < 4 ? 1 : cap / 4;
#endif
    return cap < KOIBL__SHARE(n_out) ? cap : KOIBL__SHARE(n_out);
}
static void koibl__bounds(koibl_stage *s) {
    if (s->ifn || s->iname) return;
    for (int o = 0; o < s->n_out; o++) s->bound[o] = koibl__commit_most(s->n_out, s->out[o]->cap);
}

int koibl__check(koibl_graph *g) {
    if (g->error || !koibl__prepare(g)) return 0;
    for (int s = 0; s < g->n_stages; s++) koibl__bounds(g->stages[s]);
    for (int q = 0; q < g->n_queues; q++)
        if (g->queues[q]->producers == 0 || g->queues[q]->consumers == 0) {
            koibl__fail(g, "a queue has no producer or no consumer");
            return 0;
        }
    return 1;
}

/* ================================================================
 * Host: koibl_run_host, one thread (milestone2.md, P4)
 * ================================================================ */
// koibl_run_host: a graph on BlackParrot alone (docs/planning/milestone2.md,
// P4). The stage bodies are the ones the host pass compiled from the same
// source. The scheduler follows the tiles' rules (milestone1.md 4.1, R4):
// it scans downstream first, runs a stage only when it has work and room for
// `bound` items on every output, and never waits inside a step. With one
// "worker" there are no claims or fences; queues are rings in BlackParrot's
// memory. A step that returns KOIBL_BLOCKED made no progress (it popped and
// emitted nothing), so the scan goes on to the next stage.
#include <stdlib.h>
#include <string.h>

struct koibl_hq {
    int32_t *slot;
    int cap, head, count;
    int open;            // producers still running
    uint32_t hwm;
};

uint32_t koibl__hq_hwm(struct koibl_hq *hq) { return hq ? hq->hwm : 0; }

int koibl_try_pop(koibl_io *io, int i, int *out, int max) {
    int n;
    if (io->host) return koibl__h_try_pop(io->host, i, out, max);
    if (io->h->pop) {
        n = io->h->pop(io->h, i, out, max);
    } else {
        struct koibl_hq *q = io->h->s->in[i]->hq;
        n = q->count < max ? q->count : max;
        for (int k = 0; k < n; k++) out[k] = q->slot[(q->head + k) % q->cap];
        q->head = (q->head + n) % q->cap;
        q->count -= n;
    }
    io->popped += n;
    return n;
}

// 0: input i is open; 1: closed, items left; 2: closed and empty.
static int in_avail(koibl_io *io, int i) {
    if (io->h->avail) return io->h->avail(io->h, i);
    struct koibl_hq *q = io->h->s->in[i]->hq;
    return q->open ? 0 : q->count ? 1 : 2;
}

// A blocking stage waits: back to the runner, which ends the step.
static void wait_for(koibl_io *io, int why) {
    io->wait = why;
    koibl__co_suspend();
}

int koibl_pop(koibl_io *io, int i, int *out, int max) {
    if (io->host) return koibl__h_pop(io->host, i, out, max);
    int n = koibl_try_pop(io, i, out, max);
    if (n || !io->coro) return n;
    for (;;) {
        int a = in_avail(io, i);
        if (a) {                                // closed: what is left (the tiles' closed_pop)
            for (;;) {
                n = koibl_try_pop(io, i, out, max);
                if (n || in_avail(io, i) == 2) return n;
            }
        }
        wait_for(io, 2 + i);
        n = koibl_try_pop(io, i, out, max);
        if (n) return n;
    }
}

int koibl_pop_n(koibl_io *io, int i, int *out, int n) {
    int got = 0;
    while (got < n) {
        int k = koibl_pop(io, i, out + got, n - got);
        if (!k) break;
        got += k;
    }
    return got;
}

int koibl_pop_any(koibl_io *io, int *in, int *out, int max) {
    if (io->host) return koibl__h_pop_any(io->host, in, out, max);
    for (;;) {
        int open = 0, left = 0;
        for (int i = 0; i < io->h->s->n_in; i++) {
            int a = in_avail(io, i);           // open before ready
            int n = koibl_try_pop(io, i, out, max);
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

static void emit1(koibl_io *io, int o, int v) {
    if (io->h->buf[o]) { io->h->buf[o][io->h->count[o]++] = v; return; }
    struct koibl_hq *q = io->h->s->out[o]->hq;
    q->slot[(q->head + q->count) % q->cap] = v;
    q->count++;
    if ((uint32_t)q->count > q->hwm) q->hwm = q->count;
    io->h->count[o]++;
}

// koibl_run_host's room on output o: the emits go straight into the ring. A
// stage the run added (a host queue's) needs its whole bound.
static int ring_room(const koibl_stage *s, int o) {
    const struct koibl_hq *q = s->out[o]->hq;
    const int free = q->cap - q->count, most = s->coro ? KOIBL__SHARE(s->n_out) : s->bound[o];
    return s->closed >> o & 1 ? 0 : free < most ? free : most;
}
static int ring_refill(struct koibl_hio *h, int o, int n) {
    h->count[o] = 0;
    h->room[o] = ring_room(h->s, o);
    if (h->room[o] >= n) return 1;
    h->held &= ~(1 << o);
    return 0;
}

// Room for n more on output o. A blocking stage commits and takes more room
// at once (refill), and waits for the next step's only when the queue is full.
static void need_room(koibl_io *io, int o, int n) {
    koibl_stage *s = io->h->s;
    struct koibl_hio *h = io->h;
    if (s->closed >> o & 1) { koibl__puts("koibl: an emit on an output closed with koibl_close\n"); koibl__abort(); }
    if (h->room[o] - h->count[o] >= n) return;
    if (!io->coro || n > s->out[o]->cap || n > KOIBL__SHARE(s->n_out)) {
        koibl__puts(io->coro ? "koibl: a group (koibl_emit_n) is bigger than its queue or its part of the output buffer\n"
                            : "koibl_run_host: a step emitted more than its room on an output\n");
        koibl__abort();
    }
    do {
        io->emitted += h->count[o];
        if ((h->refill ? h->refill : ring_refill)(h, o, n)) return;
        wait_for(io, KOIBL__WAIT_ROOM(o, n));
    } while (h->room[o] < n);
}

void koibl_emit(koibl_io *io, int o, int v) {
    if (io->host) { koibl__h_emit(io->host, o, &v, 1); return; }
    need_room(io, o, 1);
    emit1(io, o, v);
}

void koibl_emit_n(koibl_io *io, int o, const int *v, int n) {
    if (io->host) { koibl__h_emit(io->host, o, v, n); return; }
    need_room(io, o, n);
    for (int k = 0; k < n; k++) emit1(io, o, v[k]);
}

int koibl_room(const koibl_io *io, int o) {
    if (io->host) return koibl__h_room(io->host, o);
    if (io->h->s->closed >> o & 1) return 0;
    return io->h->room[o] - io->h->count[o];
}

// A host's span: a buffer per output and thread, emitted by koibl_out_wrote.
#define KOIBL__SPAN_WORDS 256
#ifdef KOIBL__HOSTED
static __thread int span_buf[KOIBL_STAGE_IO][KOIBL__SPAN_WORDS];
#else
static int span_buf[KOIBL_STAGE_IO][KOIBL__SPAN_WORDS];   // BlackParrot: one thread
#endif
// -DKOIBL_DEBUG_HANDLES: a stale span, as on the tiles: its items are
// dropped, and the run's error is KOIBL_ERR_HANDLE (the finish hooks read it).
static volatile uint32_t koibl__span_fault;
koibl_span koibl_out_span(koibl_io *io, int o) {
    int room = koibl_room(io, o);
    if (room > KOIBL__SPAN_WORDS) room = KOIBL__SPAN_WORDS;
    return (koibl_span){ span_buf[o], room, io->gen };
}
void koibl_out_wrote(koibl_io *io, int o, koibl_span s, int n) {
#ifdef KOIBL_DEBUG_HANDLES
    if (s.gen != io->gen || n > s.room) {
        if (!koibl__span_fault)
            koibl__puts("koibl: a stage used a span after a wait (KOIBL_DEBUG_HANDLES)\n");
        koibl__span_fault = 1;
        return;
    }
#endif
    if (n > 0) koibl_emit_n(io, o, s.at, n);
}

// koibl_close (milestone7.md 4.5). koibl_run_host's emits are in the queue
// already; the CPU runtime commits them first (its close hook).
void koibl_close(koibl_io *io, int o) {
    if (io->host) { koibl__h_close(io->host, o); return; }
    koibl_stage *s = io->h->s;
    if (s->closed >> o & 1) return;
    if (io->h->close) io->h->close(io->h, o);
    else { io->h->held &= ~(1 << o); s->out[o]->hq->open--; }
    s->closed |= 1 << o;
}

// The running blocking stage's State and koibl_io, per thread (the CPU
// runtime). Read through a call: a stage that waited may go on on another
// thread.
#if defined(KOIBL__HOSTED)
static _Thread_local void *cur_state;
static _Thread_local koibl_io *cur_io;
__attribute__((noinline)) void *koibl_state(void) { return cur_state; }
__attribute__((noinline)) koibl_io *koibl_stage_io(void) { return cur_io; }
#else
static void *cur_state;
static koibl_io *cur_io;
void *koibl_state(void) { return cur_state; }
koibl_io *koibl_stage_io(void) { return cur_io; }
#endif

static void coro_entry(void *p) {
    koibl_stage *s = p;
    ((void (*)(void *, koibl_io *))koibl__host_kinds[s->kind].fn)(s->host_state, &s->co_io);
}

koibl_status koibl__coro_resume(koibl_stage *s) {
    s->co_io.wait = 0;
    void *prev = cur_state;
    koibl_io *prev_io = cur_io;
    cur_state = s->host_state;
    cur_io = &s->co_io;
    if (!s->co) s->co = koibl__co_new(coro_entry, s);
    int suspended = koibl__co_resume(s->co);
    cur_state = prev;
    cur_io = prev_io;
    if (!suspended) {
        koibl__co_free(s->co);
        s->co = NULL;
        return KOIBL_DONE;
    }
    s->co_io.pending = s->co_io.wait;
    int progress = s->co_io.popped | s->co_io.emitted;
    for (int o = 0; o < s->n_out; o++) progress |= s->co_hio.count[o];
    return progress ? KOIBL_CONTINUE : KOIBL_BLOCKED;
}

void koibl__coro_reset(koibl_stage *s) {
    if (s->co) koibl__co_free(s->co);
    s->co = NULL;
}

// A run of koibl_run_host, split so the host stage's waits can run it a scan
// at a time (milestone7.md 4.6). bulk: a stage with inputs runs only once
// they are all closed (the tiles' bulk mode, one stage at a time as on a GPU).
struct koibl__rh {
    koibl_graph *g;
    int bulk, remaining;
    int *order, *done, *pending;          // per stage (koibl__rh_start allocates them)
    const volatile int32_t **watch;      // pending KOIBL__WAIT_WORD: the word
    int32_t *seen;
    uint64_t c0;
    koibl_run_stats st;
};

// 0 if the graph doesn't check.
int koibl__rh_start(struct koibl__rh *rh, koibl_graph *g, int bulk) {
    memset(rh, 0, sizeof *rh);
    rh->g = g;
    rh->bulk = bulk;
    const int N = g->n_stages + 1;
    rh->order = calloc(N, sizeof *rh->order);
    rh->done = calloc(N, sizeof *rh->done);
    rh->pending = calloc(N, sizeof *rh->pending);
    rh->watch = calloc(N, sizeof *rh->watch);
    rh->seen = calloc(N, sizeof *rh->seen);
    if (!koibl__check(g) || !koibl__order_stages(g, rh->order)) {
        if (!g->error) koibl__fail(g, "the graph has a cycle (R4: no progress guarantee)");
        rh->st.error = (uint32_t)-1;
        return 0;
    }
    g->ran_on_host = 1;
    g->ran_cpu = 0;
    koibl__ran_on_host = 1;
    for (int q = 0; q < g->n_queues; q++) {
        koibl_queue *cq = g->queues[q];
        if (!cq->hq) cq->hq = calloc(1, sizeof *cq->hq);
        free(cq->hq->slot);
        *cq->hq = (struct koibl_hq){ .slot = calloc(cq->cap, 4), .cap = cq->cap, .open = cq->producers };
    }
    for (int i = 0; i < g->n_stages; i++) {
        koibl_stage *s = g->stages[i];
        koibl__state_new(s);
        s->closed = 0;
        koibl__coro_reset(s);
    }
    rh->remaining = g->n_stages;
    rh->c0 = koibl_cycles();
    return 1;
}

// Runs the first stage, downstream first, that can make progress. 1 if one did.
int koibl__rh_scan(struct koibl__rh *rh) {
    koibl_graph *g = rh->g;
    for (int i = 0; i < g->n_stages; i++) {
        int si = rh->order[i];
        koibl_stage *s = g->stages[si];
        if (rh->done[si]) continue;
        int closed = 1, ready = 0;
        for (int k = 0; k < s->n_in; k++) {
            if (s->in[k]->hq->open) closed = 0;
            if (s->in[k]->hq->count) ready = 1;
        }
        int final = closed && !ready;
        const int p = rh->pending[si];       // a blocking stage: 2 + i waits on input i
        if (p == KOIBL__WAIT_WORD) {
            if (*rh->watch[si] == rh->seen[si]) continue;
        } else if (p >= KOIBL__ROOM) {
            if (ring_room(s, KOIBL__ROOM_O(p)) < KOIBL__ROOM_N(p)) continue;
        } else if (p >= 2 && !rh->bulk) {
            struct koibl_hq *w = s->in[p - 2]->hq;
            if (w->open && !w->count) continue;
        } else {
            if (s->n_in && !ready && !closed && p != 1) continue;
            if (rh->bulk && s->n_in && !closed && p != 1) continue;
        }
        int room = 1;
        for (int o = 0; !s->coro && o < s->n_out; o++)
            if (!(s->closed >> o & 1) && ring_room(s, o) < s->bound[o]) room = 0;
        if (!room) continue;
        koibl_status r;
        koibl_io *io;
        koibl_io sio;
        struct koibl_hio h;
        if (s->coro) {
            s->co_hio = (struct koibl_hio){ .s = s, .held = (1 << s->n_out) - 1 };
            for (int o = 0; o < s->n_out; o++) s->co_hio.room[o] = ring_room(s, o);
            s->co_io = (koibl_io){ .final = s->n_in ? final : 0, .h = &s->co_hio, .coro = 1, .gen = s->co_io.gen };
            r = koibl__coro_resume(s);
            io = &s->co_io;
        } else {
            h = (struct koibl_hio){ .s = s };
            for (int o = 0; o < s->n_out; o++) h.room[o] = ring_room(s, o);
            sio = (koibl_io){ .final = s->n_in ? final : 0, .pending = 0, .h = &h };
            r = koibl__stage_step(s)(s->host_state, &sio);
            io = &sio;
        }
        const int next = io->pending;
        if (r != KOIBL_DONE && (s->coro || next == KOIBL__WAIT_WORD || p == KOIBL__WAIT_WORD)) {
            rh->pending[si] = next;
            if (next == KOIBL__WAIT_WORD) { rh->watch[si] = io->watch; rh->seen[si] = io->seen; }
        }
        if (r == KOIBL_BLOCKED) continue;     // no progress: try the next stage
        rh->pending[si] = next;
        rh->st.steps++;
        if (r == KOIBL_DONE) {
            rh->done[si] = 1;
            rh->remaining--;
            for (int o = 0; o < s->n_out; o++)
                if (!(s->closed >> o & 1)) s->out[o]->hq->open--;
        }
        return 1;
    }
    return 0;
}

koibl_run_stats koibl__rh_finish(struct koibl__rh *rh) {
    rh->st.cycles = koibl_cycles() - rh->c0;
    if (koibl__span_fault && !rh->st.error) rh->st.error = KOIBL_ERR_HANDLE;
    koibl__span_fault = 0;
    return rh->st;
}

void koibl__rh_free(struct koibl__rh *rh) {
    free(rh->order); free(rh->done); free(rh->pending); free((void *)rh->watch); free(rh->seen);
    free(rh);
}

koibl_run_stats koibl__run_host(koibl_graph *g, int bulk) {
    if (g->has_host) return koibl_wait(koibl__start_host(g, bulk));
    struct koibl__rh *rh = malloc(sizeof *rh);
    koibl_run_stats st;
    if (koibl__rh_start(rh, g, bulk)) {
        while (rh->remaining)
            if (!koibl__rh_scan(rh)) {
                koibl__puts("koibl_run_host: no stage can run (deadlock)\n");
                rh->st.error = (uint32_t)-2;
                break;
            }
        st = koibl__rh_finish(rh);
    } else {
        st = rh->st;
    }
    koibl__rh_free(rh);
    return st;
}

koibl_run_stats koibl_run_host(koibl_graph *g) { return koibl__run_host(g, 0); }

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

#define KOIBL__RT 0u        // ring words (as the tiles' R_TAIL, R_HEAD, R_DATA)
#define KOIBL__RH 4u
#define KOIBL__RD 8u

static inline uint32_t hr_adv(uint32_t p, uint32_t n, uint32_t size) { p += n; return p >= 2u * size ? p - 2u * size : p; }
static inline uint32_t hr_used(uint32_t t, uint32_t h, uint32_t size) { return t >= h ? t - h : t + 2u * size - h; }
static inline uint32_t hr_slot(uint32_t p, uint32_t size) { return p >= size ? p - size : p; }

#define KOIBL__HOST_COMMIT 64          // the most items a commit of the host's holds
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
} koibl__ring;

typedef struct {
    uint32_t (*load)(void *rt, uintptr_t a);
    void (*store)(void *rt, uintptr_t a, uint32_t v);
    void (*write)(void *rt, uintptr_t a, const uint32_t *src, uint32_t n);
    void (*read)(void *rt, uintptr_t a, uint32_t *dst, uint32_t n);
    void (*fence)(void *rt);
} koibl__ring_ops;

struct koibl__sess {
    koibl_graph *g;
    koibl_io io;                      // the host's: io.host is this run
    const koibl__ring_ops *ops;
    // Lets the run go on (waiting: the host can do nothing until it does);
    // 1 once the run has ended.
    int (*advance)(struct koibl__sess *S, int waiting);
    koibl_run_stats (*finish)(struct koibl__sess *S);   // after the end: frees the run
    void *rt;                        // the platform's run
    int n_out, n_in;
    int ended, waited;               // the run has ended; koibl_wait has returned
    volatile uint64_t moved;         // ring words the host moved (the CPU runtime's watchdog)
    koibl__ring out[KOIBL_STAGE_IO];   // the queues the host feeds (its outputs)
    koibl__ring in[KOIBL_STAGE_IO];    // the queues the host reads (its inputs)
    koibl_run_stats st;
};

static struct koibl__sess *koibl__active;   // the run koibl_start started, until koibl_wait

static void __attribute__((noreturn)) sess_fail(const char *msg) {
    koibl__puts("koibl: "); koibl__puts(msg); koibl__puts("\n");
    koibl__abort();
}

// A run's host end, for g's host stage; the platform fills in the rings.
struct koibl__sess *koibl__sess_new(koibl_graph *g) {
    if (koibl__active && !koibl__active->waited) sess_fail("koibl_start: the last run hasn't ended (koibl_wait)");
    if (g->sess) {                   // the last run's buffers
        struct koibl__sess *o = g->sess;
        for (int k = 0; k < o->n_out; k++) free(o->out[k].frame);
        for (int k = 0; k < o->n_in; k++) { free(o->in[k].buf); free(o->in[k].tmp); }
        free(o);
    }
    struct koibl__sess *S = calloc(1, sizeof *S);
    S->g = g;
    S->io.host = S;
    koibl_stage *h = &g->host;
    S->n_out = g->has_host ? h->n_out : 0;
    S->n_in = g->has_host ? h->n_in : 0;
    for (int o = 0; o < S->n_out; o++) {
        const int cap = h->out[o]->cap, ring = (int)KOIBL_HOST_RING_WORDS - 1;   // a commit: a frame on the ring
        int b = KOIBL__HOST_COMMIT < cap ? KOIBL__HOST_COMMIT : cap;
        if (b > ring) b = ring;
        h->bound[o] = S->out[o].bound = b;
        S->out[o].frame = malloc(4u * (uint32_t)(b + 1));
    }
    g->sess = S;
    koibl__active = S;
    return S;
}

// Sends the commit being built on R if its ring has room; 1 if none is left.
static int hr_flush(struct koibl__sess *S, koibl__ring *R) {
    if (!R->nframe) return 1;
    const uint32_t need = (uint32_t)R->nframe + 1u, size = R->size;
    uint32_t room = size - hr_used(R->pos, R->other, size);
    if (room < need) {
        R->other = S->ops->load(S->rt, R->ring + 4u * KOIBL__RH);
        room = size - hr_used(R->pos, R->other, size);
        if (room < need) return 0;
    }
    R->frame[0] = R->nframe;
    const uint32_t slot = hr_slot(R->pos, size), first = need < size - slot ? need : size - slot;
    S->ops->write(S->rt, R->ring + 4u * (KOIBL__RD + slot), (const uint32_t *)R->frame, first);
    if (need > first) S->ops->write(S->rt, R->ring + 4u * KOIBL__RD, (const uint32_t *)R->frame + first, need - first);
    S->ops->fence(S->rt);            // the frame before the tail
    R->pos = hr_adv(R->pos, need, size);
    S->ops->store(S->rt, R->ring + 4u * KOIBL__RT, R->pos);
    S->moved += need;
    R->nframe = 0;
    return 1;
}

// Room in R's buffer for n more items.
static void hr_reserve(koibl__ring *R, size_t n) {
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
#ifdef KOIBL_PLATFORM_BP
    // BlackParrot's malloc grows toward the koibl heap (HEAP_BASE, 0x84000000)
    if (!R->buf || (uintptr_t)(R->buf + cap) > 0x84000000u) sess_fail("a host input's buffer ran into the koibl heap");
#endif
}

// Takes what R's ring holds into R's buffer.
static void hr_drain(struct koibl__sess *S, koibl__ring *R) {
    if (R->closed) return;
    const uint32_t w = S->ops->load(S->rt, R->ring + 4u * KOIBL__RT), t = KOIBL_TAIL_POS(w), size = R->size;
    if (t != R->pos) {
        const uint32_t n = hr_used(t, R->pos, size), slot = hr_slot(R->pos, size);
        const uint32_t first = n < size - slot ? n : size - slot;
        S->ops->read(S->rt, R->ring + 4u * (KOIBL__RD + slot), R->tmp, first);
        if (n > first) S->ops->read(S->rt, R->ring + 4u * KOIBL__RD, R->tmp + first, n - first);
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
        S->ops->store(S->rt, R->ring + 4u * KOIBL__RH, t);
        S->moved += n;
    }
    if (w & KOIBL_TAIL_CLOSED) R->closed = 1;       // t was the last tail, and it is all taken
}

// Sends what the host has built, and takes what its rings hold. Outside a
// wait, an input is drained only once its buffer is empty, so buffers stay
// near a ring's size when the graph outruns the host (bringup.md B31). In a
// wait (wait = 1), every input is drained: the graph may be waiting on one
// the host isn't reading.
static void sess_service(struct koibl__sess *S, int wait) {
    if (S->waited) return;           // the rings are gone
    for (int o = 0; o < S->n_out; o++) hr_flush(S, &S->out[o]);
    for (int i = 0; i < S->n_in; i++)
        if (wait || S->in[i].bhead == S->in[i].btail) hr_drain(S, &S->in[i]);
}

static void sess_advance(struct koibl__sess *S, int waiting) {
    if (S->ended) return;
    if (S->advance(S, waiting)) {
        S->ended = 1;
        sess_service(S, 1);          // what the send stages left before they ended
    }
}

static void hr_flush_wait(struct koibl__sess *S, koibl__ring *R) {
    while (!hr_flush(S, R)) {
        for (int i = 0; i < S->n_in; i++) hr_drain(S, &S->in[i]);
        if (S->ended) sess_fail("the run ended while the host was still sending");
        sess_advance(S, 1);
    }
}

int koibl__h_try_pop(struct koibl__sess *S, int i, int *out, int max) {
    if (i < 0 || i >= S->n_in) sess_fail("koibl_pop: the host stage has no such input");
    sess_service(S, 0);
    koibl__ring *R = &S->in[i];
    size_t have = R->btail - R->bhead;
    int n = max < 0 ? 0 : (size_t)max < have ? max : (int)have;
    memcpy(out, R->buf + R->bhead, 4u * (uint32_t)n);
    R->bhead += (size_t)n;
    return n;
}

int koibl__h_pop(struct koibl__sess *S, int i, int *out, int max) {
    for (;;) {
        int n = koibl__h_try_pop(S, i, out, max);
        if (n || S->in[i].closed || S->ended) return n;
        sess_service(S, 1);
        sess_advance(S, 1);
    }
}

int koibl__h_pop_any(struct koibl__sess *S, int *in, int *out, int max) {
    for (;;) {
        int open = 0;
        for (int i = 0; i < S->n_in; i++) {
            int n = koibl__h_try_pop(S, i, out, max);
            if (n) { *in = i; return n; }
            if (!S->in[i].closed) open = 1;
        }
        if (!open || S->ended) return 0;
        sess_service(S, 1);
        sess_advance(S, 1);
    }
}

void koibl__h_emit(struct koibl__sess *S, int o, const int *v, int n) {
    if (o < 0 || o >= S->n_out) sess_fail("koibl_emit: the host stage has no such output");
    koibl__ring *R = &S->out[o];
    if (R->closed) sess_fail("koibl_emit: the host's output is closed");
    if (n > R->bound) sess_fail("koibl_emit_n: a group bigger than the host's queue or 64");
    if (R->nframe + n > R->bound) hr_flush_wait(S, R);
    memcpy(R->frame + 1 + R->nframe, v, 4u * (uint32_t)n);
    R->nframe += n;
}

int koibl__h_room(struct koibl__sess *S, int o) {
    if (o < 0 || o >= S->n_out) sess_fail("koibl_room: the host stage has no such output");
    return S->out[o].closed ? 0 : S->out[o].bound - S->out[o].nframe;
}

void koibl__h_close(struct koibl__sess *S, int o) {
    if (o < 0 || o >= S->n_out) sess_fail("koibl_close: the host stage has no such output");
    koibl__ring *R = &S->out[o];
    if (R->closed) return;
    if (!S->waited) {
        hr_flush_wait(S, R);
        S->ops->fence(S->rt);
        S->ops->store(S->rt, R->ring + 4u * KOIBL__RT, R->pos | KOIBL_TAIL_CLOSED);
    }
    R->closed = 1;
}

int koibl_poll(koibl_io *io) {
    struct koibl__sess *S = io->host;
    if (!S) sess_fail("koibl_poll: not the host's koibl_io (koibl_start)");
    sess_service(S, 0);
    sess_advance(S, 0);
    return S->ended;
}

koibl_run_stats koibl_wait(koibl_io *io) {
    struct koibl__sess *S = io->host;
    if (!S) sess_fail("koibl_wait: not the host's koibl_io (koibl_start)");
    if (S->waited) return S->st;
    for (int o = 0; o < S->n_out; o++) koibl__h_close(S, o);
    while (!S->ended) {
        sess_service(S, 1);
        sess_advance(S, 1);
    }
    S->st = S->finish(S);
    S->waited = 1;
    return S->st;
}

/* ------------------------------------------------------------ rings in host memory */

// koibl_run_host and the CPU runtime: rings in host memory, carried by host
// send and recv steps that mirror the tiles' (Tiles: bridges and host
// queues). The fences are the CPU runtime's atomics; none on BlackParrot.
typedef struct { volatile int32_t *ring; uint32_t size, pos, other; } koibl__hstate;

// A host output's recv takes whole frames, several in a step while they fit.
static int koibl__recv_bound(const koibl_stage *h, int j) {
    const int cap = h->out[j]->cap;
    return cap < KOIBL__HOST_COMMIT ? cap : KOIBL__HOST_COMMIT;
}

static inline uint32_t hm_load(const volatile int32_t *p) { uint32_t v = (uint32_t)*p; koibl_mem_fence(); return v; }
static inline void hm_store(volatile int32_t *p, uint32_t v) { koibl_mem_fence(); *p = (int32_t)v; }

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
static void hm_op_fence(void *rt) { (void)rt; koibl_mem_fence(); }
static const koibl__ring_ops hm_ops = { hm_op_load, hm_op_store, hm_op_write, hm_op_read, hm_op_fence };

// The ring a host output feeds -> its queue (as the tiles' recv, koibl__copy).
static koibl_status koibl__hrecv(void *p, koibl_io *io) {
    koibl__hstate *s = p;
    const uint32_t w = hm_load(&s->ring[KOIBL__RT]), t = KOIBL_TAIL_POS(w), size = s->size;
    uint32_t h = s->pos;
    if (t == h) {
        if (w & KOIBL_TAIL_CLOSED) return KOIBL_DONE;
        io->pending = KOIBL__WAIT_WORD;
        io->watch = &s->ring[KOIBL__RT];
        io->seen = (int32_t)w;
        return KOIBL_BLOCKED;
    }
    while (h != t) {
        int n = s->ring[KOIBL__RD + hr_slot(h, size)];
        if (n > koibl_room(io, 0)) break;
        uint32_t q = hr_adv(h, 1u, size);
        for (int j = 0; j < n; j++) {
            koibl_emit(io, 0, s->ring[KOIBL__RD + hr_slot(q, size)]);
            q = hr_adv(q, 1u, size);
        }
        h = q;
    }
    if (h == s->pos) return KOIBL_BLOCKED;
    s->pos = h;
    hm_store(&s->ring[KOIBL__RH], h);
    return KOIBL_CONTINUE;
}

// A queue -> the ring a host input reads (as the tiles' send, koibl__copy; it may split commits).
static koibl_status koibl__hsend(void *p, koibl_io *io) {
    koibl__hstate *s = p;
    const uint32_t size = s->size;
    uint32_t room = size - hr_used(s->pos, s->other, size);
    if (room < 2u) {
        s->other = hm_load(&s->ring[KOIBL__RH]);
        room = size - hr_used(s->pos, s->other, size);
        if (room < 2u) {
            io->pending = KOIBL__WAIT_WORD;
            io->watch = &s->ring[KOIBL__RH];
            io->seen = (int32_t)s->other;
            return KOIBL_BLOCKED;
        }
    }
    int buf[64];
    const int max = room - 1u < 64u ? (int)room - 1 : 64;
    const int n = koibl_try_pop(io, 0, buf, max);
    if (!n) {
        if (!io->final) return KOIBL_BLOCKED;
        hm_store(&s->ring[KOIBL__RT], s->pos | KOIBL_TAIL_CLOSED);
        return KOIBL_DONE;
    }
    uint32_t t = s->pos;
    s->ring[KOIBL__RD + hr_slot(t, size)] = n;
    t = hr_adv(t, 1u, size);
    for (int j = 0; j < n; j++) {
        s->ring[KOIBL__RD + hr_slot(t, size)] = buf[j];
        t = hr_adv(t, 1u, size);
    }
    s->pos = t;
    hm_store(&s->ring[KOIBL__RT], t);
    return KOIBL_CONTINUE;
}

// Adds the recv and send stages that carry g's host queues, with their rings
// in host memory, after the program's stages; S's rings are the same rings.
void koibl__hm_setup(struct koibl__sess *S) {
    koibl_graph *g = S->g;
    if (!koibl__prepare(g)) koibl__abort();        // the protos' instances first: the added stages go after them
    koibl_stage *h = &g->host;
    const uint32_t size = KOIBL_HOST_RING_WORDS;
    g->n_user = g->n_stages;
    for (int k = 0; k < S->n_out + S->n_in; k++) {
        const int fed = k < S->n_out, j = fed ? k : k - S->n_out;
        volatile int32_t *ring = calloc(KOIBL__RD + size, 4);
        koibl__ring *R = fed ? &S->out[j] : &S->in[j];
        R->ring = (uintptr_t)ring;
        R->size = size;
        if (!fed) R->tmp = malloc(4u * size);
        koibl__hstate *st = calloc(1, sizeof *st);
        *st = (koibl__hstate){ ring, size, 0, 0 };
        koibl_stage *s = koibl__stage_slot(g);
        *s = (koibl_stage){ .g = g, .idx = g->n_stages++, .kind = -1, .state_bytes = sizeof *st,
                           .init = (uint32_t *)st };
        if (fed) {
            s->ifn = koibl__hrecv; s->iname = "recv (host)";
            s->n_out = 1; s->out[0] = h->out[j]; s->bound[0] = koibl__recv_bound(h, j);
        } else {
            s->ifn = koibl__hsend; s->iname = "send (host)";
            s->n_in = 1; s->in[0] = h->in[j];
        }
    }
    S->ops = &hm_ops;
}

// Takes the added stages and their rings away again (the run has ended).
void koibl__hm_teardown(struct koibl__sess *S) {
    koibl_graph *g = S->g;
    for (int k = g->n_user; k < g->n_stages; k++) {
        koibl_stage *s = g->stages[k];
        free((void *)((koibl__hstate *)s->init)->ring);
        free(s->init);
        koibl__state_free(s);
    }
    g->n_stages = g->n_user;
}

/* ------------------------------------------------------------ rings on the tiles */

// The board and cuda-lite: the tiles' send and recv steps (KOIBL_KIND_SEND,
// KOIBL_KIND_RECV: koibl__copy over an spsc port on the ring) carry the host
// queues, with rings in device memory.
// ring_new lays out a ring of `words` data words for queue q (fed: the host
// feeds q) with its header zeroed, and returns its device address and the
// cell it is in.
// A host ring's tiles' side (koibl_spsc) for a stage that uses it directly:
// after the ring, on its own 128-byte line (ring_new writes it).
#define KOIBL__RING_STATE(ring, words) ((ring) + ((4u * (8u + (uint32_t)(words)) + 127u) & ~127u))

void koibl__dev_setup(struct koibl__sess *S, uint32_t (*ring_new)(koibl_queue *q, int fed, uint32_t words, int *cell)) {
    koibl_graph *g = S->g;
    if (!koibl__prepare(g)) koibl__abort();        // the protos' instances first: the added stages go after them
    koibl_stage *h = &g->host;
    const uint32_t size = KOIBL_HOST_RING_WORDS;
    g->n_user = g->n_stages;
    for (int k = 0; k < S->n_out + S->n_in; k++) {
        const int fed = k < S->n_out, j = fed ? k : k - S->n_out;
        koibl_queue *q = fed ? h->out[j] : h->in[j];
        int cell = 0;
        const uint32_t ring = ring_new(q, fed, size, &cell);
        koibl__ring *R = fed ? &S->out[j] : &S->in[j];
        R->ring = ring;
        R->size = size;
        if (!fed) R->tmp = malloc(4u * size);
        // One stage instance on the tiles' end, and no other: it uses the ring
        // itself, as P3's bridges do (milestone11.md 4.13). A consumer only if
        // the ring holds the queue's capacity.
        if (q->producers == 1 && q->consumers == 1) {
            if (fed ? (KOIBL_HOST_DIRECT & 2) && (uint32_t)q->cap <= size : KOIBL_HOST_DIRECT & 1) {
                q->spsc_eva = KOIBL__RING_STATE(ring, size);
                continue;
            }
        }
        koibl_stage *s = koibl__stage_slot(g);
        *s = (koibl_stage){ .g = g, .idx = g->n_stages++, .cell = cell };
        koibl_spsc *st = calloc(1, sizeof *st);   // the tiles' side of the ring (KOIBL_KIND_SEND, _RECV)
        *st = (koibl_spsc){ .ring = ring, .size = size };
        s->init = (uint32_t *)st; s->state_bytes = sizeof *st;
        if (fed) {
            s->kind = KOIBL_KIND_RECV; s->iname = "recv (host)";
            s->n_out = 1; s->out[0] = q; s->bound[0] = koibl__recv_bound(h, j);
        } else {
            s->kind = KOIBL_KIND_SEND; s->iname = "send (host)";
            s->n_in = 1; s->in[0] = q;
        }
    }
}

void koibl__dev_teardown(struct koibl__sess *S) {
    koibl_graph *g = S->g;
    for (int q = 0; q < g->n_queues; q++) g->queues[q]->spsc_eva = 0;
    for (int k = g->n_user; k < g->n_stages; k++) free(g->stages[k]->init);
    g->n_stages = g->n_user;
}

/* ------------------------------------------------------------ koibl_run_host */

static int rh_advance(struct koibl__sess *S, int waiting) {
    struct koibl__rh *rh = S->rt;
    if (!rh->remaining) return 1;
    const int ran = koibl__rh_scan(rh);
    if (!rh->remaining) return 1;
    if (!ran && waiting) {           // the host waits on the graph, and the graph on nothing it has
        koibl__puts("koibl_run_host: no stage can run (deadlock)\n");
        rh->st.error = (uint32_t)-2;
        return 1;
    }
    return 0;
}

static koibl_run_stats rh_finish(struct koibl__sess *S) {
    koibl_run_stats st = koibl__rh_finish(S->rt);
    koibl__rh_free(S->rt);
    koibl__hm_teardown(S);
    return st;
}

koibl_io *koibl__start_host(koibl_graph *g, int bulk) {
    struct koibl__sess *S = koibl__sess_new(g);
    if (!koibl__check(g)) koibl__abort();
    koibl__hm_setup(S);
    struct koibl__rh *rh = malloc(sizeof *rh);
    if (!koibl__rh_start(rh, g, bulk)) koibl__abort();
    S->rt = rh;
    S->advance = rh_advance;
    S->finish = rh_finish;
    return &S->io;
}

/* ================================================================
 * Host: coroutines for blocking stages (milestone6.md)
 * ================================================================ */
// A blocking stage run on a host (koibl_run_host, the CPU runtime) is a
// coroutine on a host stack of its own, switched by minicoro
// (dependencies/minicoro): its own assembly on x86-64, aarch64, ARM,
// RISC-V (BlackParrot, RV64 lp64d) and others, ucontext or fibers
// elsewhere. Its functions are static here (MCO_API), so a program can use
// its own copy of minicoro. minicoro keeps no thread-local state across a
// switch, so a coroutine resumed on another thread (the CPU runtime) goes
// on correctly; koibl's own code reads the current coroutine through
// co_current(), a call, for the same reason.
#include <stdlib.h>
#include <string.h>

#if defined(KOIBL_PLATFORM_BP)
#define HOST_STACK (32u << 10)      // BlackParrot: from a static pool (its malloc heap is small)
#define POOL_STACKS 16
#define POOL_BYTES (HOST_STACK + (4u << 10))    // the stack, and minicoro's context and storage
#define MCO_NO_MULTITHREAD          // one thread, and no thread pointer set up
#else
#define HOST_STACK (1u << 20)
#endif

#define MCO_API static
#define MINICORO_IMPL
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include "../dependencies/minicoro/minicoro.h"
#pragma GCC diagnostic pop

#ifdef POOL_STACKS
static char pool[POOL_STACKS][POOL_BYTES] __attribute__((aligned(16)));
static char pool_used[POOL_STACKS];
static void *pool_alloc(size_t size, void *data) {
    (void)data;
    if (size > POOL_BYTES) return NULL;
    for (int i = 0; i < POOL_STACKS; i++)
        if (!pool_used[i]) { pool_used[i] = 1; memset(pool[i], 0, size); return pool[i]; }
    return NULL;
}
static void pool_free(void *p, size_t size, void *data) {
    (void)size; (void)data;
    pool_used[((char *)p - pool[0]) / POOL_BYTES] = 0;
}
#endif

// Host coroutines: a blocking stage's life in a host run. koibl__co_resume
// runs it until koibl__co_suspend or its end; the next koibl__co_resume goes
// on from there, on whichever thread calls it (the CPU runtime).
struct koibl__co {
    mco_coro *m;
    void (*fn)(void *);
    void *arg;                  // a blocking stage: its koibl_stage
};

static __attribute__((noinline)) struct koibl__co *co_current(void) {
    mco_coro *m = mco_running();
    return m ? (struct koibl__co *)mco_get_user_data(m) : NULL;
}

static void co_entry(mco_coro *m) {
    struct koibl__co *c = (struct koibl__co *)mco_get_user_data(m);
    c->fn(c->arg);
}

static void co_fail(const char *what) {
    koibl__puts("koibl: ");
    koibl__puts(what);
    koibl__puts("\n");
    koibl__abort();
}

struct koibl__co *koibl__co_new(void (*fn)(void *), void *arg) {
    struct koibl__co *c = calloc(1, sizeof *c);
    if (!c) co_fail("no memory for a stage's coroutine");
    c->fn = fn;
    c->arg = arg;
    mco_desc desc = mco_desc_init(co_entry, HOST_STACK);
    desc.user_data = c;
#ifdef POOL_STACKS
    desc.alloc_cb = pool_alloc;
    desc.dealloc_cb = pool_free;
#endif
    if (mco_create(&c->m, &desc) != MCO_SUCCESS) co_fail("no memory for a stage's stack");
    return c;
}

int koibl__co_resume(struct koibl__co *c) {
    if (mco_resume(c->m) != MCO_SUCCESS) co_fail("a stage's coroutine could not be resumed");
    return mco_status(c->m) != MCO_DEAD;
}

void koibl__co_suspend(void) {
    struct koibl__co *c = co_current();
    if (mco_yield(c->m) != MCO_SUCCESS) co_fail("a stage's coroutine could not suspend (stack overflow?)");
}

void koibl__co_free(struct koibl__co *c) {
    mco_destroy(c->m);
    free(c);
}

static void co_yield_why(int why) {
    koibl_io *io = &((koibl_stage *)co_current()->arg)->co_io;
    io->wait = why;
    io->gen++;                                   // spans taken before this wait are stale
    koibl__co_suspend();
}
static void co_yield(void) { co_yield_why(1); }

_Thread_local int koibl__tile_xy;

void koibl_yield_on(const volatile int32_t *word, int32_t seen) {
    if (!co_current()) { koibl__puts("koibl_yield_on: not in a blocking stage\n"); koibl__abort(); }
    koibl_io *io = &((koibl_stage *)co_current()->arg)->co_io;
    io->watch = word; io->seen = seen;
    co_yield_why(KOIBL__WAIT_WORD);
}

void koibl_yield(void) {
    if (!co_current()) { koibl__puts("koibl_yield: not in a blocking stage\n"); koibl__abort(); }
    co_yield();                                 // run me again later
}

#if defined(KOIBL_PLATFORM_BP)
/* ================================================================
 * BlackParrot: koibl_run on the board's tiles (milestone2.md, 4.2-4.3)
 * ================================================================ */
// koibl's host runtime on BlackParrot (docs/planning/milestone2.md, 4.2-4.3).
//
// A graph is built in BlackParrot's memory (graph building, above). koibl_run checks it, orders the
// stages downstream first, lays out the descriptor, the States and the
// queues in the koibl heap through the vcache window, and launches the tiles
// through their mailboxes (the tiles' main), at KOIBL_MBOX_ADDR in every
// tile's DMEM (koibl-tile.ld places them there).
#include <stdlib.h>
#include <string.h>

// The koibl heap (manycore DRAM addresses; milestone3.md 4.5). BlackParrot's
// own image starts at 0x82000000 and is a few MB; the vcache windows alias
// past 0x90000000 (bringup.md 3.5).
#define HEAP_BASE 0x84000000u   // each run's descriptor, States and queues
#define HEAP_END  0x88000000u
#define BUF_BASE  0x88000000u   // koibl_alloc: program lifetime
#define BUF_END   0x8c000000u
#define MB(i) (KOIBL_MBOX_ADDR + 4u * (i))

static uint32_t run_seq;
int koibl__ran_on_host;

void koibl__puts(const char *s) { koibl_bp_puts(s); }
void koibl__abort(void) { koibl_stop(); bp_finish(1); __builtin_unreachable(); }
static void fail(koibl_graph *g, const char *msg) { koibl__fail(g, msg); }

/* ------------------------------------------------------------ buffers */

typedef struct { uint32_t d, bytes; void *host; } buffer;
static buffer bufs[64];
static int n_bufs;
static uint32_t buf_next = BUF_BASE;

int koibl_cells(void) { return 1; }
void koibl_cell_tiles(int *x, int *y) { *x = 2; *y = 2; }   // the board's 2x2 tiles
koibl_dptr koibl_alloc_in(int cell, uint32_t bytes) { (void)cell; return koibl_alloc(bytes); }

koibl_dptr koibl_alloc(uint32_t bytes) {
    uint32_t d = (buf_next + 127u) & ~127u;
    if (n_bufs == 64 || d + bytes > BUF_END) {
        koibl_bp_puts("koibl_alloc: out of buffer space (64 MB, 64 buffers)\n");
        koibl__abort();
    }
    buf_next = d + bytes;
    bufs[n_bufs++] = (buffer){ d, bytes, NULL };
    return d;
}

static buffer *find(koibl_dptr d) {
    for (int i = 0; i < n_bufs; i++)
        if (d >= bufs[i].d && d - bufs[i].d < bufs[i].bytes) return &bufs[i];
    return NULL;
}

// koibl_run_host's copy, made on first use (BlackParrot's malloc heap is small).
void *koibl__host_ptr(koibl_dptr d) {
    buffer *b = find(d);
    if (!b) { koibl_bp_puts("koibl_ptr: not a koibl_alloc address\n"); koibl__abort(); }
    if (!b->host) {
        b->host = malloc(b->bytes);
        if (!b->host) { koibl_bp_puts("koibl_ptr: no BlackParrot memory for a host copy\n"); koibl__abort(); }
        koibl_read(b->host, b->d, b->bytes);
    }
    return (uint8_t *)b->host + (d - b->d);
}
void *koibl_ptr(koibl_dptr d) { return koibl__host_ptr(d); }

// Words through the vcache window; a host copy, if there is one, is kept in step.
void koibl_write(koibl_dptr d, const void *src, uint32_t bytes) {
    buffer *b = find(d);
    if (b && b->host) memcpy((uint8_t *)b->host + (d - b->d), src, bytes);
    const uint8_t *p = src;
    uint32_t w;
    for (uint32_t i = 0; i < bytes; i += 4) {
        w = 0;
        memcpy(&w, p + i, bytes - i < 4 ? bytes - i : 4);
        *koibl_bp_dram_ptr(d + i) = w;
    }
}

void koibl_read(void *dst, koibl_dptr d, uint32_t bytes) {
    buffer *b = find(d);
    if (koibl__ran_on_host && b && b->host) { memcpy(dst, (uint8_t *)b->host + (d - b->d), bytes); return; }
    uint8_t *p = dst;
    for (uint32_t i = 0; i < bytes; i += 4) {
        uint32_t w = *koibl_bp_dram_ptr(d + i);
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
    koibl_bp_dram_write(eva, (const uint32_t *)src, (bytes + 3) / 4);
}

// Lays out g (and the host queues' stages, if koibl_start added them) from
// `heap` on. Returns the descriptor's address, or 0 with st->error set.
static uint32_t bp_layout(koibl_graph *g, koibl_run_opts opts, koibl_run_stats *st) {
    int order[g->n_stages + 1];
    if (!koibl__check(g) || !koibl__order_stages(g, order)) {
        if (!g->error) fail(g, "the graph has a cycle (R4: no progress guarantee)");
        st->error = (uint32_t)-1;
        return 0;
    }
    if (opts.workers < 1 || opts.workers > KOIBL_TILES) opts.workers = KOIBL_TILES;
    g->ran_on_host = 0;
    koibl__ran_on_host = 0;

    // Layout: descriptor, worker stage table, done counter, queues, States.
    static koibl_desc d;
    memset(&d, 0, sizeof d);
    uint32_t desc_eva = alloc(sizeof d, 128);
    d.magic = KOIBL_DESC_MAGIC;
    d.n_stages = g->n_stages;
    d.n_queues = g->n_queues;
    d.bulk = opts.bulk;
    d.workers = opts.workers;
    d.rt_stages = alloc(KOIBL_RT_STAGE_BYTES * (g->n_stages ? g->n_stages : 1), 128);
    d.done_count = alloc(KOIBL__CTL_BYTES(g->n_stages, opts.workers), 32);
    koibl_desc_queue *dq = calloc(g->n_queues ? g->n_queues : 1, sizeof *dq);
    koibl_desc_stage *dsv = calloc(g->n_stages ? g->n_stages : 1, sizeof *dsv);
    d.q = alloc(sizeof *dq * (g->n_queues ? g->n_queues : 1), 128);
    d.s = alloc(sizeof *dsv * (g->n_stages ? g->n_stages : 1), 128);
    for (int q = 0; q < g->n_queues; q++) {
        koibl_queue *cq = g->queues[q];
        cq->eva = alloc(koibl_mpmc_bytes_rv32(cq->cap), 128);
        dq[q] = cq->spsc_eva ? (koibl_desc_queue){ cq->spsc_eva, (uint32_t)cq->cap, 1, KOIBL_DESC_SPSC << 8 }   // a host ring, direct
                              : (koibl_desc_queue){ cq->eva, (uint32_t)cq->cap, (uint32_t)cq->producers, 1 };
    }
    for (int i = 0; i < g->n_stages; i++) {
        koibl_stage *s = g->stages[order[i]];
        s->state_eva = alloc(KOIBL_INST_INFO_BYTES + (s->state_bytes ? s->state_bytes : 4), 128) + KOIBL_INST_INFO_BYTES;
        window_write(s->state_eva - KOIBL_INST_INFO_BYTES, &s->info, sizeof s->info);   // koibl_state()[-1]
        koibl_desc_stage *ds = &dsv[i];
        ds->kind = (uint32_t)s->kind;
        ds->state = s->state_eva;
        ds->n_in = s->n_in;
        ds->n_out = s->n_out;
        for (int k = 0; k < s->n_in; k++) ds->in[k] = s->in[k]->idx;
        for (int k = 0; k < s->n_out; k++) { ds->out[k] = s->out[k]->idx; ds->bound[k] = s->bound[k]; }
        ds->batch = s->batch;
        ds->tiles = KOIBL__TILES_WORD(s->tiles);
        window_write(s->state_eva, s->init, s->state_bytes);
        if (s->coro) {                     // its koibl_coro (sp 0: not started); tile 0 gives it its stack
            koibl_coro c = { .state = s->state_eva };
            ds->coro = alloc(KOIBL_CORO_BYTES, 32);
            window_write(ds->coro, &c, sizeof c);
            if (!d.stack_heap) {
                d.stack_heap_bytes = koibl__stack_heap_bytes(opts);
                d.stack_heap = alloc(d.stack_heap_bytes, 128);
            }
        }
    }
    window_write(d.q, dq, sizeof *dq * g->n_queues);
    window_write(d.s, dsv, sizeof *dsv * g->n_stages);
    free(dq);
    free(dsv);
    if (heap > HEAP_END) { fail(g, "the graph doesn't fit in the koibl heap (64 MB)"); st->error = (uint32_t)-1; return 0; }
    window_write(desc_eva, &d, sizeof d);
    koibl_bp_fence();
    return desc_eva;
}

// Launch: descriptor address to every tile, then the sequence number.
static uint32_t bp_launch(uint32_t desc_eva) {
    uint32_t seq = ++run_seq;
    for (int t = 0; t < KOIBL_TILES; t++) koibl_bp_store(t & 1, t >> 1, MB(KOIBL_MB_DESC), desc_eva);
    for (int t = 0; t < KOIBL_TILES; t++) koibl_bp_store(t & 1, t >> 1, MB(KOIBL_MB_GO), seq);
    return seq;
}

static int bp_ended(uint32_t seq) { return koibl_bp_load(0, 0, MB(KOIBL_MB_DONE)) == seq; }

static void bp_collect(uint32_t desc_eva, koibl_run_stats *st) {
    st->error = koibl_bp_load(0, 0, MB(KOIBL_MB_ERROR));
    st->steps = *koibl_bp_dram_ptr(desc_eva + __builtin_offsetof(koibl_desc, steps));
    if (st->error == KOIBL_ERR_STACKS)
        koibl__report_stacks(*koibl_bp_dram_ptr(desc_eva + __builtin_offsetof(koibl_desc, stack_need)),
                             *koibl_bp_dram_ptr(desc_eva + __builtin_offsetof(koibl_desc, stack_heap_bytes)));
}

koibl_run_stats koibl_run(koibl_graph *g, koibl_run_opts opts) {
    if (g->has_host) return koibl_wait(koibl_start(g, opts));
    koibl_run_stats st = { 0 };
    heap = HEAP_BASE;
    uint32_t desc_eva = bp_layout(g, opts, &st);
    if (!desc_eva) return st;
    uint64_t c0 = koibl_bp_cycles();
    uint32_t seq = bp_launch(desc_eva);
    while (!bp_ended(seq)) {
        uint64_t t = koibl_bp_cycles();
        while (koibl_bp_cycles() - t < 256) { }
    }
    st.cycles = koibl_bp_cycles() - c0;
    bp_collect(desc_eva, &st);
    return st;
}

/* ------------------------------------------------------------ the host stage */

// Host queues' rings in the koibl heap, through the vcache window (coherent
// with the tiles: koibl_bp_dram_ptr).
static uint32_t bp_op_load(void *rt, uintptr_t a) { (void)rt; return *koibl_bp_dram_ptr((uint32_t)a); }
static void bp_op_store(void *rt, uintptr_t a, uint32_t v) { (void)rt; *koibl_bp_dram_ptr((uint32_t)a) = v; }
static void bp_op_write(void *rt, uintptr_t a, const uint32_t *src, uint32_t n) { (void)rt; koibl_bp_dram_write((uint32_t)a, src, n); }
static void bp_op_read(void *rt, uintptr_t a, uint32_t *dst, uint32_t n) { (void)rt; koibl_bp_dram_read((uint32_t)a, dst, n); }
static void bp_op_fence(void *rt) { (void)rt; koibl_bp_fence(); }
static const koibl__ring_ops bp_ops = { bp_op_load, bp_op_store, bp_op_write, bp_op_read, bp_op_fence };

static uint32_t bp_ring_new(koibl_queue *q, int fed, uint32_t words, int *cell) {
    (void)q; (void)fed;
    *cell = 0;
    uint32_t r = alloc(KOIBL__RING_STATE(0, words) + KOIBL_SPSC_BYTES, 128);
    static const uint32_t zero[8];
    window_write(r, zero, sizeof zero);
    const koibl_spsc st = { .ring = r, .size = words };   // the tiles' (KOIBL__RING_STATE)
    window_write(KOIBL__RING_STATE(r, words), &st, sizeof st);
    return r;
}

typedef struct { uint32_t desc_eva, seq; uint64_t c0; } bp_run;

static int bp_advance(struct koibl__sess *S, int waiting) {
    bp_run *r = S->rt;
    if (bp_ended(r->seq)) return 1;
    if (waiting) {
        uint64_t t = koibl_bp_cycles();
        while (koibl_bp_cycles() - t < 64) { }
    }
    return 0;
}

static koibl_run_stats bp_sess_finish(struct koibl__sess *S) {
    bp_run *r = S->rt;
    koibl_run_stats st = { 0 };
    st.cycles = koibl_bp_cycles() - r->c0;
    bp_collect(r->desc_eva, &st);
    free(r);
    koibl__dev_teardown(S);
    return st;
}

koibl_io *koibl_start(koibl_graph *g, koibl_run_opts opts) {
    struct koibl__sess *S = koibl__sess_new(g);
    if (!koibl__check(g)) koibl__abort();
    heap = HEAP_BASE;
    koibl__dev_setup(S, bp_ring_new);
    S->ops = &bp_ops;
    koibl_run_stats st = { 0 };
    bp_run *r = calloc(1, sizeof *r);
    r->desc_eva = bp_layout(g, opts, &st);
    if (!r->desc_eva) koibl__abort();
    r->c0 = koibl_bp_cycles();
    r->seq = bp_launch(r->desc_eva);
    S->rt = r;
    S->advance = bp_advance;
    S->finish = bp_sess_finish;
    return &S->io;
}

void koibl_state_read(koibl_stage *s, void *dst, uint32_t bytes) {
    if (s->g->ran_on_host) { memcpy(dst, s->host_state, bytes); return; }
    uint32_t words = (bytes + 3) / 4, tmp;
    uint8_t *d = dst;
    for (uint32_t i = 0; i < words; i++) {
        tmp = *koibl_bp_dram_ptr(s->state_eva + 4 * i);
        uint32_t n = bytes - 4 * i < 4 ? bytes - 4 * i : 4;
        memcpy(d + 4 * i, &tmp, n);
    }
}

uint32_t koibl__hq_hwm(struct koibl_hq *hq);
uint32_t koibl_queue_hwm(koibl_queue *q) {
    if (q->g->ran_on_host) return koibl__hq_hwm(q->hq);
    return *koibl_bp_dram_ptr(q->eva + KOIBL_MPMC_HWM_OFFSET);
}

void koibl_stop(void) {
    for (int t = 0; t < KOIBL_TILES; t++) koibl_bp_store(t & 1, t >> 1, MB(KOIBL_MB_GO), (uint32_t)-1);
}

void koibl_print(const char *s) { koibl_bp_puts(s); }
void koibl_print_u(uint64_t v) { koibl_bp_putu(v); }
void koibl_print_fix(uint64_t v, uint64_t d) { koibl_bp_putfix(v, d ? d : 1); }
uint64_t koibl_cycles(void) { return koibl_bp_cycles(); }
void koibl_exit(int code) {
    koibl_stop();
    bp_finish(code ? 1 : 0);
}

// koibl_api on BlackParrot (milestone12.md): one backend, bp, so programs
// read the same as on a hosted platform; there is no choice to make.
struct koibl_api { koibl_options options; };
static struct koibl_api koibl__bp_api;
void koibl_options_init(koibl_options *o) {
    if (o->is_initialized) return;
    o->is_initialized = 1;
    if (!o->run.stack_heap) o->run.stack_heap = KOIBL_STACK_HEAP_DEFAULT;
}
const char *koibl_backend_name(koibl_backend b) {
    return b == koibl_backend_bp ? "bp" : b == koibl_backend_cpu ? "cpu" : b == koibl_backend_hb ? "hb" : "default";
}
int koibl_api_init(koibl_api **api, const koibl_options *o, size_t buffer_len, void *buffer, size_t *required_size) {
    if (required_size) *required_size = sizeof(koibl_api);
    if (o && o->backend != koibl_backend_default && o->backend != koibl_backend_bp) {
        koibl__puts("koibl: BlackParrot has only the bp backend\n");
        return KOIBL_API_NO_BACKEND;
    }
    if (!buffer || buffer_len < sizeof(koibl_api)) return KOIBL_API_NEED_BUFFER;
    koibl_api *a = buffer;
    a->options = o ? *o : (koibl_options){ 0 };
    koibl_options_init(&a->options);
    *api = a;
    return 0;
}
int koibl_api_init_alloc(koibl_api **api, const koibl_options *o) {
    return koibl_api_init(api, o, sizeof koibl__bp_api, &koibl__bp_api, NULL);
}
void koibl_api_deinit(koibl_api *api) { (void)api; }
void koibl_set_api(koibl_api *api) { (void)api; }
koibl_api *koibl_get_api(void) { return &koibl__bp_api; }
koibl_backend koibl_get_backend(void) { return koibl_backend_bp; }

#else /* a hosted platform: the backends (milestone12.md) */
/* ================================================================
 * Hosted: what the backends share (milestone12.md 4.2)
 * ================================================================ */
// Each backend's section defines the host API under its own names
// (koibl__cpu_run, koibl__hb_run, ...); the dispatch at the end defines the
// public names, which call through the current api's ops.
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int koibl__ran_on_host;

// The HammerBlade backend's main (below) runs the program inside a setjmp,
// so koibl_exit and koibl__abort can release the device on their way out.
static jmp_buf koibl__exit_jb;
static int koibl__exit_armed, koibl__exit_code;

#ifdef KOIBL_WITH_HB
#define KOIBL__FLUSH() fflush(stdout)
#else
#define KOIBL__FLUSH() ((void)0)
#endif
void koibl__puts(const char *s) { fputs(s, stdout); KOIBL__FLUSH(); }
void koibl__abort(void) {
    fflush(stdout);
    if (koibl__exit_armed) { koibl__exit_code = 1; longjmp(koibl__exit_jb, 1); }
    exit(1);
}
void koibl_stop(void) {}
void koibl_print(const char *s) { koibl__puts(s); }
void koibl_print_u(uint64_t v) { printf("%llu", (unsigned long long)v); KOIBL__FLUSH(); }
void koibl_print_fix(uint64_t v, uint64_t d) {
    if (!d) d = 1;
    const uint64_t c = (v * 100 + d / 2) / d;    // as koibl_bp_putfix
    printf("%llu.%02llu", (unsigned long long)(c / 100), (unsigned long long)(c % 100));
    KOIBL__FLUSH();
}
void koibl_exit(int code) {
    fflush(stdout);
    if (koibl__exit_armed) { koibl__exit_code = code ? 1 : 0; longjmp(koibl__exit_jb, 1); }
    exit(code ? 1 : 0);
}

// What a backend supplies (milestone12.md 4.2).
typedef struct koibl__backend_ops {
    koibl_backend backend;
    const char *name;
    int (*init)(koibl_api *api);                 // 0: started
    void (*deinit)(koibl_api *api);
    int (*cells)(void);
    koibl_dptr (*alloc_in)(int cell, uint32_t bytes);
    void *(*host_ptr)(koibl_dptr d);
    void (*write)(koibl_dptr d, const void *src, uint32_t bytes);
    void (*read)(void *dst, koibl_dptr d, uint32_t bytes);
    koibl_run_stats (*run)(koibl_graph *g, koibl_run_opts opts);
    koibl_io *(*start)(koibl_graph *g, koibl_run_opts opts);
    void (*state_read)(koibl_stage *s, void *dst, uint32_t bytes);
    uint32_t (*queue_hwm)(koibl_queue *q);
    uint64_t (*cycles)(void);
    int (*cell_tiles)(void);                     // a cell's tiles: x | y << 16
} koibl__backend_ops;

struct koibl_api {
    koibl_options options;
    koibl_backend backend;
    const koibl__backend_ops *ops;
    int allocated;                               // koibl_api_init_alloc's: deinit frees it
};

// This thread's api (koibl_set_api); the CPU backend's workers take their
// run's, since stage code calls koibl_ptr.
static _Thread_local koibl_api *koibl__cur_api;


// (the public prototypes again, under this backend's names)
#define KOIBL__BACKEND_PROTOTYPES \
    int koibl_cells(void); koibl_dptr koibl_alloc_in(int cell, uint32_t bytes); \
    koibl_dptr koibl_alloc(uint32_t bytes); void *koibl__host_ptr(koibl_dptr d); void *koibl_ptr(koibl_dptr d); \
    void koibl_write(koibl_dptr d, const void *src, uint32_t bytes); void koibl_read(void *dst, koibl_dptr d, uint32_t bytes); \
    koibl_run_stats koibl_run(koibl_graph *g, koibl_run_opts opts); koibl_io *koibl_start(koibl_graph *g, koibl_run_opts opts); \
    void koibl_state_read(koibl_stage *s, void *dst, uint32_t bytes); uint32_t koibl_queue_hwm(koibl_queue *q); \
    uint64_t koibl_cycles(void);
/* ================================================================
 * The CPU backend: buffers and koibl_run (milestone3.md 3.2)
 * ================================================================ */
#define koibl_cells       koibl__cpu_cells
#define koibl_alloc_in    koibl__cpu_alloc_in
#define koibl_alloc       koibl__cpu_alloc
#define koibl__host_ptr   koibl__cpu_host_ptr
#define koibl_ptr         koibl__cpu_ptr
#define koibl_write       koibl__cpu_write
#define koibl_read        koibl__cpu_read
#define koibl_run         koibl__cpu_run
#define koibl_start       koibl__cpu_start
#define koibl_state_read  koibl__cpu_state_read
#define koibl_queue_hwm   koibl__cpu_queue_hwm
#define koibl_cycles      koibl__cpu_cycles
#define buffer            cpu_buffer
#define bufs              cpu_bufs
#define n_bufs            cpu_n_bufs
KOIBL__BACKEND_PROTOTYPES
// koibl's host runtime on x86 (docs/planning/milestone3.md 3.2): a koibl
// program built natively runs on the workstation, so stage code can be
// checked (and debugged) before the board. koibl_run is the CPU runtime
// (below: opts.workers threads, the tiles' worker loop and queues);
// koibl_run_host the one-thread scheduler (above). Buffers are host
// memory with made-up device addresses in the board's buffer range.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct { uint32_t d, bytes; uint8_t *host; } buffer;
static buffer bufs[64];
static int n_bufs;
static uint32_t buf_next = 0x88000000u;

int koibl_cells(void) { return 1; }
koibl_dptr koibl_alloc_in(int cell, uint32_t bytes) { (void)cell; return koibl_alloc(bytes); }

koibl_dptr koibl_alloc(uint32_t bytes) {
    uint32_t d = (buf_next + 127u) & ~127u;
    if (n_bufs == 64 || d + bytes > 0x8c000000u) { koibl__puts("koibl_alloc: out of buffer space\n"); koibl__abort(); }
    buf_next = d + bytes;
    bufs[n_bufs++] = (buffer){ d, bytes, calloc(1, bytes ? bytes : 1) };
    return d;
}

void *koibl__host_ptr(koibl_dptr d) {
    for (int i = 0; i < n_bufs; i++)
        if (d >= bufs[i].d && d - bufs[i].d < bufs[i].bytes) return bufs[i].host + (d - bufs[i].d);
    fprintf(stdout, "koibl_ptr: 0x%08x is not a koibl_alloc address\n", d);
    koibl__abort();
}
void *koibl_ptr(koibl_dptr d) { return koibl__host_ptr(d); }
void koibl_write(koibl_dptr d, const void *src, uint32_t bytes) { if (bytes) memcpy(koibl__host_ptr(d), src, bytes); }
void koibl_read(void *dst, koibl_dptr d, uint32_t bytes) { if (bytes) memcpy(dst, koibl__host_ptr(d), bytes); }

// The CPU runtime (below): opts.workers threads; KOIBL_X86_SERIAL=1
// for koibl_run_host instead.
koibl_run_stats koibl_run(koibl_graph *g, koibl_run_opts opts) {
    const char *serial = getenv("KOIBL_X86_SERIAL");
    if (serial && *serial && *serial != '0') { g->ran_cpu = 0; return koibl__run_host(g, opts.bulk); }
    return koibl__run_cpu(g, opts);
}

void koibl_state_read(koibl_stage *s, void *dst, uint32_t bytes) { memcpy(dst, s->host_state, bytes); }

uint32_t koibl__hq_hwm(struct koibl_hq *hq);
uint32_t koibl_queue_hwm(koibl_queue *q) { return q->g->ran_cpu ? q->cpu_hwm : koibl__hq_hwm(q->hq); }

uint64_t koibl_cycles(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;   // nanoseconds on x86
}

/* ================================================================
 * x86: the CPU runtime (bringup.md B27)
 * ================================================================ */
// koibl's CPU runtime: koibl_run on x86 runs a graph on `workers` threads, the
// way the tiles do (the worker loop), so stage code meets the races it
// meets on the board before it gets there. koibl_run_host stays the one-thread
// scheduler, whose fixed order hides them (bringup.md B27).
//
// The queues are the tiles' own: the Q3 mpmc (Queues, above), built
// with KOIBL_CPU, which turns its amoadd, amoswap and fence into compiler
// atomics (the tile primitives). The worker loop follows the tiles' line
// by line: scan the stages downstream first, claim one with an atomic swap, run a step only
// with input (or pending set, or closed inputs to flush), commit what it
// emitted, close the outputs when it returns KOIBL_DONE. An emit takes its
// room, as on the tiles (koibl__emit_wait); a step function's is reserved
// before its step, and a KOIBL_BLOCKED one gives it back.
//
// What it adds for testing:
//   - a watchdog: no step finishes for KOIBL_CPU_TIMEOUT seconds (default 5)
//     and the run stops with error -2 and a dump of every stage and queue
//     (a deadlock, such as a stage that holds work without setting pending);
//   - KOIBL_CPU_WORKERS=N: N threads whatever the program asks for (1..64);
//   - KOIBL_CPU_JITTER=1 (seed KOIBL_CPU_SEED): each scan starts at a random
//     stage and workers yield the CPU at random between steps, so other
//     interleavings come up;
//   - KOIBL_X86_SERIAL=1: koibl_run is koibl_run_host, as before.
//
// Ready masks (milestone14.md P2; the default since P5, as on the tiles;
// KOIBL_CPU_READY=0 is the scan, for A/B):
// Each stage is a bit in a mask word; a word holds one proto's instances in
// one cell (or a cell's koibl_stage_new stages), downstream first. A set bit
// says "maybe runnable": a worker scans the set bits as the scan does the
// stages (claim, step, release); the claim's holder clears the bit after a
// step that made no progress, and sets it again if a test then says it can run.
// The events that make a stage runnable set the bits of the stages they may
// wake: a commit or a close the queue's consumers, credits back (a pop, an
// unreserve, a commit's leftover, a failed reserve) its producers. A stage
// waiting on a word (koibl_yield_on) is polled by idle workers. Worker t is
// tile (t % 2, t / 2 % 2) of a 2x2 cell (fewer threads: each takes several
// tiles), and takes only the words whose tile rectangle holds its tile.
// Stats: cycles are nanoseconds; steps counts steps that made progress.
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define MAX_THREADS 64

// The scheduler unit's C model (milestone15.md H1): the reference for
// rtl/koibl_sched/koibl_sched_unit.sv, whose testbench checks the RTL against
// it, and the x86 runtime's scheduler under KOIBL_CPU_HWSCHED=2 (design B). One unit
// holds the ready bits of the stages pinned to one tile; koibl_hw_op is one
// request (a load, or a store of data) and returns its reply (0 for a store).
// The addresses and their meaning are in the RTL's header.
#define KOIBL_HW_MAX 512                  // ready bits a unit can hold (the RTL: stages_p)
enum {
    KOIBL_HW_TAKE = 0, KOIBL_HW_RELEASE = 1, KOIBL_HW_WAKE = 2, KOIBL_HW_SETUP = 3,
    KOIBL_HW_STAT = 4, KOIBL_HW_DONE = 8, KOIBL_HW_N = 9, KOIBL_HW_WAKE_BITS = 32, KOIBL_HW_READY = 64
};
#define KOIBL_HW_RERUN (1u << 16)
#define KOIBL_HW_FINISHED (1u << 17)
typedef struct {
    int max;                              // its stages_p: 32..KOIBL_HW_MAX, a multiple of 32
    uint32_t ready[KOIBL_HW_MAX / 32];
    uint16_t n, done;
    uint32_t stat[4];                     // takes, empty takes, wakes, reruns
} koibl_hw_unit;

static __attribute__((unused)) void koibl_hw_init(koibl_hw_unit *u, int max) {
    memset(u, 0, sizeof *u);
    u->max = max;
}
static __attribute__((unused)) uint32_t koibl_hw_op(koibl_hw_unit *u, int store, uint32_t addr, uint32_t data) {
    const int words = u->max / 32;
    uint32_t r = 0;
    addr &= 0xff;
    if (!store) {
        if (addr == KOIBL_HW_TAKE) {
            if (u->done == u->n) return 0xfffffffeu;
            for (int w = 0; w < words; w++)
                if (u->ready[w]) {
                    const int b = __builtin_ctz(u->ready[w]);
                    u->ready[w] &= u->ready[w] - 1;
                    u->stat[0]++;
                    return (uint32_t)(w * 32 + b);
                }
            u->stat[1]++;
            return 0xffffffffu;
        }
        if (addr >= KOIBL_HW_STAT && addr < KOIBL_HW_STAT + 4) return u->stat[addr - KOIBL_HW_STAT];
        if (addr >= KOIBL_HW_READY && addr < KOIBL_HW_READY + (uint32_t)words) return u->ready[addr - KOIBL_HW_READY];
        if (addr == KOIBL_HW_DONE) return u->done;
        if (addr == KOIBL_HW_N) return u->n;
        return 0;
    }
    if (addr == KOIBL_HW_RELEASE) {
        const uint32_t j = data & 0xffff;
        if ((data & KOIBL_HW_RERUN) && j < u->n) {
            u->ready[j / 32] |= 1u << (j % 32);
            u->stat[3]++;
        }
        if (data & KOIBL_HW_FINISHED) u->done++;
    } else if (addr == KOIBL_HW_WAKE) {
        const uint32_t lo = data & 0xffff, hi = data >> 16;
        for (uint32_t j = lo; j <= hi && j < (uint32_t)u->max; j++) u->ready[j / 32] |= 1u << (j % 32);
        u->stat[2]++;
    } else if (addr == KOIBL_HW_SETUP) {
        const uint32_t n = data & 0xffff;
        u->n = (uint16_t)(n > (uint32_t)u->max ? (uint32_t)u->max : n);
        u->done = 0;
        memset(u->stat, 0, sizeof u->stat);
        for (int w = 0; w < words; w++)
            u->ready[w] = u->n >= 32 * (w + 1) ? 0xffffffffu : u->n > 32 * w ? (1u << (u->n - 32 * w)) - 1 : 0;
        return 0;
    } else if (addr >= KOIBL_HW_WAKE_BITS && addr < KOIBL_HW_WAKE_BITS + (uint32_t)words) {
        u->ready[addr - KOIBL_HW_WAKE_BITS] |= data;
        u->stat[2]++;
    }
    for (int w = 0; w < words; w++)       // never a bit at or above n
        u->ready[w] &= u->n >= 32 * (w + 1) ? 0xffffffffu : u->n > 32 * w ? (1u << (u->n - 32 * w)) - 1 : 0;
    return r;
}

typedef struct {
    volatile int claim;    int _p0[15];   // own cache lines, as the tiles' own DRAM lines
    volatile int running;                 // KOIBL_CPU_HWSCHED=1: tiles in a step of it (1 at most)
    volatile int done;     int _p1[15];
    volatile int pending;  int _p2[15];
    const volatile int32_t *volatile watch;   // pending KOIBL__WAIT_WORD (koibl_yield_on)
    volatile int32_t seen;
    koibl_stage *s;
    koibl_status (*step)(void *, koibl_io *);
    int n_in, n_out, batch;
    int coro;                             // a blocking stage
    koibl_mpmc *in[KOIBL_STAGE_IO], *out[KOIBL_STAGE_IO];
    int bound[KOIBL_STAGE_IO], cap[KOIBL_STAGE_IO];
    int need[KOIBL_STAGE_IO], share;      // the least room a step starts with; each output's part of the buffer
    int word, bit;                        // its ready bit (KOIBL_CPU_READY)
    int tmask;                            // the tiles of the 2x2 cell that may run it (bit y * 2 + x)
    int takes, empty, ep[4];              // KOIBL_CPU_READY=3: bits taken, of them no step (racy counts)
    struct cwake *iw[KOIBL_STAGE_IO], *ow[KOIBL_STAGE_IO];   // its queues' wake lists
} cstage;

// A queue's wake lists: the words and bits of its consumers and producers,
// and the least its producers need to run, the smallest and the largest.
typedef struct cwake { int n_c, n_p, min_need, max_need, batch; int *cw, *cb, *pw, *pb; } cwake;

typedef struct {
    int n, bulk, jitter, buf_words;
    cstage *st;                           // n, downstream first
    koibl_mpmc **q;                       // the graph's queues
    volatile int done_count;   int _p0[15];
    volatile int steps;        int _p1[15];
    volatile int stop;         int _p2[15];
    uint64_t end_ns;                      // when the last stage finished
    volatile uint64_t *host_moved;        // the host stage's ring traffic: progress too
    int threads, timeout;
    uint32_t error;                       // -2: the watchdog stopped the run
    uint64_t c0;
    pthread_t dog;
    koibl_api *api;                       // the workers' current api
    int ready, n_words;                   // KOIBL_CPU_READY: the masks
    volatile int *mask;                   // word w at mask[w * 16] (its own cache line)
    koibl_rect *wrect;                    // per word: its tiles (w 0: all)
    int *wst;                             // per word: 32 stage indexes (in st)
    cwake *qw;                            // per queue
    int n_qw;
    int scan_stats;                       // KOIBL_CPU_SCAN_STATS=1: the scan's claims, likewise
    volatile int takes, empty_takes, spurious;      // bits taken; of them, no step made (KOIBL_CPU_READY=2 prints them)
    // KOIBL_CPU_HWSCHED (milestone15.md): the scheduler units' protocols in
    // place of the masks' loop. Every stage gets a home tile of the 2x2 cell
    // (koibl__pin's rule) and a slot there, downstream first; the masks' wake
    // lists address the homes' slots.
    //   1: design C (§4.0): home words in memory, taken with atomics, and
    //      stolen by other tiles;
    //   2: design B (§3.2): koibl_hw_op's unit per tile, pinned.
    int hw;
    int *ust;                             // per tile: n stage indexes (in st), by slot
    int *wunit, *wbase;                   // per word: its home tile, and its first slot there
    koibl_hw_unit unit[4];                // design B
    pthread_mutex_t ulock[4];             // a unit takes one request at a time
    // design C: tile t's ready words at hc[t * 2 * hl], its running words at
    // hc[t * 2 * hl + hl]; allow[(me * 4 + t) * hl + w]: the stages of t's word
    // w that tile me may run; summary bit t: t's home words may hold work
    uint32_t *hc, *allow;
    int hl, hwords[4];
    volatile uint32_t summary;  int _p3[15];
    volatile int h_takes, h_steals, h_lost, h_gave, h_empty, h_twice;   // KOIBL_CPU_READY=2 prints them
} crt;

// at: where the worker is, for the watchdog's report: -1 scanning, else
// stage * 8 + AT_STEP, AT_POP (in koibl_pop), AT_COMMIT.
enum { AT_STEP = 1, AT_POP = 2, AT_COMMIT = 3 };
typedef struct { crt *r; int id; uint64_t rng; pthread_t th; volatile int at; int *elig, *wtile, n_elig, tmask; } cworker;
static _Thread_local cworker *self;

// Ready masks (KOIBL_CPU_READY): set bits b of the listed words.
static uint32_t cpu_hw(crt *r, int u, int store, uint32_t addr, uint32_t data) {
    pthread_mutex_lock(&r->ulock[u]);
    const uint32_t v = koibl_hw_op(&r->unit[u], store, addr, data);
    pthread_mutex_unlock(&r->ulock[u]);
    return v;
}
// KOIBL_CPU_HWSCHED: bits b of word wd, in its home (its slots from wbase on)
static void cpu_hw_wake(crt *r, int wd, uint32_t b) {
    const int u = r->wunit[wd], base = r->wbase[wd];
    const uint64_t v = (uint64_t)b << (base % 32);
    if (r->hw == 1) {                     // design C: amoor on the home's ready words, then the summary
        uint32_t *hr = &r->hc[u * 2 * r->hl + base / 32];
        if ((uint32_t)v) __atomic_fetch_or(&hr[0], (uint32_t)v, __ATOMIC_SEQ_CST);
        if ((uint32_t)(v >> 32)) __atomic_fetch_or(&hr[1], (uint32_t)(v >> 32), __ATOMIC_SEQ_CST);
        __atomic_fetch_or(&r->summary, 1u << u, __ATOMIC_SEQ_CST);
        return;
    }
    if ((uint32_t)v) cpu_hw(r, u, 1, KOIBL_HW_WAKE_BITS + (uint32_t)(base / 32), (uint32_t)v);
    if ((uint32_t)(v >> 32)) cpu_hw(r, u, 1, KOIBL_HW_WAKE_BITS + (uint32_t)(base / 32) + 1, (uint32_t)(v >> 32));
}
static void cpu_wake(crt *r, int n, const int *wd, const int *b) {
    if (r->hw) { for (int k = 0; k < n; k++) cpu_hw_wake(r, wd[k], (uint32_t)b[k]); return; }
    for (int k = 0; k < n; k++) {
        volatile int *m = &r->mask[wd[k] * 16];
        if ((*m & b[k]) != b[k]) koibl_amoor(m, b[k]);
    }
}
// After a close of q, or a commit that found it empty (ready <= 0 before:
// pops in flight take ready below 0): its consumers may run.
static void cpu_wake_c(crt *r, cwake *x) { if (r->ready) cpu_wake(r, x->n_c, x->cw, x->cb); }
// ready went from old to old + n: did it reach the consumers' batch (Q2)? A
// partial batch waits for an idle worker. Bulk: only the close wakes.
static void cpu_wake_ready(crt *r, cwake *x, int old, int n) {
    if (r->ready && old < x->batch && old + n >= x->batch && !r->bulk) cpu_wake_c(r, x);
}
// Credits went from oc to oc + n on q: its producers may run if that
// gave one of them what it needs.
static void cpu_wake_p(crt *r, cwake *x, int oc, int n) {
    if (r->ready && n > 0 && oc < x->max_need && oc + n >= x->min_need) cpu_wake(r, x->n_p, x->pw, x->pb);
}
static void cpu_arm(crt *r, cstage *c) {
    if (r->hw) { cpu_hw_wake(r, c->word, 1u << c->bit); return; }
    volatile int *m = &r->mask[c->word * 16];
    if (!(*m >> c->bit & 1)) koibl_amoor(m, 1 << c->bit);
}

static uint64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

static uint64_t rnd(uint64_t *s) {     // xorshift64*
    *s ^= *s >> 12; *s ^= *s << 25; *s ^= *s >> 27;
    return *s * 0x2545f4914f6cdd1dull;
}

static int cpu_pop(struct koibl_hio *h, int i, int *out, int max) {
    cstage *c = h->rt;
    if (max <= 0) return 0;
    const int at = self->at;
    self->at = (at & ~7) | AT_POP;
    koibl_mpmc *q = c->in[i];
    int oc, orr;
    const int n = koibl_mpmc_try_pop_w(q, out, max, &oc, &orr);
    if (self->r->ready) {
        if (n > 0) cpu_wake_p(self->r, c->iw[i], oc, n);
        // it gave back what it over-claimed: ready may have come up from 0
        if (n < max && orr < (1 << 30)) cpu_wake_ready(self->r, c->iw[i], orr, max - n);
    }
    self->at = at;
    return n;
}

// koibl_close: commit what o holds, then close it.
static void cpu_close(struct koibl_hio *h, int o) {
    cstage *c = h->rt;
    if (h->held >> o & 1) {
        int orr, oc;
        koibl_mpmc_commit_w(c->out[o], h->buf[o], h->count[o], h->room[o], c->cap[o], &orr, &oc);
        h->held &= ~(1 << o);
        cpu_wake_p(self->r, c->ow[o], oc, h->room[o] - h->count[o]);
    }
    koibl_fence();
    koibl_amoadd(&c->out[o]->open, -1);
    cpu_wake_c(self->r, c->ow[o]);
}

// Room on output o for a step, or the rest of one: up to b items, need at least.
static int cpu_take(crt *r, struct koibl_hio *h, int o, int b, int need) {
    cstage *c = h->rt;
    int oc = 0;
    const int n = h->room[o] = koibl_mpmc_take_w(c->out[o], b, need, &oc);
    if (n < b) cpu_wake_p(r, c->ow[o], oc, b - n);   // what it gave back
    return n;
}

// No room on output o (a blocking stage): commit what it has there, then take
// room again. Its step starts with none, as on the tiles (koibl__emit_wait).
static int cpu_refill(struct koibl_hio *h, int o, int n) {
    cstage *c = h->rt;
    if (h->held >> o & 1) {
        int orr, oc;
        koibl_mpmc_commit_w(c->out[o], h->buf[o], h->count[o], h->room[o], c->cap[o], &orr, &oc);
        if (h->count[o]) cpu_wake_ready(self->r, c->ow[o], orr, h->count[o]);
        cpu_wake_p(self->r, c->ow[o], oc, h->room[o] - h->count[o]);   // the leftover
    }
    h->count[o] = 0;
    h->held |= 1 << o;
    if (cpu_take(self->r, h, o, n > c->bound[o] ? n : c->bound[o], n)) return 1;
    h->held &= ~(1 << o);
    return 0;
}

// Input i: 0 open, 1 closed with items left, 2 closed and empty (every
// committed item claimed: the tiles' closed_pop).
static int cpu_avail(struct koibl_hio *h, int i) {
    cstage *c = h->rt;
    koibl_mpmc *q = c->in[i];
    if (q->open) return 0;
    return q->head == q->tail ? 2 : 1;
}

// the worker loop's has_work: can c run now? Sets *final.
static int has_work(crt *r, cstage *c, int *final, int want) {
    *final = 0;
    const int p = c->pending;
    if (p == KOIBL__WAIT_WORD) return *c->watch != c->seen;
    if (p >= KOIBL__ROOM) return c->out[KOIBL__ROOM_O(p)]->credits >= KOIBL__ROOM_N(p);
    if (c->n_in == 0 || p == 1) return 1;
    if (p >= 2 && !r->bulk) {             // a blocking stage waits on input p - 2
        koibl_mpmc *q = c->in[p - 2];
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
    if (c->coro) return 1;                     // has_work looked at the output it waits for
    const int cl = c->s->closed;
    for (int o = 0; o < c->n_out; o++)
        if (!(cl >> o & 1) && c->out[o]->credits < c->need[o]) return 0;
    return 1;
}

static void finish_stage(crt *r, cstage *c) {
    koibl_fence();
    const int cl = c->s->closed;
    for (int o = 0; o < c->n_out; o++)
        if (!(cl >> o & 1)) { koibl_amoadd(&c->out[o]->open, -1); cpu_wake_c(r, c->ow[o]); }
    c->done = 1;
    koibl_fence();
    if (koibl_amoadd(&r->done_count, 1) == r->n - 1) r->end_ns = now_ns();
}

static int try_step(crt *r, cstage *c, int *buf, cworker *w) {
    int final;
    if (!has_work(r, c, &final, 1)) return 0;
    // a blocking stage keeps one koibl_io for its whole life (koibl__coro_resume)
    struct koibl_hio local, *h = c->coro ? &c->s->co_hio : &local;
    memset(h, 0, sizeof *h);
    h->s = c->s; h->pop = cpu_pop; h->avail = cpu_avail; h->refill = cpu_refill; h->close = cpu_close; h->rt = c;
    const int cl = c->s->closed;               // closed outputs: no room for a step function
    h->held = c->coro ? 0 : ((1 << c->n_out) - 1) & ~cl;
    int o, used = 0;
    for (o = 0; o < c->n_out; o++) {
        h->buf[o] = buf + used;
        used += c->share;
        if (!c->coro && !(cl >> o & 1) && !cpu_take(r, h, o, c->bound[o], c->need[o])) break;
    }
    if (o < c->n_out) {
        while (o-- > 0)
            if (!(cl >> o & 1)) cpu_wake_p(r, c->ow[o], koibl_mpmc_unreserve(c->out[o], h->room[o]), h->room[o]);
        return 0;
    }
    if (r->jitter && (rnd(&w->rng) & 7) == 0) sched_yield();
    w->at = (int)(c - r->st) * 8 + AT_STEP;
    koibl_status st;
    int pending;
    if (c->coro) {
        c->s->co_io = (koibl_io){ .final = final, .h = h, .coro = 1, .gen = c->s->co_io.gen };
        st = koibl__coro_resume(c->s);
        pending = c->s->co_io.pending;
        if (pending == KOIBL__WAIT_WORD) { c->watch = c->s->co_io.watch; c->seen = c->s->co_io.seen; }
    } else {
        koibl_io io = { .final = final, .pending = 0, .h = h };
        st = c->step(c->s->host_state, &io);
        pending = io.pending;
        if (pending == KOIBL__WAIT_WORD) { c->watch = io.watch; c->seen = io.seen; }   // a step waits on a word (send, recv)
    }
    w->at = (int)(c - r->st) * 8 + AT_COMMIT;
    if (st == KOIBL_BLOCKED) {
        for (o = 0; o < c->n_out; o++)
            if (h->held >> o & 1) cpu_wake_p(r, c->ow[o], koibl_mpmc_unreserve(c->out[o], h->room[o]), h->room[o]);
        if (c->coro || pending == KOIBL__WAIT_WORD || c->pending == KOIBL__WAIT_WORD) c->pending = pending;
        w->at = -1;
        return 0;
    }
    c->pending = pending;
    for (o = 0; o < c->n_out; o++)
        if (h->held >> o & 1) {
            int orr, oc;
            koibl_mpmc_commit_w(c->out[o], h->buf[o], h->count[o], h->room[o], c->cap[o], &orr, &oc);
            if (h->count[o]) cpu_wake_ready(r, c->ow[o], orr, h->count[o]);
            cpu_wake_p(r, c->ow[o], oc, h->room[o] - h->count[o]);
        }
    if (st == KOIBL_DONE) finish_stage(r, c);
    koibl_amoadd(&r->steps, 1);
    w->at = -1;
    return 1;
}

// Can c run now (the ready masks' test, after a release)?
static int cpu_runnable(crt *r, cstage *c) {
    int final;
    return !c->done && has_room(c) && has_work(r, c, &final, 1);
}

// The worker loop on ready masks, as the tiles': a scan over the set bits.
// A bit says "maybe runnable" and stays set while the stage runs; the claim
// keeps two workers off one stage. Only the claim's holder clears a bit,
// after a step that made no progress (an amoadd, exact: a bit read set after
// the claim stays set until then, since wakers only set bits), and then tests
// the stage again: a wake-up between the step and the clear shows there.
static void worker_ready(cworker *w, int *buf) {
    crt *r = w->r;
    int idle = 0;
    while (r->done_count < r->n && !r->stop) {
        int ran = 0, claimed = 0;
        const int nw = w->n_elig;
        const int start = r->jitter && nw ? (int)(rnd(&w->rng) % (uint64_t)nw) : 0;
        for (int k = 0; k < nw && !ran; k++) {
            const int wd = w->elig[(start + k) % nw];
            volatile int *m = &r->mask[wd * 16];
            unsigned v = (unsigned)*m;
            // under jitter, the bits from a random one on
            const unsigned rot = r->jitter ? (unsigned)(rnd(&w->rng) & 31) : 0;
            v = rot ? (v >> rot | v << (32 - rot)) : v;
            while (v && !ran) {
                const int b = (int)((__builtin_ctz(v) + rot) & 31);
                v &= v - 1;
                cstage *c = &r->st[r->wst[wd * 32 + b]];
                if (c->claim || koibl_amoswap(&c->claim, 1)) continue;   // another worker has it
                claimed = 1;
                koibl__tile_xy = w->wtile[(start + k) % nw];
                const int p0 = c->pending;
                if (!c->done) ran = try_step(r, c, buf, w);
                // It no longer waits on a word. v may be from before another worker
                // cleared its bit for that wait, and nobody else sets it then.
                if (p0 == KOIBL__WAIT_WORD && c->pending != p0) cpu_arm(r, c);
                if (!ran) {
                    if (r->ready > 2) c->ep[p0 == KOIBL__WAIT_WORD ? 3 : p0 >= KOIBL__ROOM ? 1 : p0 >= 2 ? 2 : p0]++;
                    if (!cpu_runnable(r, c) && (unsigned)*m >> b & 1u) {   // runnable by its own state: the bit stays
                        koibl_amoadd(m, -(1 << b));
                        koibl_fence();
                        if (cpu_runnable(r, c)) cpu_arm(r, c);
                    }
                }
                if (r->ready > 1) { koibl_amoadd(&r->takes, 1); if (!ran) koibl_amoadd(&r->empty_takes, 1); }
                if (r->ready > 2) { c->takes++; c->empty += !ran; }
                koibl_fence();
                c->claim = 0;
            }
        }
        if (!ran)                             // idle: the stages waiting on a word, and partial batches (Q2)
            for (int i = 0; i < r->n; i++) {
                cstage *c = &r->st[i];
                if (c->done) continue;
                if (c->pending == KOIBL__WAIT_WORD ? *c->watch != c->seen : c->batch > 1 && cpu_runnable(r, c)) cpu_arm(r, c);
            }
        (void)claimed;
        if (ran) idle = 0;
        else if (++idle >= 16) { sched_yield(); idle = 0; }
        if (r->jitter && ran && (rnd(&w->rng) & 15) == 0) sched_yield();
    }
}

// The worker loop on the scheduler units (KOIBL_CPU_HWSCHED=2, design B), as a tile's
// core would run it: take the lowest ready bit of its unit (the unit clears
// it), step the stage, release it: rerun if the step made progress or the
// stage can run by its own state, finished once it is done. A wake while the
// stage runs sets its bit again, so a release never clears one, and no
// wake-up is lost between the step and the release. More threads than
// tiles share a unit: the claim keeps two of them off one stage (a tile's
// core is alone on its unit).
static void worker_hw(cworker *w, int *buf) {
    crt *r = w->r;
    int units[4], tiles[4], nu = 0, idle = 0;
    for (int i = 0; i < 4; i++)
        if (w->tmask >> i & 1) { units[nu] = i; tiles[nu++] = (i % 2) | (i / 2) << 16; }
    while (r->done_count < r->n && !r->stop) {
        int ran = 0;
        const int start = r->jitter && nu ? (int)(rnd(&w->rng) % (uint64_t)nu) : 0;
        for (int k = 0; k < nu && !ran; k++) {
            const int u = units[(start + k) % nu];
            const uint32_t j = cpu_hw(r, u, 0, KOIBL_HW_TAKE, 0);
            if (j >= 0xfffffffeu) continue;   // none ready, or all its stages finished
            cstage *c = &r->st[r->ust[u * r->n + (int)j]];
            if (c->claim || koibl_amoswap(&c->claim, 1)) {   // another thread on this unit runs it
                cpu_hw(r, u, 1, KOIBL_HW_RELEASE, j | KOIBL_HW_RERUN);
                continue;
            }
            koibl__tile_xy = tiles[(start + k) % nu];
            const int was_done = c->done;
            if (!was_done) ran = try_step(r, c, buf, w);
            const int fin = !was_done && c->done;
            const int rerun = !c->done && (ran || cpu_runnable(r, c));
            if (r->ready > 1) { koibl_amoadd(&r->takes, 1); if (!ran) koibl_amoadd(&r->empty_takes, 1); }
            koibl_fence();
            c->claim = 0;
            cpu_hw(r, u, 1, KOIBL_HW_RELEASE, j | (rerun ? KOIBL_HW_RERUN : 0) | (fin ? KOIBL_HW_FINISHED : 0));
        }
        if (!ran)                             // idle: the stages waiting on a word, and partial batches (Q2)
            for (int i = 0; i < r->n; i++) {
                cstage *c = &r->st[i];
                if (c->done) continue;
                if (c->pending == KOIBL__WAIT_WORD ? *c->watch != c->seen : c->batch > 1 && cpu_runnable(r, c)) cpu_arm(r, c);
            }
        if (ran) idle = 0;
        else if (++idle >= 16) { sched_yield(); idle = 0; }
        if (r->jitter && ran && (rnd(&w->rng) & 15) == 0) sched_yield();
    }
}

// Design C (KOIBL_CPU_HWSCHED=1, milestone15.md §4.0): what a tile's unit
// does for a take, over tile v's home words, for tile me. A candidate is
// ready, not running, and allowed to me; the amoand on the ready word claims
// it, the amoor on the running word marks it running, and a running bit
// already set (the stage runs elsewhere, and a wake set its ready bit) gives
// the ready bit back. Returns the slot, or -1.
static int hwc_take_from(crt *r, cworker *w, int me, int v) {
    uint32_t *hr = &r->hc[v * 2 * r->hl], *hn = hr + r->hl;
    const uint32_t *al = &r->allow[(me * 4 + v) * r->hl];
    for (int k = 0; k < r->hwords[v]; k++) {
        uint32_t cand = __atomic_load_n(&hr[k], __ATOMIC_SEQ_CST) & ~__atomic_load_n(&hn[k], __ATOMIC_SEQ_CST) & al[k];
        while (cand) {
            const uint32_t bit = cand & -cand;
            cand &= cand - 1;
            if (!(__atomic_fetch_and(&hr[k], ~bit, __ATOMIC_SEQ_CST) & bit)) {   // another tile took it
                if (r->ready > 1) koibl_amoadd(&r->h_lost, 1);
                continue;
            }
            if (r->jitter && (rnd(&w->rng) & 7) == 0) sched_yield();   // widen the window between the two atomics
            if (__atomic_fetch_or(&hn[k], bit, __ATOMIC_SEQ_CST) & bit) {   // it runs elsewhere: give the bit back
                __atomic_fetch_or(&hr[k], bit, __ATOMIC_SEQ_CST);
                if (v != me) __atomic_fetch_or(&r->summary, 1u << v, __ATOMIC_SEQ_CST);
                if (r->ready > 1) koibl_amoadd(&r->h_gave, 1);
                continue;
            }
            return k * 32 + __builtin_ctz(bit);
        }
    }
    return -1;
}
static int hwc_any(crt *r, int v) {
    const uint32_t *hr = &r->hc[v * 2 * r->hl], *hn = hr + r->hl;
    for (int k = 0; k < r->hwords[v]; k++)
        if (__atomic_load_n(&hr[k], __ATOMIC_SEQ_CST) & ~__atomic_load_n(&hn[k], __ATOMIC_SEQ_CST)) return 1;
    return 0;
}
// A take for tile me: home first; when home is empty, clear me's summary
// bit, look again (and set it back if a wake came in between), then steal
// from the tiles after me whose summary bit is set. *home gets the tile
// whose words held the stage.
static int hwc_take(crt *r, cworker *w, int me, int *home) {
    int j = hwc_take_from(r, w, me, me);
    if (j >= 0) { *home = me; return j; }
    __atomic_fetch_and(&r->summary, ~(1u << me), __ATOMIC_SEQ_CST);
    if (hwc_any(r, me)) {
        __atomic_fetch_or(&r->summary, 1u << me, __ATOMIC_SEQ_CST);
        if ((j = hwc_take_from(r, w, me, me)) >= 0) { *home = me; return j; }
    }
    const uint32_t sm = __atomic_load_n(&r->summary, __ATOMIC_SEQ_CST);
    for (int d = 1; d < 4; d++) {
        const int v = (me + d) % 4;
        if (!(sm >> v & 1)) continue;
        if ((j = hwc_take_from(r, w, me, v)) >= 0) { *home = v; return j; }
    }
    return -1;
}
// A release by tile me: rerun sets the ready bit (and, for another tile's
// home, the summary bit: me looks at its own home first on every take) first;
// then the running bit is cleared, always.
static void hwc_release(crt *r, int me, int h, int j, int rerun) {
    uint32_t *hr = &r->hc[h * 2 * r->hl];
    const uint32_t bit = 1u << (j % 32);
    if (rerun) {
        __atomic_fetch_or(&hr[j / 32], bit, __ATOMIC_SEQ_CST);
        if (h != me) __atomic_fetch_or(&r->summary, 1u << h, __ATOMIC_SEQ_CST);
    }
    __atomic_fetch_and(&hr[r->hl + j / 32], ~bit, __ATOMIC_SEQ_CST);
}

// The worker loop on design C: a thread stands for the tiles in its tmask
// (several threads share a tile when there are more than 4); no claim word,
// the protocol alone keeps two tiles off one stage, which `running` checks.
static void worker_hwc(cworker *w, int *buf) {
    crt *r = w->r;
    int tiles[4], nt = 0, idle = 0;
    for (int i = 0; i < 4; i++)
        if (w->tmask >> i & 1) tiles[nt++] = i;
    while (r->done_count < r->n && !r->stop) {
        int ran = 0;
        const int start = r->jitter && nt ? (int)(rnd(&w->rng) % (uint64_t)nt) : 0;
        for (int k = 0; k < nt && !ran; k++) {
            const int me = tiles[(start + k) % nt];
            int h;
            const int j = hwc_take(r, w, me, &h);
            if (j < 0) { if (r->ready > 1) koibl_amoadd(&r->h_empty, 1); continue; }
            cstage *c = &r->st[r->ust[h * r->n + j]];
            if (koibl_amoadd(&c->running, 1) != 0) {   // two tiles in one stage: the protocol failed; don't step it
                if (koibl_amoadd(&r->h_twice, 1) == 0)
                    printf("koibl_run (CPU): FAIL: stage %d on tile %d and another tile at once (design C)\n", c->s->idx, me);
                r->error = (uint32_t)-3;
                r->stop = 1;
                koibl_amoadd(&c->running, -1);
                continue;
            }
            if (r->ready > 1) { koibl_amoadd(&r->h_takes, 1); if (h != me) koibl_amoadd(&r->h_steals, 1); }
            koibl__tile_xy = (me % 2) | (me / 2) << 16;
            if (!c->done) ran = try_step(r, c, buf, w);
            const int rerun = !c->done && (ran || cpu_runnable(r, c));
            if (r->ready > 1) { koibl_amoadd(&r->takes, 1); if (!ran) koibl_amoadd(&r->empty_takes, 1); }
            koibl_amoadd(&c->running, -1);
            hwc_release(r, me, h, j, rerun);
        }
        if (!ran)                             // idle: the stages waiting on a word, and partial batches (Q2)
            for (int i = 0; i < r->n; i++) {
                cstage *c = &r->st[i];
                if (c->done) continue;
                if (c->pending == KOIBL__WAIT_WORD ? *c->watch != c->seen : c->batch > 1 && cpu_runnable(r, c)) cpu_arm(r, c);
            }
        if (ran) idle = 0;
        else if (++idle >= 16) { sched_yield(); idle = 0; }
        if (r->jitter && ran && (rnd(&w->rng) & 15) == 0) sched_yield();
    }
}

static void *worker(void *arg) {
    cworker *w = arg;
    crt *r = w->r;
    self = w;
    koibl__cur_api = r->api;
    w->at = -1;
    int *buf = malloc(sizeof(int) * (size_t)(r->buf_words ? r->buf_words : 1));
    int idle = 0;
    if (r->hw == 1) { worker_hwc(w, buf); free(buf); return NULL; }
    if (r->hw) { worker_hw(w, buf); free(buf); return NULL; }
    if (r->ready) { worker_ready(w, buf); free(buf); return NULL; }
    while (r->done_count < r->n && !r->stop) {
        int ran = 0;
        const int start = r->jitter ? (int)(rnd(&w->rng) % (uint64_t)r->n) : 0;
        for (int pass = 0; pass < 2 && !ran; pass++)
        for (int k = 0; k < r->n && !ran; k++) {
            cstage *c = &r->st[(start + k) % r->n];
            if (c->done || c->claim || !(c->tmask & w->tmask)) continue;
            int final;
            if (!has_room(c) || !has_work(r, c, &final, pass ? 1 : c->batch)) continue;
            if (koibl_amoswap(&c->claim, 1)) continue;
            const int t = __builtin_ctz((unsigned)(c->tmask & w->tmask));
            koibl__tile_xy = (t & 1) | (t >> 1) << 16;
            if (!c->done) ran = try_step(r, c, buf, w);
            if (r->scan_stats) { koibl_amoadd(&r->takes, 1); if (!ran) koibl_amoadd(&r->empty_takes, 1); }
            koibl_fence();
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

static void dump(koibl_graph *g, crt *r, cworker *w, int threads) {
    printf("koibl_run (CPU): no step finished for %d s (deadlock); %d of %d stages done\n",
           env_int("KOIBL_CPU_TIMEOUT", 5), r->done_count, r->n);
    for (int i = 0; i < r->n; i++) {
        cstage *c = &r->st[i];
        printf("  stage %d %-16s done=%d pending=%d", c->s->idx,
               koibl__stage_name(c->s), c->done, c->pending);
        if (r->hw) {
            const int j = r->wbase[c->word] + c->bit;
            const int u = r->wunit[c->word];
            if (r->hw == 1) printf(" home=%d slot=%d(ready %d, running %d)", u, j, r->hc[u * 2 * r->hl + j / 32] >> (j % 32) & 1,
                                   r->hc[u * 2 * r->hl + r->hl + j / 32] >> (j % 32) & 1);
            else printf(" unit=%d slot=%d(%d)", u, j, r->unit[u].ready[j / 32] >> (j % 32) & 1);
        } else if (r->ready) printf(" bit=%d/%d(%d)", c->word, c->bit, r->mask[c->word * 16] >> c->bit & 1);
        printf(" in=[");
        for (int k = 0; k < c->n_in; k++) printf("%sq%d", k ? " " : "", c->s->in[k]->idx);
        printf("] out=[");
        for (int k = 0; k < c->n_out; k++) printf("%sq%d/%d", k ? " " : "", c->s->out[k]->idx, c->bound[k]);
        printf("]\n");
    }
    for (int q = 0; q < g->n_queues; q++) {
        koibl_mpmc *m = r->q[q];
        printf("  q%d cap=%d ready=%d credits=%d open=%d tail=%d head=%d\n", q, m->cap, m->ready,
               m->credits, m->open, m->tail, m->head);
    }
    static const char *const where[] = { "", "in a step", "in koibl_pop", "committing" };
    for (int t = 0; t < threads; t++)
        if (w[t].at >= 0)
            printf("  worker %d: stage %d (%s), %s\n", t, r->st[w[t].at / 8].s->idx,
                   koibl__stage_name(r->st[w[t].at / 8].s), where[w[t].at & 7]);
    fflush(stdout);
}

// The watchdog: no step finishes and the host moves nothing for
// KOIBL_CPU_TIMEOUT seconds, and it stops the run (error -2).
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

// KOIBL_CPU_READY: the mask words (one per proto per cell, downstream
// first, 32 stages a word at most), every bit set, and the wake lists.
static void cpu_ready_setup(koibl_graph *g, crt *r) {
    const int n = r->n;
    int *wkey = malloc(sizeof(int) * 3 * (size_t)(n ? n : 1)), *wn = calloc(n ? n : 1, sizeof(int));
    r->wrect = calloc(n ? n : 1, sizeof *r->wrect);
    r->wst = malloc(sizeof(int) * 32 * (size_t)(n ? n : 1));
    // KOIBL_PIN=1 (milestone15.md H0): each stage's rectangle is one tile
    koibl_rect *rect = calloc((size_t)(n ? n : 1), sizeof *rect);
    for (int i = 0; i < n; i++) rect[i] = r->st[i].s->tiles;
    if (koibl__pin_on() || r->hw) {
        uint32_t *inst = calloc((size_t)(n ? n : 1), sizeof *inst), *ninst = calloc((size_t)(n ? n : 1), sizeof *ninst);
        for (int i = 0; i < n; i++) { inst[i] = r->st[i].s->info.inst; ninst[i] = r->st[i].s->info.n_inst ? r->st[i].s->info.n_inst : 1; }
        koibl_rect *in = calloc((size_t)(n ? n : 1), sizeof *in);
        memcpy(in, rect, sizeof *in * (size_t)n);
        koibl__pin(n, in, inst, ninst, 2, 2, 4, rect);
        free(in); free(inst); free(ninst);
    }
    int nw = 0;
    for (int i = 0; i < n; i++) {
        cstage *c = &r->st[i];
        const koibl_stage *s = c->s;
        const int pk = s->proto ? s->proto->idx : -1;
        int w = 0;
        for (; w < nw; w++)
            if (wkey[3 * w] == pk && wkey[3 * w + 1] == s->cell && wn[w] < 32 &&
                !memcmp(&r->wrect[w], &rect[i], sizeof rect[i])) break;
        if (w == nw) { wkey[3 * w] = pk; wkey[3 * w + 1] = s->cell; r->wrect[w] = rect[i]; nw++; }
        c->word = w; c->bit = wn[w];
        r->wst[w * 32 + wn[w]++] = i;
    }
    r->n_words = nw;
    r->mask = aligned_alloc(64, sizeof(int) * 16 * (size_t)(nw ? nw : 1));
    memset((void *)r->mask, 0, sizeof(int) * 16 * (size_t)(nw ? nw : 1));
    for (int w = 0; w < nw; w++) r->mask[w * 16] = (int)(wn[w] == 32 ? 0xffffffffu : (1u << wn[w]) - 1);
    if (r->hw) {                          // each word's stages, in its home tile, in order
        int used[4] = { 0 };
        r->wunit = malloc(sizeof(int) * 2 * (size_t)(nw ? nw : 1));
        r->wbase = r->wunit + (nw ? nw : 1);
        r->ust = malloc(sizeof(int) * 4 * (size_t)(n ? n : 1));
        for (int w = 0; w < nw; w++) {
            const koibl_rect t = r->wrect[w];
            const int u = t.w <= 0 ? 0 : (t.y % 2) * 2 + t.x % 2;
            r->wunit[w] = u; r->wbase[w] = used[u];
            for (int b = 0; b < wn[w]; b++) r->ust[u * n + used[u]++] = r->wst[w * 32 + b];
        }
        if (r->hw == 2)
            for (int u = 0; u < 4; u++)
                if (used[u] > KOIBL_HW_MAX) { printf("koibl_run (CPU): more than %d stages on one tile's scheduler unit\n", KOIBL_HW_MAX); koibl__abort(); }
        if (r->hw == 1) {                 // design C: every home stage ready, none running; allow from the stages' rectangles
            int mw = 1;
            for (int u = 0; u < 4; u++) { r->hwords[u] = (used[u] + 31) / 32; if (r->hwords[u] > mw) mw = r->hwords[u]; }
            r->hl = (mw + 15) & ~15;
            r->hc = aligned_alloc(64, sizeof(uint32_t) * 8 * (size_t)r->hl);
            r->allow = aligned_alloc(64, sizeof(uint32_t) * 16 * (size_t)r->hl);
            memset(r->hc, 0, sizeof(uint32_t) * 8 * (size_t)r->hl);
            memset(r->allow, 0, sizeof(uint32_t) * 16 * (size_t)r->hl);
            for (int u = 0; u < 4; u++)
                for (int j = 0; j < used[u]; j++) {
                    r->hc[u * 2 * r->hl + j / 32] |= 1u << (j % 32);
                    const cstage *c = &r->st[r->ust[u * n + j]];
                    for (int me = 0; me < 4; me++)
                        if (c->tmask >> me & 1) r->allow[(me * 4 + u) * r->hl + j / 32] |= 1u << (j % 32);
                }
            r->summary = 0xf;
        }
        if (r->hw == 2) for (int u = 0; u < 4; u++) {
            koibl_hw_init(&r->unit[u], KOIBL_HW_MAX);
            pthread_mutex_init(&r->ulock[u], NULL);
            koibl_hw_op(&r->unit[u], 1, KOIBL_HW_SETUP, (uint32_t)used[u]);
        }
    }
    // the wake lists: per queue, its consumers' and producers' (word, bits)
    const int nq = g->n_queues;
    r->qw = calloc(nq ? nq : 1, sizeof *r->qw);
    for (int q = 0; q < nq; q++) {
        cwake *x = &r->qw[q];
        x->cw = calloc(2 * (size_t)(nw ? nw : 1), sizeof(int)); x->cb = x->cw + nw;
        x->pw = calloc(2 * (size_t)(nw ? nw : 1), sizeof(int)); x->pb = x->pw + nw;
        x->min_need = 1 << 30;
        x->batch = 1;
    }
    for (int i = 0; i < n; i++) {
        cstage *c = &r->st[i];
        for (int k = 0; k < c->n_in; k++) {
            cwake *x = &r->qw[c->s->in[k]->idx];
            int j = 0;
            while (j < x->n_c && x->cw[j] != c->word) j++;
            if (j == x->n_c) { x->cw[j] = c->word; x->n_c++; }
            x->cb[j] |= 1 << c->bit;
            if (c->batch > x->batch) x->batch = c->batch;
            c->iw[k] = x;
        }
        for (int k = 0; k < c->n_out; k++) {
            cwake *x = &r->qw[c->s->out[k]->idx];
            int j = 0;
            while (j < x->n_p && x->pw[j] != c->word) j++;
            if (j == x->n_p) { x->pw[j] = c->word; x->n_p++; }
            x->pb[j] |= 1 << c->bit;
            // a blocking stage may wait for one item, or for a group of up to its part of the buffer
            const int most = !c->coro ? c->need[k] : c->share < c->cap[k] ? c->share : c->cap[k];
            if (c->need[k] < x->min_need) x->min_need = c->need[k];
            if (most > x->max_need) x->max_need = most;
            c->ow[k] = x;
        }
    }
    free(wkey); free(wn); free(rect);
}

// The words worker t may take: those whose tile rectangle holds one of its
// tiles (tile i of the 2x2 cell is worker i % threads).
static void cpu_ready_elig(crt *r, cworker *w, int threads) {
    w->elig = malloc(sizeof(int) * 2 * (size_t)(r->n_words ? r->n_words : 1));
    w->wtile = w->elig + (r->n_words ? r->n_words : 1);
    w->n_elig = 0;
    for (int wd = 0; wd < r->n_words; wd++) {
        const koibl_rect t = r->wrect[wd];
        int tile = -1;                        // the first of its tiles in the rectangle
        for (int i = 0; i < 4 && tile < 0; i++) {
            const int x = i % 2, y = i / 2;
            const int mine = threads >= 4 ? w->id % 4 == i : i % threads == w->id;
            if (mine && (t.w <= 0 || (x >= t.x && x < t.x + t.w && y >= t.y && y < t.y + t.h))) tile = x | y << 16;
        }
        if (tile >= 0) { w->wtile[w->n_elig] = tile; w->elig[w->n_elig++] = wd; }
    }
}

static void cpu_ready_free(crt *r, int threads) {
    if (!r->ready) return;
    for (int q = 0; q < r->n_qw; q++) { free(r->qw[q].cw); free(r->qw[q].pw); }
    free(r->qw); free(r->wst); free(r->wrect); free((void *)r->mask);
    if (r->hw) { free(r->wunit); free(r->ust); }
    if (r->hw == 1) { free(r->hc); free(r->allow); }
    if (r->hw == 2) for (int u = 0; u < 4; u++) pthread_mutex_destroy(&r->ulock[u]);
    for (int t = 0; t < threads; t++) { free(cpu_w[t].elig); cpu_w[t].elig = NULL; }
}

// Starts the workers and the watchdog; NULL if the graph doesn't check.
static crt *cpu_start(koibl_graph *g, koibl_run_opts opts) {
    int order[g->n_stages + 1];
    if (!koibl__check(g) || !koibl__order_stages(g, order)) {
        if (!g->error) koibl__fail(g, "the graph has a cycle (R4: no progress guarantee)");
        return NULL;
    }
    int threads = env_int("KOIBL_CPU_WORKERS", opts.workers ? opts.workers : koibl_get_api()->options.cpu_threads);
    if (threads < 1) threads = KOIBL_TILES;
    if (threads > MAX_THREADS) threads = MAX_THREADS;

    crt *r = aligned_alloc(64, sizeof *r);
    memset(r, 0, sizeof *r);
    r->n = g->n_stages;
    r->bulk = opts.bulk;
    r->jitter = env_int("KOIBL_CPU_JITTER", 0);
    r->threads = threads;
    r->timeout = env_int("KOIBL_CPU_TIMEOUT", 5);
    r->api = koibl_get_api();
    r->st = aligned_alloc(64, sizeof(cstage) * (size_t)(g->n_stages ? g->n_stages : 1));
    memset(r->st, 0, sizeof(cstage) * (size_t)(g->n_stages ? g->n_stages : 1));
    r->ready = env_int("KOIBL_CPU_READY", 1);   // the default since milestone14.md P5; 0: the scan
    r->scan_stats = !r->ready && env_int("KOIBL_CPU_SCAN_STATS", 0);
    r->hw = r->ready ? env_int("KOIBL_CPU_HWSCHED", 0) : 0;   // 1: design C, 2: design B
    if (r->hw < 0 || r->hw > 2) r->hw = 0;
    r->q = calloc(g->n_queues ? g->n_queues : 1, sizeof *r->q);
    for (int q = 0; q < g->n_queues; q++) {
        koibl_queue *cq = g->queues[q];
        size_t bytes = (koibl_mpmc_bytes(cq->cap) + 63u) & ~(size_t)63u;
        r->q[q] = aligned_alloc(64, bytes);
        koibl_mpmc_init(r->q[q], cq->cap);
        r->q[q]->open = cq->producers;
    }
    for (int i = 0; i < g->n_stages; i++) {
        koibl_stage *s = g->stages[order[i]];
        cstage *c = &r->st[i];
        koibl__state_new(s);
        s->closed = 0;
        koibl__coro_reset(s);
        c->s = s;
        c->step = koibl__stage_step(s);
        c->coro = s->coro;
        c->n_in = s->n_in; c->n_out = s->n_out;
        c->batch = s->batch > 1 ? s->batch : 1;
        c->tmask = 0;
        for (int t = 0; t < 4; t++) {
            const int x = t % 2, y = t / 2;
            if (s->tiles.w <= 0 || (x >= s->tiles.x && x < s->tiles.x + s->tiles.w && y >= s->tiles.y && y < s->tiles.y + s->tiles.h))
                c->tmask |= 1 << t;
        }
        int used = 0;
        c->share = s->coro ? KOIBL__SHARE(s->n_out) : s->bound[0];   // a stage the run added has one output at most
        for (int k = 0; k < s->n_in; k++) c->in[k] = r->q[s->in[k]->idx];
        for (int k = 0; k < s->n_out; k++) {
            c->out[k] = r->q[s->out[k]->idx];
            c->bound[k] = s->bound[k];
            c->need[k] = s->coro ? 1 : s->bound[k];
            c->cap[k] = s->out[k]->cap;
            used += c->share;
        }
        if (used > r->buf_words) r->buf_words = used;
    }
    if (r->ready) { cpu_ready_setup(g, r); r->n_qw = g->n_queues; }
    g->ran_on_host = 1;
    g->ran_cpu = 1;
    koibl__ran_on_host = 1;
    if (g->sess && !g->sess->waited) r->host_moved = &g->sess->moved;
    koibl_fence();

    const uint64_t seed = (uint64_t)env_int("KOIBL_CPU_SEED", 1);
    r->c0 = now_ns();
    for (int t = 0; t < threads; t++) {
        cpu_w[t] = (cworker){ .r = r, .id = t, .rng = (seed * 0x9e3779b97f4a7c15ull) ^ (uint64_t)(t + 1) * 0xbf58476d1ce4e5b9ull };
        if (!cpu_w[t].rng) cpu_w[t].rng = 1;
        for (int i = 0; i < 4; i++)                // the tiles it stands for
            if (threads >= 4 ? t % 4 == i : i % threads == t) cpu_w[t].tmask |= 1 << i;
        if (r->ready) cpu_ready_elig(r, &cpu_w[t], threads);
        pthread_create(&cpu_w[t].th, NULL, worker, &cpu_w[t]);
    }
    pthread_create(&r->dog, NULL, watchdog, r);
    return r;
}

static int cpu_ended(crt *r) { return r->done_count >= r->n || r->stop; }

// After cpu_ended: joins the threads, and frees the run.
static koibl_run_stats cpu_finish(koibl_graph *g, crt *r) {
    koibl_run_stats st = { 0 };
    const int threads = r->threads;
    cworker *w = cpu_w;
    pthread_join(r->dog, NULL);
    st.error = r->error;
    if (koibl__span_fault && !st.error) st.error = KOIBL_ERR_HANDLE;
    koibl__span_fault = 0;
    // A stopped worker leaves at its next scan; one stuck inside a step or a
    // queue operation never does: report it and give up on the process.
    for (int t = 0; t < threads; t++) {
        if (!st.error) { pthread_join(w[t].th, NULL); continue; }
        struct timespec dl;
        clock_gettime(CLOCK_REALTIME, &dl);
        dl.tv_sec += 2;
        if (pthread_timedjoin_np(w[t].th, NULL, &dl)) {
            dump(g, r, w, threads);
            printf("koibl_run (CPU): worker %d did not stop (stuck in a step or a queue operation)\n", t);
            koibl__abort();
        }
    }
    st.cycles = (st.error || !r->end_ns ? now_ns() : r->end_ns) - r->c0;
    st.steps = (uint32_t)r->steps;
    if (r->ready > 1) printf("koibl_run (CPU): %d steps, %d claims from bits, %d of them no step\n", r->steps, r->takes, r->empty_takes);
    if (r->hw == 1 && r->ready > 1)
        printf("  design C: takes %d, of them steals %d; claims lost %d, given back %d (running elsewhere); empty takes %d\n",
               r->h_takes, r->h_steals, r->h_lost, r->h_gave, r->h_empty);
    if (r->h_twice) printf("koibl_run (CPU): FAIL: a stage ran on two tiles at once (%d times)\n", r->h_twice);
    if (r->hw == 2 && r->ready > 1)
        for (int u = 0; u < 4; u++)
            printf("  unit %d: %u stages, %u finished, takes %u, empty %u, wakes %u, reruns %u\n", u,
                   koibl_hw_op(&r->unit[u], 0, KOIBL_HW_N, 0), koibl_hw_op(&r->unit[u], 0, KOIBL_HW_DONE, 0),
                   koibl_hw_op(&r->unit[u], 0, KOIBL_HW_STAT, 0), koibl_hw_op(&r->unit[u], 0, KOIBL_HW_STAT + 1, 0),
                   koibl_hw_op(&r->unit[u], 0, KOIBL_HW_STAT + 2, 0), koibl_hw_op(&r->unit[u], 0, KOIBL_HW_STAT + 3, 0));
    if (r->scan_stats) printf("koibl_run (CPU): %d steps, %d stages claimed, %d of them no step\n", r->steps, r->takes, r->empty_takes);
    if (r->ready > 2)
        for (int i = 0; i < r->n; i++)
            if (r->st[i].empty) printf("  stage %d %-16s taken %d, no step %d (pending 0 %d, 1 %d, input %d, word %d)\n", r->st[i].s->idx,
                                       koibl__stage_name(r->st[i].s), r->st[i].takes, r->st[i].empty,
                                       r->st[i].ep[0], r->st[i].ep[1], r->st[i].ep[2], r->st[i].ep[3]);
    if (st.error) dump(g, r, w, threads);
    for (int q = 0; q < g->n_queues; q++) {
        g->queues[q]->cpu_hwm = (uint32_t)r->q[q]->hwm;
        free(r->q[q]);
    }
    free(r->q);
    cpu_ready_free(r, threads);
    free(r->st);
    free(r);
    return st;
}

koibl_run_stats koibl__run_cpu(koibl_graph *g, koibl_run_opts opts) {
    if (g->has_host) return koibl_wait(koibl_start(g, opts));
    crt *r = cpu_start(g, opts);
    if (!r) return (koibl_run_stats){ .error = (uint32_t)-1 };
    while (!cpu_ended(r)) {
        struct timespec ts = { 0, 1000000 };       // 1 ms
        nanosleep(&ts, NULL);
    }
    return cpu_finish(g, r);
}

/* ------------------------------------------------------------ the host stage */

static int cpu_advance(struct koibl__sess *S, int waiting) {
    crt *r = S->rt;
    if (cpu_ended(r)) return 1;
    if (waiting) sched_yield();
    return cpu_ended(r);
}

static koibl_run_stats cpu_sess_finish(struct koibl__sess *S) {
    koibl_run_stats st = cpu_finish(S->g, S->rt);
    koibl__hm_teardown(S);
    return st;
}

// koibl_start: the CPU runtime, or koibl_run_host with KOIBL_X86_SERIAL=1.
koibl_io *koibl_start(koibl_graph *g, koibl_run_opts opts) {
    const char *serial = getenv("KOIBL_X86_SERIAL");
    if (serial && *serial && *serial != '0') { g->ran_cpu = 0; return koibl__start_host(g, opts.bulk); }
    struct koibl__sess *S = koibl__sess_new(g);
    if (!koibl__check(g)) koibl__abort();
    koibl__hm_setup(S);
    crt *r = cpu_start(g, opts);
    if (!r) koibl__abort();
    S->rt = r;
    S->advance = cpu_advance;
    S->finish = cpu_sess_finish;
    return &S->io;
}

#undef koibl_cells
#undef koibl_alloc_in
#undef koibl_alloc
#undef koibl__host_ptr
#undef koibl_ptr
#undef koibl_write
#undef koibl_read
#undef koibl_run
#undef koibl_start
#undef koibl_state_read
#undef koibl_queue_hwm
#undef koibl_cycles
#undef buffer
#undef bufs
#undef n_bufs

static int koibl__cpu_cell_tiles(void) { return 2 | 2 << 16; }   // a worker thread t is tile (t % 2, t / 2 % 2)

static const koibl__backend_ops koibl__cpu_ops = {
    koibl_backend_cpu, "cpu", NULL, NULL, koibl__cpu_cells, koibl__cpu_alloc_in, koibl__cpu_host_ptr,
    koibl__cpu_write, koibl__cpu_read, koibl__cpu_run, koibl__cpu_start, koibl__cpu_state_read,
    koibl__cpu_queue_hwm, koibl__cpu_cycles, koibl__cpu_cell_tiles,
};

#ifdef KOIBL_WITH_HB
/* ================================================================
 * The HammerBlade backend: cuda-lite, on the ARM or in simulation (milestone4.md 4.1, milestone9.md)
 * ================================================================ */
#define koibl_cells       koibl__hb_cells
#define koibl_alloc_in    koibl__hb_alloc_in
#define koibl_alloc       koibl__hb_alloc
#define koibl__host_ptr   koibl__hb_host_ptr
#define koibl_ptr         koibl__hb_ptr
#define koibl_write       koibl__hb_write
#define koibl_read        koibl__hb_read
#define koibl_run         koibl__hb_run
#define koibl_start       koibl__hb_start
#define koibl_state_read  koibl__hb_state_read
#define koibl_queue_hwm   koibl__hb_queue_hwm
#define koibl_cycles      koibl__hb_cycles
#define buffer            hb_buffer
#define bufs              hb_bufs
#define n_bufs            hb_n_bufs
KOIBL__BACKEND_PROTOTYPES
// koibl's host runtime for bsg_replicant (docs/planning/milestone4.md 4.1):
// an x86 program drives the simulated multi-cell manycore through cuda-lite.
//
// The program's own main() is compiled as koibl__user_main (koiblcc --hb adds
// -Dmain=koibl__user_main); cuda-lite's declare_program_main calls
// koibl_hb_main, which runs the program and turns koibl_exit into a return.
// The device is opened only if the program's api is hb (koibl__hb_init:
// it loads the kernel on every cell).
//
// Memory: each cell gets one arena in its own DRAM, at a different EVA range
// in every cell, so a koibl_dptr alone says which cell it is in. Cell c's
// arena is the top CELL_BYTES of a (c + 1) * CELL_BYTES allocation.
// The lower half of an arena is for koibl_alloc, the upper half for runs.
// Queues between cells are in tile memory instead (see bridges below).
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <bsg_manycore_regression.h>
#include <bsg_manycore_cuda.h>
#include <bsg_manycore_loader.h>

// A cell's tile group: options.hb_tg_x/y, else -DKOIBL_HB_TG_X/Y, else the
// whole pod (the machine's ROM), set when the device opens.
static int hb_tgx = 1, hb_tgy = 1;
#define KOIBL_HB_WORKERS (hb_tgx * hb_tgy)
#define CELL_BYTES (64u << 20)
#define BUF_BYTES  (CELL_BYTES / 2)
#define MAX_CELLS 16
#define KOIBL_BRIDGE_BYTES (4u * KOIBL_BRIDGE_WORDS)

int koibl__user_main(void);

static hb_mc_device_t dev;
static int hb_open;                     // dev is initialized, the kernel loaded

/* ------------------------------------------------------------ cells */

typedef struct { uint32_t base, buf_next, run_next; } cell_t;
static cell_t cells[MAX_CELLS];
static int n_cells;

static void hb_check(int r, const char *what) {
    if (r != HB_MC_SUCCESS) {
        fprintf(stdout, "koibl/hb: %s failed: %s\n", what, hb_mc_strerror(r));
        koibl__abort();
    }
}

static cell_t *cell(int c) {
    if (c < 0 || c >= n_cells) { fprintf(stdout, "koibl/hb: no cell %d\n", c); koibl__abort(); }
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
static int cell_of(koibl_dptr d) {
    for (int c = 0; c < n_cells; c++)
        if (cells[c].base && d - cells[c].base < CELL_BYTES) return c;
    fprintf(stdout, "koibl/hb: 0x%08x is in no cell's arena\n", d);
    koibl__abort();
}

int koibl_cells(void) { return n_cells; }

/* ------------------------------------------------------------ buffers */

typedef struct { uint32_t d, bytes; void *host; } buffer;
static buffer bufs[256];
static int n_bufs;

koibl_dptr koibl_alloc_in(int c, uint32_t bytes) {
    cell_t *k = cell(c);
    uint32_t d = (k->buf_next + 127u) & ~127u;
    if (n_bufs == 256 || d + bytes > k->base + BUF_BYTES) {
        koibl__puts("koibl_alloc: out of buffer space\n");
        koibl__abort();
    }
    k->buf_next = d + bytes;
    bufs[n_bufs++] = (buffer){ d, bytes, NULL };
    return d;
}
koibl_dptr koibl_alloc(uint32_t bytes) { return koibl_alloc_in(0, bytes); }

static buffer *find(koibl_dptr d) {
    for (int i = 0; i < n_bufs; i++)
        if (d >= bufs[i].d && d - bufs[i].d < bufs[i].bytes) return &bufs[i];
    return NULL;
}

static void dev_write(koibl_dptr d, const void *src, uint32_t bytes) {
    if (bytes) hb_check(hb_mc_device_pod_memcpy_to_device(&dev, cell_of(d), d, src, bytes), "memcpy_to_device");
}
static void dev_read(void *dst, koibl_dptr d, uint32_t bytes) {
    if (bytes) hb_check(hb_mc_device_pod_memcpy_to_host(&dev, cell_of(d), dst, d, bytes), "memcpy_to_host");
}

// koibl_run_host's copy of a buffer, made on first use.
void *koibl__host_ptr(koibl_dptr d) {
    buffer *b = find(d);
    if (!b) { koibl__puts("koibl_ptr: not a koibl_alloc address\n"); koibl__abort(); }
    if (!b->host) {
        b->host = malloc(b->bytes ? b->bytes : 1);
        dev_read(b->host, b->d, b->bytes);
    }
    return (uint8_t *)b->host + (d - b->d);
}
void *koibl_ptr(koibl_dptr d) { return koibl__host_ptr(d); }

void koibl_write(koibl_dptr d, const void *src, uint32_t bytes) {
    buffer *b = find(d);
    if (b && b->host) memcpy((uint8_t *)b->host + (d - b->d), src, bytes);
    dev_write(d, src, bytes);
}

void koibl_read(void *dst, koibl_dptr d, uint32_t bytes) {
    buffer *b = find(d);
    if (koibl__ran_on_host && b && b->host) { memcpy(dst, (uint8_t *)b->host + (d - b->d), bytes); return; }
    dev_read(dst, d, bytes);
}

/* ------------------------------------------------------------ bridges */

// A queue whose producers and consumer are in different cells becomes a
// bridge (the tiles' bridges): in each producer cell p, the producers
// write a queue q_p in p's DRAM, and a send stage moves whole commits into
// an spsc ring in the DMEM of a tile in the consumer's cell C; a recv stage
// in C moves them into q, in C's DRAM. Rings live in koibl_bridge_arena
// (the tiles' main) and are named by global address {01, y[7], x[7], byte[16]}
// (bsg_manycore_arch.h:35-40), which reaches any tile from any cell.
static uint32_t arena_local;            // koibl_bridge_arena's DMEM address

static void tile_xy(int c, int t, int *gx, int *gy) {
    const hb_mc_config_t *cfg = hb_mc_manycore_get_config(dev.mc);
    hb_mc_coordinate_t og = hb_mc_config_pod_vcore_origin(cfg, dev.pods[c].pod_coord);
    *gx = hb_mc_coordinate_get_x(og) + t % hb_tgx;
    *gy = hb_mc_coordinate_get_y(og) + t / hb_tgx;
}

static uint32_t global_addr(int gx, int gy, uint32_t local) {
    return (1u << 30) | ((uint32_t)gy << 23) | ((uint32_t)gx << 16) | (local & 0xffffu);
}
static hb_mc_npa_t global_npa(uint32_t a) {
    return hb_mc_npa_from_x_y((a >> 16) & 0x7f, (a >> 23) & 0x7f, a & 0xffffu);
}

// A run's spsc rings in one cell's tiles: ring r (frames of at most bound[r]
// items) goes to tile r mod KOIBL_HB_WORKERS, and a tile's rings share its
// arena evenly. Fills ring[] and size[] and zeroes the headers; 0 if a tile
// lacks the room for one frame per ring.
#ifdef KOIBL_HWCTX
#define KOIBL__COPY_MOST(cap) KOIBL_BRIDGE_MAX_BATCH    // recv's: what doesn't fit waits beside the queue
#else
#define KOIBL__COPY_MOST(cap) (uint32_t)((cap) < (int)KOIBL_BRIDGE_MAX_BATCH ? (cap) : (int)KOIBL_BRIDGE_MAX_BATCH)
#endif
static int rings_layout(int c, int n, const int *bound, uint32_t *ring, uint32_t *size) {
    for (int t = 0; t < KOIBL_HB_WORKERS && t < n; t++) {
        uint32_t k = 0, maxb = 0;
        for (int r = t; r < n; r += KOIBL_HB_WORKERS) {
            k++;
            if ((uint32_t)bound[r] > maxb) maxb = (uint32_t)bound[r];
        }
        const uint32_t sz = (KOIBL_BRIDGE_WORDS / k - 8u) & ~7u;   // each ring on its own 32-byte lines
        if (sz < maxb + 1u) return 0;
        int gx, gy;
        tile_xy(c, t, &gx, &gy);
        uint32_t off = 0;
        for (int r = t; r < n; r += KOIBL_HB_WORKERS) {
            ring[r] = global_addr(gx, gy, arena_local + 4u * off);
            size[r] = sz;
            uint32_t hdr[8] = { 0 };
            hb_mc_npa_t npa = global_npa(ring[r]);
            hb_check(hb_mc_manycore_write_mem(dev.mc, &npa, hdr, sizeof hdr), "ring header write");
            off += 8u + sz;
        }
    }
    return 1;
}

/* ------------------------------------------------------------ runs */

static uint32_t run_alloc(int c, uint32_t bytes, uint32_t align) {
    cell_t *k = cell(c);
    uint32_t p = (k->run_next + align - 1) & ~(align - 1);
    if (p + bytes > k->base + CELL_BYTES) { koibl__puts("koibl_run: the graph doesn't fit in the run heap\n"); koibl__abort(); }
    k->run_next = p + bytes;
    return p;
}

static koibl_run_stats run_fail(koibl_graph *g, const char *msg) {
    koibl__fail(g, msg);
    return (koibl_run_stats){ .error = (uint32_t)-1 };
}

// The queues and stage instances one run lays out: the graph's own, plus
// each bridge's q_p queue, spsc ring and send/recv stages. An spsc queue has
// a side in each of two cells: cell (the producer's) and cell2, each with its
// own koibl_spsc (eva, eva2); cap is the ring's size. cell2 is -1 for mpmc.
// role (KOIBL_BRIDGE_SPILL): 1 a ring that spills (link: its overflow),
// 2 the drain's port into it (link: the ring), 3 the overflow's drain side.
typedef struct { uint32_t eva, cap, producers; int cell; uint32_t eva2; int cell2; uint32_t ring; int role, link; uint32_t want, frame, marks; } vqueue;   // want: koibl__wait_frames'; frame: a ring's largest; marks: koibl_mpmc's, koibl_spsc's

typedef struct { koibl_desc_stage d; uint32_t state_bytes; const void *init; koibl_stage *src; } vstage;

// Each run starts the run heaps over (the rings koibl_start adds first, then the layout).
static void hb_reset_heaps(void) {
    for (int c = 0; c < n_cells; c++)
        if (cells[c].base) cells[c].run_next = cells[c].base + BUF_BYTES;
}

// The run being laid out or running: a descriptor per cell, and the pods launched.
static koibl_desc hb_d[MAX_CELLS];
static uint32_t hb_desc_eva[MAX_CELLS];
static hb_mc_pod_id_t hb_podv[MAX_CELLS];
static int hb_npods;
static int hb_live;                     // a koibl_start run's kernels are running (koibl_cycles)

#ifdef KOIBL_HWCTX
/* Homes and lanes (the comment at KOIBL_HWCTX, above; milestone16.md) */
static uint32_t ctx_dmem_end, ctx_met_local;   // the kernel's __dmem_end and koibl_ctx_met
typedef struct {
    int home;                        // tile << 3 | context, or -1: the workers run it
    int nl;                          // lanes in use, each port counted once
    uint32_t sub;                    // its next koibl_lane_sub
    koibl_ctx_home h;
    int slots[KOIBL__BELL];          // the lane's ring is in DRAM, in queue slots - 1's slots (h's ring: the offset)
} hctx;
typedef struct { uint32_t top, arena; } hctx_tile;     // a tile's memory in use: from __dmem_end, and in koibl_bridge_arena

static uint32_t hctx_alloc(hctx_tile *t, int bridged, uint32_t bytes) {
    bytes = (bytes + 15u) & ~15u;
    if (!bridged && t->arena + bytes <= KOIBL_BRIDGE_BYTES) { t->arena += bytes; return arena_local + t->arena - bytes; }
    if (t->top + bytes <= KOIBL__CTX_MEM_HI) { t->top += bytes; return t->top - bytes; }
    return 0;
}
// A context's memory: below KOIBL__CTX_MEM_HI while there is room, else in the arena.
static uint32_t hctx_io(hctx_tile *t, int bridged, uint32_t bytes) {
    if (t->top + bytes <= KOIBL__CTX_MEM_HI) { t->top += bytes; return t->top - bytes; }
    return hctx_alloc(t, bridged, bytes);
}
static int hctx_fits(const hctx_tile *t, int bridged, uint32_t bytes) { hctx_tile u = *t; return hctx_io(&u, bridged, bytes) != 0; }
static uint32_t hctx_bytes(const koibl_stage *s, const int *np) {   // a stage's context's memory
    uint32_t subs = 0;
    for (int k = 0; k < s->n_in; k++) { const int n = np[s->in[k]->idx]; subs += n < KOIBL__BELL ? (uint32_t)n : KOIBL__BELL; }
    return KOIBL__CTX_IO_BYTES(s->n_out) + subs * KOIBL__CTX_SUB_BYTES;
}
static uint32_t hctx_peer(int c0, int home0, int c, int home, int lane) {   // that lane, seen from home0 in cell c0
    const uint32_t id = (uint32_t)(home & 7) << 3 | (uint32_t)lane;
    if (c == c0 && home >> 3 == home0 >> 3) return id;
    int gx, gy;
    tile_xy(c, home >> 3, &gx, &gy);
    return global_addr(gx, gy, KOIBL__LANE_EPA + 4u * id);
}

// Which stages live in contexts, where, and which queues run on lanes
// (lane_q). A stage goes to the allowed tile of its cell with the fewest
// contexts, downstream first, so that a tile's lowest context, which the
// hardware prefers, is its most downstream stage. A queue runs on lanes
// when it has one consumer instance and all its ends live in contexts, the
// consumer has a lane for each producer, and there is memory for a ring per
// producer: in the consumer's tile, or, if they are all in one cell, in the
// queue's slots in DRAM. The rings together hold the queue's capacity (each
// its share, at least KOIBL__RING_LEAST: a group must fit). A queue between cells that can't is a bridge
// as in the vanilla version; stages that touch the bridge's ring themselves
// then can't live in contexts, so the choice starts over without them.
#define KOIBL__RING_LEAST 16
static void hctx_plan(koibl_graph *g, const int *order, koibl_run_opts opts, const int *qcell, hctx *hp, uint8_t *lane_q) {
    const int ns = g->n_stages, nq = g->n_queues, T = opts.workers < (int)KOIBL__CTX_TILES ? opts.workers : (int)KOIBL__CTX_TILES;
    uint8_t *ban = calloc((size_t)ns + 1, 1);
    int bridged[MAX_CELLS] = { 0 };
    int *np = calloc((size_t)nq + 1, sizeof *np), *nc = calloc((size_t)nq + 1, sizeof *nc);   // producers, consumers
    for (int i = 0; i < ns; i++) {
        const koibl_stage *s = g->stages[i];
        const koibl_queue *port[2 * KOIBL_STAGE_IO];
        int n = 0;
        for (int k = 0; k < s->n_in; k++) { port[n++] = s->in[k]; nc[s->in[k]->idx]++; }
        for (int k = 0; k < s->n_out; k++) { port[n++] = s->out[k]; np[s->out[k]->idx]++; }
        if (getenv("KOIBL_HWCTX_NONE") || opts.bulk || !s->coro || n > KOIBL__BELL || ctx_dmem_end > KOIBL__CTX_MEM_HI) ban[i] = 1;
        for (int k = 0; k < n; k++) {
            if (port[k]->spsc_eva) ban[i] = 1;             // it uses a host queue's ring itself
            for (int m = 0; m < k; m++) if (port[m] == port[k]) ban[i] = 1;   // a lane has one port at each end
        }
    }
    for (int again = 1; again;) {
        again = 0;
        hctx_tile mem[MAX_CELLS][KOIBL__CTX_TILES];
        int cnt[MAX_CELLS][KOIBL__CTX_TILES], next[MAX_CELLS] = { 0 };
        memset(cnt, 0, sizeof cnt);
        // Stages may run on other tiles than their homes if the cell has more
        // of them than tiles, and each one's memory gets a place that no
        // other of the cell's has, on any tile.
        uint32_t need[MAX_CELLS] = { 0 };
        int homes[MAX_CELLS] = { 0 }, steal[MAX_CELLS];
        for (int i = 0; i < ns; i++) if (!ban[i]) { homes[g->stages[i]->cell]++; need[g->stages[i]->cell] += hctx_bytes(g->stages[i], np); }
        for (int c = 0; c < MAX_CELLS; c++)
            // (with room left for rings: a quarter of the arena)
            steal[c] = T > 1 && homes[c] > T && !getenv("KOIBL_HWCTX_NOSTEAL") &&
                       need[c] <= KOIBL__CTX_MEM_HI - ((ctx_dmem_end + 15u) & ~15u) + (bridged[c] ? 0u : KOIBL_BRIDGE_BYTES * 3u / 4u);
        for (int c = 0; c < MAX_CELLS; c++)
            for (int t = 0; t < (int)KOIBL__CTX_TILES; t++) mem[c][t] = (hctx_tile){ (ctx_dmem_end + 15u) & ~15u, 0 };
        memset(lane_q, 0, (size_t)nq);
        for (int oi = 0; oi < ns; oi++) {
            const int i = order[oi];
            const koibl_stage *s = g->stages[i];
            hctx *p = &hp[i];
            memset(p, 0, sizeof *p);
            p->home = -1;
            if (ban[i]) continue;
            const uint32_t io = KOIBL__CTX_IO_BYTES(s->n_out), bytes = hctx_bytes(s, np);
            const int c = s->cell;
            int best = -1;
            for (int k = 0; k < T; k++) {
                const int t = (next[c] + k) % T, x = t % hb_tgx, y = t / hb_tgx;
                if (s->tiles.w > 0 && !(x >= s->tiles.x && x < s->tiles.x + s->tiles.w && y >= s->tiles.y && y < s->tiles.y + s->tiles.h)) continue;
                if (cnt[c][t] == 7 || !hctx_fits(&mem[c][t], bridged[c], bytes)) continue;
                if (best < 0 || cnt[c][t] < cnt[c][best]) best = t;
            }
            if (best < 0) continue;
            for (int t = 0; t < (int)KOIBL__CTX_TILES; t++)      // steal: all tiles give the same address
                if (t == best || steal[c]) { const uint32_t a = hctx_io(&mem[c][t], bridged[c], bytes); if (t == best) p->h.mem = a; }
            p->h.bytes = bytes;
            p->sub = p->h.mem + io;
            p->home = best << 3 | ++cnt[c][best];
            p->nl = s->n_in + s->n_out;
            next[c] = (best + 1) % T;
        }
        for (int i = 0; i < ns; i++) {                     // who may be lent: all, for a stage alone on its tile shares it with those the tile takes
            const koibl_stage *s = g->stages[i];
            hctx *p = &hp[i];
            if (p->home < 0 || !steal[s->cell]) continue;
            const koibl_rect q = s->tiles.w > 0 ? s->tiles : (koibl_rect){ 0, 0, hb_tgx, hb_tgy };
            p->h.share = (uint32_t)q.x | (uint32_t)q.y << 6 | (uint32_t)(q.x + q.w - 1) << 12 | (uint32_t)(q.y + q.h - 1) << 18 | 1u << 31;
        }
        for (int pass = 0; pass < 2; pass++)               // queues between cells first: they need tile memory
            for (int q = 0; q < nq; q++) {
                const int C = qcell[q];
                int cross = 0, ok = np[q] > 0 && nc[q] == 1, cons = -1;
                for (int i = 0; i < ns; i++) {
                    const koibl_stage *s = g->stages[i];
                    for (int k = 0; k < s->n_in; k++) if (s->in[k]->idx == q) { cons = i; if (hp[i].home < 0) ok = 0; }
                    for (int k = 0; k < s->n_out; k++) if (s->out[k]->idx == q) {
                        if (hp[i].home < 0) ok = 0;
                        if (s->cell != C) cross = 1;
                    }
                }
                if (cross == pass) continue;
                const int n = np[q], cap = g->queues[q]->cap, most = cap < KOIBL__RING_LEAST ? cap : KOIBL__RING_LEAST;
                uint32_t size = 2, ring = 0;
                if (ok) {
                    while (size < (uint32_t)most || size * (uint32_t)n < (uint32_t)cap) size *= 2u;
                    if (hp[cons].nl + n - 1 > KOIBL__BELL || size > 32768u) ok = 0;
                    else if (!(ring = hctx_alloc(&mem[C][hp[cons].home >> 3], bridged[C], 4u * size * (uint32_t)n)) &&
                             (cross || size * (uint32_t)n > 2u * (uint32_t)cap)) ok = 0;
                }
                if (ok) {
                    // the lanes' numbers come below, inputs before outputs: here only the ring's place
                    lane_q[q] = 1;
                    hp[cons].nl += n - 1;
                    for (int k = 0; k < g->stages[cons]->n_in; k++)
                        if (g->stages[cons]->in[k]->idx == q) { hp[cons].h.lane[k].ring = ring; hp[cons].h.lane[k].mask = size - 1u; }
                    continue;
                }
                if (!cross) continue;
                // a bridge (hb_layout): its rings take the arena of C's tiles,
                // and a lone producer or consumer uses a ring itself
                if (!bridged[C]) bridged[C] = again = 1;
                int pc[MAX_CELLS] = { 0 }, pcells = 0;
                for (int i = 0; i < ns; i++)
                    for (int k = 0; k < g->stages[i]->n_out; k++) if (g->stages[i]->out[k]->idx == q && !pc[g->stages[i]->cell]++) pcells++;
                for (int i = 0; i < ns; i++) {
                    const koibl_stage *s = g->stages[i];
                    if (ban[i]) continue;
                    for (int k = 0; k < s->n_out; k++) if (s->out[k]->idx == q && s->cell != C && pc[s->cell] == 1) ban[i] = 1;
                    if (i == cons && nc[q] == 1 && pcells == 1) ban[i] = 1;
                    if (ban[i] && hp[i].home >= 0) again = 1;
                }
            }
    }
    // the lanes: each stage's inputs, producer by producer, then its outputs
    for (int i = 0; i < ns; i++) {
        const koibl_stage *s = g->stages[i];
        hctx *p = &hp[i];
        if (p->home < 0) continue;
        koibl_ctx_lane in[KOIBL_STAGE_IO] = { { 0 } };
        for (int k = 0; k < s->n_in; k++) in[k] = p->h.lane[k];
        memset(p->h.lane, 0, sizeof p->h.lane);
        p->h.home = 256u | (uint32_t)p->home;
        for (int k = 0; k < s->n_in; k++) {
            const int q = s->in[k]->idx;
            if (!lane_q[q]) continue;
            for (int m = 0; m < np[q]; m++) {
                const int l = (int)p->h.n_lanes++;
                const uint32_t off = 4u * (in[k].mask + 1u) * (uint32_t)m;
                p->h.lane[l] = (koibl_ctx_lane){ in[k].ring + off, in[k].mask, 0, (uint32_t)k, p->sub };
                p->slots[l] = in[k].ring ? 0 : q + 1;
                p->sub += KOIBL__CTX_SUB_BYTES;
            }
        }
        for (int k = 0; k < s->n_out; k++)
            if (lane_q[s->out[k]->idx]) p->h.lane[p->h.n_lanes++].port = (uint32_t)k | 8u;
    }
    for (int i = 0; i < ns; i++) {                         // each output's lane, and the one it meets
        const koibl_stage *s = g->stages[i];
        hctx *p = &hp[i];
        for (int l = 0; p->home >= 0 && l < (int)p->h.n_lanes; l++) {
            if (!(p->h.lane[l].port & 8u)) continue;
            const int q = s->out[p->h.lane[l].port & 7u]->idx;
            for (int c = 0; c < ns; c++) {
                const koibl_stage *t = g->stages[c];
                hctx *o = &hp[c];
                for (int m = 0; o->home >= 0 && m < (int)o->h.n_lanes; m++) {
                    koibl_ctx_lane *a = &o->h.lane[m], *b = &p->h.lane[l];
                    if (a->port & 8u || t->in[a->port]->idx != q || a->peer) continue;
                    a->peer = hctx_peer(t->cell, o->home, s->cell, p->home, l);
                    b->peer = hctx_peer(s->cell, p->home, t->cell, o->home, m);
                    b->mask = a->mask;
                    b->ring = a->ring;
                    p->slots[l] = o->slots[m];
                    if (!p->slots[l] && (t->cell != s->cell || o->home >> 3 != p->home >> 3)) {
                        int gx, gy;
                        tile_xy(t->cell, o->home >> 3, &gx, &gy);
                        b->ring = global_addr(gx, gy, a->ring);
                    }
                    c = ns; break;
                }
            }
        }
    }
    free(ban); free(np); free(nc);
}
#endif

#ifdef KOIBL_HWCTX
// KOIBL_HWCTX_DUMP=SECONDS: a run that takes longer (a hang) prints each
// context's koibl_io and lanes and the queues' headers (koibl_mpmc), and ends
// the program.
#include <signal.h>
#include <unistd.h>
static struct { int n; struct { int idx, cell, home; uint32_t mem, bytes; const char *name; } s[64]; koibl_graph *g; } hctx_dbg;
static uint32_t hctx_peek(int c, int tile, uint32_t local) {
    int gx, gy;
    tile_xy(c, tile, &gx, &gy);
    const hb_mc_npa_t a = global_npa(global_addr(gx, gy, local));
    uint32_t v = 0;
    hb_check(hb_mc_manycore_read32(dev.mc, &a, &v), "read32");
    return v;
}
static void hctx_read(int *to, uint32_t d, uint32_t bytes) {     // a word at a time: through the vcache, a larger read isn't
    for (uint32_t k = 0; k < bytes; k += 4u) dev_read(to + k / 4u, d + k, 4);
}
static void hctx_dump(int sig) {
    (void)sig;
    for (int i = 0; i < hctx_dbg.n; i++) {
        const int c = hctx_dbg.s[i].cell, t = hctx_dbg.s[i].home >> 3, x = hctx_dbg.s[i].home & 7;
        printf("koibl ctx dump: stage %d %s cell %d tile %d context %d\n   io:", hctx_dbg.s[i].idx, hctx_dbg.s[i].name, c, t, x);
        for (uint32_t w = 0; w < hctx_dbg.s[i].bytes / 4u; w++) printf(" %x", hctx_peek(c, t, hctx_dbg.s[i].mem + 4u * w));
        printf("\n   lanes:");
        for (uint32_t l = 0; l < 8; l++) printf(" %x", hctx_peek(c, t, KOIBL__LANE_EPA + 4u * (8u * (uint32_t)x + l)));
        printf("\n");
    }
    for (int i = 0; i < hctx_dbg.g->n_queues; i++) {      // those in DRAM (of the ones on lanes only what setup wrote)
        const koibl_queue *q = hctx_dbg.g->queues[i];
        int w[KOIBL_MPMC_HEADER_BYTES / 4u];
        hctx_read(w, q->eva, sizeof w);
        printf("koibl ctx dump: q%d capacity %d at %x:", i, q->cap, q->eva);
        for (uint32_t k = 0; k < KOIBL_MPMC_HEADER_BYTES / 4u; k++) printf("%s%d", k & 7u ? " " : " | ", w[k]);
        printf("\n");
    }
    fflush(stdout);
    _exit(3);
}
static void hctx_dump_after(unsigned seconds, koibl_graph *g, const int *order, const hctx *hp) {
    hctx_dbg.n = 0;
    hctx_dbg.g = g;
    for (int oi = 0; oi < g->n_stages && hctx_dbg.n < 64; oi++) {
        const int i = order[oi];
        if (hp[i].home < 0) continue;
        hctx_dbg.s[hctx_dbg.n].idx = i; hctx_dbg.s[hctx_dbg.n].cell = g->stages[i]->cell; hctx_dbg.s[hctx_dbg.n].home = hp[i].home;
        hctx_dbg.s[hctx_dbg.n].mem = hp[i].h.mem; hctx_dbg.s[hctx_dbg.n].bytes = hp[i].h.bytes;
        hctx_dbg.s[hctx_dbg.n++].name = koibl__stage_name(g->stages[i]);
    }
    signal(SIGALRM, hctx_dump);
    alarm(seconds);
}
#endif

// Each cell that has stages gets a descriptor of its own stage instances
// (downstream first: sends, the graph's stages in order, recvs) and the
// whole queue table, of which it initializes the queues in its own DRAM.
// The kernels are enqueued, all cells to launch at once. Returns st with
// error set if g can't run.
static koibl_run_stats hb_layout(koibl_graph *g, koibl_run_opts opts) {
    koibl_run_stats st = { 0 };
    int order[g->n_stages + 1];
    if (!koibl__check(g) || !koibl__order_stages(g, order)) {
        if (!g->error) koibl__fail(g, "the graph has a cycle (R4: no progress guarantee)");
        st.error = (uint32_t)-1;
        return st;
    }
    if (opts.workers < 1 || opts.workers > KOIBL_HB_WORKERS) opts.workers = KOIBL_HB_WORKERS;
    g->ran_on_host = 0;
    koibl__ran_on_host = 0;

    // The run's sizes: NVQ bounds the queue table (each bridged queue adds at
    // most 3 per producer cell), NSV a cell's stages with the bridges' added.
    const int NQ = g->n_queues + 1, NVQ = g->n_queues * (1 + 3 * MAX_CELLS) + 1, NSV = g->n_stages + NVQ;
    // Each queue lives in its consumers' cell (or, with none, its first producer's).
    int qcell[NQ], used[MAX_CELLS] = { 0 };
    int pc[NQ][MAX_CELLS], mb[NQ][MAX_CELLS];   // producers, their largest commit
    memset(pc, 0, sizeof pc);
    memset(mb, 0, sizeof mb);
    for (int q = 0; q < g->n_queues; q++) qcell[q] = -1;
    int ncons[NQ];                         // consumer instances
    memset(ncons, 0, sizeof ncons);
    for (int i = 0; i < g->n_stages; i++) {
        koibl_stage *s = g->stages[i];
        if (s->cell >= n_cells) return run_fail(g, "koibl_run: a stage is placed in a cell this machine lacks");
        used[s->cell] = 1;
        for (int j = 0; j < s->n_in; j++) {
            int q = s->in[j]->idx;
            ncons[q]++;
            if (qcell[q] >= 0 && qcell[q] != s->cell) return run_fail(g, "koibl_run: a queue's consumers are in different cells");
            qcell[q] = s->cell;
        }
    }
    for (int i = 0; i < g->n_stages; i++) {
        koibl_stage *s = g->stages[i];
        for (int j = 0; j < s->n_out; j++) {
            int q = s->out[j]->idx;
            if (qcell[q] < 0) qcell[q] = s->cell;
            pc[q][s->cell]++;
            // between cells, the most a commit holds: its part of the buffer, KOIBL_BRIDGE_MAX_BATCH
            int most = KOIBL__SHARE(s->n_out);
            if (most > (int)KOIBL_BRIDGE_MAX_BATCH) most = (int)KOIBL_BRIDGE_MAX_BATCH;
            if (most > s->out[j]->cap) most = s->out[j]->cap;
            if (most > mb[q][s->cell]) mb[q][s->cell] = most;
        }
    }
    for (int c = 0; c < n_cells; c++)
        if (used[c]) (void)cell(c);             // its heap, made on first use

#ifdef KOIBL_HWCTX
    hctx *hp = calloc((size_t)g->n_stages + 1, sizeof *hp);
    uint8_t *lane_q = calloc((size_t)g->n_queues + 1, 1);
    if (!hp || !lane_q) return run_fail(g, "koibl_run: out of host memory");
    hctx_plan(g, order, opts, qcell, hp, lane_q);
    static uint32_t ctx_seq;
    ctx_seq = (ctx_seq + 1u) & 0xffffu;
    int ctx_cross = 0;
#endif
    // The queue table: the graph's queues, then per (bridged queue, producer
    // cell) its spsc ring and, unless the producer writes the ring itself, q_p.
    // (On the heap, kept until the next run: the layout's tables.)
    static void *tables[3];
    for (int t = 0; t < 3; t++) free(tables[t]);
    vqueue *vq = tables[0] = calloc((size_t)NVQ, sizeof *vq);
    vstage (*vs)[NSV] = tables[1] = calloc(MAX_CELLS, sizeof *vs);
    vstage (*recv_list)[NSV] = tables[2] = calloc(MAX_CELLS, sizeof *recv_list);
    if (!vq || !vs || !recv_list) return run_fail(g, "koibl_run: out of host memory");
    int nvq = g->n_queues, nvs[MAX_CELLS] = { 0 };
    // each cell's rings: the spsc queue, q_p (-1: none), its producers'
    // largest commit, the queue's capacity, send (0: none)
    int rq[MAX_CELLS][NVQ], rqp[MAX_CELLS][NVQ], rmb[MAX_CELLS][NVQ], rcap[MAX_CELLS][NVQ], nr[MAX_CELLS] = { 0 };
    vstage *rsend[MAX_CELLS][NVQ], *rspill[MAX_CELLS][NVQ];   // rspill: the overflow's drain
    int remap[NQ][MAX_CELLS], inmap[NQ];   // what a producer in cell p, and the consumers, use for q
    int nrecv[MAX_CELLS] = { 0 };
    int bq[NVQ], bqb[NVQ], bqp[NVQ], nbq = 0, dcons_ok[NQ];   // each ring: its queue, its q_p (-1: none); may its consumer read it
    for (int q = 0; q < g->n_queues; q++) {
        koibl_queue *cq = g->queues[q];
        int C = qcell[q] < 0 ? 0 : qcell[q], producers = pc[q][C], pcells = 0;   // producers: recvs add theirs (below)
        inmap[q] = q;
        for (int p = 0; p < n_cells; p++) pcells += p != C && pc[q][p];
        // P3: one consumer instance, and one ring is all that feeds q: the
        // consumer may read the ring (below, once the rings have their sizes)
        dcons_ok[q] = (KOIBL_BRIDGE_DIRECT & 2) && ncons[q] == 1 && !pc[q][C] && pcells == 1;
        for (int p = 0; p < n_cells; p++) {
            remap[q][p] = q;
            if (p == C || !pc[q][p]) continue;
#ifdef KOIBL_HWCTX
            if (lane_q[q]) {                    // lanes reach any cell: no bridge
                if (opts.bulk) return run_fail(g, "koibl_run: bulk mode can't run queues between cells");
                ctx_cross = 1;
                used[C] = used[p] = 1;
                continue;
            }
#endif
            // one producer instance in p: it writes the ring
            const int dprod = (KOIBL_BRIDGE_DIRECT & 1) && pc[q][p] == 1;
            if (opts.bulk) return run_fail(g, "koibl_run: bulk mode can't run queues between cells");
            if (nvs[p] == NSV) return run_fail(g, "koibl_run: too many stages in a cell with the bridges' added");
            int qb = nvq++, qp = -1;
            vq[qb] = (vqueue){ 0, 0, 1, p, 0, C, 0 };
            vstage *sv = 0, *dv = 0;
            if (dprod) {
                remap[q][p] = qb;
                if (KOIBL_BRIDGE_SPILL) {           // the overflow in p's DRAM, and its drain into the ring
                    const int qd = nvq++, qo = nvq++;
                    vq[qb].role = 1; vq[qb].link = qo;
                    vq[qd] = (vqueue){ 0, 0, 1, p, 0, -1, 0, 2, qb };
                    vq[qo] = (vqueue){ 0, 0, 1, p, 0, -1, 0, 3, 0 };
                    dv = &vs[p][nvs[p]++];
                    *dv = (vstage){ .d = { .kind = KOIBL_KIND_COPY, .n_in = 1, .in = { (uint32_t)qo },
                                           .n_out = 1, .out = { (uint32_t)qd } } };
                }
            } else {
                qp = nvq++;
                vq[qp] = (vqueue){ 0, 0, (uint32_t)pc[q][p], p, 0, -1, 0 };   // cap: the ring's frame bound (below)
                remap[q][p] = qp;
                sv = &vs[p][nvs[p]++];
                *sv = (vstage){ .d = { .kind = KOIBL_KIND_COPY, .n_in = 1, .in = { (uint32_t)qp },
                                       .n_out = 1, .out = { (uint32_t)qb } } };
            }
            rq[C][nr[C]] = qb;
            rqp[C][nr[C]] = qp;
            rmb[C][nr[C]] = mb[q][p];
            rcap[C][nr[C]] = cq->cap;
            rspill[C][nr[C]] = dv;
            rsend[C][nr[C]++] = sv;
            bq[nbq] = q;
            bqp[nbq] = qp;
            bqb[nbq++] = qb;
            used[C] = used[p] = 1;
        }
        vq[q] = (vqueue){ 0, (uint32_t)cq->cap, (uint32_t)producers, C, 0, -1, 0 };
    }
    // Each ring's largest frame B, and q_p's capacity. With KOIBL_HWCTX a frame
    // is limited by the ring's size and send's buffer alone, and q_p holds
    // what q does. Vanilla's send moves q_p's commits all together, so there
    // q_p holds one frame: the largest power of two the cell's rings have
    // room for, and q's capacity at most (g1_koibl across cells: 126 cycles an
    // item with 64, against 197 with 16, milestone11.md 5).
    for (int c = 0; c < n_cells; c++) {
        uint32_t ring[NVQ], size[NVQ];
        int B[NVQ], fit = 0;
#ifdef KOIBL_HWCTX
        for (int r = 0; r < nr[c]; r++) B[r] = 4 + KOIBL_OUT_BUF_WORDS / 32;
        fit = rings_layout(c, nr[c], B, ring, size);
        for (int r = 0; r < nr[c] && fit; r++) {
            B[r] = (int)size[r] - 1 - KOIBL_OUT_BUF_WORDS / 32;
            if (B[r] > (int)KOIBL_BRIDGE_MAX_BATCH) B[r] = (int)KOIBL_BRIDGE_MAX_BATCH;
        }
#else
        for (int most = (int)KOIBL_BRIDGE_MAX_BATCH; most >= 2 && nr[c] && !fit; most /= 2) {
            for (int r = 0; r < nr[c]; r++)
                B[r] = !rsend[c][r] ? (rmb[c][r] < most ? rmb[c][r] : most) : KOIBL_BRIDGE_QP_CAP ? KOIBL_BRIDGE_QP_CAP : most < rcap[c][r] ? most : rcap[c][r];
            fit = rings_layout(c, nr[c], B, ring, size);
        }
#endif
        if (nr[c] && !fit) return run_fail(g, "koibl_run: no tile memory left for a bridge ring");
        for (int r = 0; r < nr[c]; r++) {
            vq[rq[c][r]].ring = ring[r];
            vq[rq[c][r]].cap = size[r];
            vq[rq[c][r]].frame = (uint32_t)B[r];
            if (rspill[c][r]) rspill[c][r]->d.bound[0] = (uint32_t)B[r];
            if (!rsend[c][r]) continue;
#ifdef KOIBL_HWCTX
            vq[rqp[c][r]].cap = KOIBL_BRIDGE_QP_CAP ? (uint32_t)KOIBL_BRIDGE_QP_CAP : rcap[c][r] < 4 ? 4u : (uint32_t)rcap[c][r];
#else
            vq[rqp[c][r]].cap = (uint32_t)B[r];
#endif
            rsend[c][r]->d.bound[0] = (uint32_t)B[r];
        }
    }
    // Each ring's consumer side: the consumer reads the ring if it may and
    // the ring holds the capacity the program asked for (koibl_queue_new's
    // cap; q itself stays, unused, for koibl_queue_hwm), else recv moves it
    // into q. (kvg across cells, with rings smaller than its queues, took
    // 7-11% longer without recv: the queues' room went.)
    for (int k = 0; k < nbq; k++) {
        const int q = bq[k], qb = bqb[k], C = vq[q].cell;
        if (dcons_ok[q] && vq[qb].cap >= (uint32_t)g->queues[q]->cap) { inmap[q] = qb; continue; }
        if (nrecv[C] == NSV) return run_fail(g, "koibl_run: too many stages in a cell with the bridges' added");
        vq[q].producers++;
        vstage *rv = &recv_list[C][nrecv[C]++];
        *rv = (vstage){ .d = { .kind = KOIBL_KIND_COPY, .n_in = 1, .in = { (uint32_t)qb },
                               .n_out = 1, .out = { (uint32_t)q }, .bound = { KOIBL__COPY_MOST(g->queues[q]->cap) } } };
    }
#ifdef KOIBL_HWCTX
    // Who may come between a ring's items (koibl__copy): then the groups' marks go along.
    for (int k = 0; k < nbq; k++)
        if (inmap[bq[k]] != bqb[k] && vq[bq[k]].producers > 1) {
            vq[bqb[k]].marks = 1;
            if (bqp[k] >= 0) vq[bqp[k]].marks = 1;
        }
#endif
    // The graph's stages, then the recvs, per cell.
    for (int i = 0; i < g->n_stages; i++) {
        koibl_stage *s = g->stages[order[i]];
        int c = s->cell;
        if (nvs[c] == NSV) return run_fail(g, "koibl_run: too many stages in a cell with the bridges' added");
        vstage *v = &vs[c][nvs[c]++];
        *v = (vstage){ .d = { .kind = (uint32_t)s->kind, .n_in = (uint32_t)s->n_in, .n_out = (uint32_t)s->n_out,
                              .batch = (uint32_t)s->batch },
                       .state_bytes = s->state_bytes, .init = s->init, .src = s };
        for (int j = 0; j < s->n_in; j++) v->d.in[j] = (uint32_t)inmap[s->in[j]->idx];
        for (int j = 0; j < s->n_out; j++) {
            v->d.out[j] = (uint32_t)remap[s->out[j]->idx][c];
            const vqueue *to = &vq[v->d.out[j]];
            uint32_t b = (uint32_t)s->bound[j];              // koibl__bounds
            if (to->frame || s->out[j]->spsc_eva) {          // a ring of its own: as much as a commit holds
                b = KOIBL__SHARE(s->n_out);
                const uint32_t most = to->frame ? to->frame : (uint32_t)KOIBL_HOST_RING_WORDS - 1u;
                if (b > most) b = most;
                if (b > (uint32_t)s->out[j]->cap) b = (uint32_t)s->out[j]->cap;
            }
            else if (v->d.out[j] != (uint32_t)s->out[j]->idx) b = (uint32_t)koibl__commit_most(s->n_out, (int)to->cap);   // q_p
            v->d.bound[j] = b;
        }
    }
    for (int c = 0; c < n_cells; c++)
        for (int k = 0; k < nrecv[c]; k++) {
            if (nvs[c] == NSV) return run_fail(g, "koibl_run: too many stages in a cell with the bridges' added");
            vs[c][nvs[c]++] = recv_list[c][k];
        }

    for (int q = 0; q < nvq; q++) {
        if (vq[q].role == 2) { vq[q].eva = vq[vq[q].link].eva; vq[q].cap = vq[vq[q].link].cap; continue; }
        if (vq[q].role == 3) continue;          // with its ring (role 1, before it)
        if (vq[q].cell2 < 0) { 
#ifdef KOIBL_HWCTX
            const int want = q < g->n_queues && g->queues[q]->wait_items ? g->queues[q]->wait_items : opts.wait_items;
            vq[q].want = want < 0 ? 0u : want > (int)KOIBL__WAIT_ITEMS_MAX ? KOIBL__WAIT_ITEMS_MAX : (uint32_t)want;
            uint32_t words = KOIBL__ROUND_WORDS(vq[q].producers);   // and each producer's frames
            for (int i = 0; i < nvs[vq[q].cell]; i++) {
                const koibl_desc_stage *d = &vs[vq[q].cell][i].d;
                for (uint32_t k = 0; k < d->n_out; k++)
                    if (d->out[k] == (uint32_t)q) words += koibl__wait_frames(vq[q].want, KOIBL__SHARE(d->n_out)) * (KOIBL__SHARE(d->n_out) + KOIBL__FRAME_HEAD);
            }
            vq[q].eva = run_alloc(vq[q].cell, koibl_mpmc_bytes_rv32(vq[q].cap) + 4u * words, 128); continue;
#else
            vq[q].eva = run_alloc(vq[q].cell, koibl_mpmc_bytes_rv32(vq[q].cap), 128); continue;
#endif
        }
        koibl_spsc side = { .ring = vq[q].ring, .size = vq[q].cap };   // each side, in its own cell's DRAM
#ifdef KOIBL_HWCTX
        side.marks = vq[q].marks;
#endif
        vq[q].eva2 = run_alloc(vq[q].cell2, KOIBL_SPSC_BYTES, 32);
        dev_write(vq[q].eva2, &side, sizeof side);
        if (vq[q].role == 1) {                  // the producer's side spills (4.14)
            const int qo = vq[q].link, c = vq[q].cell;
            uint32_t S = KOIBL_BRIDGE_SPILL_WORDS;
            if (S < 2u * (vq[q].cap + 1u)) S = 2u * (vq[q].cap + 1u);   // two of the ring's frames, at least
            const uint32_t r = run_alloc(c, 4u * (8u + S), 128);
            static const uint32_t zero[8];
            dev_write(r, zero, sizeof zero);
            koibl_spsc drain = side;
            drain.ring = r;
            drain.size = S;
            const koibl_spill sp = { .c = side, .ovf = drain };
            vq[q].eva = run_alloc(c, KOIBL_SPILL_BYTES, 128);
            dev_write(vq[q].eva, &sp, sizeof sp);
            vq[qo].eva = run_alloc(c, KOIBL_SPSC_BYTES, 32);
            vq[qo].cap = S;
            dev_write(vq[qo].eva, &drain, sizeof drain);
            continue;
        }
        vq[q].eva = run_alloc(vq[q].cell, KOIBL_SPSC_BYTES, 32);
        dev_write(vq[q].eva, &side, sizeof side);
    }
    for (int q = 0; q < g->n_queues; q++) g->queues[q]->eva = vq[q].eva;

    koibl_desc *d = hb_d;
    uint32_t *desc_eva = hb_desc_eva;
    hb_mc_pod_id_t *podv = hb_podv;
    int npods = 0;
    for (int c = 0; c < n_cells; c++) {
        if (!used[c]) continue;
        koibl_desc *dc = &d[c];
        memset(dc, 0, sizeof *dc);
        desc_eva[c] = run_alloc(c, sizeof *dc, 128);
        koibl_desc_queue dq[nvq];
        koibl_desc_stage dsv[nvs[c] + 1];
        memset(dq, 0, sizeof dq);
        memset(dsv, 0, sizeof dsv);
        dc->magic = KOIBL_DESC_MAGIC;
        dc->n_queues = (uint32_t)nvq;
        dc->bulk = (uint32_t)opts.bulk;
        dc->workers = (uint32_t)opts.workers;
        dc->done_count = run_alloc(c, KOIBL__CTL_BYTES(nvs[c], opts.workers), 32);
        for (int q = 0; q < nvq; q++) {
            if (vq[q].role >= 2)                // the drain's ports, in the producer's cell
                dq[q] = c == vq[q].cell ? (koibl_desc_queue){ vq[q].eva, vq[q].cap, 1,
                                                                 (vq[q].role == 2 ? KOIBL_DESC_DRAIN : KOIBL_DESC_SPSC) << 8 }
                                           : (koibl_desc_queue){ 0, 0, 0, 0 };
            else if (vq[q].cell2 >= 0)
                dq[q] = (koibl_desc_queue){ c == vq[q].cell ? vq[q].eva : c == vq[q].cell2 ? vq[q].eva2 : 0,
                                               vq[q].cap, 1, (vq[q].role == 1 && c == vq[q].cell ? KOIBL_DESC_SPILL : KOIBL_DESC_SPSC) << 8 };
            else
                dq[q] = (koibl_desc_queue){ vq[q].eva, vq[q].cap, vq[q].producers, (uint32_t)(vq[q].cell == c) };
#ifdef KOIBL_HWCTX
            if (vq[q].cell2 < 0 && !vq[q].role) dq[q].init |= vq[q].want << 12 | vq[q].marks << 2;
#endif
#ifdef KOIBL_SPMC
            // one producer instance, in this cell: its output writes in place (4.12);
            // -DKOIBL_SPMC_AUTO=0 keeps every such queue mpmc (the macro's code alone)
            if (KOIBL_SPMC_AUTO && vq[q].cell2 < 0 && !vq[q].role && vq[q].cell == c && vq[q].producers == 1) dq[q].init |= KOIBL_DESC_SPMC << 8;
#endif
            // a host ring that its one stage uses directly (4.13), in the ring's cell
            if (q < g->n_queues && g->queues[q]->spsc_eva && vq[q].cell == c)
                dq[q] = (koibl_desc_queue){ g->queues[q]->spsc_eva, vq[q].cap, 1, KOIBL_DESC_SPSC << 8 };
        }
        for (int i = 0; i < nvs[c]; i++) {
            vstage *v = &vs[c][i];
            uint32_t eva = run_alloc(c, KOIBL_INST_INFO_BYTES + (v->state_bytes ? v->state_bytes : 4), 128) + KOIBL_INST_INFO_BYTES;
            const koibl_inst_info info = v->src ? v->src->info : (koibl_inst_info){ (uint32_t)c, 0, 0, 0, 1, 0, 1, 0 };
            dev_write(eva - KOIBL_INST_INFO_BYTES, &info, sizeof info);   // koibl_state()[-1]
            if (v->src) v->src->state_eva = eva;
            dev_write(eva, v->init, v->state_bytes);
            dsv[i] = v->d;
            dsv[i].state = eva;
            dsv[i].tiles = v->src ? KOIBL__TILES_WORD(v->src->tiles) : 0u;   // a bridge's stage: any tile
            if (v->src && v->src->coro) {  // its koibl_coro (sp 0: not started); tile 0 gives it its stack
                koibl_coro co = { .state = eva };
                dsv[i].coro = run_alloc(c, KOIBL_CORO_BYTES, 32);
                dev_write(dsv[i].coro, &co, sizeof co);
                if (!dc->stack_heap) {     // this cell's stack heap, in its DRAM
                    dc->stack_heap_bytes = koibl__stack_heap_bytes(opts);
                    dc->stack_heap = run_alloc(c, dc->stack_heap_bytes, 128);
                }
            }
        }
        if (koibl__pin_on() && nvs[c]) {   // milestone15.md H0: every stage on one tile
            const int n = nvs[c];
            koibl_rect *rect = calloc((size_t)n, sizeof *rect), *pin = calloc((size_t)n, sizeof *pin);
            uint32_t *inst = calloc((size_t)n, sizeof *inst), *ninst = calloc((size_t)n, sizeof *ninst);
            for (int i = 0; i < n; i++) {
                const vstage *v = &vs[c][i];
                if (v->src) { rect[i] = v->src->tiles; inst[i] = v->src->info.inst; ninst[i] = v->src->info.n_inst; }
                else ninst[i] = 1;
            }
            koibl__pin(n, rect, inst, ninst, hb_tgx, hb_tgy, opts.workers, pin);
            for (int i = 0; i < n; i++) dsv[i].tiles = KOIBL__TILES_WORD(pin[i]);
            free(rect); free(pin); free(inst); free(ninst);
        }
#ifdef KOIBL_HWCTX
        {
            koibl_ctx_home *hv = calloc((size_t)nvs[c] + 1, sizeof *hv);
            for (int i = 0; i < nvs[c]; i++) {
                if (!vs[c][i].src) continue;    // a bridge's stage
                const hctx *p = &hp[vs[c][i].src->idx];
                if (p->home < 0) continue;
                hv[i] = p->h;
                if (p->h.share) dc->ctx_steal = (uint32_t)(opts.workers < (int)KOIBL__CTX_TILES ? opts.workers : (int)KOIBL__CTX_TILES);
                for (int l = 0; l < (int)p->h.n_lanes; l++)
                    if (p->slots[l]) hv[i].lane[l].ring += vq[p->slots[l] - 1].eva + KOIBL_MPMC_HEADER_BYTES;
            }
            dc->ctx_homes = run_alloc(c, (uint32_t)sizeof *hv * (uint32_t)(nvs[c] ? nvs[c] : 1), 128);
            dev_write(dc->ctx_homes, hv, (uint32_t)sizeof *hv * (uint32_t)nvs[c]);
            free(hv);
            if (ctx_cross) {                    // every cell waits for every other
                koibl_ctx_sync y = { (uint32_t)n_cells, ctx_seq, 0, { 0 } };
                for (int o = 0; o < n_cells; o++) {
                    if (o == c || !used[o]) continue;
                    int gx, gy;
                    tile_xy(o, 0, &gx, &gy);
                    y.wait |= 1u << o;
                    y.flag[o] = global_addr(gx, gy, ctx_met_local + 2u * (uint32_t)c);
                }
                dc->ctx_sync = run_alloc(c, sizeof y, 128);
                dev_write(dc->ctx_sync, &y, sizeof y);
            }
        }
#endif
        dc->n_stages = (uint32_t)nvs[c];
        dc->rt_stages = run_alloc(c, KOIBL_RT_STAGE_BYTES * (nvs[c] ? nvs[c] : 1), 128);
        dc->q = run_alloc(c, sizeof dq, 128);
        dc->s = run_alloc(c, sizeof dsv, 128);
        dev_write(dc->q, dq, sizeof dq);
        dev_write(dc->s, dsv, sizeof dsv);
        dev_write(desc_eva[c], dc, sizeof *dc);
        hb_mc_dimension_t grid = { .x = 1, .y = 1 }, tg = { .x = (hb_mc_idx_t)hb_tgx, .y = (hb_mc_idx_t)hb_tgy };
        uint32_t argv[1] = { desc_eva[c] };
        hb_check(hb_mc_device_pod_kernel_enqueue(&dev, c, grid, tg, "koibl_kernel", 1, argv), "kernel_enqueue");
        podv[npods++] = c;
    }

    hb_npods = npods;
#ifdef KOIBL_HWCTX
    if (getenv("KOIBL_HWCTX_MAP")) {            // who lives where
        for (int oi = 0; oi < g->n_stages; oi++) {
            const koibl_stage *s = g->stages[order[oi]];
            const hctx *p = &hp[order[oi]];
            printf("koibl ctx: stage %d %s cell %d", s->idx, koibl__stage_name(s), s->cell);
            if (p->home < 0) { printf(": worker\n"); continue; }
            printf(": tile %d context %d%s at %x+%u, %u lanes,", p->home >> 3, p->home & 7, p->h.share ? " (lent)" : "", p->h.mem, p->h.bytes, p->h.n_lanes);
            for (int k = 0; k < s->n_in + s->n_out; k++) {
                const koibl_queue *q = k < s->n_in ? s->in[k] : s->out[k - s->n_in];
                printf(" %s%d%s", k < s->n_in ? "in q" : "out q", q->idx, lane_q[q->idx] ? "" : " (DRAM)");
            }
            printf("\n");
        }
    }
    if (getenv("KOIBL_HWCTX_DUMP")) hctx_dump_after((unsigned)atoi(getenv("KOIBL_HWCTX_DUMP")), g, order, hp);
    free(hp); free(lane_q);
#endif
    return st;
}

// After the kernels end: each cell's error and step count.
static void hb_collect(koibl_run_stats *st) {
    for (int i = 0; i < hb_npods; i++) {
        int c = hb_podv[i];
        dev_read(&hb_d[c], hb_desc_eva[c], sizeof hb_d[c]);
        if (hb_d[c].error) st->error = hb_d[c].error;
        if (hb_d[c].error == KOIBL_ERR_STACKS) koibl__report_stacks(hb_d[c].stack_need, hb_d[c].stack_heap_bytes);
        if (hb_d[c].error == KOIBL_ERR_HANDLE) koibl__puts("koibl: a stage used a span after a wait (KOIBL_DEBUG_HANDLES)\n");
        st->steps += hb_d[c].steps;
#ifdef KOIBL_READY_STATS
        uint32_t w[8];                     // the counters' line (KOIBL__CTL_BYTES)
        dev_read(w, hb_d[c].done_count + 32u * KOIBL__CTL_W(hb_d[c].n_stages) - 12u, sizeof w);
        printf("koibl stats cell %d: rounds=%u claims=%u empty=%u clears=%u wakes=%u steps=%u\n", c, w[3], w[4], w[5], w[6], w[7], hb_d[c].steps);
#endif
    }
}

koibl_run_stats koibl_run(koibl_graph *g, koibl_run_opts opts) {
    if (g->has_host) return koibl_wait(koibl_start(g, opts));
    hb_reset_heaps();
    koibl_run_stats st = hb_layout(g, opts);
    if (st.error) return st;
    uint64_t c0 = koibl_cycles();
    hb_check(hb_mc_device_podv_kernels_execute(&dev, hb_podv, hb_npods), "kernels_execute");
    st.cycles = koibl_cycles() - c0;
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
static const koibl__ring_ops hb_ops = { hb_op_load, hb_op_store, hb_op_write, hb_op_read, hb_op_fence };

// A host queue's ring goes in the cell of its stage on the device side: the
// recv stage of a queue the host feeds sits with the queue's consumers, the
// send stage of a queue the host reads with its first producer. A producer
// or consumer in another cell is then an ordinary bridge.
static uint32_t hb_ring_new(koibl_queue *q, int fed, uint32_t words, int *cell_out) {
    koibl_graph *g = q->g;
    int c = -1;
    for (int i = 0; i < g->n_user && c < 0; i++) {
        koibl_stage *s = g->stages[i];
        if (fed) { for (int j = 0; j < s->n_in; j++) if (s->in[j] == q) c = s->cell; }
        else     { for (int j = 0; j < s->n_out; j++) if (s->out[j] == q) c = s->cell; }
    }
    if (c < 0) c = 0;
    if (c >= n_cells) { koibl__puts("koibl_start: a stage is placed in a cell this machine lacks\n"); koibl__abort(); }
    *cell_out = c;
    uint32_t r = run_alloc(c, KOIBL__RING_STATE(0, words) + KOIBL_SPSC_BYTES, 128);
    static const uint32_t zero[8];
    dev_write(r, zero, sizeof zero);
    const koibl_spsc st = { .ring = r, .size = words };   // the tiles' (KOIBL__RING_STATE)
    dev_write(KOIBL__RING_STATE(r, words), &st, sizeof st);
    return r;
}

typedef struct { uint64_t c0; } hb_run;

// The simulator runs only while the host talks to it: a poll evaluates the
// model (once, or up to KOIBL_HB_POLL_EVALS times when the host waits).
#ifndef KOIBL_HB_POLL_EVALS
#define KOIBL_HB_POLL_EVALS 256
#endif
static int hb_advance(struct koibl__sess *S, int waiting) {
    (void)S;
    int done = 0;
    if (!hb_live) return 1;                     // koibl_cycles saw the end
    hb_check(hb_mc_device_podv_kernels_poll(&dev, hb_podv, hb_npods, waiting ? KOIBL_HB_POLL_EVALS : 0, &done),
             "kernels_poll");
    if (done) hb_live = 0;
    return done;
}

static koibl_run_stats hb_sess_finish(struct koibl__sess *S) {
    hb_run *r = S->rt;
    koibl_run_stats st = { 0 };
    st.cycles = koibl_cycles() - r->c0;
    hb_collect(&st);
    free(r);
    koibl__dev_teardown(S);
    return st;
}

koibl_io *koibl_start(koibl_graph *g, koibl_run_opts opts) {
    struct koibl__sess *S = koibl__sess_new(g);
    if (!koibl__check(g)) koibl__abort();
    hb_reset_heaps();
    koibl__dev_setup(S, hb_ring_new);
    S->ops = &hb_ops;
    koibl_run_stats st = hb_layout(g, opts);
    if (st.error) koibl__abort();
    hb_run *r = calloc(1, sizeof *r);
    r->c0 = koibl_cycles();
    hb_check(hb_mc_device_podv_kernels_start(&dev, hb_podv, hb_npods), "kernels_start");
    hb_live = 1;
    S->rt = r;
    S->advance = hb_advance;
    S->finish = hb_sess_finish;
    return &S->io;
}

void koibl_state_read(koibl_stage *s, void *dst, uint32_t bytes) {
    if (s->g->ran_on_host) { memcpy(dst, s->host_state, bytes); return; }
    dev_read(dst, s->state_eva, bytes);
}

uint32_t koibl__hq_hwm(struct koibl_hq *hq);
uint32_t koibl_queue_hwm(koibl_queue *q) {
    if (q->g->ran_on_host) return koibl__hq_hwm(q->hq);
    uint32_t v;
    dev_read(&v, q->eva + KOIBL_MPMC_HWM_OFFSET, 4);
    return v;
}

// Manycore clock cycles (the simulator's cycle counter). The simulator runs
// only while the host talks to it, so during a koibl_start run reading the
// clock lets it go on one evaluation: a host that waits on koibl_cycles
// (a stall) doesn't stop time.
uint64_t koibl_cycles(void) {
    uint64_t t = 0;
    if (hb_live) {
        int done;
        hb_check(hb_mc_device_podv_kernels_poll(&dev, hb_podv, hb_npods, 0, &done), "kernels_poll");
        if (done) hb_live = 0;
    }
    hb_mc_manycore_get_cycle(dev.mc, &t);
    return t;
}

/* ------------------------------------------------------------ the device */

// The kernel's path: options.hb_kernel, else KOIBL_HB_KERNEL, else the
// program's first argument (koibl_hb_main).
static const char *hb_argv_kernel, *hb_argv_name = "koibl";

// Opens the device and loads the kernel on every cell: what koibl_hb_main
// did before an api chose the backend (milestone12.md 4.1).
static int koibl__hb_init(koibl_api *api) {
    if (hb_open) { koibl__puts("koibl: the HammerBlade backend is already open (one hb api at a time)\n"); return 1; }
    const char *path = api->options.hb_kernel;
    if (!path) path = getenv("KOIBL_HB_KERNEL");
    if (!path) path = hb_argv_kernel;
    if (!path) { koibl__puts("koibl: no HammerBlade kernel (options.hb_kernel, KOIBL_HB_KERNEL or the program's first argument)\n"); return 1; }
    int r = hb_mc_device_init(&dev, hb_argv_name, (hb_mc_manycore_id_t)api->options.hb_device_id);
    if (r != HB_MC_SUCCESS) { fprintf(stdout, "koibl/hb: device_init failed: %s\n", hb_mc_strerror(r)); return 1; }
    hb_open = 1;
    n_cells = dev.num_pods < MAX_CELLS ? dev.num_pods : MAX_CELLS;
    memset(cells, 0, sizeof cells);
    n_bufs = 0;
    hb_mc_dimension_t pod = hb_mc_config_get_dimension_vcore(hb_mc_manycore_get_config(dev.mc));
    hb_tgx = api->options.hb_tg_x, hb_tgy = api->options.hb_tg_y;
#ifdef KOIBL_HB_TG_X
    if (!hb_tgx) hb_tgx = KOIBL_HB_TG_X;
#endif
#ifdef KOIBL_HB_TG_Y
    if (!hb_tgy) hb_tgy = KOIBL_HB_TG_Y;
#endif
    if (!hb_tgx) hb_tgx = (int)hb_mc_dimension_get_x(pod);
    if (!hb_tgy) hb_tgy = (int)hb_mc_dimension_get_y(pod);
    if (hb_tgx > (int)hb_mc_dimension_get_x(pod) || hb_tgy > (int)hb_mc_dimension_get_y(pod) || hb_tgx * hb_tgy > 64) {
        fprintf(stdout, "koibl/hb: a %dx%d tile group doesn't fit the machine's %dx%d pod\n", hb_tgx, hb_tgy,
                (int)hb_mc_dimension_get_x(pod), (int)hb_mc_dimension_get_y(pod));
        return 1;
    }
    hb_mc_pod_id_t p;
    hb_mc_device_foreach_pod_id(&dev, p) {
        r = hb_mc_device_pod_program_init(&dev, p, path);
        if (r != HB_MC_SUCCESS) { fprintf(stdout, "koibl/hb: loading %s failed: %s\n", path, hb_mc_strerror(r)); return 1; }
    }
    unsigned char *bin;
    size_t sz;
    hb_mc_eva_t eva;
    if (hb_mc_loader_read_program_file(path, &bin, &sz) != HB_MC_SUCCESS ||
        hb_mc_loader_symbol_to_eva(bin, sz, "koibl_bridge_arena", &eva) != HB_MC_SUCCESS) {
        fprintf(stdout, "koibl/hb: %s is not a koibl kernel (no koibl_bridge_arena)\n", path);
        return 1;
    }
    arena_local = (uint32_t)eva;
#ifdef KOIBL_HWCTX
    if (hb_mc_loader_symbol_to_eva(bin, sz, "koibl_ctx_met", &eva) != HB_MC_SUCCESS) {
        fprintf(stdout, "koibl/hb: %s was not built with -DKOIBL_HWCTX, and this host was\n", path);
        free(bin);
        return 1;
    }
    ctx_met_local = (uint32_t)eva;
    ctx_dmem_end = KOIBL__CTX_MEM_HI + 1u;      // no homes, unless the kernel says where its data ends
    if (hb_mc_loader_symbol_to_eva(bin, sz, "__dmem_end", &eva) == HB_MC_SUCCESS) ctx_dmem_end = (uint32_t)eva;
#endif
    // koiblcc --cuda's kernels say their tile group (bsg_group_size); a host
    // that launches another would hang (milestone12.md 4.1).
    hb_mc_eva_t gs;
    if (hb_mc_loader_symbol_to_eva(bin, sz, "bsg_group_size", &gs) == HB_MC_SUCCESS && (int)gs != hb_tgx * hb_tgy) {
        fprintf(stdout, "koibl/hb: %s was built for a tile group of %d tiles, not %dx%d (koiblcc's bsg_tiles_X/Y, or options.hb_tg_x/y)\n",
                path, (int)gs, hb_tgx, hb_tgy);
        free(bin);
        return 1;
    }
    free(bin);
    return 0;
}

static void koibl__hb_deinit(koibl_api *api) {
    (void)api;
    if (!hb_open) return;
    hb_mc_pod_id_t p;
    hb_mc_device_foreach_pod_id(&dev, p)
        if (hb_mc_device_pod_program_finish(&dev, p) != HB_MC_SUCCESS) koibl__exit_code = 1;
    if (hb_mc_device_finish(&dev) != HB_MC_SUCCESS) koibl__exit_code = 1;
    hb_open = 0;
}

#undef koibl_cells
#undef koibl_alloc_in
#undef koibl_alloc
#undef koibl__host_ptr
#undef koibl_ptr
#undef koibl_write
#undef koibl_read
#undef koibl_run
#undef koibl_start
#undef koibl_state_read
#undef koibl_queue_hwm
#undef koibl_cycles
#undef buffer
#undef bufs
#undef n_bufs

static int koibl__hb_cell_tiles(void) { return hb_tgx | hb_tgy << 16; }

static const koibl__backend_ops koibl__hb_ops = {
    koibl_backend_hb, "hb", koibl__hb_init, koibl__hb_deinit, koibl__hb_cells, koibl__hb_alloc_in, koibl__hb_host_ptr,
    koibl__hb_write, koibl__hb_read, koibl__hb_run, koibl__hb_start, koibl__hb_state_read,
    koibl__hb_queue_hwm, koibl__hb_cycles, koibl__hb_cell_tiles,
};
#endif /* KOIBL_WITH_HB */

/* ================================================================
 * The api: choosing a backend, and the host API's public names (milestone12.md)
 * ================================================================ */
static koibl_api *koibl__proc_api;      // the first api set, or the default: threads that set none use it

static const koibl__backend_ops *koibl__ops_for(koibl_backend b) {
    if (b == koibl_backend_cpu) return &koibl__cpu_ops;
#ifdef KOIBL_WITH_HB
    if (b == koibl_backend_hb) return &koibl__hb_ops;
#endif
    return NULL;
}

void koibl_options_init(koibl_options *o) {
    if (o->is_initialized) return;
    o->is_initialized = 1;
    if (!o->run.stack_heap) o->run.stack_heap = KOIBL_STACK_HEAP_DEFAULT;
    if (!o->run.wait_items) { const char *e = getenv("KOIBL_WAIT_ITEMS"); if (e) o->run.wait_items = atoi(e); }
}

const char *koibl_backend_name(koibl_backend b) {
    switch (b) {
    case koibl_backend_cpu: return "cpu";
    case koibl_backend_hb: return "hb";
    case koibl_backend_bp: return "bp";
    default: return "default";
    }
}

static koibl_backend koibl__backend_named(const char *s) {
    if (!strcmp(s, "cpu")) return koibl_backend_cpu;
    if (!strcmp(s, "hb")) return koibl_backend_hb;
    if (!strcmp(s, "bp")) return koibl_backend_bp;
    return (koibl_backend)-1;
}

static int koibl__debug(void) { const char *d = getenv("KOIBL_DEBUG"); return d && *d && *d != '0'; }

// Starts backend b in api; 0 on success. `asked`: report a failure (the
// program or KOIBL_BACKEND named it), else only with KOIBL_DEBUG=1.
static int koibl__try_backend(koibl_api *api, koibl_backend b, int asked) {
    const koibl__backend_ops *ops = koibl__ops_for(b);
    if (!ops) {
        if (asked || koibl__debug()) {
            if (b == koibl_backend_hb) koibl__puts("koibl: this program was built without the HammerBlade backend (koiblcc --cuda)\n");
            else { koibl__puts("koibl: no backend "); koibl__puts(koibl_backend_name(b)); koibl__puts(" on this host\n"); }
        }
        return 1;
    }
    if (ops->init && ops->init(api)) {
        if (ops->deinit) ops->deinit(api);
        if (asked || koibl__debug()) { koibl__puts("koibl: the "); koibl__puts(ops->name); koibl__puts(" backend didn't start\n"); }
        return 1;
    }
    api->backend = b;
    api->ops = ops;
    return 0;
}

int koibl_api_init(koibl_api **out, const koibl_options *o, size_t buffer_len, void *buffer, size_t *required_size) {
    if (required_size) *required_size = sizeof(koibl_api);
    if (!buffer || buffer_len < sizeof(koibl_api)) return KOIBL_API_NEED_BUFFER;
    koibl_api *api = buffer;
    memset(api, 0, sizeof *api);
    if (o) api->options = *o;
    koibl_options_init(&api->options);
    *out = api;
    // The order (milestone12.md 4.3): the program's choice, KOIBL_BACKEND
    // (neither falls back), then hb if it starts, then cpu.
    koibl_backend b = api->options.backend;
    const char *env = getenv("KOIBL_BACKEND");
    if (b == koibl_backend_default && env && *env) {
        b = koibl__backend_named(env);
        if (b == (koibl_backend)-1) { koibl__puts("koibl: KOIBL_BACKEND is not cpu, hb or bp\n"); return KOIBL_API_NO_BACKEND; }
    }
    if (b != koibl_backend_default) return koibl__try_backend(api, b, 1) ? KOIBL_API_NO_BACKEND : 0;
#ifdef KOIBL_WITH_HB
    if (!koibl__try_backend(api, koibl_backend_hb, 0)) return 0;
#endif
    return koibl__try_backend(api, koibl_backend_cpu, 1) ? KOIBL_API_NO_BACKEND : 0;
}

int koibl_api_init_alloc(koibl_api **out, const koibl_options *o) {
    koibl_api *api = calloc(1, sizeof *api);
    int r = koibl_api_init(out, o, sizeof *api, api, NULL);
    api->allocated = 1;
    return r;
}

void koibl_api_deinit(koibl_api *api) {
    if (!api) return;
    if (api->ops && api->ops->deinit) api->ops->deinit(api);
    api->ops = NULL;
    if (koibl__cur_api == api) koibl__cur_api = NULL;
    if (koibl__proc_api == api) koibl__proc_api = NULL;
    if (api->allocated) free(api);
}

void koibl_set_api(koibl_api *api) {
    koibl__cur_api = api;
    if (!koibl__proc_api) koibl__proc_api = api;
}

koibl_api *koibl_get_api(void) {
    if (koibl__cur_api) return koibl__cur_api;
    if (!koibl__proc_api) {
        koibl_api *api;
        if (koibl_api_init_alloc(&api, NULL)) koibl__abort();
        koibl__proc_api = api;
    }
    return koibl__proc_api;
}

koibl_backend koibl_get_backend(void) { return koibl_get_api()->backend; }

// The host API: the current api's backend. A run's fields left 0 take the
// api's defaults (options.run).
static koibl_run_opts koibl__run_defaults(koibl_api *api, koibl_run_opts o) {
    if (!o.workers) o.workers = api->options.run.workers;
    if (!o.bulk) o.bulk = api->options.run.bulk;
    if (!o.stack_heap) o.stack_heap = api->options.run.stack_heap;
    if (!o.wait_items) o.wait_items = api->options.run.wait_items;
    return o;
}
int koibl_cells(void) { return koibl_get_api()->ops->cells(); }
void koibl_cell_tiles(int *x, int *y) { const int t = koibl_get_api()->ops->cell_tiles(); *x = t & 0xffff; *y = t >> 16; }
koibl_dptr koibl_alloc_in(int cell, uint32_t bytes) { return koibl_get_api()->ops->alloc_in(cell, bytes); }
koibl_dptr koibl_alloc(uint32_t bytes) { return koibl_get_api()->ops->alloc_in(0, bytes); }
void *koibl__host_ptr(koibl_dptr d) { return koibl_get_api()->ops->host_ptr(d); }
void *koibl_ptr(koibl_dptr d) { return koibl_get_api()->ops->host_ptr(d); }
void koibl_write(koibl_dptr d, const void *src, uint32_t bytes) { koibl_get_api()->ops->write(d, src, bytes); }
void koibl_read(void *dst, koibl_dptr d, uint32_t bytes) { koibl_get_api()->ops->read(dst, d, bytes); }
koibl_run_stats koibl_run(koibl_graph *g, koibl_run_opts opts) {
    koibl_api *api = koibl_get_api();
    return api->ops->run(g, koibl__run_defaults(api, opts));
}
koibl_io *koibl_start(koibl_graph *g, koibl_run_opts opts) {
    koibl_api *api = koibl_get_api();
    return api->ops->start(g, koibl__run_defaults(api, opts));
}
void koibl_state_read(koibl_stage *s, void *dst, uint32_t bytes) { koibl_get_api()->ops->state_read(s, dst, bytes); }
uint32_t koibl_queue_hwm(koibl_queue *q) { return koibl_get_api()->ops->queue_hwm(q); }
uint64_t koibl_cycles(void) { return koibl_get_api()->ops->cycles(); }

#ifdef KOIBL_WITH_HB
/* ------------------------------------------------------------ main */

// bsg_replicant's regression main calls this. ARGS: [KERNEL [NAME]]; the
// kernel is used only if the api is hb. The program runs inside a setjmp, so
// koibl_exit releases the device.
static int koibl_hb_main(int argc, char **argv) {
    if (argc > 1) hb_argv_kernel = argv[1];
    if (argc > 2) hb_argv_name = argv[2];
    koibl__exit_code = 0;
    if (setjmp(koibl__exit_jb) == 0) {
        koibl__exit_armed = 1;
        koibl__exit_code = koibl__user_main() ? 1 : 0;
    }
    koibl__exit_armed = 0;
    if (koibl__proc_api) koibl_api_deinit(koibl__proc_api);
    return koibl__exit_code ? HB_MC_FAIL : HB_MC_SUCCESS;
}

declare_program_main("koibl", koibl_hb_main);
#endif

#endif /* BlackParrot, or hosted */
#endif /* a host */
#endif /* KOIBL_IMPLEMENTATION */
