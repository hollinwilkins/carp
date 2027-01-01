# Milestone 16: koibl on hardware contexts

Status: **steps 1–4 done** (2026-12-31), all passing on the KV260: stages in contexts and queues on lanes, placement on the host with lanes across cells, work stealing for koibl's stages, and turns in a full DRAM queue (section 4). Everything below is *from Claude* unless marked otherwise.

## 1. What this is

*From user*: "I want two versions of koibl.h - 1 that works with vanilla hammerblade, 1 that works with our version of it with the scheduler and queue work", "Put everything behind koibl.h, the new version under a macro guard", and "I want to use your design as the basis for development going forward".

`-DKOIBL_HWCTX` selects the version for our tiles (design D: [R19](../research/r19-one-cycle-scheduling.md), `rtl/koibl_ctx`). Programs don't change. Without the macro, the tile code is byte for byte what it was before (checked on 8 programs), except for one bug fix that both versions needed (section 4.4). `scripts/hb-arm.sh` loads `manycore2ctx` for such a program and refuses any other firmware. Nothing from M15's unit is used (*from user*: "If you don't need anything from that design, don't incorporate it").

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

## 4. A full DRAM queue: producers take turns

A queue with more producers than its consumer has lanes, or with several consumers, stays a `koibl_mpmc`. When it was full, every waiting producer was woken, and most found no room.

### 4.1 The rules

| Rule | *From user* |
|---|---|
| Producers of a full queue go in order, round robin | "I think queues should take producer output in order and stall until there is enough room in the queue for the next producer" |
| A producer asks for exactly what it has | "I think producers, instead of over reserving room, should write their data into a buffer, then request an exact amount in the queue." |
| Items that wait don't count in the capacity | "no, don't count it towards capacity. The user can if they want to." |
| Another tile hands out the turns when it can | agreed in a side thread, software first, no RTL for now |

The version these replace woke all producers once a queue was half empty (*from user*: "I am not a fan of the half-full stragegy").

### 4.2 How it works

- **A step runs without room.** Its items are in the tile's output buffer. The commit takes exactly their number of slots.
- **No room:** the items go to the producer's own area beside the queue, and the producer joins the round. Its stage doesn't take its next step until they are in the queue. So each producer can have up to one step's items, at most its bound, on top of a full queue.
- **Room comes back:** the next producer's items are moved into the queue, then that producer is woken. If they don't fit, all wait for that one.
- **Who moves them:** a consumer that is busy popping writes the queue's address into another tile's memory and goes on. That tile's worker does it between two steps. The consumer does it itself when the queue is three quarters empty and no help came, and always when it stops popping. So no turn depends on the helper.
- **One exception to the order:** while no consumer is popping, whoever fits goes. A consumer may be waiting elsewhere for a producer that is stalled here behind a larger one. `tests/ctxturns` hangs without the exception (`-DKOIBL__TEST_STRICT`).
- **A visible difference:** the items one step emits to two queues no longer appear at the same moment.

### 4.3 Results

ctxmix, w=4, M cycles, average of 3 runs. Logs: `logs/rr-base-vanilla.txt`, `rr-base-half2.txt`, `rr-exact.txt`, `rr-help3.txt`.

| Layout | Vanilla | Half empty (rejected) | Turns, consumer hands out | Turns, with help |
|---|---|---|---|---|
| one cell | 7.58 | 7.48 | 9.29 | 7.56 |
| `SPREAD=1` | 8.24 | 8.52 | 7.34 | 7.23 |
| `SPREAD=2` | 8.49 | 8.46 | 8.02 | 7.17 |
| `SPREAD=3` | 8.59 | 8.14 | 6.88 | 7.16 |
| `SPREAD=4` | 6.96 | 7.20 | 8.89 | 6.83 |
| `SPREAD=5` | 8.05 | 8.13 | 6.74 | 7.12 |

Geometric mean against vanilla: 0.90 at w=4, 0.94 at w=3, 0.94 at w=2, 1.07 at w=1.

- **The gain comes from the consumer not doing it at once,** not from the helper. `-DKOIBL__HELP=2` (the consumer leaves the turns, nobody is asked) is as fast: 7.51 against 7.61 in one cell, within 4% in the others. Most of the turns then go to producers that park (79% in one cell), and the helper takes 10–37%. `HELP=1` stays the default (*from user*), because 2 behaves like the half-empty rule.
- **How much waits beside the queues:** at w=4 in one cell 3,161 commits, 19.9k items, of the 45.6k that go through queues with several producers.
- **When every tile is busy** the consumer still hands out itself: 58% of the turns at w=2 in one cell, 5% at w=4. At about 600 cycles each, that is some 2% of the run at w=2 and 1% at w=4. A hardware engine for it would gain little here.
- **The fallback for late help** fires 60–250 times a run. About half of those in one cell find the helper already at work.
- **Cost for a queue that is rarely full:** none on average over the board set (1.00× the version before, 0.77× vanilla, both without the two results of the CPU backend; `logs/hwctx-v11.txt`). g1's stream in one cell is 1–6% slower. Part of that is I-cache placement: moving the asking code away from the pop took it from 9% to 5% at w=1.

