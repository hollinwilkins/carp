// Groups across bridges between cells: what one koibl_emit_n put in a queue
// arrives together and in order, whatever else its other producers send.
//
// Nine producers (more than a consumer has lanes, so with -DKOIBL_HWCTX the
// queues stay in DRAM and need bridges too) emit to three queues, each with
// one consumer in cell 0. A producer picks a queue and a size, 1 to `most`
// items, again and again. `far` of them are in cell 1:
//
//   far 1:  it writes the rings itself
//   far 5:  through q_p and send, and the recv shares q with four others
//   far 9:  the ring alone feeds q
//
// A group's first item says who sent it, its size and its number there; the
// others follow from it. Runs with queues of several sizes and 1-4 workers.
#include "koibl.h"

#ifndef N
#define N 400                                   // groups a producer
#endif
#define PRODUCERS 9
#define QUEUES 3

typedef struct { uint32_t id, n, most; } prod_t;
typedef struct { uint32_t items, groups, bad, seq[PRODUCERS]; } cons_t;

static inline uint32_t next(uint32_t x) { x ^= x << 13; x ^= x >> 17; return x ^ x << 5; }
static inline uint32_t pattern(uint32_t head, uint32_t j) { return (head ^ j * 0x01010101u) | 0x80000000u; }

__stage__ void br_prod(prod_t *s, koibl_io *io) {
    int v[40];
    uint32_t x = s->id * 7919u + 1u, seq[QUEUES] = { 0 };
    for (uint32_t k = 0; k < s->n; k++) {
        x = next(x);
        const uint32_t o = (x >> 8) % QUEUES, n = x & 1u ? 1u : 1u + (x >> 16) % s->most;
        const uint32_t head = s->id << 24 | n << 16 | seq[o]++;
        if (n == 1u) { koibl_emit(io, (int)o, (int)head); continue; }
        v[0] = (int)head;
        for (uint32_t j = 1; j < n; j++) v[j] = (int)pattern(head, j);
        koibl_emit_n(io, (int)o, v, (int)n);
    }
}
__stage__ void br_cons(cons_t *s, koibl_io *io) {
    int v[24], n;
    uint32_t head = 0, at = 0, len = 0, items = 0, groups = 0, bad = 0;
    while ((n = koibl_pop(io, 0, v, 24)) > 0)
        for (int i = 0; i < n; i++, items++) {
            const uint32_t w = (uint32_t)v[i];
            if (at < len) { bad += w != pattern(head, at); at++; continue; }
            head = w; at = 1; len = w >> 16 & 255u; groups++;
            const uint32_t id = w >> 24;
            if (id >= PRODUCERS || !len) { bad++; len = 0; continue; }
            bad += s->seq[id]++ != (w & 0xffffu);
        }
    s->items = items; s->groups = groups; s->bad = bad + (at != len);
}

static uint32_t run(int workers, int far, int cap, uint32_t most) {
    koibl_graph *g = koibl_graph_new();
    koibl_queue *q[QUEUES];
    koibl_stage *c[QUEUES];
    for (int i = 0; i < QUEUES; i++) q[i] = koibl_queue_new(g, cap);
    for (int i = 0; i < PRODUCERS; i++) {
        koibl_stage *p = koibl_stage_new(g, br_prod, &(prod_t){ (uint32_t)i, N, most }, sizeof(prod_t));
        if (i >= PRODUCERS - far) koibl_place(p, koibl_cells() - 1);
        for (int o = 0; o < QUEUES; o++) koibl_produce(p, q[o]);
    }
    for (int i = 0; i < QUEUES; i++) koibl_consume(c[i] = koibl_stage_new(g, br_cons, &(cons_t){ 0 }, sizeof(cons_t)), q[i]);
    const koibl_run_stats rs = koibl_run(g, (koibl_run_opts){ .workers = workers });
    uint32_t items = 0, groups = 0, bad = 0;
    for (int i = 0; i < QUEUES; i++) { cons_t s; koibl_state_read(c[i], &s, sizeof s); items += s.items; groups += s.groups; bad += s.bad; }
    bad += (rs.error != 0) + (groups != PRODUCERS * N);
    const uint32_t c10 = (uint32_t)(rs.cycles * 10u / (items ? items : 1u));
    koibl_print("bridge w="); koibl_print_u((uint64_t)workers);
    koibl_print(" far="); koibl_print_u((uint64_t)far);
    koibl_print(" cap="); koibl_print_u((uint64_t)cap);
    koibl_print(" most="); koibl_print_u(most);
    koibl_print(" cycles/item="); koibl_print_u(c10 / 10u); koibl_print("."); koibl_print_u(c10 % 10u);
    koibl_print(" error="); koibl_print_u(rs.error);
    koibl_print(" bad="); koibl_print_u(bad); koibl_print("\n");
    return bad;
}

int main(void) {
    static const struct { int cap; uint32_t most; } size[] __attribute__((unused)) = { { 4, 3 }, { 32, 8 }, { 64, 16 }, { 256, 40 } };
    uint32_t bad = 0;
#ifdef ONLY                                     // one case again and again: -DONLY=w,far,cap,most -DTIMES=n
    for (int i = 0; i < TIMES; i++) bad += run(ONLY);
#else
    for (int w = 1; w <= 4; w++)
        for (int far = 1; far <= PRODUCERS; far += 4)
            for (unsigned i = 0; i < sizeof size / sizeof size[0]; i++) bad += run(w, far, size[i].cap, size[i].most);
#endif
    koibl_print(bad ? "bridge: FAIL\n" : "bridge: PASS\n");
    koibl_exit(bad != 0);
    return 0;
}
