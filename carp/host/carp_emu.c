// carp_run_host: a graph on BlackParrot alone (docs/planning/milestone2.md,
// P4). The stage bodies are the ones the host pass compiled from the same
// source. The scheduler follows the tiles' rules (milestone1.md 4.1, R4):
// it scans downstream first, runs a stage only when it has work and room for
// `bound` items on every output, and never waits inside a step. With one
// "worker" there are no claims or fences; queues are rings in BlackParrot's
// memory. A step that returns CARP_BLOCKED made no progress (it popped and
// emitted nothing), so the scan goes on to the next stage.
#include <stdlib.h>
#include <string.h>
#include "carp_host_internal.h"

struct carp_hq {
    int32_t *slot;
    int cap, head, count;
    int open;            // producers still running
    uint32_t hwm;
};

uint32_t carp__hq_hwm(struct carp_hq *hq) { return hq ? hq->hwm : 0; }

int carp_pop(carp_io *io, int i, int *out, int max) {
    if (io->h->pop) return io->h->pop(io->h, i, out, max);
    struct carp_hq *q = io->h->s->in[i]->hq;
    int n = q->count < max ? q->count : max;
    for (int k = 0; k < n; k++) out[k] = q->slot[(q->head + k) % q->cap];
    q->head = (q->head + n) % q->cap;
    q->count -= n;
    return n;
}

void carp_emit(carp_io *io, int o, int v) {
    carp_stage *s = io->h->s;
    if (io->h->count[o] >= s->bound[o]) {
        carp__puts("carp_run_host: a step emitted more than its bound on an output\n");
        carp__abort();
    }
    if (io->h->buf[o]) { io->h->buf[o][io->h->count[o]++] = v; return; }
    struct carp_hq *q = s->out[o]->hq;
    q->slot[(q->head + q->count) % q->cap] = v;
    q->count++;
    if ((uint32_t)q->count > q->hwm) q->hwm = q->count;
    io->h->count[o]++;
}

int carp_room(const carp_io *io, int o) { return io->h->s->bound[o] - io->h->count[o]; }

// bulk: a stage with inputs runs only once they are all closed (the
// tiles' bulk mode, one stage at a time as on a GPU).
carp_run_stats carp__run_host(carp_graph *g, int bulk) {
    carp_run_stats st = { 0 };
    int order[CARP_MAX_STAGES], done[CARP_MAX_STAGES] = { 0 }, pending[CARP_MAX_STAGES] = { 0 };
    if (!carp__check(g) || !carp__order_stages(g, order)) { st.error = (uint32_t)-1; return st; }
    g->ran_on_host = 1;
    g->ran_cpu = 0;
    carp__ran_on_host = 1;
    for (int q = 0; q < g->n_queues; q++) {
        carp_queue *cq = &g->queues[q];
        if (!cq->hq) cq->hq = calloc(1, sizeof *cq->hq);
        free(cq->hq->slot);
        *cq->hq = (struct carp_hq){ .slot = calloc(cq->cap, 4), .cap = cq->cap, .open = cq->producers };
    }
    for (int i = 0; i < g->n_stages; i++) {
        carp_stage *s = &g->stages[i];
        uint32_t words = (s->state_bytes + 3) / 4;
        free(s->host_state);
        s->host_state = calloc(words ? words : 1, 4);
        memcpy(s->host_state, s->init, s->state_bytes);
    }
    uint64_t c0 = carp_cycles();
    int remaining = g->n_stages;
    while (remaining) {
        int ran = 0;
        for (int i = 0; i < g->n_stages && !ran; i++) {
            int si = order[i];
            carp_stage *s = &g->stages[si];
            if (done[si]) continue;
            int closed = 1, ready = 0;
            for (int k = 0; k < s->n_in; k++) {
                if (s->in[k]->hq->open) closed = 0;
                if (s->in[k]->hq->count) ready = 1;
            }
            int final = closed && !ready;
            if (s->n_in && !ready && !closed && !pending[si]) continue;
            if (bulk && s->n_in && !closed && !pending[si]) continue;
            int room = 1;
            for (int o = 0; o < s->n_out; o++)
                if (s->out[o]->hq->cap - s->out[o]->hq->count < s->bound[o]) room = 0;
            if (!room) continue;
            struct carp_hio h = { .s = s };
            carp_io io = { .final = s->n_in ? final : 0, .pending = 0, .h = &h };
            carp_status r = ((carp_status (*)(void *, carp_io *))carp__host_kinds[s->kind].fn)(s->host_state, &io);
            if (r == CARP_BLOCKED) continue;     // no progress: try the next stage
            pending[si] = io.pending;
            st.steps++;
            ran = 1;
            if (r == CARP_DONE) {
                done[si] = 1;
                remaining--;
                for (int o = 0; o < s->n_out; o++) s->out[o]->hq->open--;
            }
        }
        if (!ran) {
            carp__puts("carp_run_host: no stage can run (deadlock)\n");
            st.error = (uint32_t)-2;
            break;
        }
    }
    st.cycles = carp_cycles() - c0;
    return st;
}

carp_run_stats carp_run_host(carp_graph *g) { return carp__run_host(g, 0); }
