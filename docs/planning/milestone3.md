# Milestone 3: koivg's stages on koibl

Status: **done** (2026-12-27). Everything below is *from Claude* unless marked otherwise. *From user:* Claude makes the milestones' decisions and reports them at the end. Labels are explained in [overview.md](overview.md).

## Contents

- [1. Goal](#1-goal)
- [2. Decisions this milestone starts from](#2-decisions-this-milestone-starts-from)
- [3. Phases](#3-phases)
  - [3.1 P1: our copy of koivg, the scene tool and the references](#31-p1-our-copy-of-koivg-the-scene-tool-and-the-references)
  - [3.2 P2: the device subset and the graph on x86](#32-p2-the-device-subset-and-the-graph-on-x86)
  - [3.3 P3: the graph on the board](#33-p3-the-graph-on-the-board)
  - [3.4 P4: measurements](#34-p4-measurements)
  - [3.5 P5: write-up](#35-p5-write-up)
- [4. Design](#4-design)
  - [4.1 The pipeline](#41-the-pipeline)
  - [4.2 The graph](#42-the-graph)
  - [4.3 Records on the queues](#43-records-on-the-queues)
  - [4.4 Memory](#44-memory)
  - [4.5 Runtime and API changes](#45-runtime-and-api-changes)
  - [4.6 Checking the image](#46-checking-the-image)
  - [4.7 Code layout](#47-code-layout)
- [5. Investigations](#5-investigations)
- [6. Open questions](#6-open-questions)

## 1. Goal

*From user:* copy koivg into this project, port its stages to koibl starting from its **CPU backend**, and render a scene to a PNG. The CPU backend's output is the image reference. The baselines are the same stages in **bulk mode** on the board, and **koivg's buffer high-water marks on the RTX 2080**.

Done when:
1. A generated koivg scene renders on the board through a koibl graph, is written as a PNG, and its RGBA8 pixels **equal** the CPU backend's, byte for byte.
2. Memory is reported for streaming and bulk mode on the board (queue high-water marks, scratch, target), against koivg's GPU buffer high-water marks on the RTX 2080 SUPER and the CPU backend's arena use, for the same scenes.
3. Time is reported for 1–4 workers in both modes.

## 2. Decisions this milestone starts from

- *From user:* koivg is our own copy, ported from its CPU backend, which stays as the port source and image reference; the hybrid backend is removed. PNG output. Baselines: bulk mode on the board and RTX 2080 high-water marks. Bin early; spill to DRAM; forward progress is required; BlackParrot is the host.
- *From research* ([R11](../research/r11-koivg-cpu-backend.md)):
  - the CPU backend's per-draw work (flatten, tile, sort, strips) needs memory bounded by one draw, and runs unchanged inside one stage;
  - the frame-sized steps (join, coarse's command lists) are replaced by binning strips by tile row in the draw stage, and an **ordered merge** in the fine stage, which can't deadlock ([R11, why](../research/r11-koivg-cpu-backend.md#why-the-merge-cant-deadlock));
  - koivg builds on x86 with koicc, for both the CPU backend and Vulkan on the RTX 2080 SUPER.
- *From Claude:* the **feature scope** of [R11](../research/r11-koivg-cpu-backend.md#feature-scope-for-m3): filled and stroked paths with solid colors and normal blending. The scene generator rejects anything else.
- *From Claude:* **the scene is encoded on x86 at build time**, like a recorded `kvg_scene`, and BlackParrot loads it. Encoding is CPU-side work in koivg on every backend, and koivg's encoder (with text, fonts and the rest of the API) is far too large to port to BlackParrot for no research value. BlackParrot still hosts the run: it loads the scene into DRAM, builds and runs the graph, checks the image and writes the PNG.
- *From Claude:* the per-batch **tag scans** (prefix sums over the path and coverage tags) are done by the scene tool, as part of encoding. On the GPU they are a stage; on the CPU backend they are a sequential pass at the start of each batch job. They are small next to flattening, and they can become a koibl stage later.

## 3. Phases

In order. Each phase ends with something that runs.

| Phase | Status | Where |
|---|---|---|
| P1 our copy of koivg, the scene tool and the references | Done | `dependencies/koivg/`, `tools/kvg/` |
| P2 the device subset and the graph on x86 | Done (bit-exact) | `dependencies/koivg/kvg_dev.h`, `tests/kvg/kvg.c`, `koibl/host/x86/` |
| P3 the graph on the board | Done (bit-exact, PNG identical; [bringup.md B15](../bringup.md)) | `tests/kvg/` |
| P4 measurements | Done ([bringup.md B20](../bringup.md)) | `tests/kvg/`, `tools/kvg/` |
| P5 write-up | Done (B15, B19, B20; [milestone5.md](milestone5.md) carries on) | `docs/` |

### 3.1 P1: our copy of koivg, the scene tool and the references

- `dependencies/koivg/`: `koivg.h` and the hw headers it needs, from hw `d177f61`, with the **hybrid backend removed** (*from user*). The removal is one commit so it can be read on its own.
- `tools/kvg/kvg-scene`: an x86 program built with koicc. Given a scene name and size, it:
  1. generates the scene through koivg's API (a seeded random set of filled and stroked paths, [4.1](#41-the-pipeline));
  2. renders it with the **CPU backend**, and writes the reference PNG (RGBA8, sRGB-encoded, as `kvg_encode` writes it) and the float target;
  3. exports the encoded scene as a C header for BlackParrot ([4.3](#43-records-on-the-queues));
  4. prints the CPU backend's per-frame sizes: lines, tiles, strips, alpha words, command words, arena bytes.
- `tools/kvg/kvg-gpu`: the same scene on the **RTX 2080 SUPER** through koivg's Vulkan backend with the rerun policy. It prints the GPU bump counts and buffer sizes after the frame: the external memory baseline (*from user*).

### 3.2 P2: the device subset and the graph on x86

- `dependencies/koivg/kvg_dev.h`: the subset of `koivg.h` the stages call (types, flattening and stroking, tile walk, strip and cell helpers, blend), copied with the source line of each piece. It must compile for RV32 (tiles), RV64 (BlackParrot) and x86.
- `tests/kvg/kvg.c`: the koibl program, one source file: the `draw` and `fine` stages and BlackParrot's `main` ([4.2](#42-the-graph)).
- `koibl/host/x86/`: a host runtime for x86 that runs a koibl program with `koibl_run_host`, so the whole program runs natively. The x86 run must reproduce the reference PNG byte for byte before anything goes to the board.

### 3.3 P3: the graph on the board

The program on the board, small scene first: correct image, PNG written, then the full scene set. Measure the instruction-cache cost (R11-Q1) first, before tuning anything else.

### 3.4 P4: measurements

For each scene: streaming and bulk, workers 1–4, and the draw/fine split (*D*, *F*). Memory: queue high-water marks, draw scratch, target; against the GPU high-water marks and the CPU backend's arena. Time: cycles per frame, and per stage where the markers allow.

### 3.5 P5: write-up

`bringup.md` lab notebook entries, this document's results, the overview's status, and the final decisions report.

## 4. Design

### 4.1 The pipeline

![The scene tool on x86 encodes the scene and renders the reference; BlackParrot loads the scene, runs the graph of D draw instances and F fine instances on the tiles, then reads the image and writes the PNG](img/m3-graph.svg)

1. **x86, build time:** `kvg-scene` generates the scene through koivg's API, runs the tag scans, and exports per batch the arrays the CPU backend's batch job reads, plus a per-draw table. It also renders the reference with the CPU backend.
2. **BlackParrot:** copies the scene into DRAM (`koibl_buffer_new`, `koibl_write`), builds the graph, runs it, reads the RGBA8 image back, compares it with the reference's per-row checksums, and writes a PNG (stored, uncompressed deflate) to the console as hex, which `hb-board.sh` turns into a file.
3. **Tiles:** the graph in [4.2](#42-the-graph).

**Scenes** (*from Claude*): `shapes-N`, *N* random closed paths of 3–8 cubic or quadratic segments, filled (nonzero or even-odd) with random colors and alpha 0.4–1, a quarter of them also stroked (width 1–6, round, miter or bevel joins). Sizes 256 × 256 and 512 × 512. *N* from 16 to 1024 gives the memory curve. All seeded, so every tool sees the same scene.

### 4.2 The graph

From [R11](../research/r11-koivg-cpu-backend.md#a-koibl-graph-for-the-cpu-backend):

| Stage | Instances | Inputs | Outputs | One step |
|---|---|---|---|---|
| `draw` | *D* (source) | none | *F* queues, `q[k][0..F-1]` | Takes its next draw (by the owner table), flattens, tiles, sorts and makes strips into its scratch (the CPU backend's `kvg__cpu_batch_draws` loop body, unchanged). Later steps emit the strips, split into pieces that fit the bound, to the queue of each strip's tile row. Ends a draw with a marker on all *F* queues. |
| `fine` | *F* | *D* queues, `q[0..D-1][f]` | none | Clears its rows first. Then, for the next draw *d*, pops records from `q[owner(d)][f]` and blends them into the float target rows it owns, `KOIBL_BLOCKED` if that queue is empty. At the end, encodes its rows to RGBA8. |

- **Owner table** (*from Claude*): `owner[d]` is the draw instance that handles draw *d*. All draws of one path (a fill and its stroke) share an owner, so the path is flattened once, as in the CPU backend (`kvg__coverage_tag_previous`, `koivg.h:45282`). Paths go round robin. The table is data, so smarter balancing is a later experiment.
- **Tile rows** (*from Claude*): fine instance *f* owns tile rows *r* with *r* mod *F* = *f*: interleaved so every fine instance gets work from every part of the image.
- *D* + *F* ≤ 12 stages and *D* × *F* ≤ 16 queues, the descriptor's limits. On 4 tiles, *D* = *F* = 2 to 4.
- Bulk mode runs the same graph: draws first into queues big enough for the whole frame, then fine. That is the GPU-style baseline.

### 4.3 Records on the queues

Queue items are 32-bit words ([milestone2.md 4.4](milestone2.md#44-what-the-api-leaves-for-later)). A record is several words. Each queue has one producer and one consumer, and a commit lands all of a step's words at once, so a record is never split between steps and the consumer can pop a header and then exactly the rest.

| Record | Words |
|---|---|
| Strip piece | header (`dense` column count), `xy`, `widths` (as `kvg__strip`), then `dense` alpha columns |
| End of draw | header `0xffffffff` |

A strip's dense columns are split into pieces of at most `bound − 3` columns; only the last piece keeps the solid run. Pieces cover the same pixels with the same coverage, so the image doesn't change. The draw stage's per-output bound is 128 / *F* words.

The **scene in DRAM**, written by BlackParrot: a header of `u32` offsets, then per batch the CPU backend's batch arrays (tag words, coverage words, points, transforms, styles, draw tags, trims) and the tag scans (path monoids, coverage monoids, path entries, path first tags), then per draw its batch, local index, owner and premultiplied color. The draw stage rebuilds a `kvg__cpu_batch` from the offsets on the tile.

### 4.4 Memory

| Item | Streaming | Bulk |
|---|---|---|
| Queues | *D* × *F* × capacity (a few KB each) | Sized for the frame |
| Draw scratch | *D* × the largest draw's lines, tiles and strips | Same |
| Target | Width × height × 16 bytes (float RGBA, as the CPU backend) | Same |
| Output | Width × height × 4 bytes | Same |

Queue and scratch high-water marks are what's compared with the GPU's lines, tiles, strips, alphas and PTCL buffers. The target exists on every backend and is reported separately.

### 4.5 Runtime and API changes

| Change | Why |
|---|---|
| `KOIBL_BLOCKED` step status: "no progress", the worker keeps scanning; on BlackParrot and x86 the scheduler moves on | The fine stage's ordered merge ([R11](../research/r11-koivg-cpu-backend.md#a-step-that-does-nothing)) |
| `koibl_buffer_new(g, bytes)` → `koibl_dptr`; `koibl_write`, `koibl_read`; `koibl_ptr(d)` on the device side | Scene data, scratch, target and output in DRAM. States hold `koibl_dptr`s, not pointers ([R10](../research/r10-single-source.md#data-the-two-sides-share)). |
| The koibl heap moves to `0x84000000`–`0x8c000000` (128 MB) | 8 MB is too small for bulk mode's queues and the target. BlackParrot's image starts at `0x82000000` and is a few MB, and the vcache windows alias past `0x90000000` ([bringup.md 3.5](../bringup.md)). |
| `koibl/host/x86/`: graphs run on x86 with `koibl_run_host`, buffers in host memory | Fast checks before the board |
| `-ffp-contract=off` on the tiles | Bit-identical floats with x86 (R11-Q2) |

### 4.6 Checking the image

- x86: the koibl program's image against `kvg-scene`'s CPU-backend image, RGBA8 and float target, byte for byte.
- Board: BlackParrot checks each row's CRC-32 against the reference's (in the scene header), reports mismatching rows, and writes the PNG. `hb-board.sh` saves the PNG and compares it with the reference.

### 4.7 Code layout

| Path | Contents |
|---|---|
| `dependencies/koivg/` | Our copy of koivg and the hw headers (hybrid removed), and `kvg_dev.h` |
| `tools/kvg/` | `kvg-scene` and `kvg-gpu` (x86, koicc), scene generator shared by both |
| `tests/kvg/kvg.c` | The koibl program |
| `koibl/host/x86/` | x86 host runtime |
| `build/kvg/` | Generated scene headers, reference PNGs, logs |

## 5. Investigations

| ID | Investigation | Phase | Research link |
|---|---|---|---|
| M3-I1 | Device code size of the draw and fine stages, and the instruction-cache cost: run time with the stages' code ordered differently, and against the code's size | P3 | R11-Q1 |
| M3-I2 | Float bit-exactness: x86 vs tiles with and without `-ffp-contract=off` | P2–P3 | R11-Q2 |
| M3-I3 | Memory: streaming vs bulk vs GPU vs CPU backend, per scene | P4 | R4-Q2 |
| M3-I4 | Time: 1–4 workers, streaming vs bulk, *D* and *F* | P4 | — |
| M3-I5 | Fine's DRAM traffic: per-strip read-modify-write of the target vs tile-at-a-time | P4 | R11-Q3 |
| M3-I6 | Largest draw scratch per scene | P4 | R11-Q4 |

Outcomes:
- **I1:** 48.8 KB of tile text against a 4 KB I-cache ([B15](../bringup.md)). Placing libc 0x1e0 bytes higher cost 10% ([B18](../bringup.md)), so layout is a ±10% effect. Reordering stages was not tried.
- **I2:** bit-exact needs `-ffp-contract=off`, no `-ffast-math`, and a shared libm ([B15](../bringup.md)).
- **I3:** streaming 4 KB of queues on every scene; bulk 18 KB to 2.1 MB; GPU 53 KB to 5.7 MB used, 224 KB to 14 MB allocated; CPU backend arena 1.6–8 MB ([B20](../bringup.md)).
- **I4:** D4 F4 is fastest everywhere, 3.1–3.7× over one worker. Streaming and bulk are within ±5% ([B20](../bringup.md)).
- **I5:** not measured separately. [B19](../bringup.md) found fine's time is mostly the sRGB encode, not the blend: dropping the blend saved ~5M of 141M cycles on shapes-16-256.
- **I6:** a draw's temp peaks at 10.8–28.9 KB ([B20](../bringup.md)).

## 6. Open questions

| ID | Question | Status |
|---|---|---|
| M3-Q1 | How fast is BlackParrot's console for a 256 KB PNG as hex, and is a faster path (the ARM reading DRAM) needed? | Resolved: not needed. The 263 KB PNG prints within a 36 s run ([B15](../bringup.md)) |
| M3-Q2 | Do the tiles' toolchain and newlib provide the libm functions flattening needs (`sinf`, `cosf`, `atan2f`, `powf`, `asinf`, `acosf`)? | Resolved: newlib has them, but glibc differs by up to 1 ulp. All three machines use `kvg_math.h`, newlib's fdlibm sources ([B15](../bringup.md)). GCC 9.2 doesn't lower `fminf`/`fmaxf`; `kvg_dev.h` maps them to `fmin.s`/`fmax.s` ([B19](../bringup.md)) |
