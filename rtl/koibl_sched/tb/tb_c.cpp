// Design C's unit (koibl_sched_c.sv, milestone15.md §4.0) in a cell of
// TILES units sharing one memory.
//
// Exact mode (the first OPS/10 operations): one tile operation at a time
// across the cell, memory answering in one cycle, each reply and the whole
// memory afterwards compared with ref_*, the protocol in C++ (as hwc_take
// and hwc_release in koibl/koibl.h, with no other tile running).
//
// Concurrent mode (the rest): every tile issues takes, releases (rerun at
// random) and wakes at once; the memory applies each request at a random
// later cycle, with random back-pressure, so the units' atomics interleave.
// Checks:
//   - no stage is taken while a tile still holds it (it runs on one tile at a time);
//   - a take returns only a stage the tile may run (allow);
//   - every claim a unit wins (an amoand that clears a set ready bit) ends in
//     that unit's take reply with that stage, or in its give-back of the bit,
//     before it wins another;
//   - after a drain (no wakes, releases without rerun, every tile taking until
//     none finds anything), every ready and running bit is clear: no wake lost.
#include "Vkoibl_sched_c.h"
#include "verilated.h"
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

#ifndef TILES
#define TILES 4
#endif
enum { W = 2, BASE = 0x100, STRIDE = 16, ALLOW = 0x1000, SUM = 0x10, DONE = 0x11, MEMW = 0x2000 };

static uint64_t rng = 0x9e3779b97f4a7c15ull, cycles, errors;
static uint64_t rnd() { rng ^= rng >> 12; rng ^= rng << 25; rng ^= rng >> 27; return rng * 0x2545f4914f6cdd1dull; }
static uint32_t rn(uint32_t n) { return (uint32_t)(rnd() % n); }
#define FAIL(...) do { if (errors < 20) { printf("FAIL cycle %llu: ", (unsigned long long)cycles); printf(__VA_ARGS__); printf("\n"); } errors++; } while (0)

static uint32_t mem[MEMW];
static int nstage[TILES], N;                          // home stages per tile, and in all
static uint32_t ready_addr(int t, int w) { return BASE + t * STRIDE + w; }
static uint32_t run_addr(int t, int w) { return BASE + t * STRIDE + W + w; }
static uint32_t allow_addr(int me, int v, int w) { return ALLOW + (me * TILES + v) * W + w; }
static bool allowed(int me, int v, int slot) { return mem[allow_addr(me, v, slot / 32)] >> (slot % 32) & 1; }

// ------------------------------------------------------------ the reference
// The done count only when nothing is found: -2 if every stage is done.
static uint32_t ref_take(int me) {
    auto from = [&](int v) -> int {
        for (int w = 0; w < W; w++) {
            const uint32_t c = mem[ready_addr(v, w)] & ~mem[run_addr(v, w)] & mem[allow_addr(me, v, w)];
            if (c) {
                const uint32_t bit = c & -c;
                mem[ready_addr(v, w)] &= ~bit;
                mem[run_addr(v, w)] |= bit;
                return w * 32 + __builtin_ctz(bit);
            }
        }
        return -1;
    };
    int j = from(me);
    if (j >= 0) return (uint32_t)j | (uint32_t)me << 16;
    mem[SUM] &= ~(1u << me);
    const uint32_t s = mem[SUM];
    for (int d = 1; d < TILES; d++) {
        const int v = (me + d) % TILES;
        if ((s >> v & 1) && (j = from(v)) >= 0) return (uint32_t)j | (uint32_t)v << 16;
    }
    return mem[DONE] == (uint32_t)N ? 0xfffffffeu : 0xffffffffu;
}
// me: the releasing tile; at its own home a rerun sets no summary bit
static void ref_release(int me, uint32_t x) {
    const int slot = x & 0xffff, h = x >> 16 & 0xff;
    const uint32_t bit = 1u << (slot % 32);
    if (x >> 24 & 1) { mem[ready_addr(h, slot / 32)] |= bit; if (h != me) mem[SUM] |= 1u << h; }
    mem[run_addr(h, slot / 32)] &= ~bit;
    if (x >> 25 & 1) mem[DONE]++;
}
static void ref_wake(uint32_t x) {
    const int slot = x & 0xffff, h = x >> 16 & 0xff;
    mem[ready_addr(h, slot / 32)] |= 1u << (slot % 32);
    mem[SUM] |= 1u << h;
}

