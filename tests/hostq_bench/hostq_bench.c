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
// The ring size is the build's CARP_HOST_RING_WORDS.
#include "carp.h"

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

__stage__ void hqb_pass(pass_t *s, carp_io *io) {
    int v[64], n;
    while ((n = carp_pop(io, 0, v, 64))) {
        carp_emit_n(io, 0, v, n);
        s->items += (uint32_t)n;
    }
}

typedef struct { uint32_t items, sum; } sink_t;
typedef struct { uint32_t n; } gen_t;

__stage__ void hqb_sink(sink_t *s, carp_io *io) {
    int v[64], n;
    while ((n = carp_pop(io, 0, v, 64)))
        for (int k = 0; k < n; k++) { s->items++; s->sum += (uint32_t)v[k]; }
}

__stage__ void hqb_gen(gen_t *s, carp_io *io) {
    for (uint32_t k = 0; k < s->n; k++) carp_emit(io, 0, (int)k);
}

static carp_graph *build(void) {
    carp_graph *g = carp_graph_new();
    carp_queue *in = carp_queue_new(g, 256), *out = carp_queue_new(g, 256);
    carp_stage *host = carp_host_stage(g);
    carp_output(host, in, CHUNK);
    carp_input(host, out);
    carp_stage *p = carp_stage_new(g, hqb_pass, &(pass_t){ 0 }, sizeof(pass_t));
    carp_input(p, in);
    carp_output(p, out, 64);
    return g;
}

static uint32_t errors;

static void latency(int workers) {
    carp_io *io = carp_start(build(), (carp_run_opts){ .workers = workers });
    int v;
    for (int k = 0; k < 16; k++) {                  // warm up
        carp_emit(io, 0, k);
        if (carp_pop(io, 0, &v, 1) != 1 || v != k) errors++;
    }
    const uint64_t c0 = carp_cycles();
    for (int k = 0; k < LAT_N; k++) {
        carp_emit(io, 0, k);
        if (carp_pop(io, 0, &v, 1) != 1 || v != k) errors++;
    }
    const uint64_t c = carp_cycles() - c0;
    carp_run_stats rs = carp_wait(io);
    if (rs.error) errors += 1000;
    carp_print("latency w="); carp_print_u((uint64_t)workers);
    carp_print(" round_trip="); carp_print_fix(c, LAT_N);
    carp_print(" errors="); carp_print_u(errors); carp_print("\n");
}

static void stream(int workers) {
    carp_io *io = carp_start(build(), (carp_run_opts){ .workers = workers });
    int buf[CHUNK], v[256];
    uint32_t sent = 0, got = 0;
    const uint64_t c0 = carp_cycles();
    while (sent < STREAM_N) {
        int n = STREAM_N - sent < CHUNK ? (int)(STREAM_N - sent) : CHUNK;
        for (int k = 0; k < n; k++) buf[k] = (int)(sent + (uint32_t)k);
        carp_emit_n(io, 0, buf, n);
        sent += (uint32_t)n;
        int m;
        while ((m = carp_try_pop(io, 0, v, 256)))
            for (int k = 0; k < m; k++)
                if (v[k] != (int)got++) errors++;
    }
    carp_close(io, 0);
    int m;
    while ((m = carp_pop(io, 0, v, 256)))
        for (int k = 0; k < m; k++)
            if (v[k] != (int)got++) errors++;
    const uint64_t c = carp_cycles() - c0;
    carp_run_stats rs = carp_wait(io);
    if (rs.error) errors += 1000;
    if (got != STREAM_N) errors++;
    carp_print("stream w="); carp_print_u((uint64_t)workers);
    carp_print(" items="); carp_print_u(got);
    carp_print(" cycles_per_item="); carp_print_fix(c, STREAM_N);
    carp_print(" steps="); carp_print_u(rs.steps);
    carp_print(" errors="); carp_print_u(errors); carp_print("\n");
}

static void one_way(int workers, int to_device) {
    carp_graph *g = carp_graph_new();
    carp_queue *q = carp_queue_new(g, 256);
    carp_stage *host = carp_host_stage(g), *s;
    if (to_device) {
        carp_output(host, q, CHUNK);
        s = carp_stage_new(g, hqb_sink, &(sink_t){ 0, 0 }, sizeof(sink_t));
        carp_input(s, q);
    } else {
        carp_input(host, q);
        s = carp_stage_new(g, hqb_gen, &(gen_t){ STREAM_N }, sizeof(gen_t));
        carp_output(s, q, 64);
    }
    carp_io *io = carp_start(g, (carp_run_opts){ .workers = workers });
    const uint64_t c0 = carp_cycles();
    uint32_t got = 0, want_sum = 0;
    if (to_device) {
        int buf[CHUNK];
        for (uint32_t sent = 0; sent < STREAM_N;) {
            int n = STREAM_N - sent < CHUNK ? (int)(STREAM_N - sent) : CHUNK;
            for (int k = 0; k < n; k++) { buf[k] = (int)(sent + (uint32_t)k); want_sum += sent + (uint32_t)k; }
            carp_emit_n(io, 0, buf, n);
            sent += (uint32_t)n;
        }
        carp_close(io, 0);
    } else {
        int v[256], m;
        while ((m = carp_pop(io, 0, v, 256)))
            for (int k = 0; k < m; k++)
                if (v[k] != (int)got++) errors++;
    }
    carp_run_stats rs = carp_wait(io);
    const uint64_t c = carp_cycles() - c0;
    if (rs.error) errors += 1000;
    if (to_device) {
        sink_t st;
        carp_state_read(s, &st, sizeof st);
        if (st.items != STREAM_N || st.sum != want_sum) errors++;
    } else if (got != STREAM_N) {
        errors++;
    }
    carp_print(to_device ? "in w=" : "out w="); carp_print_u((uint64_t)workers);
    carp_print(" cycles_per_item="); carp_print_fix(c, STREAM_N);
    carp_print(" steps="); carp_print_u(rs.steps);
    carp_print(" errors="); carp_print_u(errors); carp_print("\n");
}

int main(void) {
    carp_print("ring="); carp_print_u(CARP_HOST_RING_WORDS); carp_print(" chunk="); carp_print_u(CHUNK); carp_print("\n");
    latency(1);
    latency(4);
    stream(1);
    stream(4);
    one_way(1, 1);
    one_way(4, 1);
    one_way(1, 0);
    one_way(4, 0);
    carp_print(errors ? "hostq_bench: FAIL\n" : "hostq_bench: PASS\n");
    carp_exit(errors != 0);
}
