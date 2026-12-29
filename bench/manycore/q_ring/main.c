// Q1 ring throughput (M1-I6): producer (0,0) -> consumer (1,0), a 256-word
// ring in the consumer's memory. Phase 2f+i: batch k = {1, 4, 16, 64}[i],
// fence before the tail store when f = 1. N_ITEMS items per phase; the
// consumer sums them (result 0x1400+4p must be N(N-1)/2 mod 2^32).
// cycles/op = cycles per item, start at the producer, end at the consumer.
#include "bench.h"
#include "koibl.h"

#ifndef N_ITEMS
#define N_ITEMS 65536
#endif
#define CAP 256

KOIBL_RING_DECLARE(ring, CAP);
volatile int head_copy;
static volatile int bar __attribute__((section(".dram")));
static const int ks[4] = {1, 4, 16, 64};

int main() {
    bsg_set_tile_x_y();
    int prod = __bsg_x == 0 && __bsg_y == 0, cons = __bsg_x == 1 && __bsg_y == 0;
    if (!prod && !cons) bsg_wait_while(1);
    int round = 0;
    for (int ph = 0; ph < 8; ph++) {
        int k = ks[ph % 4], fence = ph / 4;
        if (cons) ring.tail = 0; else head_copy = 0;
        koibl_fence();
        koibl_barrier(&bar, 2, &round);
        if (prod) {
            koibl_ring_prod p;
            koibl_ring_prod_init(&p, ring, CAP, 1, 0, head_copy, fence);
            int buf[64];
            bench_start(ph, N_ITEMS);
            for (int i = 0; i < N_ITEMS; i += k) {
                for (int j = 0; j < k; j++) buf[j] = i + j;
                koibl_ring_push_wait(&p, buf, k);
            }
        } else {
            koibl_ring_cons c;
            koibl_ring_cons_init(&c, ring, CAP, 0, 0, head_copy, CAP / 4);
            int sum = 0, got = 0;
            while (got < N_ITEMS) {
                int n = koibl_ring_wait(&c);
                for (int j = 0; j < n; j++) sum += koibl_ring_peek(&c, j);
                koibl_ring_pop(&c, n);
                got += n;
            }
            koibl_ring_flush(&c);
            bench_end(ph, N_ITEMS);
            bench_result(ph, sum);
        }
        koibl_barrier(&bar, 2, &round);
    }
    if (prod) bsg_finish();
    bsg_wait_while(1);
}