// ------------------------------------------------------------ the cell
struct Req { bool v; int op; uint32_t addr, data; uint64_t due; };
struct Tile {
    Vkoibl_sched_c *u;
    Req mreq{};                  // its memory request in flight
    bool resp = false; uint32_t rdata = 0;
    // the tile's side
    bool busy = false;           // a request issued, its reply due
    int kind = 0;                // 0 take, 1 release, 2 wake
    uint32_t sent = 0;
    int held = -1;               // the stage it runs (home << 16 | slot), or -1
    int hold_for = 0;
    int claim = -1;              // a claim it won, not yet ended (stage), or -1
    int empties = 0;
};
static Tile tiles[TILES];
static int holder[TILES][64];    // per stage: the tile that holds it, or -1
static bool exact = true, draining = false;
static int max_delay = 1, backpressure = 0;

static int stage_of(uint32_t addr, uint32_t bit, bool *is_ready) {
    if (addr < BASE || addr >= BASE + TILES * STRIDE) return -1;
    const int t = (addr - BASE) / STRIDE, o = (addr - BASE) % STRIDE;
    if (o >= 2 * W) return -1;
    *is_ready = o < W;
    return t << 16 | ((o % W) * 32 + __builtin_ctz(bit));
}

// The memory applies a request: atomically, now.
static uint32_t apply(int me, const Req &q) {
    const uint32_t old = mem[q.addr];
    switch (q.op) {
    case 0: break;
    case 1: mem[q.addr] = q.data; break;
    case 2: mem[q.addr] = old | q.data; break;
    case 3: mem[q.addr] = old & q.data; break;
    case 4: mem[q.addr] = old + q.data; break;
    default: FAIL("unit %d: memory op %d", me, q.op);
    }
    if (!exact) {                                   // claim accounting
        Tile &t = tiles[me];
        bool rd;
        if (q.op == 3 && __builtin_popcount(~q.data) == 1) {
            const uint32_t bit = ~q.data;
            const int s = stage_of(q.addr, bit, &rd);
            if (s >= 0 && rd && (old & bit)) {
                if (t.claim >= 0) FAIL("unit %d won a claim on %x with %x unended", me, s, t.claim);
                t.claim = s;
            }
        }
        if (q.op == 2 && t.claim >= 0 && __builtin_popcount(q.data) == 1) {
            const int s = stage_of(q.addr, q.data, &rd);
            if (s == t.claim && rd) t.claim = -1;      // the give-back
        }
    }
    return old;
}

static void tile_cycle_inputs(int me) {
    Tile &t = tiles[me];
    Vkoibl_sched_c *u = t.u;
    u->mem_v_i = t.resp; u->mem_data_i = t.rdata;
    u->mem_ready_i = backpressure ? rn(4) != 0 : 1;
}

static uint32_t take_reply_check(int me, uint32_t r) {
    Tile &t = tiles[me];
    if (r >= 0xfffffffeu) {
        if (t.claim >= 0) FAIL("unit %d replied %x with claim %x unended", me, r, t.claim);
        return r;
    }
    const int h = r >> 16 & 0xff, slot = r & 0xffff;
    if (h >= TILES || slot >= nstage[h]) { FAIL("unit %d took %x: no such stage", me, r); return r; }
    if (!allowed(me, h, slot)) FAIL("unit %d took %x, not allowed to it", me, r);
    if (!exact) {
        if (t.claim != (int)(h << 16 | slot)) FAIL("unit %d replied %x, its claim was %x", me, r, t.claim);
        t.claim = -1;
    }
    if (holder[h][slot] >= 0) FAIL("unit %d took %x while tile %d holds it", me, r, holder[h][slot]);
    holder[h][slot] = me;
    return r;
}

static uint64_t ops, takes, got, steals;

