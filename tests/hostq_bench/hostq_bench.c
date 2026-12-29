// Host queues' cost (docs/planning/milestone7.md P2):
//
//   host --in--> pass --out--> host
//
// latency: the host emits one item and waits for it back, LAT_N times;
//          cycles per round trip.
// stream:  the host sends STREAM_N items, in commits of up to CHUNK, and
//          pops what has come back between commits; cycles per item. One
//          run kept alive for all of them, ended by closing `in`. The items
//          come back in order (one pass instance), and are checked.
// in:      host --in--> sink: the host sends STREAM_N items; cycles per item.
// out:     gen --out--> host: gen emits STREAM_N items, the host pops them.
// The ring size is the build's KOIBL_HOST_RING_WORDS.
#include "koibl.h"

#ifndef LAT_N
#define LAT_N 2000
#endif
#ifndef STREAM_N
#define STREAM_N 1000000
#endif
#ifndef CHUNK
#define CHUNK 16
#endif

typedef struct { uint32_t items; } pass_t;

__stage__ void hqb_pass(pass_t *s, koibl_io *io) {
    int v[64], n;
    while ((n = koibl_pop(io, 0, v, 64))) {
        koibl_emit_n(io, 0, v, n);
        s->items += (uint32_t)n;
    }
}

typedef struct { uint32_t items, sum; } sink_t;
typedef struct { uint32_t n; } gen_t;

__stage__ void hqb_sink(sink_t *s, koibl_io *io) {
    int v[64], n;
    while ((n = koibl_pop(io, 0, v, 64)))
        for (int k = 0; k < n; k++) { s->items++; s->sum += (uint32_t)v[k]; }
}

__stage__ void hqb_gen(gen_t *s, koibl_io *io) {
    for (uint32_t k = 0; k < s->n; k++) koibl_emit(io, 0, (int)k);
}

static koibl_graph *build(void) {
    koibl_graph *g = koibl_graph_new();
    koibl_queue *in = koibl_queue_new(g, 256), *out = koibl_queue_new(g, 256);
    koibl_stage *host = koibl_host_stage(g);
    koibl_produce(host, in, CHUNK);
    koibl_consume(host, out);
    koibl_stage *p = koibl_stage_new(g, hqb_pass, &(pass_t){ 0 }, sizeof(pass_t));
    koibl_consume(p, in);
    koibl_produce(p, out, 64);
    return g;
}

static uint32_t errors;

static void latency(int workers) {
    koibl_io *io = koibl_start(build(), (koibl_run_opts){ .workers = workers });
    int v;
    for (int k = 0; k < 16; k++) {                  // warm up
        koibl_emit(io, 0, k);
        if (koibl_pop(io, 0, &v, 1) != 1 || v != k) errors++;
    }
    const uint64_t c0 = koibl_cycles();
    for (int k = 0; k < LAT_N; k++) {
        koibl_emit(io, 0, k);
        if (koibl_pop(io, 0, &v, 1) != 1 || v != k) errors++;
    }
    const uint64_t c = koibl_cycles() - c0;
    koibl_run_stats rs = koibl_wait(io);
    if (rs.error) errors += 1000;
    koibl_print("latency w="); koibl_print_u((uint64_t)workers);
    koibl_print(" round_trip="); koibl_print_fix(c, LAT_N);
    koibl_print(" errors="); koibl_print_u(errors); koibl_print("\n");
}

