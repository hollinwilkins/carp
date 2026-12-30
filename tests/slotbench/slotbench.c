// Why did splitting koibl_mpmc's slots into a sequence array and a value
// array (milestone11.md 4.10) slow every queue? One stage on one tile pushes
// K records of L items through a queue and pops each back, as emitbench
// does, with koibl_mpmc's protocol (reserve, claim the tail, wait for free
// slots, values, fence, sequence words, fence, ready; pop, free, credits).
// Here the slot addressing is a run-time layout, so every layout runs the
// same instructions from the same binary (same I-cache placement):
//   sequence word of slot i  = slot + ((i & (CAP - 1)) << sh)
//   its value                = that address + vo words
// sh 1, vo 1 is koibl_mpmc's {seq, value}; sh 0, vo CAP is the split layout
// tried in P5; other vo move the value array to another DRAM bank (bank =
// address >> 5 & 3, bringup.md B2) or further away. Modes: copy (a DMEM
// buffer, copied at commit: koibl_emit) and in place (what spmc does).
// Prints cycles an item x100 for each layout, mode and L, twice.
#include "koibl.h"

#ifndef SB_K
#define SB_K 1000                   // records a run
#endif
#define CAP 128
#define ROOM 2048                   // slot words allocated: room for every layout

typedef struct { koibl_dptr q; uint32_t L, mode, sh, vo, sum; } sb_t;

#ifdef KOIBL__TILE
__device__ static int buf[CAP];     // the emits' DMEM buffer, one per tile

typedef struct { volatile int *slot; int sh, vo; } lay_t;
#define SEQ(y, i) ((y)->slot + (((i) & (CAP - 1)) << (y)->sh))

static inline void wait_free(const lay_t *y, int t, int n) {
    int j = 0;
    for (; j + 4 <= n; j += 4) {
        volatile int *s0 = SEQ(y, t + j), *s1 = SEQ(y, t + j + 1), *s2 = SEQ(y, t + j + 2), *s3 = SEQ(y, t + j + 3);
        int q0 = *s0, q1 = *s1, q2 = *s2, q3 = *s3;
        if ((q0 ^ (t + j)) | (q1 ^ (t + j + 1)) | (q2 ^ (t + j + 2)) | (q3 ^ (t + j + 3)))
            while (*s0 != t + j || *s1 != t + j + 1 || *s2 != t + j + 2 || *s3 != t + j + 3) { }
    }
    for (; j < n; j++) { volatile int *s = SEQ(y, t + j); while (*s != t + j) { } }
}
static void __attribute__((noinline)) seal(koibl_mpmc *q, const lay_t *y, int t, int n) {
    koibl_fence();                  // the values before the sequence words
    for (int j = 0; j < n; j++) *SEQ(y, t + j) = t + j + 1;
    koibl_fence();
    koibl_amoadd(&q->ready, n);
}
static void __attribute__((noinline)) commit_copy(koibl_mpmc *q, const lay_t *y, int n) {
    const int t = koibl_amoadd(&q->tail, n), vo = y->vo;
    wait_free(y, t, n);
    for (int j = 0; j < n; j++) SEQ(y, t + j)[vo] = buf[j];
    seal(q, y, t, n);
}
static int __attribute__((noinline)) place_begin(koibl_mpmc *q, const lay_t *y, int n) {
    const int t = koibl_amoadd(&q->tail, n);
    wait_free(y, t, n);
    return t;
}
static int __attribute__((noinline)) pop(koibl_mpmc *q, const lay_t *y, int *out, int k) {
    int r = koibl_amoadd(&q->ready, -k);
    int got = r < k ? (r > 0 ? r : 0) : k;
    if (got < k) koibl_amoadd(&q->ready, k - got);
    if (got == 0) return 0;
    const int t = koibl_amoadd(&q->head, got), vo = y->vo;
    int j = 0;
    for (; j + 4 <= got; j += 4) {
        volatile int *s0 = SEQ(y, t + j), *s1 = SEQ(y, t + j + 1), *s2 = SEQ(y, t + j + 2), *s3 = SEQ(y, t + j + 3);
        int q0 = *s0, q1 = *s1, q2 = *s2, q3 = *s3;
        int v0 = s0[vo], v1 = s1[vo], v2 = s2[vo], v3 = s3[vo];
        if (q0 != t + j + 1 || q1 != t + j + 2 || q2 != t + j + 3 || q3 != t + j + 4) {
            while (*s0 != t + j + 1 || *s1 != t + j + 2 || *s2 != t + j + 3 || *s3 != t + j + 4) { }
            v0 = s0[vo]; v1 = s1[vo]; v2 = s2[vo]; v3 = s3[vo];
        }
        out[j] = v0; out[j + 1] = v1; out[j + 2] = v2; out[j + 3] = v3;
    }
    for (; j < got; j++) {
        volatile int *s = SEQ(y, t + j);
        while (*s != t + j + 1) { }
        out[j] = s[vo];
    }
    __asm__ __volatile__("" ::: "memory");
    for (j = 0; j < got; j++) *SEQ(y, t + j) = t + j + CAP;   // free for the next round
    koibl_amoadd(&q->credits, got);
    return got;
}
#endif

