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

// carp_deep_call(fn a0, arg a1, stack a2, bytes a3) (carp.h): the old sp
// and ra saved at the new stack's top, fn(arg) called on it, both restored.
// fn keeps the callee-saved registers as any callee does.
__asm__(".text\n"
        ".globl carp_deep_call\n"
        ".type carp_deep_call, @function\n"
        "carp_deep_call:\n"
        "    add  a2, a2, a3\n"
        "    andi a2, a2, -16\n"
        "    addi a2, a2, -16\n"
        "    sw   sp, 0(a2)\n"
        "    sw   ra, 4(a2)\n"
        "    mv   sp, a2\n"
        "    mv   t0, a0\n"
        "    mv   a0, a1\n"
        "    jalr t0\n"
        "    lw   ra, 4(sp)\n"
        "    lw   sp, 0(sp)\n"
        "    ret\n"
        ".size carp_deep_call, .-carp_deep_call\n");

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
