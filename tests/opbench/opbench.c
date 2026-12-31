// What does one memory operation cost a tile? One stage on one tile runs
// N of one operation on a DRAM word (or a pair of them), in a loop; the run's
// cycles over N, less the empty loop's, are the operation's cost (cycles x100).
// Made for milestone14.md P4: a ready-mask step adds a few atomics and a fence
// to the scan's, and costs more than they were thought to.
#include "koibl.h"

#ifndef OB_N
#define OB_N 2000
#endif

typedef struct { koibl_dptr w; uint32_t mode, sum; } ob_t;

enum { M_EMPTY, M_LOAD, M_LOAD_DEP, M_STORE, M_AMOADD, M_AMOADD_DEP, M_AMOOR, M_AMOSWAP,
       M_FENCE, M_STORE_FENCE, M_AMO_FENCE, M_AMO_LOAD, M_NMODES };
static const char *const names[] = { "empty", "load", "load-dep", "store", "amoadd", "amoadd-dep",
    "amoor", "amoswap", "fence", "store+fence", "amoadd+fence", "amoadd+load" };

__stage__ void ob_run(ob_t *s, koibl_io *io) {
    (void)io;
#ifndef KOIBL__TILE
    s->sum = 0;
#else
    volatile int *w = (volatile int *)koibl_ptr(s->w), *w2 = w + 16;   // another line
    uint32_t sum = 0;
    const uint32_t m = s->mode;
    for (int i = 0; i < OB_N; i++) {
        switch (m) {
        case M_LOAD:        sum += (uint32_t)*w; break;
        case M_LOAD_DEP:    sum += (uint32_t)w[sum & 1u ? 0 : 0]; if (sum == 12345u) sum++; break;
        case M_STORE:       *w = i; break;
        case M_AMOADD:      koibl_amoadd(w, 1); break;
        case M_AMOADD_DEP:  sum += (uint32_t)koibl_amoadd(w, 1); break;
        case M_AMOOR:       koibl_amoor(w, 1); break;
        case M_AMOSWAP:     sum += (uint32_t)koibl_amoswap(w, i); break;
        case M_FENCE:       koibl_fence(); break;
        case M_STORE_FENCE: *w = i; koibl_fence(); break;
        case M_AMO_FENCE:   koibl_amoadd(w, 1); koibl_fence(); break;
        case M_AMO_LOAD:    koibl_amoadd(w, 1); sum += (uint32_t)*w2; break;
        default: break;
        }
        __asm__ __volatile__("" ::: "memory");
    }
    s->sum = sum;
#endif
}

int main(void) {
    koibl_dptr w = koibl_alloc(256);
    uint64_t base = 0;
    for (int rep = 0; rep < 2; rep++)
        for (uint32_t m = 0; m < M_NMODES; m++) {
            koibl_graph *g = koibl_graph_new();
            koibl_stage_new(g, ob_run, &(ob_t){ w, m, 0 }, sizeof(ob_t));
            koibl_run_stats rs = koibl_run(g, (koibl_run_opts){ .workers = 1 });
            if (m == M_EMPTY) base = rs.cycles;
            koibl_print("rep="); koibl_print_u((uint32_t)rep);
            koibl_print(" "); koibl_print(names[m]);
            koibl_print(" run="); koibl_print_u((uint32_t)rs.cycles);
            koibl_print(" per_op_x100=");
            koibl_print_u((uint32_t)(rs.cycles > base ? (rs.cycles - base) * 100 / OB_N : 0));
            koibl_print("\n");
        }
    koibl_print("opbench: PASS\n");
    koibl_exit(0);
}
