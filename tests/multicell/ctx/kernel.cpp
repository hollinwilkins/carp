// The hardware contexts (rtl/koibl_ctx, docs/research/r19-one-cycle-scheduling.md)
// on every tile of a group. Results: 32 words a tile at out (R_*).
//  1. Isolation: random programs (gen.py) alone, then eight at once.
//  2. The switch: two contexts that only yield; and one that has nobody to
//     yield to.
//  3. A pipeline of 4 stages in one tile, an item at a time, and by batches.
//  4. A stream from each tile to the next, credits back, while two other
//     contexts yield.
//  5. A token between two tiles: a remote lane's way to a waiting context.
#include "bsg_manycore.h"
#include "bsg_cuda_lite_barrier.h"
#define KCTX_IMPLEMENTATION
#include "koibl_ctx.h"
#include "ctx_results.h"

typedef void (*prog_t)(uint32_t *dram, uint32_t *local, uint32_t *dump, uint32_t ctx);
extern "C" prog_t progs[];
#define STK 288
static char stacks[7][STK] __attribute__((aligned(8)));
static uint32_t *R;
static void spawn(int c, void (*fn)(void *), void *arg) { kctx_spawn(c, fn, arg, stacks[c - 1] + STK); }
// ctx 0's lane 7 counts the contexts that are done
#define DONE 7
static void done(void) { kctx_add(kctx_id(0, DONE), 1); }
static void join(int n) { kctx_open(kctx_id(0, DONE), n, 0); }
static void wait_done(void) { kctx_wait(kctx_any(DONE)); }

// ---- 1
static uint32_t local_[8][16];
static uint32_t *dram_, *dump_;
static prog_t *set_;
static void run_prog(void *c_) {
    int c = (int)c_;
    set_[c](dram_ + 16 * c, local_[c], dump_ + DUMP * c, kctx_self() << 19);
    if (c) done();
}
static void init_mem(void) {
    for (int c = 0; c < 8; c++)
        for (int i = 0; i < 16; i++) {
            local_[c][i] = 0x3f800000 + 77777 * i * (c + 1);
            dram_[16 * c + i] = 0x40000000 + 55555 * i * (c + 3);
        }
    bsg_fence();
}
static uint32_t isolation(int set, uint32_t *mem) {
    dram_ = mem; set_ = progs + 8 * set;
    uint32_t *a = mem + 128, *b = a + 8 * DUMP, bad = 0;
    for (int l = 0; l < 64; l++) kctx_open(l, 1, 1);
    init_mem(); dump_ = a;
    for (int c = 0; c < 8; c++) {          // alone, in context 0
        set_[c](dram_ + 16 * c, local_[c], a + DUMP * c, 0);
    }
    bsg_fence();
    uint32_t keep = 0;                     // what they left in memory
    for (int i = 0; i < 128; i++) keep = keep * 31 + dram_[i] + 7 * local_[i / 16][i % 16];
    init_mem(); dump_ = b;
    join(7);
    uint32_t s0 = kctx_switches();
    for (int c = 1; c < 8; c++) spawn(c, run_prog, (void *)c);
    run_prog((void *)0);
    wait_done();
    R[R_ISO_SWITCHES] += kctx_switches() - s0;
    bsg_fence();
    uint32_t now = 0;
    for (int i = 0; i < 128; i++) now = now * 31 + dram_[i] + 7 * local_[i / 16][i % 16];
    for (int i = 0; i < 8 * DUMP; i++)
        if (a[i] != b[i]) {
            if (!bad) { R[R_ISO_AT] = set << 16 | i; R[R_ISO_A] = a[i]; R[R_ISO_B] = b[i]; }
            bad++;
        }
    if (now != keep) bad += 1000;
    return bad;
}

// ---- 2
#define Y8 kctx_wait(0); kctx_wait(0); kctx_wait(0); kctx_wait(0); kctx_wait(0); kctx_wait(0); kctx_wait(0); kctx_wait(0);
static void __attribute__((noinline, aligned(32))) yields(int n) { for (; n; n--) { Y8 Y8 Y8 Y8 } }
static void yielder(void *n) { yields((int)n); done(); }

