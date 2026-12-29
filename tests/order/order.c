// koibl.h's ordered joins (docs/research/r15-ordered-queues.md, plan step 1).
//
// Graph S (monoid join, exclusive scan):
//   prod[NP] --(ticket, value)--> scan --(ticket, prefix)--> check
// The values are affine maps x -> a x + b (mod 2^32), composed in ticket
// order: associative, not commutative, so a wrong order shows.
//
// Graph C (concatenation join):
//   cprod[NP] --(ticket, chunk | close)--> reorder --words--> ccheck
// Ticket s makes len(s) words s << 12 | i (some empty, some several chunks
// long) into chunks of a small pool, so producers of younger tickets run out
// of chunks and must leave the reserve to the head's producer.
//
// Producers take tickets from a counter, two at a time, and favour the
// younger, so tickets finish out of order on any scheduler, one worker
// included. check and ccheck compare with the sequential result.
#include "koibl.h"
#include "order_monoid.h"

#ifndef N_TICKETS
#define N_TICKETS 400
#endif
#define NP 3               // producers
#define JW 8                // join window (tickets)
#define CW 16              // chunk words
#define POOL 8             // chunks
#define KEEP 2             // chunks only the head's producer may take

/* ------------------------------------------------------------ graph S */

// A producer holds two tickets and sends the younger first when the window
// admits it: tickets arrive out of order on any scheduler.
typedef struct { koibl_dptr counter, join; uint32_t n; } prod_t;
typedef struct { koibl_dptr join; uint32_t n, inserted, ahead, released, total_a, total_b, error; } scan_t;
typedef struct { uint32_t n, next, acc_a, acc_b, errors; } check_t;

__stage__ void s_prod(prod_t *st, koibl_io *io) {
    const koibl_join_head *j = (const koibl_join_head *)koibl_ptr(st->join);
    uint32_t s[2], has[2] = { 0, 0 };
    for (;;) {
        for (int k = 0; k < 2; k++)
            if (!has[k]) {
                const uint32_t t = koibl_ticket_take(st->counter);
                if (t >= st->n) break;
                s[k] = t;
                has[k] = 1;
            }
        if (!has[0] && !has[1]) return;
        const int32_t h = j->h;          // before the checks: a later change wakes us
        // the younger of the two if admitted, else the older
        int k = has[0] && has[1] ? (s[0] > s[1] ? 0 : 1) : (has[0] ? 0 : 1);
        if (!koibl_join_admits(j, s[k])) k ^= 1;
        if (!has[k] || !koibl_join_admits(j, s[k])) { koibl_yield_on(&j->h, h); continue; }   // the window
        const affine v = value_of(s[k]);
        koibl_emit_n(io, 0, (const int[]){ (int)s[k], (int)v.a, (int)v.b }, 3);
        has[k] = 0;
    }
}

__stage__ void s_scan(scan_t *st, koibl_io *io) {
    aff_join *j = (aff_join *)koibl_ptr(st->join);
    aff_init(j, JW, (affine){ 1u, 0u });
    int t[3];
    while (koibl_pop_n(io, 0, t, 3) == 3) {
        if ((uint32_t)t[0] != koibl_join_h(&j->hd)) st->ahead++;    // came before an older ticket
        aff_insert(j, (uint32_t)t[0], (affine){ (uint32_t)t[1], (uint32_t)t[2] });
        st->inserted++;
        if (aff_ready(j)) {               // the head run's total: every value through its end
            const affine tot = aff_head_total(j);
            st->total_a = tot.a; st->total_b = tot.b;
        }
        while (aff_ready(j)) {
            const uint32_t s = koibl_join_h(&j->hd);
            const affine p = aff_pop(j);
            koibl_emit_n(io, 0, (const int[]){ (int)s, (int)p.a, (int)p.b }, 3);
            st->released++;
        }
    }
    st->error |= j->hd.error;
    if (st->released != st->n) st->error |= 2u;
}

