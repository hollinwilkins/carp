// carp_order.h's joins (docs/research/r15-ordered-queues.md, plan step 1).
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
#include "carp.h"
#include "carp_order.h"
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

// A producer holds two tickets, s[0] < s[1], and sends the younger first
// when the window admits it: tickets arrive out of order on any scheduler.
typedef struct { carp_dptr counter, join; uint32_t n, s[2], has[2]; } prod_t;
typedef struct { carp_dptr join; uint32_t n, started, inserted, ahead, released, total_a, total_b, error; } scan_t;
typedef struct { uint32_t n, next, acc_a, acc_b, errors; } check_t;

__stage__ carp_status s_prod(prod_t *st, carp_io *io) {
    const carp_join_head *j = (const carp_join_head *)carp_ptr(st->join);
    for (int k = 0; k < 2; k++)
        if (!st->has[k]) {
            const uint32_t t = carp_ticket_take(st->counter);
            if (t >= st->n) break;
            st->s[k] = t;
            st->has[k] = 1;
        }
    if (!st->has[0] && !st->has[1]) return CARP_DONE;
    // the younger of the two if admitted, else the older
    int k = st->has[0] && st->has[1] ? (st->s[0] > st->s[1] ? 0 : 1) : (st->has[0] ? 0 : 1);
    if (!carp_join_admits(j, st->s[k])) k ^= 1;
    if (!st->has[k] || !carp_join_admits(j, st->s[k])) return CARP_BLOCKED;
    const affine v = value_of(st->s[k]);
    carp_emit(io, 0, (int)st->s[k]);
    carp_emit(io, 0, (int)v.a);
    carp_emit(io, 0, (int)v.b);
    st->has[k] = 0;
    return CARP_CONTINUE;
}

__stage__ carp_status s_scan(scan_t *st, carp_io *io) {
    aff_join *j = (aff_join *)carp_ptr(st->join);
    if (!st->started) { aff_init(j, JW, (affine){ 1u, 0u }); st->started = 1; }
    int progress = 0, t[3];
    while (carp_pop(io, 0, t, 3) == 3) {
        if ((uint32_t)t[0] != carp_join_h(&j->hd)) st->ahead++;    // came before an older ticket
        aff_insert(j, (uint32_t)t[0], (affine){ (uint32_t)t[1], (uint32_t)t[2] });
        st->inserted++;
        progress = 1;
    }
    if (aff_ready(j)) {                   // the head run's total: every value through its end
        const affine tot = aff_head_total(j);
        st->total_a = tot.a; st->total_b = tot.b;
    }
    while (aff_ready(j) && carp_room(io, 0) >= 3) {
        const uint32_t s = carp_join_h(&j->hd);
        const affine p = aff_pop(j);
        carp_emit(io, 0, (int)s);
        carp_emit(io, 0, (int)p.a);
        carp_emit(io, 0, (int)p.b);
        st->released++;
        progress = 1;
    }
    if (aff_ready(j)) io->pending = 1;        // out of room: run again without new input
    st->error |= j->hd.error;
    if (st->released == st->n) return CARP_DONE;
    if (io->final && !aff_ready(j)) { st->error |= 2u; return CARP_DONE; }
    return progress ? CARP_CONTINUE : CARP_BLOCKED;
}

__stage__ carp_status s_check(check_t *st, carp_io *io) {
    int t[3];
    while (carp_pop(io, 0, t, 3) == 3) {
        if ((uint32_t)t[0] != st->next || (uint32_t)t[1] != st->acc_a || (uint32_t)t[2] != st->acc_b) st->errors++;
        const affine acc = affine_then((affine){ st->acc_a, st->acc_b }, value_of(st->next));
        st->acc_a = acc.a; st->acc_b = acc.b;
        st->next++;
    }
    return io->final ? CARP_DONE : CARP_CONTINUE;
}

/* ------------------------------------------------------------ graph C */

