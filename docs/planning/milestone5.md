# Milestone 5: koivg's draw step as a carp pipeline

Status: **P1–P4 done** (2026-12-27). Everything below is *from Claude* unless marked otherwise. *From user:* Claude makes the milestones' decisions and reports them at the end. Labels are explained in [overview.md](overview.md).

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
- *From Claude:* tile records carry their line, so bands need no shared line array. *Revised in P2:* 7 words, not 6: the record also carries its draw's coverage index, because one flatten serves a **group** of draws (a draw and the following draws of the same path that reuse its lines, as M3's draw stage reuses them), so geom flattens each path once, as M3 does.
- *From Claude:* M4's P3 (M3's graph across cells) stays as the plumbing check. M5's graph goes across cells in P4 here.

## 3. Phases

![geom instances flatten with carp_yield and tile-walk each window of lines, sending tile records by row band; band instances collect each draw's tiles in draw order, sort, build strips, blend and encode](img/m5-split.svg)

| Phase | Status | Where |
|---|---|---|
| P1 `carp_yield` in the runtime, with a test | Done (cee2177, bb2f430) | `carp/device/`, `tests/yield/` |
| P2 the line sink hook; `geom` and `band` on x86, bit-exact | Done (dbae5ba) | `tools/kvg/extract.py`, `tests/kvg2/` |
| P3 on the board: M3's scene set, streaming and bulk | Done for shapes-16-256, shapes-256-256 and shapes-1024-512 ([bringup.md B19, B21, B22](../bringup.md)) | `tests/kvg2/`, `scripts/kvg-sweep.sh` |
| P4 across cells in the simulator | Done: G2 F3 on 4 cells, byte-identical, PNG identical ([B23](../bringup.md)) | `carpcc --hb` |
| P5 write-up | Planned | `docs/` |

- **P1.** `carp_yield()` and the resume path on the tiles, x86 (a no-op for `carp_run_host`: see 4.2) and BlackParrot. Test: a stage whose step loops emitting numbers and yields every *k*, checked against a sequential reference on the board, with 1–4 workers, so a resumed step runs on a different tile.
- **P2.** The tile program is a new file, `tests/kvg2/kvg2.c`, so M3's stays as the baseline. Bit-exact on x86 against `kvg-tool`'s reference first.
- **P3.** The M3 sweep's configurations with *G* and *F* in place of *D* and *F*.
- **P4.** geom in cell 0, bands in cells 1–3.

**Results so far** (details in [bringup.md](../bringup.md) B18–B19):
- P1: `tests/yield` passes on x86, BlackParrot's `carp_run_host` and the board with 1–4 workers: 228 yields, resumed on whichever tile claims the stage. *Decision (Claude):* BlackParrot's stacks come from a static pool of 16 × 32 KB, because its malloc heap is too small for even 64 KB (`carp/host/carp_deep.c`).
- P1 side effect: the runtime's new assembly moved libc in the tile I-cache and slowed kvg by ~10% (B18). *Decision (Claude):* the assembly lives in `.text.carp_deep`, after libc; layouts are compared only between builds of one runtime.
- P2: `tests/kvg2` is byte-identical to koivg's CPU backend on x86 for shapes-16/64/256/1024 at *L* = 1, 4 and 32. At *L* = 1 the flattener is suspended and resumed after every line (39,628 times on shapes-1024-512).
- P3 (shapes-16-256): byte-identical on the board in all 19 sweep configs. Two findings changed the comparison with M3:
  - The frame was mostly **encode** (linear float to sRGB RGBA8): ~72% of kvg2's cycles at *G* = *F* = 1 before the fixes.
  - GCC 9.2 calls newlib's `fminf`/`fmaxf` (each two `__fpclassifyf` calls). *Decision (Claude):* `kvg_dev.h` maps them to `fmin.s`/`fmax.s` on RISC-V, for M3 and M5 alike (M3 is 28% faster, still byte-identical).
  - *Decision (Claude):* kvg2's encode reuses the previous pixel's sRGB transfer when its color is bit-identical (`KVG2_MEMO`, bit-exact). M3 keeps koivg's per-pixel call, as the baseline.
  - With the same `fminf`/`fmaxf`, the split alone runs at 0.90–1.33× M3's speed: faster where M3's single draw stage was the bottleneck (*D* = 1), slightly slower at *F* = 1, since one band then does all the strips. With the memo, kvg2 is 1.6–2.2× faster than M3.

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
| M5-I1 | Window size *L*: steps, yields and time against geom memory. Done: *L* = 32 costs <1% against no yields, with 3.3 KB of window and tiles ([B22](../bringup.md)) | P3 | R14-Q1 |
| M5-I2 | Band scratch high-water mark per scene. shapes-16-256: 1,757 record words and 11.9 KB temp; shapes-1024-512: 4,592 words and 30 KB at F = 1 ([B19](../bringup.md), [B21](../bringup.md)) | P3 | R14-Q2 |
| M5-I3 | Flatten and tile walk as separate stages, with counted markers | after P3 | R14-Q3 |
| M5-I4 | Cost of a yield and resume, in cycles. About 8–9K cycles, mostly the extra step, not the switch ([B22](../bringup.md)) | P1 | — |
| M5-I5 | kvg ~10% slower after P1: tile I-cache placement of libc (B18). Resolved: `.text.carp_deep` | P1 | — |
| M5-I6 | Encode dominates small scenes: `powf` per channel, libc clamps (B19). Partly resolved: `fmin.s`/`fmax.s`, encode memo | P3 | — |

## 6. Open questions

| ID | Question | Status |
|---|---|---|
| M5-Q1 | Does a yielded context survive a step resuming on a different tile? Yes: P1's test and kvg2 resume on whichever tile claims the stage. Code that yields must re-read tile globals after `carp_yield` returns (kvg2's `kvg_dev_line_put` does) and must not keep pointers into the step's frame (geom copies its arguments first) | Resolved (P1, P3) |
| M5-Q2 | Do the tile I-cache misses from geom's and band's code (flatten alone is 7.7 KB) dominate? | Open; P3 |
