// carp's CPU runtime: carp_run on x86 runs a graph on `workers` threads, the
// way the tiles do (carp/device/worker.c), so stage code meets the races it
// meets on the board before it gets there. carp_run_host stays the one-thread
// scheduler, whose fixed order hides them (bringup.md B27).
//
// The queues are the tiles' own: carp/device/carp_queue.h's Q3 mpmc, built
// with CARP_CPU, which turns its amoadd, amoswap and fence into compiler
// atomics (prim.h). The worker loop follows worker.c line by line: scan the
// stages downstream first, claim one with an atomic swap, run a step only
// with input (or pending set, or closed inputs to flush) and `bound` credits
// reserved on every output, commit what it emitted, close the outputs when it
// returns CARP_DONE. A CARP_BLOCKED step gives its credits back.
//
// What it adds for testing:
//   - a watchdog: no step finishes for CARP_CPU_TIMEOUT seconds (default 5)
//     and the run stops with error -2 and a dump of every stage and queue
//     (a deadlock, such as a stage that holds work without setting pending);
//   - CARP_CPU_WORKERS=N: N threads whatever the program asks for (1..64);
//   - CARP_CPU_JITTER=1 (seed CARP_CPU_SEED): each scan starts at a random
//     stage and workers yield the CPU at random between steps, so other
//     interleavings come up;
//   - CARP_X86_SERIAL=1: carp_run is carp_run_host, as before.
// Stats: cycles are nanoseconds; steps counts steps that made progress.
#define _GNU_SOURCE 1             // pthread_timedjoin_np
#define CARP_CPU 1
#define CARP_STATS 1
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "carp_host_internal.h"
#include "../../device/carp_queue.h"

#define MAX_THREADS 64

typedef struct {
    volatile int claim;    int _p0[15];   // own cache lines, as the tiles' own DRAM lines
    volatile int done;     int _p1[15];
    volatile int pending;  int _p2[15];
    carp_stage *s;
    carp_status (*step)(void *, carp_io *);
    int n_in, n_out, batch;
    carp_mpmc *in[CARP_STAGE_IO], *out[CARP_STAGE_IO];
    int bound[CARP_STAGE_IO], cap[CARP_STAGE_IO];
} cstage;

typedef struct {
    int n, bulk, jitter, buf_words;
    cstage *st;                           // n, downstream first
    carp_mpmc *q[CARP_MAX_QUEUES];
    volatile int done_count;   int _p0[15];
    volatile int steps;        int _p1[15];
    volatile int stop;         int _p2[15];
    uint64_t end_ns;                      // when the last stage finished
} crt;

// at: where the worker is, for the watchdog's report: -1 scanning, else
// stage * 8 + AT_STEP, AT_POP (in carp_pop), AT_COMMIT.
enum { AT_STEP = 1, AT_POP = 2, AT_COMMIT = 3 };
typedef struct { crt *r; int id; uint64_t rng; pthread_t th; volatile int at; } cworker;
static _Thread_local cworker *self;

static uint64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

static uint64_t rnd(uint64_t *s) {     // xorshift64*
    *s ^= *s >> 12; *s ^= *s << 25; *s ^= *s >> 27;
    return *s * 0x2545f4914f6cdd1dull;
}

static int cpu_pop(struct carp_hio *h, int i, int *out, int max) {
    cstage *c = h->rt;
    if (max <= 0) return 0;
    const int at = self->at;
    self->at = (at & ~7) | AT_POP;
    const int n = carp_mpmc_try_pop(c->in[i], out, max);
    self->at = at;
    return n;
}

// worker.c has_work: can c run now? Sets *final.
static int has_work(crt *r, cstage *c, int *final, int want) {
    *final = 0;
    if (c->n_in == 0 || c->pending) return 1;
    int closed = 1, ready = 0;
    for (int i = 0; i < c->n_in; i++) {
        if (c->in[i]->open) closed = 0;       // open before ready (finish_stage's fence)
        int k = c->in[i]->ready;
        if (k >= want || (k > 0 && closed)) ready = 1;
    }
    if (r->bulk) {
        if (!closed) return 0;
        *final = !ready;
        return 1;
    }
    if (ready) return 1;
    if (closed) { *final = 1; return 1; }
    return 0;
}

static int has_room(cstage *c) {
    for (int o = 0; o < c->n_out; o++)
        if (c->out[o]->credits < c->bound[o]) return 0;
    return 1;
}

static void finish_stage(crt *r, cstage *c) {
    carp_fence();
    for (int o = 0; o < c->n_out; o++) carp_amoadd(&c->out[o]->open, -1);
    c->done = 1;
    carp_fence();
    if (carp_amoadd(&r->done_count, 1) == r->n - 1) r->end_ns = now_ns();
}

