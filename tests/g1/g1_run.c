// One G1 phase on all four tiles (see g1_run.h).
#include "bench.h"
#include "koibl.h"
#include "g1_run.h"

static volatile int bar __attribute__((section(".dram")));
static volatile int done_count __attribute__((section(".dram")));
static int expect_sums[G1_SINKS][G1_BUCKETS] __attribute__((section(".dram")));
static int expect_count[G1_SINKS] __attribute__((section(".dram")));
static koibl_mpmc *qs[G1_NQ];

static char *bump;
static void *alloc(unsigned bytes) {
    char *p = bump;
    bump += (bytes + 127u) & ~127u;
    return p;
}

int g1_reference(int id, int n_ids) {
    int total = 0;
    if (id != 0) return 0;
    for (int k = 0; k < G1_SINKS; k++) {
        expect_count[k] = 0;
        for (int b = 0; b < G1_BUCKETS; b++) expect_sums[k][b] = 0;
    }
    for (int i = 0; i < n_ids; i++)
        for (int j = 0; j < g1_m(i); j++) {
            int v = (i << 3) | j, k = g1_key(v);
            expect_sums[k][g1_bucket(v)] += v;
            expect_count[k]++;
            total++;
        }
    koibl_fence();
    return total;
}

void g1_phase(int id, int n_ids, int w, int bulk, int *round, int total, int mark, g1_result *r) {
    koibl_rt_stage *st;
    g1_src *src; g1_exp *ex; g1_acc *acc;
    // every tile computes the same layout; tile 0 initializes it
    bump = (char *)KOIBL_HEAP_BASE;
    st = alloc(G1_NST * sizeof(koibl_rt_stage));
    src = alloc(sizeof(g1_src));
    ex = alloc(2 * sizeof(g1_exp));
    acc = alloc(G1_SINKS * sizeof(g1_acc));
    static const int cap_stream[G1_NQ] = {64, 128, 64, 64, 64, 64};
    static const int cap_bulk[G1_NQ] = {4096, 32768, 32768, 32768, 32768, 32768};
    for (int q = 0; q < G1_NQ; q++) qs[q] = alloc(koibl_mpmc_bytes(bulk ? cap_bulk[q] : cap_stream[q]));
    koibl_rt_graph g = { G1_NST, st, &done_count, bulk };
    if (id == 0) {
        static const int producers[G1_NQ] = {1, 2, 2, 2, 2, 2};
        for (int q = 0; q < G1_NQ; q++) koibl_queue_init(qs[q], bulk ? cap_bulk[q] : cap_stream[q], producers[q]);
        *src = (g1_src){ 0, n_ids };
        for (int e = 0; e < 2; e++) ex[e] = (g1_exp){ .npend = 0 };
        for (int k = 0; k < G1_SINKS; k++) acc[k] = (g1_acc){ 0 };
        for (int k = 0; k < G1_SINKS; k++)
            st[k] = (koibl_rt_stage){ .step = g1_step_acc, .state = &acc[k], .n_in = 1, .in = { qs[2 + k] }, .batch = 16 };
        for (int b = 0; b < 2; b++)
            st[4 + b] = (koibl_rt_stage){ .step = g1_step_bin, .n_in = 1, .in = { qs[1] }, .n_out = 4,
                                      .out = { qs[2], qs[3], qs[4], qs[5] },
                                      .bound = { G1_BIN_POP, G1_BIN_POP, G1_BIN_POP, G1_BIN_POP }, .batch = G1_BIN_POP };
        for (int e = 0; e < 2; e++)
            st[6 + e] = (koibl_rt_stage){ .step = g1_step_exp, .state = &ex[e], .n_in = 1, .in = { qs[0] },
                                      .n_out = 1, .out = { qs[1] }, .bound = { 16 }, .batch = 4 };
        st[8] = (koibl_rt_stage){ .step = g1_step_src, .state = src, .n_out = 1, .out = { qs[0] }, .bound = { 16 } };
        done_count = 0;
        koibl_fence();
    }
    koibl_barrier(&bar, 4, round);
    if (id == 0 && mark >= 0) bench_start(mark, total);
    if (id < w) koibl_worker(&g);
    koibl_barrier(&bar, 4, round);
    if (id == 0) {
        if (mark >= 0) bench_end(mark, total);
        int errors = 0;
        for (int k = 0; k < G1_SINKS; k++) {
            if (acc[k].count != expect_count[k]) errors++;
            for (int b = 0; b < G1_BUCKETS; b++) if (acc[k].sums[b] != expect_sums[k][b]) errors++;
        }
        r->errors = errors;
        for (int q = 0; q < G1_NQ; q++) r->hwm[q] = qs[q]->hwm;
    }
    koibl_barrier(&bar, 4, round);
}
