// carp's host runtime for bsg_replicant (docs/planning/milestone4.md 4.1):
// an x86 program drives the simulated multi-cell manycore through cuda-lite.
//
// The program's own main() is compiled as carp__user_main (carpcc --hb adds
// -Dmain=carp__user_main); cuda-lite's declare_program_main calls
// carp_hb_main, which loads the tile program on every cell, runs the
// program, and turns carp_exit into a return.
//
// Memory: each cell gets one arena in its own DRAM, at a different EVA range
// in every cell, so a carp_dptr alone says which cell it is in. Cell c's
// arena is the top CELL_BYTES of a (c + 1) * CELL_BYTES allocation.
// The lower half of an arena is for carp_alloc, the upper half for runs.
// Queues between cells are in tile memory instead (see bridges below).
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <bsg_manycore_regression.h>
#include <bsg_manycore_cuda.h>
#include <bsg_manycore_loader.h>
#include "carp_host_internal.h"

#ifndef CARP_HB_TG_X
#define CARP_HB_TG_X 4             // the cell's tile group: all of a 4x2 pod
#endif
#ifndef CARP_HB_TG_Y
#define CARP_HB_TG_Y 2
#endif
#define CARP_HB_WORKERS (CARP_HB_TG_X * CARP_HB_TG_Y)
#define CELL_BYTES (64u << 20)
#define BUF_BYTES  (CELL_BYTES / 2)
#define MAX_CELLS 16
#define CARP_BRIDGE_BYTES (4u * CARP_BRIDGE_WORDS)

int carp__ran_on_host;
int carp__user_main(void);

static hb_mc_device_t dev;
static jmp_buf exit_jb;
static int exit_code;

void carp__puts(const char *s) { fputs(s, stdout); fflush(stdout); }
void carp__abort(void) { exit_code = 1; longjmp(exit_jb, 1); }

/* ------------------------------------------------------------ cells */

typedef struct { uint32_t base, buf_next, run_next; } cell_t;
static cell_t cells[MAX_CELLS];
static int n_cells;

static void hb_check(int r, const char *what) {
    if (r != HB_MC_SUCCESS) {
        fprintf(stdout, "carp/hb: %s failed: %s\n", what, hb_mc_strerror(r));
        carp__abort();
    }
}

static cell_t *cell(int c) {
    if (c < 0 || c >= n_cells) { fprintf(stdout, "carp/hb: no cell %d\n", c); carp__abort(); }
    cell_t *k = &cells[c];
    if (!k->base) {
        hb_mc_eva_t eva;
        hb_check(hb_mc_device_pod_malloc(&dev, c, (uint32_t)(c + 1) * CELL_BYTES, &eva), "pod_malloc");
        k->base = (uint32_t)eva + (uint32_t)c * CELL_BYTES;
        k->buf_next = k->base;
        k->run_next = k->base + BUF_BYTES;
    }
    return k;
}

// The cell whose arena holds d.
static int cell_of(carp_dptr d) {
    for (int c = 0; c < n_cells; c++)
        if (cells[c].base && d - cells[c].base < CELL_BYTES) return c;
    fprintf(stdout, "carp/hb: 0x%08x is in no cell's arena\n", d);
    carp__abort();
}

int carp_cells(void) { return n_cells; }

/* ------------------------------------------------------------ buffers */

typedef struct { uint32_t d, bytes; void *host; } buffer;
static buffer bufs[256];
static int n_bufs;

carp_dptr carp_alloc_in(int c, uint32_t bytes) {
    cell_t *k = cell(c);
    uint32_t d = (k->buf_next + 127u) & ~127u;
    if (n_bufs == 256 || d + bytes > k->base + BUF_BYTES) {
        carp__puts("carp_alloc: out of buffer space\n");
        carp__abort();
    }
    k->buf_next = d + bytes;
    bufs[n_bufs++] = (buffer){ d, bytes, NULL };
    return d;
}
carp_dptr carp_alloc(uint32_t bytes) { return carp_alloc_in(0, bytes); }

static buffer *find(carp_dptr d) {
    for (int i = 0; i < n_bufs; i++)
        if (d >= bufs[i].d && d - bufs[i].d < bufs[i].bytes) return &bufs[i];
    return NULL;
}

