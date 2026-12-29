# R6: koivg's GPU pipeline: stages, buffers and memory

> **Direction changed after this was written (User, 2026-12-27):** koivg's GPU kernels won't run on HammerBlade. Its stages are ported to koibl from koivg's **CPU backend**, which is kept in our copy as the port source and the image reference ([overview](../planning/overview.md#33-m3-koivgs-stages-on-koibl)). The stage list, buffers and overflow analysis below still hold. The "What HammerBlade needs changed" table no longer applies.

**Status:** first pass from source reading (2026-12-27), koivg as vendored in koicc at `04840f8` (`koicc/dependencies/hw/koivg.h`, about 48.7k lines). Per-stage buffer sizes on real scenes need measuring (M3).
**Question:** What are the stages of koivg's GPU pipeline, how do they hand data to each other, and where does memory go? What has to change to run it on HammerBlade?
**Answer:**
- **A frame is a fixed sequence of kernel launches** grouped into stages: tag scans, flatten, clip, tile, sort, strips, coarse, fine. Each stage appends variable-sized output to a buffer through a bump counter.
- **Buffers are sized for the worst case seen so far.** When a stage overflows, koivg records how much it needed and, depending on the overflow policy:
  - drops the frame and grows next time;
  - reruns the whole frame with bigger buffers, up to 6 times (`KVG__MAX_RUNS`, `koivg.h:44100`);
  - draws an incomplete frame.
  This is exactly what bounded queues are meant to replace.
- **The sort stage is the largest single piece of code:** about 18k of the 48.7k lines (`koivg.h:19251-37185`). Most of it is generated segmented-sort variants tuned for 256-wide workgroups and 32-wide subgroups.
- **To run on HammerBlade, three things must change:**
  - the few vertex/fragment draws (the final copy, effects, the hybrid path) become compute or go away;
  - textures become buffers;
  - the workgroup-size and memory assumptions meet the backend choices in [R2](r2-koicc-backend.md).

## Contents

