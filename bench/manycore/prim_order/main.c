// Store ordering without a fence (M1-I3).
//
// Producer (0,0) and consumer (1,1) ping-pong N_ITERS times. Each round the
// producer writes a value, then a flag in the consumer's memory, with no
// fence between; the consumer sleeps on the flag, then reads the value and
// counts rounds where it is stale. The consumer acks each round, so only
// the data-vs-flag race is tested.
//   phase 0: value in the consumer's memory (same destination as the flag)
//   phase 1: value in DRAM bank 3 (south x1): 3 hops from the producer but
//            1 hop from the consumer, the flag 2 hops: the most adverse case
//   phase 2: phase 1 with a fence between value and flag (the safe protocol)
// Results 0x1400+4p: stale reads in phase p.
#include "bench.h"
#include "koibl.h"

#ifndef N_ITERS
#define N_ITERS 100000
#endif

volatile int flag = -1, ack = -1, go = -1, value = -1;

int main() {
    bsg_set_tile_x_y();
    volatile int *dram = (volatile int *)(KOIBL_HEAP_BASE + 32 * 3);
    if (koibl_bank_of(dram) != 3) bsg_fail();
    if (__bsg_x == 0 && __bsg_y == 0) {
        volatile int *cflag = koibl_tile_ptr(1, 1, &flag);
        volatile int *cvalue = koibl_tile_ptr(1, 1, &value);
        volatile int *cgo = koibl_tile_ptr(1, 1, &go);
        for (int p = 0; p < 3; p++) {
            ack = -1;
            *cgo = p;
            koibl_wait_change(&ack, -1);       // consumer ready (acks -2)
            ack = -1;
            volatile int *dst = p == 0 ? cvalue : dram;
            bench_start(p, N_ITERS);
            for (int i = 0; i < N_ITERS; i++) {
                *dst = i;
                if (p == 2) koibl_fence();
                *cflag = i;
                while (ack != i) koibl_wait_change(&ack, ack);
            }
            bench_end(p, N_ITERS);
            koibl_wait_change(&ack, N_ITERS - 1);   // consumer's stale count
            bench_result(p, ack);
        }
        bsg_finish();
    } else if (__bsg_x == 1 && __bsg_y == 1) {
        volatile int *pack = koibl_tile_ptr(0, 0, &ack);
        for (int p = 0; p < 3; p++) {
            while (go != p) koibl_wait_change(&go, go);
            flag = -1;
            *pack = -2;
            volatile int *src = p == 0 ? &value : dram;
            int stale = 0;
            for (int i = 0; i < N_ITERS; i++) {
                while (flag != i) koibl_wait_change(&flag, flag);
                if (*src != i) stale++;
                *pack = i;
            }
            koibl_fence();
            *pack = stale | 0x40000000;           // differs from N_ITERS - 1
        }
    }
    bsg_wait_while(1);
}