static void dev_write(carp_dptr d, const void *src, uint32_t bytes) {
    if (bytes) hb_check(hb_mc_device_pod_memcpy_to_device(&dev, cell_of(d), d, src, bytes), "memcpy_to_device");
}
static void dev_read(void *dst, carp_dptr d, uint32_t bytes) {
    if (bytes) hb_check(hb_mc_device_pod_memcpy_to_host(&dev, cell_of(d), dst, d, bytes), "memcpy_to_host");
}

// carp_run_host's copy of a buffer, made on first use.
void *carp__host_ptr(carp_dptr d) {
    buffer *b = find(d);
    if (!b) { carp__puts("carp_ptr: not a carp_alloc address\n"); carp__abort(); }
    if (!b->host) {
        b->host = malloc(b->bytes ? b->bytes : 1);
        dev_read(b->host, b->d, b->bytes);
    }
    return (uint8_t *)b->host + (d - b->d);
}
void *carp_ptr(carp_dptr d) { return carp__host_ptr(d); }

void carp_write(carp_dptr d, const void *src, uint32_t bytes) {
    buffer *b = find(d);
    if (b && b->host) memcpy((uint8_t *)b->host + (d - b->d), src, bytes);
    dev_write(d, src, bytes);
}

void carp_read(void *dst, carp_dptr d, uint32_t bytes) {
    buffer *b = find(d);
    if (carp__ran_on_host && b && b->host) { memcpy(dst, (uint8_t *)b->host + (d - b->d), bytes); return; }
    dev_read(dst, d, bytes);
}

/* ------------------------------------------------------------ bridges */

// A queue whose producers and consumer are in different cells becomes a
// bridge (carp/device/carp_bridge.c): in each producer cell p, the producers
// write a queue q_p in p's DRAM, and a send stage moves whole commits into a
// ring in the DMEM of a tile in the consumer's cell C; a recv stage in C
// moves them into q, in C's DRAM. Rings live in carp_bridge_arena
// (carp_main.c) and are named by global address {01, y[7], x[7], byte[16]}
// (bsg_manycore_arch.h:35-40), which reaches any tile from any cell.
static uint32_t arena_local;            // carp_bridge_arena's DMEM address
typedef struct { uint32_t next[64]; } arena_use;   // bytes used per tile
static arena_use arena[MAX_CELLS];
#define RING_BYTES (4u * (8u + CARP_RING_WORDS))

static void tile_xy(int c, int t, int *gx, int *gy) {
    const hb_mc_config_t *cfg = hb_mc_manycore_get_config(dev.mc);
    hb_mc_coordinate_t og = hb_mc_config_pod_vcore_origin(cfg, dev.pods[c].pod_coord);
    *gx = hb_mc_coordinate_get_x(og) + t % CARP_HB_TG_X;
    *gy = hb_mc_coordinate_get_y(og) + t / CARP_HB_TG_X;
}

static uint32_t global_addr(int gx, int gy, uint32_t local) {
    return (1u << 30) | ((uint32_t)gy << 23) | ((uint32_t)gx << 16) | (local & 0xffffu);
}
static hb_mc_npa_t global_npa(uint32_t a) {
    return hb_mc_npa_from_x_y((a >> 16) & 0x7f, (a >> 23) & 0x7f, a & 0xffffu);
}

// A ring in some tile of cell c, round robin, its header zeroed; 0 if no tile has room.
static uint32_t ring_new(int c) {
    static int rr[MAX_CELLS];
    for (int k = 0; k < CARP_HB_WORKERS; k++) {
        int t = (rr[c] + k) % CARP_HB_WORKERS;
        uint32_t off = arena[c].next[t];
        if (off + RING_BYTES <= CARP_BRIDGE_BYTES) {
            arena[c].next[t] = off + RING_BYTES;
            rr[c] = (t + 1) % CARP_HB_WORKERS;
            int gx, gy;
            tile_xy(c, t, &gx, &gy);
            uint32_t a = global_addr(gx, gy, arena_local + off);
            uint32_t hdr[8] = { 0 };
            hb_mc_npa_t npa = global_npa(a);
            hb_check(hb_mc_manycore_write_mem(dev.mc, &npa, hdr, sizeof hdr), "ring header write");
            return a;
        }
    }
    return 0;
}

/* ------------------------------------------------------------ runs */

static uint32_t run_alloc(int c, uint32_t bytes, uint32_t align) {
    cell_t *k = cell(c);
    uint32_t p = (k->run_next + align - 1) & ~(align - 1);
    if (p + bytes > k->base + CELL_BYTES) { carp__puts("carp_run: the graph doesn't fit in the run heap\n"); carp__abort(); }
    k->run_next = p + bytes;
    return p;
}

