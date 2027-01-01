# Milestone 2: koibl, the graph API and its compiler plugin

Status: **complete** (2026-12-27): every phase runs on the board; results in [bringup.md B13–B14](../bringup.md#b13b14-koibl-api-plugin-and-single-source-g1-m2-2026-12-27). Everything below is *from Claude* unless marked otherwise. *From user:* Claude makes the milestones' decisions and reports them at the end. Labels are explained in [overview.md](overview.md).

## Contents

- [1. Goal](#1-goal)
- [2. Decisions this milestone starts from](#2-decisions-this-milestone-starts-from)
- [3. Phases](#3-phases)
  - [3.1 P1: the API and both runtimes, split by hand](#31-p1-the-api-and-both-runtimes-split-by-hand)
  - [3.2 P2: the plugin and the driver](#32-p2-the-plugin-and-the-driver)
  - [3.3 P3: the plugin's checks](#33-p3-the-plugins-checks)
  - [3.4 P4: running a graph on BlackParrot](#34-p4-running-a-graph-on-blackparrot)
  - [3.5 P5: G1 as one source file](#35-p5-g1-as-one-source-file)
- [4. Design](#4-design)
  - [4.1 From one file to two programs](#41-from-one-file-to-two-programs)
  - [4.2 The API](#42-the-api)
  - [4.3 What a run does](#43-what-a-run-does)
  - [4.4 What the API leaves for later](#44-what-the-api-leaves-for-later)
  - [4.5 Code layout](#45-code-layout)
- [5. Investigations](#5-investigations)
- [6. Open questions](#6-open-questions)

## 1. Goal

*From user:* koibl is a plain C library, and a program is **one C source file**. That file holds the host code, which builds and runs the graph on BlackParrot, and the stage code, which runs on the tiles. A **new Clang plugin built on koicc's architecture** compiles it.

Done when:
1. G1 ([milestone1.md 4.5](milestone1.md#45-the-test-graph-g1)) is one C file, `tests/g1_koibl/g1.c`, built by `koiblcc`. On the board it gives the same results as M1's hand-written G1 (0 errors in all 8 phases) at the same speed (within 5%).
2. The same file also runs on BlackParrot alone and gives the same accumulator sums.
3. The plugin rejects each rule violation in [R10](../research/r10-single-source.md#which-functions-are-device-code) with a message naming the line, and has a test for each.

## 2. Decisions this milestone starts from

- *From user:* single source; a new plugin on koicc's architecture, not koicc; a plain C library; BlackParrot is the host; graph-only.
- *From research:* [R10](../research/r10-single-source.md):
  - strip host code rather than extract device code;
  - shared types must lay out the same on RV64 and RV32;
  - BlackParrot names stages by number;
  - BlackParrot reaches DRAM through the vcache window.
- *From research:* M1's measurements ([milestone1.md 5](milestone1.md#5-investigations)):
  - DRAM queues by default (the batched MPMC is as fast per item as a tile ring);
  - streaming beats bulk on time and memory;
  - setting up bulk mode's worst-case queues costs as much as the work itself.

## 3. Phases

In order. Each phase ends with something that runs on the board.

| Phase | Status | Where |
|---|---|---|
| P1 the API and both runtimes, split by hand | Done | `koibl/include/koibl.h`, `koibl/include/koibl_desc.h`, `koibl/host/bp/koibl_host.c`, `koibl/device/koibl_main.c`, `tests/g1_api/` |
| P2 the plugin and the driver | Done | `koibl/plugin/`, `koibl/driver/koiblcc` |
| P3 the plugin's checks | Done | `koibl/plugin/`, `tests/plugin/` (8 tests), `koibl/driver/koibl-stack.py` |
| P4 running a graph on BlackParrot | Done | `koibl/host/bp/koibl_emu.c` |
| P5 G1 as one source file | Done | `tests/g1_koibl/g1_koibl.c` |

### 3.1 P1: the API and both runtimes, split by hand

Build the API in [4.2](#42-the-api) with no compiler work, to separate API problems from plugin problems:
- `koibl/include/koibl.h`: one header for both sides;
- BlackParrot's runtime, which builds the graph descriptor in DRAM and runs it ([4.3](#43-what-a-run-does));
- the tiles' `koibl_device_main`, which reads the descriptor and runs M1's worker loop on it.

Test: G1 written against the API as two files, a tile file and a BlackParrot file, in `tests/g1_api/`. It must match M1's numbers.

### 3.2 P2: the plugin and the driver

- `koibl/plugin/`: a Clang plugin (a Makefile, against koicc's LLVM 21.1.8; *changed in P2:* not CMake, because it is one file and needs no configuration). It finds `__stage__` functions, computes the device functions, and writes `foo.koibl.dev.c` and `foo.koibl.host.c` ([4.1](#41-from-one-file-to-two-programs)).
- `koibl/driver/koiblcc`: runs the plugin, the tile build and the BlackParrot build, in that order.
- `scripts/hb-board.sh` runs a `koiblcc` program the way it runs `tests/` programs.

### 3.3 P3: the plugin's checks

The rules in [R10](../research/r10-single-source.md#which-functions-are-device-code) and the layout check in [R10, shared data](../research/r10-single-source.md#data-the-two-sides-share), each with a test in `tests/plugin/`. A test is a small C file with `// expected-error` comments, checked by Clang's `-verify` as koicc's tests do.

### 3.4 P4: running a graph on BlackParrot

`koibl_run_host(g)` runs the same graph on BlackParrot, using the stage bodies compiled for it:
- queues in BlackParrot's memory;
- a sequential scheduler that picks downstream-first, as the tiles do.

It's the reference the tests compare against ([R10](../research/r10-single-source.md#running-stages-on-blackparrot)).

### 3.5 P5: G1 as one source file

`tests/g1_koibl/g1.c`: M1's G1 as one file. It runs the 8 phases (streaming and bulk, 1–4 workers) on the tiles and once on BlackParrot, checks all results, and prints times. This meets the [goal](#1-goal).

## 4. Design

### 4.1 From one file to two programs

![koiblcc runs the plugin on g1.c, which writes the tile source and BlackParrot's stage table; the tile build and the BlackParrot build follow, and the tile mailbox address passes from one to the other; at run time BlackParrot writes the graph descriptor into DRAM and the tiles run it](img/m2-flow.svg)

`koiblcc foo.c -o build/foo` runs:
1. **The plugin pass:** `clang --target=riscv32-unknown-elf -D__KOIBL_DEVICE__ -fsyntax-only -fplugin=koibl-plugin.so foo.c`. It writes:
   - `foo.koibl.dev.c`: the source with host-only definitions blanked out (line numbers unchanged), then the stage table `koibl__kinds[]` and a tile `main()`;
   - `foo.koibl.host.c`: BlackParrot's stage table (host function, name, `sizeof(State)`, per stage number).
2. **The tile build:** `foo.koibl.dev.c` and `koibl/device/*.c` with the manycore GCC, through `bench.mk`. The result is `build/foo/main.riscv`.
3. **The tile addresses:** `nm` on the tile ELF gives `koibl_mbox`, written to `build/foo/mbox.h`, as in M1 P6.
4. **The BlackParrot build:** `foo.c`, `foo.koibl.host.c` and `koibl/host/bp/*.c` with `riscv64-unknown-elf-gcc`. The result is `build/foo.riscv`.

The plugin's actions are recorded as `AnnotateAttr`s from `koibl.h`'s keywords, as in koicc (`attrs.cpp`):
- `__stage__` marks a stage function;
- `__host__` marks host-only code that the call graph can't classify (for example, a function only BlackParrot calls through a pointer);
- `__device__` marks a tile global.

### 4.2 The API

One header, `koibl.h`, used by both sides. Device-side functions are M1's ([milestone1.md 4.2](milestone1.md#42-stages-state-and-the-stage-table)); host-side functions are new:

```c
#include "koibl.h"

typedef struct { int32_t next, end; } src_t;             // a State: portable layout only
__stage__ koibl_status src_step(src_t *s, koibl_io *io) {  // runs on tiles (and on BlackParrot in P4)
    while (s->next < s->end && koibl_room(io, 0)) koibl_emit(io, 0, s->next++);
    return s->next < s->end ? KOIBL_CONTINUE : KOIBL_DONE;
}

int main(void) {                                         // BlackParrot
    koibl_graph *g = koibl_graph_new();
    koibl_queue *q = koibl_queue_new(g, 64);               // capacity in items
    koibl_stage *src = koibl_stage_new(g, src_step, &(src_t){0, 4096}, sizeof(src_t));
    koibl_produce(src, q, 16);                            // at most 16 items per step
    ...                                                // more stages, koibl_consume(...)
    koibl_run_stats st = koibl_run(g, (koibl_run_opts){ .workers = 4 });
    koibl_state_read(acc, &result, sizeof result);        // final State back from DRAM
}
```

| Host call | Meaning |
|---|---|
| `koibl_graph_new()` | An empty graph in BlackParrot's memory |
| `koibl_queue_new(g, cap)` | A bounded queue of `cap` 32-bit items. Producer count is filled in from the connections. |
| `koibl_stage_new(g, fn, state, bytes)` | A stage running `fn` with a copy of `state` as its State |
| `koibl_consume(s, q)`, `koibl_produce(s, q, bound)` | Connect; `bound` is the most items one step may emit (R4's reserve rule). Since milestone 16 there is no bound: `koibl_produce(s, q)` |
| `koibl_batch(s, n)` | Prefer running `s` when `n` input items are ready ([milestone1.md 4.4](milestone1.md#44-which-stage-a-worker-picks)) |
| `koibl_run(g, opts)` | Run to completion on `opts.workers` tiles (1–4), streaming or `opts.bulk`; returns cycles and queue high-water marks |
| `koibl_run_host(g)` | The same graph on BlackParrot alone (P4) |
| `koibl_state_read(s, dst, bytes)` | Read a stage's final State |

The host runtime checks the graph before running it:
- it rejects a cycle ([R4](../research/r4-forward-progress.md#where-it-breaks));
- it rejects an output whose queue capacity is smaller than its bound ([R4 rules](../research/r4-forward-progress.md#rules));
- it orders the stage table downstream-first itself, so the order in the source doesn't matter.

### 4.3 What a run does

1. BlackParrot lays out the graph in the koibl heap (DRAM, `0x81800000`) through the vcache window ([R10](../research/r10-single-source.md#data-the-two-sides-share)):
   - a descriptor: per stage, its number `k`, the State address, inputs, outputs, bounds and batch size;
   - the States;
   - the queues' headers.
2. BlackParrot writes `(descriptor address, workers, bulk, sequence)` into every tile's mailbox (M1 P6's protocol).
3. Each tile wakes. Tile 0 turns the descriptor into M1's stage table (`k` → `koibl__kinds[k]`) and initializes the queues. After a barrier, tiles `id < workers` run M1's `koibl_worker`.
4. After a second barrier, tile 0 writes the high-water marks and then the sequence number into its mailbox. BlackParrot polls it, as in `g1_bp`.

Costs, from M1 ([bringup.md B11–B12](../bringup.md#b11b12-blackparrot-as-host-m1-p6-2026-12-27)): writing a G1-sized descriptor takes about 100 window stores (about 2,400 cycles), and the launch takes 64. Both are small next to G1's 1.6 M cycles.

### 4.4 What the API leaves for later

The overview lists queues, reserve/commit, yield, spill and resident tiles as part of the API. In M2:

| Item | In M2 | Why |
|---|---|---|
| Queues, reserve/commit | Yes: `koibl_produce`'s bound is the reserve, and commit is M1's | — |
| Resident tiles | Yes: `opts.workers`; with 1 worker G1 has 9 stages on 1 tile | Required (*from user*) |
| Yield | As M1: a step returns `KOIBL_CONTINUE` and keeps its place in its State. No `koibl_yield()` inside a step. | `koibl_yield()` lowering is M4 (*from user*) |
| Spill | Not in M2. All queues are in DRAM, so a queue never needs to spill. Queues small enough to stay in the vcaches (G1 streaming: under 1 KB each) never reach DRAM, which is "on chip when possible" at vcache level. | Tile-memory queues with DRAM spill come with M3's sort/join stages, which need them (M1-Q2) |
| Item types other than 32-bit words | No; a stage packs larger items into several words | G1 and M1's queues use words. M3 decides on item types with koivg's data. |

### 4.5 Code layout

| Path | Contents |
|---|---|
| `koibl/include/koibl.h` | The API, both sides; keywords map to annotations under `__KOIBL_DEVICE__` |
| `koibl/host/bp/koibl_host.c` | Graph building, checks, layout in DRAM, `koibl_run` |
| `koibl/host/bp/koibl_emu.c` | `koibl_run_host` (P4) |
| `koibl/host/bp/koibl_bp.h` | MMIO and the vcache window (M1 P6) |
| `koibl/device/koibl_main.c` | `koibl_device_main`: mailbox, descriptor to stage table, workers |
| `koibl/device/worker.c`, `koibl_runtime.h`, `koibl_queue.h`, `prim.h` | M1's runtime |
| `koibl/plugin/` | The Clang plugin (CMake) |
| `koibl/driver/koiblcc` | The driver (a shell script) |
| `tests/g1_api/`, `tests/g1_koibl/`, `tests/plugin/` | P1, P5 and P3 tests |

## 5. Investigations

| ID | Investigation | Phase | Research link | Result (bringup.md B13–B14) |
|---|---|---|---|---|
| M2-I1 | Launch and descriptor costs through the API vs M1's `g1_bp` | P1 | R10 | Same end-to-end time as `g1_bp` within 1%, once code layout was fixed (below) |
| M2-I2 | Plugin pass time and tile/BlackParrot build time for G1 | P2 | R10 | Plugin 0.07 s, tile build 0.55 s, BlackParrot build 0.4 s |
| M2-I3 | Stage-switch cost added by `koibl_device_main`'s descriptor | P1, P5 | M1 B10 | None: the same worker loop. `g1_koibl` streaming w=4 runs at 107 cycles per sub-item, against M1's 110 |
| M2-I4 | BlackParrot-only run time for G1, as a reference point | P4 | — | 549 cycles per sub-item: 1 tile is 1.25× faster than BlackParrot, and 4 tiles are 5.1× faster |

**Found during M2** (*from Claude*):
- **Code layout in the 4 KB I-cache matters by about 9%.** In `g1_api`, `koibl_main.o` linked between the worker and the stages pushed `g1_step_acc` to wrap around onto `koibl_worker`. The fix is link order: worker, stage code, then cold code. `koiblcc` always links that way. G1's hot code is about 4.1 KB, so it barely fits; koivg's stages (M3) won't. I-cache pressure is the first thing to measure in M3.
- **`size_t` hides from a canonical-type check.** On RV32 it is `unsigned int`. The layout check looks at typedef names (`size_t`, `intptr_t`, …) before canonicalizing.
- **`koibl_stage_new` is variadic,** so a compound-literal State such as `&(src_t){ 0, N }` passes through the macro.

## 6. Open questions

None open. Claude's answers to the questions found while designing:

- **M2-Q1** Does the plugin also need the standalone-tool form? *From Claude:* no, the plugin is enough for this project (R10-Q3).
- **M2-Q2** Should M2 check per-stage stack depth against 4 KB? *From Claude:* only if cheap in P3 (R10-Q2). *Done in P3:* `koiblcc` prints each stage's stack depth (plugin call graph plus GCC's `-fstack-usage`) against the DMEM left after data. G1 leaves at least 1.47 KB free.
- **M2-Q3** Should the driver be C++ like `koicc`? *From Claude:* a shell script. It only runs four commands, and it can become C++ if it grows.
