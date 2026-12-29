// bsg_replicant platform for zynq-parrot's PL shell (docs/planning/milestone9.md 4.1).
//
// The cuda-lite runtime (bsg_replicant/libraries) reaches the manycore only
// through this file's hb_mc_platform_* calls (bsg_manycore_platform.h). Here
// they go to the ARM's manycore endpoint in the PL (bsg_manycore_endpoint_to_fifos
// in cosim/{hammerblade,manycore}-example/v/top_zynq.sv), whose FIFOs and
// CSRs are AXI-Lite registers on GP0 (ps.hpp), read and written through
// bsg_zynq_pl (board/<board>/include/bsg_zynq_pl.h). Modelled on
// platforms/bigblade-fpga/bsg_manycore_platform.cpp, whose FIFOs are the
// same idea behind PCIe.
//
// Register map (ps.hpp of the design; ZP_PS_HPP picks it): the request FIFO
// to the manycore takes one 32-bit word per write, its counter is the room
// in words; the response and request FIFOs from the manycore give one word
// per read, their counters the words waiting. A packet (hb_mc_packet_t) is
// 4 words. The config ROM is read by writing ROM_ADDR, then reading ROM_DATA.
// CREDIT_COUNT is the endpoint's credits in use.

#include <bsg_manycore_platform.h>
#include <bsg_manycore_config.h>
#include <bsg_manycore_printing.h>
#include <bsg_manycore_profiler.hpp>
#include <bsg_manycore_tracer.hpp>

#include <set>
#include <string>
#include <stdlib.h>
#include <time.h>

#include "bsg_zynq_pl.h"
#include "bsg_tag_bitbang.h"
#include ZP_PS_HPP

#ifndef DRAM_ALLOCATE_SIZE_MB
#define DRAM_ALLOCATE_SIZE_MB 512
#endif
// Remote loads the runtime keeps in flight (bsg_manycore.cpp's read_mem
// pipelines up to the config's IO_REMOTE_LOAD_CAP, 32). The ARM drains
// responses a word per AXI read, slower than they arrive, and the PL holds
// only ~4: the endpoint's returned FIFO (rev_fifo_els_gp[0] = 3,
// zynq_pkg.sv) and the shell's 4-word PL->PS FIFO (bsg_zynq_pl_shell.sv).
// The endpoint drops what overflows (bsg_manycore_endpoint_to_fifos.sv,
// returned_fifo_full_o, "TODO: Assert"): measured on the KV260, 8 loads in
// flight gave 4 responses. So the platform reports a smaller cap.
#ifndef ZYNQ_REMOTE_LOAD_CAP
#define ZYNQ_REMOTE_LOAD_CAP 2
#endif
#ifndef ACLK_MHZ
#error ACLK_MHZ (the manycore clock, from Makefile.design of the design) is needed
#endif

#define pl_err(fmt, ...) bsg_pr_err("zynq platform: " fmt, ##__VA_ARGS__)

typedef struct {
    bsg_zynq_pl *zpl;
    hb_mc_manycore_id_t id;
    void *dram;
    hb_mc_profiler_t prof;
    hb_mc_tracer_t tracer;
} zynq_platform_t;

static std::set<hb_mc_manycore_id_t> active_ids;

static inline zynq_platform_t *plat(hb_mc_manycore_t *mc) {
    return reinterpret_cast<zynq_platform_t *>(mc->platform);
}

static inline uint32_t rd(zynq_platform_t *p, uintptr_t a) { return (uint32_t)p->zpl->shell_read(a); }
static inline void wr(zynq_platform_t *p, uintptr_t a, uint32_t v) { p->zpl->shell_write(a, (int32_t)v, 0xf); }

#define PACKET_WORDS (sizeof(hb_mc_packet_t) / 4)

// KOIBL_ZYNQ_DEBUG=1 in the environment: every packet, and polls that wait long.
static int debug = -1;
static bool dbg(void) {
    if (debug < 0) { const char *e = getenv("KOIBL_ZYNQ_DEBUG"); debug = e && *e == '1'; }
    return debug;
}
static void wait_nonzero(zynq_platform_t *p, uintptr_t ctr, const char *what) {
    for (unsigned long n = 0; !rd(p, ctr); n++)
        if (n == 10000000ul) bsg_pr_err("zynq platform: still waiting on %s\n", what);
}

