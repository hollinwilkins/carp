// Parallel exclusive scan, three ways (docs/planning/milestone10.md 4.1).
//
//   J  prod[PROD] --(ticket, block total)--> owner: the join releases tickets
//      in order and the owner writes every item's prefix (serial: N items)
//   R  prod[PROD] writes its block's local prefixes, then --(ticket, total)-->
//      owner --(ticket, prefix)--> prop[PROD], which adds the prefix to the
//      block (serial: one combine per ticket)
//   L  prod[PROD] alone: decoupled look-back (koibl_lookback): no owner
//
// The host writes N values to DRAM and checks out[] against a sequential
// exclusive scan. Knobs: -DVARIANT=J|R|L (as 'J', 'R', 'L'), -DK items per
// ticket, -DPROD producer instances, -DSLOW (one item in SLOW does 100 times
// the work; 0: even), -DWORKERS (one run with that many workers; default 1-4), -DWORK (the work per item), -DMONOID_AFFINE (x -> ax+b
// mod 2^32, two words, instead of a 32-bit add), -DN.
#include "koibl.h"

#ifndef VARIANT
#define VARIANT 'J'
#endif
#ifndef N
#define N 4096
#endif
#ifndef K
#define K 16
#endif
#ifndef PROD
#define PROD 3
#endif
#ifndef SLOW
#define SLOW 0
#endif
#ifndef WORK
#define WORK 8
#endif
#define WINDOW 64             // the join's (and look-back ring's) tickets, a power of two
#define TICKETS ((N + K - 1) / K)

#include "pscan_monoid.h"     // mv, mv_op, MV_ID, MW and the join, scan_*

typedef struct { koibl_dptr in, out, counter, join; } prod_t;
typedef struct { koibl_dptr in, out, join; uint32_t error; } owner_t;
typedef struct { koibl_dptr out; } prop_t;

// An item's work: WORK steps (100 times that for one item in SLOW), which
// leave its value alone.
static inline void work(uint32_t i) {
    uint32_t n = WORK;
    if (SLOW && i % SLOW == 0) n *= 100;
    volatile uint32_t x = i;
    for (uint32_t k = 0; k < n; k++) x = x * 1664525u + 1013904223u;
}

static inline void block_of(uint32_t s, uint32_t *lo, uint32_t *hi) {
    *lo = s * K;
    *hi = *lo + K < N ? *lo + K : N;
}

static inline void send(koibl_io *io, int o, uint32_t s, mv v) {
    int r[1 + MW];
    r[0] = (int)s;
    __builtin_memcpy(&r[1], &v, sizeof v);
    koibl_emit_n(io, o, r, 1 + MW);
}

// waits until the join's window admits ticket s
static inline void admit(const koibl_join_head *j, uint32_t s) {
    for (;;) {
        const int32_t h = j->h;
        if (koibl_join_admits(j, s)) return;
        koibl_yield_on(&j->h, h);
    }
}

__stage__ void ps_prod(prod_t *st, koibl_io *io) {
    const mv *in = (const mv *)koibl_ptr(st->in);
    mv *out = (mv *)koibl_ptr(st->out);
    const koibl_join_head *j = (const koibl_join_head *)koibl_ptr(st->join);
    (void)out; (void)j;
    for (;;) {
        const uint32_t s = koibl_ticket_take(st->counter);
        if (s >= TICKETS) break;
        uint32_t lo, hi;
        block_of(s, &lo, &hi);
        mv t = MV_ID;
#if VARIANT == 'J'
        for (uint32_t i = lo; i < hi; i++) { work(i); t = mv_op(t, in[i]); }
        admit(j, s);
        send(io, 0, s, t);
#elif VARIANT == 'R'
        for (uint32_t i = lo; i < hi; i++) { work(i); out[i] = t; t = mv_op(t, in[i]); }
        admit(j, s);
        send(io, 0, s, t);
#elif VARIANT == 'L'
        koibl_lookback *lb = (koibl_lookback *)koibl_ptr(st->join);
        for (uint32_t i = lo; i < hi; i++) { work(i); out[i] = t; t = mv_op(t, in[i]); }
        mv p;
        KOIBL_LOOKBACK_SCAN(lb, s, mv, mv_op, MV_ID, t, p);   // p: every ticket before s
        for (uint32_t i = lo; i < hi; i++) out[i] = mv_op(p, out[i]);
#endif
    }
}

#if VARIANT == 'J' || VARIANT == 'R'
__stage__ void ps_owner(owner_t *st, koibl_io *io) {
    const mv *in = (const mv *)koibl_ptr(st->in);
    mv *out = (mv *)koibl_ptr(st->out);
    scan_join *j = (scan_join *)koibl_ptr(st->join);
    (void)in; (void)out;
    scan_init(j, WINDOW, MV_ID);
    int r[1 + MW];
    while (koibl_pop_n(io, 0, r, 1 + MW) == 1 + MW) {
        mv v;
        __builtin_memcpy(&v, &r[1], sizeof v);
        scan_insert(j, (uint32_t)r[0], v);
        while (scan_ready(j)) {
            const uint32_t s = koibl_join_h(&j->hd);
            const mv p = scan_pop(j);
#if VARIANT == 'J'
            uint32_t lo, hi;
            block_of(s, &lo, &hi);
            mv acc = p;
            for (uint32_t i = lo; i < hi; i++) { out[i] = acc; acc = mv_op(acc, in[i]); }
#else
            send(io, 0, s, p);
#endif
        }
    }
    st->error = j->hd.error;
}
#endif

