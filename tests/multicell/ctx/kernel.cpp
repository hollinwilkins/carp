// The hardware contexts (rtl/koibl_ctx, docs/research/r19-one-cycle-scheduling.md)
// on every tile of a group. Results: 32 words a tile at out (R_*).
//  1. Isolation: random programs (gen.py) alone, then eight at once.
//  2. The switch: two contexts that only yield; and one that has nobody to
//     yield to.
//  3. A pipeline of 4 stages in one tile, an item at a time, and by batches.
//  4. A stream from each tile to the next, credits back, while two other
//     contexts yield.
//  5. A token between two tiles: a remote lane's way to a waiting context.
//  6. Stealing: three stages a tile, tile 0 with 8 times the work, without
//     thieves and with. Every item once and in order, and no step on a tile
//     outside its stage's rectangle.
//  7. Order: one stage of tile 0 that three tiles ask for without a pause.
//     Each step must see the DRAM the step before wrote, on whatever tile.
#include "bsg_manycore.h"
#include "bsg_cuda_lite_barrier.h"
#include "bsg_manycore_atomic.h"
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

// ---- 6: on each tile a source (context 4) feeds three workers (1 to 3)
// through rings here; each sends to a ring of the next tile's sink (5).
// A worker's lane 0: items; 1: free slots at the sink. The source's lane
// k - 1: free slots of worker k; the sink's: items of worker k.
// A worker also keeps a hash of its steps in DRAM, written last, behind
// LOGS stores that miss in the same cache bank: the next step, wherever it
// runs, must see it (the thief's fence, and the home's settled bit).
#define LOGS 8
#define BANK 128                           // words from a line to the next of its bank (8 banks, 64-byte lines)
#define STEAL_DRAM 0x10000                 // bytes a tile: 4 x 16 KB
#ifndef WORK
#define WORK 40
#endif
#define WB 4
#define WCAP 8
struct worker { uint32_t r, n, busy, bad, who, lost; uint32_t in[WCAP]; };
struct steal_mem { worker w[3]; uint32_t sink[3][WCAP]; };
static_assert(sizeof(steal_mem) <= sizeof local_, "");
#define SM ((steal_mem *)local_)
static uint32_t heavy;                     // items a worker of tile 0 gets
static uint32_t st_steps, st_asks, st_bad;
static uint32_t *st_dram;                  // a tile's STEAL_DRAM, tile 0's first
static uint32_t *st_left;                  // DRAM: tiles that are not done
static uint32_t n_of(int tile) { return tile ? heavy / 8 : heavy; }
static uint32_t work(uint32_t v) { for (int i = 0; i < WORK; i++) { v = v * 1664525 + 1013904223; __asm__ volatile("" : "+r"(v)); } return v; }
// One step of worker k of tile (x, y): there (off 0), or on a thief. 0: a
// thief got one that is at its end, and gave it back.
static int __attribute__((noinline)) wstep(int k, uint32_t off, int x, int y) {
    volatile worker *p = (volatile worker *)((uint32_t)&SM->w[k - 1] + off);
    int h = y * bsg_tiles_X + x;
    volatile uint32_t *d = st_dram + (h * STEAL_DRAM + k * 0x4040) / 4;
    uint32_t hash = *d, r = p->r;             // the hash first: the least time for the last step's store
    if (off && r == p->n) { kctx_fence(); kctx_give_back(x, y, k, 1); return 0; }   // closed: the end is the home's
    if (p->busy) p->bad++;
    p->busy = 1;
    int s = (h + 1) % (bsg_tiles_X * bsg_tiles_Y), sx = s % bsg_tiles_X, sy = s / bsg_tiles_X;
    volatile uint32_t *o = (volatile uint32_t *)bsg_remote_ptr(sx, sy, SM->sink[k - 1]);
    uint32_t v[WB];
    for (int j = 0; j < WB; j++) v[j] = p->in[(r + j) % WCAP];
    for (int j = 0; j < WB; j++) v[j] = work(v[j]);
    for (int j = 0; j < WB; j++) o[(r + j) % WCAP] = v[j];
    hash = hash * 3 + r;
#if LOGS
    for (int j = 1; j <= LOGS; j++) d[((j + r / WB * LOGS) % 31 + 1) * BANK] = r;
#endif
    *d = hash;
    p->who |= 1u << me_;
    if (off) p->lost++;
    p->busy = 0;
    p->r = r + WB;
    *kctx_remote_lane(sx, sy, kctx_id(5, k - 1)) = WB;
    if (off) {
#ifndef NO_FENCE
        kctx_fence();
#endif
        *kctx_remote_lane(x, y, kctx_id(4, k - 1)) = WB;
        *kctx_remote_lane(x, y, kctx_id(k, 0)) = 0xffff & -WB;
        *kctx_remote_lane(x, y, kctx_id(k, 1)) = 0xffff & -WB;
        kctx_give_back(x, y, k, 0);
    } else {
        kctx_add(kctx_id(4, k - 1), WB);
        kctx_take(0, WB); kctx_take(1, WB);
    }
    return 1;
}
static void worker_main(void *k_) {
    int k = (int)k_;
    for (;;) {
        kctx_wait(kctx_all(0) | kctx_all(1) | KCTX_LEND);
        if (!(kctx_count(0) & 0xffff)) break;       // closed and empty
        wstep(k, 0, __bsg_x, __bsg_y);
    }
    done();
}
static uint32_t item(int tile, int k, uint32_t i) { return i * 77 + tile * 1000003 + k; }
static void source(void *) {
    uint32_t w[3] = { 0, 0, 0 }, n = n_of(me_);
    for (int left = 3; left;) {
        kctx_wait((w[0] < n) | (w[1] < n) << 1 | (w[2] < n) << 2);
#define FEED(k) if (w[k] < n && (kctx_count(k) & 0xffff) >= WB) { \
            for (int j = 0; j < WB; j++) SM->w[k].in[(w[k] + j) % WCAP] = item(me_, k, w[k] + j); \
            w[k] += WB; kctx_take(k, WB); kctx_add(kctx_id(k + 1, 0), WB); \
            if (w[k] == n) { kctx_close(kctx_id(k + 1, 0)); left--; } }
        FEED(0) FEED(1) FEED(2)
    }
    done();
}
static void sink(void *) {
    int from = (me_ + bsg_tiles_X * bsg_tiles_Y - 1) % (bsg_tiles_X * bsg_tiles_Y);
    uint32_t r[3] = { 0, 0, 0 }, n = n_of(from), bad = 0, c = work(0), a = work(1) - c;   // work(v) = a v + c
    while (r[0] < n || r[1] < n || r[2] < n) {
        kctx_wait(7);
#define DRAIN(k) if ((kctx_count(k) & 0xffff) >= WB) { \
            for (int j = 0; j < WB; j++) if (((volatile uint32_t *)SM->sink[k])[(r[k] + j) % WCAP] != a * item(from, k, r[k] + j) + c) bad++; \
            r[k] += WB; kctx_take(k, WB); *kctx_remote_lane(px, py, kctx_id(k + 1, 1)) = WB; }
        DRAIN(0) DRAIN(1) DRAIN(2)
    }
    st_bad = bad;
    done();
}
static void thief(void *) {
    const int nt = bsg_tiles_X * bsg_tiles_Y;
    int v = (me_ + 1) % nt; uint32_t delay = 0, miss = 0;
    for (;;) {
        kctx_wait_idle(delay);
        int x = v % bsg_tiles_X, y = v / bsg_tiles_X;
        uint32_t g = kctx_steal(x, y);
        st_asks++;
        if (g & KCTX_GOT) { st_steps += wstep(g & 7, kctx_home(x, y), x, y); delay = miss = 0; continue; }
        v = (v + 1) % nt; if (v == me_) v = (v + 1) % nt;
        if (++miss % (nt - 1) == 0) {
            if (!*(volatile uint32_t *)st_left) break;
            if (delay < 256) delay += 32;
        }
    }
    done();
}
static uint32_t steal_run(int thieves, uint32_t *left) {
    const int nt = bsg_tiles_X * bsg_tiles_Y;
    for (int l = 0; l < 64; l++) kctx_open(l, 1, 0);
    join(5);
    st_steps = st_asks = st_bad = 0; st_left = left;
    int cx = __bsg_grp_org_x, cy = __bsg_grp_org_y, ax = cx + __bsg_x, ay = cy + __bsg_y;
    kctx_share(1, cx, cy, cx + bsg_tiles_X - 1, cy + bsg_tiles_Y - 1);   // any tile of the group
    kctx_share(2, ax, cy, ax, cy + bsg_tiles_Y - 1);                    // my column
    kctx_share(3, cx, ay, cx + bsg_tiles_X - 1, ay);                    // my row
    for (int k = 1; k < 4; k++) {
        worker *w = &SM->w[k - 1];
        st_dram[(me_ * STEAL_DRAM + k * 0x4040) / 4] = 0;
        w->r = w->busy = w->bad = w->who = w->lost = 0; w->n = n_of(me_);
        kctx_open(kctx_id(k, 0), WB, 1); kctx_open(kctx_id(k, 1), WB, 0); kctx_add(kctx_id(k, 1), WCAP);
        kctx_open(kctx_id(4, k - 1), WB, 0); kctx_add(kctx_id(4, k - 1), WCAP);
        kctx_open(kctx_id(5, k - 1), WB, 1);
    }
    if (!me_) *left = nt;
    bsg_fence();
    bsg_barrier_hw_tile_group_sync();
    uint32_t t = kctx_cycles();
    spawn(5, sink, 0); spawn(4, source, 0);
    for (int k = 1; k < 4; k++) spawn(k, worker_main, (void *)k);
    if (thieves) spawn(7, thief, 0);
    wait_done();
    bsg_amoadd((int *)left, -1);
    if (thieves) { kctx_threshold(kctx_id(0, DONE), 6, 0); wait_done(); }   // the thief stops when every tile is done
    else while (*(volatile uint32_t *)left) ;
    t = kctx_cycles() - t;
    const uint32_t col = (1u << __bsg_x) * 0x5, row = 0x3u << 2 * __bsg_y;    // TX = TY = 2
    for (int k = 1; k < 4; k++) {
        worker *w = &SM->w[k - 1];
        if (w->r != w->n || w->busy || w->bad) st_bad += 1000;
        uint32_t hash = 0;
        for (uint32_t r = 0; r < w->n; r += WB) hash = hash * 3 + r;
        if (st_dram[(me_ * STEAL_DRAM + k * 0x4040) / 4] != hash) st_bad += 10000;
        if (w->who & ~(k == 1 ? 15u : (k == 2 ? col : row))) st_bad += 100000;
        if (thieves) { R[R_ST_LOST] += w->lost; R[R_ST_WHO] |= w->who << 8 * (k - 1); }
        kctx_unshare(k);
    }
    R[R_ST_BAD] += st_bad;
    if (thieves) { R[R_ST_STEPS] = st_steps; R[R_ST_ASKS] = st_asks; }
    return t;
}

