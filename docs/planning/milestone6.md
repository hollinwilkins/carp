# Milestone 6: stages in blocking style

Status: **done** (2026-12-28). Everything below is *from Claude* unless marked otherwise. *From user:* Claude makes the milestones' decisions and reports them at the end. Labels are explained in [overview.md](overview.md).

## Contents

- [1. Goal](#1-goal)
- [2. Decisions this milestone starts from](#2-decisions-this-milestone-starts-from)
- [3. Phases and results](#3-phases-and-results)
- [4. Design](#4-design)
  - [4.1 The API](#41-the-api)
  - [4.2 A step is a resume](#42-a-step-is-a-resume)
  - [4.3 Two kinds of stack](#43-two-kinds-of-stack)
  - [4.4 Refill: fewer switches](#44-refill-fewer-switches)
  - [4.5 Waiting on a word: koibl_yield_on](#45-waiting-on-a-word-koibl_yield_on)
  - [4.6 End of stream](#46-end-of-stream)
  - [4.7 The I-cache](#47-the-i-cache)
- [5. Measurements](#5-measurements)
- [6. Could it run in the scratchpad?](#6-could-it-run-in-the-scratchpad)
- [7. Open questions](#7-open-questions)

## 1. Goal

*From user* (2026-12-28), after the comparison with Allo's streams: "Definitely switch to blocking style away from the state monads. This is much easier code to read and maintain."

Until M5 a stage was a step function, `koibl_status f(State *, koibl_io *)`. It popped what was there, emitted at most `bound` items per output, and returned. Anything that had to survive between steps lived in State as an explicit state machine: phases, cursors, "markers sent" bitmasks. M5's `koibl_deep_call` and `koibl_yield` let one function (koivg's flattener) keep its place on a DRAM stack, but the stage around it was still a step function.

M6 makes every stage a plain loop:

```c
__stage__ void g1_bin(void *unused, koibl_io *io) {
    int buf[BIN_POP], n;
    while ((n = koibl_pop(io, 0, buf, BIN_POP)))
        for (int j = 0; j < n; j++) koibl_emit(io, g1_key(buf[j]), buf[j]);
}
```

`koibl_pop` waits for input and returns 0 at end of stream. `koibl_emit` waits for room. The stage's locals and its place in the loop survive every wait, on any tile.

Done when:
1. Every koibl program (g1_koibl, order, yield, kvg, kvg2 with its variants) is written in blocking style and gives the same results on x86 (`koibl-cpu-test.sh`, jittered), on the board, and across cells (`--hb`).
2. Step functions and `koibl_deep_call` are gone from the public API.
3. The cost is measured against the step versions, and the default stack mode is chosen from the data.

## 2. Decisions this milestone starts from

- *From user:* blocking style, as above. *From user* (R16): koibl keeps its own names (stage, queue, pop and emit); new pieces get koibl-style names.
- *From research* (the Allo comparison, 2026-12-28): Allo's model (every kernel resident, blocking FIFOs, a Kahn network) can't be koibl's. koibl has more stage instances than tiles, reconvergent graphs need R4's rule 4, and queues are shared by several producers and consumers. Allo's own tests have a regression for the artificial deadlock that sequential kernels hit (`tests/dataflow/test_hierachical.py:70-78`). So blocking style here is a *coroutine* over koibl's scheduler. A stage that waits gives its tile back; the graph's guarantees (R4) stay as they are.
- *From Claude:* keep the worker loop, the queues (Q3) and the reserve-before-run rule unchanged. A step becomes "resume the stage until it waits" (4.2). Then the scheduler, the bridges and the forward-progress argument need no change.

## 3. Phases and results

| Phase | Status | Commits |
|---|---|---|
| P1 coroutines in the runtime (tiles, BlackParrot, x86), the plugin and koiblcc; g1_koibl converted | Done | 843976b |
| P2 order and yield; `koibl_yield_on`; DRAM mode by default; I-cache layout | Done | c8abf00, 1bc51c7 |
| P3 kvg and kvg2; `koibl_stage_io` | Done | 53f899b, f16f2c8 |
| P4 step functions and `koibl_deep_call` out of the API | Done | 199e01e |
| P5 write-up | Done | this file, [bringup.md B30](../bringup.md) |

- **Done-when 1, met.** All six programs pass `scripts/koibl-cpu-test.sh` (13 runs each with SEEDS=4: 1–4 workers, then 2, 3 and 8 jittered threads per seed). They pass on the board with every config's checks (`bad_rows=0`, `errors=0`, `join_error=0`). kvg2 with `KVG2_ORDER=1` and with `KVG2_CURVES=8` passes on x86, and `KVG2_ORDER=1` on the board. `--hb` builds generate for g1_koibl and kvg2, and g1_koibl's stream phase runs across cells in the simulator: 137.49 cycles per item in 173 steps, against 215.9 in 992 for step style (B30).
- **Done-when 2, met.** The plugin accepts only `void f(State *, koibl_io *)`. `koibl_deep_call`, its tile assembly and its host versions are deleted. `koibl_step_fn` stays internal: the bridges between cells and M1's hand-written tests (tests/g1, bench/manycore/deadlock) still use it, and the runtime's step is one.
- **Done-when 3, met:** section 5. Every blocking stage runs on a DRAM stack by default (4.3, 6).

## 4. Design

### 4.1 The API

| Call | Meaning |
|---|---|
| `koibl_pop(io, i, out, max)` | up to `max` items from input `i`, waiting for at least one; 0 when the input is closed and empty |
| `koibl_pop_n(io, i, out, n)` | exactly `n` (a record), waiting for each; fewer only at end of stream |
| `koibl_pop_any(io, &in, out, max)` | from whichever input has items; 0 when every input is closed and empty |
| `koibl_try_pop(io, i, out, max)` | never waits |
| `koibl_emit(io, o, v)` | one item, waiting for room |
| `koibl_emit_n(io, o, v, n)` | `n` items together, with no other producer's between them (a record on a shared queue); `n` ≤ the output's bound |
| `koibl_yield()` | let other stages run; go on later, perhaps on another tile |
| `koibl_yield_on(word, seen)` | wait until `*word != seen` (4.5) |
| `koibl_state()`, `koibl_stage_io()` | the running stage's State and `koibl_io`, for code called without them (kvg2's line hook inside koivg's flattener) |

A stage ends by returning. Its outputs close as before: when every producer of a queue has finished, the queue closes, and its consumers' `koibl_pop` returns 0 once they have drained it.

Records: when several producers share a queue, a record must go out with `koibl_emit_n`. Otherwise a mid-record commit (4.4) could let another producer's items in. Point-to-point queues (kvg's `q[k][f]`, kvg2's `q[g][b]` and `order[b] → band[b]`) can use `koibl_emit` freely.

### 4.2 A step is a resume

The worker loop is unchanged. It scans the stages downstream first, claims one, checks that it can run, reserves `bound[o]` on every output, runs a step and commits. For a blocking stage, the step function is `koibl__coro_step`. It resumes the stage's coroutine with that step's room reserved, and returns when the stage waits. Then it reports why it waited in the stage's `pending` word. The scan uses that word to skip the stage until it can go on:

| `pending` | The stage waits for | The scan runs it when |
|---|---|---|
| 0 | any input | as a step function: some input ready, or all closed |
| 1 | room, or after `koibl_yield` | always (room is checked for every stage anyway) |
| 2 + i | input i | input i has items, or is closed |
| `KOIBL__WAIT_WORD` | a word to change (`koibl_yield_on`) | `*watch != seen` |

A resume that made no progress (it popped and emitted nothing) returns `KOIBL_BLOCKED`, as a step function did. The worker gives the room back and doesn't count a step. So forward progress (R4) holds as before: a step never waits on another stage, it gives the tile back.

### 4.3 Two kinds of stack

A stage's frames survive a wait, and the stage may go on on another tile. So its stack can't be the tile's own. Two modes, chosen per stage kind by the host from koiblcc's stack report (`koibl__kind_stack[]`, written by `koibl-stack.py`: the stage's call-graph depth plus 384 bytes for the runtime's frames under it):

- **DRAM mode** (the default): the stage runs on its own stack in DRAM, allocated in the cell it runs in. A switch saves 25 callee-saved registers on the stage's stack and switches `sp` (`koibl__coro_switch`). The worker's registers stay on the tile's stack in DMEM.
- **DMEM mode** (`-DKOIBL_CORO_DMEM=1024`): the stage runs on a 1 KB coroutine area in DMEM, at the same address on every tile, so pointers into its frames stay right wherever it runs. When it waits, the area's live part `[sp, top)` is copied to a DRAM save area. Resuming copies it back, unless this tile's area still holds that copy (`resident`, `gen`). A canary at the area's bottom catches a stage that ran past it.

A resume loads the stage's `koibl_coro` (state, stack, mode, sp, gen) in one round trip to DRAM.

On hosts, a blocking stage is a coroutine on a host stack: ucontext on x86, `koibl__swap` on BlackParrot from a pool of 16 × 32 KB stacks. `koibl_state()` and `koibl_stage_io()` are read through calls there, because in the CPU runtime a stage can resume on another thread.

### 4.4 Refill: fewer switches

When a blocking stage fills its reservation on an output, `koibl_emit` doesn't wait. `koibl__emit_wait` commits what the stage emitted there and reserves another `bound[o]` in place. It switches only when the queue is really full. The first version switched at every `bound`, as a step function returns. With refill, g1_koibl's streaming runs take about 800 steps instead of about 3,000, and their queues fill to capacity (hwm 64, 128, 64). Refill accounts for most of the gain over step style (section 5).

### 4.5 Waiting on a word: koibl_yield_on

order's producers wait for the join window to admit their ticket, and kvg2's geoms (with `KVG2_ORDER`) also wait for a chunk. With `koibl_yield` they would be resumed on every scan, only to find the condition still false. `koibl_yield_on(&j->h, h)` instead records the word and the value the stage saw. The scan then tests the word with one load and resumes the stage only once the word has changed. The stage reads the word *before* checking its condition, so a change between the check and the wait still wakes it.

Which word to watch, when a producer is out of chunks: the head ticket's producer waits for the pool's count (it may take the reserve). Every other producer waits for the head to move, which also frees chunks. That avoids waiting on two words.

### 4.6 End of stream

A closed input is exhausted only when `head == tail`. A `try_pop` can see none while another consumer's over-claim (`amoadd` on `ready`, then a refund) is in flight. Two consumers could then each see the queue empty because of the other's overshoot, and one would end early. `koibl_pop` on a closed input retries until `head == tail` (`closed_pop`).

### 4.7 The I-cache

The tile I-cache is 4 KB and direct-mapped (`bsg_machine_core_icache_entries_gp = 1024`, `bsg_bladerunner_pkg.sv:64`). The first M6 runtime put about 4.7 KB of runtime code ahead of the stage code, and every program got slower, step functions too. In the order test's step version, `s_scan` landed on the same sets as the worker loop: scan w=1 took 1.41M cycles against 0.98M. Fixes:
- one copy of `koibl_mpmc_try_pop` (`koibl__try_pop`) and of the commit (`koibl__commit`), not one inlined at every call site;
- the cold paths (`koibl__pop_wait`, `closed_pop`, `coro_start`) in `.text.koibl_cold`, after libc;
- `koibl__coro_switch` in `.text` next to the worker loop. In `.text.koibl_deep`, after libc, it shared sets with the loop and missed on every switch.

## 5. Measurements

KV260, 2×2 tiles. "Step" is the build at 9a730c1 (before M6), run the same day.

**g1_koibl** (cycles per item):

| | stream w=1 | w=2 | w=3 | w=4 | bulk w=1 | bulk w=4 | BlackParrot |
|---|---|---|---|---|---|---|---|
| step | 520.35 | 265.17 | 175.26 | 129.01 | 657.87 | 354.37 | 572.33 |
| blocking, DMEM mode, no refill | 744.36 | 390.80 | 257.25 | 181.40 | 623.55 | 371.57 | 634.42 |
| blocking, DRAM mode, no refill | 702.71 | 375.86 | 252.32 | 176.77 | 651.71 | 365.20 | 634.56 |
| blocking, DMEM mode + refill | 400.01 | 200.15 | 130.20 | 96.86 | 382.04 | 253.48 | 442.32 |
| **blocking, DRAM mode + refill (final)** | **355.77** | **172.51** | **117.68** | **89.20** | 438.25 | 281.19 | 449.89 |

**order** (cycles; 400 tickets):

| | scan w=1 | w=2 | w=3 | w=4 | concat w=1 | w=2 | w=3 | w=4 |
|---|---|---|---|---|---|---|---|---|
| step | 982K | 466K | 305K | 302K | 4.02M | 2.26M | 1.63M | 1.26M |
| blocking (final) | 897K | 591K | 405K | 403K | 4.06M | 2.56M | 1.87M | 1.50M |

**kvg** (cycles, shapes-16-256):

| | D1 F1 w1 | D2 F2 w4 | bulk D2 F2 w4 | D1 F3 w4 | D3 F1 w4 |
|---|---|---|---|---|---|
| step | 104.4M | 50.7M | 53.3M | 43.9M | 92.8M |
| blocking | 86.9M | 42.9M | 45.0M | 38.3M | 79.2M |

**kvg2** (cycles, shapes-16-256):

| | G1 F1 w1 | G2 F2 w4 | bulk G2 F2 w4 | G1 F3 w4 | G3 F1 w4 |
|---|---|---|---|---|---|
| step (as it was) | 52.7M | 27.0M | 27.9M | 19.5M | 50.0M |
| step, with the encode fix below | 44.3M | 22.6M | 23.4M | 16.4M | 41.8M |
| blocking, first version | 57.7M | 30.4M | 30.1M | 22.1M | 56.5M |
| **blocking (final)** | **46.8M** | **24.1M** | **24.1M** | **17.6M** | **44.8M** |

**One switch** (`tests/switch`: a stage that only yields, 2,000 times, one tile): a step function's step costs 214 cycles. A resume and wait costs 404 in DRAM mode and 752 in DMEM mode, with 4 live words; DMEM mode grows by about 5 cycles per live word.

What the numbers say:
- Where a step function had to stop at every `bound` (g1's streaming stages, kvg's draw), blocking style is faster: g1 stream −31 to −35%, kvg −12 to −17%. Refill is the reason. The first version, without refill, was 35% slower.
- Where the stages switch often by nature (order: a 32-ticket window, a 3-word record per ticket), blocking style costs more: order w≥2 is 13–33% slower. The switch costs about 190 cycles more than a step.
- kvg2 is 5–8% slower than the step version with the same encode fix. A stage's frames now live in DRAM. The local arrays in band's encode and blend had been in DMEM, and spilled to DRAM they made the first version 10–22% slower. Reading the memo's bits as words (it was 12 byte loads), unrolling the channel loops and computing the row mask instead of storing it fixed that. The remaining few percent are mostly geom's tile walk (koivg's code) with its frame in DRAM.

## 6. Could it run in the scratchpad?

*From user* (2026-12-28): "Also, couldn't you make it fit in scratchpad? Why does it have to spill context save to DRAM?"

It can: that is DMEM mode (4.3), and it works for every stage whose depth fits in 1 KB. g1's, order's and yield's stages do (464–720 bytes); geom (3,248) and kvg's draw (3,248) don't. But a stage that waits must leave the tile's DMEM in a state another stage can use, and it may go on on a different tile, which can't read this tile's DMEM. So its live stack has to go somewhere every tile can reach, which is DRAM. DMEM mode copies the live part out at every wait, and back in when the stage resumes on a different tile or after another stage used the area. That copy is the context save the question is about. It costs more than it saves:
- per switch, DMEM mode costs 752 cycles against 404 for DRAM mode (`tests/switch`);
- g1_koibl's streaming runs are 10–14% slower in DMEM mode than in DRAM mode, and order's 2–19% slower;
- only g1's bulk mode is faster in DMEM mode (382 against 438 cycles per item at w=1). There each stage runs once to its end, so it switches rarely, and its locals stay in DMEM.

The tile's own DMEM is small (4 KB for data, the runtime and the worker's stack). In DRAM mode the coroutine area isn't there, which frees 1 KB. So DRAM mode is the default, and `-DKOIBL_CORO_DMEM=1024` turns DMEM mode on for builds that want it. What would make DMEM mode pay is a save that happens only when needed: keep the stack in the area while the stage stays on its tile, and copy it out only when another stage needs the area or another tile resumes this stage (7).

## 7. Open questions

- **Lazy save for DMEM mode.** Copy a waiting stage's stack out only when the area is needed. Another tile that claims the stage would then have to get the stack from this tile's DMEM (remote loads work) while this tile is kept from overwriting it. The stage's claim word could serve as that lock. It would pay when stages stay on their tiles (bulk mode, pinned stages).
- **Leaf work on the tile's stack.** A `koibl_tile_call(fn, arg)` could run a leaf that doesn't wait on the worker's DMEM stack (about 1.1 KB free below the runtime's frames), so its locals are fast even in DRAM mode. That would win back kvg2's last few percent (geom's tile walk) without touching koivg.
- **The step model's `final` race.** The step scan's "all inputs closed and empty" test (`has_work`'s `final`) can see a closed input empty while a consumer's refund is in flight. That is the race 4.6 fixes for `koibl_pop`. Blocking stages don't depend on `final`; the bridges and M1's tests still do. Not seen to fail.
- **Fewer switches in order-like graphs.** A producer that finds the window closed waits on the window's head (4.5). It could also wait for a whole batch of admissions, to switch less.
