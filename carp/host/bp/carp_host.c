// carp's host runtime on BlackParrot (docs/planning/milestone2.md, 4.2-4.3).
//
// A graph is built in BlackParrot's memory. carp_run checks it, orders the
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

#define HEAP_BASE 0x81800000u
#define HEAP_END  0x82000000u
#define MB(i) (CARP_MBOX + 4u * (i))

static uint32_t run_seq;

static void fail(carp_graph *g, const char *msg) {
    carp_bp_puts("carp: error: "); carp_bp_puts(msg); bp_cprint('\n');
    if (g) g->error = 1;
}

carp_graph *carp_graph_new(void) {
    carp_graph *g = calloc(1, sizeof *g);
    return g;
}

carp_queue *carp_queue_new(carp_graph *g, int cap) {
    if (g->n_queues == CARP_MAX_QUEUES) { fail(g, "too many queues"); return NULL; }
    carp_queue *q = &g->queues[g->n_queues];
    *q = (carp_queue){ .g = g, .idx = g->n_queues++, .cap = cap };
    return q;
}

carp_stage *carp_stage_new_(carp_graph *g, carp_any_fn fn, const void *state, uint32_t bytes) {
    if (g->n_stages == CARP_MAX_STAGES) { fail(g, "too many stages"); return NULL; }
    int kind = -1;
    for (int k = 0; k < carp__n_kinds; k++)
        if (carp__host_kinds[k].fn == fn) kind = k;
    if (kind < 0) { fail(g, "carp_stage_new: not a __stage__ function"); return NULL; }
    // 0xffffffff: the stage's State is void *, so its size is unknown
    if (carp__host_kinds[kind].state_bytes != 0xffffffffu && bytes != carp__host_kinds[kind].state_bytes) {
        carp_bp_puts("carp: stage "); carp_bp_puts(carp__host_kinds[kind].name);
        fail(g, ": State size differs from the stage function's");
    }
    carp_stage *s = &g->stages[g->n_stages];
    *s = (carp_stage){ .g = g, .idx = g->n_stages++, .kind = kind, .state_bytes = bytes };
    uint32_t words = (bytes + 3) / 4;
    s->init = calloc(words ? words : 1, 4);
    if (state && bytes) memcpy(s->init, state, bytes);
    return s;
}

void carp_input(carp_stage *s, carp_queue *q) {
    if (s->n_in == CARP_STAGE_IO) { fail(s->g, "too many inputs"); return; }
    s->in[s->n_in++] = q;
    q->consumers++;
}

void carp_output(carp_stage *s, carp_queue *q, int bound) {
    if (s->n_out == CARP_STAGE_IO) { fail(s->g, "too many outputs"); return; }
    s->out[s->n_out] = q;
    s->bound[s->n_out++] = bound;
    q->producers++;
}

void carp_batch(carp_stage *s, int n) { s->batch = n; }

// Downstream first: reverse topological order. Returns 0 on a cycle.
int carp__order_stages(carp_graph *g, int *order) {
    int indeg[CARP_MAX_STAGES] = {0}, n = 0, topo[CARP_MAX_STAGES];
    for (int t = 0; t < g->n_stages; t++)
        for (int i = 0; i < g->stages[t].n_in; i++)
            for (int s = 0; s < g->n_stages; s++)
                for (int o = 0; o < g->stages[s].n_out; o++)
                    if (g->stages[s].out[o] == g->stages[t].in[i]) indeg[t]++;
    int done[CARP_MAX_STAGES] = {0};
    for (int round = 0; round < g->n_stages; round++) {
        int pick = -1;
        for (int s = 0; s < g->n_stages && pick < 0; s++)
            if (!done[s] && indeg[s] == 0) pick = s;
        if (pick < 0) return 0;
        done[pick] = 1;
        topo[n++] = pick;
        carp_stage *p = &g->stages[pick];
        for (int o = 0; o < p->n_out; o++)
            for (int t = 0; t < g->n_stages; t++)
                for (int i = 0; i < g->stages[t].n_in; i++)
                    if (g->stages[t].in[i] == p->out[o]) indeg[t]--;
    }
    for (int i = 0; i < n; i++) order[i] = topo[n - 1 - i];
    return 1;
}

int carp__check(carp_graph *g) {
    if (g->error) return 0;
    for (int s = 0; s < g->n_stages; s++) {
        carp_stage *st = &g->stages[s];
        int sum = 0;
        for (int o = 0; o < st->n_out; o++) {
            if (st->bound[o] < 1 || st->bound[o] > st->out[o]->cap) {
                carp_bp_puts("carp: stage "); carp_bp_puts(carp__host_kinds[st->kind].name);
                fail(g, ": an output's bound is below 1 or above its queue's capacity (R4 reserve rule)");
                return 0;
            }
            sum += st->bound[o];
        }
        if (sum > CARP_OUT_BUF_WORDS) {
            carp_bp_puts("carp: stage "); carp_bp_puts(carp__host_kinds[st->kind].name);
            fail(g, ": the bounds of its outputs add up to more than the worker's output buffer");
            return 0;
        }
    }
    for (int q = 0; q < g->n_queues; q++)
        if (g->queues[q].producers == 0 || g->queues[q].consumers == 0) {
            fail(g, "a queue has no producer or no consumer");
            return 0;
        }
    return 1;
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
        d.q[q] = (carp_desc_queue){ cq->eva, (uint32_t)cq->cap, (uint32_t)cq->producers, 0 };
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
    if (heap > HEAP_END) { fail(g, "the graph doesn't fit in the carp heap (8 MB)"); st.error = (uint32_t)-1; return st; }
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