// ---- 7: context 2 of tile 0 is the stage: its step reads the last step's
// number from DRAM, keeps the bank busy, then writes its own number.
// Context 1 keeps the tile busy after each step at home, while thieves ask.
struct ord_mem { uint32_t seq, n, bad, stop; };
#define OM ((ord_mem *)local_)
static uint32_t ord_step(uint32_t off) {
    volatile ord_mem *p = (volatile ord_mem *)((uint32_t)OM + off);
    volatile uint32_t *d = st_dram;
    uint32_t got = *d, seq = p->seq;
    if (seq == p->n) return 1;
    if (got != seq) p->bad++;
    // Hold up the store: 0 to 15 misses in front of it, in more lines than the
    // bank holds. Enough to fill the bank's queue, and few enough for the
    // store to leave the tile, or the way back waits behind it.
    const uint32_t m = seq * 7 % 16;
    volatile uint32_t *log = d + BANK + seq * 16 % 1000 * BANK;
    if (off) {                              // loads that nobody waits for
#define MISS(i, reg) if (m > i) __asm__ volatile("flw " #reg ", 0(%0)" :: "r"(log + i * BANK) : #reg);
        MISS(0, ft0) MISS(1, ft1) MISS(2, ft2) MISS(3, ft3) MISS(4, ft4) MISS(5, ft5) MISS(6, ft6) MISS(7, ft7)
        MISS(8, fa0) MISS(9, fa1) MISS(10, fa2) MISS(11, fa3) MISS(12, fa4) MISS(13, fa5) MISS(14, fa6)
    } else                                  // the home would wait for a load before its switch
        for (uint32_t j = 0; j < m; j++) log[j * BANK] = seq;
    *d = seq + 1;
    p->seq = seq + 1;
    return 0;
}
static void ord_home(void *) {
    for (;;) {
        kctx_wait(kctx_any(0) | KCTX_LEND);         // threshold 0: always ready
        if (ord_step(0)) break;
        kctx_add(kctx_id(1, 0), 1);
    }
    for (int t = 1; t < 4; t++) *(volatile uint32_t *)bsg_remote_ptr(t % 2, t / 2, &OM->stop) = 1;
    kctx_close(kctx_id(1, 0));
    done();
}
static void ord_busy(void *) {
    for (;;) {
        kctx_wait(kctx_any(0));
        uint32_t c = kctx_count(0);
        if (!(c & 0xffff)) break;
        kctx_take(0, 1);
        for (int i = 0; i < 60; i++) __asm__ volatile("nop");
    }
    done();
}
// bank: another column's cache bank, so the store to DRAM and the way back to
// tile 0 part early, and the one can be held up without the other.
static void order(int n, int bank) {
    uint32_t *const dram = st_dram;
    st_dram += 8 * bank;                    // 8-word lines on the board, 16 here
    volatile ord_mem *p = OM;
    p->seq = p->bad = p->stop = 0; p->n = n;
    if (!me_) {
        *st_dram = 0;
        join(2);
        kctx_open(kctx_id(1, 0), 1, 1); kctx_open(kctx_id(2, 0), 0, 0);
        kctx_share(2, __bsg_grp_org_x, __bsg_grp_org_y, __bsg_grp_org_x + 1, __bsg_grp_org_y + 1);
    }
    bsg_fence();
    bsg_barrier_hw_tile_group_sync();
    if (!me_) {
        spawn(1, ord_busy, 0); spawn(2, ord_home, 0);
        wait_done();
        kctx_unshare(2);
        R[R_ORD_BAD] += p->bad;
    } else while (!p->stop) {
        uint32_t g = kctx_steal(0, 0);
        if (!(g & KCTX_GOT)) continue;
        uint32_t end = ord_step(kctx_home(0, 0));
#ifndef NO_FENCE
        kctx_fence();
#endif
        kctx_give_back(0, 0, g & 7, end);
        R[R_ORD_STOLEN] += !end;
    }
    st_dram = dram;
    bsg_fence();
    bsg_barrier_hw_tile_group_sync();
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
    // 6
    heavy = items & ~31;
    static_assert(bsg_tiles_X == 2 && bsg_tiles_Y == 2, "");
    uint32_t *left = mem - MEM_WORDS * me_ + MEM_WORDS * nt;
    st_dram = (uint32_t *)(((uint32_t)left + 64 + 255) & ~255);
    R[R_ST_CYC] = steal_run(0, left);
    bsg_fence();
    bsg_barrier_hw_tile_group_sync();
    R[R_ST_CYC_STEAL] = steal_run(1, left);
    bsg_fence();
    bsg_barrier_hw_tile_group_sync();

    for (int b = 0; b < 16; b++) order(items, b);       // 7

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
