// spmc (milestone11.md 4.12, -DKOIBL_SPMC): a producer that is its queue's
// only instance writes records of SPMC_L items with koibl_spmc_emit, in
// place, where the host made its output spmc, and with koibl_emit
// elsewhere (other backends, or without KOIBL_SPMC). SPMC_MIX=1 mixes the
// two inside a record and across them, so the order rules are tested too.
// The sink checks the order and the sum. Prints the cycles per item.
#include "koibl.h"

#ifndef SPMC_N
#define SPMC_N 16384
#endif
#ifndef SPMC_L
#define SPMC_L 16                       // items a record
#endif
#ifndef SPMC_MIX
#define SPMC_MIX 0
#endif
#ifndef SPMC_GENERIC
#define SPMC_GENERIC 0                  // 1: koibl_emit on the spmc port (its generic mode)
#endif
#ifndef SPMC_BOUND
#define SPMC_BOUND 64
#endif

typedef struct { uint32_t next, typed; } gen_t;
typedef struct { uint32_t n, sum, bad; } sink_t;

__stage__ void sp_gen(gen_t *s, koibl_io *io) {
#ifdef KOIBL_SPMC
    koibl_spmc_out *x = SPMC_GENERIC ? 0 : koibl_io_get_out_spmc(io, 0);
#endif
    while (s->next < SPMC_N) {
        const uint32_t base = s->next;
#ifdef KOIBL_SPMC
        if (x) {
            for (uint32_t j = 0; j < SPMC_L; j++) {
                const uint32_t v = base + j;
                // mixed: every 7th item, and every 3rd record's first half, through koibl_emit
                if (SPMC_MIX && (v % 7 == 0 || ((base / SPMC_L) % 3 == 0 && j < SPMC_L / 2)))
                    koibl_emit(io, 0, (int)v);
                else
                    koibl_spmc_emit(x, (int)v);
            }
            s->typed++;
        } else
#endif
        for (uint32_t j = 0; j < SPMC_L; j++) koibl_emit(io, 0, (int)(base + j));
        s->next = base + SPMC_L;
    }
}

__stage__ void sp_sink(sink_t *s, koibl_io *io) {
    int buf[32], n;
    while ((n = koibl_pop(io, 0, buf, 32)))
        for (int k = 0; k < n; k++) {
            if ((uint32_t)buf[k] != s->n) s->bad++;
            s->sum += (uint32_t)buf[k];
            s->n++;
        }
}

int main(void) {
    koibl_graph *g = koibl_graph_new();
    koibl_queue *q = koibl_queue_new(g, 128);
    koibl_stage *gen = koibl_stage_new(g, sp_gen, &(gen_t){ 0, 0 }, sizeof(gen_t));
    koibl_stage *sink = koibl_stage_new(g, sp_sink, &(sink_t){ 0, 0, 0 }, sizeof(sink_t));
    koibl_produce(gen, q, SPMC_BOUND);
    koibl_consume(sink, q);
    koibl_run_stats rs = koibl_run(g, (koibl_run_opts){ .workers = 2 });
    sink_t r;
    gen_t gs;
    koibl_state_read(sink, &r, sizeof r);
    koibl_state_read(gen, &gs, sizeof gs);
    koibl_print("spmc L="); koibl_print_u(SPMC_L);
    koibl_print(" mix="); koibl_print_u(SPMC_MIX);
    koibl_print(" typed="); koibl_print_u(gs.typed);
    koibl_print(" n="); koibl_print_u(r.n);
    koibl_print(" bad="); koibl_print_u(r.bad);
    koibl_print(" error="); koibl_print_u(rs.error);
    koibl_print(" cycles="); koibl_print_u(rs.cycles);
    koibl_print(" per_item_x100="); koibl_print_u((uint32_t)((uint64_t)rs.cycles * 100 / SPMC_N)); koibl_print("\n");
    const int ok = !rs.error && r.n == SPMC_N && !r.bad && r.sum == (uint32_t)((uint64_t)SPMC_N * (SPMC_N - 1) / 2);
    koibl_print(ok ? "spmc: PASS\n" : "spmc: FAIL\n");
    koibl_exit(!ok);
}
