// G1 with BlackParrot as host (docs/planning/milestone1.md, P6).
//
// For each phase: write the command into all four tiles' mailboxes, then
// poll tile 0's done word every ~256 cycles. Prints the cycles from the
// first command store to seeing done, per phase and per sub-item, and
// checks the tiles' error counts. CARP_MBOX comes from mbox.h.
#include "carp_bp.h"
#include "mbox.h"

#define MB(i) (CARP_MBOX + 4 * (i))

static void spin(uint64_t n) {
    uint64_t t = carp_bp_cycles();
    while (carp_bp_cycles() - t < n) { }
}

int main(int argc, char **argv) {
    int bad = 0;
    uint32_t total = carp_bp_load(0, 0, MB(9));
    carp_bp_puts("g1_bp: "); carp_bp_putu(total); carp_bp_puts(" sub-items\n");
    if (total == 0) bad++;
    for (uint32_t ph = 0; ph < 8; ph++) {
        uint32_t seq = ph + 1, cmd = (seq << 8) | ph;
        uint64_t c0 = carp_bp_cycles();
        for (int t = 0; t < 4; t++) carp_bp_store(t & 1, t >> 1, MB(0), cmd);
        uint64_t c1 = carp_bp_cycles();
        while (carp_bp_load(0, 0, MB(1)) != seq) spin(256);
        uint64_t c2 = carp_bp_cycles();
        uint32_t err = carp_bp_load(0, 0, MB(2));
        if (err) bad++;
        carp_bp_puts(ph < 4 ? "stream" : "bulk  ");
        carp_bp_puts(" w="); carp_bp_putu(ph % 4 + 1);
        carp_bp_puts(" cycles="); carp_bp_putu(c2 - c0);
        carp_bp_puts(" per-item="); carp_bp_putfix(c2 - c0, total ? total : 1);
        carp_bp_puts(" launch="); carp_bp_putu(c1 - c0);
        carp_bp_puts(" errors="); carp_bp_putu(err);
        carp_bp_puts(" hwm=");
        for (int q = 0; q < 6; q++) { carp_bp_putu(carp_bp_load(0, 0, MB(3 + q))); bp_cprint(q < 5 ? ',' : '\n'); }
    }
    for (int t = 0; t < 4; t++) carp_bp_store(t & 1, t >> 1, MB(0), 0xff);
    carp_bp_puts(bad ? "g1_bp: FAIL\n" : "g1_bp: PASS\n");
    bp_finish(bad ? 1 : 0);
}
