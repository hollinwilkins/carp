// Tile side of bp_mmio: echo BlackParrot's pings.
//
// Each tile sleeps on carp_mbox[0] (lr.w.aq wakes on a remote store) and
// copies each new value to carp_mbox[1], which BlackParrot polls.
// carp_mbox[2] holds a constant for load-latency runs.
#include "bench.h"
#include "prim.h"

volatile int carp_mbox[8];

int main() {
    bsg_set_tile_x_y();
    for (int i = 0; i < 8; i++) carp_mbox[i] = 0;
    carp_mbox[2] = 0x5eed0000 | (__bsg_y << 8) | __bsg_x;
    carp_fence();
    // The ARM starts BlackParrot only after NUM_MC_FINISH (1) finish packets
    // (ps.cpp). Send it without bsg_finish()'s halt, so the tiles keep running.
    if (__bsg_x == 0 && __bsg_y == 0) bsg_remote_ptr_io_store(IO_X_INDEX, 0xEAD0, 0);
    int last = 0;
    for (;;) {
        last = carp_wait_change(&carp_mbox[0], last);
        carp_mbox[1] = last;
    }
}
