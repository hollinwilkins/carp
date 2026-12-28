// carp device runtime, M1 (docs/planning/milestone1.md, section 4).
//
// A graph is an array of stage instances in DRAM, sorted downstream first.
// Every worker tile runs carp_worker(): it claims a stage instance
// (amoswap on its claim word), checks that it can run (input, or a source
// with work, or closed inputs to flush) and reserves `bound[o]` slots on each
// output queue, runs one step, commits what the step emitted, and goes back
// to the most downstream stage. A step never waits on other stages
// (docs/research/r4-forward-progress.md, rules 1-3).
#ifndef CARP_RUNTIME_H
#define CARP_RUNTIME_H

#include "carp_queue.h"

#define CARP_MAX_IO 8
#define CARP_BUF_WORDS 128          // tile-memory buffer shared by a step's outputs: sum of bounds
#define CARP_WORKER_MAX_STAGES 12   // stages the worker caches in tile memory
#define CARP_LOCAL_IO 4             // inputs or outputs per stage it caches

typedef enum { CARP_CONTINUE = 0, CARP_DONE = 1, CARP_BLOCKED = 2 } carp_status;   // carp.h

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
} carp_io;

typedef carp_status (*carp_step_fn)(void *state, carp_io *io);

typedef struct carp_rt_stage {
    volatile int claim;  int _p0[7];  // 0 free, 1 a worker has it
    volatile int done;   int _p1[7];
    volatile int pending;             // the last step left buffered work
    carp_step_fn step;
    void *state;                      // in DRAM; used in place
    int n_in, n_out;
    carp_mpmc *in[CARP_MAX_IO];
    carp_mpmc *out[CARP_MAX_IO];
    int bound[CARP_MAX_IO];
    int batch;                        // preferred input batch: a first scan only runs the
                                      // stage with this many ready (0 or 1: any); a second
                                      // scan takes any input, so no work is ever left idle
    int _pad[2];
} carp_rt_stage;

typedef struct {
    int n;                            // stage instances
    carp_rt_stage *stages;               // n, in DRAM, downstream first
    volatile int *done_count;         // DRAM word: instances finished
    int bulk;                         // 1: a stage runs only when all its inputs
                                      // are closed (one stage at a time, as on a GPU)
} carp_rt_graph;

// Pops up to max items from input i (never waits). Returns how many.
static inline int carp_pop(carp_io *io, int i, int *out, int max) {
    return carp_mpmc_try_pop(io->in[i], out, max);
}
// Emits one item on output o; the step must stay within bound[o].
static inline void carp_emit(carp_io *io, int o, int v) {
    io->buf[o][io->count[o]++] = v;
}
static inline int carp_room(const carp_io *io, int o) { return io->bound[o] - io->count[o]; }

// Sets up a queue: capacity, number of producer instances.
static inline void carp_queue_init(carp_mpmc *q, int cap, int producers) {
    carp_mpmc_init(q, cap);
    q->open = producers;
    carp_fence();
}

// Runs the graph on this tile until every instance is done. Returns the
// number of steps this worker ran.
int carp_worker(carp_rt_graph *g);

#endif
