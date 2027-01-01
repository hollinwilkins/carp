// Every way a stage can wait, in one graph with more stages than a cell has
// hardware contexts (docs/planning/milestone16.md): with -DKOIBL_HWCTX some
// stages live in contexts, the rest run on the workers, and they meet in
// the same queues. Plain koibl, so the vanilla version and the CPU backend
// check the test itself.
//
//   few:   5 gens -> one queue -> merge       records of 1-7 words, kept whole
//   many:  12 gens -> one queue -> merge      more producers than lanes
//   share: 2 gens -> one queue -> 2 tallies   several consumers
//   lines: src -> relay -> relay -> sink, LINES times
//   any:   3 gens of different lengths -> their own queues -> koibl_pop_any
//   shut:  a stage that closes output 0 half way and goes on with output 1
//   word:  a stage that waits on a word (koibl_yield_on) another one adds to
//
// -DSPREAD=SEED places the stages in the machine's cells, at random (the
// run's worker count changes the choice too), but for the ends of a queue
// with several consumers and of the word, which must share a cell.
//
// A record is a header (gen << 24 | number << 8 | words) and words - 1
// copies of it, each plus its place.
#include "koibl.h"

#ifndef N
#define N 600
#endif
#ifndef LINES
#define LINES 6
#endif
#ifdef SPREAD
#define CAP(n) ((n) < 64 ? 64 : (n))         // KOIBL_BRIDGE_MAX_BATCH: a queue may need a bridge
#else
#define CAP(n) (n)
#endif
#ifndef BOUND
#define BOUND 7                              // the record producers' bounds: this, + 1 and + 2
#endif
#define FEW 5
#ifndef MANY
#define MANY 12
#endif

typedef struct { uint32_t id, n; } gen_t;
typedef struct { uint32_t next[16], bad, items, records; } merge_t;
typedef struct { uint32_t items, sum; } tally_t;
typedef struct { uint32_t n; } src_t;
typedef struct { uint32_t next, bad; } sink_t;
typedef struct { uint32_t next[3], bad, items; } any_t;
typedef struct { koibl_dptr word; uint32_t n, seen, bad; } word_t;

static inline int rec_len(uint32_t id, uint32_t k) { return 1 + (int)((id * 3u + k) % 7u); }

__stage__ void cm_gen(gen_t *s, koibl_io *io) {
    for (uint32_t k = 0; k < s->n; k++) {
        int v[7];
        const int len = rec_len(s->id, k);
        for (int j = 0; j < len; j++) v[j] = (int)((s->id << 24 | k << 8 | (uint32_t)len) + (uint32_t)j);
        koibl_emit_n(io, 0, v, len);
        if (k % 31u == s->id) koibl_yield();
    }
}

__stage__ void cm_merge(merge_t *s, koibl_io *io) {
    int v[7];
    while (koibl_pop(io, 0, v, 1)) {
        const uint32_t h = (uint32_t)v[0], id = h >> 24, k = h >> 8 & 0xffffu;
        const int len = (int)(h & 255u);
        s->records++;
        if (id >= 16 || k != s->next[id] || len != rec_len(id, k)) { s->bad++; return; }
        s->next[id]++;
        if (len > 1 && koibl_pop_n(io, 0, v + 1, len - 1) != len - 1) { s->bad++; return; }
        for (int j = 1; j < len; j++) if ((uint32_t)v[j] != h + (uint32_t)j) s->bad++;
        s->items += (uint32_t)len;
    }
}

__stage__ void cm_tally(tally_t *s, koibl_io *io) {
    int v[5], n;
    while ((n = koibl_pop(io, 0, v, 5)) > 0) {
        for (int i = 0; i < n; i++) s->sum += (uint32_t)v[i];
        s->items += (uint32_t)n;
    }
}

__stage__ void cm_src(src_t *s, koibl_io *io) {
    for (uint32_t k = 0; k < s->n; k++) koibl_emit(io, 0, (int)k);
}
__stage__ void cm_relay(void *s, koibl_io *io) {
    (void)s;
    int v[11], n;                       // not the queue's bound: frames move around the rings
    while ((n = koibl_pop(io, 0, v, 11)) > 0)
        for (int i = 0; i < n; i++) koibl_emit(io, 0, v[i] + 1);
}
__stage__ void cm_sink(sink_t *s, koibl_io *io) {
    int v[16], n;
    while ((n = koibl_pop(io, 0, v, 16)) > 0)
        for (int i = 0; i < n; i++) if ((uint32_t)v[i] != 2u + s->next++) s->bad++;
}

