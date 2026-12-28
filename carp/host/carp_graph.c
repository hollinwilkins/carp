// carp's graph objects on the host: building, checking and ordering a
// graph (docs/planning/milestone2.md, 4.2). Portable: BlackParrot
// (carp/host/bp) and x86 (carp/host/x86) both use it; each supplies
// carp__puts and carp__abort.
#include <stdlib.h>
#include <string.h>
#include "carp_host_internal.h"

void carp__fail(carp_graph *g, const char *msg) {
    carp__puts("carp: error: "); carp__puts(msg); carp__puts("\n");
    if (g) g->error = 1;
}

carp_graph *carp_graph_new(void) {
    carp_graph *g = calloc(1, sizeof *g);
    return g;
}

// cap is rounded up to a power of two: the queues index slots with cap - 1
// as a mask (carp_queue.h).
carp_queue *carp_queue_new(carp_graph *g, int cap) {
    if (g->n_queues == CARP_MAX_QUEUES) { carp__fail(g, "too many queues"); return NULL; }
    if (cap < 1 || cap > (1 << 24)) { carp__fail(g, "carp_queue_new: capacity out of range"); return NULL; }
    int p2 = 1;
    while (p2 < cap) p2 <<= 1;
    cap = p2;
    carp_queue *q = &g->queues[g->n_queues];
    *q = (carp_queue){ .g = g, .idx = g->n_queues++, .cap = cap };
    return q;
}

carp_stage *carp_stage_new_(carp_graph *g, carp_any_fn fn, const void *state, uint32_t bytes) {
    if (g->n_stages == CARP_MAX_STAGES) { carp__fail(g, "too many stages"); return NULL; }
    int kind = -1;
    for (int k = 0; k < carp__n_kinds; k++)
        if (carp__host_kinds[k].fn == fn) kind = k;
    if (kind < 0) { carp__fail(g, "carp_stage_new: not a __stage__ function"); return NULL; }
    // 0xffffffff: the stage's State is void *, so its size is unknown
    if (carp__host_kinds[kind].state_bytes != 0xffffffffu && bytes != carp__host_kinds[kind].state_bytes) {
        carp__puts("carp: stage "); carp__puts(carp__host_kinds[kind].name);
        carp__fail(g, ": State size differs from the stage function's");
    }
    carp_stage *s = &g->stages[g->n_stages];
    *s = (carp_stage){ .g = g, .idx = g->n_stages++, .kind = kind, .state_bytes = bytes };
    uint32_t words = (bytes + 3) / 4;
    s->init = calloc(words ? words : 1, 4);
    if (state && bytes) memcpy(s->init, state, bytes);
    return s;
}

void carp_input(carp_stage *s, carp_queue *q) {
    if (s->n_in == CARP_STAGE_IO) { carp__fail(s->g, "too many inputs"); return; }
    s->in[s->n_in++] = q;
    q->consumers++;
}

void carp_output(carp_stage *s, carp_queue *q, int bound) {
    if (s->n_out == CARP_STAGE_IO) { carp__fail(s->g, "too many outputs"); return; }
    s->out[s->n_out] = q;
    s->bound[s->n_out++] = bound;
    q->producers++;
}

void carp_batch(carp_stage *s, int n) { s->batch = n; }

void carp_place(carp_stage *s, int cell) {
    if (cell < 0 || cell >= carp_cells()) { carp__fail(s->g, "carp_place: no such cell"); return; }
    s->cell = cell;
}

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
                carp__puts("carp: stage "); carp__puts(carp__host_kinds[st->kind].name);
                carp__fail(g, ": an output's bound is below 1 or above its queue's capacity (R4 reserve rule)");
                return 0;
            }
            sum += st->bound[o];
        }
        if (sum > CARP_OUT_BUF_WORDS) {
            carp__puts("carp: stage "); carp__puts(carp__host_kinds[st->kind].name);
            carp__fail(g, ": the bounds of its outputs add up to more than the worker's output buffer");
            return 0;
        }
    }
    for (int q = 0; q < g->n_queues; q++)
        if (g->queues[q].producers == 0 || g->queues[q].consumers == 0) {
            carp__fail(g, "a queue has no producer or no consumer");
            return 0;
        }
    return 1;
}