static carp_run_stats run_fail(carp_graph *g, const char *msg) {
    carp__fail(g, msg);
    return (carp_run_stats){ .error = (uint32_t)-1 };
}

// The queues and stage instances one run lays out: the graph's own, plus
// each bridge's q_p queues and send/recv stages.
typedef struct { uint32_t eva, cap, producers; int cell; } vqueue;
typedef struct { carp_desc_stage d; uint32_t state_bytes; const void *init; carp_stage *src; } vstage;

// Each cell that has stages gets a descriptor of its own stage instances
// (downstream first: sends, the graph's stages in order, recvs) and the
// whole queue table, of which it initializes the queues in its own DRAM.
// All cells are launched at once.
carp_run_stats carp_run(carp_graph *g, carp_run_opts opts) {
    carp_run_stats st = { 0 };
    int order[CARP_MAX_STAGES];
    if (!carp__check(g) || !carp__order_stages(g, order)) {
        if (!g->error) carp__fail(g, "the graph has a cycle (R4: no progress guarantee)");
        st.error = (uint32_t)-1;
        return st;
    }
    if (opts.workers < 1 || opts.workers > CARP_HB_WORKERS) opts.workers = CARP_HB_WORKERS;
    g->ran_on_host = 0;
    carp__ran_on_host = 0;

    // Each queue lives in its consumers' cell (or, with none, its first producer's).
    int qcell[CARP_MAX_QUEUES], used[MAX_CELLS] = { 0 };
    int pc[CARP_MAX_QUEUES][MAX_CELLS];
    memset(pc, 0, sizeof pc);
    for (int q = 0; q < g->n_queues; q++) qcell[q] = -1;
    for (int i = 0; i < g->n_stages; i++) {
        carp_stage *s = &g->stages[i];
        if (s->cell >= n_cells) return run_fail(g, "carp_run: a stage is placed in a cell this machine lacks");
        used[s->cell] = 1;
        for (int j = 0; j < s->n_in; j++) {
            int q = s->in[j]->idx;
            if (qcell[q] >= 0 && qcell[q] != s->cell) return run_fail(g, "carp_run: a queue's consumers are in different cells");
            qcell[q] = s->cell;
        }
    }
    for (int i = 0; i < g->n_stages; i++) {
        carp_stage *s = &g->stages[i];
        for (int j = 0; j < s->n_out; j++) {
            int q = s->out[j]->idx;
            if (qcell[q] < 0) qcell[q] = s->cell;
            pc[q][s->cell]++;
            if (qcell[q] != s->cell && s->bound[j] > (int)CARP_BRIDGE_MAX_BATCH)
                return run_fail(g, "carp_run: a bound on a queue between cells is over CARP_BRIDGE_MAX_BATCH");
        }
    }
    for (int c = 0; c < n_cells; c++) {
        if (!used[c]) continue;
        cell_t *k = cell(c);
        k->run_next = k->base + BUF_BYTES;      // each run reuses the run heap
        memset(&arena[c], 0, sizeof arena[c]);
    }

    // The queue table: the graph's queues, then one q_p per (bridged queue, producer cell).
    static vqueue vq[CARP_MAX_QUEUES];
    static vstage vs[MAX_CELLS][CARP_MAX_STAGES];
    static carp_send_state sends[CARP_MAX_QUEUES];
    static carp_recv_state recvs[CARP_MAX_QUEUES];
    int nvq = g->n_queues, nvs[MAX_CELLS] = { 0 }, nb = 0;
    int remap[CARP_MAX_QUEUES][MAX_CELLS];
    vstage recv_list[MAX_CELLS][CARP_MAX_STAGES];
    int nrecv[MAX_CELLS] = { 0 };
    for (int q = 0; q < g->n_queues; q++) {
        carp_queue *cq = &g->queues[q];
        int C = qcell[q] < 0 ? 0 : qcell[q], producers = pc[q][C];
        for (int p = 0; p < n_cells; p++) {
            remap[q][p] = q;
            if (p == C || !pc[q][p]) continue;
            if (opts.bulk) return run_fail(g, "carp_run: bulk mode can't run queues between cells");
            if (cq->cap < (int)CARP_BRIDGE_MAX_BATCH) return run_fail(g, "carp_run: a queue between cells needs a capacity of at least CARP_BRIDGE_MAX_BATCH");
            if (nvq == CARP_MAX_QUEUES) return run_fail(g, "carp_run: too many queues with the bridges' added");
            if (nvs[p] == CARP_MAX_STAGES || nrecv[C] == CARP_MAX_STAGES) return run_fail(g, "carp_run: too many stages in a cell with the bridges' added");
            uint32_t ring = ring_new(C);
            if (!ring) return run_fail(g, "carp_run: no tile memory left for a bridge ring");
            int qp = nvq++;
            vq[qp] = (vqueue){ 0, CARP_BRIDGE_MAX_BATCH, (uint32_t)pc[q][p], p };
            remap[q][p] = qp;
            producers++;
            sends[nb] = (carp_send_state){ ring, CARP_RING_WORDS, 0, 0 };
            recvs[nb] = (carp_recv_state){ ring, CARP_RING_WORDS, 0, 0 };
            vstage *sv = &vs[p][nvs[p]++];
            *sv = (vstage){ .d = { .kind = CARP_KIND_SEND, .n_in = 1, .in = { (uint32_t)qp } },
                            .state_bytes = sizeof sends[nb], .init = &sends[nb] };
            vstage *rv = &recv_list[C][nrecv[C]++];
            *rv = (vstage){ .d = { .kind = CARP_KIND_RECV, .n_out = 1, .out = { (uint32_t)q },
                                   .bound = { CARP_BRIDGE_MAX_BATCH } },
                            .state_bytes = sizeof recvs[nb], .init = &recvs[nb] };
            nb++;
            used[C] = used[p] = 1;
        }
        vq[q] = (vqueue){ 0, (uint32_t)cq->cap, (uint32_t)producers, C };
    }
    // The graph's stages, then the recvs, per cell.
    for (int i = 0; i < g->n_stages; i++) {
        carp_stage *s = &g->stages[order[i]];
        int c = s->cell;
        if (nvs[c] == CARP_MAX_STAGES) return run_fail(g, "carp_run: too many stages in a cell with the bridges' added");
        vstage *v = &vs[c][nvs[c]++];
        *v = (vstage){ .d = { .kind = (uint32_t)s->kind, .n_in = (uint32_t)s->n_in, .n_out = (uint32_t)s->n_out,
                              .batch = (uint32_t)s->batch },
                       .state_bytes = s->state_bytes, .init = s->init, .src = s };
        for (int j = 0; j < s->n_in; j++) v->d.in[j] = (uint32_t)s->in[j]->idx;
        for (int j = 0; j < s->n_out; j++) {
            v->d.out[j] = (uint32_t)remap[s->out[j]->idx][c];
            v->d.bound[j] = (uint32_t)s->bound[j];
        }
    }
    for (int c = 0; c < n_cells; c++)
        for (int k = 0; k < nrecv[c]; k++) {
            if (nvs[c] == CARP_MAX_STAGES) return run_fail(g, "carp_run: too many stages in a cell with the bridges' added");
            vs[c][nvs[c]++] = recv_list[c][k];
        }

    for (int q = 0; q < nvq; q++) vq[q].eva = run_alloc(vq[q].cell, carp_mpmc_bytes_rv32(vq[q].cap), 128);
    for (int q = 0; q < g->n_queues; q++) g->queues[q].eva = vq[q].eva;

    static carp_desc d[MAX_CELLS];
    uint32_t desc_eva[MAX_CELLS];
    hb_mc_pod_id_t podv[MAX_CELLS];
    int npods = 0;
    for (int c = 0; c < n_cells; c++) {
        if (!used[c]) continue;
        carp_desc *dc = &d[c];
        memset(dc, 0, sizeof *dc);
        desc_eva[c] = run_alloc(c, sizeof *dc, 128);
        dc->magic = CARP_DESC_MAGIC;
        dc->n_queues = (uint32_t)nvq;
        dc->bulk = (uint32_t)opts.bulk;
        dc->workers = (uint32_t)opts.workers;
        dc->done_count = run_alloc(c, 32, 32);
        for (int q = 0; q < nvq; q++)
            dc->q[q] = (carp_desc_queue){ vq[q].eva, vq[q].cap, vq[q].producers, (uint32_t)(vq[q].cell == c) };
        for (int i = 0; i < nvs[c]; i++) {
            vstage *v = &vs[c][i];
            uint32_t eva = run_alloc(c, v->state_bytes ? v->state_bytes : 4, 128);
            if (v->src) v->src->state_eva = eva;
            dev_write(eva, v->init, v->state_bytes);
            dc->s[i] = v->d;
            dc->s[i].state = eva;
        }
        dc->n_stages = (uint32_t)nvs[c];
        dc->rt_stages = run_alloc(c, CARP_RT_STAGE_BYTES * (nvs[c] ? nvs[c] : 1), 128);
        dev_write(desc_eva[c], dc, sizeof *dc);
        hb_mc_dimension_t grid = { .x = 1, .y = 1 }, tg = { .x = CARP_HB_TG_X, .y = CARP_HB_TG_Y };
        uint32_t argv[1] = { desc_eva[c] };
        hb_check(hb_mc_device_pod_kernel_enqueue(&dev, c, grid, tg, "carp_kernel", 1, argv), "kernel_enqueue");
        podv[npods++] = c;
    }

    uint64_t c0 = carp_cycles();
    hb_check(hb_mc_device_podv_kernels_execute(&dev, podv, npods), "kernels_execute");
    st.cycles = carp_cycles() - c0;

    for (int i = 0; i < npods; i++) {
        int c = podv[i];
        dev_read(&d[c], desc_eva[c], sizeof d[c]);
        if (d[c].error) st.error = d[c].error;
        st.steps += d[c].steps;
    }
    return st;
}