int hb_mc_platform_transmit(hb_mc_manycore_t *mc, hb_mc_packet_t *packet,
                            hb_mc_fifo_tx_t type, long timeout) {
    zynq_platform_t *p = plat(mc);
    if (timeout != -1) return HB_MC_INVALID;
    if (type != HB_MC_FIFO_TX_REQ) {
        pl_err("%s: only requests are sent to the manycore\n", __func__);
        return HB_MC_NOIMPL;
    }
    if (dbg()) bsg_pr_info("zynq tx %08x %08x %08x %08x\n", packet->words[0], packet->words[1], packet->words[2], packet->words[3]);
    for (unsigned i = 0; i < PACKET_WORDS; i++) {
        wait_nonzero(p, GP0_RD_EP_REQ_FIFO_CTR, "room in the request FIFO");
        wr(p, GP0_WR_EP_REQ_FIFO_DATA, packet->words[i]);
    }
    return HB_MC_SUCCESS;
}

int hb_mc_platform_receive(hb_mc_manycore_t *mc, hb_mc_packet_t *packet,
                           hb_mc_fifo_rx_t type, long timeout) {
    zynq_platform_t *p = plat(mc);
    if (timeout < -1) return HB_MC_INVALID;
    uintptr_t ctr = type == HB_MC_FIFO_RX_RSP ? GP0_RD_MC_RSP_FIFO_CTR : GP0_RD_MC_REQ_FIFO_CTR;
    uintptr_t data = type == HB_MC_FIFO_RX_RSP ? GP0_RD_MC_RSP_FIFO_DATA : GP0_RD_MC_REQ_FIFO_DATA;
    // timeout >= 0 (patches/replicant/0004, the kernels' poll): give up with
    // HB_MC_TIMEOUT after timeout + 1 looks at an empty FIFO. Once a packet
    // has begun, its other words follow.
    if (timeout >= 0) {
        for (long tries = 0; !rd(p, ctr); tries++)
            if (tries >= timeout) return HB_MC_TIMEOUT;
    }
    for (unsigned i = 0; i < PACKET_WORDS; i++) {
        wait_nonzero(p, ctr, type == HB_MC_FIFO_RX_RSP ? "a response" : "a request");
        packet->words[i] = rd(p, data);
    }
    if (dbg()) bsg_pr_info("zynq rx %s %08x %08x %08x %08x\n", type == HB_MC_FIFO_RX_RSP ? "rsp" : "req",
                           packet->words[0], packet->words[1], packet->words[2], packet->words[3]);
    return HB_MC_SUCCESS;
}

int hb_mc_platform_get_config_at(hb_mc_manycore_t *mc, unsigned int idx, hb_mc_config_raw_t *config) {
    zynq_platform_t *p = plat(mc);
    if (idx >= HB_MC_CONFIG_MAX) return HB_MC_INVALID;
    wr(p, GP0_WR_CSR_ROM_ADDR, idx);
    *config = rd(p, GP0_RD_ROM_DATA);
    if (idx == HB_MC_CONFIG_IO_REMOTE_LOAD_CAP && *config > ZYNQ_REMOTE_LOAD_CAP) *config = ZYNQ_REMOTE_LOAD_CAP;
    if (dbg()) bsg_pr_info("zynq rom[%u] = %08x\n", idx, *config);
    return HB_MC_SUCCESS;
}

// Every request has reached its destination when the endpoint has its
// credits back (a store's credit returns with its response).
int hb_mc_platform_fence(hb_mc_manycore_t *mc, long timeout) {
    zynq_platform_t *p = plat(mc);
    if (timeout != -1) return HB_MC_NOIMPL;
    for (unsigned long n = 0; rd(p, GP0_RD_CREDIT_COUNT) != 0; n++)
        if (n == 10000000ul) {
            bsg_pr_err("zynq platform: fence: still waiting for %u credits (request FIFO %u, response FIFO %u, room to send %u)\n",
                       rd(p, GP0_RD_CREDIT_COUNT), rd(p, GP0_RD_MC_REQ_FIFO_CTR), rd(p, GP0_RD_MC_RSP_FIFO_CTR),
                       rd(p, GP0_RD_EP_REQ_FIFO_CTR));
            // Debugging only: what the tiles are asking the host (consumes it).
            if (dbg())
                for (int k = 0; k < 64 && rd(p, GP0_RD_MC_REQ_FIFO_CTR) >= PACKET_WORDS; k++) {
                    uint32_t w[PACKET_WORDS];
                    for (unsigned i = 0; i < PACKET_WORDS; i++) w[i] = rd(p, GP0_RD_MC_REQ_FIFO_DATA);
                    bsg_pr_err("zynq platform: fence: request %08x %08x %08x %08x\n", w[0], w[1], w[2], w[3]);
                }
        }
    return HB_MC_SUCCESS;
}

int hb_mc_platform_start_bulk_transfer(hb_mc_manycore_t *mc) { return HB_MC_SUCCESS; }
int hb_mc_platform_finish_bulk_transfer(hb_mc_manycore_t *mc) { return HB_MC_SUCCESS; }

