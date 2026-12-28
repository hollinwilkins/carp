// The cost of a switch (milestone6.md): one stage on one tile, run K times.
// step:  a step function returning CARP_CONTINUE K times.
// coro:  a blocking stage calling carp_yield K times, with LIVE words of
//        locals live across each yield (the stack a DMEM switch copies).
// cycles / K is the cost of one step or one resume and wait.
#include "carp.h"

#define K 2000
#ifndef LIVE
#define LIVE 16
#endif

typedef struct { uint32_t k; } st_t;

__stage__ carp_status sw_step(st_t *s, carp_io *io) {
    (void)io;
    return ++s->k == K ? CARP_DONE : CARP_CONTINUE;
}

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
    for (int v = 0; v < 2; v++) {
        carp_graph *g = carp_graph_new();
        carp_stage *s = v ? carp_stage_new(g, sw_coro, &(st_t){ 0 }, sizeof(st_t))
                          : carp_stage_new(g, sw_step, &(st_t){ 0 }, sizeof(st_t));
        (void)s;
        carp_run_stats rs = carp_run(g, (carp_run_opts){ .workers = 1 });
        carp_print(v ? "coro live=" : "step live="); carp_print_u(v ? LIVE : 0);
        carp_print(" cycles="); carp_print_u(rs.cycles);
        carp_print(" per="); carp_print_u(rs.cycles / K);
        carp_print(" error="); carp_print_u(rs.error); carp_print("\n");
    }
    carp_print("switch: PASS\n");
    carp_exit(0);
}
