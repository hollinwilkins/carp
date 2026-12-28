// G1 on the M1 runtime (docs/planning/milestone1.md, P5), the ARM as host.
//
// Phases 0-3: streaming (small queues), w = 1..4 worker tiles.
// Phases 4-7: bulk (each stage waits for all its input; queues sized for
// the worst case), w = 1..4.
// ops = sub-items. Results: p = errors against a sequential reference
// (0 = good); 16 + 8p + q = high-water mark of queue q (slots).
#include "bench.h"
#include "g1_run.h"

#ifndef N_IDS
#define N_IDS 4096
#endif

int main() {
    bsg_set_tile_x_y();
    int id = __bsg_y * 2 + __bsg_x, round = 0;
    int total = g1_reference(id, N_IDS);
    for (int ph = 0; ph < 8; ph++) {
        g1_result r;
        g1_phase(id, N_IDS, ph % 4 + 1, ph >= 4, &round, total, ph, &r);
        if (id == 0) {
            bench_result(ph, r.errors);
            for (int q = 0; q < G1_NQ; q++) bench_result(16 + 8 * ph + q, r.hwm[q]);
        }
    }
    if (id == 0) bsg_finish();
    bsg_wait_while(1);
}
