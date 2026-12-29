// Instruction-cache miss cost (M1-I4). The cache holds 1024 instructions
// (4 KB) in 4-instruction lines (bsg_bladerunner_pkg.sv:64-66).
//   phase 0: N_ITERS x 4 calls of a 512-instruction straight-line block
//            (2 KB: stays cached)
//   phase 1: N_ITERS x 1 call of a 2048-instruction block (8 KB: every
//            line misses on every call, 512 misses per call)
// Both run 2048 instructions per iteration; ops = instructions, so the
// difference in cycles/op times 4 is the cost of one line miss.
#include "bench.h"
#include "koibl.h"

#ifndef N_ITERS
#define N_ITERS 400
#endif

static void __attribute__((noinline)) small_block(void) {
    __asm__ __volatile__(".rept 512\n addi x0, x0, 0\n .endr");
}
static void __attribute__((noinline)) big_block(void) {
    __asm__ __volatile__(".rept 2048\n addi x0, x0, 0\n .endr");
}

int main() {
    bsg_set_tile_x_y();
    if (!(__bsg_x == 0 && __bsg_y == 0)) bsg_wait_while(1);
    small_block(); big_block();
    bench_start(0, N_ITERS * 2048);
    for (int i = 0; i < N_ITERS; i++) { small_block(); small_block(); small_block(); small_block(); }
    bench_end(0, N_ITERS * 2048);
    bench_start(1, N_ITERS * 2048);
    for (int i = 0; i < N_ITERS; i++) big_block();
    bench_end(1, N_ITERS * 2048);
    bsg_finish();
}
