// R18-Q1 (milestone11.md P5): is an in-place emit worth having? One stage,
// one worker, pushes K records of L items into a koibl_mpmc of its own (in
// koibl_alloc'd DRAM) and pops each back, two ways:
//   copy      the emits go to a DMEM buffer and the commit copies them into
//             the slots: what koibl_emit and the worker's commit do (mpmc)
//   in place  the emits go straight into the slots, and the commit writes
//             only the sequence words and ready: what spmc would do
// Both reserve, claim the tail, wait for free slots, fence twice and pop the
// same way, so the difference is the buffer and the copy. Prints cycles per
// item for each L. The in-place emits are strided ({seq, value} slots), so
// koibl_emit's linear buffer can't be the slots: only a typed emit could
// (milestone11.md 4.10, M11-Q1).
#include "koibl.h"

#ifndef EB_K
#define EB_K 2000                   // records a run
#endif
#define CAP 128

typedef struct { koibl_dptr q; uint32_t L, mode, sum; } eb_t;

#ifdef KOIBL__TILE                 // koibl_mpmc is the tiles' (the CPU backend gets a stub)
__device__ static int buf[CAP];     // the emits' DMEM buffer (the worker's pool), one per tile

static void __attribute__((noinline)) commit_copy(koibl_mpmc *q, int n) {
    koibl_mpmc_commit(q, buf, n, n, CAP);
}
// In place: claims n slots before the emits; returns the first ticket.
static int __attribute__((noinline)) place_begin(koibl_mpmc *q, int n) {
    const int t = koibl_amoadd(&q->tail, n);
    koibl_mpmc_wait_free(q, t, n, CAP - 1);
    return t;
}
static void __attribute__((noinline)) place_commit(koibl_mpmc *q, int t, int n) {
    koibl_fence();                  // the values before the sequence words
    for (int j = 0; j < n; j++) q->slot[2 * ((t + j) & (CAP - 1))] = t + j + 1;
    koibl_fence();
    koibl_amoadd(&q->ready, n);
}

#endif

__stage__ void eb_run(eb_t *s, koibl_io *io) {
    (void)io;
#ifndef KOIBL__TILE
    s->sum = ~0u;
#else
    koibl_mpmc *q = (koibl_mpmc *)koibl_ptr(s->q);
    koibl_queue_init(q, CAP, 1);
    const int L = (int)s->L;
    int out[CAP];
    uint32_t sum = 0;
    for (int k = 0; k < EB_K; k++) {
        const int base = k * L;
        if (!koibl_mpmc_reserve(q, L)) { s->sum = ~0u; return; }
        if (s->mode == 0) {
            for (int j = 0; j < L; j++) buf[j] = base + j;              // koibl_emit
            commit_copy(q, L);
        } else {
            const int t = place_begin(q, L);
            for (int j = 0; j < L; j++) q->slot[2 * ((t + j) & (CAP - 1)) + 1] = base + j;   // strided: {seq, value} slots
            place_commit(q, t, L);
        }
        int got = 0;
        while (got < L) got += koibl_mpmc_try_pop(q, out + got, L - got);
        for (int j = 0; j < L; j++) sum += (uint32_t)out[j];
    }
    s->sum = sum;
#endif
}

int main(void) {
    static const uint32_t Ls[] = { 1, 4, 16, 64 };
    koibl_dptr q = koibl_alloc(koibl_mpmc_bytes_rv32(CAP));
    int bad = 0;
    for (unsigned i = 0; i < sizeof Ls / sizeof Ls[0]; i++) {
        uint64_t c[2];
        for (uint32_t mode = 0; mode < 2; mode++) {
            koibl_graph *g = koibl_graph_new();
            koibl_stage *st = koibl_stage_new(g, eb_run, &(eb_t){ q, Ls[i], mode, 0 }, sizeof(eb_t));
            koibl_run_stats rs = koibl_run(g, (koibl_run_opts){ .workers = 1 });
            eb_t r;
            koibl_state_read(st, &r, sizeof r);
            const uint64_t n = (uint64_t)EB_K * Ls[i];
            if (rs.error || r.sum != (uint32_t)(n * (n - 1) / 2)) bad++;
            c[mode] = rs.cycles;
        }
        const uint64_t n = (uint64_t)EB_K * Ls[i];
        koibl_print("L="); koibl_print_u(Ls[i]);
        koibl_print(" copy="); koibl_print_u(c[0] * 100 / n);
        koibl_print(" inplace="); koibl_print_u(c[1] * 100 / n);
        koibl_print(" (cycles an item x100)\n");
    }
    koibl_print(bad ? "emitbench: FAIL\n" : "emitbench: PASS\n");
    koibl_exit(bad != 0);
}
