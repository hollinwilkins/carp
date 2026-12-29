// Tile side of bp_mmio: echo BlackParrot's pings.
//
// Each tile sleeps on koibl_mbox[0] (lr.w.aq wakes on a remote store) and
// copies each new value to koibl_mbox[1], which BlackParrot polls.
// koibl_mbox[2] holds a constant for load-latency runs.
// DRAM window check: tile 0 writes word i = i * 0x01010101 + 7 at
// KOIBL_HEAP_BASE (256 words) before releasing BlackParrot. A ping with bit
// 30 set makes the tile first count words at KOIBL_HEAP_BASE + 1024 that are
// not ~i (BlackParrot wrote them) into koibl_mbox[3].
#include "bench.h"
#include "koibl.h"

volatile int koibl_mbox[8];

int main() {
    bsg_set_tile_x_y();
    for (int i = 0; i < 8; i++) koibl_mbox[i] = 0;
    koibl_mbox[2] = 0x5eed0000 | (__bsg_y << 8) | __bsg_x;
    if (__bsg_x == 0 && __bsg_y == 0) {
        volatile int *h = (volatile int *)KOIBL_HEAP_BASE;
        for (int i = 0; i < 256; i++) h[i] = i * 0x01010101 + 7;
    }
    koibl_fence();
    // The ARM starts BlackParrot only after NUM_MC_FINISH (1) finish packets
    // (ps.cpp). Send it without bsg_finish()'s halt, so the tiles keep running.
    if (__bsg_x == 0 && __bsg_y == 0) bsg_remote_ptr_io_store(IO_X_INDEX, 0xEAD0, 0);
    int last = 0;
    for (;;) {
        last = koibl_wait_change(&koibl_mbox[0], last);
        if (last & 0x40000000) {
            volatile int *h = (volatile int *)(KOIBL_HEAP_BASE + 1024);
            int bad = 0;
            for (int i = 0; i < 256; i++) bad += h[i] != ~i;
            koibl_mbox[3] = bad;
        }
        koibl_mbox[1] = last;
    }
}