// ---- 3: stage k (context k) takes from lane 0, gives to stage k + 1.
// Lane 0: items here; lane 1: free slots downstream. Context 0 is the sink.
#define CAP 8
static uint32_t ring[4][CAP];              // stage k's input; k's producer is k + 1
struct chain { int b, n; };
static chain ch;
template <int B> static void chain_src(void *) {
    uint32_t w = 0;
    for (int i = 0; i < ch.n; i += B) {
        kctx_wait(kctx_any(1));
        for (int j = 0; j < B; j++) ring[2][w++ % CAP] = i + j;
        kctx_take(1, B);
        kctx_add(kctx_id(2, 0), B);
    }
    done();
}
template <int B> static void chain_mid(void *k_) {
    int k = (int)k_;
    uint32_t r = 0, *in = ring[k], *o = ring[k - 1];
    for (int i = 0; i < ch.n; i += B) {
        kctx_wait(kctx_all(0) | kctx_all(1));
        for (int j = 0; j < B; j++, r++) o[r % CAP] = in[r % CAP] + 1;
        kctx_take(0, B); kctx_take(1, B);
        kctx_add(kctx_id(k - 1, 0), B);
        kctx_add(kctx_id(k + 1, 1), B);
    }
    done();
}
template <int B> static uint32_t chain_run(int n, uint32_t *cycles, uint32_t *switches) {
    ch.n = n;
    for (int k = 0; k < 3; k++) kctx_open(kctx_id(k, 0), B, 1);
    for (int k = 1; k < 4; k++) { kctx_open(kctx_id(k, 1), B, 0); kctx_add(kctx_id(k, 1), CAP); }
    join(3);
    uint32_t t = kctx_cycles(), s = kctx_switches(), bad = 0, r = 0;
    spawn(1, chain_mid<B>, (void *)1); spawn(2, chain_mid<B>, (void *)2); spawn(3, chain_src<B>, 0);
    for (int i = 0; i < n; i += B) {
        kctx_wait(kctx_any(0));
        for (int j = 0; j < B; j++, r++) if (ring[0][r % CAP] != r + 2) bad++;
        kctx_take(0, B);
        kctx_add(kctx_id(1, 1), B);
    }
    *cycles = kctx_cycles() - t; *switches = kctx_switches() - s;
    wait_done();
    return bad;
}

// ---- 4: context 1 consumes from the tile before, context 2 sends to the
// next; a ring in the consumer's DMEM, so data and then the count arrive in
// order (the same way through the mesh).
#define SCAP 16
#define SB 4
static uint32_t sring[SCAP];
static int nx, ny, px, py, me_;
static uint32_t sbad, sgot;
static void sender(void *n_) {
    int n = (int)n_;
    volatile uint32_t *ring_ = (volatile uint32_t *)bsg_remote_ptr(nx, ny, sring), *lane = kctx_remote_lane(nx, ny, kctx_id(1, 0));
    uint32_t w = 0;
    while (w < (uint32_t)n) {
        kctx_wait(kctx_any(0));
        uint32_t k = (uint32_t)n - w < SB ? (uint32_t)n - w : SB;
        for (uint32_t j = 0; j < k; j++, w++) ring_[w % SCAP] = w * 3 + me_;
        *lane = k;
        kctx_take(0, k);
    }
    *lane = KCTX_CLOSE;
    done();
}
static void receiver(void *from_) {
    uint32_t r = 0, from = (uint32_t)from_;
    volatile uint32_t *lane = kctx_remote_lane(px, py, kctx_id(2, 0));
    for (;;) {
        kctx_wait(kctx_any(0));
        uint32_t c = kctx_count(0), k = c & 0xffff;
        if (!k) { if (c >> 31) break; continue; }
        if (k > SB) k = SB;
        for (uint32_t j = 0; j < k; j++, r++) if (((volatile uint32_t *)sring)[r % SCAP] != r * 3 + from) sbad++;
        kctx_take(0, k);
        *lane = k;
    }
    sgot = r;
    done();
}

