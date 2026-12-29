// Park and resume cost (M1-I9): copy a stage State of S bytes from DRAM into
// tile memory (resume) and back (park), N_ITERS times each, from tile (0,0).
// Phases 0-3: resume, S = 16, 64, 256, 1024. Phases 4-7: park, same sizes.
// The copy loop is unrolled by 4 so the remote loads overlap. ops = copies.
#include "bench.h"
#include "koibl.h"

#ifndef N_ITERS
#define N_ITERS 2000
#endif

static int local_state[256];
static const int sizes[4] = {16, 64, 256, 1024};

static void __attribute__((noinline)) copy_in(int *dst, volatile int *src, int words) {
    for (int i = 0; i < words; i += 4) {
        int a = src[i], b = src[i + 1], c = src[i + 2], d = src[i + 3];
        dst[i] = a; dst[i + 1] = b; dst[i + 2] = c; dst[i + 3] = d;
    }
}
static void __attribute__((noinline)) copy_out(volatile int *dst, const int *src, int words) {
    for (int i = 0; i < words; i += 4) {
        dst[i] = src[i]; dst[i + 1] = src[i + 1]; dst[i + 2] = src[i + 2]; dst[i + 3] = src[i + 3];
    }
    koibl_fence();
}

int main() {
    bsg_set_tile_x_y();
    if (!(__bsg_x == 0 && __bsg_y == 0)) bsg_wait_while(1);
    volatile int *dram = (volatile int *)KOIBL_HEAP_BASE;
    for (int s = 0; s < 4; s++) {
        int w = sizes[s] / 4;
        bench_start(s, N_ITERS);
        for (int i = 0; i < N_ITERS; i++) copy_in(local_state, dram, w);
        bench_end(s, N_ITERS);
    }
    for (int s = 0; s < 4; s++) {
        int w = sizes[s] / 4;
        bench_start(4 + s, N_ITERS);
        for (int i = 0; i < N_ITERS; i++) copy_out(dram, local_state, w);
        bench_end(4 + s, N_ITERS);
    }
    bsg_finish();
}