__stage__ void s_check(check_t *st, koibl_io *io) {
    int t[3];
    while (koibl_pop_n(io, 0, t, 3) == 3) {
        if ((uint32_t)t[0] != st->next || (uint32_t)t[1] != st->acc_a || (uint32_t)t[2] != st->acc_b) st->errors++;
        const affine acc = affine_then((affine){ st->acc_a, st->acc_b }, value_of(st->next));
        st->acc_a = acc.a; st->acc_b = acc.b;
        st->next++;
    }
}

/* ------------------------------------------------------------ graph C */

static inline uint32_t len_of(uint32_t s) {
    const uint32_t m = mix(s + 101u);
    return (m & 3u) == 0u ? 0u : (m >> 8) % (3u * CW + 5u);
}

// A producer holds two tickets and works on the younger first, as long as
// it gets chunks, then on the older: the older (perhaps the head) is never
// left waiting for the younger. Descriptors arrive out of order on any
// scheduler.
typedef struct { uint32_t s, has, i, len, n_chunk, sent; int32_t chunk; } lane_t;
typedef struct { koibl_dptr counter, pool, join; uint32_t n, starved; } cprod_t;
typedef struct { koibl_dptr pool, join; uint32_t n, emitted, released, error; } reorder_t;
typedef struct { uint32_t n, s, i, errors, words; } ccheck_t;

#define TURN_WORDS 24      // words a producer writes for one ticket before turning to the other

static void lane_send(lane_t *l, koibl_io *io, koibl_pool *p) {
    koibl_chunk(p, l->chunk)[0] = l->n_chunk;
    koibl_emit_n(io, 0, (const int[]){ (int)l->s, l->chunk }, 2);
    l->sent += l->n_chunk;
    l->chunk = -1;
}

// Up to TURN_WORDS of lane l's work. Returns 1 if it did any.
static int lane_work(cprod_t *st, lane_t *l, koibl_io *io, koibl_pool *p, const koibl_join_head *j) {
    if (!koibl_join_admits(j, l->s)) return 0;
    int progress = 0;
    for (uint32_t k = 0; k < TURN_WORDS && l->i < l->len; k++) {
        if (l->chunk < 0) {
            l->chunk = koibl_pool_take(p, koibl_join_h(j) == l->s ? 0u : KEEP);
            if (l->chunk < 0) { st->starved++; return progress; }
            l->n_chunk = 0;
        }
        koibl_chunk(p, l->chunk)[KOIBL_CHUNK_HEAD + l->n_chunk++] = l->s << 12 | l->i++;
        progress = 1;
        if (l->n_chunk == CW) lane_send(l, io, p);
    }
    if (l->i < l->len) return progress;
    if (l->chunk >= 0) lane_send(l, io, p);
    koibl_emit_n(io, 0, (const int[]){ (int)l->s, (int)(KOIBL_CJOIN_CLOSE | l->sent) }, 2);
    l->has = 0;
    return 1;
}

__stage__ void c_prod(cprod_t *st, koibl_io *io) {
    koibl_pool *p = (koibl_pool *)koibl_ptr(st->pool);
    const koibl_join_head *j = (const koibl_join_head *)koibl_ptr(st->join);
    lane_t l[2] = { { .has = 0 }, { .has = 0 } };
    for (;;) {
        for (int k = 0; k < 2; k++)
            if (!l[k].has) {
                const uint32_t t = koibl_ticket_take(st->counter);
                if (t >= st->n) break;
                l[k] = (lane_t){ .s = t, .has = 1, .len = len_of(t), .chunk = -1 };
            }
        if (!l[0].has && !l[1].has) return;
        const int young = l[0].has && l[1].has ? (l[0].s > l[1].s ? 0 : 1) : (l[0].has ? 0 : 1);
        const int32_t h = j->h, avail = p->avail;   // before the work: a later change wakes us
        int progress = lane_work(st, &l[young], io, p, j);
        if (l[young ^ 1].has) progress |= lane_work(st, &l[young ^ 1], io, p, j);
        if (progress) continue;
        // Stuck. The head's lane is always admitted, so it waits for a chunk;
        // any other lane waits for the head to move (which frees chunks too).
        const int head = (l[0].has && l[0].s == (uint32_t)h) || (l[1].has && l[1].s == (uint32_t)h);
        if (head) koibl_yield_on(&p->avail, avail);
        else koibl_yield_on(&j->h, h);
    }
}