`SPREAD=5` at w=3 stays 1.12× vanilla (14.2M against 12.6M). All 12 producers of one queue are in the other cell there, behind one bridge whose ring holds one frame. So the send and the consumer take turns, and whatever send does between two frames counts in full. It was 16.0M while send handed out turns before it published its frame. Now it publishes first.

### 4.4 A bug in the bridge, in vanilla too

A record from `koibl_emit_n` could be split between cells. ctxmix `SPREAD=2` at w=4 failed once in 2 to 36 runs with the new version.

- **Cause:** the bridge's send took all items that `ready` counted, and milestone 4 assumed that this ends at a commit. When two producers commit at the same time, the later one can finish first. `ready` then ends inside the other's commit, and another producer of the consumer's queue can get between the two frames.
- **Vanilla has it since milestone 4.** It was never seen failing there. With an artificial delay in the commit and a check in send, vanilla splits frames on the board (`SPREAD=2` and `5`, w=2).
- **Fix (`koibl__copy`):** send takes everything up to the queue's tail as it is when it starts, which is always the end of a commit. The same test then passes. No cost was measurable on vanilla's board set (1.00×).

## 5. Measurements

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
| ctxmix (more stages than contexts), w=1–4 | 1.03, 1.02, 0.98, 1.00 (section 4) |
| ctxmix across cells, five layouts, w=1–4 (mean) | 1.08, 0.93, 0.93, 0.88 |

What stealing changes, same bitstream, off → on (`KOIBL_HWCTX_NOSTEAL=1`):

| Program | Off | On | Vanilla |
|---|---|---|---|
| kvg2 ordered, one cell, G=1 F=3 | 25.0M | 17.6M | 17.7M |
| ctxsteal, any tile | 927k | 784k | 929k |
| g1 stream across cells, cycles an item | 82.1 | 76.5–80.4 (24 runs) | 122.5–128.6 (7 runs) |
| switch, cycles a yield | 86 (before stealing existed) | 128 | 703 |

**Tests:** `tests/ctxmix` has 57 stages that wait in every way koibl has. `SPREAD=seed` spreads them over the cells. `tests/ctxsteal` has six stages with uneven steps on four tiles, and fails if a stage ever runs outside its tile rectangle. `tests/ctxturns` has two graphs in which a stalled round could stop everything. All pass on the CPU backend, on vanilla and with `-DKOIBL_HWCTX`, also with `-DKOIBL_DEBUG_HANDLES`.

## 6. What is still slower, and why

1. **ctxmix with one worker a cell, 1.03–1.21×.** It is the price of the turns (section 4), with no second worker to absorb it.
   - **Short turns:** a turn is one step's items, at most the producer's bound (7–9 here). Vanilla lets one producer fill the queue in a step. In the worst layout (`SPREAD=4`) the producers of the busiest cell take 1,796 steps instead of 727. With bounds of 28 (`-DBOUND=28`), the loss there falls from 1.22× to 1.07×, and vanilla hardly changes.
   - **Hand-outs:** about 1–2k cycles a turn, 0.4–1.7M cycles a run in a cell, because the items are written twice and every turn has its own round trips to DRAM. That is most of the 1.03–1.07× left. Handing out several turns with one set of atomics would make it cheaper. Not built.
   - **Not the cause:** stealing (off: the same) and the contexts (without them it is slower still).
   - **For a program:** give the producers of a busy shared queue larger bounds.
2. **A queue whose producers are all behind one bridge** (`SPREAD=5`, w=3: 1.12×): section 4.3.
3. **ctxsteal with very long steps** (`SPIN=4000`): 2.67M cycles against vanilla's 2.53M. All tiles are nearly full there, and each steal costs some 600 cycles.
4. **A plain wait of a stage that may be lent** costs about 40 cycles more than one that can't (switch).
5. **Queues with several consumers** (prefix-sum, g1's first queue) still use DRAM atomics.

## 7. Next

1. **Let tiles with worker stages steal too.**
2. **DMEM stacks** for shallow stages, if tile memory allows. They would make lending cheaper.

Not tested: 4×2 cells.
