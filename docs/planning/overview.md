# koibl plan: overview

Status: M1–M7 complete (2026-12-28). M3 ([milestone3.md](milestone3.md)): koivg on koibl, byte-identical on the board, with 4 KB of streaming queues on every scene, against 53 KB–5.7 MB on the GPU. M4 ([milestone4.md](milestone4.md)): one koibl graph across four cells in simulation, through send/recv bridges. M5 ([milestone5.md](milestone5.md)): koivg's draw step split into geom → band with `koibl_yield`, byte-identical on x86, on the board and across four cells. After M5, ordered queues ([R15](../research/r15-ordered-queues.md), *from user*): tickets, a chunk pool and monoid/concatenation joins in koibl.h; kvg2 on them is byte-identical and up to 25% faster when paths are uneven, and splitting long paths into blocks of curves (step 4) takes another 10% off. A CPU runtime for testing ([bringup.md](../bringup.md) B27, *from user*): x86 `koibl_run` runs the worker loop and the tiles' queues on threads, with a deadlock watchdog and random interleavings (`scripts/koibl-cpu-test.sh`). M6 ([milestone6.md](milestone6.md), *from user*): every stage is written in blocking style, a loop whose `koibl_pop` and `koibl_emit` wait, run as a coroutine over the same scheduler; step functions and `koibl_deep_call` are gone from the API. M7 ([milestone7.md](milestone7.md), *from user*): the host is a stage; `koibl_start` returns the host's `koibl_io`, and the host feeds and reads queues with `koibl_emit`/`koibl_pop`/`koibl_close` while the graph runs, until it closes them (`koibl_wait`). On x86, the board and across cells in simulation (replicant patch 0004). M8, M9, M12 and M13 complete (2026-12-29): koiblcc builds the tile program itself; the ARM is the host of a 4×2 mesh; one program carries the CPU and HammerBlade backends (`koibl_api`); two cells of 2×2 run on the KV260 (`manycore2c`), now the test bed for everything. M10 (2026-12-29): parallel scans and concatenation benchmarked; no single winner, kvg2 keeps its join. M11 (2026-12-29): `koibl_io` has a block per port of the host's chosen kind, `mpmc` or `spsc`; bridges and host queues are `spsc` stages, single-instance producers and consumers use the bridge ring directly, and stages may write through spans, checked by a debug build. `spmc` was measured and dropped as a default, and is kept as an experiment behind `-DKOIBL_SPMC`. After M11: direct host-queue ports and a DRAM spill for bridge rings. M14 ([milestone14.md](milestone14.md), *from user*, done 2026-12-30): stage protos (a function and its initial state, with cell and tile rectangles on the graph's grid of cells and instances per cell); ready masks in DRAM replace the worker's stage table in tile memory, and the queue-slot and stage limits are gone. kvg D4 F4 now runs across both cells. The runtime's microbenchmarks are 1.2–1.65× slower than on the old scan (the I-cache), and real programs are within 3%.

**Provenance and status labels used in this plan**

- *From user*: decided by the project owner.
- *From Claude*: proposed and decided by Claude. *From user:* Claude makes the decisions the milestones need along the way and reports them at the end. So these are decisions, not proposals, but the owner may revisit any of them.
- *From the PhD thread*: from the Mac-side PhD thread's reviews. Not decided unless also marked *from user*.
- *From research*: measured or documented in a research document; the document is linked.
- *Assumed* / *tentative* / *open*: we are proceeding on it but might change our minds / a leaning, not yet agreed / not decided.

## Contents

- [1. What koibl is](#1-what-koibl-is)
- [2. How the work proceeds](#2-how-the-work-proceeds)
- [3. Milestones](#3-milestones)
  - [3.1 M1: the runtime in C, and microbenchmarks](#31-m1-the-runtime-in-c-and-microbenchmarks)
  - [3.2 M2: koibl, the graph API and its compiler plugin](#32-m2-koibl-the-graph-api-and-its-compiler-plugin)
  - [3.3 M3: koivg's stages on koibl](#33-m3-koivgs-stages-on-koibl)
  - [3.4 M4: one koibl graph across several cells](#34-m4-one-koibl-graph-across-several-cells)
  - [3.5 M5: koivg's draw step as a koibl pipeline](#35-m5-koivgs-draw-step-as-a-koibl-pipeline)
- [4. Decisions this plan starts from](#4-decisions-this-plan-starts-from)
- [5. Design shared by all milestones](#5-design-shared-by-all-milestones)
  - [5.1 The machine](#51-the-machine)
  - [5.2 Graph execution in one paragraph](#52-graph-execution-in-one-paragraph)
  - [5.3 Repository layout](#53-repository-layout)
  - [5.4 How we measure](#54-how-we-measure)
- [6. Open questions](#6-open-questions)
- [Appendix A. Research documents](#appendix-a-research-documents)
- [Appendix B. Measurements so far](#appendix-b-measurements-so-far)

## 1. What koibl is

*From user:* **koibl** is a programming system for HammerBlade in which a program is a **graph of stages connected by bounded queues**, scheduled on the device. It's inspired by GRAMPS ([R7](../research/r7-related-work.md#pipelines-with-bounded-queues)). The goals:

- **Bounded memory:** large vector-graphics scenes render without allocating every intermediate buffer for the worst case, as GPU renderers such as koivg do today ([R6](../research/r6-koivg-anatomy.md#overflow-how-memory-is-sized-today)). Data stays in on-chip memory when it can and spills to DRAM when it must.
- **Easier programs:** stages, queues and sort/join stages replace hand-managed buffers and launch sequences.
- **Scheduling on the device,** with quick per-frame readback.
- **A stated forward-progress guarantee.** *From user:* it's required for the thesis and the algorithms built on koibl ([R4](../research/r4-forward-progress.md)).

*From user:* the work is part of a PhD on GPU and manycore scheduling, positioned as "SPMD extended with structure and communication between workers". The end goal is **koivg's 2D rendering pipeline running as a koibl graph on HammerBlade**, written out as a PNG.

*From user:* koibl is graph-only. There is no GPU-style kernel model (workgroups, barriers, shared memory, subgroups), because it doesn't fit tiles with 4 KB of memory and would be extra work for no research value.

## 2. How the work proceeds

*From user:*

1. Each milestone has its own document, `milestone{n}.md` in this folder.
2. Milestones are done one at a time, in order.
3. Before a milestone starts, its open questions and the research it needs are identified, and its document is brought up to date.
4. Research results go in `docs/research/*.md`.
5. Claude works through all the milestones, makes the decisions they need, and reports the decisions at the end.

## 3. Milestones

![Milestones M1 to M5 in order](img/overview-milestones.svg)

*From Claude* (the owner asked Claude to choose the order): measure first, then design the API around the measurements, then port the real workload.

### 3.1 M1: the runtime in C, and microbenchmarks

Write the device runtime as a plain C library for the tiles, with no compiler work:
- persistent workers;
- the queue designs from [R5](../research/r5-queues.md);
- a scheduler that follows the progress rules in [R4](../research/r4-forward-progress.md#rules).

Measure the costs the API design depends on, reproduce the bounded-queue deadlock and show the rules remove it, and run a small hand-written graph on the board. BlackParrot takes over as host at the end of M1.

Done when: the microbenchmarks have numbers on the board, and a three-stage hand-written graph runs correctly on the board with 1–4 worker tiles and with BlackParrot as host. Design: [milestone1.md](milestone1.md).

### 3.2 M2: koibl, the graph API and its compiler plugin

*From user:* a plain C library with **single-source programs**: one C file holds the host code (the graph) and the stage code (the tiles). The source is compiled by a **new Clang plugin built on koicc's architecture**, not by koicc itself, and the plugin comes in M2.

Stages are `State` + `step` functions ([R4](../research/r4-forward-progress.md#stages-as-state-and-step)). The host builds the graph and runs it. Queues, reserve/commit, yield, spill, and the number of resident tiles are part of the API.

Done when: M1's hand-written graph is rewritten as a single koibl source file and gives the same results. Design: [milestone2.md](milestone2.md).

### 3.3 M3: koivg's stages on koibl

*From user:*
- copy koivg into this project;
- port its stages to koibl, starting from **koivg's CPU backend** (serial C per stage, closer to what a tile runs than the GPU kernels);
- render a scene to a PNG.

The baseline, also *from user*:
- the **same stages in bulk mode** on the board: one stage at a time over full worst-case buffers, as koivg works on GPUs today;
- **koivg's buffer high-water marks on the RTX 2080** as the external memory reference.

The CPU backend's output is the image reference. The sort/join strategy ([R4-Q2](../research/r4-forward-progress.md#open-questions)) is chosen here.

Done when: a koivg scene renders on the board through koibl and matches the CPU backend's image, and memory use is reported against both baselines. Design: [milestone3.md](milestone3.md), from research [R11](../research/r11-koivg-cpu-backend.md). *From Claude:* the sort/join is an ordered merge in the fine stage, with strips binned by tile row in the draw stage ([R11](../research/r11-koivg-cpu-backend.md#draw-order-the-ordered-merge)).

### 3.4 M4: one koibl graph across several cells

*From user* (2026-12-27): scale out by simulating several HammerBlade cells on a large CPU, not by FPGAs; "we really want to show multiple cells working together" ([R12](../research/r12-scale-out.md)). M4 runs one koibl graph over the cells of bsg_replicant's 4-cell Verilator machine, with an x86 host, and queues between cells in tile memory ([R13](../research/r13-multi-cell.md)). koivg's draws and fine stages go in different cells. Design: [milestone4.md](milestone4.md).

Left for later, from the earlier outline (*from user:* hardware changes are optional, with a software baseline always required): a 16 × 8 cell, a bigger board configuration, hardware queue features ([R5-Q3](../research/r5-queues.md#open-questions)), frame-level graph control by the host, and koicc-style lowering of `koibl_yield()`.

### 3.5 M5: koivg's draw step as a koibl pipeline

*From user* (2026-12-27), on M3: "So this is just to get something rendering?" M3's draw stage does flatten, tile, sort and strips for a whole draw in one step. M5 splits it at koivg's largest buffer, the tiles: `geom` (flatten and tile walk) sends tile records by row band to `band` stages (sort, strips, blend, encode). Flattening runs koivg's code unchanged and stops when its line window fills through `koibl_yield`, context save/restore on the instance's DRAM stack ([R14](../research/r14-draw-stage-split.md)). Design: [milestone5.md](milestone5.md).

### 3.6 M6: stages in blocking style

*From user* (2026-12-28): "Definitely switch to blocking style away from the state monads. This is much easier code to read and maintain." Each stage is a plain loop; `koibl_pop` waits for input and returns 0 at end of stream, `koibl_emit` waits for room. Underneath, a stage is a coroutine that a step resumes until it waits, on a DRAM stack by default, so the worker loop, the queues and R4's guarantee are unchanged. Design and measurements: [milestone6.md](milestone6.md).

### 3.7 M7: the host as a stage

*From user* (2026-12-28): "There should be input and output queues that are driven by the host. A graph can have multiple host-managed input and output queues," and "Can we reuse koibl_io, koibl_emit, koibl_pop, koibl_close for the queue operations, and just define them differently on host/device?" `koibl_host_stage(g)` gives the host a stage outside the scheduler; its queues reach the graph through rings and the tiles' send and recv steps (or directly, under `koibl_run_host`). `koibl_close` also ends one output of a device stage early. Design: [R17](../research/r17-host-queues.md); plan and measurements: [milestone7.md](milestone7.md).

### 3.8 M8: koiblcc builds the tile program on its own

koiblcc compiles and links the tiles' program with HammerBlade's GCC and bsg_manycore's tile pieces, vendored in `dependencies/bsg_manycore`, instead of bsg_manycore's spmd makefiles. Design and measurements: [milestone8.md](milestone8.md).

### 3.9 M9: the ARM as host, and a bigger mesh

The KV260's A53 drives the tiles through bsg_replicant's cuda-lite runtime (`board/zynq-replicant`), so a bitstream without BlackParrot fits a 4×2 mesh at 40 MHz. Design and measurements: [milestone9.md](milestone9.md).

### 3.10 M12: one program, several backends

*From user* (2026-12-29): "Build a similar koibl_api struct that manages a CPU or HammerBlade runtime, that is configurable." `koibl_api` follows koivg's `kvg_api`. One host binary has the CPU and HammerBlade backends and picks one when it runs: the options, then `KOIBL_BACKEND`, then hb if it starts, then cpu. koiblcc builds the CPU program by default. Design and measurements: [milestone12.md](milestone12.md).

### 3.11 M13: two cells on the FPGA

*From user* (2026-12-29): "configure the HammerBlade grid to be 2 cells of 2x2 tiles, so we can run multi-cell tests on the FPGA." It replaces the multi-cell simulator, which is no longer run (*from user*: "Don't bother with hardware simulation tests anymore"). Done: the bitstream meets 40 MHz, and koibl's multi-cell programs pass on the board in seconds. Plan and results: [milestone13.md](milestone13.md).

### 3.12 M14: stage protos and ready masks

*From user* (2026-12-30): "I think we need to get rid of the table from tile memory entirely. What about an array of ready-to-run stages in DRAM?", and stage protos placed by cell and tile rectangles. Done: a graph is built from protos on a grid of cells, a tile runs the stages its ready masks in DRAM say may run, copying one descriptor at a time, and no stage or queue limit is left. Plan and results: [milestone14.md](milestone14.md).

### 3.14 M16: koibl on hardware contexts

*From user*: "I want two versions of koibl.h", one for the stock machine and one for ours, the new one "under a macro guard". `-DKOIBL_HWCTX` runs koibl's stages in design D's contexts (R19) and its queues on lanes, also between cells, and idle tiles steal steps. The board set takes 0.75× vanilla's cycles (geometric mean). Plan and measurements: [milestone16.md](milestone16.md).

### 3.13 M15: koibl's scheduler in RTL

Closed at H3 (*from user*): design D (M16) replaces it.

*From user*: "What about moving parts of the scheduler into RTL, like queues or the masks?" A scheduler unit beside every tile, which holds the ready bits of the stages pinned to it, then a table of the queues each tile owns. The tile I-cache stays 4 KB (*from user*). Plan: [milestone15.md](milestone15.md).

### 3.13 M10 and M11: parallel scans, and a library of queue kinds

M10 benchmarks alternatives to the single-owner ordered join ([milestone10.md](milestone10.md)). M11 gives `koibl_io` typed handles over queue kinds (`mpmc`, `spsc`; `spmc` was measured, dropped as a default and kept behind `-DKOIBL_SPMC`) that the host chooses ([milestone11.md](milestone11.md)). The order is M12, M13, M10, M11 (*from user*).

## 4. Decisions this plan starts from

| Topic | Decision | Source |
|---|---|---|
| Programming model | Graph of stages with bounded queues, GRAMPS as inspiration; graph-only, no GPU kernel model | *From user* |
| Name | koibl (library prefix `koibl_`) | *From user* |
| Source files | Single C source for host and stages; a new Clang plugin on koicc's architecture (in M2); a plain C library | *From user* |
| Host | BlackParrot (RV64) is the host; the ARM only runs whole programs (loads, starts, collects output). During M1 the ARM drives the tiles until BlackParrot takes over. | *From user*; M1 order *from Claude* |
| Topology | The host can change the graph's topology. Frame-level control by BlackParrot is deferred. Cell-level topology is managed by a tile on the Cell. | *From user* |
| Forward progress | A stated, proven guarantee is required | *From user* |
| Residency | Must run with fewer resident tiles than stages; the resident count is a setting | *From user* (via the PhD thread) |
| Binning | Bin as early in the pipeline as possible | *From user* (via the PhD thread) |
| Spilling | Spill to DRAM, keep data on chip when possible | *From user* |
| Workload | koivg, our own copy, ported from its CPU backend; its CPU backend kept as the port source and image reference; hybrid backend removed | *From user* |
| Output | PNG | *From user* |
| Baseline | Bulk mode on the board, plus RTX 2080 high-water marks | *From user* |
| Hardware | KV260 and Verilator simulation only | *From user* |
| Hardware changes | Optional koibl features; software baseline required first | *From user* |
| Benchmarks | Microbenchmarks first, to develop the APIs; benchmark suites later | *From user* |
| Upstream code | Changes go in `patches/`, never as edits in submodules | *From user* |

## 5. Design shared by all milestones

### 5.1 The machine

![The KV260's FPGA holds a 2 by 2 tile array with four vcaches and BlackParrot; the ARM sends packets in; all vcaches reach the board's DRAM](img/overview-machine.svg)

*From research* ([R3](../research/r3-tile-execution-model.md), [R1](../research/r1-blackparrot-host.md), [bringup.md](../bringup.md)):

| Part | What it gives koibl |
|---|---|
| 4 tiles (2 × 2), 20 MHz | RV32IMAF cores. **4 KB data memory each,** shared by the stack, globals and on-chip queues. 4 KB instruction cache each, filled from DRAM. |
| Mesh network | Remote loads and stores to any tile's memory or any vcache. A tile can sleep in `lr.w.aq` until another tile stores to its word: 10 cycles one way. |
| 4 vcaches, 8 KB each | The only path to DRAM. `amoadd`, `amoswap`, `amoor`; no compare-and-swap. No IPOLY hashing, so data can be placed in a chosen bank. |
| BlackParrot | The host. Reaches any tile with uncached loads and stores; its DRAM goes through the same vcaches; its own caches aren't coherent with the tiles. |
| ARM | Linux. Loads programs (NBF), starts the system, collects output. |
| DRAM | 512 MB of the board's DDR (a u-dma-buf; the vcache DMA windows span 8 × 64 MB), also mapped by the ARM |

### 5.2 Graph execution in one paragraph

*From Claude* (details in [milestone1.md](milestone1.md)), following [R4](../research/r4-forward-progress.md) and [R5](../research/r5-queues.md):
- Every tile runs one **worker loop**: pick a runnable stage, reserve its output space, run one `step`, commit, repeat.
- A stage's `State` lives in DRAM between steps, so any tile can run any stage, and there can be more stages than tiles.
- Queues are rings in tile memory when one tile consumes them, and rings in DRAM when many do. They spill to DRAM when full.
- No step ever waits for work that might not be scheduled. That rule, plus room reserved for each step's output, gives the progress guarantee for acyclic graphs. Sorts and joins need the extra rules in [R4](../research/r4-forward-progress.md#where-it-breaks).

### 5.3 Repository layout

*From Claude.* Folders are added when a milestone first needs them.

| Folder | Contents | First used |
|---|---|---|
| `koibl/koibl.h` | The whole runtime in one header, as koicc's `koi.h`: the API, then after `KOIBL_IMPLEMENTATION` the tiles' worker loop, queues and main, and every host platform (BlackParrot, x86, cuda-lite) (C; bringup.md B29) | M1 |
| `koibl/koibl.c` | `KOIBL_IMPLEMENTATION` plus `#include "koibl.h"`: what koiblcc compiles for each target | M1 |
| `bench/manycore/` | Microbenchmark programs, one folder each (as `wake_latency`) | M1 (exists) |
| `tests/` | Programs that check results on the board and in simulation | M1 |
| `koibl/plugin/`, `koibl/driver/` | The Clang plugin and compiler driver | M2 |
| `dependencies/koivg/` | Our copy of koivg | M3 |
| `scripts/` | Build, simulation and board scripts (`hb-sim.sh`, `hb-board.sh`, …) | exists |
| `patches/` | Patches to upstream submodules | exists |

### 5.4 How we measure

*From research* ([bringup.md, B1](../bringup.md)): the tiles have no cycle counter. Timing uses **marker packets**:
- a tile stores to a host address at the start and end of a phase;
- the ARM timestamps each packet with `CLOCK_MONOTONIC` (patch 0001);
- a phase repeats many times (typically 10⁵), and the result is reported in 20 MHz cycles per operation.

B1 showed this is repeatable to 0.01 cycle. Verilator runs of the same program give exact cycle counts for checking.

## 6. Open questions

None at this level. Each milestone document has its own.

## Appendix A. Research documents

| ID | Document | Topic |
|---|---|---|
| R1 | [r1-blackparrot-host.md](../research/r1-blackparrot-host.md) | BlackParrot as the host: address map, shared DRAM, what a host runtime needs |
| R2 | [r2-koicc-backend.md](../research/r2-koicc-backend.md) | koicc's architecture (the model for koibl's plugin in M2) |
| R3 | [r3-tile-execution-model.md](../research/r3-tile-execution-model.md) | One tile, the memory system, atomics, ordering, CUDA-Lite's launch path |
| R4 | [r4-forward-progress.md](../research/r4-forward-progress.md) | Forward progress for bounded-queue pipelines; stages as state + step |
| R5 | [r5-queues.md](../research/r5-queues.md) | Queues without compare-and-swap |
| R6 | [r6-koivg-anatomy.md](../research/r6-koivg-anatomy.md) | koivg's stages, buffers and overflow handling |
| R7 | [r7-related-work.md](../research/r7-related-work.md) | Related work (first pass, citations unchecked) |
| R10 | [r10-single-source.md](../research/r10-single-source.md) | One C file for BlackParrot and the tiles: the plugin, stripping, shared layouts (M2) |
| R11 | [r11-koivg-cpu-backend.md](../research/r11-koivg-cpu-backend.md) | koivg's CPU backend and its mapping onto a koibl graph; draw order without a sort (M3) |
| R12 | [r12-scale-out.md](../research/r12-scale-out.md) | Hardware for several cells; context save/restore |
| R13 | [r13-multi-cell.md](../research/r13-multi-cell.md) | koibl across cells in simulation: addressing, bridge queues, an x86 host (M4) |
| R14 | [r14-draw-stage-split.md](../research/r14-draw-stage-split.md) | Splitting koivg's draw step into stages; koibl_yield for flattening (M5) |
| R15 | [r15-ordered-queues.md](../research/r15-ordered-queues.md) | Out-of-order work and in-order joins: ticketed fan-out, the monoid join, concatenation as ordered join |
| R16 | [r16-actor-model.md](../research/r16-actor-model.md) | koibl as an actor system: what to take from Akka (dispatcher throughput, routers, priority, resizing, fusion, sharding) |
| R17 | [r17-host-queues.md](../research/r17-host-queues.md) | The host as a stage: host-fed and host-read queues through the stage API, `koibl_close`, graphs that run until the host closes (built in M7) |
| R18 | [r18-queue-library.md](../research/r18-queue-library.md) | A library of queue kinds behind the stage API, chosen by the host: in-place single-producer queues, broadcast, ordered (direction, not scheduled) |
| R19 | [r19-one-cycle-scheduling.md](../research/r19-one-cycle-scheduling.md) | Scheduling a tile's stages in one cycle from queue readiness: 8 resident hardware contexts a tile and queue counters pushed to them; a 2-cycle switch, and work stealing that respects stage masks, in RTL and measured on the KV260 (rtl/koibl_ctx) |

## Appendix B. Measurements so far

| ID | What | Result | Source |
|---|---|---|---|
| B1 | Tile-to-tile wake round trip | 1 hop: 22.99 cycles polling, 20.00 with `lr.w.aq`; 2 hops: 25.00 / 22.00 | [bringup.md](../bringup.md) |
