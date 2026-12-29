// G1 with BlackParrot as host (docs/planning/milestone1.md, P6), tile side.
//
// The tiles compute G1's reference, release the ARM (which then starts
// BlackParrot), and sleep on koibl_mbox[0]. BlackParrot writes a command
// (seq << 8 | phase) into every tile's koibl_mbox[0]; phases are those of
// tests/g1 (0-3 streaming, 4-7 bulk, w = phase % 4 + 1), 0xff stops.
// Tile 0 writes the results into its own koibl_mbox and then the sequence
// number into koibl_mbox[1]; BlackParrot polls that word.
// The phases are also bracketed with the ARM's timing markers.
#include "bench.h"
#include "g1_run.h"

#ifndef N_IDS
#define N_IDS 4096
#endif

// [0] command, [1] done seq, [2] errors, [3..8] high-water marks, [9] total
volatile int koibl_mbox[16];

int main() {
    bsg_set_tile_x_y();
    int id = __bsg_y * 2 + __bsg_x, round = 0;
    for (int i = 0; i < 16; i++) koibl_mbox[i] = 0;
    int total = g1_reference(id, N_IDS);
    if (id == 0) koibl_mbox[9] = total;
    koibl_fence();
    // the ARM starts BlackParrot after one finish packet (ps.cpp, NUM_MC_FINISH)
    if (id == 0) bsg_remote_ptr_io_store(IO_X_INDEX, 0xEAD0, 0);
    int cmd = 0;
    for (;;) {
        cmd = koibl_wait_change(&koibl_mbox[0], cmd);
        int ph = cmd & 0xff;
        if (ph == 0xff) break;
        g1_result r;
        g1_phase(id, N_IDS, ph % 4 + 1, ph >= 4, &round, total, ph, &r);
        if (id == 0) {
            koibl_mbox[2] = r.errors;
            for (int q = 0; q < G1_NQ; q++) koibl_mbox[3 + q] = r.hwm[q];
            koibl_mbox[1] = (unsigned)cmd >> 8;
        }
    }
    bsg_wait_while(1);
}
