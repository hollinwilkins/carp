// The cost of a switch (milestone6.md): one blocking stage on one tile
// calling carp_yield K times, with LIVE words of locals live across each
// yield (the stack a DMEM-mode switch copies). cycles / K is the cost of
// one resume and wait. Build with -DCARP_CORO_DMEM=1024 for DMEM mode.
#include "carp.h"

#define K 2000
#ifndef LIVE
#define LIVE 16
#endif

typedef struct { uint32_t k; } st_t;

__stage__ void sw_coro(st_t *s, carp_io *io) {
    (void)io;
    volatile uint32_t live[LIVE];
    for (int i = 0; i < LIVE; i++) live[i] = (uint32_t)i;
    for (uint32_t k = 0; k < K; k++) {
        live[k % LIVE] += k;
        carp_yield();
    }
    s->k = live[0];
}

int main(void) {
    carp_graph *g = carp_graph_new();
    carp_stage_new(g, sw_coro, &(st_t){ 0 }, sizeof(st_t));
    carp_run_stats rs = carp_run(g, (carp_run_opts){ .workers = 1 });
    carp_print("coro live="); carp_print_u(LIVE);
    carp_print(" cycles="); carp_print_u(rs.cycles);
    carp_print(" per="); carp_print_u(rs.cycles / K);
    carp_print(" error="); carp_print_u(rs.error); carp_print("\n");
    carp_print(rs.error ? "switch: FAIL\n" : "switch: PASS\n");
    carp_exit(rs.error != 0);
}
