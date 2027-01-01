# Milestone 4: one koibl graph across several HammerBlade cells

Status: **done** (2026-12-28). Open: M4-I1 (store round trip) and M4-I3 at larger scenes need a bigger machine than the workstation (*from user:* the cloud instance, R12). Everything below is *from Claude* unless marked otherwise. *From user:* Claude makes the milestones' decisions and reports them at the end. Labels are explained in [overview.md](overview.md).

## Contents

- [1. Goal](#1-goal)
- [2. Decisions this milestone starts from](#2-decisions-this-milestone-starts-from)
- [3. Phases](#3-phases)
- [4. Design](#4-design)
  - [4.1 The machine and the host](#41-the-machine-and-the-host)
  - [4.2 Cells in the koibl API](#42-cells-in-the-koibl-api)
  - [4.3 Bridge queues](#43-bridge-queues)
  - [4.4 koivg across cells](#44-koivg-across-cells)
  - [4.5 Code layout](#45-code-layout)
- [5. Investigations](#5-investigations)
- [6. Open questions](#6-open-questions)

## 1. Goal

*From user:* "we really want to show multiple cells working together", in simulation: on the workstation first, then on a large cloud CPU the user will provide.

Done when:
1. A koibl graph whose stages are placed in **two or more cells** runs in the multi-cell simulator, with queues between cells, and gives the same result as on x86.
2. koivg's M3 graph runs with its draw stages and fine stages in **different cells**, and its image is **byte-identical** to the CPU backend's.
3. Simulation speed and cross-cell queue costs are measured, so the cloud runs can be sized.

## 2. Decisions this milestone starts from

- *From user:* multi-cell means Verilator simulation, not FPGAs ([R12](../research/r12-scale-out.md)). *From research* ([R13](../research/r13-multi-cell.md), [bringup.md B16](../bringup.md#multi-cell-hammerblade-in-verilator-on-the-workstation)): bsg_replicant's `bigblade-verilator` platform runs 4 cells on the workstation at about 2.8 K cycles/s, and tiles store into other cells' tile memory (`tests/multicell/interpod`).
- *From research* (R13): a tile's DRAM addresses always mean its own cell's DRAM. So **a queue between cells lives in a tile's DMEM**, reached through a global address.
- *From Claude:* the host is **x86 through cuda-lite**, bsg_replicant's host library. It loads each cell's tile program, copies memory, and launches all cells together. No BlackParrot in this machine. koibl's launch becomes one cuda-lite kernel per cell: koibl's worker loop.
- *From Claude:* stage code doesn't change. Placement is a host decision (`koibl_place`). One source file still builds for x86 (`koibl_run_host`), the board and the simulator.
- *Tentative:* `koibl_yield` (context save/restore, [R12](../research/r12-scale-out.md#context-saverestore)) is P5. It matters most when stages outnumber tiles, which cells make less pressing. It's the first thing to cut if time runs short.

## 3. Phases

![An x86 host builds one koibl graph and launches each cell's share; draw stages run in cell 0 and fine stages in cell 1; their queue is a koibl_mpmc in a cell-1 tile's DMEM that cell 0 writes with remote stores](img/m4-cells.svg)

| Phase | Status | Where |
|---|---|---|
| P1 koibl on one cell of the simulator: the `hb` host backend | Done ([bringup.md B17](../bringup.md#b17-koibl-on-the-simulator-one-cell-then-four)) | `koibl/host/hb/`, `koibl/device/koibl_main.c` (`KOIBL_CUDA`), `koiblcc --hb` |
| P2 cells: `koibl_place`, per-cell descriptors, bridge queues; G1 across cells | Done (4 cells; B17) | `koibl/`, `tests/g1_koibl/` |
| P3 koivg across cells, bit-exact | Done with M5's graph (`tests/kvg2`): 4 cells, PNG identical ([B23](../bringup.md)). M3's graph across cells was stopped after 3.5 h of simulation | `tests/kvg/`, `tests/kvg2/` |
| P4 measurements: sim speed with all tiles busy, bridge queue costs, D/F per cell | Done in part: G1 per item across cells 216 vs 139 cycles (B17); kvg2 4 cells vs 1, 3.35M vs 3.64M; sim speed 1.8K cycles/s with 16 busy tiles, ~1K with 32 (B23) | `tests/multicell/`, `bringup.md` |
| P5 *(tentative)* `koibl_yield` | Done in M5 P1 ([milestone5.md](milestone5.md)) | `koibl/device/` |
| P6 write-up | Done (B16, B17, B23) | `docs/` |

- **P1.** `tests/g1_koibl` (the M2 graph) built with `koiblcc --hb` runs on one cell and matches its x86 result. This answers R13-Q1.
- **P2.** The same graph with its source stages in cell 0 and its sinks in cell 1. Then all 4 cells.
- **P3.** koivg with draws in cell 0 and fine instances in cells 1–3, on `shapes-16` at 128×128 and 256×256. Compare the PNG with `kvg-tool`.
- **P4.** `interpod` extended to time a store round trip and a bridge queue's throughput (R13-Q2). The 4-cell model's speed when every tile works (R13-Q4).

## 4. Design

### 4.1 The machine and the host

- Machine: `pod_X2Y2_ruche_X4Y2_hbm`, 4 cells of 4×2 tiles. koibl uses one tile group per cell, of all 8 tiles, so up to **8 workers per cell**.
- `koibl/host/hb/koibl_hb.c` implements koibl's host API (as `koibl/host/bp` does on BlackParrot):
  - `koibl_alloc` → `hb_mc_device_pod_malloc` in the stage's cell (default cell 0); `koibl_write`/`koibl_read` → `hb_mc_device_pod_memcpy_*`.
  - `koibl_run` lays out each cell's descriptor, States and in-cell queues in that cell's DRAM, enqueues `koibl_kernel(desc)` on every cell that has stages, and runs them all with `hb_mc_device_pods_kernels_execute`.
  - `main` comes from cuda-lite's `declare_program_main`; the program's own `main` is renamed `koibl_main_` at compile time.
- `koibl/device/koibl_main.c`, with `KOIBL_CUDA`: `koibl_kernel(desc)`. Tile 0 builds the stage table (`setup`, as in `koibl_main.c`), the tile group barrier, workers run `koibl_worker`, a barrier, tile 0 stores the error code into the descriptor. The plugin's generated `main` is left out under `KOIBL_NO_MAIN`.
- Floats stay IEEE: cuda-lite's `riscv.mk` builds with `-ffast-math`; koiblcc's `--hb` build adds `-fno-fast-math` after it.

### 4.2 Cells in the koibl API

| Addition | Meaning |
|---|---|
| `koibl_place(stage, cell)` | The stage runs on cell `cell`'s workers. Default 0. |
| `koibl_alloc_in(cell, bytes)` | A buffer in that cell's DRAM. `koibl_alloc` is `koibl_alloc_in(0, …)`. |
| `koibl_cells()` | Cells in the machine: 1 on the board and x86. |

On the board and x86, `koibl_place` and `koibl_alloc_in` ignore the cell, so programs stay portable.

### 4.3 Bridge queues

*Revised in P2.* The first design put a cross-cell queue's `koibl_mpmc` in a consumer-cell tile's DMEM. It stopped on a hardware assertion: **a tile's memory takes remote loads and stores, but no remote atomics**. An `amoswap` to a tile is a lock, and any other AMO is an error (`bsg_manycore_endpoint_standard.sv:232-273`). koibl's queues need `amoadd`. And a tile's DRAM addresses only reach its own cell ([R13](../research/r13-multi-cell.md#what-the-hardware-gives-us)). So a queue between cells is now a **bridge** of two runtime stages, which the host inserts (`koibl/device/koibl_bridge.c`, `koibl/host/hb/koibl_hb.c`):

```
producers -> q_p (DRAM, cell p) -> send ==ring==> recv -> q (DRAM, cell C) -> consumer
```

- **One `send` per producer cell, one `recv` per send.** The ring sits in `koibl_bridge_arena`, in the DMEM of a tile in cell C, at a global address. A worker claims a stage before stepping it, so each ring has one writer and one reader and needs only loads, stores and fences.
- **Whole commits.** A producer's commit lands in `q_p` at once. `send` takes the items up to the queue's tail, so it moves only whole commits (until 2026-12-31 it took `ready` items, which can end inside a commit: [milestone16.md 4.4](milestone16.md#44-a-bug-in-the-bridge-in-vanilla-too)), and writes them as one frame: a length word, then the items. `recv` emits whole frames. The consumer of `q` sees the producer's commits unsplit, as without a bridge, which koivg's records rely on ([milestone3.md 4.3](milestone3.md#43-records-on-the-queues)).
- **Sizes.** A ring is 112 data words plus an 8-word header (480 bytes), so 2 per tile in the 1 KB arena. `q_p` holds 64 items (`KOIBL_BRIDGE_MAX_BATCH`): a producer's bound on a bridged queue must be at most 64, and `q`'s capacity at least 64.
- **Closing.** `send` finishes when `q_p` is closed and empty: it fences, then sets the ring's `closed` word. `recv` reads `closed` before `tail`, and finishes when both say so.
- **Not in bulk mode**, which needs frame-sized queues.
- The extra stages count against a cell's 12, and the extra queues against `KOIBL_MAX_QUEUES` (raised to 32).

### 4.4 koivg across cells

- Cell 0: the scene and the draw stages (*D* ≤ 8).
- Cells 1–3: fine stages. A fine stage's target rows and output rows are in its own cell's DRAM (`koibl_alloc_in`), and the host reads them back from there.
- Every draw → fine queue crosses cells. The draw stage's per-output bound (128 / *F* words) must be at most 64, so *F* ≥ 2.
- Fine stages read the scene and the owner table, so every fine cell gets its own copy; the host writes the owner table to each. It reads each image row from the cell of the fine instance that owns the row's tile row.
- The first check: `shapes-16` at 128×128, *D* = 2 in cell 0, *F* = 3, one fine instance in each of cells 1–3, 8 workers per cell (`-DKVG_SPREAD=1 -DKVG_CONFIGS=2`).

### 4.5 Code layout

| Path | Contents |
|---|---|
| `koibl/host/hb/` | Host backend for bsg_replicant (x86 + cuda-lite) |
| `koibl/device/koibl_main.c` (`KOIBL_CUDA`), `koibl_bridge.c` | `koibl_kernel`, the tiles' entry point under cuda-lite; bridge stages |
| `koibl/driver/koiblcc --hb` | Generates a bsg_replicant example directory |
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
| M4-Q1 | Does koibl's device runtime fit cuda-lite's start-up and DMEM layout? | Resolved (P1): yes. The worker, unchanged, is a cuda-lite kernel; DMEM data ends at 0xa80 with the 1 KB bridge arena |
| M4-Q2 | Are 112-word rings enough for koivg's strip traffic? | Resolved for tile records: kvg2 across 4 cells runs through 6 rings with no stall ([B23](../bringup.md)) |
| M4-Q3 | Rings are spread round robin over a cell's tiles. Does the placement matter? | Tentative; P4 |
