// Helpers for manycore microbenchmarks and tests (docs/planning/milestone1.md,
// section 4.6). The tiles have no cycle counter: a phase is bracketed by
// stores to host EPAs, which the ARM's ps timestamps (t_ns=, patch 0001);
// scripts/hb-bench-run.sh turns them into cycles per operation.
#ifndef BENCH_H
#define BENCH_H

#include "bsg_manycore.h"
#include "bsg_set_tile_x_y.h"

#define BENCH_EPA_START  0x1300   // + 4 * phase, payload: operation count
#define BENCH_EPA_END    0x1380   // + 4 * phase, payload: operation count
#define BENCH_EPA_RESULT 0x1400   // + 4 * index, payload: a value

// fence first, so stores the phase made are acknowledged before the marker
#define bench_start(phase, ops) do { __asm__ __volatile__("fence" ::: "memory"); \
    bsg_remote_ptr_io_store(IO_X_INDEX, BENCH_EPA_START + 4 * (phase), (ops)); } while (0)
#define bench_end(phase, ops) do { __asm__ __volatile__("fence" ::: "memory"); \
    bsg_remote_ptr_io_store(IO_X_INDEX, BENCH_EPA_END + 4 * (phase), (ops)); } while (0)
#define bench_result(index, value) \
    bsg_remote_ptr_io_store(IO_X_INDEX, BENCH_EPA_RESULT + 4 * (index), (value))

// a register the compiler can't see is zero: used to make an operation's
// address depend on the previous operation's result
static inline int bench_opaque_zero(void) {
    int z;
    __asm__ __volatile__("li %0, 0" : "=r"(z));
    return z;
}

#endif
