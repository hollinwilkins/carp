// Producers that take turns in a full queue (koibl__hand_out, -DKOIBL_HWCTX;
// docs/planning/milestone16.md): the two ways a stalled round could stop a
// graph that runs without rounds. Plain koibl, so the vanilla version and
// the CPU backend check that the graphs themselves can't deadlock.
//
//   cross: 4 producers, each with an output to both of two small queues, half
//          of them in the other order, and one more producer on each queue.
//          A producer that kept its room in one queue while it waits for its
//          turn in the other would stop them all.
//   join:  small -> q1 and q2, an item each, to one consumer that takes one
//          of each. Two more producers put a record each into q1, of 4 and of
//          14 items. The consumer takes an item of q1 for each of small's, so
//          that many stay in q1 to the end, less one while small's item for
//          q1 waits beside it and the one for q2 doesn't. q1 has 16 slots:
//          the record that comes second can't fit until small is done, and
//          small must not wait for its turn behind it. -DKOIBL__TEST_STRICT hangs here.
//
// Each graph GROUPS times, so that some stages are in contexts and some on
// the workers. Each queue but q2 also has IDLE producers without items: with
// more producers than a context has lanes it is a koibl_mpmc.
#include "koibl.h"

#ifndef N
#define N 400
#endif
#ifndef IDLE
#define IDLE 5
#endif
#ifndef GROUPS
#define GROUPS 4
#endif
#ifndef FIRST                                    // workers of the first run
#define FIRST 1
#endif

typedef struct { uint32_t id, n; } prod_t;
typedef struct { uint32_t next[8], bad, items; } sink_t;
typedef struct { uint32_t next[3], bad, items; } join_t;

static inline int word(uint32_t id, uint32_t k) { return (int)(id << 24 | k); }

__stage__ void ct_both(prod_t *s, koibl_io *io) {
    for (uint32_t k = 0; k < s->n; k++) {
        koibl_emit(io, 0, word(s->id, k));
        koibl_emit(io, 1, word(s->id, k));
    }
}
__stage__ void ct_one(prod_t *s, koibl_io *io) {
    for (uint32_t k = 0; k < s->n; k++) koibl_emit(io, 0, word(s->id, k));
}
__stage__ void ct_record(prod_t *s, koibl_io *io) {
    int v[16];
    for (uint32_t k = 0; k < s->n; k++) v[k] = word(s->id, k);
    koibl_emit_n(io, 0, v, (int)s->n);
}
__stage__ void ct_sink(sink_t *s, koibl_io *io) {
    int v[3], n;
    while ((n = koibl_pop(io, 0, v, 3)) > 0)
        for (int i = 0; i < n; i++) {
            const uint32_t w = (uint32_t)v[i], id = w >> 24;
            if (id >= 8 || (w & 0xffffffu) != s->next[id]++) s->bad++;
            s->items++;
        }
}
static inline void join_item(join_t *s, int v) {
    const uint32_t w = (uint32_t)v, id = w >> 24;
    if (id >= 3 || (w & 0xffffffu) != s->next[id]++) s->bad++;
    s->items++;
}
__stage__ void ct_join(join_t *s, koibl_io *io) {
    int v;
    uint32_t k = 0;
    while (koibl_pop(io, 1, &v, 1)) {
        if (v != word(2, k++)) s->bad++;
        if (!koibl_pop(io, 0, &v, 1)) { s->bad++; return; }
        join_item(s, v);
    }
    while (koibl_pop(io, 0, &v, 1)) join_item(s, v);
}

static void report(const char *name, int workers, koibl_run_stats rs, uint32_t bad) {
    koibl_print("ctxturns "); koibl_print(name);
    koibl_print(" w="); koibl_print_u((uint64_t)workers); koibl_print(" cycles="); koibl_print_u(rs.cycles);
    koibl_print(" error="); koibl_print_u(rs.error); koibl_print(" bad="); koibl_print_u(bad);
}
static void idle(koibl_graph *g, koibl_queue *q) {
    for (int i = 0; i < IDLE; i++) koibl_produce(koibl_stage_new(g, ct_one, &(prod_t){ 0, 0 }, sizeof(prod_t)), q, 1);
}
static uint32_t cross(int workers) {
    koibl_graph *g = koibl_graph_new();
    koibl_stage *sink[GROUPS][2];
    for (int r = 0; r < GROUPS; r++) {
        koibl_queue *q[2];
        for (int i = 0; i < 2; i++) q[i] = koibl_queue_new(g, 16);
        for (uint32_t p = 0; p < 4; p++) {
            koibl_stage *s = koibl_stage_new(g, ct_both, &(prod_t){ p, N }, sizeof(prod_t));
            koibl_produce(s, q[p & 1u], 5 + (int)p);
            koibl_produce(s, q[~p & 1u], 8 - (int)p);
        }
        for (uint32_t i = 0; i < 2; i++) {
            koibl_produce(koibl_stage_new(g, ct_one, &(prod_t){ 4 + i, N }, sizeof(prod_t)), q[i], 6);
            sink[r][i] = koibl_stage_new(g, ct_sink, &(sink_t){ { 0 }, 0, 0 }, sizeof(sink_t));
            koibl_consume(sink[r][i], q[i]);
            idle(g, q[i]);
        }
    }
    const koibl_run_stats rs = koibl_run(g, (koibl_run_opts){ .workers = workers });
    uint32_t bad = rs.error ? 1000u : 0u;
    for (int r = 0; r < GROUPS; r++)
        for (uint32_t i = 0; i < 2; i++) {
            sink_t s; koibl_state_read(sink[r][i], &s, sizeof s);
            bad += s.bad + (s.items != 5u * N) + (s.next[4 + i] != N);
            for (int p = 0; p < 4; p++) bad += s.next[p] != N;
        }
    report("cross", workers, rs, bad);
    koibl_print("\n");
    return bad;
}
static uint32_t join(int workers) {
    koibl_graph *g = koibl_graph_new();
    koibl_stage *j[GROUPS];
    for (int r = 0; r < GROUPS; r++) {
        koibl_queue *q1 = koibl_queue_new(g, 16), *q2 = koibl_queue_new(g, 16);
        const uint32_t rec[2] = { 4, 14 };
        for (uint32_t i = 0; i < 2; i++)
            koibl_produce(koibl_stage_new(g, ct_record, &(prod_t){ i, rec[i] }, sizeof(prod_t)), q1, (int)rec[i]);
        koibl_stage *small = koibl_stage_new(g, ct_both, &(prod_t){ 2, N }, sizeof(prod_t));
        koibl_produce(small, q1, 1);
        koibl_produce(small, q2, 1);
        idle(g, q1);
        j[r] = koibl_stage_new(g, ct_join, &(join_t){ .bad = 0 }, sizeof(join_t));
        koibl_consume(j[r], q1);
        koibl_consume(j[r], q2);
    }
    const koibl_run_stats rs = koibl_run(g, (koibl_run_opts){ .workers = workers });
    uint32_t bad = rs.error ? 1000u : 0u;
    for (int r = 0; r < GROUPS; r++) {
        join_t s; koibl_state_read(j[r], &s, sizeof s);
        bad += s.bad + (s.next[0] != 4u) + (s.next[1] != 14u) + (s.next[2] != N);
    }
    report("join", workers, rs, bad);
    koibl_print("\n");
    return bad;
}

int main(void) {
    uint32_t bad = 0;
    for (int w = FIRST; w <= 4; w++) bad += cross(w) + join(w);
    koibl_print(bad ? "ctxturns: FAIL\n" : "ctxturns: PASS\n");
    koibl_exit(bad != 0);
}