static int try_step(crt *r, cstage *c, int *buf, cworker *w) {
    int final;
    if (!has_work(r, c, &final, 1)) return 0;
    struct carp_hio h;
    memset(&h, 0, sizeof h);
    h.s = c->s; h.pop = cpu_pop; h.rt = c;
    int o, used = 0;
    for (o = 0; o < c->n_out; o++) {
        h.buf[o] = buf + used;
        used += c->bound[o];
        if (!carp_mpmc_reserve(c->out[o], c->bound[o])) break;
    }
    if (o < c->n_out) {
        while (o-- > 0) carp_mpmc_unreserve(c->out[o], c->bound[o]);
        return 0;
    }
    if (r->jitter && (rnd(&w->rng) & 7) == 0) sched_yield();
    carp_io io = { .final = final, .pending = 0, .h = &h };
    w->at = (int)(c - r->st) * 8 + AT_STEP;
    carp_status st = c->step(c->s->host_state, &io);
    w->at = (int)(c - r->st) * 8 + AT_COMMIT;
    if (st == CARP_BLOCKED) {
        for (o = 0; o < c->n_out; o++) carp_mpmc_unreserve(c->out[o], c->bound[o]);
        w->at = -1;
        return 0;
    }
    c->pending = io.pending;
    for (o = 0; o < c->n_out; o++)
        carp_mpmc_commit(c->out[o], h.buf[o], h.count[o], c->bound[o], c->cap[o]);
    if (st == CARP_DONE) finish_stage(r, c);
    carp_amoadd(&r->steps, 1);
    w->at = -1;
    return 1;
}

static void *worker(void *arg) {
    cworker *w = arg;
    crt *r = w->r;
    self = w;
    w->at = -1;
    int *buf = malloc(sizeof(int) * (size_t)(r->buf_words ? r->buf_words : 1));
    int idle = 0;
    while (r->done_count < r->n && !r->stop) {
        int ran = 0;
        const int start = r->jitter ? (int)(rnd(&w->rng) % (uint64_t)r->n) : 0;
        for (int pass = 0; pass < 2 && !ran; pass++)
        for (int k = 0; k < r->n && !ran; k++) {
            cstage *c = &r->st[(start + k) % r->n];
            if (c->done || c->claim) continue;
            int final;
            if (!has_room(c) || !has_work(r, c, &final, pass ? 1 : c->batch)) continue;
            if (carp_amoswap(&c->claim, 1)) continue;
            if (!c->done) ran = try_step(r, c, buf, w);
            carp_fence();
            c->claim = 0;
        }
        // Threads may outnumber cores: an idle scan gives the CPU away.
        if (ran) idle = 0;
        else if (++idle >= 16) { sched_yield(); idle = 0; }
        if (r->jitter && ran && (rnd(&w->rng) & 15) == 0) sched_yield();
    }
    free(buf);
    return NULL;
}

static int env_int(const char *name, int dflt) {
    const char *v = getenv(name);
    return v && *v ? atoi(v) : dflt;
}

static void dump(carp_graph *g, crt *r, cworker *w, int threads) {
    printf("carp_run (CPU): no step finished for %d s (deadlock); %d of %d stages done\n",
           env_int("CARP_CPU_TIMEOUT", 5), r->done_count, r->n);
    for (int i = 0; i < r->n; i++) {
        cstage *c = &r->st[i];
        printf("  stage %d %-16s done=%d pending=%d in=[", c->s->idx,
               carp__host_kinds[c->s->kind].name, c->done, c->pending);
        for (int k = 0; k < c->n_in; k++) printf("%sq%d", k ? " " : "", c->s->in[k]->idx);
        printf("] out=[");
        for (int k = 0; k < c->n_out; k++) printf("%sq%d/%d", k ? " " : "", c->s->out[k]->idx, c->bound[k]);
        printf("]\n");
    }
    for (int q = 0; q < g->n_queues; q++) {
        carp_mpmc *m = r->q[q];
        printf("  q%d cap=%d ready=%d credits=%d open=%d tail=%d head=%d\n", q, m->cap, m->ready,
               m->credits, m->open, m->tail, m->head);
    }
    static const char *const where[] = { "", "in a step", "in carp_pop", "committing" };
    for (int t = 0; t < threads; t++)
        if (w[t].at >= 0)
            printf("  worker %d: stage %d (%s), %s\n", t, r->st[w[t].at / 8].s->idx,
                   carp__host_kinds[r->st[w[t].at / 8].s->kind].name, where[w[t].at & 7]);
    fflush(stdout);
}

