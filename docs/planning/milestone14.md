# Milestone 14: ready masks in DRAM, no stage table in tile memory

Status: **planned** (2026-12-30). Everything below is *from Claude* unless marked otherwise. *From user:* Claude makes the milestones' decisions and reports them at the end. Labels are explained in [overview.md](overview.md).

## Contents

- [1. Goal](#1-goal)
- [2. Decisions this milestone starts from](#2-decisions-this-milestone-starts-from)
- [3. Phases](#3-phases)
- [4. Design](#4-design)
- [5. Measurements](#5-measurements)
- [6. Open questions](#6-open-questions)

## 1. Goal

*From user* (2026-12-30), on the worker's stage cache (`local_stage ls[12]`, 1,200 of the 4,096 bytes of DMEM on every tile, bringup.md B40): "This is really expensive to store this in each tile." "I think we need to get rid of the table from tile memory entirely. What about an array of ready-to-run stages in DRAM?" "Eventually we will want to pin stage types to tiles. So make it a mask per stage type in each cell."

Today each worker copies every stage's static descriptor into its DMEM once per run, then scans all of them between steps (`koibl_worker`, `has_work`, `has_room`). M14 replaces the scan with **ready masks in DRAM**. A tile takes a ready stage from a mask, loads that one stage's descriptor, runs a step and keeps nothing per stage.

Done when:
1. No per-stage table is left in tile memory: DMEM holds only the running stage's context.
2. The 12-stage limit per cell (`KOIBL_WORKER_MAX_STAGES`) is gone.
3. **There is no limit on queue slots** (*from user*: "Make sure to remove the limit on queue slots, as that is not needed"). `KOIBL_MAX_QUEUES` goes: the host sizes the descriptor's queue array, its own graph and its layout arrays for the graph it has, and the bridges' added queues (bringup.md B40: 3 per bridged queue with the spill) never fail a run. The stage descriptors are sized the same way, so `KOIBL_MAX_STAGES` goes too.
4. kvg D4 F4 runs across the two cells of manycore2c, the config B40 couldn't run.
5. Every program passes on x86 (with random interleavings) and on manycore2c. Cycles are reported against the scan (M13/B40), so wins and losses are known.
6. A later phase pins stage types to tiles, with stealing.

## 2. Decisions this milestone starts from

- **Masks, not a FIFO of stage numbers.** This is the user's "array of ready-to-run stages", stored as bits:
  - Setting a bit that is already set does nothing, so several producers waking one consumer need no "already queued" flag.
  - Find-first-set gives priority. Today's scan order is downstream first, which drains queues before they fill and keeps bounded queues small. A FIFO would lose that.
  - One `amoand` both takes and claims a stage (below).
- **One mask per stage type in each cell** (*from user*). A stage type is a step function, and the host's bridge kinds (send, recv, drain) are types too. Bit *i* of type *t*'s mask in cell *c* is the *i*-th instance of *t* placed in *c*. Types are numbered downstream first, and instances in creation order.
- **The bit is the claim.** A stage whose bit is clear is either not runnable or running, so no second tile can take it. A wake-up that arrives while it runs sets the bit again, and the stage runs once more after the current step, possibly finding nothing to do. This replaces the `claim` word and its `amoswap`.
- **The scan stays as the default until the A/B (P3) says otherwise.** The masks are built behind `-DKOIBL_READY`.

## 3. Phases

| Phase | What | Gate |
|---|---|---|
| P0 | No queue-slot limit: `koibl_desc` points to a queue array the host allocates in DRAM at the graph's size; the host's graph, layout and bridge arrays grow as needed (x86 runtime too). Independent of the masks, so it goes first | The x86 suite and the board set pass; kvg D3 F3 across cells with the spill on (B40: 36 > 32) |
| P1 | The protocol on the x86 runtime (`koibl_run` on threads): masks per type per cell, wake-ups, the bit as the claim. The deadlock watchdog and random interleavings run over it. | The x86 suite passes, with every test also under random interleavings |
| P2 | The tile runtime, behind `-DKOIBL_READY`: the mask block in DRAM, take and fetch, wake on commit, pop, close and yield. The host lays out the masks and the per-type descriptor arrays. | The board set passes on manycore2c, one cell and two |
| P3 | A/B against the scan: switch, g1, yield, prefix-sum, hostq_bench, kvg and kvg2 on one cell and two, with the hot runtime's order pinned (`KOIBL__HOT`). DMEM freed. | The numbers decide whether masks become the default (§5) |
| P4 | Masks become the default. `ls[]`, `KOIBL_WORKER_MAX_STAGES` and `KOIBL_MAX_STAGES` go (stage descriptors sized like P0's queues). kvg D4 F4 across cells. | Done-when items 1–4 |
| P5 | Types pinned to tiles: a tile serves a set of types and steals from the rest only after its own masks stay empty. The host or `koibl_place` chooses the sets. | Measured against P4. Watch the I-cache: a pinned type keeps its code resident (the 4 KB I-cache, bringup.md B38) |
| P6 | Docs: bringup, overview, R-notes | — |

## 4. Design

### Layout in DRAM, per cell

- **The mask block:** one word per type in the cell, in priority order, aligned to the vcache's 32-byte lines (8 types per line). More than 32 instances of a type in a cell take further words.
- **Per type:** the descriptor array for its instances, indexed by bit number. Each descriptor holds the static fields the cache holds today (step, state, ports, bounds, capacities, batch, kinds) and the flags that change (done, pending), in one 128-byte block so a fetch is one round trip of pipelined loads.

### Taking work

1. Load the cell's mask words. They are independent non-blocking loads, so all of them cost one round trip.
2. Pick the first type with a nonzero word in this tile's order (for now, priority order; with P5, its own types first), and in that word the lowest set bit.
3. `amoand` that word with the bit cleared. If the returned old value had the bit set, the stage is this tile's. If not, another tile took it: go back to step 1.
4. Fetch the stage's descriptor, test it (`has_work`/`has_room` as today, as a check now rather than a search), and run a step.
5. After the step, commit, then fence, then re-test. If the stage can still run, set its bit again. A source does this after every step until it finishes.

### Who sets a bit

| Event | Bit set | How the setter knows |
|---|---|---|
| A commit makes a queue reach its consumer's batch, or any input count for a stage with batch 1 | The consumer's | The `amoadd` on `ready` returns the old count |
| A pop frees room for a producer that is waiting on a full output | The producer's | The producer's `pending` word says it waits on room (read by the consumer) |
| A close | Every consumer of the queue | Always |
| A bridge ring's commit (send, a direct producer, the drain) | recv's, or the direct consumer's | As for a commit |
| `koibl_yield` | Its own, after the step | Always: a yield means run again |
| `koibl_yield_on(word, seen)` | Open: the writer of `word` is user code (Q3) | — |

Bulk mode sets each stage's bit when all its inputs are closed, which is the same rule as a close.

### Tile memory

DMEM keeps the running stage's descriptor (128 B) and the `koibl_io` block it already has. Of today's 1,200 B, about 1,070 come back. With P5, a tile running the same stage again may keep its descriptor resident and skip the fetch (Q5).

### Pinning (P5)

A tile's type set is a mask over the cell's types. It reads its own types' words first and the rest only after K empty rounds, with K tuned. Pinning a type such as kvg's fine to the tiles of cell 1 keeps that type's code in those tiles' I-caches, where today any tile may run any stage and a full refill of the 4 KB I-cache costs about 4,400 cycles (bringup.md, phase 3's I-cache notes).

## 5. Measurements

- Cycles, scan against masks, one cell and two: switch, g1_koibl (stream, bulk), yield w1, prefix-sum, hostq_bench, kvg D2 F2 and D4 F2, kvg2.
- Per step: atomics and DRAM round trips (take, fetch, set again), from the tile trace or counters.
- DMEM: data and bss end, and the free bytes, from koiblcc's stack report.
- After P4: kvg D4 F4 across cells, against B40's best 8-tile runs.
- Masks become the default (P4) if no program in the board set is more than 3% slower than the scan, outside what the I-cache placement checks explain. Otherwise P3 finds the cost first, and the plan is revised.

## 6. Open questions

- **Q1. Contention.** Every tile's atomics hit one mask line in one vcache bank. At 4 tiles per cell this should be fine. P3 measures it, and larger cells may need a line per tile group.
- **Q2. Batches.** Today's scan has two passes: full batches first, then any work. With masks, a bit is set when `ready` reaches the batch, so a partial batch needs a second rule: set the bit when no other bit is set in the cell, or when the input closes.
- **Q3. `koibl_yield_on`.** The watched word is written by user code, which doesn't know whose bit to set. The options are a per-cell "polled" mask whose stages are re-tested on every empty round, as the scan does today, or a `koibl_notify(word)` the writer calls.
- **Q4. The host's queues.** Can the ARM's or BlackParrot's writes to a host queue set a bit with an atomic? If not, the host's recv stages stay polled, like Q3.
- **Q5. Fetch cost.** One round trip per step against a switch of 425–600 cycles. Keeping the last stage's descriptor resident when it runs again may save most of it.
- **Q6. Sleep.** Idle tiles spin on the mask line at first. `lr.w.aq` works on a tile's own DMEM, so sleeping would need the setter to also store a wake word into an idle tile's DMEM.
