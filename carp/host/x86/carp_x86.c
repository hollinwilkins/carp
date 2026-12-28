// carp's host runtime on x86 (docs/planning/milestone3.md 3.2): a carp
// program built natively runs on the workstation, so stage code can be
// checked (and debugged) before the board. carp_run is the CPU runtime
// (carp_cpu.c: opts.workers threads, the tiles' worker loop and queues);
// carp_run_host the one-thread scheduler (carp_emu.c). Buffers are host
// memory with made-up device addresses in the board's buffer range.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "carp_host_internal.h"

int carp__ran_on_host;

void carp__puts(const char *s) { fputs(s, stdout); }
void carp__abort(void) { fflush(stdout); exit(1); }

typedef struct { uint32_t d, bytes; uint8_t *host; } buffer;
static buffer bufs[64];
static int n_bufs;
static uint32_t buf_next = 0x88000000u;

int carp_cells(void) { return 1; }
carp_dptr carp_alloc_in(int cell, uint32_t bytes) { (void)cell; return carp_alloc(bytes); }

carp_dptr carp_alloc(uint32_t bytes) {
    uint32_t d = (buf_next + 127u) & ~127u;
    if (n_bufs == 64 || d + bytes > 0x8c000000u) { carp__puts("carp_alloc: out of buffer space\n"); carp__abort(); }
    buf_next = d + bytes;
    bufs[n_bufs++] = (buffer){ d, bytes, calloc(1, bytes ? bytes : 1) };
    return d;
}

void *carp__host_ptr(carp_dptr d) {
    for (int i = 0; i < n_bufs; i++)
        if (d >= bufs[i].d && d - bufs[i].d < bufs[i].bytes) return bufs[i].host + (d - bufs[i].d);
    fprintf(stdout, "carp_ptr: 0x%08x is not a carp_alloc address\n", d);
    carp__abort();
}
void *carp_ptr(carp_dptr d) { return carp__host_ptr(d); }
void carp_write(carp_dptr d, const void *src, uint32_t bytes) { if (bytes) memcpy(carp__host_ptr(d), src, bytes); }
void carp_read(void *dst, carp_dptr d, uint32_t bytes) { if (bytes) memcpy(dst, carp__host_ptr(d), bytes); }

// The CPU runtime (carp_cpu.c): opts.workers threads; CARP_X86_SERIAL=1
// for carp_run_host instead.
carp_run_stats carp_run(carp_graph *g, carp_run_opts opts) {
    const char *serial = getenv("CARP_X86_SERIAL");
    if (serial && *serial && *serial != '0') { g->ran_cpu = 0; return carp__run_host(g, opts.bulk); }
    return carp__run_cpu(g, opts);
}

void carp_state_read(carp_stage *s, void *dst, uint32_t bytes) { memcpy(dst, s->host_state, bytes); }

uint32_t carp__hq_hwm(struct carp_hq *hq);
uint32_t carp_queue_hwm(carp_queue *q) { return q->g->ran_cpu ? q->cpu_hwm : carp__hq_hwm(q->hq); }

void carp_stop(void) {}
void carp_print(const char *s) { fputs(s, stdout); }
void carp_print_u(uint64_t v) { printf("%llu", (unsigned long long)v); }
void carp_print_fix(uint64_t v, uint64_t d) {
    if (!d) d = 1;
    const uint64_t c = (v * 100 + d / 2) / d;    // as carp_bp_putfix
    printf("%llu.%02llu", (unsigned long long)(c / 100), (unsigned long long)(c % 100));
}
uint64_t carp_cycles(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;   // nanoseconds on x86
}
void carp_exit(int code) { fflush(stdout); exit(code ? 1 : 0); }