// ---- 5: tile 0 and tile 1; lane 0 of context 1 holds the token
static void token(void *n_) {
    volatile uint32_t *other = kctx_remote_lane(me_ ^ 1, 0, kctx_id(1, 0));
    for (int i = (int)n_; i; i--) {
        if (me_ == 0) *other = 1;
        kctx_wait(kctx_any(0));
        kctx_take(0, 1);
        if (me_ == 1) *other = 1;
    }
    done();
}

extern "C" __attribute__((noinline))
int kernel_ctx(uint32_t *out, uint32_t *mem, int sets, int items) {
    kctx_init();
    bsg_barrier_hw_tile_group_init();
    me_ = __bsg_id;
    const int nt = bsg_tiles_X * bsg_tiles_Y;
    R = out + RESULTS * me_;
    mem += MEM_WORDS * me_;
    for (int i = 0; i < RESULTS; i++) R[i] = 0;
    for (int l = 0; l < 64; l++) kctx_open(l, 1, 0);
    int nxt = (me_ + 1) % nt, prv = (me_ + nt - 1) % nt;
    nx = nxt % bsg_tiles_X; ny = nxt / bsg_tiles_X; px = prv % bsg_tiles_X; py = prv / bsg_tiles_X;

    for (int s = 0; s < sets; s++) R[R_ISO_BAD] += isolation(s, mem);
    for (int l = 0; l < 64; l++) kctx_open(l, 1, 0);

    // 2: 32 x 16 yields each; warm the I-cache first
    for (int k = 0; k < 2; k++) {
        join(1);
        spawn(1, yielder, (void *)16);
        kctx_wait(0);
        uint32_t t = kctx_cycles(), s = kctx_switches();
        yields(16);
        R[R_YIELD_CYC] = kctx_cycles() - t; R[R_YIELD_SW] = kctx_switches() - s;
        wait_done();
    }
    uint32_t t = kctx_cycles();
    yields(16);
    R[R_SELF_CYC] = kctx_cycles() - t;

    // 3
    R[R_CHAIN_BAD] += chain_run<1>(items, &R[R_CHAIN1_CYC], &R[R_CHAIN1_SW]);
    R[R_CHAIN_BAD] += chain_run<4>(items, &R[R_CHAIN4_CYC], &R[R_CHAIN4_SW]);

    // 4
    join(4);
    kctx_open(kctx_id(1, 0), SB, 1); kctx_open(kctx_id(2, 0), SB, 0);
    bsg_fence();
    bsg_barrier_hw_tile_group_sync();
    *kctx_remote_lane(px, py, kctx_id(2, 0)) = SCAP;    // our ring's slots, to who sends to us
    int n = items + 3;                                  // a partial batch at the end
    t = kctx_cycles(); uint32_t idle = kctx_idle();
    spawn(1, receiver, (void *)prv); spawn(2, sender, (void *)n);
    spawn(3, yielder, (void *)4); spawn(4, yielder, (void *)4);
    wait_done();
    R[R_STREAM_CYC] = kctx_cycles() - t; R[R_STREAM_IDLE] = kctx_idle() - idle;
    R[R_STREAM_BAD] = sbad + (sgot != (uint32_t)n ? 1000 : 0);

    // 5
    join(1);
    kctx_open(kctx_id(1, 0), 1, 0);
    bsg_fence();
    bsg_barrier_hw_tile_group_sync();
    if (me_ < 2) {
        t = kctx_cycles();
        spawn(1, token, (void *)64);
        wait_done();
        R[R_TOKEN_CYC] = kctx_cycles() - t;
    }
    // a remote read of a lane
    kctx_open(kctx_id(7, 7), 1, 0);
    kctx_add(kctx_id(7, 7), 100 + me_);
    bsg_barrier_hw_tile_group_sync();
    R[R_LANE_READ] = *kctx_remote_lane(nx, ny, kctx_id(7, 7)) - nxt;
    R[R_DONE] = 0x600d;
    bsg_fence();
    bsg_barrier_hw_tile_group_sync();
    return 0;
}
