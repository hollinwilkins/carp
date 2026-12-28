// carp worker loop (see carp_runtime.h).
#include "carp_runtime.h"
#include "bsg_set_tile_x_y.h"   // bsg_x, bsg_y for bsg_fail()

// Can stage s run now? Sets io->final. Returns 0 (no), 1 (yes).
static int has_work(carp_stage *s, carp_io *io) {
    io->final = 0;
    if (s->n_in == 0) return 1;                 // a source until it says done
    int closed = 1;
    for (int i = 0; i < s->n_in; i++) {
        carp_mpmc *q = s->in[i];
        // read open before ready: a producer commits (ready) before it
        // closes (open), with a fence between (finish_stage)
        int open = q->open;
        if (q->ready > 0) return 1;
        if (open) closed = 0;
    }
    if (closed) { io->final = 1; return 1; }
    return 0;
}

static void finish_stage(carp_graph *g, carp_stage *s) {
    carp_fence();                               // commits land before closing
    for (int o = 0; o < s->n_out; o++) carp_amoadd(&s->out[o]->open, -1);
    s->done = 1;
    carp_fence();
    carp_amoadd(g->done_count, 1);
}

// Tries one step of s (already claimed). Returns 1 if a step ran.
static int try_step(carp_graph *g, carp_stage *s, int *pool) {
    carp_io io;
    if (!has_work(s, &io)) return 0;
    io.n_in = s->n_in;
    io.n_out = s->n_out;
    for (int i = 0; i < s->n_in; i++) { io.in[i] = s->in[i]; io.in_cap[i] = s->in[i]->cap; }
    int o, used = 0;
    for (o = 0; o < s->n_out; o++) {
        io.out[o] = s->out[o];
        io.bound[o] = s->bound[o];
        io.count[o] = 0;
        io.buf[o] = pool + used;
        used += io.bound[o];
        if (used > CARP_BUF_WORDS) bsg_fail();     // the stage's bounds are too big
        io.cap[o] = s->out[o]->cap;
        if (!carp_mpmc_reserve(io.out[o], io.bound[o])) break;
    }
    if (o < s->n_out) {                         // not enough room: undo, skip
        while (o-- > 0) carp_mpmc_unreserve(io.out[o], io.bound[o]);
        return 0;
    }
    carp_status st = s->step(s->state, &io);
    for (o = 0; o < s->n_out; o++)
        carp_mpmc_commit(io.out[o], io.buf[o], io.count[o], io.bound[o], io.cap[o]);
    s->steps++;
    if (st == CARP_DONE) finish_stage(g, s);
    return 1;
}

int carp_worker(carp_graph *g) {
    static int pool[CARP_BUF_WORDS];                // this tile's memory
    int ran_total = 0;
    while (*g->done_count < g->n) {
        int ran = 0;
        for (int j = 0; j < g->n && !ran; j++) {
            carp_stage *s = &g->stages[j];
            if (s->done) continue;
            if (carp_amoswap(&s->claim, 1)) continue;   // another worker has it
            if (!s->done) ran = try_step(g, s, pool);
            carp_fence();
            s->claim = 0;
        }
        ran_total += ran;
    }
    return ran_total;
}
