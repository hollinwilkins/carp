// Host-side graph objects, shared by carp_host.c (tiles) and carp_emu.c
// (BlackParrot alone).
#ifndef CARP_HOST_INTERNAL_H
#define CARP_HOST_INTERNAL_H
#include "carp.h"

struct carp_hq;    // carp_emu.c: a queue in BlackParrot's memory

struct carp_queue {
    carp_graph *g;
    int idx;
    int cap;
    int producers, consumers;
    uint32_t eva;
    struct carp_hq *hq;          // carp_run_host's queue
};

struct carp_stage {
    carp_graph *g;
    int idx;
    int kind;
    uint32_t state_bytes;
    uint32_t *init;              // initial State, copied at carp_stage_new
    uint32_t state_eva;
    int n_in, n_out;
    carp_queue *in[CARP_STAGE_IO], *out[CARP_STAGE_IO];
    int bound[CARP_STAGE_IO];
    int batch;
    uint32_t *host_state;        // carp_run_host's State
};

struct carp_graph {
    int n_stages, n_queues;
    carp_stage stages[CARP_MAX_STAGES];
    carp_queue queues[CARP_MAX_QUEUES];
    int error;                   // a build error was reported
    int ran_on_host;             // the last run was carp_run_host
};

int carp__order_stages(carp_graph *g, int *order);   // downstream first; 0 on a cycle
int carp__check(carp_graph *g);
#endif