// The tile issues its next request (concurrent mode), or holds its stage a while.
static void tile_issue(int me, bool *v, bool *w, uint8_t *a, uint32_t *d) {
    Tile &t = tiles[me];
    *v = false;
    if (t.busy) return;
    if (t.held >= 0) {
        if (t.hold_for-- > 0) return;
        const int h = t.held >> 16, slot = t.held & 0xffff;
        const bool rerun = !draining && rn(2);
        *v = true; *w = true; *a = 1; *d = (uint32_t)slot | (uint32_t)h << 16 | (rerun ? 1u << 24 : 0);
        t.kind = 1;
        return;
    }
    if (!draining && rn(4) == 0) {                   // a wake, of any stage
        const int h = (int)rn(TILES);
        if (!nstage[h]) return;
        *v = true; *w = true; *a = 2; *d = rn(nstage[h]) | (uint32_t)h << 16;
        t.kind = 2;
        return;
    }
    if (draining && t.empties >= 3) return;          // drained, until another tile does something
    *v = true; *w = false; *a = 0; *d = 0;
    t.kind = 0;
}

static void cycle_concurrent() {
    // inputs
    bool v[TILES], w[TILES]; uint8_t a[TILES]; uint32_t d[TILES];
    for (int i = 0; i < TILES; i++) {
        tile_issue(i, &v[i], &w[i], &a[i], &d[i]);
        Vkoibl_sched_c *u = tiles[i].u;
        u->clk_i = 0;
        u->v_i = v[i]; u->w_i = w[i]; u->addr_i = a[i]; u->data_i = d[i];
        tile_cycle_inputs(i);
        u->yumi_i = 0;
        u->eval();
        u->yumi_i = u->v_o && rn(4) != 0;
        u->eval();
    }
    // the tiles' handshakes, the memory's acceptances
    for (int i = 0; i < TILES; i++) {
        Tile &t = tiles[i];
        Vkoibl_sched_c *u = t.u;
        if (v[i] && u->ready_o) {
            t.busy = true; t.sent = d[i]; ops++;
            if (t.kind == 1) {                       // release: the tile lets go now
                holder[t.held >> 16][t.held & 0xffff] = -1;
                t.held = -1;
                if (draining) for (auto &o : tiles) o.empties = 0;
            }
        }
        if (u->v_o && u->yumi_i) {
            t.busy = false;
            if (t.kind == 0) {
                takes++;
                const uint32_t r = take_reply_check(i, u->data_o);
                if (r < 0xfffffffeu) {
                    got++;
                    if (draining) for (auto &o : tiles) o.empties = 0;
                    if ((int)(r >> 16) != i) steals++;
                    t.held = (int)(r & 0xffffff); t.hold_for = (int)rn(12);
                } else t.empties++;
            }
        }
        if (t.resp) t.resp = false;
        if (u->mem_v_o && u->mem_ready_i) {
            if (t.mreq.v) FAIL("unit %d: a second memory request outstanding", i);
            t.mreq = { true, u->mem_op_o, u->mem_addr_o, u->mem_data_o, cycles + 1 + rn(max_delay) };
            if (t.mreq.addr >= MEMW) { FAIL("unit %d: address %x", i, t.mreq.addr); t.mreq.addr = 0; }
        }
    }
    // the memory, in random order
    int order[TILES];
    for (int i = 0; i < TILES; i++) order[i] = i;
    for (int i = TILES - 1; i > 0; i--) std::swap(order[i], order[rn(i + 1)]);
    for (int k = 0; k < TILES; k++) {
        Tile &t = tiles[order[k]];
        if (t.mreq.v && t.mreq.due <= cycles + 1) {   // answered at the next cycle's edge
            t.rdata = apply(order[k], t.mreq);
            t.resp = true;
            t.mreq.v = false;
        }
    }
    for (int i = 0; i < TILES; i++) { tiles[i].u->clk_i = 1; tiles[i].u->eval(); }
    cycles++;
}