__stage__ void c_reorder(reorder_t *st, koibl_io *io) {
    koibl_pool *p = (koibl_pool *)koibl_ptr(st->pool);
    koibl_cjoin *j = (koibl_cjoin *)koibl_ptr(st->join);
    koibl_cjoin_init(j, JW);
    int t[2];
    while (koibl_pop_n(io, 0, t, 2) == 2) {
        koibl_cjoin_insert(j, p, (uint32_t)t[0], (uint32_t)t[1]);
        for (;;) {                            // all the head's words that have come
            uint32_t n, word;
            const uint32_t *w = koibl_cjoin_peek(j, p, &n);
            if (n) {
                for (uint32_t i = 0; i < n; i++) koibl_emit(io, 0, (int)w[i]);
                koibl_cjoin_consume(j, p, n);
                st->emitted += n;
            } else if (koibl_cjoin_head_done(j, &word)) {
                if (word != st->emitted) st->error |= 4u;   // the close word is the ticket's length
                st->emitted = 0;
                koibl_cjoin_release(j);
                st->released++;
            } else {
                break;                        // the head's next chunk or close hasn't come
            }
        }
    }
    st->error |= j->hd.error;
    if (st->released != st->n) st->error |= 2u;
}

__stage__ void c_check(ccheck_t *st, koibl_io *io) {
    int buf[32], n;
    while ((n = koibl_pop(io, 0, buf, 32)))
        for (int k = 0; k < n; k++) {
            while (st->s < st->n && st->i == len_of(st->s)) { st->s++; st->i = 0; }
            if (st->s >= st->n || (uint32_t)buf[k] != (st->s << 12 | st->i)) st->errors++;
            st->i++;
            st->words++;
        }
    while (st->s < st->n && st->i == len_of(st->s)) { st->s++; st->i = 0; }
    if (st->s != st->n) st->errors++;        // words missing at the end
}

/* ------------------------------------------------------------ BlackParrot */

static int run_scan(int workers) {
    koibl_dptr counter = koibl_alloc(32), join = koibl_alloc(aff_bytes(JW));
    const int32_t zero = 0;
    koibl_write(counter, &zero, 4);
    koibl_join_setup(join, JW);
    koibl_graph *g = koibl_graph_new();
    koibl_queue *qv = koibl_queue_new(g, 64), *qp = koibl_queue_new(g, 64);
    for (int k = 0; k < NP; k++) {
        koibl_stage *s = koibl_stage_new(g, s_prod, &(prod_t){ .counter = counter, .join = join, .n = N_TICKETS }, sizeof(prod_t));
        koibl_produce(s, qv, 3);
    }
    koibl_stage *sc = koibl_stage_new(g, s_scan, &(scan_t){ .join = join, .n = N_TICKETS }, sizeof(scan_t));
    koibl_consume(sc, qv);
    koibl_produce(sc, qp, 24);
    koibl_stage *ck = koibl_stage_new(g, s_check, &(check_t){ .n = N_TICKETS, .acc_a = 1u }, sizeof(check_t));
    koibl_consume(ck, qp);
    koibl_run_stats rs = koibl_run(g, (koibl_run_opts){ .workers = workers });
    scan_t s; check_t c;
    koibl_state_read(sc, &s, sizeof s);
    koibl_state_read(ck, &c, sizeof c);
    affine total = { 1u, 0u };
    for (uint32_t i = 0; i < N_TICKETS; i++) total = affine_then(total, value_of(i));
    uint32_t errors = (rs.error ? 1000u : 0u) + c.errors + (s.error ? 100u : 0u) + (c.next != N_TICKETS) +
                      (s.total_a != total.a || s.total_b != total.b);
    koibl_print("scan   w="); koibl_print_u((uint64_t)workers);
    koibl_print(" cycles="); koibl_print_u(rs.cycles); koibl_print(" steps="); koibl_print_u(rs.steps);
    koibl_print(" released="); koibl_print_u(s.released); koibl_print(" checked="); koibl_print_u(c.next);
    koibl_print(" ahead="); koibl_print_u(s.ahead);
    koibl_print(" join_error="); koibl_print_u(s.error); koibl_print(" errors="); koibl_print_u(errors); koibl_print("\n");
    return errors != 0;
}

