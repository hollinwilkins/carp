# Milestone 16: koibl on hardware contexts

Status: **in progress** (2026-12-31). Step 1 (stages in contexts, queues on lanes, one cell) is done and passes on the KV260. Everything below is *from Claude* unless marked otherwise.

## 1. What this is

*From user*: "I want two versions of koibl.h - 1 that works with vanilla hammerblade, 1 that works with our version of it with the scheduler and queue work", "Put everything behind koibl.h, the new version under a macro guard", and "I want to use your design as the basis for development going forward".

`-DKOIBL_HWCTX` selects the version for our tiles (design D: [R19](../research/r19-one-cycle-scheduling.md), `rtl/koibl_ctx`). Programs don't change. Without the macro, the tile code is byte for byte what it was before (checked on 8 programs). `scripts/hb-arm.sh` loads `manycore2ctx` for such a program and refuses any other firmware. Nothing from M15's unit is used (*from user*: "If you don't need anything from that design, don't incorporate it").

## 2. Design

| Part | Vanilla | `-DKOIBL_HWCTX` |
|---|---|---|
| A stage | any tile may run its next step | lives in one context (1–7) of one tile for the whole run |
| A wait | save registers, back to the worker, find a stage, restore | one instruction; 2 cycles if another stage is ready |
| Is a stage ready? | load counts from DRAM, then test | the lanes' levels, tested by the hardware every cycle |
| A queue's counts | atomics on DRAM words | a lane at each end |
| A queue's items | slots in DRAM | a ring per producer in the consumer's tile memory, or in the queue's DRAM slots if it doesn't fit |

- **Homes.** Tile 0's setup gives each blocking stage the allowed tile (its tile rectangle) with the fewest contexts, downstream first, while contexts and tile memory (about 1 KB) last.
- **Lanes.** A queue with one consumer instance runs on lanes when all its ends are in contexts and the consumer has enough lanes (7, one per producer). The consumer changes producer only between commits, so a `koibl_emit_n` record stays whole.
- **Capacity.** The rings of one queue hold its capacity between them. So one producer alone can't fill all of a queue it shares with others.
- **Other queues** (several consumers, or too many producers) stay in DRAM. Whoever changes one rings a bell (lane 7) of the stages that may go on, with M14's wake-up thresholds.
- **What stays on the vanilla worker,** in context 0: queues between cells, host queues, step functions, bulk runs, and stages that found no context.
- **One output buffer a tile.** Contexts only switch at waits, and a wait commits first, so all contexts share the worker's 128-word buffer. No buffer was added.

## 3. Measurements

KV260, `manycore2ctx` for both versions, cycles relative to vanilla (below 1 is faster). One run each. Logs: `logs/hwctx-vanilla.txt`, `logs/hwctx-v2.txt` (board set), `logs/hb-arm-*` (the rest). All 15 programs of the board set pass.

| Program | Cycles ÷ vanilla |
|---|---|
| switch | 0.12 (703 → 87 cycles a yield) |
| handles | 0.46 |
| yield, w=1–4 | 0.52, 0.79, 0.80, 0.71 |
| backends (hb runs) | 0.81–0.83 |
| g1 stream, w=1–4 | 1.06, 0.72, 0.77, 0.95 |
| kvg, one cell, stream | 0.99–1.02 |
| kvg2, one cell, stream | 0.96–0.98 |
| kvg2 ordered, one cell, stream | 0.93–0.99, and **1.43** for G=1 F=3 |
| prefix-sum | 1.09 |
| Across cells: hostq, kvg, kvg2, kvg2 ordered | 0.91–1.02 |
| Across cells: g1, handles | 1.16, 1.20 |
| ctxmix (more stages than contexts), w=1–4 | 1.20, 1.27, 1.29, 1.26 |

`tests/ctxmix` is new: 57 stages that wait in every way koibl has, so contexts and the worker meet in the same queues. It passes on the CPU backend, on vanilla and with `-DKOIBL_HWCTX` (also with `-DKOIBL_DEBUG_HANDLES`).

**A first version was slower than vanilla** (yield 1.5–1.6, backends 1.9). Many-to-one queues still went through DRAM, the runtime's functions saved 13 registers to a DRAM stack on every pop, and pop shared I-cache lines with the stage's code. Rings per producer, small leaf functions and a fixed code order (contexts' code, then the stages, then the worker) fixed that.

## 4. What is still slower, and why

1. **Fixed homes can't balance load.** kvg2 ordered with G=1 F=3 has 5 stages on 4 tiles. Setup doesn't know which are heavy, puts two heavy ones together, and other tiles go idle (inferred from the placement rule, not traced).
2. **Queues between cells** still use the worker's bridges, whose code now sits in a colder place.
3. **Queues with several consumers** (g1's first queue, prefix-sum) still use DRAM atomics.
4. **More stages than contexts:** the worker polls DRAM in context 0 and takes turns with the contexts.

## 5. Next

1. **Placement on the host,** which knows every cell. Then lanes can cross cells (a lane is a word at a global address), with a ready flag between cells before the first add.
2. **Several consumers on lanes:** a ring per producer and consumer, each frame going to the consumer with the most room. Open: a consumer that returns before its input closes would strand what is in its rings.
3. **Work stealing for koibl's stages.** The hardware lends a step only if everything it changes is in memory. A blocking stage waits in the middle of its code, with live registers. So it must save them to its (DRAM) stack before a lendable wait, and the thief needs its `koibl_io` too.
4. **DMEM stacks** for shallow stages, if tile memory allows.

Not tested: 4×2 cells.