- [The frame, stage by stage](#the-frame-stage-by-stage)
- [How stages hand off data](#how-stages-hand-off-data)
- [Overflow: how memory is sized today](#overflow-how-memory-is-sized-today)
- [Where the code is](#where-the-code-is)
- [What HammerBlade needs changed](#what-hammerblade-needs-changed)
- [Where bounded queues would go](#where-bounded-queues-would-go)
- [Open questions](#open-questions)

## The frame, stage by stage

`kvg__device_run` (`koivg.h:44119-44138`) runs one frame's compute stages in order. `kvg__device_draw` (`:43675`) then produces pixels.

| # | Stage | What it does | Output (bump-counted where marked) |
|---|---|---|---|
| 1 | Tag scans (path, coverage, draw) | Prefix scans over the encoded scene's tag streams, giving each path and draw its offsets (monoids) | Monoid arrays, one per element |
| 2 | Paint decode | Decodes each draw's brush | Paint records |
| 3 | Layer scan | Matches layer push/pop events | Layer links |
| 4 | Flatten (`:11111`, `:12246`) | Curves and strokes to line segments | `kvg__line` (24 B), **bump: lines** |
| 5 | Clip (`:12992`) | Clip bounds per draw | Bounds |
| 6 | Tile (`:18743`) | Each line to the 4×4-pixel tiles it crosses | `kvg__tile` (12 B), **bump: tiles** |
| 7 | Sort (`:19174` radix, or `:19251` segmented) | Sorts each draw's tiles by position (row, then column). This is a *segmented* sort: one segment per draw. | Sorted tile indices |
| 8 | Strips (`:37185`) | Runs of tiles on one 4-pixel row become strips with coverage (alpha) columns | `kvg__strip` (16 B), **bump: strips, locations** |
| 9 | Coarse (`:39155`) | Per wide tile (256 × 4 pixels), builds a command list (the PTCL) of what covers it, in draw order | PTCL words, strip table, **bump: ptcl, table, blend** |
| 10 | Fine (`:43855`, kernel `kvg__fine` at `:40248`) | One workgroup per wide tile, one invocation per pixel column. Runs the tile's commands and blends in order. | A scratch texture, then a copy draw into the target |

Effects (blur, shadows, morphology, lighting: `:40509`) and hit testing (`:41701`) are extra passes outside this main sequence.

## How stages hand off data

- **All through DRAM buffers.** Each stage writes a whole buffer, and the next launch reads it. There are no on-chip queues between stages: on a GPU the "queue" is the buffer plus the kernel boundary.
- **Variable output uses bump counters** in one `kvg__bump` record (`koivg.h:2209-2222`). An invocation reserves space with an atomic add, and if it would pass the capacity it sets a bit in `failed` (`kvg__bump_stage_*`, `:2224-2232`) and writes nothing.
- **Many launches are indirect** (`koi_launch_indirect`, 36 sites): a setup kernel writes the next stage's grid size from counts, so the host never reads counts mid-frame.
- **Ordering:** the final blend is in draw order, and src-over is associative but not commutative. Coarse keeps commands in draw order per wide tile, and that is what the sort is for: it brings each draw's tiles into position order so strips can be formed. Order is per draw (segment), not global.

## Overflow: how memory is sized today

The overflow policy (`koivg.h:1099-1115`) chooses what happens when a frame needs more than its buffers hold:

| Policy | Behavior |
|---|---|
| next frame (default) | Read the counts back later; the frame that overflowed draws nothing; buffers grow for the next frame |
| rerun | Wait for the counts, grow, and rerun the whole frame (up to `KVG__MAX_RUNS = 6`) (`kvg__api_render_stream`, `:47040-47070`) |
| none | Never read back or grow; an oversized frame draws incompletely |

`kvg__device_grow` (`:44140` on) resizes `lines`, `tiles`, `strips`, alphas (locations), the PTCL and the blend spill from the counts. Tiles are scaled in proportion when lines grew. So **the memory a frame uses is the high-water mark of every intermediate buffer at once.** A scene with many small tiles in one place and a scene spread thin both pay for their own peak in every stage.

The sort already has a **spill path** for segments longer than 2048 tiles (`kvg__segsort_spill_tiles`, `kvg__segsort_spill_schedule`, `:36730-36790`, launched at `:42861-42865`). It's a precedent for handling outliers separately.

## Where the code is

Approximate line ranges in `koivg.h`, from the section banners:

| Section | Lines | Size |
|---|---|---|
| Tag scans and layer scan | 10525–11110 | ~0.6k |
| Flatten and stroke expansion | 11111–12991 | ~1.9k |
| Clip bounds and analytic coverage | 12992–18742 | ~5.8k |
| Tile and tile radix sort | 18743–19250 | ~0.5k |
| Segmented tile sort (generated variants) | 19251–37184 | **~17.9k** |
| Strips | 37185–38085 | ~0.9k |
| Paint, fast path, blend | 38086–39154 | ~1.1k |
| Coarse and fine | 39155–40508 | ~1.4k |
| Filters (effects) | 40509–41431 | ~0.9k |
| Fine in the render pass (pixel-local storage path) | 41432–41700 | ~0.3k |
| Frame buffers, device setup, frame driver | 41827–44200 | ~2.4k |

The rest is the public API, the encoder (the host side that writes the scene), and the CPU and hybrid backends.

## What HammerBlade needs changed

| Item | Today | On HammerBlade |
|---|---|---|
| Backend choice | `kvg__device_init` turns the GPU path off for CPU and GLES 2.0 contexts (`koivg.h:43533-43540`) | Allow it for a HammerBlade context |
| Remove CPU and hybrid backends (User) | `kvg_backend_cpu`, `kvg_backend_hybrid` (`:1055-1078`, `:4816-5700`, `:9790-9870`, …) | Delete in our copy |
| Fine output | Compute writes a scratch texture, then a vertex/fragment copy draw writes the target (`:43917-43944`) | Fine writes a buffer; the host writes a PNG (User: PNG is fine) |
| Pixel-local-storage fine path | Only with fragment features (`device->pls`) | Off (never reported) |
| Effects | Partly fragment shaders (`kvg__hybrid_*_fs`, `:40986-41430`) | Compute effects only, or none at first |
| Textures | About 100 `koi_texture2d` uses: target, atlases, masks, gradient ramps | Backend emulates textures as buffers ([R2](r2-koicc-backend.md#textures-and-draws)) |
| Subgroups | 32-wide subgroup sort variants when the subgroup size is exactly 32 (`:43535-43537`) | Size 1: the workgroup variants are used |
| Workgroup size | 256 for nearly every kernel | Option A in [R2](r2-koicc-backend.md#mapping-workgroups-and-invocations-to-tiles): a tile loops over 256 invocations |
| Workgroup memory | Up to 16 KB (`smem16k` sort variants) | In DRAM through the vcache, or only the variants that fit |

## Where bounded queues would go

Every bump-counted buffer above is a candidate edge for a bounded queue in M4–M5:

```
scene → [scans] → flatten ─lines→ tile ─tiles→ sort ─sorted→ strips ─strips→ coarse ─PTCL→ fine → pixels
```

- **flatten → tile** and **tile → sort** carry the bulk of the intermediate data.
- **Sort is a barrier per segment:** strips for a draw can't start until that draw's tiles are all sorted. That makes sort the main *stateful* stage ([R4](r4-forward-progress.md#classifying-stages)).
- **Binning as early as possible** (User) means tiling lines into screen regions near the front, so each region's data can be finished, and its memory freed, independently.

## Open questions

| ID | Question | Where |
|---|---|---|
| R6-Q1 | High-water marks of each bump buffer on representative scenes (koivg's tests and examples), on the RTX 2080 baseline | M3 |
| R6-Q2 | Which koivg features (text, effects, masks, gradients, images) are in scope for the first HammerBlade frame? | M3 open question |
| R6-Q3 | Which kernels use workgroup memory above 4 KB, and do non-`smem16k` variants exist for each? | M3 |
| R6-Q4 | How big is a frame's encoded scene and output for the board's 128 MB DRAM, at what resolution? | M3 |
