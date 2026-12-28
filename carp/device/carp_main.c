// carp_device_main: the tiles' side of carp_run (docs/planning/milestone2.md, 4.3).
// With CARP_CUDA, carp_kernel instead: the same run as a cuda-lite kernel
// (bsg_replicant, docs/planning/milestone4.md 4.1).
//
// Every tile sleeps on carp_mbox[CARP_MB_GO]. BlackParrot writes the
// descriptor address and then a new sequence number. Tile 0 turns the
// descriptor into the worker's stage table (stage number -> carp__kinds[])
// and sets up the queues; after a barrier, tiles below `workers` run
// carp_worker; after a second barrier tile 0 reports the sequence number.
#include "carp.h"
#include "carp_sync.h"
#include "bsg_set_tile_x_y.h"

_Static_assert(sizeof(carp_rt_stage) == CARP_RT_STAGE_BYTES, "carp_desc.h: CARP_RT_STAGE_BYTES");
_Static_assert(sizeof(carp_mpmc) == CARP_MPMC_HEADER_BYTES, "carp_desc.h: CARP_MPMC_HEADER_BYTES");
_Static_assert(__builtin_offsetof(carp_mpmc, hwm) == CARP_MPMC_HWM_OFFSET, "carp_desc.h: CARP_MPMC_HWM_OFFSET");
_Static_assert(CARP_LOCAL_IO >= CARP_STAGE_IO && CARP_WORKER_MAX_STAGES >= CARP_MAX_STAGES, "the worker caches less than carp_desc allows");

_Static_assert(CARP_BUF_WORDS == CARP_OUT_BUF_WORDS, "carp_desc.h: CARP_OUT_BUF_WORDS");