void carp_state_read(carp_stage *s, void *dst, uint32_t bytes) {
    if (s->g->ran_on_host) { memcpy(dst, s->host_state, bytes); return; }
    dev_read(dst, s->state_eva, bytes);
}

uint32_t carp__hq_hwm(struct carp_hq *hq);
uint32_t carp_queue_hwm(carp_queue *q) {
    if (q->g->ran_on_host) return carp__hq_hwm(q->hq);
    uint32_t v;
    dev_read(&v, q->eva + CARP_MPMC_HWM_OFFSET, 4);
    return v;
}

void carp_stop(void) {}
void carp_print(const char *s) { carp__puts(s); }
void carp_print_u(uint64_t v) { printf("%llu", (unsigned long long)v); fflush(stdout); }
void carp_print_fix(uint64_t v, uint64_t d) {
    if (!d) d = 1;
    const uint64_t c = (v * 100 + d / 2) / d;    // as carp_bp_putfix
    printf("%llu.%02llu", (unsigned long long)(c / 100), (unsigned long long)(c % 100));
    fflush(stdout);
}
// Manycore clock cycles (the simulator's cycle counter).
uint64_t carp_cycles(void) {
    uint64_t t = 0;
    hb_mc_manycore_get_cycle(dev.mc, &t);
    return t;
}
void carp_exit(int code) { exit_code = code ? 1 : 0; longjmp(exit_jb, 1); }

