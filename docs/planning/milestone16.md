# Milestone 16: koibl on hardware contexts

Status: **steps 1–3 done** (2026-12-31), all passing on the KV260: stages in contexts and queues on lanes, placement on the host with lanes across cells, and work stealing for koibl's stages. Everything below is *from Claude* unless marked otherwise.

## 1. What this is

*From user*: "I want two versions of koibl.h - 1 that works with vanilla hammerblade, 1 that works with our version of it with the scheduler and queue work", "Put everything behind koibl.h, the new version under a macro guard", and "I want to use your design as the basis for development going forward".

`-DKOIBL_HWCTX` selects the version for our tiles (design D: [R19](../research/r19-one-cycle-scheduling.md), `rtl/koibl_ctx`). Programs don't change. Without the macro, the tile code is byte for byte what it was before (checked on 8 programs). `scripts/hb-arm.sh` loads `manycore2ctx` for such a program and refuses any other firmware. Nothing from M15's unit is used (*from user*: "If you don't need anything from that design, don't incorporate it").

## 2. Design

| Part | Vanilla | `-DKOIBL_HWCTX` |
|---|---|---|
| A stage | any tile may run its next step | has a home, one context (1–7) of one tile; an idle tile may run its steps (section 3) |
| A wait | save registers, back to the worker, find a stage, restore | one instruction; 2 cycles if another stage is ready |
| Is a stage ready? | load counts from DRAM, then test | the lanes' levels, tested by the hardware every cycle |
| A queue's counts | atomics on DRAM words | a lane at each end |
| A queue's items | slots in DRAM | a ring per producer in the consumer's tile memory, or in the queue's DRAM slots if it doesn't fit |

- **Homes.** The host (`hctx_plan`) places every cell's stages at once: each blocking stage gets the allowed tile (its tile rectangle) with the fewest contexts, downstream first, while contexts and tile memory (about 1 KB) last. The tiles only copy tables. `KOIBL_HWCTX_MAP=1` prints the result.
- **Queues between cells** run on lanes too, with no bridge: a lane is a word at a global address. The cells wait for each other once, before the first stage starts, so no count is added to a lane that isn't set up yet.
- **Lanes.** A queue with one consumer instance runs on lanes when all its ends are in contexts and the consumer has enough lanes (7, one per producer). The consumer changes producer only between commits, so a `koibl_emit_n` record stays whole.
- **Capacity.** The rings of one queue hold its capacity between them. So one producer alone can't fill all of a queue it shares with others.
- **Queues with several consumers stay in DRAM,** and so do those with too many producers. Rings per consumer would fix which consumer gets an item before anyone asks for it. A legal program can deadlock on that, and items are stranded when a consumer returns early. Whoever changes a DRAM queue rings a bell (lane 7) of the stages that may go on, with M14's wake-up thresholds.
- **What stays on the vanilla worker,** in context 0: host queues, step functions, bulk runs, and stages that found no context.
- **One output buffer a tile.** Contexts only switch at waits, and a wait commits first, so all contexts share the worker's 128-word buffer. No buffer was added.
- **Context 0's stack** ends where the contexts' memory starts, 576 bytes down. A guard word there turns an overflow into `KOIBL_ERR_CTX_STACK`.
- **I-cache placement.** The linker script puts the contexts' code, their DRAM-queue code and the worker's at fixed sets of the 4 KB I-cache, so the parts that run together don't evict each other. `--gc-sections` drops the stage calls a program doesn't use. Before that, the worker ran 1.3–1.7× slower in this build.

## 3. Work stealing

*From user*: "The one feature I think it is missing is work stealing" and "Work stealing needs to respect stage masks".

- **When it is on:** in a cell with more blocking stages than tiles, if every context's memory fits at an address of its own in the cell. The second condition is there because a stolen stage's frames hold pointers to its `koibl_io`, so the thief must put its copy at the same address. `KOIBL_HWCTX_NOSTEAL=1` turns it off.
- **Which tiles steal:** those with no stage for the vanilla worker. The hardware checks the stage's tile rectangle.
- **A lendable wait** saves the registers to the stage's DRAM stack first, about 120 cycles against 2–15 for a plain one. A tile earns one with every 2,048 cycles its stages run, so short steps mostly wait the cheap way.
- **A steal:** the thief's context 0 takes the context, copies the `koibl_io`, runs the stage until it waits for something that isn't there, writes the `koibl_io` back, and gives the context back with that wait. The last part needed new hardware: a give-back that carries a new wait (R19).
- **A stage finishes at home:** closing its outputs and counting itself done are never done by a thief.