__stage__ void sb_run(sb_t *s, koibl_io *io) {
    (void)io;
#ifndef KOIBL__TILE
    s->sum = ~0u;
#else
    koibl_mpmc *q = (koibl_mpmc *)koibl_ptr(s->q);
    koibl_queue_init(q, CAP, 1);    // the counters (and koibl_mpmc's own slots, unused)
    const lay_t y = { q->slot, (int)s->sh, (int)s->vo };
    for (int i = 0; i < CAP; i++) { *SEQ(&y, i) = i; SEQ(&y, i)[y.vo] = 0; }   // free for ticket i
    koibl_fence();
    const int L = (int)s->L;
    int out[CAP];
    uint32_t sum = 0;
    for (int k = 0; k < SB_K; k++) {
        const int base = k * L;
        if (!koibl_mpmc_reserve(q, L)) { s->sum = ~0u; return; }
        if (s->mode == 0) {
            for (int j = 0; j < L; j++) buf[j] = base + j;              // koibl_emit
            commit_copy(q, &y, L);
        } else {
            const int t = place_begin(q, &y, L), vo = y.vo;
            for (int j = 0; j < L; j++) SEQ(&y, t + j)[vo] = base + j;  // koibl_spmc_emit
            seal(q, &y, t, L);
        }
        int got = 0;
        while (got < L) got += pop(q, &y, out + got, L - got);
        for (int j = 0; j < L; j++) sum += (uint32_t)out[j];
    }
    s->sum = sum;
#endif
}

int main(void) {
    static const uint32_t Ls[] = { 1, 16, 64 };
    static const struct { uint32_t sh, vo; const char *name; } lays[] = {
        { 1, 1, "interleaved" },            // koibl_mpmc: {seq, value}
        { 0, CAP, "split" },                // P5's: values CAP words on, the same bank
        { 0, CAP + 8, "split+1bank" },      // values one bank over
        { 0, CAP + 16, "split+2bank" },
        { 0, 1024, "split-far" },           // 4 KB away, the same bank
    };
    koibl_dptr q = koibl_alloc(koibl_mpmc_bytes_rv32(ROOM / 2));
    int bad = 0;
    for (int rep = 0; rep < 2; rep++)
        for (unsigned li = 0; li < sizeof Ls / sizeof Ls[0]; li++)
            for (unsigned a = 0; a < sizeof lays / sizeof lays[0]; a++)
                for (uint32_t mode = 0; mode < 2; mode++) {
                    koibl_graph *g = koibl_graph_new();
                    koibl_stage *st = koibl_stage_new(g, sb_run,
                        &(sb_t){ q, Ls[li], mode, lays[a].sh, lays[a].vo, 0 }, sizeof(sb_t));
                    koibl_run_stats rs = koibl_run(g, (koibl_run_opts){ .workers = 1 });
                    sb_t r;
                    koibl_state_read(st, &r, sizeof r);
                    const uint64_t n = (uint64_t)SB_K * Ls[li];
                    if (rs.error || r.sum != (uint32_t)(n * (n - 1) / 2)) bad++;
                    koibl_print("rep="); koibl_print_u((uint32_t)rep);
                    koibl_print(" L="); koibl_print_u(Ls[li]);
                    koibl_print(mode ? " inplace " : " copy    ");
                    koibl_print(lays[a].name);
                    koibl_print(" per_item_x100="); koibl_print_u((uint32_t)(rs.cycles * 100 / n));
                    koibl_print("\n");
                }
    koibl_print(bad ? "slotbench: FAIL\n" : "slotbench: PASS\n");
    koibl_exit(bad != 0);
}
