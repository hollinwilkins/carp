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
//          of each. Two more producers put a record of 15 items each into q1,
//          as a group each. The consumer takes an item of q1 for each of
//          small's, so the first record's 15 stay in q1 to the end, less
//          small's items that wait beside q1 or in its buffer while those for
//          q2 don't. q1 has 16 slots: the record that comes second can't fit
//          until small is done, and small must not wait for its turn behind
//          it. small commits each pair (koibl_yield), so few of its items
//          can wait. -DKOIBL__TEST_STRICT hangs here.
//   shut:  4 producers that close their output to a full queue and go on with
//          another one. What they left beside the first queue goes in after
//          they closed it, and they must still be woken.
//   group: 4 producers that mix single items with groups of 2 to 16
//          (koibl_emit_n). Each group must arrive in one piece, whatever part
//          of a commit fits. Every other of these queues has no idle
//          producers, so its producers have lanes.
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
#ifndef REC0                                     // join's two records
#define REC0 15
#endif
#ifndef REC1
#define REC1 15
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
__stage__ void ct_small(prod_t *s, koibl_io *io) {
    for (uint32_t k = 0; k < s->n; k++) {
        koibl_emit(io, 0, word(s->id, k));
        koibl_emit(io, 1, word(s->id, k));
        koibl_yield();
    }
}
__stage__ void ct_one(prod_t *s, koibl_io *io) {
    for (uint32_t k = 0; k < s->n; k++) koibl_emit(io, 0, word(s->id, k));
}
__stage__ void ct_shut(prod_t *s, koibl_io *io) {
    for (uint32_t k = 0; k < s->n; k++) koibl_emit(io, 0, word(s->id, k));
    koibl_close(io, 0);
    for (uint32_t k = 0; k < s->n; k++) { koibl_emit(io, 1, word(s->id, k)); if (!(k & 3u)) koibl_yield(); }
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

// Item k starts a group of len, or is one alone (len 1).
static inline uint32_t group_len(uint32_t id, uint32_t k) { const uint32_t h = (id * 5u + k * 7u) % 23u; return h < 7u ? 1u : h - 6u; }
__stage__ void ct_group(prod_t *s, koibl_io *io) {
    int v[16];
    for (uint32_t k = 0; k < s->n;) {
        const uint32_t len = group_len(s->id, k);
        if (len == 1u) { koibl_emit(io, 0, word(s->id, k++)); continue; }
        for (uint32_t i = 0; i < len; i++) v[i] = word(s->id, k++);
        koibl_emit_n(io, 0, v, (int)len);
        if (k % 11u == 0) koibl_yield();
    }
}
__stage__ void ct_whole(sink_t *s, koibl_io *io) {
    int v[16];
    while (koibl_pop(io, 0, v, 1)) {
        const uint32_t w = (uint32_t)v[0], id = w >> 24, k = w & 0xffffffu;
        if (id >= 8 || k != s->next[id]) { s->bad++; return; }
        const uint32_t len = group_len(id, k);
        if (len > 1u && koibl_pop_n(io, 0, v + 1, (int)len - 1) != (int)len - 1) { s->bad++; return; }
        for (uint32_t i = 1; i < len; i++) if (v[i] != word(id, k + i)) s->bad++;
        s->next[id] += len;
        s->items += len;
    }
}

static void report(const char *name, int workers, koibl_run_stats rs, uint32_t bad) {
    koibl_print("ctxturns "); koibl_print(name);
    koibl_print(" w="); koibl_print_u((uint64_t)workers); koibl_print(" cycles="); koibl_print_u(rs.cycles);
    koibl_print(" error="); koibl_print_u(rs.error); koibl_print(" bad="); koibl_print_u(bad);
}
static void idle(koibl_graph *g, koibl_queue *q) {
    for (int i = 0; i < IDLE; i++) koibl_produce(koibl_stage_new(g, ct_one, &(prod_t){ 0, 0 }, sizeof(prod_t)), q);
}
static uint32_t cross(int workers) {
    koibl_graph *g = koibl_graph_new();
    koibl_stage *sink[GROUPS][2];
    for (int r = 0; r < GROUPS; r++) {
        koibl_queue *q[2];
        for (int i = 0; i < 2; i++) q[i] = koibl_queue_new(g, 16);
        for (uint32_t p = 0; p < 4; p++) {
            koibl_stage *s = koibl_stage_new(g, ct_both, &(prod_t){ p, N }, sizeof(prod_t));
            koibl_produce(s, q[p & 1u]);
            koibl_produce(s, q[~p & 1u]);
        }
        for (uint32_t i = 0; i < 2; i++) {
            koibl_produce(koibl_stage_new(g, ct_one, &(prod_t){ 4 + i, N }, sizeof(prod_t)), q[i]);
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
        const uint32_t rec[2] = { REC0, REC1 };
        for (uint32_t i = 0; i < 2; i++)
            koibl_produce(koibl_stage_new(g, ct_record, &(prod_t){ i, rec[i] }, sizeof(prod_t)), q1);
        koibl_stage *small = koibl_stage_new(g, ct_small, &(prod_t){ 2, N }, sizeof(prod_t));
        koibl_produce(small, q1);
        koibl_produce(small, q2);
        idle(g, q1);
        j[r] = koibl_stage_new(g, ct_join, &(join_t){ .bad = 0 }, sizeof(join_t));
        koibl_consume(j[r], q1);
        koibl_consume(j[r], q2);
    }
    const koibl_run_stats rs = koibl_run(g, (koibl_run_opts){ .workers = workers });
    uint32_t bad = rs.error ? 1000u : 0u;
    for (int r = 0; r < GROUPS; r++) {
        join_t s; koibl_state_read(j[r], &s, sizeof s);
        bad += s.bad + (s.next[0] != REC0) + (s.next[1] != REC1) + (s.next[2] != N);
    }
    report("join", workers, rs, bad);
    koibl_print("\n");
    return bad;
}
static uint32_t shut(int workers) {
    koibl_graph *g = koibl_graph_new();
    koibl_stage *sink[GROUPS][2];
    for (int r = 0; r < GROUPS; r++) {
        koibl_queue *q[2];
        for (int i = 0; i < 2; i++) q[i] = koibl_queue_new(g, 8);
        for (uint32_t p = 0; p < 4; p++) {
            koibl_stage *s = koibl_stage_new(g, ct_shut, &(prod_t){ p, 10 + 3 * p }, sizeof(prod_t));
            koibl_produce(s, q[0]);
            koibl_produce(s, q[1]);
        }
        for (int i = 0; i < 2; i++) {
            sink[r][i] = koibl_stage_new(g, ct_sink, &(sink_t){ { 0 }, 0, 0 }, sizeof(sink_t));
            koibl_consume(sink[r][i], q[i]);
            idle(g, q[i]);
        }
    }
    const koibl_run_stats rs = koibl_run(g, (koibl_run_opts){ .workers = workers });
    uint32_t bad = rs.error ? 1000u : 0u;
    for (int r = 0; r < GROUPS; r++)
        for (int i = 0; i < 2; i++) {
            sink_t s; koibl_state_read(sink[r][i], &s, sizeof s);
            bad += s.bad;
            for (uint32_t p = 0; p < 4; p++) bad += s.next[p] != 10 + 3 * p;
        }
    report("shut", workers, rs, bad);
    koibl_print("\n");
    return bad;
}

static uint32_t group(int workers) {
    koibl_graph *g = koibl_graph_new();
    koibl_stage *sink[GROUPS];
    for (int r = 0; r < GROUPS; r++) {
        koibl_queue *q = koibl_queue_new(g, r & 2 ? 64 : 16);
        for (uint32_t p = 0; p < 4; p++) koibl_produce(koibl_stage_new(g, ct_group, &(prod_t){ p, N }, sizeof(prod_t)), q);
        sink[r] = koibl_stage_new(g, ct_whole, &(sink_t){ { 0 }, 0, 0 }, sizeof(sink_t));
        koibl_consume(sink[r], q);
        if (!(r & 1)) idle(g, q);
    }
    const koibl_run_stats rs = koibl_run(g, (koibl_run_opts){ .workers = workers });
    uint32_t bad = rs.error ? 1000u : 0u;
    for (int r = 0; r < GROUPS; r++) {
        sink_t s; koibl_state_read(sink[r], &s, sizeof s);
        bad += s.bad + (s.items < 4u * N);
        for (int p = 0; p < 4; p++) bad += s.next[p] < N;
    }
    report("group", workers, rs, bad);
    koibl_print("\n");
    return bad;
}

int main(void) {
    uint32_t bad = 0;
    for (int w = FIRST; w <= 4; w++) bad += cross(w) + join(w) + shut(w) + group(w);
    koibl_print(bad ? "ctxturns: FAIL\n" : "ctxturns: PASS\n");
    koibl_exit(bad != 0);
}
