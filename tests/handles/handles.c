// Handles (milestone11.md P6): a stage writes its output through spans
// (koibl_out_span, koibl_out_wrote), whatever kind the host chose for it,
// and a debug build (-DKOIBL_DEBUG_HANDLES) catches a span used after a
// wait. HANDLES_MISUSE=1 takes a span, yields, then writes it: the run must
// fail with KOIBL_ERR_HANDLE (tiles and hosts alike), which is the PASS.
// HANDLES_SPREAD=1 puts the sink in cell 1, so on two cells the span is the
// bridge ring itself (an spsc output, milestone11.md P3).
#include "koibl.h"

#ifndef HANDLES_MISUSE
#define HANDLES_MISUSE 0
#endif
#ifndef HANDLES_SPREAD
#define HANDLES_SPREAD 0
#endif
#define N 20000

typedef struct { uint32_t left, next, spans; } gen_t;
typedef struct { uint32_t n, sum, bad; } sink_t;

__stage__ void hd_gen(gen_t *s, koibl_io *io) {
    while (s->left) {
        koibl_span sp = koibl_out_span(io, 0);
        if (!sp.room) {                          // no room: emit one, which waits for more
            koibl_emit(io, 0, (int)s->next++);
            s->left--;
            continue;
        }
        if (HANDLES_MISUSE && s->spans == 3) koibl_yield();   // the misuse: a wait inside the span
        int n = sp.room < (int)s->left ? sp.room : (int)s->left;
        for (int k = 0; k < n; k++) sp.at[k] = (int)(s->next + (uint32_t)k);
        koibl_out_wrote(io, 0, sp, n);
        s->next += (uint32_t)n;
        s->left -= (uint32_t)n;
        s->spans++;
    }
}

__stage__ void hd_sink(sink_t *s, koibl_io *io) {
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
    koibl_queue *q = koibl_queue_new(g, 64);
    koibl_stage *gen = koibl_stage_new(g, hd_gen, &(gen_t){ N, 0, 0 }, sizeof(gen_t));
    koibl_stage *sink = koibl_stage_new(g, hd_sink, &(sink_t){ 0, 0, 0 }, sizeof(sink_t));
    koibl_produce(gen, q, 16);
    koibl_consume(sink, q);
    if (HANDLES_SPREAD && koibl_cells() > 1) koibl_place(sink, 1);
    koibl_run_stats rs = koibl_run(g, (koibl_run_opts){ .workers = 4 });
    sink_t r;
    gen_t gs;
    koibl_state_read(sink, &r, sizeof r);
    koibl_state_read(gen, &gs, sizeof gs);
    koibl_print("handles misuse="); koibl_print_u(HANDLES_MISUSE);
    koibl_print(" n="); koibl_print_u(r.n);
    koibl_print(" spans="); koibl_print_u(gs.spans);
    koibl_print(" bad="); koibl_print_u(r.bad);
    koibl_print(" error="); koibl_print_u(rs.error);
    koibl_print(" cycles="); koibl_print_u(rs.cycles); koibl_print("\n");
    int ok;
    if (HANDLES_MISUSE) ok = rs.error == KOIBL_ERR_HANDLE;
    else ok = !rs.error && r.n == N && !r.bad && r.sum == (uint32_t)((uint64_t)N * (N - 1) / 2);
    koibl_print(ok ? "handles: PASS\n" : "handles: FAIL\n");
    koibl_exit(!ok);
}