static inline uint32_t len_of(uint32_t s) {
    const uint32_t m = mix(s + 101u);
    return (m & 3u) == 0u ? 0u : (m >> 8) % (3u * CW + 5u);
}

// A producer holds two tickets and each step works on the younger first,
// as long as it gets chunks, then on the older: the older (perhaps the
// head) is never left waiting for the younger. Descriptors arrive out of
// order on any scheduler.
typedef struct { uint32_t s, has, i, len, n_chunk, sent; int32_t chunk; } lane_t;
typedef struct { carp_dptr counter, pool, join; uint32_t n, starved; lane_t l[2]; } cprod_t;
typedef struct { carp_dptr pool, join; uint32_t n, started, emitted, released, error; } reorder_t;
typedef struct { uint32_t n, s, i, errors, words; } ccheck_t;

#define STEP_WORDS 24      // words a producer writes per ticket per step at most

static int lane_send(lane_t *l, carp_io *io, carp_pool *p) {
    if (carp_room(io, 0) < 2) return 0;
    carp_chunk(p, l->chunk)[0] = l->n_chunk;
    carp_emit(io, 0, (int)l->s);
    carp_emit(io, 0, l->chunk);
    l->sent += l->n_chunk;
    l->chunk = -1;
    return 1;
}

// Some of lane l's work. Returns 1 if it did any; *starved if it ran out of chunks.
static int lane_work(cprod_t *st, lane_t *l, carp_io *io, carp_pool *p, const carp_join_head *j, int *starved) {
    int progress = 0;
    *starved = 0;
    if (!carp_join_admits(j, l->s)) return 0;
    if (l->chunk >= 0 && l->n_chunk == CW) {   // a full chunk not sent yet
        if (!lane_send(l, io, p)) return 0;
        progress = 1;
    }
    for (uint32_t k = 0; k < STEP_WORDS && l->i < l->len; k++) {
        if (l->chunk < 0) {
            l->chunk = carp_pool_take(p, carp_join_h(j) == l->s ? 0u : KEEP);
            if (l->chunk < 0) { st->starved++; *starved = 1; return progress; }
            l->n_chunk = 0;
        }
        carp_chunk(p, l->chunk)[CARP_CHUNK_HEAD + l->n_chunk++] = l->s << 12 | l->i++;
        progress = 1;
        if (l->n_chunk == CW && !lane_send(l, io, p)) return progress;
    }
    if (l->i < l->len) return progress;
    if (l->chunk >= 0 && !lane_send(l, io, p)) return progress;
    if (carp_room(io, 0) < 2) return progress;
    carp_emit(io, 0, (int)l->s);
    carp_emit(io, 0, (int)(CARP_CJOIN_CLOSE | l->sent));
    l->has = 0;
    return 1;
}

__stage__ carp_status c_prod(cprod_t *st, carp_io *io) {
    carp_pool *p = (carp_pool *)carp_ptr(st->pool);
    const carp_join_head *j = (const carp_join_head *)carp_ptr(st->join);
    for (int k = 0; k < 2; k++)
        if (!st->l[k].has) {
            const uint32_t t = carp_ticket_take(st->counter);
            if (t >= st->n) break;
            st->l[k] = (lane_t){ .s = t, .has = 1, .len = len_of(t), .chunk = -1 };
        }
    if (!st->l[0].has && !st->l[1].has) return CARP_DONE;
    const int young = st->l[0].has && st->l[1].has ? (st->l[0].s > st->l[1].s ? 0 : 1) : (st->l[0].has ? 0 : 1);
    int progress = 0, starved;
    progress |= lane_work(st, &st->l[young], io, p, j, &starved);
    if (st->l[young ^ 1].has) progress |= lane_work(st, &st->l[young ^ 1], io, p, j, &starved);
    return progress ? CARP_CONTINUE : CARP_BLOCKED;
}

