// Decoupled look-back scan (M1-I10, Merrill and Garland 2016;
// docs/research/r4-forward-progress.md, "Decoupled look-back").
//
// Exclusive prefix sum of N_ITEMS small values in DRAM, in partitions of
// PART elements. A worker takes partition p by amoadd ticket, sums it,
// publishes {aggregate, flag A} in one word (partition 0 publishes its
// inclusive prefix, flag P, at once), then walks back: P ends the walk, A
// adds and continues, 0 means "not yet" and is re-read (a wait on a lower
// ticket, held by a running worker). It then publishes P and writes outputs.
// Phase w-1: w = 1..4 workers (the other tiles idle). Tile (0,0) checks
// every output against a sequential scan; result w-1: errors (0 = good).
#include "bench.h"
#include "koibl.h"

#ifndef N_ITEMS
#define N_ITEMS 65536
#endif
#ifndef PART
#define PART 256
#endif
#define NPART (N_ITEMS / PART)

static volatile int bar __attribute__((section(".dram")));
static volatile int ticket __attribute__((section(".dram")));

int main() {
    bsg_set_tile_x_y();
    int id = __bsg_y * 2 + __bsg_x, round = 0;
    volatile int *in = (volatile int *)KOIBL_HEAP_BASE;
    volatile int *out = in + N_ITEMS;
    volatile int *desc = out + N_ITEMS;
    if (id == 0) for (int i = 0; i < N_ITEMS; i++) in[i] = (i * 7) & 3;
    for (int w = 1; w <= 4; w++) {
        if (id == 0) {
            for (int p = 0; p < NPART; p++) desc[p] = 0;
            ticket = 0;
            koibl_fence();
        }
        koibl_barrier(&bar, 4, &round);
        if (id == 0) bench_start(w - 1, N_ITEMS);
        if (id < w) {
            int p;
            while ((p = koibl_amoadd(&ticket, 1)) < NPART) {
                volatile int *x = in + p * PART;
                int agg = 0;
                for (int i = 0; i < PART; i += 4) agg += x[i] + x[i + 1] + x[i + 2] + x[i + 3];
                int prefix = 0;
                if (p == 0) {
                    desc[0] = (agg << 2) | 2;
                } else {
                    desc[p] = (agg << 2) | 1;
                    for (int j = p - 1; ; ) {
                        int d = desc[j];
                        if ((d & 3) == 0) continue;      // predecessor still running
                        prefix += d >> 2;
                        if ((d & 3) == 2) break;
                        j--;
                    }
                    desc[p] = ((prefix + agg) << 2) | 2;
                }
                volatile int *y = out + p * PART;
                for (int i = 0; i < PART; i++) { y[i] = prefix; prefix += x[i]; }
            }
        }
        koibl_barrier(&bar, 4, &round);
        if (id == 0) {
            bench_end(w - 1, N_ITEMS);
            int errors = 0, run = 0;
            for (int i = 0; i < N_ITEMS; i++) { if (out[i] != run) errors++; run += in[i]; }
            bench_result(w - 1, errors);
            for (int i = 0; i < N_ITEMS; i++) out[i] = -1;
            koibl_fence();
        }
        koibl_barrier(&bar, 4, &round);
    }
    if (id == 0) bsg_finish();
    bsg_wait_while(1);
}
