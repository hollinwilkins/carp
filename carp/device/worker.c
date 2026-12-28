// carp worker loop (see carp_runtime.h).
//
// Each worker copies the static part of every stage descriptor (step,
// state, queues, bounds, capacities) into its own memory once, so a scan
// only loads the words that change: a stage's done, claim and pending flags
// and its queues' counters.
#include "carp_runtime.h"
#include "bsg_set_tile_x_y.h"   // bsg_x, bsg_y for bsg_fail()




typedef struct {
    carp_rt_stage *s;                   // the DRAM descriptor (flags live there)
    carp_step_fn step;
    void *state;
    int n_in, n_out;
    carp_mpmc *in[CARP_LOCAL_IO], *out[CARP_LOCAL_IO];
    int bound[CARP_LOCAL_IO], cap[CARP_LOCAL_IO];
    int batch;
} local_stage;

static local_stage ls[CARP_WORKER_MAX_STAGES];       // this tile's memory
static int pool[CARP_BUF_WORDS];

// Can stage l run now? Sets io->final. Plain loads; no claim needed.
// want: the input count that counts as ready (1, or the stage's batch).
static int has_work(carp_rt_graph *g, local_stage *l, carp_io *io, int want) {
    io->final = 0;
    if (l->n_in == 0 || l->s->pending) return 1;    // a source, or buffered work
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

static void finish_stage(carp_rt_graph *g, local_stage *l) {
    carp_fence();                               // commits land before closing
    for (int o = 0; o < l->n_out; o++) carp_amoadd(&l->out[o]->open, -1);
    l->s->done = 1;
    carp_fence();
    carp_amoadd(g->done_count, 1);
}

// Tries one step of l (already claimed). Returns 1 if a step ran and made
// progress; a CARP_BLOCKED step counts as not run, so the scan goes on.
static int try_step(carp_rt_graph *g, local_stage *l) {
    carp_io io;
    if (!has_work(g, l, &io, 1)) return 0;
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
    carp_status st = l->step(l->state, &io);
    if (st == CARP_BLOCKED) {                   // no progress: give the room back
        for (o = 0; o < l->n_out; o++) carp_mpmc_unreserve(io.out[o], io.bound[o]);
        return 0;
    }
    l->s->pending = io.pending;
    for (o = 0; o < l->n_out; o++)
        carp_mpmc_commit(io.out[o], io.buf[o], io.count[o], io.bound[o], io.cap[o]);
    if (st == CARP_DONE) finish_stage(g, l);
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