__stage__ void cm_any(any_t *s, koibl_io *io) {
    int v[6], n, in;
    while ((n = koibl_pop_any(io, &in, v, 6)) > 0) {
        for (int i = 0; i < n; i++) if ((uint32_t)v[i] != s->next[in]++) s->bad++;
        s->items += (uint32_t)n;
    }
}

// n items on each output, output 0 closed before output 1's second half.
__stage__ void cm_shut(src_t *s, koibl_io *io) {
    for (uint32_t k = 0; k < s->n / 2u; k++) { koibl_emit(io, 0, (int)k + 2); koibl_emit(io, 1, (int)k + 2); }
    for (uint32_t k = s->n / 2u; k < s->n; k++) koibl_emit(io, 0, (int)k + 2);
    koibl_close(io, 0);
    for (uint32_t k = s->n / 2u; k < s->n; k++) koibl_emit(io, 1, (int)k + 2);
}

__stage__ void cm_adder(word_t *s, koibl_io *io) {
    int32_t *w = koibl_ptr(s->word);
    int v[4], n;
    while ((n = koibl_pop(io, 0, v, 4)) > 0) koibl_atomic_add(w, n);
}
__stage__ void cm_waiter(word_t *s, koibl_io *io) {
    (void)io;
    const volatile int32_t *w = koibl_ptr(s->word);
    int32_t seen = 0;
    while ((uint32_t)seen < s->n) {
        koibl_yield_on(w, seen);
        const int32_t now = *w;
        if (now <= seen) s->bad++;
        seen = now;
    }
    s->seen = (uint32_t)seen;
}

static uint32_t gen_words(uint32_t id, uint32_t n) {
    uint32_t t = 0;
    for (uint32_t k = 0; k < n; k++) t += (uint32_t)rec_len(id, k);
    return t;
}
static uint32_t gen_sum(uint32_t id, uint32_t n) {
    uint32_t t = 0;
    for (uint32_t k = 0; k < n; k++)
        for (uint32_t j = 0, len = (uint32_t)rec_len(id, k); j < len; j++) t += (id << 24 | k << 8 | len) + j;
    return t;
}
static uint32_t rnd;
static koibl_stage *stage_in(koibl_stage *s) {      // SPREAD: in any cell
#ifdef SPREAD
    rnd = rnd * 1664525u + 1013904223u;
    koibl_place(s, (int)((rnd >> 16) % (uint32_t)koibl_cells()));
#endif
    return s;
}
static koibl_stage *gen(koibl_graph *g, koibl_queue *q, uint32_t id, int bound) {
    koibl_stage *s = stage_in(koibl_stage_new(g, cm_gen, &(gen_t){ id, N }, sizeof(gen_t)));
    koibl_produce(s, q, bound);
    return s;
}

