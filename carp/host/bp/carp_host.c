// carp's host runtime on BlackParrot (docs/planning/milestone2.md, 4.2-4.3).
//
// A graph is built in BlackParrot's memory (carp/host/carp_graph.c). carp_run checks it, orders the
// stages downstream first, lays out the descriptor, the States and the
// queues in the carp heap through the vcache window, and launches the tiles
// through their mailboxes (carp/device/carp_main.c). CARP_MBOX, the tiles'
// mailbox address, comes from mbox.h, which the build generates from the
// tile ELF.
#include <stdlib.h>
#include <string.h>
#include "carp.h"
#include "carp_bp.h"
#include "mbox.h"
#include "carp_host_internal.h"

// The carp heap (manycore DRAM addresses; milestone3.md 4.5). BlackParrot's
// own image starts at 0x82000000 and is a few MB; the vcache windows alias
// past 0x90000000 (bringup.md 3.5).
#define HEAP_BASE 0x84000000u   // each run's descriptor, States and queues
#define HEAP_END  0x88000000u
#define BUF_BASE  0x88000000u   // carp_alloc: program lifetime
#define BUF_END   0x8c000000u
#define MB(i) (CARP_MBOX + 4u * (i))

static uint32_t run_seq;
int carp__ran_on_host;

void carp__puts(const char *s) { carp_bp_puts(s); }
void carp__abort(void) { carp_stop(); bp_finish(1); __builtin_unreachable(); }
static void fail(carp_graph *g, const char *msg) { carp__fail(g, msg); }

/* ------------------------------------------------------------ buffers */

typedef struct { uint32_t d, bytes; void *host; } buffer;
static buffer bufs[64];
static int n_bufs;
static uint32_t buf_next = BUF_BASE;

int carp_cells(void) { return 1; }
carp_dptr carp_alloc_in(int cell, uint32_t bytes) { (void)cell; return carp_alloc(bytes); }

carp_dptr carp_alloc(uint32_t bytes) {
    uint32_t d = (buf_next + 127u) & ~127u;
    if (n_bufs == 64 || d + bytes > BUF_END) {
        carp_bp_puts("carp_alloc: out of buffer space (64 MB, 64 buffers)\n");
        carp__abort();
    }
    buf_next = d + bytes;
    bufs[n_bufs++] = (buffer){ d, bytes, NULL };
    return d;
}

static buffer *find(carp_dptr d) {
    for (int i = 0; i < n_bufs; i++)
        if (d >= bufs[i].d && d - bufs[i].d < bufs[i].bytes) return &bufs[i];
    return NULL;
}

// carp_run_host's copy, made on first use (BlackParrot's malloc heap is small).
void *carp__host_ptr(carp_dptr d) {
    buffer *b = find(d);
    if (!b) { carp_bp_puts("carp_ptr: not a carp_alloc address\n"); carp__abort(); }
    if (!b->host) {
        b->host = malloc(b->bytes);
        if (!b->host) { carp_bp_puts("carp_ptr: no BlackParrot memory for a host copy\n"); carp__abort(); }
        carp_read(b->host, b->d, b->bytes);
    }
    return (uint8_t *)b->host + (d - b->d);
}
void *carp_ptr(carp_dptr d) { return carp__host_ptr(d); }

// Words through the vcache window; a host copy, if there is one, is kept in step.
void carp_write(carp_dptr d, const void *src, uint32_t bytes) {
    buffer *b = find(d);
    if (b && b->host) memcpy((uint8_t *)b->host + (d - b->d), src, bytes);
    const uint8_t *p = src;
    uint32_t w;
    for (uint32_t i = 0; i < bytes; i += 4) {
        w = 0;
        memcpy(&w, p + i, bytes - i < 4 ? bytes - i : 4);
        *carp_bp_dram_ptr(d + i) = w;
    }
}

void carp_read(void *dst, carp_dptr d, uint32_t bytes) {
    buffer *b = find(d);
    if (carp__ran_on_host && b && b->host) { memcpy(dst, (uint8_t *)b->host + (d - b->d), bytes); return; }
    uint8_t *p = dst;
    for (uint32_t i = 0; i < bytes; i += 4) {
        uint32_t w = *carp_bp_dram_ptr(d + i);
        memcpy(p + i, &w, bytes - i < 4 ? bytes - i : 4);
    }
}

static uint32_t heap;
static uint32_t alloc(uint32_t bytes, uint32_t align) {
    heap = (heap + align - 1) & ~(align - 1);
    uint32_t p = heap;
    heap += bytes;
    return p;
}

static void window_write(uint32_t eva, const void *src, uint32_t bytes) {
    carp_bp_dram_write(eva, (const uint32_t *)src, (bytes + 3) / 4);
}

