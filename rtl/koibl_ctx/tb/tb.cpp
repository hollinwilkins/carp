// koibl_ctx_unit against a model written from its header comment: random
// waits, exits, spawns, takes, opens, local and network adds, stalls (a wait
// that sits several cycles, or is flushed). Every cycle: the pick, the
// redirect PC, the CSR reads and the network answer.
#include "Vkoibl_ctx_unit.h"
#include "verilated.h"
#include <cstdio>
#include <cstdlib>
#include <random>
static const int C = 8, L = 8;
struct Lane { uint16_t n = 0, thr = 0; bool in = false, closed = false; };
struct Ctx { bool alive = false, fresh = true; uint8_t any = 0, all = 0; uint32_t pc = 0; Lane l[L]; };
static Ctx m[C];
static int cur;
static bool lvl(const Lane &x) { return x.closed || x.n >= x.thr; }
static bool some(const Lane &x) { return lvl(x) || (x.in && x.n); }
// is c ready with these masks; weak: partial batches count
static bool ready(int c, uint8_t any, uint8_t all, bool weak) {
    bool a = any == 0;
    for (int i = 0; i < L; i++) {
        bool v = weak ? some(m[c].l[i]) : lvl(m[c].l[i]);
        if ((any >> i & 1) && v) a = true;
        if ((all >> i & 1) && !v) return false;
    }
    return a;
}
// the context to run, or -1; *stale: a new round of the yielders
static int pick(uint16_t mask, bool exiting, bool *stale) {
    for (int pass = 0; pass < 3; pass++)
        for (int c = 0; c < C; c++) {
            bool me = c == cur;
            if (!m[c].alive || (me && exiting)) continue;
            uint8_t any = me ? mask & 255 : m[c].any, all = me ? mask >> 8 : m[c].all;
            bool fresh = m[c].fresh && !(me && mask == 0 && !exiting);
            if (pass < 2 && !fresh) continue;
            if (ready(c, any, all, pass == 1)) { *stale = pass == 2; return c; }
        }
    *stale = true;
    return -1;
}
int main(int argc, char **argv) {
    long ops = argc > 1 ? atol(argv[1]) : 1000000;
    std::mt19937 rng(argc > 2 ? atoi(argv[2]) : 1);
    auto R = [&](unsigned n) { return (unsigned)(rng() % n); };
    Vkoibl_ctx_unit t;
    auto tick = [&] { t.clk_i = 1; t.eval(); t.clk_i = 0; t.eval(); };
    long bad = 0, sw = 0, self = 0, idle = 0, partial = 0;
#define CHECK(x, y, what) do { if ((uint32_t)(x) != (uint32_t)(y)) { \
    if (bad++ < 10) printf("op %ld: %s: rtl %x model %x\n", op, what, (uint32_t)(x), (uint32_t)(y)); } } while (0)
    t.clk_i = 0; t.reset_i = 1; t.net_reset_i = 1; t.eval(); tick(); tick();
    t.reset_i = 0; t.net_reset_i = 0;
    m[0].alive = true;
    // open every lane first: the counts have no reset
    for (int i = 0; i < C * L; i++) {
        uint16_t thr = R(4) ? 1 + R(6) : 0; bool in = R(2);
        t.csr_sel_i = 2; t.csr_w_i = 1; t.csr_data_i = thr | in << 16 | i << 24; t.eval(); tick();
        m[i / L].l[i % L] = Lane{0, thr, in, false};
    }
    bool waiting = false, exiting = false; uint16_t mask = 0; uint32_t pc = 0;
    for (long op = 0; op < ops; op++) {
        t.csr_w_i = 0; t.csr_sel_i = 0; t.sw_req_i = 0; t.sw_yumi_i = 0;
        int kind = waiting ? 0 : R(8);
        int alive = 0; for (auto &c : m) alive += c.alive;
        Lane *w = nullptr; Lane neu{};
        int spawn = -1; uint32_t spawn_pc = 0;
        if (kind <= 2) {                      // wait or exit
            if (!waiting) {
                exiting = alive > 1 && R(40) == 0;
                mask = R(3) == 0 ? 0 : (R(3) ? 1u << R(L) : 0) | (R(2) ? 1u << R(L) : 0) | (R(3) ? 0 : 256u << R(L));
                pc = rng() & 0x3fffff;
                waiting = true;
            }
            t.sw_req_i = 1;
        } else if (kind == 3) {               // take
            int l = R(L); Lane &x = m[cur].l[l];
            uint16_t n = x.n ? 1 + R(x.n) : 0;
            t.csr_sel_i = 1; t.csr_lane_i = l; t.csr_w_i = 1; t.csr_data_i = n;
            neu = x; neu.n -= n; w = &x;
        } else if (kind == 4 && R(8) == 0) {  // open, or a new threshold
            int id = R(C * L); bool keep = R(2), in = R(2); uint16_t thr = R(4) ? 1 + R(6) : 0;
            t.csr_sel_i = 2; t.csr_w_i = 1; t.csr_data_i = thr | in << 16 | keep << 17 | id << 24;
            Lane &x = m[id / L].l[id % L];
            neu = Lane{keep ? x.n : (uint16_t)0, thr, in, keep && x.closed}; w = &x;
        } else if (kind == 5) {               // spawn a dead context
            int c = R(C);
            if (!m[c].alive) {
                spawn = c; spawn_pc = rng() & 0x3fffff;
                t.csr_sel_i = 4; t.csr_w_i = 1; t.csr_data_i = spawn_pc << 2 | c << 24;
            }
        } else if (kind == 6) {               // add to a lane of this tile
            int id = R(C * L); uint16_t n = R(4); bool cl = R(100) == 0;
            t.csr_sel_i = 5; t.csr_w_i = 1; t.csr_data_i = n | id << 16 | (uint32_t)cl << 31;
            Lane &x = m[id / L].l[id % L];
            neu = x; neu.n += n; neu.closed |= cl; w = &x;
        } else {                              // read
            int l = R(L);
            t.csr_sel_i = 1; t.csr_lane_i = l;
        }
        // the network, at the same time
        bool nv = R(3) == 0, nw = R(4) != 0, ncl = R(100) == 0; int nid = R(C * L); uint16_t nn = R(4);
        t.net_v_i = nv; t.net_w_i = nw; t.net_id_i = nid; t.net_n_i = nn; t.net_close_i = ncl;
        t.sw_exit_i = exiting && waiting; t.sw_mask_i = mask; t.sw_pc_i = pc;
        t.eval();
        CHECK(t.ctx_o, cur, "ctx");
        if (t.csr_sel_i == 1) {
            Lane &x = m[cur].l[t.csr_lane_i];
            CHECK(t.csr_data_o, x.n | (uint32_t)x.closed << 31, "lane read");
        }
        CHECK(t.net_yumi_o, nv && !w, "net yumi");
        Lane &nx = m[nid / L].l[nid % L];
        if (nv && !w) CHECK(t.net_data_o, nx.n | (uint32_t)nx.closed << 31, "net read");
        int p = -1; bool stale = false, commit = false;
        if (waiting) {
            p = pick(mask, exiting, &stale);
            CHECK(t.sw_v_o, p >= 0, "sw_v");
            if (p >= 0) {
                CHECK(t.sw_redirect_o, p != cur, "redirect");
                if (p != cur) CHECK(t.sw_pc_o, m[p].pc, "pc");
                commit = R(4) != 0;           // else the core stalls it
                t.sw_yumi_i = commit; t.eval();
            } else {
                idle++;
                if (R(6) == 0) waiting = false;   // flushed (an interrupt)
            }
        }
        tick();
        // the model moves
        if (nv && !w && nw) { nx.n += nn; nx.closed |= ncl; }
        if (w) *w = neu;
        if (spawn >= 0) { Ctx &c = m[spawn]; c.alive = c.fresh = true; c.any = c.all = 0; c.pc = spawn_pc; }
        if (commit) {
            if (p != cur) sw++; else self++;
            if (!stale && p != cur && !ready(p, m[p].any, m[p].all, false)) partial++;
            Ctx &c = m[cur];
            c.pc = pc; c.any = mask & 255; c.all = mask >> 8;
            if (exiting) c.alive = false;
            if (stale) for (auto &x : m) x.fresh = true;
            else if (mask == 0 && !exiting) c.fresh = false;
            cur = p; waiting = exiting = false;
        }
    }
    printf("%ld operations, %ld switches, %ld waits that went on, %ld idle cycles, %ld partial batches: %s\n",
           ops, sw, self, idle, partial, bad ? "FAIL" : "PASS");
    return bad != 0;
}