// carp_deep_call(fn a0, arg a1, stack a2, bytes a3) (carp.h) runs fn(arg)
// on a DRAM stack, and carp_yield() inside it suspends fn and returns 1 from
// carp_deep_call; the next carp_deep_call on the same stack resumes fn,
// on any tile (milestone5.md 4.2). The stack's first 216 bytes are its
// context, the rest the stack proper:
//   [0]        state: CARP_DEEP_SUSPENDED, or anything else (not suspended)
//   [8, 112)   the caller's ra, sp, s0-s11, fs0-fs11 (saved at every call)
//   [112, 216) fn's, saved by carp_yield
// carp__deep_ctx is this tile's current context; deep calls don't nest.
volatile uint32_t carp__deep_ctx;
// In .text.carp_deep, which bsg_link.ld's *(.text.*) puts after every
// object's and libc's .text: adding this code then moves nothing else in
// the 4 KB I-cache (bringup.md B18: placed in .text it moved memcpy, ceilf,
// fmaxf, fminf and slowed kvg by ~10%).
__asm__(
        ".pushsection .text.carp_deep,\"ax\",@progbits\n"
        ".globl carp_deep_call\n"
        ".type carp_deep_call, @function\n"
        "carp_deep_call:\n"
        "    la   t0, carp__deep_ctx\n"
        "    sw   a2, 0(t0)\n"
        "    sw   ra, 8(a2)\n"
        "    sw   sp, 12(a2)\n"
        "    sw   s0, 16(a2)\n"
        "    sw   s1, 20(a2)\n"
        "    sw   s2, 24(a2)\n"
        "    sw   s3, 28(a2)\n"
        "    sw   s4, 32(a2)\n"
        "    sw   s5, 36(a2)\n"
        "    sw   s6, 40(a2)\n"
        "    sw   s7, 44(a2)\n"
        "    sw   s8, 48(a2)\n"
        "    sw   s9, 52(a2)\n"
        "    sw   s10, 56(a2)\n"
        "    sw   s11, 60(a2)\n"
        "    fsw  fs0, 64(a2)\n"
        "    fsw  fs1, 68(a2)\n"
        "    fsw  fs2, 72(a2)\n"
        "    fsw  fs3, 76(a2)\n"
        "    fsw  fs4, 80(a2)\n"
        "    fsw  fs5, 84(a2)\n"
        "    fsw  fs6, 88(a2)\n"
        "    fsw  fs7, 92(a2)\n"
        "    fsw  fs8, 96(a2)\n"
        "    fsw  fs9, 100(a2)\n"
        "    fsw  fs10, 104(a2)\n"
        "    fsw  fs11, 108(a2)\n"
        "    lw   t1, 0(a2)\n"
        "    li   t2, 0x5a5ec0de\n"
        "    beq  t1, t2, 1f\n"
        "    add  t3, a2, a3\n"
        "    andi t3, t3, -16\n"
        "    mv   sp, t3\n"
        "    mv   t0, a0\n"
        "    mv   a0, a1\n"
        "    jalr t0\n"
        "    la   t0, carp__deep_ctx\n"
        "    lw   a2, 0(t0)\n"
        "    sw   zero, 0(a2)\n"
        "    li   a0, 0\n"
        "    j    2f\n"
        "1:\n"
        "    lw   ra, 112(a2)\n"
        "    lw   sp, 116(a2)\n"
        "    lw   s0, 120(a2)\n"
        "    lw   s1, 124(a2)\n"
        "    lw   s2, 128(a2)\n"
        "    lw   s3, 132(a2)\n"
        "    lw   s4, 136(a2)\n"
        "    lw   s5, 140(a2)\n"
        "    lw   s6, 144(a2)\n"
        "    lw   s7, 148(a2)\n"
        "    lw   s8, 152(a2)\n"
        "    lw   s9, 156(a2)\n"
        "    lw   s10, 160(a2)\n"
        "    lw   s11, 164(a2)\n"
        "    flw  fs0, 168(a2)\n"
        "    flw  fs1, 172(a2)\n"
        "    flw  fs2, 176(a2)\n"
        "    flw  fs3, 180(a2)\n"
        "    flw  fs4, 184(a2)\n"
        "    flw  fs5, 188(a2)\n"
        "    flw  fs6, 192(a2)\n"
        "    flw  fs7, 196(a2)\n"
        "    flw  fs8, 200(a2)\n"
        "    flw  fs9, 204(a2)\n"
        "    flw  fs10, 208(a2)\n"
        "    flw  fs11, 212(a2)\n"
        "    sw   zero, 0(a2)\n"
        "    li   a0, 0\n"
        "    ret\n"
        "2:\n"
        "    lw   ra, 8(a2)\n"
        "    lw   sp, 12(a2)\n"
        "    lw   s0, 16(a2)\n"
        "    lw   s1, 20(a2)\n"
        "    lw   s2, 24(a2)\n"
        "    lw   s3, 28(a2)\n"
        "    lw   s4, 32(a2)\n"
        "    lw   s5, 36(a2)\n"
        "    lw   s6, 40(a2)\n"
        "    lw   s7, 44(a2)\n"
        "    lw   s8, 48(a2)\n"
        "    lw   s9, 52(a2)\n"
        "    lw   s10, 56(a2)\n"
        "    lw   s11, 60(a2)\n"
        "    flw  fs0, 64(a2)\n"
        "    flw  fs1, 68(a2)\n"
        "    flw  fs2, 72(a2)\n"
        "    flw  fs3, 76(a2)\n"
        "    flw  fs4, 80(a2)\n"
        "    flw  fs5, 84(a2)\n"
        "    flw  fs6, 88(a2)\n"
        "    flw  fs7, 92(a2)\n"
        "    flw  fs8, 96(a2)\n"
        "    flw  fs9, 100(a2)\n"
        "    flw  fs10, 104(a2)\n"
        "    flw  fs11, 108(a2)\n"
        "    ret\n"
        ".size carp_deep_call, .-carp_deep_call\n"
        ".globl carp_yield\n"
        ".type carp_yield, @function\n"
        "carp_yield:\n"
        "    la   t0, carp__deep_ctx\n"
        "    lw   a2, 0(t0)\n"
        "    sw   ra, 112(a2)\n"
        "    sw   sp, 116(a2)\n"
        "    sw   s0, 120(a2)\n"
        "    sw   s1, 124(a2)\n"
        "    sw   s2, 128(a2)\n"
        "    sw   s3, 132(a2)\n"
        "    sw   s4, 136(a2)\n"
        "    sw   s5, 140(a2)\n"
        "    sw   s6, 144(a2)\n"
        "    sw   s7, 148(a2)\n"
        "    sw   s8, 152(a2)\n"
        "    sw   s9, 156(a2)\n"
        "    sw   s10, 160(a2)\n"
        "    sw   s11, 164(a2)\n"
        "    fsw  fs0, 168(a2)\n"
        "    fsw  fs1, 172(a2)\n"
        "    fsw  fs2, 176(a2)\n"
        "    fsw  fs3, 180(a2)\n"
        "    fsw  fs4, 184(a2)\n"
        "    fsw  fs5, 188(a2)\n"
        "    fsw  fs6, 192(a2)\n"
        "    fsw  fs7, 196(a2)\n"
        "    fsw  fs8, 200(a2)\n"
        "    fsw  fs9, 204(a2)\n"
        "    fsw  fs10, 208(a2)\n"
        "    fsw  fs11, 212(a2)\n"
        "    li   t1, 0x5a5ec0de\n"
        "    sw   t1, 0(a2)\n"
        "    li   a0, 1\n"
        "    j    2b\n"
        ".popsection\n"
        );

#ifndef CARP_CUDA
volatile int carp_mbox[CARP_MB_WORDS];
static volatile int bar __attribute__((section(".dram")));
#endif

#ifdef CARP_CUDA
carp_status carp__send(carp_send_state *s, carp_io *io);   // carp_bridge.c
carp_status carp__recv(carp_recv_state *s, carp_io *io);
#endif

