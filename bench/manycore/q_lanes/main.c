// Q2 lanes (M1-I7): producers (0,0), (0,1), (1,1) each push N_ITEMS/3...
// into their own 128-word ring ("lane") in consumer (1,0)'s memory, k = 16,
// no fence. After moving its tail, a producer stores to the consumer's
// doorbell word; the consumer scans the lanes and sleeps on the doorbell
// when all are empty. Phase 0: all three producers; phase 1: one producer
// (for comparison). Result p: the consumer's sum.
#include "bench.h"
#include "carp_queue.h"
#include "carp_sync.h"

#ifndef N_ITEMS
#define N_ITEMS 65536
#endif
#define CAP 128
#define K 16

CARP_RING_DECLARE(lane0, CAP);
CARP_RING_DECLARE(lane1, CAP);
CARP_RING_DECLARE(lane2, CAP);
volatile int head_copy;
volatile int doorbell;
static volatile int bar __attribute__((section(".dram")));

int main() {
    bsg_set_tile_x_y();
    static const int px[3] = {0, 0, 1}, py[3] = {0, 1, 1};
    int me = -1;
    for (int i = 0; i < 3; i++) if (__bsg_x == px[i] && __bsg_y == py[i]) me = i;
    int cons = __bsg_x == 1 && __bsg_y == 0;
    int round = 0;
    for (int ph = 0; ph < 2; ph++) {
        int nprod = ph == 0 ? 3 : 1;
        int per = (N_ITEMS / nprod / K) * K;
        if (cons) { lane0.tail = lane1.tail = lane2.tail = 0; doorbell = 0; } else head_copy = 0;
        carp_fence();
        carp_barrier(&bar, 4, &round);
        if (me >= 0 && me < nprod) {
            carp_ring_prod p;
            if (me == 0) carp_ring_prod_init(&p, lane0, CAP, 1, 0, head_copy, 0);
            if (me == 1) carp_ring_prod_init(&p, lane1, CAP, 1, 0, head_copy, 0);
            if (me == 2) carp_ring_prod_init(&p, lane2, CAP, 1, 0, head_copy, 0);
            volatile int *bell = carp_tile_ptr(1, 0, &doorbell);
            int buf[K];
            if (me == 0) bench_start(ph, per * nprod);
            for (int i = 0; i < per; i += K) {
                for (int j = 0; j < K; j++) buf[j] = i + j;
                carp_ring_push_wait(&p, buf, K);
                *bell = (p.tail << 2) | me;
            }
        } else if (cons) {
            carp_ring_cons c[3];
            carp_ring_cons_init(&c[0], lane0, CAP, px[0], py[0], head_copy, CAP / 4);
            carp_ring_cons_init(&c[1], lane1, CAP, px[1], py[1], head_copy, CAP / 4);
            carp_ring_cons_init(&c[2], lane2, CAP, px[2], py[2], head_copy, CAP / 4);
            int sum = 0, got = 0, total = per * nprod;
            while (got < total) {
                int bell = doorbell, any = 0;
                for (int l = 0; l < nprod; l++) {
                    int n = carp_ring_avail(&c[l]);
                    if (!n) continue;
                    any = 1;
                    for (int j = 0; j < n; j++) sum += carp_ring_peek(&c[l], j);
                    carp_ring_pop(&c[l], n);
                    got += n;
                }
                if (!any) {
                    for (int l = 0; l < nprod; l++) carp_ring_flush(&c[l]);
                    carp_wait_change(&doorbell, bell);
                }
            }
            for (int l = 0; l < nprod; l++) carp_ring_flush(&c[l]);
            bench_end(ph, total);
            bench_result(ph, sum);
        }
        carp_barrier(&bar, 4, &round);
    }
    if (cons) bsg_finish();
    bsg_wait_while(1);
}
