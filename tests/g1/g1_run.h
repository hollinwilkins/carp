// One G1 phase on all four tiles, shared by tests/g1 (ARM as host) and
// tests/g1_bp (BlackParrot as host).
#ifndef G1_RUN_H
#define G1_RUN_H
#include "g1.h"

#define G1_NQ 6     // 0 src->exp, 1 exp->bin, 2..5 bin->acc[k]
#define G1_NST 9    // acc0..3, bin0..1, exp0..1, src (downstream first)

typedef struct {
    int errors;           // against the sequential reference (0 = good)
    int hwm[G1_NQ];       // queue high-water marks (slots)
} g1_result;

// Tile 0 computes the reference; returns the number of sub-items.
int g1_reference(int id, int n_ids);
// All four tiles call it. Tiles id < workers run the scheduler; bulk picks
// bulk mode and worst-case queues. Fills *r on tile 0 only. `mark` brackets
// the timed part with bench markers (phase index `mark`, -1 = none).
void g1_phase(int id, int n_ids, int workers, int bulk, int *round, int total, int mark, g1_result *r);
#endif