#if VARIANT == 'R'
__stage__ void ps_prop(prop_t *st, koibl_io *io) {
    mv *out = (mv *)koibl_ptr(st->out);
    int r[1 + MW];
    while (koibl_pop_n(io, 0, r, 1 + MW) == 1 + MW) {
        mv p;
        __builtin_memcpy(&p, &r[1], sizeof p);
        uint32_t lo, hi;
        block_of((uint32_t)r[0], &lo, &hi);
        for (uint32_t i = lo; i < hi; i++) out[i] = mv_op(p, out[i]);
    }
}
#endif

static uint32_t rng = 12345;
static uint32_t rnd(void) { rng = rng * 1664525u + 1013904223u; return rng >> 4; }

static mv in_h[N], out_h[N];

int main(void) {
    for (uint32_t i = 0; i < N; i++) {
#ifdef MONOID_AFFINE
        in_h[i] = (mv){ rnd() | 1u, rnd() };
#else
        in_h[i] = rnd();
#endif
    }
    const koibl_dptr in = koibl_alloc(sizeof in_h), out = koibl_alloc(sizeof out_h), counter = koibl_alloc(4);
    koibl_write(in, in_h, sizeof in_h);
    int bad_runs = 0;
#ifdef WORKERS
    for (int workers = WORKERS; workers <= WORKERS; workers++) {   // a sweep's one run
#else
    for (int workers = 1; workers <= 4; workers++) {
#endif
        const int32_t zero = 0;
        koibl_write(counter, &zero, 4);
        __builtin_memset(out_h, 0xa5, sizeof out_h);
        koibl_write(out, out_h, sizeof out_h);
#if VARIANT == 'L'
        const koibl_dptr join = koibl_alloc(koibl_lookback_bytes(TICKETS, MW));
        koibl_lookback_setup(join, TICKETS, MW);
#else
        const koibl_dptr join = koibl_alloc(scan_bytes(WINDOW));
        koibl_join_setup(join, WINDOW);
#endif
        koibl_graph *g = koibl_graph_new();
        koibl_queue *tot = VARIANT == 'L' ? 0 : koibl_queue_new(g, 64);
        for (int p = 0; p < PROD; p++) {
            koibl_stage *s = koibl_stage_new(g, ps_prod, &(prod_t){ in, out, counter, join }, sizeof(prod_t));
            if (tot) koibl_produce(s, tot, 16);
        }
        koibl_stage *own = 0;
#if VARIANT == 'J' || VARIANT == 'R'
        own = koibl_stage_new(g, ps_owner, &(owner_t){ in, out, join, 0 }, sizeof(owner_t));
        koibl_consume(own, tot);
#endif
#if VARIANT == 'R'
        koibl_queue *pre = koibl_queue_new(g, 64);
        koibl_produce(own, pre, 16);
        for (int p = 0; p < PROD; p++) koibl_consume(koibl_stage_new(g, ps_prop, &(prop_t){ out }, sizeof(prop_t)), pre);
#endif
        koibl_run_stats rs = koibl_run(g, (koibl_run_opts){ .workers = workers });
        koibl_read(out_h, out, sizeof out_h);
        uint32_t errors = rs.error ? 1000u : 0u;
#if VARIANT == 'J' || VARIANT == 'R'
        owner_t o;
        koibl_state_read(own, &o, sizeof o);
        if (o.error) errors += 1000u;
#endif
        mv acc = MV_ID;
        for (uint32_t i = 0; i < N; i++) {
            if (__builtin_memcmp(&out_h[i], &acc, sizeof acc)) errors++;
            acc = mv_op(acc, in_h[i]);
        }
        koibl_print("pscan "); koibl_print((const char[]){ (char)VARIANT, 0 });
        koibl_print(" " MONOID_NAME " w="); koibl_print_u((uint64_t)workers);
        koibl_print(" K="); koibl_print_u(K); koibl_print(" prod="); koibl_print_u(PROD);
        koibl_print(" slow="); koibl_print_u(SLOW);
        koibl_print(" cycles="); koibl_print_u(rs.cycles);
        koibl_print(" per_item_x100="); koibl_print_u(rs.cycles * 100 / N);
        koibl_print(" steps="); koibl_print_u(rs.steps);
        koibl_print(" errors="); koibl_print_u(errors); koibl_print("\n");
        bad_runs += errors != 0;
    }
    koibl_print(bad_runs ? "pscan: FAIL\n" : "pscan: PASS\n");
    koibl_exit(bad_runs != 0);
}
