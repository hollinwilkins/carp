// Host-side graph objects, shared by carp_graph.c (building), carp_emu.c
// (carp_run_host) and each platform's runtime: carp/host/bp (BlackParrot,
// runs on the tiles) and carp/host/x86 (x86: carp_run_host and the
// multithreaded CPU runtime, carp_cpu.c).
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
    uint32_t cpu_hwm;            // the CPU runtime's high-water mark (carp_cpu.c)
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
    int cell;                    // carp_place: the cell whose workers run it
    uint32_t *host_state;        // carp_run_host's State
};

struct carp_graph {
    int n_stages, n_queues;
    carp_stage stages[CARP_MAX_STAGES];
    carp_queue queues[CARP_MAX_QUEUES];
    int error;                   // a build error was reported
    int ran_on_host;             // the last run was carp_run_host or the CPU runtime
    int ran_cpu;                 // the last run was the CPU runtime (x86 carp_run)
};

// What a host step's carp_io points at. carp_run_host leaves buf and pop
// NULL: emits go straight into its rings. The CPU runtime (carp_cpu.c) sets
// them: emits go to a reserved buffer, pops to a carp_mpmc.
struct carp_hio {
    carp_stage *s;
    int count[CARP_STAGE_IO];               // emitted this step, per output
    int *buf[CARP_STAGE_IO];
    int (*pop)(struct carp_hio *h, int i, int *out, int max);
    void *rt;
};

int carp__order_stages(carp_graph *g, int *order);   // downstream first; 0 on a cycle
int carp__check(carp_graph *g);
void carp__fail(carp_graph *g, const char *msg);     // reports a build error

// Supplied by each platform.
void carp__puts(const char *s);
void carp__abort(void) __attribute__((noreturn));

// Buffers (carp_alloc): device address ranges, with a host copy for
// carp_run_host. carp_host_ptr finds a device address's host copy.
void *carp__host_ptr(carp_dptr d);
carp_run_stats carp__run_host(carp_graph *g, int bulk);  // carp_run_host, optionally in bulk mode
carp_run_stats carp__run_cpu(carp_graph *g, carp_run_opts opts);   // x86: the CPU runtime
extern int carp__ran_on_host;                        // the last run was carp_run_host
#endif
