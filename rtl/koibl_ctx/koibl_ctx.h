// Tile-side access to the hardware contexts and lanes (koibl_ctx_unit.sv;
// docs/research/r19-one-cycle-scheduling.md, design D).
#pragma once
#include <stdint.h>
#define KCTX_CTXS 8
#define KCTX_LANES 8
#define KCTX__S(x) #x
#define KCTX_CSRW(csr, v) __asm__ volatile("csrw " KCTX__S(csr) ", %0" :: "rK"(v) : "memory")
#define KCTX_CSRR(csr) ({ uint32_t v_; __asm__ volatile("csrr %0, " KCTX__S(csr) : "=r"(v_) :: "memory"); v_; })
// lane numbers in take/count are constants 0..7 (they are in the CSR's address)
#define KCTX__LANE(op, k, ...) do { switch (k) { \
    case 0: op(0x7c0, ##__VA_ARGS__); break; case 1: op(0x7c1, ##__VA_ARGS__); break; \
    case 2: op(0x7c2, ##__VA_ARGS__); break; case 3: op(0x7c3, ##__VA_ARGS__); break; \
    case 4: op(0x7c4, ##__VA_ARGS__); break; case 5: op(0x7c5, ##__VA_ARGS__); break; \
    case 6: op(0x7c6, ##__VA_ARGS__); break; case 7: op(0x7c7, ##__VA_ARGS__); break; } } while (0)

#define kctx_id(ctx, lane) ((ctx) << 3 | (lane))
#define kctx_any(lane) (1u << (lane))
#define kctx_all(lane) (256u << (lane))
#define KCTX_CLOSE (1u << 31)

// Wait until the lanes in mask are ready, running other contexts meanwhile.
// mask 0 yields. This is the context switch.
static inline __attribute__((always_inline)) void kctx_wait(uint32_t mask) { KCTX_CSRW(0x7d0, mask); }
static inline __attribute__((always_inline)) uint32_t kctx_self(void) { return KCTX_CSRR(0x7d1) & 0xffff; }
// The wait of a context that steals: ready once no other context of this
// tile has been for about cycles (0 to 1020).
static inline __attribute__((always_inline)) void kctx_wait_idle(uint32_t cycles) { KCTX_CSRW(0x7d0, 1u << 17 | (cycles >> 2) << 18); }
static inline uint32_t kctx_cycles(void) { return KCTX_CSRR(0x7d4); }
static inline uint32_t kctx_idle(void) { return KCTX_CSRR(0x7d5); }
static inline uint32_t kctx_switches(void) { return KCTX_CSRR(0x7d7); }
// Open lane id of this tile: count 0. input: a partial batch (fewer than
// thr) is worth running for when nothing better is ready.
static inline void kctx_open(uint32_t id, uint32_t thr, int input) { KCTX_CSRW(0x7c8, thr | (uint32_t)!!input << 16 | id << 24); }
// A new threshold for a lane of this tile, which keeps its count.
static inline void kctx_threshold(uint32_t id, uint32_t thr, int input) { KCTX_CSRW(0x7c8, thr | (uint32_t)!!input << 16 | 1u << 17 | id << 24); }
static inline __attribute__((always_inline)) void kctx_take(const int lane, uint32_t n) { KCTX__LANE(KCTX_CSRW, lane, n); }
static inline __attribute__((always_inline)) uint32_t kctx_count(const int lane) {   // bit 31: closed
    uint32_t n = 0;
#define KCTX__RD(csr) n = KCTX_CSRR(csr)
    KCTX__LANE(KCTX__RD, lane);
    return n;
}
// Add n to a lane of this tile; of another one, by a store to its lane word.
static inline void kctx_add(uint32_t id, uint32_t n) { KCTX_CSRW(0x7d6, n | id << 16); }
static inline void kctx_close(uint32_t id) { KCTX_CSRW(0x7d6, id << 16 | KCTX_CLOSE); }
#define KCTX_LANE_EPA(id) (0x8400 + 4 * (id))
#define kctx_remote_lane(x, y, id) ((volatile uint32_t *)bsg_remote_ptr(x, y, KCTX_LANE_EPA(id)))

// Work stealing: a tile lends a step of a waiting context to another tile.
//  - Home: kctx_share says which tiles may take from a context (x0..x1,
//    y0..y1: coordinates in the cell, __bsg_grp_org_x + x; both ends in).
//    KCTX_LEND in a wait's mask: another tile may run the step after this
//    wait. So nothing that a step changes may be in a register across it,
//    and the step waits nowhere.
//  - The thief: kctx_steal asks a tile. KCTX_GOT: it now owns the next step
//    of context (answer & 7). It reads that tile's memory through
//    kctx_home(x, y) + the local address, writes its outputs and adds to
//    their lanes, then kctx_fence(), then takes from the home's lanes (add
//    -n), sends credits to the producers, and kctx_give_back. keep: the
//    home runs the next step itself (its last one).
#define KCTX_LEND (1u << 16)
#define KCTX_GOT (1u << 31)
#define KCTX_SCHED_EPA 0x8500
static inline void kctx_share(uint32_t ctx, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1) {
    KCTX_CSRW(0x7d8, (x0 & 63) | (y0 & 63) << 6 | (x1 & 63) << 12 | (y1 & 63) << 18 | ctx << 24 | 1u << 31);
}
static inline void kctx_unshare(uint32_t ctx) { KCTX_CSRW(0x7d8, ctx << 24); }
#define kctx_home(x, y) ((uint32_t)bsg_remote_ptr(x, y, 0))
#define kctx_steal(x, y) (*(volatile uint32_t *)bsg_remote_ptr(x, y, KCTX_SCHED_EPA))
#define kctx_give_back(x, y, ctx, keep) ((void)(*(volatile uint32_t *)bsg_remote_ptr(x, y, KCTX_SCHED_EPA + 4 * (ctx)) = (keep)))
// The same, when the step ended at another wait: its mask (KCTX_LEND in it
// keeps the context lendable), so that the home need not run first.
#define kctx_give_back_at(x, y, ctx, mask) ((void)(*(volatile uint32_t *)bsg_remote_ptr(x, y, KCTX_SCHED_EPA + 32 + 4 * (ctx)) = \
    ((mask) & 0xffff) | ((mask) & KCTX_LEND ? 0 : KCTX_CLOSE)))
#define kctx_fence() __asm__ volatile("fence" ::: "memory")

// Start context ctx (dead now) in fn(arg) on the stack below sp; it ends
// when fn returns. The start code finds the three in kctx__boot[ctx].
typedef struct { void *sp; void (*fn)(void *); void *arg; } kctx_boot;
extern kctx_boot kctx__boot[KCTX_CTXS];
extern char kctx__entry[];
static inline void kctx_spawn(uint32_t ctx, void (*fn)(void *), void *arg, void *sp_top) {
    kctx__boot[ctx] = (kctx_boot){ sp_top, fn, arg };
    KCTX_CSRW(0x7d2, (uint32_t)kctx__entry & 0xffffff | ctx << 24);
}
#ifdef KCTX_IMPLEMENTATION
kctx_boot kctx__boot[KCTX_CTXS];
uint32_t kctx__gp, kctx__tp;    // set by kctx_init
static inline void kctx_init(void) { __asm__ volatile("sw gp, %0\n sw tp, %1" : "=m"(kctx__gp), "=m"(kctx__tp)); }
__asm__(
    ".text\n.align 2\n.global kctx__entry\nkctx__entry:\n"
    "  lui t0, %hi(kctx__gp)\n  lw gp, %lo(kctx__gp)(t0)\n"
    "  lui t0, %hi(kctx__tp)\n  lw tp, %lo(kctx__tp)(t0)\n"
    "  csrr t0, 0x7d1\n  andi t0, t0, 7\n  slli t1, t0, 3\n  slli t0, t0, 2\n  add t0, t0, t1\n"
    "  lui t1, %hi(kctx__boot)\n  addi t1, t1, %lo(kctx__boot)\n  add t0, t0, t1\n"
    "  lw sp, 0(t0)\n  lw t1, 4(t0)\n  lw a0, 8(t0)\n  jalr t1\n"
    "  csrw 0x7d3, x0\n");
#endif