// Tile 0: build the worker's stage table and initialize the queues.
static int setup(carp_desc *d, carp_step_fn const *kinds, int n_kinds) {
    if (d->magic != CARP_DESC_MAGIC) return CARP_ERR_MAGIC;
    carp_rt_stage *rs = (carp_rt_stage *)d->rt_stages;
    for (uint32_t q = 0; q < d->n_queues; q++)
        if (d->q[q].init) carp_queue_init((carp_mpmc *)d->q[q].eva, d->q[q].cap, d->q[q].producers);
    for (uint32_t i = 0; i < d->n_stages; i++) {
        carp_desc_stage *ds = &d->s[i];
        carp_step_fn step;
#ifdef CARP_CUDA
        if (ds->kind == CARP_KIND_SEND) step = (carp_step_fn)carp__send;
        else if (ds->kind == CARP_KIND_RECV) step = (carp_step_fn)carp__recv;
        else
#endif
        if (ds->kind >= (uint32_t)n_kinds) return CARP_ERR_KIND;
        else step = kinds[ds->kind];
        carp_rt_stage st = { .step = step, .state = (void *)ds->state,
                             .n_in = ds->n_in, .n_out = ds->n_out, .batch = ds->batch };
        for (uint32_t k = 0; k < ds->n_in; k++) st.in[k] = (carp_mpmc *)d->q[ds->in[k]].eva;
        for (uint32_t k = 0; k < ds->n_out; k++) {
            st.out[k] = (carp_mpmc *)d->q[ds->out[k]].eva;
            st.bound[k] = ds->bound[k];
        }
        rs[i] = st;
    }
    *(volatile int *)d->done_count = 0;
    d->steps = 0;
    carp_fence();
    return 0;
}

#ifdef CARP_CUDA
#include "bsg_cuda_lite_barrier.h"

// Bridge rings between cells (milestone4.md 4.3, carp_bridge.c): the host
// lays them out here, in this tile's DMEM; tiles reach them by global address.
int carp_bridge_arena[CARP_BRIDGE_WORDS] __attribute__((used, aligned(32)));

// One run on this cell's tile group. cuda-lite has set __bsg_x, __bsg_y
// and __bsg_id; every tile of the group calls this with the same argument.
int carp_kernel(uint32_t desc_eva) {
    carp_desc *d = (carp_desc *)desc_eva;
    extern carp_step_fn const carp__kinds[];
    extern const int carp__n_kinds;
    bsg_barrier_tile_group_init();
    if (__bsg_id == 0) {
        d->error = setup(d, carp__kinds, carp__n_kinds);
        carp_fence();
    }
    bsg_barrier_tile_group_sync();
    if (!d->error && __bsg_id < (int)d->workers) {
        carp_rt_graph g = { d->n_stages, (carp_rt_stage *)d->rt_stages,
                            (volatile int *)d->done_count, d->bulk };
        int steps = carp_worker(&g);
        carp_amoadd((volatile int *)&d->steps, steps);
    }
    carp_fence();
    bsg_barrier_tile_group_sync();
    return 0;
}
#else
int carp_device_main(carp_step_fn const *kinds, int n_kinds) {
    bsg_set_tile_x_y();
    int id = __bsg_y * bsg_tiles_X + __bsg_x, ntiles = bsg_tiles_X * bsg_tiles_Y;
    int round = 0, seq = 0;
    for (int i = 0; i < CARP_MB_WORDS; i++) carp_mbox[i] = 0;
    carp_fence();
    // The ARM starts BlackParrot after one finish packet (ps.cpp,
    // NUM_MC_FINISH); send it without bsg_finish()'s halt.
    if (id == 0) bsg_remote_ptr_io_store(IO_X_INDEX, 0xEAD0, 0);
    for (;;) {
        seq = carp_wait_change(&carp_mbox[CARP_MB_GO], seq);
        if (seq < 0) break;
        carp_desc *d = (carp_desc *)carp_mbox[CARP_MB_DESC];
        if (id == 0) carp_mbox[CARP_MB_ERROR] = setup(d, kinds, n_kinds);
        carp_barrier(&bar, ntiles, &round);
        // a bad descriptor: every tile sees the error and skips the run
        int err = *carp_tile_ptr(0, 0, &carp_mbox[CARP_MB_ERROR]);
        if (!err && id < (int)d->workers) {
            carp_rt_graph g = { d->n_stages, (carp_rt_stage *)d->rt_stages,
                                (volatile int *)d->done_count, d->bulk };
            int steps = carp_worker(&g);
            carp_amoadd((volatile int *)&d->steps, steps);
        }
        carp_barrier(&bar, ntiles, &round);
        if (id == 0) {
            carp_fence();
            carp_mbox[CARP_MB_DONE] = seq;
        }
    }
    bsg_wait_while(1);
    return 0;
}
#endif