Four things made it slow at first. Traces of every step found each of them:

| What went wrong | Effect | Fix |
|---|---|---|
| The hardware lends a context only once the tile has no memory request in flight, and a long step streaming stores always has one | heavy stages never lent | a fence before a lendable wait |
| A thief blocked its own stages, which waited in the cheap, unlendable way | kvg2 ordered G=1 F=3: 25M cycles in some runs, 17.5M in others | the thief declines and rings those stages, and they wait again, lendable |
| A stage alone on its tile wasn't shared | the same | every stage of the cell is |
| A stolen stage that could go on yielded to the thief's own stages. One of those never waited, so the stolen one stood still while its home was idle | g1 across cells: 128 cycles an item in some runs, 78 in others | the stage goes home if the thief's own stages have work |

## 4. Measurements

KV260, `manycore2ctx` for both versions, cycles relative to vanilla (below 1 is faster). Logs: `logs/hwctx-vanilla.txt`, `logs/hwctx-v8.txt` (board set, one run each), `logs/hb-arm-*` (the rest). All 15 programs of the board set pass, and the geometric mean over their 31 results is **0.75**.

| Program | Cycles ÷ vanilla |
|---|---|
| switch | 0.18 (703 → 128 cycles a yield) |
| handles, one cell and across cells | 0.46, 0.20 |
| yield, w=1–4 | 0.51, 0.73, 0.71, 0.70 |
| backends (hb runs) | 0.77, 0.91 |
| spill (across cells) | 0.84 |
| g1 stream, w=1–4 | 0.79, 0.70, 0.77, 0.91 |
| g1 bulk, w=1–4 | 1.04 |
| g1 stream across cells | 0.61 |
| prefix-sum | 1.02 |
| hostq across cells | 1.00–1.02 |
| kvg, kvg2, kvg2 ordered, across cells | 1.01, 1.00, 0.88 |
| kvg2 ordered, one cell: G1F1, G2F2, G1F3, G3F1 | 0.97, 0.99, 1.00, 0.94 |
| ctxmix (more stages than contexts), w=1–4 | 1.12, 1.10, 1.05, 1.08 |
| ctxmix across cells, two seeds, w=1–4 | 1.14, 1.41, 1.38, 1.57 and 1.14, 1.11, 1.68, 1.42 |

What stealing changes, same bitstream, off → on (`KOIBL_HWCTX_NOSTEAL=1`):

| Program | Off | On | Vanilla |
|---|---|---|---|
| kvg2 ordered, one cell, G=1 F=3 | 25.0M | 17.6M | 17.7M |
| ctxsteal, any tile | 927k | 784k | 929k |
| g1 stream across cells, cycles an item | 82.1 | 76.5–80.4 (24 runs) | 122.5–128.6 (7 runs) |
| ctxmix across cells | 12.8M | 12.8M | 8.2M |
| switch, cycles a yield | 86 (before stealing existed) | 128 | 703 |

**Tests:** `tests/ctxmix` has 57 stages that wait in every way koibl has. `SPREAD=seed` spreads them over the cells. `tests/ctxsteal` has six stages with uneven steps on four tiles, and fails if a stage ever runs outside its tile rectangle. Both pass on the CPU backend, on vanilla and with `-DKOIBL_HWCTX`, also with `-DKOIBL_DEBUG_HANDLES`.

## 5. What is still slower, and why

1. **ctxmix across cells, 1.1–1.7×.** Stealing doesn't change it. Not traced yet. Many of its stages find no context and share context 0's worker with the contexts, and fixed homes are my first guess.
2. **ctxmix in one cell, 1.05–1.12×:** the worker polls DRAM in context 0 and takes turns with the contexts, and tiles with worker stages don't steal.
3. **ctxsteal with very long steps** (`SPIN=4000`): 2.67M cycles against vanilla's 2.53M. All tiles are nearly full there, and each steal costs some 600 cycles.
4. **A plain wait of a stage that may be lent** costs about 40 cycles more than one that can't (switch).
5. **Queues with several consumers** (prefix-sum, g1's first queue) still use DRAM atomics.

## 6. Next

1. **Find ctxmix's loss across cells,** the largest one left.
2. **Let tiles with worker stages steal too.**
3. **DMEM stacks** for shallow stages, if tile memory allows. They would make lending cheaper.

Not tested: 4×2 cells.
