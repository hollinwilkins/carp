// The graph descriptor BlackParrot writes into DRAM and the tiles read
// (docs/planning/milestone2.md, 4.3). Only uint32_t fields, so RV64
// (BlackParrot) and RV32 (tiles) lay it out the same way.
#ifndef CARP_DESC_H
#define CARP_DESC_H
#include <stdint.h>

#define CARP_DESC_MAGIC 0xca4b0003u
#define CARP_MAX_STAGES 12          // the worker's local stage cache (worker.c)
#define CARP_MAX_QUEUES 32
#define CARP_STAGE_IO 4             // inputs or outputs per stage (worker.c, CARP_LOCAL_IO)
#define CARP_TILES 4
#define CARP_BRIDGE_WORDS 256      // carp_kernel's DMEM arena for bridge rings between cells (milestone4.md 4.3)
#define CARP_OUT_BUF_WORDS 128      // the worker's output buffer: a stage's bounds must fit (CARP_BUF_WORDS)

// Sizes of device structs the host allocates (checked on the device side
// with _Static_assert in carp_main.c).
#define CARP_RT_STAGE_BYTES 192u    // carp_rt_stage
#define CARP_MPMC_HEADER_BYTES 224u // carp_mpmc before slot[]
#define CARP_MPMC_HWM_OFFSET 160u   // carp_mpmc.hwm
#define carp_mpmc_bytes_rv32(cap) (CARP_MPMC_HEADER_BYTES + 8u * (uint32_t)(cap))

typedef struct {
    uint32_t eva;          // carp_mpmc in DRAM
    uint32_t cap;
    uint32_t producers;    // stages that output to it
    uint32_t init;         // 1: tile 0's setup initializes it; 0: the host did
                           // (a bridge between cells, in a tile's DMEM)
} carp_desc_queue;

typedef struct {
    uint32_t kind;         // index into the tiles' carp__kinds[]
    uint32_t state;        // State in DRAM
    uint32_t n_in, n_out;
    uint32_t in[CARP_STAGE_IO], out[CARP_STAGE_IO];   // queue indices
    uint32_t bound[CARP_STAGE_IO];
    uint32_t batch;
    uint32_t _pad[2];
} carp_desc_stage;

typedef struct {
    uint32_t magic;
    uint32_t n_stages, n_queues;
    uint32_t bulk, workers;
    uint32_t rt_stages;    // carp_rt_stage[n_stages] (tile 0 fills it)
    uint32_t done_count;   // a DRAM word on its own line
    uint32_t steps;        // steps run, summed by the workers
    uint32_t error;        // carp_kernel (cuda-lite): 0, or CARP_ERR_*
    carp_desc_queue q[CARP_MAX_QUEUES];
    carp_desc_stage s[CARP_MAX_STAGES];   // downstream first
} carp_desc;

// Bridges between cells (carp_bridge.c): stage kinds the host inserts, and
// their States.
#define CARP_KIND_SEND 0x8000u
#define CARP_KIND_RECV 0x8001u
#define CARP_RING_WORDS 112        // a ring's data words (header: 8 words)
#define CARP_BRIDGE_MAX_BATCH 64   // q_p's capacity: a frame is at most this many items
typedef struct { uint32_t ring, size, tail, head; } carp_send_state;   // ring: global address
typedef struct { uint32_t ring, size, head, _pad; } carp_recv_state;

// The tiles' mailbox (carp_mbox, in each tile's memory):
#define CARP_MB_GO     0   // sequence number; BlackParrot writes it last; < 0 stops
#define CARP_MB_DESC   1   // carp_desc address
#define CARP_MB_DONE   2   // tile 0: the sequence number when the run is over
#define CARP_MB_ERROR  3   // tile 0: 0, or an error code
#define CARP_MB_WORDS  8

#define CARP_ERR_MAGIC 1
#define CARP_ERR_KIND  2
#endif
