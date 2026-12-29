# Milestone 5: koivg's draw step as a koibl pipeline

Status: **done** (2026-12-27). Everything below is *from Claude* unless marked otherwise. *From user:* Claude makes the milestones' decisions and reports them at the end. Labels are explained in [overview.md](overview.md).

## Contents

- [1. Goal](#1-goal)
- [2. Decisions this milestone starts from](#2-decisions-this-milestone-starts-from)
- [3. Phases](#3-phases)
- [4. Design](#4-design)
  - [4.1 The graph](#41-the-graph)
  - [4.2 koibl_yield](#42-koibl_yield)
  - [4.3 The line sink hook](#43-the-line-sink-hook)
  - [4.4 Checking and measuring](#44-checking-and-measuring)
- [5. Investigations](#5-investigations)
- [6. Open questions](#6-open-questions)

## 1. Goal

*From user* (2026-12-27), on M3: "So this is just to get something rendering?" M3's `draw` stage does a whole draw (flatten, tile, sort, strips) in one step, so koibl schedules big opaque steps, not koivg's pipeline. M5 splits that work into stages with bounded queues between them, on the edge where koivg's GPU path keeps its largest buffer: the tiles.

Done when:
1. `geom[G]` → `band[F]` ([R14](../research/r14-draw-stage-split.md#the-proposed-graph)) renders the M3 scenes **byte-identical** to koivg's CPU backend, on x86, the board, and across cells in the simulator.
2. Flattening runs koivg's code unchanged, stopping and resuming through `koibl_yield`.
3. Memory is reported per stage (line window, tile queues, band scratch) against koivg's GPU buffers (lines, tiles, strips) and M3's numbers, for the M3 scene set.

## 2. Decisions this milestone starts from

- *From research* ([R14](../research/r14-draw-stage-split.md)): the queue goes on the tile edge; sort and strips run per (draw, row) in the band stage that owns the rows; flatten and tile walk are fused for the first version, so each draw has one producer and M3's ordered merge still applies.
- *From research* (R14): **`koibl_yield`**, context save/restore on the instance's DRAM stack, lets koivg's flatten loop stop when its line window fills, with no fork of koivg's code. *From user* (R12): the small grid forces context save/restore anyway.
- *From Claude:* tile records carry their line, so bands need no shared line array. *Revised in P2:* 7 words, not 6: the record also carries its draw's coverage index, because one flatten serves a **group** of draws (a draw and the following draws of the same path that reuse its lines, as M3's draw stage reuses them), so geom flattens each path once, as M3 does.
- *From Claude:* M4's P3 (M3's graph across cells) stays as the plumbing check. M5's graph goes across cells in P4 here.

## 3. Phases

![geom instances flatten with koibl_yield and tile-walk each window of lines, sending tile records by row band; band instances collect each draw's tiles in draw order, sort, build strips, blend and encode](img/m5-split.svg)

| Phase | Status | Where |
|---|---|---|
| P1 `koibl_yield` in the runtime, with a test | Done (cee2177, bb2f430) | `koibl/device/`, `tests/yield/` |
| P2 the line sink hook; `geom` and `band` on x86, bit-exact | Done (dbae5ba) | `tools/kvg/extract.py`, `tests/kvg2/` |
| P3 on the board: M3's scene set, streaming and bulk | Done for shapes-16-256, shapes-256-256 and shapes-1024-512 ([bringup.md B19, B21, B22](../bringup.md)) | `tests/kvg2/`, `scripts/kvg-sweep.sh` |
| P4 across cells in the simulator | Done: G2 F3 on 4 cells, byte-identical, PNG identical ([B23](../bringup.md)) | `koiblcc --hb` |
| P5 write-up | Done (this section; B18–B23) | `docs/` |

- **P1.** `koibl_yield()` and the resume path on the tiles, x86 (a no-op for `koibl_run_host`: see 4.2) and BlackParrot. Test: a stage whose step loops emitting numbers and yields every *k*, checked against a sequential reference on the board, with 1–4 workers, so a resumed step runs on a different tile.
- **P2.** The tile program is a new file, `tests/kvg2/kvg2.c`, so M3's stays as the baseline. Bit-exact on x86 against `kvg-tool`'s reference first.
- **P3.** The M3 sweep's configurations with *G* and *F* in place of *D* and *F*.
- **P4.** geom in cell 0, bands in cells 1–3.

**Results** (details in [bringup.md](../bringup.md) B18–B23):
- **Done-when 1, met:** geom → band is byte-identical to koivg's CPU backend on x86 (shapes-16/64/256/1024), on the board (every config of shapes-16-256, shapes-256-256 and shapes-1024-512), and across four cells in the simulator (PNG identical, B23).
- **Done-when 2, met:** flattening runs koivg's `kvg__cpu_flatten_path` unchanged. Only the store in `kvg__line_put` is routed to the window, by `extract.py`'s hook in the extracted copy; `koivg.h` is untouched. The flattener stops and resumes through `koibl_yield`, down to every line (*L* = 1).
- **Done-when 3, met:** memory per stage, against the GPU's buffers (shapes-1024-512):

  | Data | GPU (used) | M3 | kvg2 |
  |---|---|---|---|
  | lines | 953 KB | a path's lines in the draw's 2 MB scratch | a 32-line window, 768 B |
  | tiles | 1,990 KB | a draw's tiles in that scratch | ≤ 399 per window in geom (4.8 KB); 1–16 KB of queues; one group's records per band (≤ 18 KB) |
  | strips and alphas | 2,725 KB | one draw's, in the scratch, then 4 KB of queues | one draw's per band, in its temp (≤ 30 KB) |

- **Time:** the split by itself is not faster in general. With the same code generation it ties M3 at each one's best config, wins up to 1.93× where M3 had one draw stage, and loses down to 0.68× with one band (B21). The sort and strips were the expensive part of M3's draw stage, not flattening; kvg2 spreads them over the bands.
- **What made both faster:** GCC 9.2 calls newlib's `fminf`/`fmaxf` (B19). As `fmin.s`/`fmax.s`, M3 is 28–34% faster. On small scenes the frame was mostly the sRGB encode; kvg2's encode memo, bit-exact, makes it up to 2.2× faster than M3 on shapes-16-256.
- **koibl_yield costs about 8–9K cycles per yield**, mostly the extra step (B22). *Decision (Claude):* *L* = 32 by default: under 1% cost, 3.3 KB of geom memory.
- Side findings: the tile I-cache makes code placement a ±10% effect (B18). The tiles also run stale programs across board runs unless the bitstream is reloaded, so `hb-board.sh` now reloads whenever the NBF changes (B18).
- *Decision (Claude):* P1's BlackParrot stacks come from a static pool of 16 × 32 KB, because its malloc heap is too small for even 64 KB (`koibl/host/koibl_deep.c`).

## 4. Design

### 4.1 The graph

As [R14](../research/r14-draw-stage-split.md#the-proposed-graph): `geom` owns every *G*-th path, and per step flattens up to a window of *L* lines, tile-walks them and emits tile records to band *r* mod *F*. It sends an end-of-draw marker to every band. `band` merges in draw order from `owner(d)`, collects the draw's tiles in its scratch, sorts them as `kvg__cpu_draw_path` does, rebuilds the draw's lines from the records, calls `kvg__cpu_draw_strips`, and blends the strips into its rows. It encodes its rows at the end.

### 4.2 koibl_yield

- `koibl_yield()` may be called only inside a `koibl_deep_call` (the instance's DRAM stack). It saves ra, sp, s0–s11 and fs0–fs11 at a fixed place in that stack's header, then returns from the `koibl_deep_call` with a "suspended" flag.
- The step sees `koibl_deep_call` return 1 (suspended) instead of 0 (finished), emits what the window holds, and returns `KOIBL_CONTINUE` with `io->pending = 1`.
- The next `koibl_deep_call` on the same stack sees the saved context and resumes it instead of calling `fn`.
- On x86 and BlackParrot, `koibl_run_host` runs a step to completion. There, `koibl_deep_call` runs `fn` on a host thread stack (ucontext on x86; on BlackParrot, the same assembly as the tiles, RV64), so yield works the same way. *Tentative:* if this is costly on BlackParrot, `koibl_run_host` there may skip yields by giving flatten an unbounded window.

### 4.3 The line sink hook

`tools/kvg/extract.py` routes `kvg__line_put` (`koivg.h:11337`) in the extracted `kvg_dev_gen.h` through `kvg_dev_line_put`, which the device program defines. It stores the line in the window and calls `koibl_yield()` when the window is full. koivg's own source is unchanged. On x86, `kvg-tool`'s reference keeps koivg's `kvg__line_put`.

### 4.4 Checking and measuring

The same checks as M3 ([milestone3.md 4.6](milestone3.md#46-checking-the-image)): RGBA8 rows against the CPU backend's CRCs, and the PNG. Memory: geom's window and scratch, each queue's high-water mark, and each band's scratch high-water mark (one draw's tiles in its rows, and its strips). Time on the board: cycles per frame for *G*, *F* and 1–4 workers, against M3.

## 5. Investigations

| ID | Investigation | Phase | Research link |
|---|---|---|---|
| M5-I1 | Window size *L*: steps, yields and time against geom memory. Done: *L* = 32 costs <1% against no yields, with 3.3 KB of window and tiles ([B22](../bringup.md)) | P3 | R14-Q1 |
| M5-I2 | Band scratch high-water mark per scene. shapes-16-256: 1,757 record words and 11.9 KB temp; shapes-1024-512: 4,592 words and 30 KB at F = 1 ([B19](../bringup.md), [B21](../bringup.md)) | P3 | R14-Q2 |
| M5-I3 | Flatten and tile walk as separate stages, with counted markers | after P3 | R14-Q3 |
| M5-I4 | Cost of a yield and resume, in cycles. About 8–9K cycles, mostly the extra step, not the switch ([B22](../bringup.md)) | P1 | — |
| M5-I5 | kvg ~10% slower after P1: tile I-cache placement of libc (B18). Resolved: `.text.koibl_deep` | P1 | — |
| M5-I6 | Encode dominates small scenes: `powf` per channel, libc clamps (B19). Partly resolved: `fmin.s`/`fmax.s`, encode memo | P3 | — |

## 6. Open questions

| ID | Question | Status |
|---|---|---|
| M5-Q1 | Does a yielded context survive a step resuming on a different tile? Yes: P1's test and kvg2 resume on whichever tile claims the stage. Code that yields must re-read tile globals after `koibl_yield` returns (kvg2's `kvg_dev_line_put` does) and must not keep pointers into the step's frame (geom copies its arguments first) | Resolved (P1, P3) |
| M5-Q2 | Do the tile I-cache misses from geom's and band's code (flatten alone is 7.7 KB) dominate? | Open; P3 |
