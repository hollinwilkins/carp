// The host as a stage (docs/planning/milestone7.md): queues the host feeds
// and reads while the graph runs.
//
//   host --jobs--> work[2] --results--> host
//                          --echo-----> host     (each work closes it early)
//   host --control--> gen --ticks-----> host
//
// The host sends NJOBS jobs of JOB words in batches of 1-4, a few at a
// time, between pops of random sizes and the odd stall (backpressure: the
// graph fills the rings and waits for the host). work answers each job with
// [id, sum] on results, and echoes its first ECHO jobs on echo, as records of
// 3-7 words, then closes echo with carp_close. gen takes tokens from control
// and emits that many ticks, numbered; the host closes control after a
// random number of tokens. The host closes jobs once it has sent them all,
// pops part of what is left, and lets carp_wait collect the rest.
//
// Checks: every job answered once with the right sum; every echo record
// valid and unique, at most 2 * ECHO of them; the ticks 0..T-1 in order,
// T the tokens' sum; and the run without error.
#include "carp.h"

#define JOB 4               // words per job: [id, a, b, c]
#ifndef JOBS_MIN
#define JOBS_MIN 2000       // jobs per run: JOBS_MIN..JOBS_MAX
#endif
#ifndef JOBS_MAX
#define JOBS_MAX 3000
#endif
#ifndef TOKENS_MIN
#define TOKENS_MIN 50       // control tokens per run: TOKENS_MIN..TOKENS_MIN+99
#endif
#define ECHO 40             // echoed records per work instance before carp_close
#ifndef STALL
#define STALL 200000        // cycles (ns on x86) of a stall
#endif
#ifndef W_STEP
#define W_STEP 1            // workers 1, 1 + W_STEP, ... up to 4 (the simulator: 3, so 1 and 4)
#endif
#ifndef HOSTQ_SPREAD
#define HOSTQ_SPREAD 0      // 1: work in cell 1, gen in cell 2 (cuda-lite, several cells)
#endif

typedef struct { uint32_t echo_left, done; } work_t;
typedef struct { uint32_t next, tokens; } gen_t;

static inline int job_sum(const int *r) { return r[1] + 3 * r[2] + 7 * r[3]; }
static inline int echo_len(int id) { return id % 5 + 1; }
static inline int echo_word(int id, int k) { return id * 31 + k; }

__stage__ void hq_work(work_t *s, carp_io *io) {
    int r[JOB];
    while (carp_pop(io, 0, r, JOB) == JOB) {       // whole jobs: every commit and pop is JOB words
        carp_emit_n(io, 0, (const int[]){ r[0], job_sum(r) }, 2);
        if (s->echo_left) {
            int e[2 + 5], len = echo_len(r[0]);
            e[0] = r[0];
            e[1] = len;
            for (int k = 0; k < len; k++) e[2 + k] = echo_word(r[0], k);
            carp_emit_n(io, 1, e, len + 2);
            if (--s->echo_left == 0) carp_close(io, 1);
        }
        s->done++;
    }
}

__stage__ void hq_gen(gen_t *s, carp_io *io) {
    int t;
    while (carp_pop(io, 0, &t, 1)) {
        s->tokens++;
        for (int k = 0; k < t; k++) carp_emit(io, 0, (int)s->next++);
    }
}

/* ------------------------------------------------------------ host */

static uint64_t rng = 0x9e3779b97f4a7c15ull;
static uint32_t rnd(uint32_t n) {                   // xorshift64*, 0..n-1
    rng ^= rng >> 12; rng ^= rng << 25; rng ^= rng >> 27;
    return (uint32_t)((rng * 0x2545f4914f6cdd1dull) >> 33) % n;
}

static uint8_t answered[JOBS_MAX], echoed[JOBS_MAX];

typedef struct {               // a host input's stream, parsed as it comes
    int buf[64];
    int have;
} parse_t;

static uint32_t errors, n_results, n_echo, n_ticks;

static void take_results(const int *v, int n, parse_t *p, const int *a, const int *b, const int *c) {
    for (int k = 0; k < n; k++) {
        p->buf[p->have++] = v[k];
        if (p->have < 2) continue;
        int id = p->buf[0], sum = p->buf[1];
        p->have = 0;
        if (id < 0 || id >= JOBS_MAX || answered[id]) { errors++; continue; }
        answered[id] = 1;
        if (sum != job_sum((const int[]){ id, a[id], b[id], c[id] })) errors++;
        n_results++;
    }
}

static void take_echo(const int *v, int n, parse_t *p) {
    for (int k = 0; k < n; k++) {
        p->buf[p->have++] = v[k];
        if (p->have < 2) continue;
        int id = p->buf[0], len = p->buf[1];
        if (id < 0 || id >= JOBS_MAX || len != echo_len(id)) { errors++; p->have = 0; continue; }
        if (p->have < 2 + len) continue;
        if (echoed[id]) errors++;
        echoed[id] = 1;
        for (int j = 0; j < len; j++)
            if (p->buf[2 + j] != echo_word(id, j)) errors++;
        p->have = 0;
        n_echo++;
    }
}

static void take_ticks(const int *v, int n) {
    for (int k = 0; k < n; k++)
        if (v[k] != (int)n_ticks++) errors++;
}

static int a_[JOBS_MAX], b_[JOBS_MAX], c_[JOBS_MAX];

