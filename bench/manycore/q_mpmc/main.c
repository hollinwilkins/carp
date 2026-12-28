// Q3 many-to-many DRAM queue (M1-I7): producers (0,0), (0,1); consumers
// (1,0), (1,1); 256 slots. Phase i: batch k = {1, 4, 16}[i]. Each producer
// pushes N_ITEMS/2 items, each consumer pops N_ITEMS/2. Results 2p, 2p+1:
// the consumers' sums (together N(N/2-1)/2 * 2 ... checked by the parser's
// reader; see the test below: sum of both = 2 * (N/2)(N/2-1)/2).
#include "bench.h"
#include "carp_queue.h"
#include "carp_sync.h"

#ifndef N_ITEMS
#define N_ITEMS 65536
#endif
#define CAP 256

static volatile int bar __attribute__((section(".dram")));
static const int ks[3] = {1, 4, 16};

int main() {
    bsg_set_tile_x_y();
    carp_mpmc *q = (carp_mpmc *)CARP_HEAP_BASE;
    int prod = __bsg_x == 0, cidx = __bsg_y;
    int half = N_ITEMS / 2;
    int round = 0;
    for (int ph = 0; ph < 3; ph++) {
        int k = ks[ph];
        if (__bsg_x == 0 && __bsg_y == 0) carp_mpmc_init(q, CAP);
        carp_barrier(&bar, 4, &round);
        int buf[16];
        if (prod) {
            if (__bsg_y == 0) bench_start(ph, N_ITEMS);
            for (int i = 0; i < half; i += k) {
                for (int j = 0; j < k; j++) buf[j] = i + j;
                while (!carp_mpmc_try_push(q, buf, k)) { }
            }
        } else {
            int sum = 0, got = 0;
            while (got < half) {
                int want = half - got < k ? half - got : k;
                int n = carp_mpmc_try_pop(q, buf, want);
                for (int j = 0; j < n; j++) sum += buf[j];
                got += n;
            }
            bench_result(2 * ph + cidx, sum);
        }
        carp_barrier(&bar, 4, &round);
        if (__bsg_x == 0 && __bsg_y == 0) {
            bench_end(ph, N_ITEMS);
            int expect = 2 * (int)((unsigned)half * (unsigned)(half - 1) / 2u);
            bench_result(16 + ph, expect);
        }
    }
    if (__bsg_x == 0 && __bsg_y == 0) bsg_finish();
    bsg_wait_while(1);
}