static int run_concat(int workers) {
    koibl_dptr counter = koibl_alloc(32), join = koibl_alloc(koibl_cjoin_bytes(JW)), pool = koibl_alloc(koibl_pool_bytes(POOL, CW));
    const int32_t zero = 0;
    koibl_write(counter, &zero, 4);
    koibl_join_setup(join, JW);
    koibl_pool_setup(pool, POOL, CW);
    koibl_graph *g = koibl_graph_new();
    koibl_queue *qd = koibl_queue_new(g, 64), *qw = koibl_queue_new(g, 64);
    koibl_stage *cps[NP];
    for (int k = 0; k < NP; k++) {
        koibl_stage *s = cps[k] = koibl_stage_new(g, c_prod, &(cprod_t){ .counter = counter, .pool = pool, .join = join, .n = N_TICKETS },
                                       sizeof(cprod_t));
        koibl_produce(s, qd, 4);
    }
    koibl_stage *ro = koibl_stage_new(g, c_reorder, &(reorder_t){ .pool = pool, .join = join, .n = N_TICKETS }, sizeof(reorder_t));
    koibl_consume(ro, qd);
    koibl_produce(ro, qw, 32);
    koibl_stage *ck = koibl_stage_new(g, c_check, &(ccheck_t){ .n = N_TICKETS }, sizeof(ccheck_t));
    koibl_consume(ck, qw);
    koibl_run_stats rs = koibl_run(g, (koibl_run_opts){ .workers = workers });
    reorder_t r; ccheck_t c;
    koibl_state_read(ro, &r, sizeof r);
    koibl_state_read(ck, &c, sizeof c);
    uint32_t expect = 0;
    for (uint32_t i = 0; i < N_TICKETS; i++) expect += len_of(i);
    uint32_t errors = (rs.error ? 1000u : 0u) + c.errors + (r.error ? 100u : 0u) + (c.words != expect) + (r.released != N_TICKETS);
    uint32_t starved = 0;
    for (int k = 0; k < NP; k++) { cprod_t cp; koibl_state_read(cps[k], &cp, sizeof cp); starved += cp.starved; }
    koibl_print("concat w="); koibl_print_u((uint64_t)workers);
    koibl_print(" cycles="); koibl_print_u(rs.cycles); koibl_print(" steps="); koibl_print_u(rs.steps);
    koibl_print(" words="); koibl_print_u(c.words); koibl_print("/"); koibl_print_u(expect);
    koibl_print(" released="); koibl_print_u(r.released); koibl_print(" starved="); koibl_print_u(starved);
    koibl_print(" join_error="); koibl_print_u(r.error); koibl_print(" errors="); koibl_print_u(errors); koibl_print("\n");
    return errors != 0;
}

#ifndef ORDER_RUNS
#define ORDER_RUNS 0xff    // bit w-1: scan on w workers; bit 4+w-1: concat on w workers
#endif

int main(void) {
    int bad = 0;
    for (int w = 1; w <= 4; w++) if (ORDER_RUNS & (1 << (w - 1))) bad += run_scan(w);
    for (int w = 1; w <= 4; w++) if (ORDER_RUNS & (1 << (w + 3))) bad += run_concat(w);
    koibl_print(bad ? "order: FAIL\n" : "order: PASS\n");
    koibl_exit(bad);
}
