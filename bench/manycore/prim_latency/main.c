// Primitive latencies from tile (0,0) (M1-I1, M1-I2, M1-I5).
//
// Every phase is a chain of N_ITERS dependent operations, so the time per
// operation is its latency (plus a few cycles of loop):
//   0      local load chain (p = *p in this tile's memory): the loop's cost
//   1-4    DRAM load chain, one line, vcache bank b = 0..3 (hits)
//   5-8    amoadd to a word in bank b, next address depends on the result
//   9-12   DRAM load chain over 8 lines in one set of bank b (misses: 4 ways)
//   13-16  store to bank b, then fence (store round trip)
//   17     remote load chain in tile (1,0)'s memory (1 hop)
//   18     remote load chain in tile (1,1)'s memory (2 hops)
//   19     fence with nothing outstanding
// Banks follow koibl_bank_of(): line (addr >> 5) & 3. If the mapping is
// right, phases 1-4 show two latencies (north row near tile (0,0)'s row,
// south row farther) and x0 < x1 within a row.
#include "bench.h"
#include "koibl.h"

#ifndef N_ITERS
#define N_ITERS 20000
#endif

volatile int *volatile chase_word;   // self-pointer for the remote chains

static void chase(int phase, volatile int *start, int n) {
    volatile int *p = start;
    bench_start(phase, n);
    for (int i = 0; i < n; i++) p = (volatile int *)*p;
    bench_end(phase, n);
    bench_result(phase, (int)p);       // keeps the chain live
}

int main() {
    bsg_set_tile_x_y();
    if (!(__bsg_x == 0 && __bsg_y == 0)) {
        bsg_wait_while(1);
    }
    char *heap = (char *)KOIBL_HEAP_BASE;

    // 0: local chain
    static volatile int *local_self;
    local_self = (volatile int *)&local_self;
    chase(0, (volatile int *)&local_self, N_ITERS);

    // 1-4: one line per bank, a self-pointer (hits after the first load)
    for (int b = 0; b < 4; b++) {
        volatile int *w = (volatile int *)(heap + 32 * b);
        *w = (int)w;
        if (koibl_bank_of(w) != (unsigned)b) bsg_fail();
    }
    koibl_fence();
    for (int b = 0; b < 4; b++) chase(1 + b, (volatile int *)(heap + 32 * b), N_ITERS);

    // 5-8: amoadd chain
    for (int b = 0; b < 4; b++) {
        volatile int *w = (volatile int *)(heap + 4096 + 32 * b);
        *w = 0;
        koibl_fence();
        int z = bench_opaque_zero();
        bench_start(5 + b, N_ITERS);
        for (int i = 0; i < N_ITERS; i++) {
            int r = koibl_amoadd(w, 1);
            w = (volatile int *)((char *)w + (r & z));
        }
        bench_end(5 + b, N_ITERS);
        bench_result(5 + b, *w);       // N_ITERS
    }

    // 9-12: 8 lines in one set of bank b (8 KB apart: same bank, same set)
    for (int b = 0; b < 4; b++) {
        char *base = heap + 65536 + 32 * b;
        for (int k = 0; k < 8; k++) {
            volatile int *w = (volatile int *)(base + 8192 * k);
            *w = (int)(base + 8192 * ((k + 1) % 8));
        }
    }
    koibl_fence();
    for (int b = 0; b < 4; b++) chase(9 + b, (volatile int *)(heap + 65536 + 32 * b), N_ITERS);

    // 13-16: store then fence
    for (int b = 0; b < 4; b++) {
        volatile int *w = (volatile int *)(heap + 8192 + 32 * b);
        bench_start(13 + b, N_ITERS);
        for (int i = 0; i < N_ITERS; i++) {
            *w = i;
            koibl_fence();
        }
        bench_end(13 + b, N_ITERS);
    }

    // 17-18: remote chains in tiles (1,0) and (1,1)
    for (int t = 0; t < 2; t++) {
        volatile int *rp = (volatile int *)bsg_remote_ptr(1, t, &chase_word);
        *rp = (int)rp;
        koibl_fence();
        chase(17 + t, rp, N_ITERS);
    }

    // 19: fence alone
    bench_start(19, N_ITERS);
    for (int i = 0; i < N_ITERS; i++) koibl_fence();
    bench_end(19, N_ITERS);

    bsg_finish();
}
