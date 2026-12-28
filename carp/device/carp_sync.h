// Simple synchronization for carp benchmarks and tests: a counting barrier
// on a DRAM word (amoadd, then poll). Not used by the scheduler itself.
#ifndef CARP_SYNC_H
#define CARP_SYNC_H

#include "prim.h"

// All n participants call it with the same counter; *round is each
// participant's own count of barriers passed (start at 0).
static inline void carp_barrier(volatile int *counter, int n, int *round) {
    *round += 1;
    carp_amoadd(counter, 1);
    while (*counter < n * *round) { }
}

#endif
