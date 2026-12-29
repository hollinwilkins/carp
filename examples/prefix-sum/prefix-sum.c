// Prefix sum: the host streams u32 values through a graph and reads back
// their running sums.
//
//   host --items--> spread[2] --tagged--> scan --sums--> host
//
// The host sends each value with its index, as a [index, value] record.
// Two spread stages pass records on: they stand for per-item work done in
// parallel, so records reach scan out of order. scan keeps a monoid join
// (KOIBL_MJOIN, docs/research/r15-ordered-queues.md) that puts them back in
// index order and adds them up, and it emits sum[i] = v[0] + ... + v[i]
// (mod 2^32) as soon as every index up to i has arrived. The host checks
// each sum against its own as they come back.
//
// The join holds a window of WINDOW indexes: a spread stage holding index i
// waits (koibl_yield_on) until i < h + WINDOW, h being the oldest index the join
// still needs.
//
//   koibl/driver/koiblcc examples/prefix-sum/prefix-sum.c --cpu   # on this host too
//   scripts/hb-board.sh run prefix-sum prefix-sum 2 2             # the KV260
#include "koibl.h"

#ifndef N
#define N 10000             // values the host sends
#endif
#define WINDOW 64           // the join's window (indexes, a power of two)
#define CHUNK 16            // records per host commit

#include "sum_join.h"         // the join: sum_join, sum_insert, sum_ready, sum_pop

typedef struct { koibl_dptr join; } spread_t;
typedef struct { koibl_dptr join; uint32_t error; } scan_t;

__stage__ void ps_spread(spread_t *st, koibl_io *io) {
    const koibl_join_head *j = (const koibl_join_head *)koibl_ptr(st->join);
    int r[2];
    while (koibl_pop_n(io, 0, r, 2) == 2) {
        for (;;) {                                  // wait until the join's window admits r[0]
            const int32_t h = j->h;
            if (koibl_join_admits(j, (uint32_t)r[0])) break;
            koibl_yield_on(&j->h, h);
        }
        koibl_emit_n(io, 0, r, 2);
    }
}

__stage__ void ps_scan(scan_t *st, koibl_io *io) {
    sum_join *j = (sum_join *)koibl_ptr(st->join);
    sum_init(j, WINDOW, 0);
    int r[2];
    while (koibl_pop_n(io, 0, r, 2) == 2) {
        sum_insert(j, (uint32_t)r[0], (uint32_t)r[1]);
        while (sum_ready(j)) {                      // every index up to the head run's end is in
            sum_pop(j);                             // returns the sum before it; acc includes it
            koibl_emit(io, 0, (int)j->acc);
        }
    }
    st->error = j->hd.error;
}

static uint32_t rng = 12345;
static uint32_t rnd(void) { rng = rng * 1664525u + 1013904223u; return rng >> 8; }

int main(void) {
    koibl_dptr join = koibl_alloc(sum_bytes(WINDOW));
    koibl_join_setup(join, WINDOW);

    koibl_graph *g = koibl_graph_new();
    koibl_queue *items = koibl_queue_new(g, 128), *tagged = koibl_queue_new(g, 128), *sums = koibl_queue_new(g, 128);
    koibl_stage *host = koibl_host_stage(g);
    koibl_produce(host, items, 2 * CHUNK);
    koibl_consume(host, sums);
    for (int k = 0; k < 2; k++) {
        koibl_stage *s = koibl_stage_new(g, ps_spread, &(spread_t){ join }, sizeof(spread_t));
        koibl_consume(s, items);
        koibl_produce(s, tagged, 16);
    }
    koibl_stage *scan = koibl_stage_new(g, ps_scan, &(scan_t){ join, 0 }, sizeof(scan_t));
    koibl_consume(scan, tagged);
    koibl_produce(scan, sums, 16);

    koibl_io *io = koibl_start(g, (koibl_run_opts){ .workers = 4 });
    static uint32_t v[N];
    uint32_t sent = 0, got = 0, want = 0, errors = 0;
    int buf[64];
    while (sent < N) {
        int rec[2 * CHUNK], n = 0;
        for (; n < CHUNK && sent < N; n++, sent++) {
            v[sent] = rnd();
            rec[2 * n] = (int)sent;
            rec[2 * n + 1] = (int)v[sent];
        }
        koibl_emit_n(io, 0, rec, 2 * n);
        int k = koibl_try_pop(io, 0, buf, 64);      // whatever sums are back already
        for (int i = 0; i < k; i++, got++) {
            want += v[got];
            if ((uint32_t)buf[i] != want) errors++;
        }
    }
    koibl_close(io, 0);                             // no more values
    int k;
    while ((k = koibl_pop(io, 0, buf, 64)))         // the rest; 0 once scan has finished
        for (int i = 0; i < k; i++, got++) {
            want += v[got];
            if ((uint32_t)buf[i] != want) errors++;
        }
    koibl_run_stats rs = koibl_wait(io);
    scan_t sc;
    koibl_state_read(scan, &sc, sizeof sc);
    if (got != N || rs.error || sc.error) errors++;

    koibl_print("prefix-sum: n="); koibl_print_u(N);
    koibl_print(" got="); koibl_print_u(got);
    koibl_print(" total="); koibl_print_u(want);
    koibl_print(" cycles="); koibl_print_u(rs.cycles);
    koibl_print(" errors="); koibl_print_u(errors); koibl_print("\n");
    koibl_print(errors ? "prefix-sum: FAIL\n" : "prefix-sum: PASS\n");
    koibl_exit(errors != 0);
}
