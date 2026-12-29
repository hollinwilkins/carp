// The cost of host queues that carry nothing (docs/planning/milestone7.md P4).
//
//   gen --q--> sink --done--> host          (and with K idle queues:)
//   host --idle[k]--> nap[k]                 k < K, empty until the end
//
// gen emits N items, sink sums them and sends the sum to the host. The host
// waits for the sum (a blocking carp_pop), then closes the idle queues and
// ends the run. Each idle queue's recv stage waits on its ring's tail word,
// so every worker's scan checks it: the difference against K = 0 is what an
// idle host queue costs a graph that is busy elsewhere. "plain" is the same
// gen and sink under carp_run, with no host stage.
#include "carp.h"

#ifndef N
#define N 200000
#endif

typedef struct { uint32_t n; } gen_t;
typedef struct { uint32_t sum, report; } sink_t;   // report: send the sum on output 0
typedef struct { uint32_t got; } nap_t;

__stage__ void hqi_gen(gen_t *s, carp_io *io) {
    for (uint32_t k = 0; k < s->n; k++) carp_emit(io, 0, (int)k);
}

__stage__ void hqi_sink(sink_t *s, carp_io *io) {
    int v[64], n;
    while ((n = carp_pop(io, 0, v, 64)))
        for (int k = 0; k < n; k++) s->sum += (uint32_t)v[k];
    if (s->report) carp_emit(io, 0, (int)s->sum);
}

__stage__ void hqi_nap(nap_t *s, carp_io *io) {
    int v[8], n;
    while ((n = carp_pop(io, 0, v, 8))) s->got += (uint32_t)n;
}

static uint32_t errors;
static const uint32_t want = (uint32_t)((uint64_t)N * (N - 1) / 2);

static carp_graph *build(int host, int k_idle) {
    carp_graph *g = carp_graph_new();
    carp_queue *q = carp_queue_new(g, 256);
    carp_stage *gen = carp_stage_new(g, hqi_gen, &(gen_t){ N }, sizeof(gen_t));
    carp_output(gen, q, 64);
    carp_stage *sink = carp_stage_new(g, hqi_sink, &(sink_t){ 0, (uint32_t)host }, sizeof(sink_t));
    carp_input(sink, q);
    if (!host) return g;
    carp_queue *done = carp_queue_new(g, 4);
    carp_output(sink, done, 1);
    carp_stage *h = carp_host_stage(g);
    carp_input(h, done);
    for (int k = 0; k < k_idle; k++) {
        carp_queue *iq = carp_queue_new(g, 16);
        carp_output(h, iq, 1);
        carp_stage *nap = carp_stage_new(g, hqi_nap, &(nap_t){ 0 }, sizeof(nap_t));
        carp_input(nap, iq);
    }
    return g;
}

static void plain(int workers) {
    carp_run_stats rs = carp_run(build(0, 0), (carp_run_opts){ .workers = workers });
    if (rs.error) errors += 1000;
    carp_print("plain  w="); carp_print_u((uint64_t)workers);
    carp_print(" K=- cycles/item="); carp_print_fix(rs.cycles, N);
    carp_print(" steps="); carp_print_u(rs.steps);
    carp_print(" errors="); carp_print_u(errors); carp_print("\n");
}

static void hosted(int workers, int k_idle) {
    carp_graph *g = build(1, k_idle);
    const uint64_t c0 = carp_cycles();
    carp_io *io = carp_start(g, (carp_run_opts){ .workers = workers });
    int sum = 0;
    if (carp_pop(io, 0, &sum, 1) != 1 || (uint32_t)sum != want) errors++;
    const uint64_t c = carp_cycles() - c0;     // until the host has the sum
    for (int k = 0; k < k_idle; k++) carp_close(io, k);
    carp_run_stats rs = carp_wait(io);
    if (rs.error) errors += 1000;
    carp_print("hosted w="); carp_print_u((uint64_t)workers);
    carp_print(" K="); carp_print_u((uint64_t)k_idle);
    carp_print(" cycles/item="); carp_print_fix(c, N);
    carp_print(" steps="); carp_print_u(rs.steps);
    carp_print(" errors="); carp_print_u(errors); carp_print("\n");
}

int main(void) {
    for (int w = 1; w <= 4; w += 3) {
        plain(w);
        hosted(w, 0);
        hosted(w, 1);
        hosted(w, 4);
    }
    carp_print(errors ? "hostq_idle: FAIL\n" : "hostq_idle: PASS\n");
    carp_exit(errors != 0);
}