__stage__ carp_status c_reorder(reorder_t *st, carp_io *io) {
    carp_pool *p = (carp_pool *)carp_ptr(st->pool);
    carp_cjoin *j = (carp_cjoin *)carp_ptr(st->join);
    if (!st->started) { carp_cjoin_init(j, JW); st->started = 1; }
    int progress = 0, t[2];
    while (carp_pop(io, 0, t, 2) == 2) {
        carp_cjoin_insert(j, p, (uint32_t)t[0], (uint32_t)t[1]);
        progress = 1;
    }
    int stuck = 0;
    for (;;) {
        uint32_t n, word;
        const uint32_t *w = carp_cjoin_peek(j, p, &n);
        if (n) {
            uint32_t k = (uint32_t)carp_room(io, 0);
            if (k == 0) { io->pending = 1; break; }   // more to emit: run again without new input
            if (k > n) k = n;
            for (uint32_t i = 0; i < k; i++) carp_emit(io, 0, (int)w[i]);
            carp_cjoin_consume(j, p, k);
            st->emitted += k;
            progress = 1;
        } else if (carp_cjoin_head_done(j, &word)) {
            if (word != st->emitted) st->error |= 4u;   // the close word is the ticket's length
            st->emitted = 0;
            carp_cjoin_release(j);
            st->released++;
            progress = 1;
        } else {
            stuck = 1;                         // the head's next chunk or close hasn't come
            break;
        }
    }
    st->error |= j->hd.error;
    if (st->released == st->n) return CARP_DONE;
    if (io->final && stuck) { st->error |= 2u; return CARP_DONE; }
    return progress ? CARP_CONTINUE : CARP_BLOCKED;
}

__stage__ carp_status c_check(ccheck_t *st, carp_io *io) {
    int buf[32], n;
    while ((n = carp_pop(io, 0, buf, 32)) > 0)
        for (int k = 0; k < n; k++) {
            while (st->s < st->n && st->i == len_of(st->s)) { st->s++; st->i = 0; }
            if (st->s >= st->n || (uint32_t)buf[k] != (st->s << 12 | st->i)) st->errors++;
            st->i++;
            st->words++;
        }
    if (!io->final) return CARP_CONTINUE;
    while (st->s < st->n && st->i == len_of(st->s)) { st->s++; st->i = 0; }
    if (st->s != st->n) st->errors++;        // words missing at the end
    return CARP_DONE;
}

/* ------------------------------------------------------------ BlackParrot */

static int run_scan(int workers) {
    carp_dptr counter = carp_alloc(32), join = carp_alloc(aff_bytes(JW));
    const int32_t zero = 0;
    carp_write(counter, &zero, 4);
    carp_join_setup(join, JW);
    carp_graph *g = carp_graph_new();
    carp_queue *qv = carp_queue_new(g, 64), *qp = carp_queue_new(g, 64);
    for (int k = 0; k < NP; k++) {
        carp_stage *s = carp_stage_new(g, s_prod, &(prod_t){ .counter = counter, .join = join, .n = N_TICKETS }, sizeof(prod_t));
        carp_output(s, qv, 3);
    }
    carp_stage *sc = carp_stage_new(g, s_scan, &(scan_t){ .join = join, .n = N_TICKETS }, sizeof(scan_t));
    carp_input(sc, qv);
    carp_output(sc, qp, 24);
    carp_stage *ck = carp_stage_new(g, s_check, &(check_t){ .n = N_TICKETS, .acc_a = 1u }, sizeof(check_t));
    carp_input(ck, qp);
    carp_run_stats rs = carp_run(g, (carp_run_opts){ .workers = workers });
    scan_t s; check_t c;
    carp_state_read(sc, &s, sizeof s);
    carp_state_read(ck, &c, sizeof c);
    affine total = { 1u, 0u };
    for (uint32_t i = 0; i < N_TICKETS; i++) total = affine_then(total, value_of(i));
    uint32_t errors = (rs.error ? 1000u : 0u) + c.errors + (s.error ? 100u : 0u) + (c.next != N_TICKETS) +
                      (s.total_a != total.a || s.total_b != total.b);
    carp_print("scan   w="); carp_print_u((uint64_t)workers);
    carp_print(" cycles="); carp_print_u(rs.cycles); carp_print(" steps="); carp_print_u(rs.steps);
    carp_print(" released="); carp_print_u(s.released); carp_print(" checked="); carp_print_u(c.next);
    carp_print(" ahead="); carp_print_u(s.ahead);
    carp_print(" join_error="); carp_print_u(s.error); carp_print(" errors="); carp_print_u(errors); carp_print("\n");
    return errors != 0;
}

