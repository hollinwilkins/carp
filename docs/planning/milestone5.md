# Milestone 5: koivg's draw step as a carp pipeline

Status: **planned** (2026-12-27). Everything below is *from Claude* unless marked otherwise. *From user:* Claude makes the milestones' decisions and reports them at the end. Labels are explained in [overview.md](overview.md).

## Contents

- [1. Goal](#1-goal)
- [2. Decisions this milestone starts from](#2-decisions-this-milestone-starts-from)
- [3. Phases](#3-phases)
- [4. Design](#4-design)
  - [4.1 The graph](#41-the-graph)
  - [4.2 carp_yield](#42-carp_yield)
  - [4.3 The line sink hook](#43-the-line-sink-hook)
  - [4.4 Checking and measuring](#44-checking-and-measuring)
- [5. Investigations](#5-investigations)
- [6. Open questions](#6-open-questions)

## 1. Goal

*From user* (2026-12-27), on M3: "So this is just to get something rendering?" M3's `draw` stage does a whole draw (flatten, tile, sort, strips) in one step, so carp schedules big opaque steps, not koivg's pipeline. M5 splits that work into stages with bounded queues between them, on the edge where koivg's GPU path keeps its largest buffer: the tiles.

Done when:
1. `geom[G]` → `band[F]` ([R14](../research/r14-draw-stage-split.md#the-proposed-graph)) renders the M3 scenes **byte-identical** to koivg's CPU backend, on x86, the board, and across cells in the simulator.
2. Flattening runs koivg's code unchanged, stopping and resuming through `carp_yield`.
3. Memory is reported per stage (line window, tile queues, band scratch) against koivg's GPU buffers (lines, tiles, strips) and M3's numbers, for the M3 scene set.

## 2. Decisions this milestone starts from

- *From research* ([R14](../research/r14-draw-stage-split.md)): the queue goes on the tile edge; sort and strips run per (draw, row) in the band stage that owns the rows; flatten and tile walk are fused for the first version, so each draw has one producer and M3's ordered merge still applies.
- *From research* (R14): **`carp_yield`**, context save/restore on the instance's DRAM stack, lets koivg's flatten loop stop when its line window fills, with no fork of koivg's code. *From user* (R12): the small grid forces context save/restore anyway.
- *From Claude:* tile records carry their line (6 words), so bands need no shared line array.
- *From Claude:* M4's P3 (M3's graph across cells) stays as the plumbing check. M5's graph goes across cells in P4 here.

## 3. Phases

![geom instances flatten with carp_yield and tile-walk each window of lines, sending tile records by row band; band instances collect each draw's tiles in draw order, sort, build strips, blend and encode](img/m5-split.svg)

| Phase | Status | Where |
|---|---|---|
| P1 `carp_yield` in the runtime, with a test | Planned | `carp/device/`, `tests/yield/` |
| P2 the line sink hook; `geom` and `band` on x86, bit-exact | Planned | `tools/kvg/extract.py`, `tests/kvg2/` |
| P3 on the board: M3's scene set, streaming and bulk | Planned | `tests/kvg2/`, `scripts/kvg-sweep.sh` |
| P4 across cells in the simulator | Planned | `carpcc --hb` |
| P5 write-up | Planned | `docs/` |

- **P1.** `carp_yield()` and the resume path on the tiles, x86 (a no-op for `carp_run_host`: see 4.2) and BlackParrot. Test: a stage whose step loops emitting numbers and yields every *k*, checked against a sequential reference on the board, with 1–4 workers, so a resumed step runs on a different tile.
- **P2.** The tile program is a new file, `tests/kvg2/kvg2.c`, so M3's stays as the baseline. Bit-exact on x86 against `kvg-tool`'s reference first.
- **P3.** The M3 sweep's configurations with *G* and *F* in place of *D* and *F*.
- **P4.** geom in cell 0, bands in cells 1–3.

## 4. Design

### 4.1 The graph

As [R14](../research/r14-draw-stage-split.md#the-proposed-graph): `geom` owns every *G*-th path, and per step flattens up to a window of *L* lines, tile-walks them and emits tile records to band *r* mod *F*. It sends an end-of-draw marker to every band. `band` merges in draw order from `owner(d)`, collects the draw's tiles in its scratch, sorts them as `kvg__cpu_draw_path` does, rebuilds the draw's lines from the records, calls `kvg__cpu_draw_strips`, and blends the strips into its rows. It encodes its rows at the end.

### 4.2 carp_yield

- `carp_yield()` may be called only inside a `carp_deep_call` (the instance's DRAM stack). It saves ra, sp, s0–s11 and fs0–fs11 at a fixed place in that stack's header, then returns from the `carp_deep_call` with a "suspended" flag.
- The step sees `carp_deep_call` return 1 (suspended) instead of 0 (finished), emits what the window holds, and returns `CARP_CONTINUE` with `io->pending = 1`.
- The next `carp_deep_call` on the same stack sees the saved context and resumes it instead of calling `fn`.
- On x86 and BlackParrot, `carp_run_host` runs a step to completion. There, `carp_deep_call` runs `fn` on a host thread stack (ucontext on x86; on BlackParrot, the same assembly as the tiles, RV64), so yield works the same way. *Tentative:* if this is costly on BlackParrot, `carp_run_host` there may skip yields by giving flatten an unbounded window.

### 4.3 The line sink hook

`tools/kvg/extract.py` routes `kvg__line_put` (`koivg.h:11337`) in the extracted `kvg_dev_gen.h` through `kvg_dev_line_put`, which the device program defines. It stores the line in the window and calls `carp_yield()` when the window is full. koivg's own source is unchanged. On x86, `kvg-tool`'s reference keeps koivg's `kvg__line_put`.

### 4.4 Checking and measuring

The same checks as M3 ([milestone3.md 4.6](milestone3.md#46-checking-the-image)): RGBA8 rows against the CPU backend's CRCs, and the PNG. Memory: geom's window and scratch, each queue's high-water mark, and each band's scratch high-water mark (one draw's tiles in its rows, and its strips). Time on the board: cycles per frame for *G*, *F* and 1–4 workers, against M3.

## 5. Investigations

| ID | Investigation | Phase | Research link |
|---|---|---|---|
| M5-I1 | Window size *L*: steps, yields and time against geom memory | P3 | R14-Q1 |
| M5-I2 | Band scratch high-water mark per scene | P3 | R14-Q2 |
| M5-I3 | Flatten and tile walk as separate stages, with counted markers | after P3 | R14-Q3 |
| M5-I4 | Cost of a yield and resume, in cycles | P1 | — |

## 6. Open questions

| ID | Question | Status |
|---|---|---|
| M5-Q1 | Does a yielded context survive a step resuming on a different tile? Yes in principle: the stack and the saved registers are in DRAM, and stage code keeps no tile-local pointers across a yield. P1 tests it | Tentative |
| M5-Q2 | Do the tile I-cache misses from geom's and band's code (flatten alone is 7.7 KB) dominate? | Open; P3 |
