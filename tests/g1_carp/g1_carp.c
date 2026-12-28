// G1 (milestone1.md 4.5) as one carp source file (M2 P5): the stages run on
// the tiles, main() runs on BlackParrot. Built by carp/driver/carpcc.
//
//   source -> expand (x2) -> bin (x2) -> accumulate[4]
//
// main() runs tests/g1's 8 phases (streaming and bulk, 1-4 workers) on the
// tiles and once on BlackParrot alone, and checks every run against a
// sequential reference.
#include "carp.h"

#ifndef N_IDS
#define N_IDS 4096    // fewer for the slow multi-cell simulator (-DN_IDS=256)
#endif
#ifndef G1_SPREAD
#define G1_SPREAD 0   // 1: accumulators in cells 1.. (milestone4.md P2); the bin queues cross cells
#endif
#ifndef G1_PHASES
#define G1_PHASES 0x1ff   // bit ph: run phase ph (0-3 stream w=1-4, 4-7 bulk, 8 host)
#endif
#define SINKS 4
#define BUCKETS 16
#define MMAX 8        // an id expands into 0..7 sub-items
#define BIN_POP 8     // bin pops at most this many: fits any key split

static inline int g1_m(int id) { return (int)(((unsigned)id * 2654435761u) >> 16) % MMAX; }
static inline int g1_key(int v) { return (int)(((unsigned)v * 0x9E3779B1u) >> 28) & (SINKS - 1); }
static inline int g1_bucket(int v) { return (int)(((unsigned)v * 0x85EBCA6Bu) >> 28) & (BUCKETS - 1); }

typedef struct { int32_t next, end; } src_t;
typedef struct { int32_t pend[16]; int32_t npend, pidx, id, j, m, has; } exp_t;
typedef struct { int32_t count; int32_t sums[BUCKETS]; } acc_t;

__stage__ carp_status g1_src(src_t *s, carp_io *io) {
    while (carp_room(io, 0) && s->next < s->end) carp_emit(io, 0, s->next++);
    return s->next == s->end ? CARP_DONE : CARP_CONTINUE;
}

// Variable output with a cursor in State: a big expansion is many steps.
__stage__ carp_status g1_exp(exp_t *s, carp_io *io) {
    while (carp_room(io, 0)) {
        if (!s->has) {
            if (s->pidx == s->npend) {
                s->npend = carp_pop(io, 0, s->pend, 16);
                s->pidx = 0;
                if (!s->npend) break;
            }
            s->id = s->pend[s->pidx++];
            s->m = g1_m(s->id);
            s->j = 0;
            s->has = 1;
        }
        while (s->j < s->m && carp_room(io, 0)) carp_emit(io, 0, (s->id << 3) | s->j++);
        if (s->j == s->m) s->has = 0;
    }
    io->pending = s->has || s->pidx < s->npend;
    return io->final && !io->pending ? CARP_DONE : CARP_CONTINUE;
}

__stage__ carp_status g1_bin(void *unused, carp_io *io) {
    int buf[BIN_POP];
    int n = carp_pop(io, 0, buf, BIN_POP);
    for (int j = 0; j < n; j++) carp_emit(io, g1_key(buf[j]), buf[j]);
    return io->final ? CARP_DONE : CARP_CONTINUE;
}

__stage__ carp_status g1_acc(acc_t *s, carp_io *io) {
    int buf[16];
    int n = carp_pop(io, 0, buf, 16);
    for (int j = 0; j < n; j++) s->sums[g1_bucket(buf[j])] += buf[j];
    s->count += n;
    return io->final ? CARP_DONE : CARP_CONTINUE;
}

/* ------------------------------------------------------------ BlackParrot */

static acc_t expect[SINKS];

static void build(carp_graph *g, int bulk, carp_queue **q_out, carp_stage **acc) {
    carp_queue *q_src = carp_queue_new(g, bulk ? 4096 : 64);
    carp_queue *q_exp = carp_queue_new(g, bulk ? 32768 : 128);
    carp_queue *q_bin[SINKS];
    for (int k = 0; k < SINKS; k++) q_bin[k] = carp_queue_new(g, bulk ? 32768 : 64);
    carp_stage *src = carp_stage_new(g, g1_src, &(src_t){ 0, N_IDS }, sizeof(src_t));
    carp_output(src, q_src, 16);
    for (int e = 0; e < 2; e++) {
        carp_stage *ex = carp_stage_new(g, g1_exp, &(exp_t){ .npend = 0 }, sizeof(exp_t));
        carp_input(ex, q_src);
        carp_output(ex, q_exp, 16);
        carp_batch(ex, 4);
    }
    for (int b = 0; b < 2; b++) {
        carp_stage *bin = carp_stage_new(g, g1_bin, 0, 0);
        carp_input(bin, q_exp);
        for (int k = 0; k < SINKS; k++) carp_output(bin, q_bin[k], BIN_POP);
        carp_batch(bin, BIN_POP);
    }
    for (int k = 0; k < SINKS; k++) {
        acc[k] = carp_stage_new(g, g1_acc, &(acc_t){ 0 }, sizeof(acc_t));
        carp_input(acc[k], q_bin[k]);
        carp_batch(acc[k], 16);
        if (G1_SPREAD && carp_cells() > 1) carp_place(acc[k], 1 + k % (carp_cells() - 1));
    }
    q_out[0] = q_src; q_out[1] = q_exp; q_out[2] = q_bin[0];
}

static int check(carp_stage **acc) {
    int errors = 0;
    for (int k = 0; k < SINKS; k++) {
        acc_t a;
        carp_state_read(acc[k], &a, sizeof a);
        if (a.count != expect[k].count) errors++;
        for (int b = 0; b < BUCKETS; b++) if (a.sums[b] != expect[k].sums[b]) errors++;
    }
    return errors;
}

int main(void) {
    int total = 0, bad = 0;
    for (int i = 0; i < N_IDS; i++)
        for (int j = 0; j < g1_m(i); j++) {
            int v = (i << 3) | j, k = g1_key(v);
            expect[k].sums[g1_bucket(v)] += v;
            expect[k].count++;
            total++;
        }
    for (int ph = 0; ph < 9; ph++) {
        if (!(G1_PHASES & (1 << ph))) continue;
        int bulk = ph >= 4 && ph < 8, w = ph % 4 + 1, host = ph == 8;
        carp_graph *g = carp_graph_new();
        carp_queue *q[3];
        carp_stage *acc[SINKS];
        build(g, bulk, q, acc);
        carp_run_stats st = host ? carp_run_host(g)
                                 : carp_run(g, (carp_run_opts){ .workers = w, .bulk = bulk });
        int errors = (st.error ? 1000 : 0) + check(acc);
        bad += errors;
        carp_print(host ? "BlackParrot" : bulk ? "bulk  " : "stream");
        if (!host) { carp_print(" w="); carp_print_u(w); }
        carp_print(" cycles/item="); carp_print_fix(st.cycles, total);
        carp_print(" steps="); carp_print_u(st.steps);
        carp_print(" errors="); carp_print_u(errors);
        carp_print(" hwm="); carp_print_u(carp_queue_hwm(q[0])); carp_print(",");
        carp_print_u(carp_queue_hwm(q[1])); carp_print(","); carp_print_u(carp_queue_hwm(q[2]));
        carp_print("\n");
    }
    carp_print(bad ? "g1_carp: FAIL\n" : "g1_carp: PASS\n");
    carp_exit(bad);
}