static int run_concat(int workers) {
    carp_dptr counter = carp_alloc(32), join = carp_alloc(carp_cjoin_bytes(JW)), pool = carp_alloc(carp_pool_bytes(POOL, CW));
    const int32_t zero = 0;
    carp_write(counter, &zero, 4);
    carp_join_setup(join, JW);
    carp_pool_setup(pool, POOL, CW);
    carp_graph *g = carp_graph_new();
    carp_queue *qd = carp_queue_new(g, 64), *qw = carp_queue_new(g, 64);
    carp_stage *cps[NP];
    for (int k = 0; k < NP; k++) {
        carp_stage *s = cps[k] = carp_stage_new(g, c_prod, &(cprod_t){ .counter = counter, .pool = pool, .join = join, .n = N_TICKETS },
                                       sizeof(cprod_t));
        carp_output(s, qd, 4);
    }
    carp_stage *ro = carp_stage_new(g, c_reorder, &(reorder_t){ .pool = pool, .join = join, .n = N_TICKETS }, sizeof(reorder_t));
    carp_input(ro, qd);
    carp_output(ro, qw, 32);
    carp_stage *ck = carp_stage_new(g, c_check, &(ccheck_t){ .n = N_TICKETS }, sizeof(ccheck_t));
    carp_input(ck, qw);
    carp_run_stats rs = carp_run(g, (carp_run_opts){ .workers = workers });
    reorder_t r; ccheck_t c;
    carp_state_read(ro, &r, sizeof r);
    carp_state_read(ck, &c, sizeof c);
    uint32_t expect = 0;
    for (uint32_t i = 0; i < N_TICKETS; i++) expect += len_of(i);
    uint32_t errors = (rs.error ? 1000u : 0u) + c.errors + (r.error ? 100u : 0u) + (c.words != expect) + (r.released != N_TICKETS);
    uint32_t starved = 0;
    for (int k = 0; k < NP; k++) { cprod_t cp; carp_state_read(cps[k], &cp, sizeof cp); starved += cp.starved; }
    carp_print("concat w="); carp_print_u((uint64_t)workers);
    carp_print(" cycles="); carp_print_u(rs.cycles); carp_print(" steps="); carp_print_u(rs.steps);
    carp_print(" words="); carp_print_u(c.words); carp_print("/"); carp_print_u(expect);
    carp_print(" released="); carp_print_u(r.released); carp_print(" starved="); carp_print_u(starved);
    carp_print(" join_error="); carp_print_u(r.error); carp_print(" errors="); carp_print_u(errors); carp_print("\n");
    return errors != 0;
}

#ifndef ORDER_RUNS
#define ORDER_RUNS 0xff    // bit w-1: scan on w workers; bit 4+w-1: concat on w workers
#endif

int main(void) {
    int bad = 0;
    for (int w = 1; w <= 4; w++) if (ORDER_RUNS & (1 << (w - 1))) bad += run_scan(w);
    for (int w = 1; w <= 4; w++) if (ORDER_RUNS & (1 << (w + 3))) bad += run_concat(w);
    carp_print(bad ? "order: FAIL\n" : "order: PASS\n");
    carp_exit(bad);
}
