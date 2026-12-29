// BlackParrot side of bp_mmio (M1-I11..I13, R1-Q1, R1-Q4).
//
// 1. MMIO load latency to each tile.
// 2. Back-to-back MMIO stores to one tile, then a fence.
// 3. Ping-pong with each tile: store ping = i, poll pong until it is i.
// 4. Fan-out: ping all four tiles, then wait for all four pongs.
// KOIBL_MBOX (the tile's koibl_mbox, from its ELF) comes from mbox.h.
#include "koibl.h"
#include "mbox.h"

#define N 200
#define PING (KOIBL_MBOX + 0)
#define PONG (KOIBL_MBOX + 4)
#define CONST (KOIBL_MBOX + 8)
#define SINK (KOIBL_MBOX + 12)

static void line(const char *name, uint64_t cyc, uint64_t n) {
    koibl_bp_puts(name); koibl_bp_puts(": ");
    koibl_bp_putfix(cyc, n); koibl_bp_puts(" cycles\n");
}

int main(int argc, char **argv) {
    int bad = 0;
    uint32_t seq = 0;
    koibl_bp_puts("bp_mmio: mbox at "); koibl_bp_putx(KOIBL_MBOX); bp_cprint('\n');
    for (int t = 0; t < 4; t++) {
        int x = t & 1, y = t >> 1;
        uint32_t want = 0x5eed0000 | (y << 8) | x;
        if (koibl_bp_load(x, y, CONST) != want) { bad++; koibl_bp_puts("bad const\n"); }
        uint64_t c0 = koibl_bp_cycles();
        uint32_t acc = 0;
        for (int i = 0; i < N; i++) acc ^= koibl_bp_load(x, y, CONST);
        uint64_t c1 = koibl_bp_cycles();
        if (acc != 0) bad++;   // N even: XOR of N equal words
        koibl_bp_puts("tile "); koibl_bp_putu(t); koibl_bp_puts(" ");
        line("load", c1 - c0, N);
    }
    {
        uint64_t c0 = koibl_bp_cycles();
        for (int i = 0; i < N; i++) koibl_bp_store(0, 0, SINK, i);
        koibl_bp_fence();
        uint64_t c1 = koibl_bp_cycles();
        line("store x200 + fence, per store", c1 - c0, N);
        if (koibl_bp_load(0, 0, SINK) != N - 1) bad++;
    }
    for (int t = 0; t < 4; t++) {
        int x = t & 1, y = t >> 1;
        uint64_t polls = 0;
        uint64_t c0 = koibl_bp_cycles();
        for (int i = 0; i < N; i++) {
            seq++;
            koibl_bp_store(x, y, PING, seq);
            polls += koibl_bp_wait_eq(x, y, PONG, seq);
        }
        uint64_t c1 = koibl_bp_cycles();
        koibl_bp_puts("tile "); koibl_bp_putu(t); koibl_bp_puts(" ");
        line("ping-pong round trip", c1 - c0, N);
        koibl_bp_puts("  polls per round: "); koibl_bp_putfix(polls, N); bp_cprint('\n');
    }
    {
        // the tiles' pings are at different seq values; bring them level
        uint64_t c0 = koibl_bp_cycles();
        for (int i = 0; i < N; i++) {
            seq++;
            for (int t = 0; t < 4; t++) koibl_bp_store(t & 1, t >> 1, PING, seq);
            for (int t = 0; t < 4; t++) koibl_bp_wait_eq(t & 1, t >> 1, PONG, seq);
        }
        uint64_t c1 = koibl_bp_cycles();
        line("fan-out to 4 tiles and wait", c1 - c0, N);
    }
    {
        // DRAM through the vcache window: read tile 0's pattern, write one back
        uint32_t buf[256];
        uint64_t c0 = koibl_bp_cycles();
        koibl_bp_dram_read(0x81800000u, buf, 256);
        uint64_t c1 = koibl_bp_cycles();
        int miss = 0;
        for (int i = 0; i < 256; i++) miss += buf[i] != (uint32_t)(i * 0x01010101 + 7);
        line("DRAM window load", c1 - c0, 256);
        koibl_bp_puts("  mismatches: "); koibl_bp_putu(miss); bp_cprint('\n');
        for (int i = 0; i < 256; i++) buf[i] = ~(uint32_t)i;
        c0 = koibl_bp_cycles();
        koibl_bp_dram_write(0x81800400u, buf, 256);
        koibl_bp_fence();
        c1 = koibl_bp_cycles();
        line("DRAM window store", c1 - c0, 256);
        seq++;
        koibl_bp_store(0, 0, PING, seq | 0x40000000);
        koibl_bp_wait_eq(0, 0, PONG, seq | 0x40000000);
        uint32_t tbad = koibl_bp_load(0, 0, KOIBL_MBOX + 12);
        koibl_bp_puts("  tile 0 mismatches: "); koibl_bp_putu(tbad); bp_cprint('\n');
        bad += miss + tbad;
    }
    koibl_bp_puts(bad ? "bp_mmio: FAIL\n" : "bp_mmio: PASS\n");
    bp_finish(bad ? 1 : 0);
}
