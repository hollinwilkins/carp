// carp: one header for both sides of a carp program
// (docs/planning/milestone2.md, 4.2).
//
// A program is one C file. Stage functions (marked __stage__) run on the
// tiles; main() and the rest of the host code run on BlackParrot and build
// and run the graph. The carp plugin splits the file (carp/plugin).
#ifndef CARP_H
#define CARP_H
#include <stdint.h>
#include "carp_desc.h"

// Keywords. In the plugin pass (__CARP_DEVICE__ under Clang) they become
// annotations the plugin reads; otherwise they disappear.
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

typedef uint32_t carp_dptr;    // a manycore address (DRAM or tile memory)
#define CARP_DEEP_CTX_BYTES 216u
#define CARP_DEEP_SUSPENDED 0x5a5ec0deu

// A step's status (both sides): CARP_CONTINUE, run me again; CARP_DONE, I'm
// finished (after flushing on io->final); CARP_BLOCKED, I made no progress
// (popped nothing, emitted nothing): the worker keeps scanning instead of
// counting it as a step (milestone3.md 4.5). A stage that waits for one
// input in particular, as an ordered merge does, returns CARP_BLOCKED.

#if __riscv_xlen == 32
/* ---------------------------------------------------------- tiles */
#include "carp_runtime.h"      // carp_status, carp_io, carp_pop, carp_emit, carp_room
// The tiles' main loop (carp/device/carp_main.c); the plugin's generated
// main() calls it with the stage table.
int carp_device_main(carp_step_fn const *kinds, int n_kinds);
// A carp_alloc'd address as a pointer.
static inline void *carp_ptr(carp_dptr d) { return (void *)(uintptr_t)d; }
// Runs fn(arg) on the stack [stack, stack + bytes), a carp_alloc'd buffer,
// instead of the tile's (which shares 4 KB DMEM with the runtime). For
// device code too deep for DMEM; its locals then live in DRAM, behind the
// vcache. A stage instance runs on one tile at a time, so one stack per
// instance is enough. carpcc reports fn's depth (carp-stack.py).
// fn(arg) on a DRAM stack of `bytes` (its first CARP_DEEP_CTX_BYTES are a
// context). Returns 0 when fn returns, 1 when fn called carp_yield(); the
// next carp_deep_call on the same stack then resumes fn (milestone5.md 4.2).
// A new stack's first word must not be CARP_DEEP_SUSPENDED (zero it).
int carp_deep_call(void (*fn)(void *), void *arg, carp_dptr stack, uint32_t bytes);
void carp_yield(void);
#else
/* ---------------------------------------------------------- BlackParrot */
typedef enum { CARP_CONTINUE = 0, CARP_DONE = 1, CARP_BLOCKED = 2 } carp_status;
// What a stage sees when it runs on BlackParrot (carp_run_host). The first
// two fields have the same meaning as on the tiles.
typedef struct carp_io {
    int final;      // every input is closed and empty: flush
    int pending;    // set by the step: it holds buffered work
    struct carp_hio *h;
} carp_io;
int carp_pop(carp_io *io, int i, int *out, int max);
void carp_emit(carp_io *io, int o, int v);
int carp_room(const carp_io *io, int o);
// A carp_alloc'd address as a pointer: its host copy, for carp_run_host.
void *carp_ptr(carp_dptr d);
// On the host, a plain call (its stack is big enough).
int carp_deep_call(void (*fn)(void *), void *arg, carp_dptr stack, uint32_t bytes);   // carp/host/carp_deep.c
void carp_yield(void);
#endif

// Words in carp_alloc'd memory that several stage instances share (ticket
// counters, chunk pools: carp_order.h, docs/research/r15-ordered-queues.md).
// On the tiles an amoadd at the word's vcache and a fence; on the host
// compiler atomics on x86 (carp_run runs several threads there), plain
// operations on BlackParrot (carp_run_host, one thread).
#if __riscv_xlen == 32
static inline int32_t carp_atomic_add(volatile int32_t *p, int32_t v) { return carp_amoadd((volatile int *)p, v); }
static inline void carp_mem_fence(void) { carp_fence(); }
#elif defined(__x86_64__) || defined(__aarch64__)
// x86: carp_run's CPU runtime runs stages on several threads (carp_cpu.c).
static inline int32_t carp_atomic_add(volatile int32_t *p, int32_t v) { return __atomic_fetch_add(p, v, __ATOMIC_SEQ_CST); }
static inline void carp_mem_fence(void) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
#else
static inline int32_t carp_atomic_add(volatile int32_t *p, int32_t v) { int32_t o = *p; *p = o + v; return o; }
static inline void carp_mem_fence(void) { }
#endif

/* ---------------------------------------------------------- host API
 * Declared on both sides so the plugin pass can parse host code; defined
 * only in BlackParrot's library (carp/host/bp). */
typedef struct carp_graph carp_graph;
typedef struct carp_stage carp_stage;
typedef struct carp_queue carp_queue;
typedef void (*carp_any_fn)(void);

typedef struct {
    int workers;    // tiles running the worker loop, 1..4
    int bulk;       // 1: a stage runs only when all its inputs are closed
} carp_run_opts;

typedef struct {
    uint64_t cycles;       // BlackParrot cycles from launch to done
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
typedef struct { carp_any_fn fn; const char *name; uint32_t state_bytes; } carp_kind_info;
extern const carp_kind_info carp__host_kinds[];
extern const int carp__n_kinds;
#endif
