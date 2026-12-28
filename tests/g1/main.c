// G1 on the M1 runtime (docs/planning/milestone1.md, P5).
//
// Phases 0-3: streaming (small queues), w = 1..4 worker tiles.
// Phases 4-7: bulk (each stage waits for all its input; queues sized for
// the worst case), w = 1..4.
// ops = sub-items. Results: p = errors against a sequential reference
// (0 = good); 16 + 8p + q = high-water mark of queue q (slots).
#include "bench.h"
#include "carp_sync.h"
#include "g1.h"

#ifndef N_IDS
#define N_IDS 4096
#endif
#define NQ 6        // 0 src->exp, 1 exp->bin, 2..5 bin->acc[k]
#define NST 9       // acc0..3, bin0..1, exp0..1, src (downstream first)

static volatile int bar __attribute__((section(".dram")));
static volatile int done_count __attribute__((section(".dram")));
static int expect_sums[G1_SINKS][G1_BUCKETS] __attribute__((section(".dram")));
static int expect_count[G1_SINKS] __attribute__((section(".dram")));
static carp_mpmc *qs[NQ];

static char *bump;
static void *alloc(unsigned bytes) {
    char *p = bump;
    bump += (bytes + 127u) & ~127u;
    return p;
}

int main() {
    bsg_set_tile_x_y();
    int id = __bsg_y * 2 + __bsg_x, round = 0;
    int total = 0;
    if (id == 0) {
        for (int i = 0; i < N_IDS; i++)
            for (int j = 0; j < g1_m(i); j++) {
                int v = (i << 3) | j, k = g1_key(v);
                expect_sums[k][g1_bucket(v)] += v;
                expect_count[k]++;
                total++;
            }
        carp_fence();
    }
    for (int ph = 0; ph < 8; ph++) {
        int w = ph % 4 + 1, bulk = ph >= 4;
        carp_stage *st;
        g1_src *src; g1_exp *ex; g1_acc *acc;
        // every tile computes the same layout; tile 0 initializes it
        bump = (char *)CARP_HEAP_BASE;
        st = alloc(NST * sizeof(carp_stage));
        src = alloc(sizeof(g1_src));
        ex = alloc(2 * sizeof(g1_exp));
        acc = alloc(G1_SINKS * sizeof(g1_acc));
        static const int cap_stream[NQ] = {64, 128, 64, 64, 64, 64};
        static const int cap_bulk[NQ] = {4096, 32768, 32768, 32768, 32768, 32768};
        for (int q = 0; q < NQ; q++) qs[q] = alloc(carp_mpmc_bytes(bulk ? cap_bulk[q] : cap_stream[q]));
        carp_graph g = { NST, st, &done_count, bulk };
        if (id == 0) {
            static const int producers[NQ] = {1, 2, 2, 2, 2, 2};
            for (int q = 0; q < NQ; q++) carp_queue_init(qs[q], bulk ? cap_bulk[q] : cap_stream[q], producers[q]);
            *src = (g1_src){ 0, N_IDS };
            for (int e = 0; e < 2; e++) ex[e] = (g1_exp){ .npend = 0 };
            for (int k = 0; k < G1_SINKS; k++) acc[k] = (g1_acc){ 0 };
            for (int k = 0; k < G1_SINKS; k++)
                st[k] = (carp_stage){ .step = g1_step_acc, .state = &acc[k], .n_in = 1, .in = { qs[2 + k] }, .batch = 16 };
            for (int b = 0; b < 2; b++)
                st[4 + b] = (carp_stage){ .step = g1_step_bin, .n_in = 1, .in = { qs[1] }, .n_out = 4,
                                          .out = { qs[2], qs[3], qs[4], qs[5] },
                                          .bound = { G1_BIN_POP, G1_BIN_POP, G1_BIN_POP, G1_BIN_POP }, .batch = G1_BIN_POP };
            for (int e = 0; e < 2; e++)
                st[6 + e] = (carp_stage){ .step = g1_step_exp, .state = &ex[e], .n_in = 1, .in = { qs[0] },
                                          .n_out = 1, .out = { qs[1] }, .bound = { 16 }, .batch = 4 };
            st[8] = (carp_stage){ .step = g1_step_src, .state = src, .n_out = 1, .out = { qs[0] }, .bound = { 16 } };
            done_count = 0;
            carp_fence();
        }
        carp_barrier(&bar, 4, &round);
        if (id == 0) bench_start(ph, total);
        if (id < w) carp_worker(&g);
        carp_barrier(&bar, 4, &round);
        if (id == 0) {
            bench_end(ph, total);
            int errors = 0;
            for (int k = 0; k < G1_SINKS; k++) {
                if (acc[k].count != expect_count[k]) errors++;
                for (int b = 0; b < G1_BUCKETS; b++) if (acc[k].sums[b] != expect_sums[k][b]) errors++;
            }
            bench_result(ph, errors);
            for (int q = 0; q < NQ; q++) bench_result(16 + 8 * ph + q, qs[q]->hwm);
        }
        carp_barrier(&bar, 4, &round);
    }
    if (id == 0) bsg_finish();
    bsg_wait_while(1);
}