carp_run_stats carp__run_cpu(carp_graph *g, carp_run_opts opts) {
    carp_run_stats st = { 0 };
    int order[CARP_MAX_STAGES];
    if (!carp__check(g) || !carp__order_stages(g, order)) {
        if (!g->error) carp__fail(g, "the graph has a cycle (R4: no progress guarantee)");
        st.error = (uint32_t)-1;
        return st;
    }
    int threads = env_int("CARP_CPU_WORKERS", opts.workers);
    if (threads < 1) threads = CARP_TILES;
    if (threads > MAX_THREADS) threads = MAX_THREADS;
    const int timeout = env_int("CARP_CPU_TIMEOUT", 5);

    crt *r = aligned_alloc(64, sizeof *r);
    memset(r, 0, sizeof *r);
    r->n = g->n_stages;
    r->bulk = opts.bulk;
    r->jitter = env_int("CARP_CPU_JITTER", 0);
    r->st = aligned_alloc(64, sizeof(cstage) * (size_t)(g->n_stages ? g->n_stages : 1));
    memset(r->st, 0, sizeof(cstage) * (size_t)(g->n_stages ? g->n_stages : 1));
    for (int q = 0; q < g->n_queues; q++) {
        carp_queue *cq = &g->queues[q];
        size_t bytes = (carp_mpmc_bytes(cq->cap) + 63u) & ~(size_t)63u;
        r->q[q] = aligned_alloc(64, bytes);
        carp_mpmc_init(r->q[q], cq->cap);
        r->q[q]->open = cq->producers;
    }
    for (int i = 0; i < g->n_stages; i++) {
        carp_stage *s = &g->stages[order[i]];
        cstage *c = &r->st[i];
        uint32_t words = (s->state_bytes + 3) / 4;
        free(s->host_state);
        s->host_state = calloc(words ? words : 1, 4);
        memcpy(s->host_state, s->init, s->state_bytes);
        c->s = s;
        c->step = (carp_status (*)(void *, carp_io *))carp__host_kinds[s->kind].fn;
        c->n_in = s->n_in; c->n_out = s->n_out;
        c->batch = s->batch > 1 ? s->batch : 1;
        int used = 0;
        for (int k = 0; k < s->n_in; k++) c->in[k] = r->q[s->in[k]->idx];
        for (int k = 0; k < s->n_out; k++) {
            c->out[k] = r->q[s->out[k]->idx];
            c->bound[k] = s->bound[k];
            c->cap[k] = s->out[k]->cap;
            used += s->bound[k];
        }
        if (used > r->buf_words) r->buf_words = used;
    }
    g->ran_on_host = 1;
    g->ran_cpu = 1;
    carp__ran_on_host = 1;
    carp_fence();

    cworker w[MAX_THREADS];
    const uint64_t seed = (uint64_t)env_int("CARP_CPU_SEED", 1);
    const uint64_t c0 = now_ns();
    for (int t = 0; t < threads; t++) {
        w[t] = (cworker){ .r = r, .id = t, .rng = (seed * 0x9e3779b97f4a7c15ull) ^ (uint64_t)(t + 1) * 0xbf58476d1ce4e5b9ull };
        if (!w[t].rng) w[t].rng = 1;
        pthread_create(&w[t].th, NULL, worker, &w[t]);
    }
    // Watchdog: wait for the run, or for steps to stop finishing.
    int last = -1;
    uint64_t since = now_ns();
    while (r->done_count < r->n) {
        struct timespec ts = { 0, 2000000 };       // 2 ms
        nanosleep(&ts, NULL);
        const int s = r->steps;
        if (s != last) { last = s; since = now_ns(); continue; }
        if (now_ns() - since > (uint64_t)timeout * 1000000000u) {
            r->stop = 1;
            st.error = (uint32_t)-2;
            break;
        }
    }
    // A stopped worker leaves at its next scan; one stuck inside a step or a
    // queue operation never does: report it and give up on the process.
    for (int t = 0; t < threads; t++) {
        if (!st.error) { pthread_join(w[t].th, NULL); continue; }
        struct timespec dl;
        clock_gettime(CLOCK_REALTIME, &dl);
        dl.tv_sec += 2;
        if (pthread_timedjoin_np(w[t].th, NULL, &dl)) {
            dump(g, r, w, threads);
            printf("carp_run (CPU): worker %d did not stop (stuck in a step or a queue operation)\n", t);
            carp__abort();
        }
    }
    st.cycles = (st.error || !r->end_ns ? now_ns() : r->end_ns) - c0;
    st.steps = (uint32_t)r->steps;
    if (st.error) dump(g, r, w, threads);
    for (int q = 0; q < g->n_queues; q++) {
        g->queues[q].cpu_hwm = (uint32_t)r->q[q]->hwm;
        free(r->q[q]);
    }
    free(r->st);
    free(r);
    return st;
}
