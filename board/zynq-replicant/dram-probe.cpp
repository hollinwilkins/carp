// dram-probe: the host's path to DRAM through each vcache, step by step.
//
// For every vcache it stores and loads one word (a hit), then it stores to
// more lines of one set than the cache has ways (each store past the 4th
// evicts a dirty line: a DRAM write, then a DRAM read for the fill) and loads
// them back. Each step prints before it starts, so a hang names the step.
//
// Build and run on the board (scripts/hb-arm.sh probe), with the design
// loaded: sudo ./dram-probe [X0 X1 Y_NORTH Y_SOUTH]
#include <bsg_manycore.h>
#include <bsg_manycore_npa.h>
#include <bsg_manycore_printing.h>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <string>

static hb_mc_manycore_t mc = {};

static void step(const char *what, int x, int y, unsigned epa)
{
    printf("probe: %-6s vcache (%d,%d) epa 0x%08x ... ", what, x, y, epa);
    fflush(stdout);
}

static int store(int x, int y, unsigned epa, uint32_t v)
{
    step("store", x, y, epa);
    hb_mc_npa_t npa = hb_mc_npa_from_x_y(x, y, epa);
    int rc = hb_mc_manycore_write32(&mc, &npa, v);
    if (rc == HB_MC_SUCCESS) rc = hb_mc_manycore_host_request_fence(&mc, -1);
    printf("%s\n", rc == HB_MC_SUCCESS ? "ok" : "FAILED");
    fflush(stdout);
    return rc;
}

static int load(int x, int y, unsigned epa, uint32_t want)
{
    step("load", x, y, epa);
    hb_mc_npa_t npa = hb_mc_npa_from_x_y(x, y, epa);
    uint32_t v = 0;
    int rc = hb_mc_manycore_read32(&mc, &npa, &v);
    if (rc == HB_MC_SUCCESS && v != want) {
        printf("got 0x%08x, want 0x%08x\n", v, want);
        return HB_MC_FAIL;
    }
    printf("%s\n", rc == HB_MC_SUCCESS ? "ok" : "FAILED");
    fflush(stdout);
    return rc;
}

// dram-probe peek EPA [X0 X1 Y0 Y1]: one DMEM word of every tile, read
// without loading a program (koibl's -DKOIBL_TILE_TRACE word, after a hang).
static int peek(int argc, char **argv)
{
    unsigned epa = strtoul(argv[2], NULL, 0);
    int x0 = argc > 3 ? atoi(argv[3]) : 4, x1 = argc > 4 ? atoi(argv[4]) : 7;
    int y0 = argc > 5 ? atoi(argv[5]) : 2, y1 = argc > 6 ? atoi(argv[6]) : 3;
    if (hb_mc_manycore_init(&mc, "dram-probe", 0) != HB_MC_SUCCESS) return 1;
    for (int y = y0; y <= y1; y++)
        for (int x = x0; x <= x1; x++) {
            hb_mc_npa_t npa = hb_mc_npa_from_x_y(x, y, epa);
            uint32_t v = 0;
            int rc = hb_mc_manycore_read32(&mc, &npa, &v);
            printf("probe: tile (%d,%d) [0x%x] = %s0x%08x\n", x, y, epa, rc == HB_MC_SUCCESS ? "" : "(failed) ", v);
        }
    hb_mc_manycore_exit(&mc);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc > 2 && std::string(argv[1]) == "peek") return peek(argc, argv);
    // Defaults: the 4x2 machine (origin x 4, tiles in rows 2-3, vcaches in
    // rows 1 and 4).
    int x0 = argc > 1 ? atoi(argv[1]) : 4, x1 = argc > 2 ? atoi(argv[2]) : 7;
    int yn = argc > 3 ? atoi(argv[3]) : 1, ys = argc > 4 ? atoi(argv[4]) : 4;
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (hb_mc_manycore_init(&mc, "dram-probe", 0) != HB_MC_SUCCESS) {
        printf("probe: init FAILED\n");
        return 1;
    }
    printf("probe: init ok\n");
    int bad = 0;
    // One word per vcache: stays in the cache.
    for (int y : {yn, ys})
        for (int x = x0; x <= x1; x++) {
            uint32_t v = 0xc0de0000u | (x << 8) | y;
            bad |= store(x, y, 0x100, v) | load(x, y, 0x100, v);
        }
    // Evictions: 64 sets x 32-byte lines, so a 2 KB stride stays in one set;
    // 8 lines in a 4-way set.
    const unsigned stride = 64 * 32;
    for (int y : {yn, ys})
        for (int x = x0; x <= x1; x++) {
            for (unsigned k = 0; k < 8; k++)
                bad |= store(x, y, 0x10000 + k * stride, 0xa5000000u | (x << 16) | (y << 8) | k);
            for (unsigned k = 0; k < 8; k++)
                bad |= load(x, y, 0x10000 + k * stride, 0xa5000000u | (x << 16) | (y << 8) | k);
        }
    // Back-to-back stores, one fence at the end (as a program load does),
    // high in each vcache's range: 64 words from 6 MB.
    for (int y : {yn, ys})
        for (int x = x0; x <= x1; x++) {
            step("burst", x, y, 0x600000);
            int rc = HB_MC_SUCCESS;
            for (unsigned k = 0; k < 64 && rc == HB_MC_SUCCESS; k++) {
                hb_mc_npa_t npa = hb_mc_npa_from_x_y(x, y, 0x600000 + 4 * k);
                rc = hb_mc_manycore_write32(&mc, &npa, 0x5a000000u | (x << 16) | (y << 8) | k);
            }
            if (rc == HB_MC_SUCCESS) rc = hb_mc_manycore_host_request_fence(&mc, -1);
            printf("%s\n", rc == HB_MC_SUCCESS ? "ok" : "FAILED");
            bad |= rc;
            for (unsigned k = 0; k < 64; k += 21)
                bad |= load(x, y, 0x600000 + 4 * k, 0x5a000000u | (x << 16) | (y << 8) | k);
        }
    // Storm: evicting stores to every vcache at once, no fence until the
    // end, so several vcaches miss and write back to DRAM together.
    {
        step("storm", x0, yn, 0x200000);
        int rc = HB_MC_SUCCESS;
        for (unsigned k = 0; k < 16 && rc == HB_MC_SUCCESS; k++)
            for (int y : {yn, ys})
                for (int x = x0; x <= x1 && rc == HB_MC_SUCCESS; x++) {
                    hb_mc_npa_t npa = hb_mc_npa_from_x_y(x, y, 0x200000 + k * stride);
                    rc = hb_mc_manycore_write32(&mc, &npa, 0x77000000u | (x << 16) | (y << 8) | k);
                }
        if (rc == HB_MC_SUCCESS) rc = hb_mc_manycore_host_request_fence(&mc, -1);
        printf("%s\n", rc == HB_MC_SUCCESS ? "ok" : "FAILED");
        bad |= rc;
        for (unsigned k = 0; k < 16; k += 5)
            for (int y : {yn, ys})
                for (int x = x0; x <= x1; x++)
                    bad |= load(x, y, 0x200000 + k * stride, 0x77000000u | (x << 16) | (y << 8) | k);
    }
    printf("probe: %s\n", bad ? "FAILED" : "all ok");
    hb_mc_manycore_exit(&mc);
    return bad ? 1 : 0;
}
