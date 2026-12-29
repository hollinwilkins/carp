// Ordered concatenation, three ways (docs/planning/milestone10.md 4.2).
// Ticket s makes a segment of seg_len(s) records, rec(s, i); the output is
// the segments in ticket order.
//
//   C   prod[PROD] writes chunks of a koibl_pool and sends descriptors to an
//       owner, whose koibl_cjoin releases them in order; the owner copies the
//       head's words to out (as kvg2's order stage)
//   W1  prod[PROD] generates into its scratch, takes its offset from a length
//       scan (koibl_lookback), and copies the scratch to out
//   W2  prod[PROD] counts its segment (a generating pass), takes its offset,
//       then generates again straight into out
//
// The host checks out against a sequential concatenation. Knobs: -DVARIANT=
// 'C'|'1'|'2', -DSEGS (tickets), -DMEAN (records per segment), -DSPREAD (one
// segment in 16 is SPREAD times the mean), -DEMPTY (percent empty), -DPROD,
// -DWORKERS (one run with that many workers; default 1-4), -DWORK (work per record generated).
#include "koibl.h"

#ifndef VARIANT
#define VARIANT 'C'
#endif
#ifndef SEGS
#define SEGS 1024
#endif
#ifndef MEAN
#define MEAN 16
#endif
#ifndef SPREAD
#define SPREAD 4
#endif
#ifndef EMPTY
#define EMPTY 0
#endif
#ifndef PROD
#define PROD 3
#endif
#ifndef WORK
#define WORK 8
#endif
#define LONGEST (MEAN * SPREAD > 2 * MEAN ? MEAN * SPREAD : 2 * MEAN)
#define ORD_W 32                // the join's window
#define CW 32                   // chunk words
#define POOL 64                 // chunks
#define KEEP 4                  // chunks only the head ticket's producer may take

static inline uint32_t hash(uint32_t x) {
    x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15; x *= 0x846ca68bu; x ^= x >> 16;
    return x;
}
static inline uint32_t seg_len(uint32_t s) {
    const uint32_t h = hash(s + 1u);
    if (h % 100u < EMPTY) return 0;
    if ((h >> 8) % 16u == 0) return MEAN * SPREAD;
    return 1u + (h >> 12) % (2u * MEAN - 1u);
}
// record i of segment s, after its work
static inline uint32_t rec(uint32_t s, uint32_t i) {
    volatile uint32_t x = s ^ i;
    for (uint32_t k = 0; k < WORK; k++) x = x * 1664525u + 1013904223u;
    return (s * 2654435761u) ^ (i * 40503u + 1u);
}

typedef struct { koibl_dptr out, counter, join, pool, scratch; uint32_t id; } prod_t;
typedef struct { koibl_dptr out, join, pool; uint32_t pos, error; } owner_t;

static inline uint32_t addu(uint32_t a, uint32_t b) { return a + b; }

__stage__ void pc_prod(prod_t *st, koibl_io *io) {
    uint32_t *out = (uint32_t *)koibl_ptr(st->out);
    (void)out; (void)io;
    for (;;) {
        const uint32_t s = koibl_ticket_take(st->counter);
        if (s >= SEGS) break;
        const uint32_t n = seg_len(s);
#if VARIANT == 'C'
        koibl_pool *p = (koibl_pool *)koibl_ptr(st->pool);
        const koibl_join_head *j = (const koibl_join_head *)koibl_ptr(st->join);
        for (;;) {                             // the join's window admits s
            const int32_t h = j->h;
            if (koibl_join_admits(j, s)) break;
            koibl_yield_on(&j->h, h);
        }
        int32_t c = -1;
        uint32_t fill = 0;
        for (uint32_t i = 0; i < n; i++) {
            const uint32_t v = rec(s, i);
            while (c < 0) {                    // a chunk: the head may take the reserve
                const int32_t h = j->h, avail = p->avail;
                const int head = (uint32_t)h == s;
                c = koibl_pool_take(p, head ? 0u : KEEP);
                if (c >= 0) { fill = 0; break; }
                if (head) koibl_yield_on(&p->avail, avail);
                else koibl_yield_on(&j->h, h);
            }
            koibl_chunk(p, c)[KOIBL_CHUNK_HEAD + fill++] = v;
            if (fill == CW) {
                koibl_chunk(p, c)[0] = fill;
                koibl_emit_n(io, 0, (const int[]){ (int)s, c }, 2);
                c = -1;
            }
        }
        if (c >= 0) {
            koibl_chunk(p, c)[0] = fill;
            koibl_emit_n(io, 0, (const int[]){ (int)s, c }, 2);
        }
        koibl_emit_n(io, 0, (const int[]){ (int)s, (int)(KOIBL_CJOIN_CLOSE | n) }, 2);
#else
        koibl_lookback *lb = (koibl_lookback *)koibl_ptr(st->join);
        uint32_t off;
#if VARIANT == '1'
        uint32_t *scr = (uint32_t *)koibl_ptr(st->scratch) + st->id * LONGEST;
        for (uint32_t i = 0; i < n; i++) scr[i] = rec(s, i);
        KOIBL_LOOKBACK_SCAN(lb, s, uint32_t, addu, 0u, n, off);
        for (uint32_t i = 0; i < n; i++) out[off + i] = scr[i];
#else
        volatile uint32_t sink = 0;
        for (uint32_t i = 0; i < n; i++) sink ^= rec(s, i);     // the counting pass
        KOIBL_LOOKBACK_SCAN(lb, s, uint32_t, addu, 0u, n, off);
        for (uint32_t i = 0; i < n; i++) out[off + i] = rec(s, i);
#endif
#endif
    }
}

