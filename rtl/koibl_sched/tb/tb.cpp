// Checks koibl_sched_unit against its C model (koibl_hw_op in koibl/koibl.h):
// directed cases, then random ops (default 10^6; argv[1]) with random gaps
// and random back-pressure on the reply. Each accepted request is applied to
// the model at once; its reply is checked when the unit's reply is taken.
#include "Vkoibl_sched_unit.h"
#include "verilated.h"
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>

extern "C" {
struct koibl_hw_unit;
koibl_hw_unit *tb_model_new(int max);
uint32_t tb_model_op(koibl_hw_unit *u, int store, uint32_t addr, uint32_t data);
}

#ifndef STAGES
#define STAGES 64
#endif

static Vkoibl_sched_unit *top;
static koibl_hw_unit *model;
static std::deque<uint32_t> want;
static uint64_t rng = 0x9e3779b97f4a7c15ull, cycles, checked, errors;

static uint64_t rnd() { rng ^= rng >> 12; rng ^= rng << 25; rng ^= rng >> 27; return rng * 0x2545f4914f6cdd1dull; }
static uint32_t rn(uint32_t n) { return (uint32_t)(rnd() % n); }

// One cycle: present (v, w, addr, data) and yumi; returns whether the request went in.
static bool cycle(bool v, bool w, uint32_t addr, uint32_t data, bool yumi) {
    top->clk_i = 0;
    top->v_i = v; top->w_i = w; top->addr_i = addr; top->data_i = data;
    yumi = yumi && top->v_o;
    top->yumi_i = yumi;
    top->eval();
    if (yumi) {
        if (want.empty()) { printf("FAIL: a reply nobody asked for (%08x)\n", top->data_o); errors++; }
        else {
            if (top->data_o != want.front()) {
                if (errors < 20) printf("FAIL cycle %llu: reply %08x, model %08x\n", (unsigned long long)cycles, top->data_o, want.front());
                errors++;
            }
            want.pop_front();
            checked++;
        }
    }
    const bool go = v && top->ready_o;
    if (go) want.push_back(tb_model_op(model, w, addr, data));
    top->clk_i = 1;
    top->eval();
    cycles++;
    return go;
}

// A request, waited in, and its reply taken at once (directed cases).
static uint32_t op(bool w, uint32_t addr, uint32_t data) {
    while (!cycle(true, w, addr, data, true)) {}
    const uint32_t m = want.back();
    while (!want.empty()) cycle(false, 0, 0, 0, true);
    return m;
}
static void expect(const char *what, uint32_t got, uint32_t exp) {
    if (got != exp) { printf("FAIL %s: %08x, expected %08x\n", what, got, exp); errors++; }
}

static void directed() {
    expect("take after reset (n = 0: all finished)", op(0, 0, 0), 0xfffffffeu);
    op(1, 3, 3);                                          // setup: 3 stages
    expect("n", op(0, 9, 0), 3);
    expect("ready", op(0, 64, 0), 7);
    expect("take 0", op(0, 0, 0), 0);
    expect("take 1", op(0, 0, 0), 1);
    expect("take 2", op(0, 0, 0), 2);
    expect("take none", op(0, 0, 0), 0xffffffffu);
    op(1, 1, 1 | 1u << 16);                               // release 1, rerun
    expect("take rerun", op(0, 0, 0), 1);
    op(1, 2, 0 | 2u << 16);                               // wake 0..2
    expect("ready after wake", op(0, 64, 0), 7);
    op(1, 2, 2 | 1u << 16);                               // lo > hi: none
    op(1, 32, 0xfffffff0u);                                // wake bits at or above n: none
    expect("ready, n caps", op(0, 64, 0), 7);
    op(1, 1, 60 | 1u << 16);                              // rerun of a stage at or above n: no bit
    expect("ready, n caps a rerun", op(0, 64, 0), 7);
    for (int i = 0; i < 3; i++) op(1, 1, (uint32_t)i | 1u << 17);   // three stages finish
    expect("done", op(0, 8, 0), 3);
    expect("take when all finished", op(0, 0, 0), 0xfffffffeu);
    expect("stat takes", op(0, 4, 0), 4);
    expect("stat empty", op(0, 5, 0), 1);
    expect("stat wakes", op(0, 6, 0), 3);
    expect("stat reruns", op(0, 7, 0), 1);
    op(1, 3, STAGES + 100);                               // setup caps n at the unit's size
    expect("n capped", op(0, 9, 0), STAGES);
    expect("ready high word", op(0, 64 + STAGES / 32 - 1, 0), 0xffffffffu);
    expect("take lowest", op(0, 0, 0), 0);
    expect("other address", op(0, 200, 0), 0);
}

static void random_ops(long n) {
    int gap = 0;
    for (long k = 0; k < n;) {
        const bool yumi = rn(8) != 0;                     // the reply is held now and then
        if (gap > 0) { gap--; cycle(false, rn(2), rn(256), (uint32_t)rnd(), yumi); continue; }
        uint32_t addr, data = (uint32_t)rnd();
        bool w;
        const uint32_t c = rn(100), lim = STAGES + 4;
        if (c < 30) { w = 0; addr = 0; }
        else if (c < 52) { w = 1; addr = 1; data = rn(lim) | (rn(4) ? 1u << 16 : 0) | (rn(16) == 0 ? 1u << 17 : 0) | (rn(8) == 0 ? (uint32_t)rnd() << 18 : 0); }
        else if (c < 60) { w = 1; addr = 2; const uint32_t lo = rn(lim), hi = rn(4) ? lo + rn(8) : rn(lim); data = lo | hi << 16; }
        else if (c < 70) { w = 1; addr = 32 + rn(STAGES / 32 + 1); data = (uint32_t)(rnd() & rnd()); }
        else if (c < 72) { w = 1; addr = 3; data = rn(4) ? rn(lim) : (uint32_t)rnd(); }
        else if (c < 94) { w = 0; addr = rn(3) ? (rn(2) ? 4 + rn(6) : 64 + rn(STAGES / 32 + 1)) : 0; }
        else { w = rn(2); addr = rn(256); }
        if (cycle(true, w, addr, data, yumi)) { k++; if (rn(4) == 0) gap = (int)rn(3); }
    }
    while (!want.empty()) cycle(false, 0, 0, 0, true);
}

int main(int argc, char **argv) {
    const long n = argc > 1 ? atol(argv[1]) : 1000000;
    if (argc > 2) rng = strtoull(argv[2], 0, 0) | 1;
    Verilated::commandArgs(argc, argv);
    top = new Vkoibl_sched_unit;
    model = tb_model_new(STAGES);
    top->reset_i = 1;
    for (int i = 0; i < 4; i++) { top->clk_i = 0; top->eval(); top->clk_i = 1; top->eval(); }
    top->reset_i = 0;
    directed();
    random_ops(n);
    printf("%s: stages %d, %llu replies checked over %llu cycles, %llu errors\n", errors ? "FAIL" : "PASS",
           STAGES, (unsigned long long)checked, (unsigned long long)cycles, (unsigned long long)errors);
    delete top;
    return errors ? 1 : 0;
}