carp_run_stats carp_run(carp_graph *g, carp_run_opts opts) {
    carp_run_stats st = { 0 };
    int order[CARP_MAX_STAGES];
    if (!carp__check(g) || !carp__order_stages(g, order)) {
        if (!g->error) fail(g, "the graph has a cycle (R4: no progress guarantee)");
        st.error = (uint32_t)-1;
        return st;
    }
    if (opts.workers < 1 || opts.workers > CARP_TILES) opts.workers = CARP_TILES;
    g->ran_on_host = 0;
    carp__ran_on_host = 0;

    // Layout: descriptor, worker stage table, done counter, queues, States.
    static carp_desc d;
    memset(&d, 0, sizeof d);
    heap = HEAP_BASE;
    uint32_t desc_eva = alloc(sizeof d, 128);
    d.magic = CARP_DESC_MAGIC;
    d.n_stages = g->n_stages;
    d.n_queues = g->n_queues;
    d.bulk = opts.bulk;
    d.workers = opts.workers;
    d.rt_stages = alloc(CARP_RT_STAGE_BYTES * g->n_stages, 128);
    d.done_count = alloc(32, 32);
    for (int q = 0; q < g->n_queues; q++) {
        carp_queue *cq = &g->queues[q];
        cq->eva = alloc(carp_mpmc_bytes_rv32(cq->cap), 128);
        d.q[q] = (carp_desc_queue){ cq->eva, (uint32_t)cq->cap, (uint32_t)cq->producers, 1 };
    }
    for (int i = 0; i < g->n_stages; i++) {
        carp_stage *s = &g->stages[order[i]];
        s->state_eva = alloc(s->state_bytes ? s->state_bytes : 4, 128);
        carp_desc_stage *ds = &d.s[i];
        ds->kind = s->kind;
        ds->state = s->state_eva;
        ds->n_in = s->n_in;
        ds->n_out = s->n_out;
        for (int k = 0; k < s->n_in; k++) ds->in[k] = s->in[k]->idx;
        for (int k = 0; k < s->n_out; k++) { ds->out[k] = s->out[k]->idx; ds->bound[k] = s->bound[k]; }
        ds->batch = s->batch;
        window_write(s->state_eva, s->init, s->state_bytes);
    }
    if (heap > HEAP_END) { fail(g, "the graph doesn't fit in the carp heap (64 MB)"); st.error = (uint32_t)-1; return st; }
    window_write(desc_eva, &d, sizeof d);
    carp_bp_fence();

    // Launch: descriptor address to every tile, then the sequence number.
    uint32_t seq = ++run_seq;
    uint64_t c0 = carp_bp_cycles();
    for (int t = 0; t < CARP_TILES; t++) carp_bp_store(t & 1, t >> 1, MB(CARP_MB_DESC), desc_eva);
    for (int t = 0; t < CARP_TILES; t++) carp_bp_store(t & 1, t >> 1, MB(CARP_MB_GO), seq);
    while (carp_bp_load(0, 0, MB(CARP_MB_DONE)) != seq) {
        uint64_t t = carp_bp_cycles();
        while (carp_bp_cycles() - t < 256) { }
    }
    st.cycles = carp_bp_cycles() - c0;
    st.error = carp_bp_load(0, 0, MB(CARP_MB_ERROR));
    st.steps = *carp_bp_dram_ptr(desc_eva + __builtin_offsetof(carp_desc, steps));
    return st;
}

void carp_state_read(carp_stage *s, void *dst, uint32_t bytes) {
    if (s->g->ran_on_host) { memcpy(dst, s->host_state, bytes); return; }
    uint32_t words = (bytes + 3) / 4, tmp;
    uint8_t *d = dst;
    for (uint32_t i = 0; i < words; i++) {
        tmp = *carp_bp_dram_ptr(s->state_eva + 4 * i);
        uint32_t n = bytes - 4 * i < 4 ? bytes - 4 * i : 4;
        memcpy(d + 4 * i, &tmp, n);
    }
}

uint32_t carp__hq_hwm(struct carp_hq *hq);
uint32_t carp_queue_hwm(carp_queue *q) {
    if (q->g->ran_on_host) return carp__hq_hwm(q->hq);
    return *carp_bp_dram_ptr(q->eva + CARP_MPMC_HWM_OFFSET);
}

void carp_stop(void) {
    for (int t = 0; t < CARP_TILES; t++) carp_bp_store(t & 1, t >> 1, MB(CARP_MB_GO), (uint32_t)-1);
}

void carp_print(const char *s) { carp_bp_puts(s); }
void carp_print_u(uint64_t v) { carp_bp_putu(v); }
void carp_print_fix(uint64_t v, uint64_t d) { carp_bp_putfix(v, d ? d : 1); }
uint64_t carp_cycles(void) { return carp_bp_cycles(); }
void carp_exit(int code) {
    carp_stop();
    bp_finish(code ? 1 : 0);
}