/* ------------------------------------------------------------ main */

static int carp_hb_main(int argc, char **argv) {
    struct arguments_path args = { NULL, NULL };
    int r = argp_parse(&argp_path, argc, argv, 0, 0, &args);
    if (r != HB_MC_SUCCESS) return r;
    r = hb_mc_device_init(&dev, args.name, HB_MC_DEVICE_ID);
    if (r != HB_MC_SUCCESS) return r;
    n_cells = dev.num_pods < MAX_CELLS ? dev.num_pods : MAX_CELLS;
    if (setjmp(exit_jb) == 0) {
        hb_mc_pod_id_t pod;
        hb_mc_device_foreach_pod_id(&dev, pod)
            hb_check(hb_mc_device_pod_program_init(&dev, pod, args.path), "program_init");
        unsigned char *bin;
        size_t sz;
        hb_mc_eva_t eva;
        hb_check(hb_mc_loader_read_program_file(args.path, &bin, &sz), "read_program_file");
        hb_check(hb_mc_loader_symbol_to_eva(bin, sz, "carp_bridge_arena", &eva), "symbol carp_bridge_arena");
        arena_local = (uint32_t)eva;
        free(bin);
        exit_code = carp__user_main() ? 1 : 0;
    }
    hb_mc_pod_id_t pod;
    hb_mc_device_foreach_pod_id(&dev, pod)
        if (hb_mc_device_pod_program_finish(&dev, pod) != HB_MC_SUCCESS) exit_code = 1;
    if (hb_mc_device_finish(&dev) != HB_MC_SUCCESS) exit_code = 1;
    return exit_code ? HB_MC_FAIL : HB_MC_SUCCESS;
}

declare_program_main("carp", carp_hb_main);
