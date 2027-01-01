// A busy shared queue on few stages: 4 producers, one 64-item queue, 2
// consumers, so a cell's four tiles hold them with room to spare. ctxmix
// (57 stages) checks that everything works together; this measures what a
// queue with several producers and consumers costs (milestone16.md 4).
//
//   full:   the consumers work longer on an item than the producers, so the
//           queue is full and the producers take turns
//   even:   both take as long
//   empty:  the producers work longer
//   groups: as full, but the producers emit groups of 6 (koibl_emit_n)
//
// Prints cycles per item for 1-4 workers.
#include "koibl.h"

#ifndef N
#define N 3000                                  // items a producer (a multiple of 6)
#endif
#ifndef CAP
#define CAP 64
#endif
#define PRODUCERS 4
#define CONSUMERS 2
#ifndef SHORT
#define SHORT 4                                 // rounds of work (koibl stages keep them from being optimized out)
#endif
#ifndef LONG
#define LONG 40
#endif

typedef struct { uint32_t id, n, work, group; } prod_t;
typedef struct { uint32_t work, items, sum, x; } cons_t;

static inline uint32_t work(uint32_t x, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) x = x * 1664525u + 1013904223u;
    return x;
}
__stage__ void sq_prod(prod_t *s, koibl_io *io) {
    uint32_t x = s->id;
    if (s->group) {
        int v[6];
        for (uint32_t k = 0; k < s->n; k += 6u) {
            for (uint32_t j = 0; j < 6u; j++) { x = work(x, s->work); v[j] = (int)((k + j) | (x & 1u) << 31); }
            koibl_emit_n(io, 0, v, 6);
        }
    } else
        for (uint32_t k = 0; k < s->n; k++) { x = work(x, s->work); koibl_emit(io, 0, (int)(k | (x & 1u) << 31)); }
}
__stage__ void sq_cons(cons_t *s, koibl_io *io) {
    int v[16], n;
    uint32_t x = 1, sum = 0, items = 0;
    while ((n = koibl_pop(io, 0, v, 16)) > 0)
        for (int i = 0; i < n; i++) { x = work(x, s->work); sum += (uint32_t)v[i] & 0x7fffffffu; items++; }
    s->x = x; s->sum = sum; s->items = items;
}

static uint32_t run(const char *name, int workers, uint32_t pw, uint32_t cw, uint32_t group) {
    koibl_graph *g = koibl_graph_new();
    koibl_queue *q = koibl_queue_new(g, CAP);
    for (uint32_t i = 0; i < PRODUCERS; i++) koibl_produce(koibl_stage_new(g, sq_prod, &(prod_t){ i, N, pw, group }, sizeof(prod_t)), q);
    koibl_stage *c[CONSUMERS];
    for (int i = 0; i < CONSUMERS; i++) koibl_consume(c[i] = koibl_stage_new(g, sq_cons, &(cons_t){ cw, 0, 0, 0 }, sizeof(cons_t)), q);
    const koibl_run_stats rs = koibl_run(g, (koibl_run_opts){ .workers = workers });
    uint32_t items = 0, sum = 0;
    for (int i = 0; i < CONSUMERS; i++) { cons_t s; koibl_state_read(c[i], &s, sizeof s); items += s.items; sum += s.sum; }
    const uint32_t bad = (rs.error != 0) + (items != PRODUCERS * N) + (sum != PRODUCERS * (uint32_t)((uint64_t)N * (N - 1) / 2));
    const uint32_t c10 = (uint32_t)(rs.cycles * 10u / (PRODUCERS * N));
    koibl_print("sharedq "); koibl_print(name); koibl_print(" w="); koibl_print_u((uint64_t)workers);
    koibl_print(" cycles/item="); koibl_print_u(c10 / 10u); koibl_print("."); koibl_print_u(c10 % 10u);
    koibl_print(" steps="); koibl_print_u(rs.steps); koibl_print(" error="); koibl_print_u(rs.error);
    koibl_print(" bad="); koibl_print_u(bad); koibl_print("\n");
    return bad;
}

int main(void) {
    uint32_t bad = 0;
    for (int w = 1; w <= 4; w++) {
        bad += run("full", w, SHORT, LONG, 0);
        bad += run("even", w, SHORT, SHORT, 0);
        bad += run("empty", w, LONG, SHORT, 0);
        bad += run("groups", w, SHORT, LONG, 1);
    }
    koibl_print(bad ? "sharedq: FAIL\n" : "sharedq: PASS\n");
    koibl_exit(bad != 0);
    return 0;
}