// The PL has no cycle counter on GP0: the A53's clock, in manycore cycles.
int hb_mc_platform_get_cycle(hb_mc_manycore_t *mc, uint64_t *time) {
    if (!time) return HB_MC_INVALID;
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    uint64_t ns = (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
    *time = ns * ACLK_MHZ / 1000;
    return HB_MC_SUCCESS;
}

int hb_mc_platform_get_icount(hb_mc_manycore_t *mc, bsg_instr_type_e itype, int *count) {
    return hb_mc_profiler_get_icount(plat(mc)->prof, itype, count);
}
int hb_mc_platform_trace_enable(hb_mc_manycore_t *mc) { return hb_mc_tracer_trace_enable(plat(mc)->tracer); }
int hb_mc_platform_trace_disable(hb_mc_manycore_t *mc) { return hb_mc_tracer_trace_disable(plat(mc)->tracer); }
int hb_mc_platform_log_enable(hb_mc_manycore_t *mc) { return hb_mc_tracer_log_enable(plat(mc)->tracer); }
int hb_mc_platform_log_disable(hb_mc_manycore_t *mc) { return hb_mc_tracer_log_disable(plat(mc)->tracer); }
int hb_mc_platform_wait_reset_done(hb_mc_manycore_t *mc) { return HB_MC_SUCCESS; }

// Discard what the manycore sent before this run (a previous program's
// finish or prints), as bigblade-fpga's fifos_init does.
static int drain(zynq_platform_t *p) {
    for (int tries = 0; tries < 20; tries++) {
        uint32_t n = rd(p, GP0_RD_MC_REQ_FIFO_CTR);
        if (!n) return HB_MC_SUCCESS;
        for (uint32_t i = 0; i < n; i++) (void)rd(p, GP0_RD_MC_REQ_FIFO_DATA);
    }
    pl_err("the manycore keeps sending requests at init\n");
    return HB_MC_FAIL;
}

// ps.cpp's bring-up (cosim/*-example/ps.cpp, ps_main): reset the manycore
// through the tag master, release the system reset, give the PL its DRAM.
// In hammerblade-example BlackParrot comes out of reset frozen and stays so.
int hb_mc_platform_init(hb_mc_manycore_t *mc, hb_mc_manycore_id_t id) {
    if (mc->platform) return HB_MC_INITIALIZED_TWICE;
    if (active_ids.count(id)) return HB_MC_INVALID;
    zynq_platform_t *p = new zynq_platform_t();
    static char arg0[] = "koibl";
    static char *argv[] = { arg0, nullptr };
    p->zpl = new bsg_zynq_pl(1, argv);
    p->id = id;

    wr(p, GP0_WR_CSR_SYS_RESETN, 0);
    bsg_tag_bitbang btb(p->zpl, GP0_WR_CSR_TAG_BITBANG, TAG_NUM_CLIENTS, TAG_MAX_LEN);
    bsg_tag_client mc_reset(TAG_CLIENT_MC_RESET_ID, TAG_CLIENT_MC_RESET_WIDTH);
    btb.reset_master();
    btb.reset_client(&mc_reset);
    btb.set_client(&mc_reset, 0x1);
    btb.set_client(&mc_reset, 0x0);
    btb.idle(50);
    wr(p, GP0_WR_CSR_SYS_RESETN, 1);

    unsigned long phys = 0;
    p->dram = p->zpl->allocate_dram((unsigned long)DRAM_ALLOCATE_SIZE_MB << 20, &phys);
    wr(p, GP0_WR_CSR_DRAM_BASE, (uint32_t)phys);
    if (rd(p, GP0_RD_CSR_DRAM_BASE) != (uint32_t)phys) {
        pl_err("DRAM_BASE did not take 0x%lx\n", phys);
        delete p->zpl; delete p;
        return HB_MC_FAIL;
    }
    mc->platform = p;
    std::string hier = "";
    int err = drain(p);
    if (err == HB_MC_SUCCESS) err = hb_mc_profiler_init(&p->prof, 0, 0, hier);
    if (err == HB_MC_NOIMPL) err = HB_MC_SUCCESS;
    if (err == HB_MC_SUCCESS) err = hb_mc_tracer_init(&p->tracer, hier);
    if (err == HB_MC_NOIMPL) err = HB_MC_SUCCESS;
    if (err != HB_MC_SUCCESS) {
        mc->platform = nullptr;
        delete p->zpl; delete p;
        return err;
    }
    active_ids.insert(id);
    return HB_MC_SUCCESS;
}

void hb_mc_platform_cleanup(hb_mc_manycore_t *mc) {
    zynq_platform_t *p = plat(mc);
    if (!p) return;
    hb_mc_tracer_cleanup(&p->tracer);
    hb_mc_profiler_cleanup(&p->prof);
    drain(p);
    active_ids.erase(p->id);
    delete p->zpl;      // unmaps the DRAM and the shell
    delete p;
    mc->platform = nullptr;
}