static uint32_t run(int workers) {
    koibl_graph *g = koibl_graph_new();
    koibl_stage *merge[2], *tally[2], *sink[LINES + 2], *any, *waiter;
    const uint32_t gens[2] = { FEW, MANY };
#ifdef SPREAD
    rnd = 977u * (SPREAD) + (uint32_t)workers;
#endif
    for (int m = 0; m < 2; m++) {
        koibl_queue *q = koibl_queue_new(g, CAP(64));
        for (uint32_t i = 0; i < gens[m]; i++) gen(g, q, i, BOUND + (int)i % 3);
        merge[m] = stage_in(koibl_stage_new(g, cm_merge, &(merge_t){ { 0 }, 0, 0, 0 }, sizeof(merge_t)));
        koibl_consume(merge[m], q);
    }
    koibl_queue *qs = koibl_queue_new(g, CAP(32));
    gen(g, qs, 1, 8); gen(g, qs, 2, 7);
    for (int i = 0; i < 2; i++) {
        tally[i] = stage_in(koibl_stage_new(g, cm_tally, &(tally_t){ 0, 0 }, sizeof(tally_t)));
        koibl_consume(tally[i], qs);
    }
    for (int l = 0; l < LINES; l++) {
        koibl_queue *q[3];
        for (int k = 0; k < 3; k++) q[k] = koibl_queue_new(g, CAP(16 << (l % 3)));
        koibl_stage *a = stage_in(koibl_stage_new(g, cm_src, &(src_t){ N }, sizeof(src_t)));
        koibl_produce(a, q[0], 16);
        for (int k = 0; k < 2; k++) {
            koibl_stage *r = stage_in(koibl_stage_new(g, cm_relay, 0, 0));
            koibl_consume(r, q[k]);
            koibl_produce(r, q[k + 1], 5 + l);
            koibl_batch(r, 1 + 3 * k);
        }
        sink[l] = stage_in(koibl_stage_new(g, cm_sink, &(sink_t){ 0, 0 }, sizeof(sink_t)));
        koibl_consume(sink[l], q[2]);
    }
    any = stage_in(koibl_stage_new(g, cm_any, &(any_t){ { 0 }, 0, 0 }, sizeof(any_t)));
    for (uint32_t i = 0; i < 3; i++) {
        koibl_queue *q = koibl_queue_new(g, CAP(16));
        koibl_stage *a = stage_in(koibl_stage_new(g, cm_src, &(src_t){ N * i * i / 4u }, sizeof(src_t)));   // the first is empty
        koibl_produce(a, q, 4);
        koibl_consume(any, q);
    }
    koibl_stage *shut = stage_in(koibl_stage_new(g, cm_shut, &(src_t){ N }, sizeof(src_t)));
    for (int o = 0; o < 2; o++) {
        koibl_queue *q = koibl_queue_new(g, CAP(32));
        koibl_produce(shut, q, 9);
        sink[LINES + o] = stage_in(koibl_stage_new(g, cm_sink, &(sink_t){ 0, 0 }, sizeof(sink_t)));
        koibl_consume(sink[LINES + o], q);
    }
    const koibl_dptr word = koibl_alloc(4);
    koibl_write(word, &(int32_t){ 0 }, 4);
    koibl_queue *qw = koibl_queue_new(g, CAP(16));
    koibl_stage *ws = stage_in(koibl_stage_new(g, cm_src, &(src_t){ N }, sizeof(src_t)));
    koibl_produce(ws, qw, 4);
    koibl_stage *adder = stage_in(koibl_stage_new(g, cm_adder, &(word_t){ word, N, 0, 0 }, sizeof(word_t)));
    koibl_consume(adder, qw);
    waiter = stage_in(koibl_stage_new(g, cm_waiter, &(word_t){ word, N, 0, 0 }, sizeof(word_t)));

    koibl_place(tally[0], 0); koibl_place(tally[1], 0);
    koibl_place(adder, 0); koibl_place(waiter, 0);
    const koibl_run_stats rs = koibl_run(g, (koibl_run_opts){ .workers = workers });
    uint32_t bad = rs.error ? 1000u : 0u;
    for (int m = 0; m < 2; m++) {
        merge_t s; koibl_state_read(merge[m], &s, sizeof s);
        uint32_t want = 0;
        for (uint32_t i = 0; i < gens[m]; i++) { want += gen_words(i, N); bad += s.next[i] != N; }
        bad += s.bad + (s.items != want);
    }
    tally_t t = { 0, 0 };
    for (int i = 0; i < 2; i++) { tally_t s; koibl_state_read(tally[i], &s, sizeof s); t.items += s.items; t.sum += s.sum; }
    bad += t.items != gen_words(1, N) + gen_words(2, N);
    bad += t.sum != gen_sum(1, N) + gen_sum(2, N);
    for (int l = 0; l < LINES + 2; l++) { sink_t s; koibl_state_read(sink[l], &s, sizeof s); bad += s.bad + (s.next != N); }
    any_t a; koibl_state_read(any, &a, sizeof a);
    bad += a.bad + (a.next[0] != 0) + (a.next[1] != N / 4u) + (a.next[2] != N);
    word_t w; koibl_state_read(waiter, &w, sizeof w);
    bad += w.bad + (w.seen != N);
    koibl_print("ctxmix w="); koibl_print_u((uint64_t)workers);
    koibl_print(" cycles="); koibl_print_u(rs.cycles); koibl_print(" steps="); koibl_print_u(rs.steps);
    koibl_print(" error="); koibl_print_u(rs.error); koibl_print(" bad="); koibl_print_u(bad); koibl_print("\n");
    return bad;
}

int main(void) {
    uint32_t bad = 0;
    for (int w = 1; w <= 4; w++) bad += run(w);
    koibl_print(bad ? "ctxmix: FAIL\n" : "ctxmix: PASS\n");
    koibl_exit(bad != 0);
}
