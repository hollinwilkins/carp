// Bounded-queue deadlock (M1-I8, docs/research/r4-forward-progress.md).
//
// Graph: A (a source, 3 instances, N_ITEMS/3 items each) -> queue of 16
// slots -> B (a sink that sums). Workers: tiles (0,0), (1,0), (0,1).
// Tile (1,1) is a watchdog: if B's item count stops moving for ~10^6
// cycles it reports a deadlock and ends the run.
//   phase 0, rules on : A declares bound 16 and emits at most 16 per step.
//   phase 1, rules off: A declares bound 0 and pushes 32 items per step,
//                       waiting for space (a blocking producer).
// Expected: phase 0 completes (result 0 = sum, 1 = count); in phase 1 the
// three workers all claim A, fill the queue and wait forever, and B never
// runs (result 2 = B's count when stuck, 3 = 0xdead).
#include "bench.h"
#include "carp_runtime.h"
#include "carp_sync.h"

#ifndef N_ITEMS
#define N_ITEMS 2880
#endif
#define QCAP 16

typedef struct { int next, end, blocking; carp_mpmc *q; int _p[4]; } a_state;
typedef struct { volatile int sum, count; int _p[6]; } b_state;

static volatile int bar __attribute__((section(".dram")));
static volatile int done_count __attribute__((section(".dram")));

static carp_status step_a(void *sv, carp_io *io) {
    a_state *s = sv;
    if (!s->blocking) {
        while (carp_room(io, 0) && s->next < s->end) carp_emit(io, 0, s->next++);
    } else {
        for (int j = 0; j < 32 && s->next < s->end; j++) {
            int v = s->next++;
            while (!carp_mpmc_try_push(s->q, &v, 1)) { }   // waits for space: rule 1 broken
        }
    }
    return s->next == s->end ? CARP_DONE : CARP_CONTINUE;
}

static carp_status step_b(void *sv, carp_io *io) {
    b_state *s = sv;
    int buf[16];
    int n = carp_pop(io, 0, buf, 16);
    for (int j = 0; j < n; j++) s->sum += buf[j];
    s->count += n;
    return io->final ? CARP_DONE : CARP_CONTINUE;
}

int main() {
    bsg_set_tile_x_y();
    int id = __bsg_y * 2 + __bsg_x, round = 0;
    char *heap = (char *)CARP_HEAP_BASE;
    carp_mpmc *q = (carp_mpmc *)heap;
    carp_rt_stage *st = (carp_rt_stage *)(heap + 4096);
    a_state *as = (a_state *)(heap + 8192);
    b_state *bs = (b_state *)(heap + 12288);
    carp_rt_graph g = { 4, st, &done_count };

    for (int ph = 0; ph < 2; ph++) {
        if (id == 0) {
            carp_queue_init(q, QCAP, 3);
            bs->sum = 0; bs->count = 0;
            done_count = 0;
            // stage 0 = B (downstream first), stages 1-3 = A instances
            st[0] = (carp_rt_stage){ .step = step_b, .state = bs, .n_in = 1, .in = { q } };
            for (int i = 0; i < 3; i++) {
                as[i] = (a_state){ i * (N_ITEMS / 3), (i + 1) * (N_ITEMS / 3), ph == 1, q };
                st[1 + i] = (carp_rt_stage){ .step = step_a, .state = &as[i], .n_out = 1,
                                          .out = { q }, .bound = { ph == 1 ? 0 : 16 } };
            }
            carp_fence();
        }
        carp_barrier(&bar, 4, &round);
        if (id == 0) bench_start(ph, N_ITEMS);
        if (id < 3) {
            carp_worker(&g);
            carp_barrier(&bar, 4, &round);
        } else {
            // watchdog
            int last = -1, still = 0;
            while (done_count < g.n) {
                for (volatile int d = 0; d < 100000; d++) { }
                int c = bs->count;
                if (c == last) {
                    if (++still == 3) {
                        bench_result(2, c);
                        bench_result(3, 0xdead);
                        bsg_finish();
                    }
                } else { still = 0; last = c; }
            }
            bench_end(ph, N_ITEMS);
            bench_result(0, bs->sum);
            bench_result(1, bs->count);
            carp_barrier(&bar, 4, &round);
        }
    }
    if (id == 3) bsg_finish();
    bsg_wait_while(1);
}
