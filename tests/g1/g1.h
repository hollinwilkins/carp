// G1 (docs/planning/milestone1.md, section 4.5):
//   source -> expand (x2) -> bin (x2) -> accumulate[4]
#ifndef G1_H
#define G1_H
#include "koibl.h"

#define G1_SINKS 4
#define G1_BUCKETS 16
#define G1_MMAX 8          // an id expands into 0..7 sub-items

static inline int g1_m(int id) { return (int)(((unsigned)id * 2654435761u) >> 16) % G1_MMAX; }
static inline int g1_key(int v) { return (int)(((unsigned)v * 0x9E3779B1u) >> 28) & (G1_SINKS - 1); }
static inline int g1_bucket(int v) { return (int)(((unsigned)v * 0x85EBCA6Bu) >> 28) & (G1_BUCKETS - 1); }

typedef struct { int next, end; } g1_src;
typedef struct { int pend[16]; int npend, pidx, id, j, m, has; } g1_exp;
typedef struct { int count; int sums[G1_BUCKETS]; } g1_acc;

koibl_status g1_step_src(void *s, koibl_io *io);
koibl_status g1_step_exp(void *s, koibl_io *io);
koibl_status g1_step_bin(void *s, koibl_io *io);
koibl_status g1_step_acc(void *s, koibl_io *io);

#define G1_BIN_POP 8       // bin pops at most this many: fits any key split
#endif