// Exact mode: one request on tile me, run to its reply.
static uint32_t one(int me, bool w, uint8_t a, uint32_t d) {
    Tile &t = tiles[me];
    Vkoibl_sched_c *u = t.u;
    bool sent = false;
    for (int guard = 0; guard < 100000; guard++) {
        u->clk_i = 0;
        u->v_i = !sent; u->w_i = w; u->addr_i = a; u->data_i = d;
        tile_cycle_inputs(me);
        u->yumi_i = 1;
        u->eval();
        const bool accepted = !sent && u->ready_o;
        const bool done = u->v_o;
        const uint32_t r = u->data_o;
        if (t.resp) t.resp = false;
        if (u->mem_v_o && u->mem_ready_i) {
            t.mreq = { true, u->mem_op_o, u->mem_addr_o, u->mem_data_o, 0 };
            t.rdata = apply(me, t.mreq);
            t.resp = true;
            t.mreq.v = false;
        }
        u->clk_i = 1; u->eval(); cycles++;
        if (accepted) sent = true;
        if (done && sent && !accepted) { u->v_i = 0; return r; }
    }
    FAIL("unit %d: no reply", me);
    return 0;
}

static void setup(int me) {
    const uint32_t cfg[][2] = { { 8, BASE }, { 9, STRIDE }, { 10, W }, { 11, (uint32_t)(ALLOW + me * TILES * W) },
                                { 12, SUM }, { 13, DONE }, { 14, (uint32_t)N }, { 15, (uint32_t)me }, { 16, TILES } };
    for (auto &c : cfg) one(me, true, (uint8_t)c[0], c[1]);
    for (auto &c : cfg) if (one(me, false, (uint8_t)c[0], 0) != c[1]) FAIL("unit %d: config %u reads back wrong", me, c[0]);
}

static void layout() {
    std::fill(mem, mem + MEMW, 0u);
    N = 0;
    for (int t = 0; t < TILES; t++) {
        nstage[t] = 1 + (int)rn(W * 32);
        if (rn(8) == 0) nstage[t] = W * 32;
        N += nstage[t];
        for (int s = 0; s < nstage[t]; s++) {
            mem[ready_addr(t, s / 32)] |= 1u << (s % 32);
            for (int me = 0; me < TILES; me++)
                if (me == t || rn(3)) mem[allow_addr(me, t, s / 32)] |= 1u << (s % 32);
        }
    }
    mem[SUM] = (1u << TILES) - 1;
    for (auto &h : holder) for (int &x : h) x = -1;
}

static void run_exact(long n) {
    std::vector<uint32_t> held[TILES];
    for (long k = 0; k < n; k++) {
        const int me = (int)rn(TILES);
        const uint32_t c = rn(100);
        uint32_t before[MEMW];
        std::copy(mem, mem + MEMW, before);
        uint32_t want = 0, got_r;
        if (c < 45) {                                   // take
            std::vector<uint32_t> ref(mem, mem + MEMW);
            std::copy(before, before + MEMW, mem);
            want = ref_take(me);
            std::vector<uint32_t> after(mem, mem + MEMW);
            std::copy(before, before + MEMW, mem);
            got_r = one(me, false, 0, 0);
            if (got_r != want) FAIL("exact: take on %d: %x, reference %x", me, got_r, want);
            if (!std::equal(mem, mem + MEMW, after.begin())) FAIL("exact: memory after take on %d differs", me);
            if (got_r < 0xfffffffeu) { take_reply_check(me, got_r); held[me].push_back(got_r); }
        } else if (c < 80 && !held[me].empty()) {      // release one it holds
            const int i = (int)rn((uint32_t)held[me].size());
            const uint32_t s = held[me][i];
            held[me].erase(held[me].begin() + i);
            holder[s >> 16][s & 0xffff] = -1;
            const uint32_t x = s | (rn(2) ? 1u << 24 : 0);
            ref_release(me, x);
            std::vector<uint32_t> after(mem, mem + MEMW);
            std::copy(before, before + MEMW, mem);
            one(me, true, 1, x);
            if (!std::equal(mem, mem + MEMW, after.begin())) FAIL("exact: memory after release %x differs", x);
        } else {                                        // wake
            const int h = (int)rn(TILES);
            const uint32_t x = rn(nstage[h]) | (uint32_t)h << 16;
            ref_wake(x);
            std::vector<uint32_t> after(mem, mem + MEMW);
            std::copy(before, before + MEMW, mem);
            one(me, true, 2, x);
            if (!std::equal(mem, mem + MEMW, after.begin())) FAIL("exact: memory after wake %x differs", x);
        }
    }
    for (int me = 0; me < TILES; me++)                 // let go of everything
        for (uint32_t s : held[me]) { holder[s >> 16][s & 0xffff] = -1; one(me, true, 1, s); }
    // -2 once every stage has finished and nothing is ready: takes hand out
    // what is still ready (released without a rerun) and then answer -2
    const uint32_t d = mem[DONE];
    mem[DONE] = (uint32_t)N;
    for (int me = 0; me < TILES; me++) {
        uint32_t r = 0;
        for (int k = 0; k <= TILES * W * 32 && (r = one(me, false, 0, 0)) < 0xfffffffeu; k++) {
            holder[r >> 16][r & 0xffff] = -1;
            one(me, true, 1, r);
        }
        if (r != 0xfffffffeu) FAIL("exact: no -2 on %d with done == n (%x)", me, r);
    }
    mem[DONE] = d;
}