#if VARIANT == 'C'
__stage__ void pc_owner(owner_t *st, koibl_io *io) {
    uint32_t *out = (uint32_t *)koibl_ptr(st->out);
    koibl_pool *p = (koibl_pool *)koibl_ptr(st->pool);
    koibl_cjoin *j = (koibl_cjoin *)koibl_ptr(st->join);
    koibl_cjoin_init(j, ORD_W);
    int t[2];
    while (koibl_pop_n(io, 0, t, 2) == 2) {
        koibl_cjoin_insert(j, p, (uint32_t)t[0], (uint32_t)t[1]);
        for (;;) {
            uint32_t n, e;
            const uint32_t *w = koibl_cjoin_peek(j, p, &n);
            if (n) {
                for (uint32_t i = 0; i < n; i++) out[st->pos++] = w[i];
                koibl_cjoin_consume(j, p, n);
            } else if (koibl_cjoin_head_done(j, &e)) {
                koibl_cjoin_release(j);
            } else {
                break;
            }
        }
    }
    st->error = j->hd.error;
}
#endif

int main(void) {
    uint32_t total = 0;
    for (uint32_t s = 0; s < SEGS; s++) total += seg_len(s);
    const koibl_dptr out = koibl_alloc(4u * (total ? total : 1u)), counter = koibl_alloc(4);
    const koibl_dptr scratch = koibl_alloc(4u * PROD * LONGEST);
    static uint32_t out_h[SEGS * LONGEST];
    int bad_runs = 0;
#ifdef WORKERS
    for (int workers = WORKERS; workers <= WORKERS; workers++) {   // a sweep's one run
#else
    for (int workers = 1; workers <= 4; workers++) {
#endif
        const int32_t zero = 0;
        koibl_write(counter, &zero, 4);
        __builtin_memset(out_h, 0xa5, 4u * total);
        if (total) koibl_write(out, out_h, 4u * total);
        koibl_dptr join, pool = 0;
#if VARIANT == 'C'
        join = koibl_alloc(koibl_cjoin_bytes(ORD_W));
        koibl_join_setup(join, ORD_W);
        pool = koibl_alloc(koibl_pool_bytes(POOL, CW));
        koibl_pool_setup(pool, POOL, CW);
#else
        join = koibl_alloc(koibl_lookback_bytes(SEGS, 1));
        koibl_lookback_setup(join, SEGS, 1);
#endif
        koibl_graph *g = koibl_graph_new();
        koibl_queue *desc = VARIANT == 'C' ? koibl_queue_new(g, 64) : 0;
        for (int p = 0; p < PROD; p++) {
            koibl_stage *s = koibl_stage_new(g, pc_prod, &(prod_t){ out, counter, join, pool, scratch, (uint32_t)p }, sizeof(prod_t));
            if (desc) koibl_produce(s, desc, 16);
        }
        koibl_stage *own = 0;
#if VARIANT == 'C'
        own = koibl_stage_new(g, pc_owner, &(owner_t){ out, join, pool, 0, 0 }, sizeof(owner_t));
        koibl_consume(own, desc);
#endif
        koibl_run_stats rs = koibl_run(g, (koibl_run_opts){ .workers = workers });
        if (total) koibl_read(out_h, out, 4u * total);
        uint32_t errors = rs.error ? 1000u : 0u;
#if VARIANT == 'C'
        owner_t o;
        koibl_state_read(own, &o, sizeof o);
        if (o.error || o.pos != total) errors += 1000u;
#endif
        uint32_t k = 0;
        for (uint32_t s = 0; s < SEGS; s++)
            for (uint32_t i = 0, n = seg_len(s); i < n; i++, k++)
                if (out_h[k] != ((s * 2654435761u) ^ (i * 40503u + 1u))) errors++;
        koibl_print("pcat "); koibl_print((const char[]){ (char)VARIANT, 0 });
        koibl_print(" w="); koibl_print_u((uint64_t)workers);
        koibl_print(" segs="); koibl_print_u(SEGS); koibl_print(" records="); koibl_print_u(total);
        koibl_print(" prod="); koibl_print_u(PROD); koibl_print(" spread="); koibl_print_u(SPREAD);
        koibl_print(" empty="); koibl_print_u(EMPTY);
        koibl_print(" cycles="); koibl_print_u(rs.cycles);
        koibl_print(" per_rec_x100="); koibl_print_u(total ? rs.cycles * 100 / total : 0);
        koibl_print(" errors="); koibl_print_u(errors); koibl_print("\n");
        bad_runs += errors != 0;
    }
    koibl_print(bad_runs ? "pcat: FAIL\n" : "pcat: PASS\n");
    koibl_exit(bad_runs != 0);
}
