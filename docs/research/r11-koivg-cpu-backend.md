# R11: koivg's CPU backend, and how it maps onto koibl

**Status:** first pass from source reading and x86 builds (2026-12-27). koivg as vendored in koicc (`koicc/dependencies/hw`, hw commit `d177f61`, `koivg.h` 48,681 lines). Line numbers below are in that `koivg.h`.
**Question:** How does koivg's CPU backend render a frame? Which parts can run on 4 KB tiles, how do they become koibl stages, and how do we keep the final blend in draw order with bounded queues?
**Answer:**
- **The CPU backend does a whole draw in one job.** A batch of draws is one job (`kvg__cpu_batch_run`, `:45341`). For each draw it flattens the path to lines, walks the lines into 4×4-pixel tiles, sorts the tiles by row then column, and turns them into strips with alpha columns, all in a per-job scratch (`kvg__cpu_batch_draws`, `:45207`). Then a serial **join** concatenates the batches in draw order (`:45398`), **coarse** builds a command list per 256×4 wide tile (`:45750`), and **fine** blends each wide tile's commands into a float RGBA target (`:46436`).
- **Per-draw work needs memory bounded by the draw, not the frame.** Flatten, tile, sort and strips only ever look at one draw. The frame-sized buffers are the joined strips and alphas, the command lists and the target.
- **The koibl graph we chose** (section [A koibl graph for the CPU backend](#a-koibl-graph-for-the-cpu-backend)): *D* `draw` instances, each doing the CPU backend's per-draw work for every *D*-th draw and **binning its strips by tile row** straight onto per-(draw instance, fine instance) queues; *F* `fine` instances, each owning every *F*-th tile row and **merging its *D* inputs in draw order** using end-of-draw markers. There is no join, coarse or command list. The ordered merge is a join, but a safe one: we show below that it can't deadlock with bounded queues.
- **koivg builds and runs on x86** with koicc (CPU backend and Vulkan on the RTX 2080 SUPER) once the hw libraries' `*_IMPLEMENTATION` macros are defined. That gives the image reference and the GPU high-water marks.

## Contents

- [The CPU backend, stage by stage](#the-cpu-backend-stage-by-stage)
- [Records and sizes](#records-and-sizes)
- [What the device code needs](#what-the-device-code-needs)
- [Feature scope for M3](#feature-scope-for-m3)
- [A koibl graph for the CPU backend](#a-koibl-graph-for-the-cpu-backend)
  - [Why not the CPU backend's shape](#why-not-the-cpu-backends-shape)
  - [Draw order: the ordered merge](#draw-order-the-ordered-merge)
  - [Why the merge can't deadlock](#why-the-merge-cant-deadlock)
  - [A step that does nothing](#a-step-that-does-nothing)
- [Building koivg on x86](#building-koivg-on-x86)
- [Open questions](#open-questions)

## The CPU backend, stage by stage

`kvg_end_frame` (`:5650`) calls `kvg__cpu_render` (`:46846`), which submits the last batch and calls `kvg__cpu_render_stream` (`:46541`).

| # | Step | Function | What it does | Memory |
|---|---|---|---|---|
| 0 | Encode | the `kvg_*` API | Path tags, points, transforms, styles, draw tags, paints appended to the encoder's lists | Encoder lists |
| 1 | Submit | `kvg__cpu_submit` (`:44731`), `kvg__cpu_maybe_submit` (`:44838`) | Every 64–8192 tags, copies the encoder's new range into a **batch** (`kvg__cpu_batch`) and starts a job on it | Arena |
| 2 | Tag scans | `kvg__cpu_batch_draws` (`:45207`), first part | Sequential prefix sums of the batch's path tags and coverage tags (`kvg__path_monoid`, `kvg__coverage_monoid`), the path entries (`kvg__flatten_path_entries_at`) and each path's first tag | Per batch |
| 3 | Flatten | `kvg__cpu_flatten_path` (`:45097`) | One path's segments to lines: Euler-spiral flattening for curves (`kvg__flatten_euler`), stroke expansion (`kvg__stroke_segment`), both shared with the GPU kernels | Per path, in the job's temp |
| 4 | Tile | `kvg__cpu_draw_path` (`:45040`) with `kvg__tile_walk` | Each line to the 4×4 tiles it crosses, inside the draw's clip | Per draw, temp |
| 5 | Sort | `kvg__cpu_draw_path`, `kvg__cpu_sort_tiles` (`:44880`) | Counting sort by tile row, then insertion sort of 16-runs plus merge sort within a row, by column then line | Per draw, temp |
| 6 | Strips | `kvg__cpu_draw_strips` (`:44946`) | Per tile location, a cell's coverage (`kvg__cpu_cell_build`, `:44567`) gives 4 alpha columns (one `u32` per pixel column: 4 rows × 8 bits). Runs of tiles in a row become spans, and spans become `kvg__strip`s: dense columns, then a solid run (for filled interiors), split at 256-pixel wide-tile edges | Strips and alphas per batch |
| 7 | Join | `kvg__cpu_join` (`:45398`) | The batches' strips and alphas copied into one frame array, in draw order | **Frame-sized** |
| 8 | Paints | `kvg__cpu_write_draws`, `kvg__cpu_paints` (`:45427`, `:45490`) | Draw tags scanned; each draw's paint decoded to 4 texels | Per draw |
| 9 | Coarse | `kvg__cpu_coarse` (`:45750`), `kvg__cpu_bin_draws` (`:45674`) | Layers' bounds, then per wide tile (256×4 pixels) a command list in draw order: counted, then written | **Frame-sized** |
| 10 | Fine | `kvg__cpu_fine` (`:46436`), `kvg__cpu_fine_wide` (`:46180`), `kvg__cpu_fine_strips` (`:45958`) | One wide tile at a time in a 16 KB float buffer (`kvg__cpu_wide_pixels`, `:45876`): each command's strips blended (`kvg__cpu_blend`, `:45883`: `d = c·a + d·(1 − c.a·a)`), then written to the float target | Target, 16 B per pixel |
| 11 | Encode | `kvg_encode` (`:47208`), `kvg__cpu_encode_rows` (`:47178`) | Float target to RGBA8, sRGB-encoded and dithered | Output |

The per-job scratch starts at 1 MB of temp, 64 K alpha words and 16 K strips (`KVG__CPU_SCRATCH_*`, `:3819-3822`), and doubles whatever overflowed until the batch fits (`:45341-45380`). That is the same grow-and-rerun policy as the GPU path ([R6](r6-koivg-anatomy.md#overflow-how-memory-is-sized-today)), per batch.

## Records and sizes

| Record | Fields | Bytes |
|---|---|---|
| `kvg__line` (`:2182`) | p0, p1 (float²), coverage index, reserved | 24 |
| `kvg__tile` (`:2272`) | coverage index, xy (tile units), line index with the winding bit | 12 |
| `kvg__strip` (`:2282`) | xy (pixels), widths (dense, solid, rows), alpha column index, coverage index | 16 |
| alpha column | 4 rows × 8-bit coverage of one pixel column | 4 |
| `kvg__segment` (`:2190`) | fill start, stroke front and back, coverage index | 32 |
| target pixel | premultiplied RGBA, float | 16 |

Every shared record is `u32`s and floats, so it lays out the same on RV64 and RV32 ([R10](r10-single-source.md#data-the-two-sides-share)). The batch itself (`kvg__cpu_batch`) holds pointers and can't be shared as is.

## What the device code needs

From the call graph of steps 3–6 and 10:

- **The shared math** that the CPU backend reuses from the GPU kernels: flattening (`:11111-12991`, about 1.9k lines, including stroking), `kvg__tile_walk` and the strip helpers (`:18743` on, `:37185` on). Written in koi C: `koi_f32_2` vectors and helpers from `koi.h`, `_Atomic` bump counters (used single-threaded by the CPU backend).
- **libm:** `sqrtf`, `sinf`, `cosf`, `atan2f`, `powf`, `asinf`, `acosf`, `floorf`, `ceilf` (counted in the flatten and stroke range).
- **GCC vector extensions** (`kvg__f4`, `:44396`): four floats per pixel column. RV32IMAF has no vector unit, so clang scalarizes them. A plain-struct fallback exists (`:44411`).
- **No allocation** beyond the job's temp.

`koivg.h` as a whole won't compile for the tiles: it includes `koi.h`, `pthread`, the text and font libraries, and the GPU kernels. So the device code must be **an extracted subset**, copied with its source lines cited.

## Feature scope for M3

*From Claude.* koivg does far more than a first port needs: layers, clips, blend modes, gradients, images, masks, filters, projections, text. M3 takes the path core:

| In | Out (the scene generator rejects them) |
|---|---|
| Filled paths: lines, quadratics, cubics; nonzero and even-odd | Layers, clips, fast clips, masks |
| Stroked paths (joins, caps, no dashes) | Gradients, images, shaders, analytic shapes (`kvg_draw_rect` and friends) |
| Solid colors with alpha, normal src-over blending | Blend modes other than normal, filters, captures |
| One target, one frame | Projections, text, hit testing |

With these, coarse's layer handling (`:45750-45830`) and fine's layer, mask and capture paths drop out. What's left of fine is `kvg__cpu_fine_strips`'s solid, `mix_normal` path.

## A koibl graph for the CPU backend

### Why not the CPU backend's shape

Copying the CPU backend's structure stage for stage (batch → join → coarse → fine) would put a frame-sized join and frame-sized command lists in the middle. Those are exactly the buffers koibl exists to avoid, and "bin as early as possible" (*from user*, via the PhD thread) points the other way. Each fine tile would also need the 16 KB wide-tile buffer, four times a tile's memory.

What we keep: the CPU backend's **per-draw** work, unchanged, as the body of one stage. It touches one draw at a time, so its memory is bounded by the largest draw, not by the frame.

### Draw order: the ordered merge

Blending is order dependent, so every pixel must see draws in draw order. With *D* draw instances working in parallel, draws finish out of order. The graph restores order without a sort:

1. **Static round robin.** Draw instance *k* handles draws *k*, *k + D*, *k + 2D*, … in that order. It is a source stage: it needs no input queue.
2. **Bin by tile row at the producer.** A strip is one tile row tall (4 pixels). Instance *k* puts each strip on queue *q[k][f]*, where *f* = row mod *F* is the fine instance that owns the row.
3. **Punctuation.** After each draw, instance *k* puts an end-of-draw marker on all *F* of its queues.
4. **Ordered merge.** Fine instance *f* keeps the number of the next draw *d*. It pops only from *q[d mod D][f]*, blends the strips into its rows, and moves to *d + 1* at the marker.

This is R4's "bound the skew" fix for joins ([R4, Joins](r4-forward-progress.md#joins)) made concrete with punctuation, and it is windowing by screen region (rows) as R4-Q2 suggested.

### Why the merge can't deadlock

Let *m* be the smallest draw number any fine instance is waiting on, and *k* = *m* mod *D* its producer.
- No fine instance is past *m* on its rows, and none can pass it without *k*'s marker for *m*.
- *k* handles its draws in order, so its queues hold nothing from draws before *m* (all fines have consumed those) and nothing after *m* until it has finished *m*.
- If *k* hasn't finished *m*: every queue of *k* holds only draw *m*'s records. Every fine instance is waiting on draw *m* (none can be past it), so each one consumes its queue from *k*. So *k* always gets room back and finishes *m*.
- If *k* has finished *m*: all of *m*'s records and markers are queued, and the fine instances at *m* consume them.

Either way some stage can run, so the graph finishes, with every queue bounded. Other draw instances may fill their queues and stop, which costs parallelism but never progress. The bound on skew is one draw per instance.

### A step that does nothing

koibl's worker treats "has input" as "runnable" ([R4 rule 4](r4-forward-progress.md#rules)). A fine instance whose wanted queue is empty but whose other queues have data would run a step that does nothing, and the worker restarts its scan from the most downstream stage, which is the same fine stage. With *F* ≥ workers, every worker could spin on fine steps and never reach a draw stage. So the runtime needs a way for a step to say "I made no progress": a status `KOIBL_BLOCKED` that the worker treats as "not run" and keeps scanning. This is a runtime change for M3.

## Building koivg on x86

- `koicc` (`koicc/build/bin/koicc`, a driver around the system compiler plus koicc's plugin) builds a program that includes `koivg.h`.
- One file must define the implementation macros of every hw library koivg uses: `HWDS_IMPLEMENTATION`, `MEMS_IMPLEMENTATION`, `WINDZ_IMPLEMENTATION`, `SCRIPZ_IMPLEMENTATION`, `HWRP_IMPLEMENTATION`, `HWOTF_IMPLEMENTATION`, `HWSB_IMPLEMENTATION`, `SLUGZ_IMPLEMENTATION`, then `KOIVG_IMPLEMENTATION`. `kb_text_shape.h` needs its own translation unit with `KB_TEXT_SHAPE_IMPLEMENTATION`. Include paths: `hw/`, `hw/dependencies/{kb,stb,minicoro}`. Without these, `hw_ds.h:1418` fails on `hwds__top_bit`.
- That translation unit takes about 30 s to compile. Compile it once.
- **CPU backend:** `options.backend = kvg_backend_cpu`. `kvg_clear` before `kvg_begin_frame`. `kvg_get_target_pixels` returns float RGBA with `stride` in floats (1024 for 256 pixels). A test path rendered as expected: an 8-bit color 0.1 reads back as 25/255 = 0.098, because solid colors are stored as RGBA8 in paints.
- **GPU:** `koi_init({KOI_BACKEND_VULKAN})` then the default kvg backend gives `kvg_backend_koi` on the **RTX 2080 SUPER** (8 GB; the overview's "RTX 2080"). With the rerun policy the first frame ran twice (`runs = 2`): the buffers grew once. The bump counts (`kvg__bump`, `:2209`) are what `kvg__device_grow` (`:44140`) sizes buffers from, so they are the high-water marks to report.

## Open questions

| ID | Question | Where |
|---|---|---|
| R11-Q1 | How large is the device code once extracted, and how much does the 4 KB instruction cache slow it? | M3 P2–P3 |
| R11-Q2 | Is the tiles' float math bit-identical to x86's? RV32IMAF has fused multiply-add and clang contracts `a*b+c` by default; x86-64 without `-mfma` doesn't. Likely fix: `-ffp-contract=off` on the tiles. | M3 P2 |
| R11-Q3 | Does fine's draw-order streaming (pixels updated in DRAM per strip) cost more in vcache traffic than the CPU backend's tile-at-a-time fine? | M3 P4 |
| R11-Q4 | How big is the largest draw's scratch on real scenes, and should the draw stage be split (flatten, then tile and strips per row band) to bound it further? | M3 P4, M4 |
