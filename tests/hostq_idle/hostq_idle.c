// The cost of host queues that carry nothing (docs/planning/milestone7.md P4).
//
//   gen --q--> sink --done--> host          (and with K idle queues:)
//   host --idle[k]--> nap[k]                 k < K, empty until the end
//
// gen emits N items, sink sums them and sends the sum to the host. The host
// waits for the sum (a blocking koibl_pop), then closes the idle queues and
// ends the run. Each idle queue's recv stage waits on its ring's tail word,
// so every worker's scan checks it: the difference against K = 0 is what an
// idle host queue costs a graph that is busy elsewhere. "plain" is the same
// gen and sink under koibl_run, with no host stage.
#include "koibl.h"

#ifndef N
#define N 200000
#endif

typedef struct { uint32_t n; } gen_t;
typedef struct { uint32_t sum, report; } sink_t;   // report: send the sum on output 0
typedef struct { uint32_t got; } nap_t;

__stage__ void hqi_gen(gen_t *s, koibl_io *io) {
    for (uint32_t k = 0; k < s->n; k++) koibl_emit(io, 0, (int)k);
}

__stage__ void hqi_sink(sink_t *s, koibl_io *io) {
    int v[64], n;
    while ((n = koibl_pop(io, 0, v, 64)))
        for (int k = 0; k < n; k++) s->sum += (uint32_t)v[k];
    if (s->report) koibl_emit(io, 0, (int)s->sum);
}

__stage__ void hqi_nap(nap_t *s, koibl_io *io) {
    int v[8], n;
    while ((n = koibl_pop(io, 0, v, 8))) s->got += (uint32_t)n;
}

static uint32_t errors;
static const uint32_t want = (uint32_t)((uint64_t)N * (N - 1) / 2);

static koibl_graph *build(int host, int k_idle) {
    koibl_graph *g = koibl_graph_new();
    koibl_queue *q = koibl_queue_new(g, 256);
    koibl_stage *gen = koibl_stage_new(g, hqi_gen, &(gen_t){ N }, sizeof(gen_t));
    koibl_produce(gen, q, 64);
    koibl_stage *sink = koibl_stage_new(g, hqi_sink, &(sink_t){ 0, (uint32_t)host }, sizeof(sink_t));
    koibl_consume(sink, q);
    if (!host) return g;
    koibl_queue *done = koibl_queue_new(g, 4);
    koibl_produce(sink, done, 1);
    koibl_stage *h = koibl_host_stage(g);
    koibl_consume(h, done);
    for (int k = 0; k < k_idle; k++) {
        koibl_queue *iq = koibl_queue_new(g, 16);
        koibl_produce(h, iq, 1);
        koibl_stage *nap = koibl_stage_new(g, hqi_nap, &(nap_t){ 0 }, sizeof(nap_t));
        koibl_consume(nap, iq);
    }
    return g;
}

static void plain(int workers) {
    koibl_run_stats rs = koibl_run(build(0, 0), (koibl_run_opts){ .workers = workers });
    if (rs.error) errors += 1000;
    koibl_print("plain  w="); koibl_print_u((uint64_t)workers);
    koibl_print(" K=- cycles/item="); koibl_print_fix(rs.cycles, N);
    koibl_print(" steps="); koibl_print_u(rs.steps);
    koibl_print(" errors="); koibl_print_u(errors); koibl_print("\n");
}

static void hosted(int workers, int k_idle) {
    koibl_graph *g = build(1, k_idle);
    const uint64_t c0 = koibl_cycles();
    koibl_io *io = koibl_start(g, (koibl_run_opts){ .workers = workers });
    int sum = 0;
    if (koibl_pop(io, 0, &sum, 1) != 1 || (uint32_t)sum != want) errors++;
    const uint64_t c = koibl_cycles() - c0;     // until the host has the sum
    for (int k = 0; k < k_idle; k++) koibl_close(io, k);
    koibl_run_stats rs = koibl_wait(io);
    if (rs.error) errors += 1000;
    koibl_print("hosted w="); koibl_print_u((uint64_t)workers);
    koibl_print(" K="); koibl_print_u((uint64_t)k_idle);
    koibl_print(" cycles/item="); koibl_print_fix(c, N);
    koibl_print(" steps="); koibl_print_u(rs.steps);
    koibl_print(" errors="); koibl_print_u(errors); koibl_print("\n");
}

int main(void) {
    for (int w = 1; w <= 4; w += 3) {
        plain(w);
        hosted(w, 0);
        hosted(w, 1);
        hosted(w, 4);
    }
    koibl_print(errors ? "hostq_idle: FAIL\n" : "hostq_idle: PASS\n");
    koibl_exit(errors != 0);
}
