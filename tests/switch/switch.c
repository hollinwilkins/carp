// The cost of a switch (milestone6.md): one blocking stage on one tile
// calling koibl_yield K times, with LIVE words of locals live across each
// yield (the stack a DMEM-mode switch copies). cycles / K is the cost of
// one resume and wait. Build with -DKOIBL_CORO_DMEM=1024 for DMEM mode.
#include "koibl.h"

#define K 2000
#ifndef LIVE
#define LIVE 16
#endif

typedef struct { uint32_t k; } st_t;

__stage__ void sw_coro(st_t *s, koibl_io *io) {
    (void)io;
    volatile uint32_t live[LIVE];
    for (int i = 0; i < LIVE; i++) live[i] = (uint32_t)i;
    for (uint32_t k = 0; k < K; k++) {
        live[k % LIVE] += k;
        koibl_yield();
    }
    s->k = live[0];
}

int main(void) {
    koibl_graph *g = koibl_graph_new();
    koibl_stage_new(g, sw_coro, &(st_t){ 0 }, sizeof(st_t));
    koibl_run_stats rs = koibl_run(g, (koibl_run_opts){ .workers = 1 });
    koibl_print("coro live="); koibl_print_u(LIVE);
    koibl_print(" cycles="); koibl_print_u(rs.cycles);
    koibl_print(" per="); koibl_print_u(rs.cycles / K);
    koibl_print(" error="); koibl_print_u(rs.error); koibl_print("\n");
    koibl_print(rs.error ? "switch: FAIL\n" : "switch: PASS\n");
    koibl_exit(rs.error != 0);
}
