// Q4 work counter (M1-I7): 4 tiles split N_ITEMS items by claiming chunks
// of K with amoadd, against a static split. Work per item: W rounds of a
// multiply-add hash. Phases 0-5: W = 1, K = 1, 4, 16, 64, 256, then a static
// split; phases 6-11: the same with W = 16. Result p: the total (all phases
// with the same W must agree).
#include "bench.h"
#include "carp_queue.h"
#include "carp_sync.h"

#ifndef N_ITEMS
#define N_ITEMS 65536
#endif

static volatile int bar __attribute__((section(".dram")));
static volatile int next __attribute__((section(".dram")));
static volatile int total __attribute__((section(".dram")));
static const int ks[5] = {1, 4, 16, 64, 256};

static inline int work(int i, int w) {
    unsigned h = (unsigned)i;
    for (int r = 0; r < w; r++) h = h * 2654435761u + 0x9e3779b9u;
    return (int)h;
}

int main() {
    bsg_set_tile_x_y();
    int id = __bsg_y * 2 + __bsg_x, round = 0;
    for (int ph = 0; ph < 12; ph++) {
        int w = ph < 6 ? 1 : 16, kk = ph % 6;
        if (id == 0) { next = 0; total = 0; carp_fence(); }
        carp_barrier(&bar, 4, &round);
        if (id == 0) bench_start(ph, N_ITEMS);
        int sum = 0;
        if (kk < 5) {
            int b, e;
            while (carp_count_claim(&next, ks[kk], N_ITEMS, &b, &e))
                for (int i = b; i < e; i++) sum += work(i, w);
        } else {
            for (int i = id * (N_ITEMS / 4); i < (id + 1) * (N_ITEMS / 4); i++) sum += work(i, w);
        }
        carp_amoadd(&total, sum);
        carp_barrier(&bar, 4, &round);
        if (id == 0) { bench_end(ph, N_ITEMS); bench_result(ph, total); }
    }
    if (id == 0) bsg_finish();
    bsg_wait_while(1);
}
