// G1 (milestone1.md 4.5) as one koibl source file (M2 P5): the stages run on
// the tiles, main() runs on BlackParrot. Built by koibl/driver/koiblcc.
//
//   source -> expand (x2) -> bin (x2) -> accumulate[4]
//
// main() runs tests/g1's 8 phases (streaming and bulk, 1-4 workers) on the
// tiles and once on BlackParrot alone, and checks every run against a
// sequential reference.
#include "koibl.h"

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

typedef struct { int32_t begin, end; } src_t;
typedef struct { int32_t count; int32_t sums[BUCKETS]; } acc_t;

// Blocking stages (milestone6.md): each runs from start to end, and waits
// inside koibl_pop for input and inside koibl_emit for room.
__stage__ void g1_src(src_t *s, koibl_io *io) {
    for (int id = s->begin; id < s->end; id++) koibl_emit(io, 0, id);
}

__stage__ void g1_exp(void *unused, koibl_io *io) {
    int buf[16], n;
    while ((n = koibl_pop(io, 0, buf, 16)))
        for (int k = 0; k < n; k++) {
            const int id = buf[k], m = g1_m(id);
            for (int j = 0; j < m; j++) koibl_emit(io, 0, (id << 3) | j);
        }
}

__stage__ void g1_bin(void *unused, koibl_io *io) {
    int buf[BIN_POP], n;
    while ((n = koibl_pop(io, 0, buf, BIN_POP)))
        for (int j = 0; j < n; j++) koibl_emit(io, g1_key(buf[j]), buf[j]);
}

__stage__ void g1_acc(acc_t *s, koibl_io *io) {
    int buf[16], n;
    while ((n = koibl_pop(io, 0, buf, 16))) {
        for (int j = 0; j < n; j++) s->sums[g1_bucket(buf[j])] += buf[j];
        s->count += n;
    }
}

/* ------------------------------------------------------------ BlackParrot */

static acc_t expect[SINKS];

static void build(koibl_graph *g, int bulk, koibl_queue **q_out, koibl_stage **acc) {
    koibl_queue *q_src = koibl_queue_new(g, bulk ? 4096 : 64);
    koibl_queue *q_exp = koibl_queue_new(g, bulk ? 32768 : 128);
    koibl_queue *q_bin[SINKS];
    for (int k = 0; k < SINKS; k++) q_bin[k] = koibl_queue_new(g, bulk ? 32768 : 64);
    koibl_stage *src = koibl_stage_new(g, g1_src, &(src_t){ 0, N_IDS }, sizeof(src_t));
    koibl_produce(src, q_src, 16);
    for (int e = 0; e < 2; e++) {
        koibl_stage *ex = koibl_stage_new(g, g1_exp, 0, 0);
        koibl_consume(ex, q_src);
        koibl_produce(ex, q_exp, 16);
        koibl_batch(ex, 4);
    }
    for (int b = 0; b < 2; b++) {
        koibl_stage *bin = koibl_stage_new(g, g1_bin, 0, 0);
        koibl_consume(bin, q_exp);
        for (int k = 0; k < SINKS; k++) koibl_produce(bin, q_bin[k], BIN_POP);
        koibl_batch(bin, BIN_POP);
    }
    for (int k = 0; k < SINKS; k++) {
        acc[k] = koibl_stage_new(g, g1_acc, &(acc_t){ 0 }, sizeof(acc_t));
        koibl_consume(acc[k], q_bin[k]);
        koibl_batch(acc[k], 16);
        if (G1_SPREAD && koibl_cells() > 1) koibl_place(acc[k], 1 + k % (koibl_cells() - 1));
    }
    q_out[0] = q_src; q_out[1] = q_exp; q_out[2] = q_bin[0];
}

static int check(koibl_stage **acc) {
    int errors = 0;
    for (int k = 0; k < SINKS; k++) {
        acc_t a;
        koibl_state_read(acc[k], &a, sizeof a);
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
        koibl_graph *g = koibl_graph_new();
        koibl_queue *q[3];
        koibl_stage *acc[SINKS];
        build(g, bulk, q, acc);
        koibl_run_stats st = host ? koibl_run_host(g)
                                 : koibl_run(g, (koibl_run_opts){ .workers = w, .bulk = bulk });
        int errors = (st.error ? 1000 : 0) + check(acc);
        bad += errors;
        koibl_print(host ? "BlackParrot" : bulk ? "bulk  " : "stream");
        if (!host) { koibl_print(" w="); koibl_print_u(w); }
        koibl_print(" cycles/item="); koibl_print_fix(st.cycles, total);
        koibl_print(" steps="); koibl_print_u(st.steps);
        koibl_print(" errors="); koibl_print_u(errors);
        koibl_print(" hwm="); koibl_print_u(koibl_queue_hwm(q[0])); koibl_print(",");
        koibl_print_u(koibl_queue_hwm(q[1])); koibl_print(","); koibl_print_u(koibl_queue_hwm(q[2]));
        koibl_print("\n");
    }
    koibl_print(bad ? "g1_koibl: FAIL\n" : "g1_koibl: PASS\n");
    koibl_exit(bad);
}
