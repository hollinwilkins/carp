# R14: splitting koivg's draw step into a koibl pipeline

**Status:** first pass from source reading (2026-12-27). Line numbers are in our `dependencies/koivg/koivg.h`. Nothing here has been built.

**Question** (*from the user*, after M3: "So this is just to get something rendering?"): M3's `draw` stage does a whole draw (flatten, tile, sort, strips) in one step on one tile. How should that work be split into koibl stages, with bounded queues between them, so that koibl runs koivg's pipeline rather than one big step?

**Answer:**
- **Put the first queue where koivg's biggest buffer is: the tiles.** The flatten → tile → sort edges carry most of koivg's intermediate data ([R6](r6-koivg-anatomy.md#where-bounded-queues-would-go)). The proposed graph is `geom[G]` (flatten and tile walk) → tile records binned by row band → `band[F]` (sort, cells, strips, blend, encode). It replaces M3's `draw` → strips → `fine`.
- **Sort and strips can't stream inside a draw.** A strip's coverage at a tile depends on the winding accumulated from every tile to its left in the same row (`kvg__cpu_draw_strips`, `koivg.h:44354`; `kvg__cpu_cell_build`, `:43975`). So all of a draw's tiles in a row must arrive before that row's strips are built. That per-(draw, row) barrier is natural in a band stage that owns the rows: memory is one draw's tiles *in that band*, not the whole draw's.
- **Flattening is where context save/restore earns its keep.** `kvg__cpu_flatten_path` (`:44505`) walks a path's tags in one loop with running state (point offset, subpath and stroke ends). A step must stop when its output is full, so either that loop becomes a hand-written resumable state machine (a fork of koivg's code), or it runs unchanged as a coroutine that yields when its line buffer fills. That is `koibl_yield` on the per-instance DRAM stack that `koibl_deep_call` already provides ([R12](r12-scale-out.md#context-saverestore)). Recommended: `koibl_yield`.
- **Output per step is bounded.** One Euler-spiral piece makes at most `KVG__FLATTEN_MAX_LINES` = 100 lines (`:10966`, `:11779`). One line crosses at most width/4 + height/4 tiles. So a step can always be sized to fit its output bound, given a yield point between lines.
- **Bit-exactness carries over** if each band sorts its tiles exactly as `kvg__cpu_draw_path` does (by row, then column, then line index; `:44448-44500`). Tile records therefore carry the line's index within its draw.

## Contents

- [What M3's draw step does](#what-m3s-draw-step-does)
- [Where the dependencies are](#where-the-dependencies-are)
- [The proposed graph](#the-proposed-graph)
- [Records](#records)
- [Stopping a step mid-path: koibl_yield](#stopping-a-step-mid-path-koibl_yield)
- [Memory, against the GPU's buffers](#memory-against-the-gpus-buffers)
- [Across cells](#across-cells)
- [Alternatives](#alternatives)
- [Open questions](#open-questions)

## What M3's draw step does

`draw_strips` (`tests/kvg/kvg.c:121`) follows the CPU backend's per-draw loop:
1. Flatten the path (`kvg__cpu_flatten_path`), unless the previous draw was the same path.
2. Tile walk every line (`kvg__tile_walk`, `:18658`) inside the draw's clip.
3. Counting sort by tile row, then `kvg__cpu_sort_tiles` (`:44288`) within each row by column and line.
4. Build cells and strips (`kvg__cpu_draw_strips`).
5. Send the strips by tile row to the fine instances.

Steps 1–4 run in one call on a 16 KB DRAM stack, with a 2 MB scratch per draw instance. On the board, more draw instances barely help (D = 3, F = 1: 117 M cycles; D = 1, F = 1: 133 M; [bringup.md B15](../bringup.md)), because the whole draw is one step.

## Where the dependencies are

| From → to | Dependency | Can it stream? |
|---|---|---|
| path tags → lines | flatten walks tags in order with running state | Yes, line by line, if the loop can stop (see [koibl_yield](#stopping-a-step-mid-path-koibl_yield)) |
| line → tiles | `kvg__tile_walk` per line, independent of other lines | Yes |
| tiles → sorted tiles | per draw and row: all of the draw's tiles in the row | No: a barrier per (draw, row) |
| sorted tiles → cells → strips | winding accumulates left to right along a row (`kvg__cpu_cell_build` takes the tiles at one location and the row's running state) | Per (draw, row), after the barrier |
| strips → target | blend in draw order per pixel | Yes, in draw order: the ordered merge of [R11](r11-koivg-cpu-backend.md#draw-order-the-ordered-merge) |

The only barrier is per (draw, row). Rows are independent of each other, and that is what the band split uses.

## The proposed graph

```
geom[G] ──tiles of rows in band b──> band[F]
 (flatten + tile walk,               (per draw, in draw order: collect the draw's tiles in
  every G-th path)                    its rows, sort, cells, strips, blend; then encode)
```

- **`geom`** (*G* instances, sources). Each takes every *G*-th path (M3's owner table). Per step it flattens until its line buffer holds up to *L* lines, then tile-walks them and emits tile records to the band queue of each tile's row: band *b* owns tile rows *r* with *r* mod *F* = *b*. That is M3's row interleave. At the end of each draw it sends an end-of-draw marker to every band.
- **`band`** (*F* instances). For the next draw *d* in draw order, it pops records from its queue from geom `owner(d)` (M3's ordered merge, `KOIBL_BLOCKED` when that queue is empty) into a per-instance scratch, until the marker. Then it sorts by row, column and line, builds cells and strips with `kvg__cpu_draw_strips`, and blends the strips into its rows of the target. At the end it encodes its rows. It does what M3's fine stage did, plus the sort and strips.
- **Why fuse strips into band.** A strip is built from its row's tiles and used only by the same rows' blend. A queue between them would carry data that never leaves the band.
- **Why fuse flatten and tile walk (first version).** The ordered merge needs one producer per draw, so the band can tell when a draw is complete. Splitting flatten and tile walk with an MPMC line queue between them would give the tile walk parallelism within a draw. But the band could then no longer tell when a draw's tiles are complete without counting markers. That's an investigation (M5-I below), not the first step.
- *G* + *F* ≤ 12 per cell; *G* × *F* ≤ `KOIBL_MAX_QUEUES`.

## Records

Queue words are `u32`; floats travel as their bits.

| Record | Words |
|---|---|
| Tile | `xy` (tile x, y packed as `kvg__tile`), `line` (index within the draw, winding bit as in `kvg__tile`), then the line's `p0.x p0.y p1.x p1.y` |
| End of draw | `0xffffffff` |

- Six words per tile. A koivg tile is 12 bytes and refers to a shared 24-byte line by index. Here the line travels with each tile it crosses, because the band has no shared line array. A band rebuilds a local line array per draw from the records (one entry per line index), so `kvg__cpu_draw_strips` runs unchanged.
- The band reads the draw's clip, style and color from the scene (each cell has a copy; M4).

## Stopping a step mid-path: koibl_yield

`kvg__cpu_flatten_path` keeps its loop state in locals: the tag index, the point offset, the subpath start, and the stroke's start and end. Its lines go out through `kvg__line_put` (`:11337`) into an array sized up front.

| Option | How | Cost |
|---|---|---|
| A. Resumable flatten | Rewrite the loop as a state machine with its locals in the geom State | A fork of ~200 lines of koivg's flatten driver, to keep bit-exact by hand |
| **B. `koibl_yield`** (recommended) | Run flatten unchanged on the instance's DRAM stack (`koibl_deep_call`). The line sink's array is a window of *L* lines; when it is full, the sink calls `koibl_yield()`, which saves the callee-saved registers and `sp` on that stack and returns to the step. The step tile-walks and emits the window, returns `KOIBL_CONTINUE`, and the next step resumes flatten where it stopped (on any tile: the stack is in DRAM) | A small runtime addition (save and restore ra, sp, s0–s11, fs0–fs11, about 25 words), and one hook at `kvg__line_put` in our extracted copy |

- The hook is a change to the extracted `kvg_dev_gen.h` only: `tools/kvg/extract.py` can route `kvg__line_put` through a device sink function. koivg's source stays unchanged.
- Per window: at most *L* lines, and each line makes at most width/4 + height/4 tiles. *L* is chosen so a window's records fit the step's output bound, or the tile walk is itself cut into pieces with a cursor, as M3 cuts strips (`send_strips`).
- This is the context save/restore the user expected the small grid to force. It turns out it is also what lets an unmodified CPU-style loop be a streaming stage.

## Memory, against the GPU's buffers

| koivg GPU buffer ([R6](r6-koivg-anatomy.md#the-frame-stage-by-stage)) | M3 (per draw instance) | Proposed |
|---|---|---|
| lines (24 B each, frame) | the draw's lines, in a 2 MB scratch | a window of *L* lines per geom instance |
| tiles (12 B, frame) | the draw's tiles, in the scratch | the geom → band queues (bounded), plus one draw's tiles per band in the band's scratch |
| strips, alphas (frame) | the draw's strips, in the scratch and on the queues | one draw's strips per band, in its scratch |
| PTCL (frame) | none | none |

The comparison M3 P4 makes (queue high-water marks against GPU bump buffers) becomes stage by stage: lines against *L*, tiles against queue high-water marks plus band scratch, strips against band scratch.

## Across cells

The geom → band edges are the cross-cell edges: geom instances in some cells, bands in others, joined by M4's bridges. Tile records are 6 words, so a bridge frame (≤ 64 words) holds 10 tiles. Bands need the scene for clip, style and color, as M4's fine stages do now.

## Alternatives

- **Keep M3's draw stage and add parallelism inside it** (split a draw's rows across instances). That keeps the whole draw on one tile's stack and scratch and doesn't put a queue on the tile edge. Rejected: it doesn't test koibl's claim.
- **koivg's GPU kernels as stages** (flatten, tile, sort, strips, coarse, fine as separate stages with frame-sized buffers between). That is the GPU's shape, which koibl is meant to beat on memory. The coarse/PTCL step exists only because GPU fine needs per-wide-tile command lists; the ordered merge replaces it ([R11](r11-koivg-cpu-backend.md#why-not-the-cpu-backends-shape)).

## Open questions

| ID | Question | Status |
|---|---|---|
| R14-Q1 | Window size *L* against step granularity: small *L* means more yields and steps, big *L* means more geom memory | Open; measure |
| R14-Q2 | A band's scratch holds one draw's tiles in its rows. Is that bounded well enough for big filled paths? (A full-screen fill has tiles only on its edges, so likely yes.) | Open; measure the high-water mark |
| R14-Q3 | Can flatten and tile walk be separate stages, with the bands counting each draw's tiles from markers that carry counts? | Open; investigation after the first version |
| R14-Q4 | Does `koibl_yield` fit the tile toolchain's ABI: GCC 9.2, ilp32f, with the float callee-saved registers fs0–fs11? | Open; first step of the work |
