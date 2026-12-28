# Milestone 4: one carp graph across several HammerBlade cells

Status: **in progress** (started 2026-12-27). Everything below is *from Claude* unless marked otherwise. *From user:* Claude makes the milestones' decisions and reports them at the end. Labels are explained in [overview.md](overview.md).

## Contents

- [1. Goal](#1-goal)
- [2. Decisions this milestone starts from](#2-decisions-this-milestone-starts-from)
- [3. Phases](#3-phases)
- [4. Design](#4-design)
  - [4.1 The machine and the host](#41-the-machine-and-the-host)
  - [4.2 Cells in the carp API](#42-cells-in-the-carp-api)
  - [4.3 Bridge queues](#43-bridge-queues)
  - [4.4 koivg across cells](#44-koivg-across-cells)
  - [4.5 Code layout](#45-code-layout)
- [5. Investigations](#5-investigations)
- [6. Open questions](#6-open-questions)

## 1. Goal

*From user:* "we really want to show multiple cells working together", in simulation: on the workstation first, then on a large cloud CPU the user will provide.

Done when:
1. A carp graph whose stages are placed in **two or more cells** runs in the multi-cell simulator, with queues between cells, and gives the same result as on x86.
2. koivg's M3 graph runs with its draw stages and fine stages in **different cells**, and its image is **byte-identical** to the CPU backend's.
3. Simulation speed and cross-cell queue costs are measured, so the cloud runs can be sized.

## 2. Decisions this milestone starts from

- *From user:* multi-cell means Verilator simulation, not FPGAs ([R12](../research/r12-scale-out.md)). *From research* ([R13](../research/r13-multi-cell.md), [bringup.md B16](../bringup.md#multi-cell-hammerblade-in-verilator-on-the-workstation)): bsg_replicant's `bigblade-verilator` platform runs 4 cells on the workstation at about 2.8 K cycles/s, and tiles store into other cells' tile memory (`tests/multicell/interpod`).
- *From research* (R13): a tile's DRAM addresses always mean its own cell's DRAM. So **a queue between cells lives in a tile's DMEM**, reached through a global address.
- *From Claude:* the host is **x86 through cuda-lite**, bsg_replicant's host library. It loads each cell's tile program, copies memory, and launches all cells together. No BlackParrot in this machine. carp's launch becomes one cuda-lite kernel per cell: carp's worker loop.
- *From Claude:* stage code doesn't change. Placement is a host decision (`carp_place`). One source file still builds for x86 (`carp_run_host`), the board and the simulator.
- *Tentative:* `carp_yield` (context save/restore, [R12](../research/r12-scale-out.md#context-saverestore)) is P5. It matters most when stages outnumber tiles, which cells make less pressing. It's the first thing to cut if time runs short.

## 3. Phases

![An x86 host builds one carp graph and launches each cell's share; draw stages run in cell 0 and fine stages in cell 1; their queue is a carp_mpmc in a cell-1 tile's DMEM that cell 0 writes with remote stores](img/m4-cells.svg)

| Phase | Status | Where |
|---|---|---|
| P1 carp on one cell of the simulator: the `hb` host backend | Planned | `carp/host/hb/`, `carp/device/carp_cuda.c`, `carpcc --hb` |
| P2 cells: `carp_place`, per-cell descriptors, bridge queues; G1 across two cells | Planned | `carp/`, `tests/g1_carp/` |
| P3 koivg across cells, bit-exact | Planned | `tests/kvg/` |
| P4 measurements: sim speed with all tiles busy, bridge queue costs, D/F per cell | Planned | `tests/multicell/`, `bringup.md` |
| P5 *(tentative)* `carp_yield` | Planned | `carp/device/` |
| P6 write-up | Planned | `docs/` |

- **P1.** `tests/g1_carp` (the M2 graph) built with `carpcc --hb` runs on one cell and matches its x86 result. This answers R13-Q1.
- **P2.** The same graph with its source stages in cell 0 and its sinks in cell 1. Then all 4 cells.
- **P3.** koivg with draws in cell 0 and fine instances in cells 1–3, on `shapes-16` at 128×128 and 256×256. Compare the PNG with `kvg-tool`.
- **P4.** `interpod` extended to time a store round trip and a bridge queue's throughput (R13-Q2). The 4-cell model's speed when every tile works (R13-Q4).

## 4. Design

### 4.1 The machine and the host

- Machine: `pod_X2Y2_ruche_X4Y2_hbm`, 4 cells of 4×2 tiles. carp uses one tile group per cell, of all 8 tiles, so up to **8 workers per cell**.
- `carp/host/hb/carp_hb.c` implements carp's host API (as `carp/host/bp` does on BlackParrot):
  - `carp_alloc` → `hb_mc_device_pod_malloc` in the stage's cell (default cell 0); `carp_write`/`carp_read` → `hb_mc_device_pod_memcpy_*`.
  - `carp_run` lays out each cell's descriptor, States and in-cell queues in that cell's DRAM, enqueues `carp_kernel(desc)` on every cell that has stages, and runs them all with `hb_mc_device_pods_kernels_execute`.
  - `main` comes from cuda-lite's `declare_program_main`; the program's own `main` is renamed `carp_main_` at compile time.
- `carp/device/carp_cuda.c`: `carp_kernel(desc)`. Tile 0 builds the stage table (`setup`, as in `carp_main.c`), the tile group barrier, workers run `carp_worker`, a barrier, tile 0 stores the error code into the descriptor. The plugin's generated `main` is left out under `CARP_NO_MAIN`.
- Floats stay IEEE: cuda-lite's `riscv.mk` builds with `-ffast-math`; carpcc's `--hb` build adds `-fno-fast-math` after it.

### 4.2 Cells in the carp API

| Addition | Meaning |
|---|---|
| `carp_place(stage, cell)` | The stage runs on cell `cell`'s workers. Default 0. |
| `carp_alloc_in(cell, bytes)` | A buffer in that cell's DRAM. `carp_alloc` is `carp_alloc_in(0, …)`. |
| `carp_cells()` | Cells in the machine: 1 on the board and x86. |

On the board and x86, `carp_place` and `carp_alloc_in` ignore the cell, so programs stay portable.

### 4.3 Bridge queues

- A queue whose producer and consumer stages are in different cells is a **bridge**. Its `carp_mpmc` goes into a queue arena in the DMEM of one tile in the consumer's cell (round robin over tiles), not into DRAM. Its address in the descriptor is the **global** address `{01, y, x, local}`. Global addresses reach the same word from every tile in every cell, so the queue code (`carp_queue.h`) is unchanged.
- In-cell queues stay in DRAM, as now.
- Size: the arena is what DMEM has free, about 1 KB per tile. A `carp_mpmc` is a 224-byte header plus 8 bytes per slot, so a bridge holds up to about 96 slots. A bridge's capacity is checked against its producers' bounds when the graph is laid out.
- Ordering: a producer's commit stores the slots, `carp_fence()`s, then publishes the count. The fence waits until every remote store has been acknowledged, so the consumer never sees the count before the data. This is the same rule as in DRAM.
- Termination: every cell finishes when its own stages are done. A bridge closes the usual way, when its producers in another cell finish.

### 4.4 koivg across cells

- Cell 0: the scene and the draw stages (*D* ≤ 8).
- Cells 1–3: fine stages. A fine stage's target rows and output rows are in its own cell's DRAM (`carp_alloc_in`), and the host reads them back from there.
- Every draw → fine queue crosses cells. The draw stage's per-output bound (128 / *F* words) must fit the bridge capacity.

### 4.5 Code layout

| Path | Contents |
|---|---|
| `carp/host/hb/` | Host backend for bsg_replicant (x86 + cuda-lite) |
| `carp/device/carp_cuda.c` | `carp_kernel`, the tiles' entry point under cuda-lite |
| `carp/driver/carpcc --hb` | Generates a bsg_replicant example directory |
| `scripts/hb-multicell.sh` | Builds and runs it (`run DIR`) |
| `tests/multicell/` | Cross-cell microbenchmarks |

## 5. Investigations

| ID | Investigation | Phase | Research link |
|---|---|---|---|
| M4-I1 | Cross-cell store round trip, and a bridge queue's words per cycle | P4 | R13-Q2 |
| M4-I2 | Simulation speed with every tile busy, 1 to 4 cells active | P4 | R13-Q4 |
| M4-I3 | koivg time: draws in one cell and fine instances in 1, 2 or 3 cells | P4 | — |

## 6. Open questions

| ID | Question | Status |
|---|---|---|
| M4-Q1 | Does carp's device runtime fit cuda-lite's start-up and DMEM layout? | Open; P1 (R13-Q1) |
| M4-Q2 | Are 96-slot bridges enough for koivg's strip traffic, or does the bridge need a DRAM spill in the consumer's cell? | Open; P3 |
| M4-Q3 | Should a cell have more than one bridge home tile, to spread the DMEM and the remote stores? | Tentative: round robin; P4 |
