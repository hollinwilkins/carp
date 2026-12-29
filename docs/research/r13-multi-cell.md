# R13: koibl across several HammerBlade cells, in simulation on the workstation

**Status:** first pass (2026-12-27). It is based on a working 4-cell simulation in this repo ([bringup.md B16](../bringup.md#multi-cell-hammerblade-in-verilator-on-the-workstation)) and on reading bsg_manycore and bsg_replicant (cited by file:line). No koibl code runs across cells yet.

**Question** (*from the user*): Could we run a multi-cell simulation on the current hardware, even if it takes a long time? (The goal, *user*: "we really want to show multiple cells working together", in simulation on a large CPU; [R12](r12-scale-out.md).)

**Answer:**
- **Yes, and it already runs.** bsg_replicant's `bigblade-verilator` platform simulates `pod_X2Y2_ruche_X4Y2_hbm`: 4 cells of 4×2 tiles, 32 tiles. It needed three small patches (`patches/replicant/`). It builds in about 2 minutes and simulates about 2.8 K cycles/s on the 8-core workstation. A small koivg frame is an overnight job; sweeps belong on the big cloud CPU.
- **Cells can talk directly, tile to tile.** `tests/multicell/interpod` passes a message around a ring of 4 cells by remote stores into the next cell's tile DMEM. All cells run at once. See [What the hardware gives us](#what-the-hardware-gives-us).
- **A cross-cell koibl queue should live in the consumer's DMEM**, not in DRAM. A tile's DRAM addresses always mean its own cell's memory, so one cell can't name another cell's queue in DRAM. See [Queues across cells](#queues-across-cells).
- **koibl needs a third host backend**, an x86 one over cuda-lite, beside BlackParrot and x86 emulation. See [A koibl host for bsg_replicant](#a-koibl-host-for-bsg_replicant).

## Contents

- [What the hardware gives us](#what-the-hardware-gives-us)
- [Queues across cells](#queues-across-cells)
- [A koibl host for bsg_replicant](#a-koibl-host-for-bsg_replicant)
- [What to show first](#what-to-show-first)
- [Open questions](#open-questions)

## What the hardware gives us

- **One network.** All cells sit in one global mesh. A global address is `{01, y[7], x[7], epa[16]}`: 16 bits of word-aligned EPA, so a 64 KB window into each tile or vcache (`bsg_manycore/software/bsg_manycore_lib/bsg_manycore_arch.h:35-40`).
- **Another cell's tile.** `bsg_global_pod_ptr(px, py, x, y, addr)` makes that address for tile (x, y) of cell (px, py). Cell rows are interleaved with the vcache rows, hence the `1 + 2·py` (`bsg_manycore_arch.h:101-105`). bsg_manycore tests stores and loads to every cell this way (`software/spmd/test_global_pod_ptr/main.c`).
- **DRAM is per cell.** An EVA with bit 31 set is DRAM. Its vcache is chosen from address bits *within the source tile's own cell*: bsg_replicant computes the x coordinate from the source's pod origin (`bsg_replicant/libraries/bsg_manycore_eva.cpp:427-448`). So the same pointer means different memory in different cells, and a tile can't name another cell's DRAM through the EVA.
- **The host launches cells together.** cuda-lite loads a program per cell (`hb_mc_device_pod_program_init`), enqueues kernels per cell (`hb_mc_device_pod_kernel_enqueue`), and runs them all at once with `hb_mc_device_pods_kernels_execute` (`bsg_replicant/libraries/bsg_manycore_cuda.h:369-420`). bsg_replicant's own `test_empty_parallel` runs cells one after another, so it doesn't show this; `interpod` does.
- **No device-side cell id.** The kernel learns its cell from its arguments (`interpod` passes px, py).

## Queues across cells

Today a koibl queue is a ring in DRAM with MPMC head/tail words; any tile can push or pop ([R5](r5-queues.md)). Across cells that breaks, because the producer and consumer cells each see their own DRAM.

| Option | How | For | Against |
|---|---|---|---|
| **A. Ring in consumer DMEM** (*Claude*, recommended) | Producer stores records into a ring in one consumer tile's DMEM with `bsg_global_pod_ptr`, then bumps a tail word. Consumer reads locally and writes its head back to the producer's DMEM | Remote stores are posted, so the producer doesn't wait. Consumer reads cost a DMEM access, not a vcache miss. `interpod` already does this, one-shot | DMEM is small (about 1.6 KB free), so rings are a few hundred words. Single producer and consumer per ring, unless producers take a slot with an `amoadd` on the remote tail |
| B. Ring in a remote vcache | Producer writes the consumer cell's DRAM through a global address to its vcache | Large rings | 64 KB window per vcache, and the address must hit the right vcache and stripe. Every access crosses cells |
| C. Through the host | Cell finishes, host copies, next cell starts | Simple; no concurrency | Not "cells working together"; frame-level only |

**Shape** (*Claude*): keep queues inside a cell as they are. Add a *bridge* queue kind for edges that cross cells. It is a DMEM ring on a gateway tile in the consumer cell, and that tile's worker copies records into the cell's normal DRAM queue. The stages don't change; only `koibl_graph` placement learns about cells. Credit flow (the consumer's head) goes back the same way, as a remote store into the producer's DMEM.

## A koibl host for bsg_replicant

- koibl's host side today is BlackParrot (on the board and in its Verilator), or x86 emulation (`koibl/host/x86`, which runs stages on the host).
- bsg_replicant's host is x86 code linked with `libbsg_manycore_runtime`, talking cuda-lite. A koibl backend there would build the graph on the host with the same `koibl_graph` API, write states and queues with `hb_mc_device_pod_memcpy_to_device` (or DMA), and launch one kernel per cell whose body is koibl's worker loop.
- The tile program must then link as a cuda-lite kernel: cuda-lite's `crt.S`, link script and argument passing instead of zynq-parrot's (`examples/cuda/riscv.mk`). That's open, R13-Q1.
- Single-source G1 programs (`koiblcc`) would keep working: the host half compiles for x86 against the new backend.

## What to show first

1. **koibl's worker on one cell under cuda-lite**: g1_koibl or the M2 tests, unchanged. This shows the backend and the link.
2. **One graph across two cells**: a producer stage in cell 0 and a consumer in cell 1, joined by a bridge queue.
3. **koivg across cells**: draw stages in some cells and fine stages in others, or each cell rendering its own tile rows. Use a small scene (shapes-16 at 128×128) so a run fits in a night locally. Bit-exact against `kvg-tool` as in M3.

## Open questions

- **R13-Q1** (*open*): Can koibl's device runtime be built as a cuda-lite kernel without forking it? Is cuda-lite's tile start-up compatible with koibl's DMEM layout (runtime frames, the 1.6 KB free)?
- **R13-Q2** (*open*): How fast are cross-cell remote stores and the round trip of a credit, in cycles? `interpod` can be extended to measure it.
- **R13-Q3** (*tentative*, *Claude*): The bridge queue is single-producer per ring. Is that enough for koivg, or do draws in several cells need to feed one fine stage? The row interleave suggests one ring per (producer cell, fine instance) pair is enough.
- **R13-Q4** (*open*): Does the 4-cell model's speed hold when every tile is busy? `test_empty_parallel` runs one cell at a time and the cells are mostly idle.
