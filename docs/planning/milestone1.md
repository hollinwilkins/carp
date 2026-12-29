# Milestone 1: the runtime in C, and microbenchmarks

Status: **complete** (2026-12-27): every phase runs on the board; results in [bringup.md B2–B12](../bringup.md#b2b10-m1-microbenchmarks-2026-12-27). Everything below is *from Claude* unless marked otherwise. *From user:* Claude makes M1's decisions and reports them at the end. Labels are explained in [overview.md](overview.md).

## Contents

- [1. Goal](#1-goal)
- [2. Decisions this milestone starts from](#2-decisions-this-milestone-starts-from)
- [3. Phases](#3-phases)
  - [3.1 P1: measurement harness](#31-p1-measurement-harness)
  - [3.2 P2: primitive costs](#32-p2-primitive-costs)
  - [3.3 P3: queues](#33-p3-queues)
  - [3.4 P4: workers, the scheduler and progress](#34-p4-workers-the-scheduler-and-progress)
  - [3.5 P5: a hand-written graph](#35-p5-a-hand-written-graph)
  - [3.6 P6: BlackParrot as host](#36-p6-blackparrot-as-host)
- [4. Design](#4-design)
  - [4.1 The worker loop](#41-the-worker-loop)
  - [4.2 Stages, state and the stage table](#42-stages-state-and-the-stage-table)
  - [4.3 Queues](#43-queues)
  - [4.4 Which stage a worker picks](#44-which-stage-a-worker-picks)
  - [4.5 The test graph G1](#45-the-test-graph-g1)
  - [4.6 How a benchmark reports](#46-how-a-benchmark-reports)
  - [4.7 Code layout](#47-code-layout)
- [5. Investigations](#5-investigations)
- [6. Open questions](#6-open-questions)

## 1. Goal

*From user:* start with microbenchmarks to develop the APIs, and build a software baseline before any hardware changes. M1 builds the device runtime as a plain C library, with no compiler work, and measures what the M2 API design depends on.

Done when:
1. Every microbenchmark in [section 5](#5-investigations) has a number from the board, cross-checked in simulation where it's cheap.
2. The bounded-queue deadlock from [R4](../research/r4-forward-progress.md#why-ticket-order-alone-is-not-enough) is reproduced on the board, and the same program completes once the progress rules are on.
3. The test graph G1 ([4.5](#45-the-test-graph-g1)) gives the right result on the board with 1, 2, 3 and 4 worker tiles. With 1 worker it has more stages than workers.
4. BlackParrot starts G1, passes its parameters and collects its result, with no ARM involvement after loading.

## 2. Decisions this milestone starts from

From the overview's [decisions](overview.md#4-decisions-this-plan-starts-from):
- *From user:* graph-only; bounded queues; forward progress required; fewer resident tiles than stages must work; spill to DRAM but keep data on chip.
- *From user:* BlackParrot is the host. The ARM drives the tiles until P6.
- *From research:* the hardware facts in [R3](../research/r3-tile-execution-model.md) and the queue designs in [R5](../research/r5-queues.md).

## 3. Phases

In order. Each phase ends with something that runs on the board.

| Phase | Status | Where |
|---|---|---|
| P1 measurement harness | Done | `bench/manycore/common/`, `scripts/hb-bench-run.sh` |
| P2 primitive costs | Done | `bench/manycore/prim_*` |
| P3 queues | Done | `koibl/device/koibl_queue.h`, `bench/manycore/q_*` |
| P4 workers, scheduler, progress | Done | `koibl/device/worker.c`, `bench/manycore/{deadlock,park_cost,scan_lookback}` |
| P5 hand-written graph | Done | `tests/g1/` |
| P6 BlackParrot as host | Done | `koibl/host/bp/`, `tests/bp_mmio/`, `tests/g1_bp/` |

### 3.1 P1: measurement harness

- A shared header `bench/manycore/common/bench.h` with:
  - marker stores (start and end of a phase, with a value);
  - a result store (a named 32-bit value);
  - a checksum-mismatch failure path through `bsg_finish`'s fail code.
- `scripts/hb-bench-run.sh PROG [ARGS]` runs a benchmark on the board through `hb-board.sh`, parses the `t_ns=` lines of the log, and prints cycles per operation at 20 MHz. A `--sim` flag runs the same program in Verilator (small iteration counts).
- Results go into `docs/bringup.md`'s Benchmarks section as each phase finishes. That section is the lab notebook.

### 3.2 P2: primitive costs

Measure what every later design pays for ([section 5](#5-investigations), M1-I1 to M1-I5):
- the latency of a remote load, an `amoadd` and a `fence`, to each vcache, on a hit and on a miss;
- the DRAM-address-to-vcache mapping;
- whether same-path stores arrive in order;
- the cost of an instruction-cache miss.

### 3.3 P3: queues

Implement the four queue designs of [R5](../research/r5-queues.md) in `koibl/device/`, each with a throughput benchmark:
- Q1: a single-producer ring in the consumer's tile memory, with batch size `k`, with and without the fence before `tail`;
- Q2: lanes from several producers into one tile, with a doorbell word;
- Q3: a many-to-many DRAM queue with credits, tickets and a sequence word per slot;
- Q4: `amoadd` work counters with chunk size `K`.

A queue test runs a known stream through the queue and checks a checksum on the other side.

### 3.4 P4: workers, the scheduler and progress

- The worker loop, stage table and `step` interface ([4.1](#41-the-worker-loop), [4.2](#42-stages-state-and-the-stage-table)).
- **Deadlock reproduction** (M1-I8):
  - a two-stage pipeline in which workers block waiting for space; it must hang, detected by a host timeout;
  - the same pipeline under the rules (reserve before run, never wait, capacity ≥ step bound); it must finish.
- **Park and resume cost** (M1-I9): the cost of moving a stage's `State` between DRAM and a tile, plus the instruction-cache refill when a worker switches stage, for several `State` sizes.
- **Decoupled look-back scan** (M1-I10) as a progress test of a wait on a lower ticket, with 1–4 workers.

### 3.5 P5: a hand-written graph

G1 ([4.5](#45-the-test-graph-g1)) written directly against the M1 runtime:
- run with 1–4 workers and several queue capacities;
- each run's result is checked against a checksum the host computes;
- also run in **bulk mode** (each stage over its whole input into a DRAM buffer, one stage at a time), to compare memory and time. This is a first look at the M3 baseline idea.

### 3.6 P6: BlackParrot as host

Answer [R1](../research/r1-blackparrot-host.md)'s questions on the board (M1-I11 to M1-I13), then:
- a small BlackParrot C library (`koibl/host/bp/`) that writes tile configuration words with uncached stores and waits on a completion word. *Changed in P6:* the word is in tile 0's memory, polled by BlackParrot, because tiles cannot reach BlackParrot's scratchpad (M1-I12);
- a BlackParrot program that sets G1's parameters, starts the workers and reads the result.

## 4. Design

### 4.1 The worker loop

![The pipeline graph above; below, every tile runs the same four-step worker loop and reads the stage table in DRAM](img/m1-worker-loop.svg)

Every tile runs the same loop:
1. **Pick** a runnable stage ([4.4](#44-which-stage-a-worker-picks)). Runnable means it has input (or is a source with work left, or has closed inputs and state to flush), **and** each output queue has room for the stage's per-step bound `b`.
2. **Reserve** `b` output slots on each output queue. If a reservation fails because another worker took the space, release what was taken and go back to step 1.
3. **Run one `step`.** It reads input, emits at most `b` items per output, updates `State`, and returns without waiting on other stages.
4. **Commit** the emitted items, return unused reservations, and save `State`.

When no stage is runnable and work remains, the worker sleeps briefly (polls). When every stage reports done, the workers stop and tile 0 reports.

### 4.2 Stages, state and the stage table

```c
typedef enum { KOIBL_CONTINUE, KOIBL_DONE } koibl_status;
typedef koibl_status (*koibl_step_fn)(void *state, koibl_io *io);
```

- `koibl_io` gives the step its input queues (with what's available) and its output reservations.
- The stage table is an array in DRAM. Each entry holds:
  - the step function;
  - `State` (its DRAM address and size);
  - input and output queues;
  - `b` per output;
  - a claim word.
- **One worker at a time per stage instance in M1.** A worker claims a stage with `amoswap` on its claim word, so `State` never races. Stages that are safe to run on several workers at once (stateless ones) get several instances in the table.
- `State` is copied into a buffer in tile memory for the step when it's small (≤ 256 B), otherwise used in place in DRAM. The cost of each is measured in M1-I9.
- Function pointers are fine here: this is plain C on the tiles, outside any device-language rules.

### 4.3 Queues

From [R5](../research/r5-queues.md):

| Use in M1 | Design |
|---|---|
| A queue with one consumer instance | Q1 ring in the consumer's tile memory, when the consumer is pinned to one tile; otherwise Q3 |
| A queue whose consumer can run on any worker | Q3 in DRAM |
| A stage over an array already in memory | Q4 counter |

Pinning a stage to a tile is what makes tile-memory rings usable. M1 measures both pinned and floating schedules on G1 (M1-I14).

### 4.4 Which stage a worker picks

- **Downstream first** (GRAMPS's static priority): stages are ordered in reverse topological order, and a worker takes the first runnable one. This keeps queues short. Correctness doesn't depend on it ([R4](../research/r4-forward-progress.md#what-each-fix-costs)).
- To spread workers, each worker starts its scan at a different offset among stages of equal priority.

### 4.5 The test graph G1

A small graph with the shape of a renderer's front end, minus the geometry:

```
source ──▶ expand ──▶ bin ──▶ accumulate[k]  (k sink instances, one per key range)
```

| Stage | Does | State | Output bound |
|---|---|---|---|
| source | Emits item ids 0 … N−1 | cursor | `b` items per step |
| expand | Each item becomes 0–M sub-items, chosen by a hash (variable output, like flatten) | cursor within the current item | `b` per step |
| bin | Sends each sub-item to the queue of its key range (like binning to tiles) | none | `b` per output |
| accumulate | Sums values per key into a small table | the table | none (sink) |

The expected sums are computed on the host from the same hash. G1 has no join, so the guarantee in [R4](../research/r4-forward-progress.md#the-guarantee-for-acyclic-pipelines) covers it. Joins and sorts come with M3's real stages.

### 4.6 How a benchmark reports

- A benchmark stores marker packets to host EPAs:
  - `0x1300 + 4p` at the start of phase `p`;
  - `0x1380 + 4p` at its end;
  - each with the iteration count as payload.
- The ARM's `ps` prints each with a `t_ns=` timestamp (patch 0001). Cycles per operation = (end − start) × 20 MHz / count ([overview 5.4](overview.md#54-how-we-measure)).
- Results that aren't times (checksums, counts) are stores to `0x1400 + 4i`.
- Failure is `bsg_fail()`, which `ps` reports.

### 4.7 Code layout

| Path | Contents |
|---|---|
| `koibl/include/koibl_dev.h` | Device runtime API: primitives, queues, stage table, worker |
| `koibl/device/prim.h` | Inline wrappers for `amoadd`, `amoswap`, `fence`, `lr.w.aq` sleep, remote pointers |
| `koibl/device/queue_ring.c`, `queue_lanes.c`, `queue_mpmc.c` | Q1–Q3 |
| `koibl/device/worker.c` | Worker loop and scheduler |
| `koibl/device/koibl_device.mk` | Make fragment a benchmark includes to build the runtime |
| `koibl/host/bp/` | BlackParrot host library (P6) |
| `bench/manycore/common/bench.h` | Marker and result helpers |
| `bench/manycore/<name>/` | One benchmark each |
| `tests/g1/`, `tests/g1_bp/` | G1 for the ARM-started and BlackParrot-started runs |

## 5. Investigations

| ID | Investigation | Phase | Research link | Result (bringup.md) |
|---|---|---|---|---|
| M1-I1 | Remote load, `amoadd`, `fence` latency per vcache, hit and miss | P2 | R3, R5 B2 | B2: load hit 10–14, `amoadd` 14–18, miss 40–44 cycles |
| M1-I2 | DRAM address → vcache mapping | P2 | R3-Q3 | B2: bank = (addr >> 5) & 3, confirmed |
| M1-I3 | Same-path store ordering (data then flag, no fence) | P2 | R3-Q1, R5-Q1 | B3: 0 stale reads |
| M1-I4 | Instruction-cache miss cost | P2 | R3-Q4 | B4: about 17 cycles per line |
| M1-I5 | Remote load latency to another tile's memory | P2 | R3 | B2: 9–11 cycles |
| M1-I6 | Q1 throughput vs batch `k`, with and without the fence | P3 | R5 B3 | B5: 36 → 12.4 cycles per item; fence costs little |
| M1-I7 | Q2 lanes, Q3 MPMC and Q4 counter throughput | P3 | R5 B4–B6 | B6–B8: MPMC 12.2 cycles per item at batch 16 |
| M1-I8 | Deadlock reproduction and the rules removing it | P4 | R4-Q4 | B9: rules off deadlocks, rules on completes |
| M1-I9 | Park/resume cost vs `State` size; stage-switch instruction refill | P4 | R4-Q5 | B9: 32–1232 cycles (16 B–1 KB) |
| M1-I10 | Decoupled look-back scan with 1–4 workers | P4 | R4 | B9: correct, 31 → 13 cycles per element |
| M1-I11 | BlackParrot MMIO base addresses; one store to a tile | P6 | R1-Q1 | B11: bits [39:38] = 11; tile (0,0) = global (2,2) |
| M1-I12 | Tile → BlackParrot scratchpad store; BlackParrot polling it | P6 | R1 | B11: **not possible** (12-bit device offset); BlackParrot polls tile DMEM instead |
| M1-I13 | BlackParrot → tile store cost vs the ARM path | P6 | R1-Q4 | B11: store about 19, load 22–26, ping-pong 55–73 cycles. ARM path not measured |
| M1-I14 | G1: pinned vs floating schedules; queue capacity vs time | P5 | — | B10: floating only. Pinned tile rings were not built: the DRAM MPMC matches the ring per item once batched (12.2 vs 12.4), so M2 defaults to DRAM queues. Streaming vs bulk: 110 vs 199 cycles, 100× less memory |

**Found during M1** (*from Claude*), each recorded in bringup.md:
- The u-dma-buf must be 512 MiB: vcache DMA windows span 8 × 64 MiB (section 3.5 correction).
- BlackParrot's caches survive reset, so the bitstream must be reloaded when its program changes (B11–B12).
- Bulk mode's worst-case queues take about 2 M cycles to initialize for G1, as much as the work itself (B12).

## 6. Open questions

None open. Claude's answers to the questions found while designing:

- **M1-Q1** Where do G1's inputs come from? *From Claude:* generated on the device from a hash, so M1 needs no host-to-device copies. Copies arrive with M2's host API.
- **M1-Q2** Is spilling in M1? *From Claude:* no. G1 has no join, so the rules alone guarantee progress ([R4](../research/r4-forward-progress.md#the-guarantee-for-acyclic-pipelines)). Spilling arrives in M2's API, where M3's sort needs it.
- **M1-Q3** Board or simulation? *From Claude:* the board for every number, because it's 1000× faster. Simulation for correctness of each program at small sizes, and when a board number looks wrong.
