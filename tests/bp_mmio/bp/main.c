// BlackParrot side of bp_mmio (M1-I11..I13, R1-Q1, R1-Q4).
//
// 1. MMIO load latency to each tile.
// 2. Back-to-back MMIO stores to one tile, then a fence.
// 3. Ping-pong with each tile: store ping = i, poll pong until it is i.
// 4. Fan-out: ping all four tiles, then wait for all four pongs.
// CARP_MBOX (the tile's carp_mbox, from its ELF) comes from mbox.h.
#include "carp_bp.h"
#include "mbox.h"

#define N 200
#define PING (CARP_MBOX + 0)
#define PONG (CARP_MBOX + 4)
#define CONST (CARP_MBOX + 8)
#define SINK (CARP_MBOX + 12)

static void line(const char *name, uint64_t cyc, uint64_t n) {
    carp_bp_puts(name); carp_bp_puts(": ");
    carp_bp_putfix(cyc, n); carp_bp_puts(" cycles\n");
}

int main(int argc, char **argv) {
    int bad = 0;
    uint32_t seq = 0;
    carp_bp_puts("bp_mmio: mbox at "); carp_bp_putx(CARP_MBOX); bp_cprint('\n');
    for (int t = 0; t < 4; t++) {
        int x = t & 1, y = t >> 1;
        uint32_t want = 0x5eed0000 | (y << 8) | x;
        if (carp_bp_load(x, y, CONST) != want) { bad++; carp_bp_puts("bad const\n"); }
        uint64_t c0 = carp_bp_cycles();
        uint32_t acc = 0;
        for (int i = 0; i < N; i++) acc ^= carp_bp_load(x, y, CONST);
        uint64_t c1 = carp_bp_cycles();
        if (acc != 0) bad++;   // N even: XOR of N equal words
        carp_bp_puts("tile "); carp_bp_putu(t); carp_bp_puts(" ");
        line("load", c1 - c0, N);
    }
    {
        uint64_t c0 = carp_bp_cycles();
        for (int i = 0; i < N; i++) carp_bp_store(0, 0, SINK, i);
        carp_bp_fence();
        uint64_t c1 = carp_bp_cycles();
        line("store x200 + fence, per store", c1 - c0, N);
        if (carp_bp_load(0, 0, SINK) != N - 1) bad++;
    }
    for (int t = 0; t < 4; t++) {
        int x = t & 1, y = t >> 1;
        uint64_t polls = 0;
        uint64_t c0 = carp_bp_cycles();
        for (int i = 0; i < N; i++) {
            seq++;
            carp_bp_store(x, y, PING, seq);
            polls += carp_bp_wait_eq(x, y, PONG, seq);
        }
        uint64_t c1 = carp_bp_cycles();
        carp_bp_puts("tile "); carp_bp_putu(t); carp_bp_puts(" ");
        line("ping-pong round trip", c1 - c0, N);
        carp_bp_puts("  polls per round: "); carp_bp_putfix(polls, N); bp_cprint('\n');
    }
    {
        // the tiles' pings are at different seq values; bring them level
        uint64_t c0 = carp_bp_cycles();
        for (int i = 0; i < N; i++) {
            seq++;
            for (int t = 0; t < 4; t++) carp_bp_store(t & 1, t >> 1, PING, seq);
            for (int t = 0; t < 4; t++) carp_bp_wait_eq(t & 1, t >> 1, PONG, seq);
        }
        uint64_t c1 = carp_bp_cycles();
        line("fan-out to 4 tiles and wait", c1 - c0, N);
    }
    {
        // DRAM through the vcache window: read tile 0's pattern, write one back
        uint32_t buf[256];
        uint64_t c0 = carp_bp_cycles();
        carp_bp_dram_read(0x81800000u, buf, 256);
        uint64_t c1 = carp_bp_cycles();
        int miss = 0;
        for (int i = 0; i < 256; i++) miss += buf[i] != (uint32_t)(i * 0x01010101 + 7);
        line("DRAM window load", c1 - c0, 256);
        carp_bp_puts("  mismatches: "); carp_bp_putu(miss); bp_cprint('\n');
        for (int i = 0; i < 256; i++) buf[i] = ~(uint32_t)i;
        c0 = carp_bp_cycles();
        carp_bp_dram_write(0x81800400u, buf, 256);
        carp_bp_fence();
        c1 = carp_bp_cycles();
        line("DRAM window store", c1 - c0, 256);
        seq++;
        carp_bp_store(0, 0, PING, seq | 0x40000000);
        carp_bp_wait_eq(0, 0, PONG, seq | 0x40000000);
        uint32_t tbad = carp_bp_load(0, 0, CARP_MBOX + 12);
        carp_bp_puts("  tile 0 mismatches: "); carp_bp_putu(tbad); bp_cprint('\n');
        bad += miss + tbad;
    }
    carp_bp_puts(bad ? "bp_mmio: FAIL\n" : "bp_mmio: PASS\n");
    bp_finish(bad ? 1 : 0);
}