// One host input: pops up to max items and checks them.
static int take(carp_io *io, int i, int max, int wait, parse_t *pr, parse_t *pe) {
    int v[64];
    if (max > 64) max = 64;
    int n = wait ? carp_pop(io, i, v, max) : carp_try_pop(io, i, v, max);
    if (i == 0) take_results(v, n, pr, a_, b_, c_);
    else if (i == 1) take_echo(v, n, pe);
    else take_ticks(v, n);
    return n;
}

static int run_once(int workers) {
    errors = n_results = n_echo = n_ticks = 0;
    for (int k = 0; k < JOBS_MAX; k++) answered[k] = echoed[k] = 0;
    const int njobs = JOBS_MIN + (int)rnd(JOBS_MAX - JOBS_MIN + 1);
    const int ntokens = TOKENS_MIN + (int)rnd(TOKENS_MIN < 50 ? TOKENS_MIN : 100);
    for (int k = 0; k < njobs; k++) { a_[k] = (int)rnd(1000); b_[k] = (int)rnd(1000); c_[k] = (int)rnd(1000); }

    carp_graph *g = carp_graph_new();
    carp_queue *jobs = carp_queue_new(g, 64), *control = carp_queue_new(g, 16);
    carp_queue *results = carp_queue_new(g, 32), *echo = carp_queue_new(g, 64), *ticks = carp_queue_new(g, 32);
    carp_stage *host = carp_host_stage(g);
    carp_output(host, jobs, 4 * JOB);               // host output 0
    carp_output(host, control, 4);                  // host output 1
    carp_input(host, results);                      // host input 0
    carp_input(host, echo);                         // host input 1
    carp_input(host, ticks);                        // host input 2
    carp_stage *work[2];
    for (int w = 0; w < 2; w++) {
        work[w] = carp_stage_new(g, hq_work, &(work_t){ ECHO, 0 }, sizeof(work_t));
        carp_input(work[w], jobs);
        carp_output(work[w], results, 8);
        carp_output(work[w], echo, 8);
    }
    carp_stage *gen = carp_stage_new(g, hq_gen, &(gen_t){ 0, 0 }, sizeof(gen_t));
    carp_input(gen, control);
    carp_output(gen, ticks, 8);
    if (HOSTQ_SPREAD && carp_cells() > 1) {         // host rings in other cells' DRAM
        carp_place(work[0], 1); carp_place(work[1], 1);   // jobs' consumers share a cell
        carp_place(gen, carp_cells() > 2 ? 2 : 1);
    }

    carp_io *io = carp_start(g, (carp_run_opts){ .workers = workers });
    parse_t pr = { .have = 0 }, pe = { .have = 0 };
    int sent = 0, tokens = 0, tick_sum = 0, stalls = 0;
    while (sent < njobs || tokens < ntokens) {
        uint32_t a = rnd(16);
        if (a < 8 && sent < njobs) {                // a batch of 1-4 jobs, one commit
            int buf[4 * JOB], b = 1 + (int)rnd(4);
            if (b > njobs - sent) b = njobs - sent;
            for (int k = 0; k < b; k++, sent++) {
                buf[JOB * k] = sent; buf[JOB * k + 1] = a_[sent];
                buf[JOB * k + 2] = b_[sent]; buf[JOB * k + 3] = c_[sent];
            }
            carp_emit_n(io, 0, buf, JOB * b);
            if (sent == njobs) carp_close(io, 0);
        } else if (a < 10 && tokens < ntokens) {
            const int t = 1 + (int)rnd(9);
            carp_emit(io, 1, t);
            tick_sum += t;
            if (++tokens == ntokens) carp_close(io, 1);
        } else if (a < 14) {
            take(io, (int)rnd(3), 1 + (int)rnd(40), 0, &pr, &pe);
        } else if (a == 14) {
            carp_poll(io);
        } else if (rnd(8) == 0) {                   // a stall: the graph waits on the host
            const uint64_t t0 = carp_cycles();
            while (carp_cycles() - t0 < STALL) { }
            stalls++;
        }
    }
    // Both outputs are closed. Pop some of what is left, then let carp_wait
    // collect the rest, and pop it after.
    for (int k = 0; k < 50; k++) take(io, (int)rnd(3), 1 + (int)rnd(40), 1, &pr, &pe);
    carp_run_stats rs = carp_wait(io);
    for (int i = 0; i < 3; i++)
        while (take(io, i, 64, 1, &pr, &pe)) { }
    if (rs.error) errors += 1000;
    if (n_results != (uint32_t)njobs) errors++;
    if (n_echo > 2 * ECHO || (njobs >= 2 * ECHO && n_echo < ECHO)) errors++;
    if (n_ticks != (uint32_t)tick_sum) errors++;
    if (pr.have || pe.have) errors++;               // a record left half-read
    gen_t gs;
    carp_state_read(gen, &gs, sizeof gs);
    if (gs.tokens != (uint32_t)ntokens) errors++;
    carp_print("hostq w="); carp_print_u((uint64_t)workers);
    carp_print(" jobs="); carp_print_u((uint64_t)njobs);
    carp_print(" echo="); carp_print_u(n_echo);
    carp_print(" ticks="); carp_print_u(n_ticks);
    carp_print(" stalls="); carp_print_u((uint64_t)stalls);
    carp_print(" cycles="); carp_print_u(rs.cycles); carp_print(" steps="); carp_print_u(rs.steps);
    carp_print(" errors="); carp_print_u(errors); carp_print("\n");
    return errors != 0;
}

int main(void) {
    int bad = 0;
    for (int workers = 1; workers <= 4; workers += W_STEP) bad += run_once(workers);
    carp_print(bad ? "hostq: FAIL\n" : "hostq: PASS\n");
    carp_exit(bad);
}