static void stream(int workers) {
    koibl_io *io = koibl_start(build(), (koibl_run_opts){ .workers = workers });
    int buf[CHUNK], v[256];
    uint32_t sent = 0, got = 0;
    const uint64_t c0 = koibl_cycles();
    while (sent < STREAM_N) {
        int n = STREAM_N - sent < CHUNK ? (int)(STREAM_N - sent) : CHUNK;
        for (int k = 0; k < n; k++) buf[k] = (int)(sent + (uint32_t)k);
        koibl_emit_n(io, 0, buf, n);
        sent += (uint32_t)n;
        int m;
        while ((m = koibl_try_pop(io, 0, v, 256)))
            for (int k = 0; k < m; k++)
                if (v[k] != (int)got++) errors++;
    }
    koibl_close(io, 0);
    int m;
    while ((m = koibl_pop(io, 0, v, 256)))
        for (int k = 0; k < m; k++)
            if (v[k] != (int)got++) errors++;
    const uint64_t c = koibl_cycles() - c0;
    koibl_run_stats rs = koibl_wait(io);
    if (rs.error) errors += 1000;
    if (got != STREAM_N) errors++;
    koibl_print("stream w="); koibl_print_u((uint64_t)workers);
    koibl_print(" items="); koibl_print_u(got);
    koibl_print(" cycles_per_item="); koibl_print_fix(c, STREAM_N);
    koibl_print(" steps="); koibl_print_u(rs.steps);
    koibl_print(" errors="); koibl_print_u(errors); koibl_print("\n");
}

static void one_way(int workers, int to_device) {
    koibl_graph *g = koibl_graph_new();
    koibl_queue *q = koibl_queue_new(g, 256);
    koibl_stage *host = koibl_host_stage(g), *s;
    if (to_device) {
        koibl_produce(host, q, CHUNK);
        s = koibl_stage_new(g, hqb_sink, &(sink_t){ 0, 0 }, sizeof(sink_t));
        koibl_consume(s, q);
    } else {
        koibl_consume(host, q);
        s = koibl_stage_new(g, hqb_gen, &(gen_t){ STREAM_N }, sizeof(gen_t));
        koibl_produce(s, q, 64);
    }
    koibl_io *io = koibl_start(g, (koibl_run_opts){ .workers = workers });
    const uint64_t c0 = koibl_cycles();
    uint32_t got = 0, want_sum = 0;
    if (to_device) {
        int buf[CHUNK];
        for (uint32_t sent = 0; sent < STREAM_N;) {
            int n = STREAM_N - sent < CHUNK ? (int)(STREAM_N - sent) : CHUNK;
            for (int k = 0; k < n; k++) { buf[k] = (int)(sent + (uint32_t)k); want_sum += sent + (uint32_t)k; }
            koibl_emit_n(io, 0, buf, n);
            sent += (uint32_t)n;
        }
        koibl_close(io, 0);
    } else {
        int v[256], m;
        while ((m = koibl_pop(io, 0, v, 256)))
            for (int k = 0; k < m; k++)
                if (v[k] != (int)got++) errors++;
    }
    koibl_run_stats rs = koibl_wait(io);
    const uint64_t c = koibl_cycles() - c0;
    if (rs.error) errors += 1000;
    if (to_device) {
        sink_t st;
        koibl_state_read(s, &st, sizeof st);
        if (st.items != STREAM_N || st.sum != want_sum) errors++;
    } else if (got != STREAM_N) {
        errors++;
    }
    koibl_print(to_device ? "in w=" : "out w="); koibl_print_u((uint64_t)workers);
    koibl_print(" cycles_per_item="); koibl_print_fix(c, STREAM_N);
    koibl_print(" steps="); koibl_print_u(rs.steps);
    koibl_print(" errors="); koibl_print_u(errors); koibl_print("\n");
}

int main(void) {
    koibl_print("ring="); koibl_print_u(KOIBL_HOST_RING_WORDS); koibl_print(" chunk="); koibl_print_u(CHUNK); koibl_print("\n");
    latency(1);
    latency(4);
    stream(1);
    stream(4);
    one_way(1, 1);
    one_way(4, 1);
    one_way(1, 0);
    one_way(4, 0);
    koibl_print(errors ? "hostq_bench: FAIL\n" : "hostq_bench: PASS\n");
    koibl_exit(errors != 0);
}