int main(int argc, char **argv) {
    const long n = argc > 1 ? atol(argv[1]) : 1000000;
    if (argc > 2) rng = strtoull(argv[2], 0, 0) | 1;
    Verilated::commandArgs(argc, argv);
    for (auto &t : tiles) {
        t.u = new Vkoibl_sched_c;
        t.u->reset_i = 1;
        for (int i = 0; i < 4; i++) { t.u->clk_i = 0; t.u->eval(); t.u->clk_i = 1; t.u->eval(); }
        t.u->reset_i = 0;
    }
    layout();
    for (int me = 0; me < TILES; me++) setup(me);
    run_exact(n / 10);
    const uint64_t exact_ops = n / 10;
    // concurrent, in rounds: a fresh layout each, then a drain
    exact = false;
    long left = n - n / 10;
    int rounds = 0;
    while (left > 0) {
        layout();
        for (int me = 0; me < TILES; me++) setup(me);
        exact = false; draining = false;
        max_delay = 1 + (int)rn(24); backpressure = (int)rn(2);
        const uint64_t until = ops + (uint64_t)std::min(left, 100000L);
        while (ops < until) cycle_concurrent();
        left -= 100000;
        draining = true;                               // drain: no wakes, no reruns; take until nothing anywhere
        for (auto &t : tiles) t.empties = 0;
        for (uint64_t g = 0; g < 2000000; g++) {
            bool quiet = true;
            for (auto &t : tiles) if (t.busy || t.held >= 0 || t.empties < 3 || t.mreq.v) quiet = false;
            if (quiet) break;
            cycle_concurrent();
            if (g == 2000000 - 1) {
                FAIL("round %d: the drain never went quiet", rounds);
                for (int i = 0; i < TILES; i++)
                    printf("  tile %d: busy %d kind %d held %x empties %d mreq %d\n", i, tiles[i].busy, tiles[i].kind, tiles[i].held, tiles[i].empties, tiles[i].mreq.v);
            }
        }
        for (int t = 0; t < TILES; t++)
            for (int w = 0; w < W; w++) {
                if (mem[ready_addr(t, w)]) FAIL("round %d: after the drain tile %d's ready word %d is %08x (a wake lost)", rounds, t, w, mem[ready_addr(t, w)]);
                if (mem[run_addr(t, w)]) FAIL("round %d: after the drain tile %d's running word %d is %08x", rounds, t, w, mem[run_addr(t, w)]);
            }
        rounds++;
    }
    uint32_t st[5] = { 0 };
    exact = true;
    for (int me = 0; me < TILES; me++) for (int k = 0; k < 5; k++) st[k] += one(me, false, (uint8_t)(24 + k), 0);
    printf("%s: %d units, %llu exact ops, %llu concurrent ops in %d rounds, %llu cycles; takes %llu (stages %llu, steals %llu); "
           "the units' last round: takes %u steals %u lost %u given back %u empty %u; %llu errors\n",
           errors ? "FAIL" : "PASS", TILES, (unsigned long long)exact_ops, (unsigned long long)ops, rounds, (unsigned long long)cycles,
           (unsigned long long)takes, (unsigned long long)got, (unsigned long long)steals, st[0], st[1], st[2], st[3], st[4],
           (unsigned long long)errors);
    for (auto &t : tiles) delete t.u;
    return errors ? 1 : 0;
}
