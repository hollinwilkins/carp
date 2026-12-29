// Spill (milestone11.md 4.5, 4.14): a producer that is the only instance in
// cell 0 writes cell 1's bridge ring directly; its consumer in cell 1 is
// slow (SPILL_SLOW iterations of busy work an item), so the ring fills and
// the producer writes the overflow in its own DRAM, which a drain stage
// moves into the ring. The sink checks the order and the sum. steps: the
// drain's steps show the spill (with -DKOIBL_BRIDGE_SPILL=0 the producer
// waits on the ring instead). On one cell the queue is an ordinary mpmc.
#include "koibl.h"

#ifndef SPILL_N
#define SPILL_N 4000
#endif
#ifndef SPILL_SLOW
#define SPILL_SLOW 40
#endif
#ifndef SPILL_BOUND
#define SPILL_BOUND 16
#endif

typedef struct { uint32_t next; } gen_t;
typedef struct { uint32_t n, sum, bad, spin; } sink_t;

__stage__ void sl_gen(gen_t *s, koibl_io *io) {
    while (s->next < SPILL_N) koibl_emit(io, 0, (int)s->next++);
}

__stage__ void sl_sink(sink_t *s, koibl_io *io) {
    int buf[16], n;
    while ((n = koibl_pop(io, 0, buf, 16)))
        for (int k = 0; k < n; k++) {
            if ((uint32_t)buf[k] != s->n) s->bad++;
            s->sum += (uint32_t)buf[k];
            s->n++;
            for (volatile int j = 0; j < SPILL_SLOW; j++) s->spin++;
        }
}

int main(void) {
    koibl_graph *g = koibl_graph_new();
    koibl_queue *q = koibl_queue_new(g, 64);
    koibl_stage *gen = koibl_stage_new(g, sl_gen, &(gen_t){ 0 }, sizeof(gen_t));
    koibl_stage *sink = koibl_stage_new(g, sl_sink, &(sink_t){ 0, 0, 0, 0 }, sizeof(sink_t));
    koibl_produce(gen, q, SPILL_BOUND);
    koibl_consume(sink, q);
    if (koibl_cells() > 1) koibl_place(sink, 1);
    koibl_run_stats rs = koibl_run(g, (koibl_run_opts){ .workers = 2 });
    sink_t r;
    koibl_state_read(sink, &r, sizeof r);
    koibl_print("spill cells="); koibl_print_u(koibl_cells());
    koibl_print(" n="); koibl_print_u(r.n);
    koibl_print(" bad="); koibl_print_u(r.bad);
    koibl_print(" error="); koibl_print_u(rs.error);
    koibl_print(" cycles="); koibl_print_u(rs.cycles);
    koibl_print(" steps="); koibl_print_u(rs.steps);
    koibl_print("\n");
    const int ok = !rs.error && r.n == SPILL_N && !r.bad && r.sum == (uint32_t)((uint64_t)SPILL_N * (SPILL_N - 1) / 2);
    koibl_print(ok ? "spill: PASS\n" : "spill: FAIL\n");
    koibl_exit(!ok);
}
