// Stages that wait on words (koibl_yield_on), then yield: PAIRS pairs, each
// passing a turn back and forth N times through two shared words.
//
// A yield needs no wake-up, and here no queue gives one by accident. So a
// stage whose ready bit is lost at the end of its wait never runs again
// (docs/bringup.md B49): a worker that read the ready word before another
// cleared the bit for the wait could take the stage and leave it so.
#include "koibl.h"

#ifndef N
#define N 300
#endif
#ifndef PAIRS
#define PAIRS 6
#endif

typedef struct { koibl_dptr mine, other; uint32_t first, rounds; } side_t;

__stage__ void ww_side(side_t *s, koibl_io *io) {
    (void)io;
    volatile int32_t *const mine = koibl_ptr(s->mine), *const other = koibl_ptr(s->other);
    for (int32_t k = 0; k < N; k++) {
        if (s->first) koibl_atomic_add(other, 1);
        while (*mine <= k) koibl_yield_on(mine, k);
        koibl_yield();
        if (!s->first) koibl_atomic_add(other, 1);
        s->rounds++;
    }
}

static int run(int workers) {
    koibl_graph *g = koibl_graph_new();
    koibl_stage *s[2 * PAIRS];
    for (int p = 0; p < PAIRS; p++) {
        const koibl_dptr a = koibl_alloc(4), b = koibl_alloc(4);
        koibl_write(a, &(int32_t){ 0 }, 4);
        koibl_write(b, &(int32_t){ 0 }, 4);
        s[2 * p] = koibl_stage_new(g, ww_side, &(side_t){ a, b, 1, 0 }, sizeof(side_t));
        s[2 * p + 1] = koibl_stage_new(g, ww_side, &(side_t){ b, a, 0, 0 }, sizeof(side_t));
    }
    const koibl_run_stats rs = koibl_run(g, (koibl_run_opts){ .workers = workers });
    uint32_t bad = rs.error ? 1000u : 0u;
    for (int i = 0; i < 2 * PAIRS; i++) { side_t e; koibl_state_read(s[i], &e, sizeof e); bad += e.rounds != N; }
    koibl_print("wordwait w="); koibl_print_u((uint64_t)workers);
    koibl_print(" cycles="); koibl_print_u(rs.cycles); koibl_print(" steps="); koibl_print_u(rs.steps);
    koibl_print(" bad="); koibl_print_u(bad); koibl_print("\n");
    return bad != 0;
}

int main(void) {
    int bad = 0;
    for (int w = 1; w <= 4; w++) bad += run(w);
    koibl_print(bad ? "wordwait: FAIL\n" : "wordwait: PASS\n");
    koibl_exit(bad);
}
