// Tile-to-tile wake-up latency: busy polling vs lr.w / lr.w.aq sleeping.
//
// Tile (0,0) ping-pongs N_ITERS round trips with a partner tile:
//   pinger: store i into the partner's `flag` (a remote store into its DMEM),
//           then wait until its own `flag` == i
//   partner: wait until its own `flag` == i, then store i into the pinger's
//           `flag`
// Waiting is either a plain load loop (POLL) or the documented lr.w /
// lr.w.aq sequence (software/spmd/bsg_lr_acq/main.c): lr.w sets a
// reservation, lr.w.aq stalls the core until a remote store to that word
// clears it.
//
// The vanilla core has no cycle CSR, so each phase is bracketed by host-I/O
// stores to EPA 0x1300+4p (start) and 0x1380+4p (end). The host timestamps
// those packets: cycles per round trip = elapsed * f_aclk / N_ITERS.
//
// Phases: 0 = 1 hop, POLL; 1 = 1 hop, LR.AQ; 2 = 2 hops, POLL;
//         3 = 2 hops, LR.AQ.   Partner for 1 hop: (1,0); 2 hops: (1,1).
// Needs bsg_tiles_X = bsg_tiles_Y = 2.

#include "bsg_manycore.h"
#include "bsg_set_tile_x_y.h"

#ifndef N_ITERS
#define N_ITERS 100000
#endif

#define MODE_POLL 0
#define MODE_LRAQ 1

#define EPA_START 0x1300
#define EPA_END   0x1380

volatile int flag = -1;       // in this tile's DMEM (default .data)
volatile int go = -1;         // phase start signal from the pinger

static inline int wait_eq(volatile int *p, int v, int mode) {
    if (mode == MODE_POLL) {
        while (*p != v) { }
        return v;
    }
    int t;
    while (1) {
        t = bsg_lr((int *)p);
        if (t == v) return t;
        t = bsg_lr_aq((int *)p);
        if (t == v) return t;
    }
}

static void pinger(int px, int py, int mode, int phase) {
    // tell the partner which phase runs, and wait for it to be ready
    flag = -1;
    bsg_remote_store(px, py, &go, phase);
    wait_eq(&flag, -2, MODE_POLL);           // partner acks with -2
    bsg_remote_ptr_io_store(IO_X_INDEX, EPA_START + 4 * phase, N_ITERS);
    for (int i = 0; i < N_ITERS; i++) {
        bsg_remote_store(px, py, &flag, i);
        wait_eq(&flag, i, mode);
    }
    bsg_remote_ptr_io_store(IO_X_INDEX, EPA_END + 4 * phase, N_ITERS);
}

static void partner(int mode, int phase) {
    flag = -1;
    bsg_remote_store(0, 0, &flag, -2);       // ack: ready
    for (int i = 0; i < N_ITERS; i++) {
        wait_eq(&flag, i, mode);
        bsg_remote_store(0, 0, &flag, i);
    }
}

int main() {
    bsg_set_tile_x_y();
    static const int px[4] = {1, 1, 1, 1};
    static const int py[4] = {0, 0, 1, 1};
    static const int md[4] = {MODE_POLL, MODE_LRAQ, MODE_POLL, MODE_LRAQ};

    if (__bsg_x == 0 && __bsg_y == 0) {
        for (int p = 0; p < 4; p++) {
            pinger(px[p], py[p], md[p], p);
        }
        bsg_finish();
    } else {
        // wait for every phase addressed to this tile, then idle
        for (int p = 0; p < 4; p++) {
            if (px[p] != __bsg_x || py[p] != __bsg_y) continue;
            wait_eq(&go, p, MODE_POLL);
            partner(md[p], p);
        }
    }
    bsg_wait_while(1);
}
