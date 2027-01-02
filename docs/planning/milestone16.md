# Milestone 16: koibl on hardware contexts

Status: **steps 1–6 done** (2027-01-01), all passing on the KV260: stages in contexts and queues on lanes, placement on the host with lanes across cells, work stealing for koibl's stages, turns in a full DRAM queue (section 4), outputs without a bound (4.5), and bridges without fixed sizes (4.8). Large shared queues got faster in both versions after that (4.10). Everything below is *from Claude* unless marked otherwise.

## 1. What this is

*From user*: "I want two versions of koibl.h - 1 that works with vanilla hammerblade, 1 that works with our version of it with the scheduler and queue work", "Put everything behind koibl.h, the new version under a macro guard", and "I want to use your design as the basis for development going forward".

`-DKOIBL_HWCTX` selects the version for our tiles (design D: [R19](../research/r19-one-cycle-scheduling.md), RTL in our bsg_manycore fork, built with `KOIBL_HWCTX=1`). Programs don't change. Without the macro, the tile code is byte for byte what it was before (checked on 8 programs), except for one bug fix that both versions needed (section 4.4). Step 5 then changed both versions on purpose: `koibl_produce` has no bound any more (4.5). So did the bridges (4.8) and vanilla's room for emits (4.9). `scripts/hb-arm.sh` loads `manycore2ctx` for such a program and refuses any other firmware. Nothing from M15's unit is used (*from user*: "If you don't need anything from that design, don't incorporate it").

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
| A producer goes on while its queue is full, and its turn takes everything it has waiting | "Yes, we should definitely do that. Why do producers sleep when they haven't filled their buffer?" |
| How much may wait is a setting | "Make it configurable how large those buffers are, that seems like a good thing to tune" |
| `koibl_produce` takes no bound | "Get rid of the bound parameter." |
| Nothing is done about turns that are small | "If a queue takes a small turn, that means the producer can't keep up with the consumer, so extra cycles between producer turns won't matter really." |

The version these replace woke all producers once a queue was half empty (*from user*: "I am not a fan of the half-full stragegy").

### 4.2 How it works

- **An emit needs no room in the queue.** It goes to the stage's part of the tile's 128-word output buffer, which its outputs share evenly. `koibl_emit` is a group of one item, `koibl_emit_n` a group of n. A group stays together.
- **A commit** moves the buffer's items to the queue: when the part is full, when the stage waits, and at its end. It takes slots for as many whole groups as fit.
- **No room:** the other groups go to the producer's own area beside the queue (in DRAM), and the producer joins the round. Its stage goes on, and what it emits next goes there too. It sleeps only when the area can't take another buffer-full (section 4.5).
- **Room comes back:** as many whole groups of the next producer as fit are moved into the queue, then that producer is woken if it waits. If not even its first group fits, all wait for that one.
- **Who moves them:** a consumer that is busy popping writes the queue's address into another tile's memory and goes on. That tile's worker does it between two steps. The consumer does it itself when the queue is three quarters empty and no help came, and always when it stops popping. So no turn depends on the helper.
- **One exception to the order:** while no consumer is popping, whoever has a first group that fits goes. A consumer may be waiting elsewhere for a producer that is stalled here behind a larger one. `tests/ctxturns` hangs without the exception (`-DKOIBL__TEST_STRICT`).
- **A visible difference:** the items a stage emits to two queues between two waits no longer appear at the same moment.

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

These are from before section 4.5, when a producer had a bound and room for one step beside the queue.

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

### 4.5 No bound, and how much may wait

*From user*: "Ok, I like your design plan for producers/consumers/queues." and "Get rid of the bound parameter."

`koibl_produce(s, q)` was `koibl_produce(s, q, bound)`. The bound did three jobs: how much a step reserves, how much one commit holds, and how large a record may be. Now each has its own answer.

| | `-DKOIBL_HWCTX` | Vanilla tiles, CPU backend |
|---|---|---|
| Room before a step | none | none either, since the change in section 4.9 |
| The most one commit holds | the output's part of the buffer (128 words ÷ outputs), or the capacity if that is less | the same, but at most a quarter of the capacity |
| The largest `koibl_emit_n` | the output's part of the buffer, and the capacity | the same |

- **On a lane** the producer writes straight into its ring in the consumer's tile, as far as there is room, and sleeps when the next group doesn't fit. Each producer's ring has 16 items at least, or the queue's capacity if that is less. That is the limit for a group there.
- **To the host** a group has 64 items at most. To another cell: section 4.8.

**How much may wait beside a full queue** is a number of items, at most 511 a producer:

| Where | How |
|---|---|
| one queue | `koibl_queue_wait_items(q, n)` |
| a run | `koibl_run_opts.wait_items` |
| without rebuilding | `KOIBL_WAIT_ITEMS=n` in the program's environment |
| the default | one buffer-full, which is also the least |

The first one that is set counts. This replaces the number of steps (`koibl_queue_wait_steps`), which depended on the bound. It does nothing on vanilla tiles and on the CPU backend.

**Why one buffer-full:** the version with steps was slower with every step added, since a full queue means that the consumer is the limit. Over ctxmix (6 layouts, w=1–4, 3 runs each) 1 step cost 3%, 2–4 steps 6% and 6–8 steps 8%. g1's stream lost 3–11% with 1 step and 8–35% with 4.

**Results,** KV260, cycles of this version ÷ the one before (1a23aa1), below 1 is faster:

| Program | w=1 | w=2 | w=3 | w=4 |
|---|---|---|---|---|
| g1 stream | 0.94 | 1.01 | 1.00 | 0.98 |
| kvg2, ordered | 1.00 | 0.99 | 0.99 | 0.99 |
| kvg2, unordered | 1.00 | 0.99 | 1.01 | 0.99 |

- **`tests/sharedq`** is new: four producers and two consumers on one 64-item DRAM queue. Over its 16 results the mean is 1.00, but they differ: it is faster with 1–2 workers (up to 0.79×) and slower with 3–4 when the queue is *not* full.

  | w=4, cycles an item | Before | Now |
  |---|---|---|
  | consumers slower (full) | 120 | 124 |
  | even | 46 | 74 |
  | producers slower (empty) | 95 | 112 |
  | groups | 120 | 124 |

  Larger commits mean fewer waits. So the tiles overlap less, and idle ones find less to steal. A program gets the earlier rhythm back with a `koibl_yield` after each small batch.
- **Vanilla:** kvg2 the same, g1 the same or better, sharedq 4% slower. The board set is 0.92× the version before.
- **ctxmix** (57 stages, far more than the tiles have contexts) is 0.92× with contexts. It is a correctness test, not a measure of speed (*from user*: "I'm not sure how useful ctxmix benchmark is if it is 57 stages.").
- **Small turns can cost after all** in one case: with one worker tile, the consumer's own tile hands out the turns, so each one delays the consumer. ctxmix took 29M cycles at w=1 until the consumer left its turns for later, and 22.5M after.
- **Most of the tuning was I-cache placement.** ctxmix at w=4 was 30% slower for a while, which looked like an effect of the design. The contexts' hot code had grown by 1 KB, and a stage of the test then shared its cache sets with the pop. Making the hot code smaller again fixed it.

**It acts like a larger capacity,** and that can stop a graph which runs only because a record does *not* fit yet. In `ctxturns`' `join`, two large records share a 16-slot queue with a small producer. If both records fill the queue and the waiting room exactly, nobody can go on. Vanilla's rules have such a size too. So a program near that edge can run on one setting and stop on another, as it would with another capacity. Its queue should be larger.

### 4.6 A producer that closes a full queue and goes on

A stage whose items still waited beside a full queue could close that output, go on with another one, and never wake (bringup.md B50). Found with the new graph `shut` in `tests/ctxturns`, fixed in this version.

### 4.7 Checks

- **Board sets** (`logs/vanilla-v14.txt`, `logs/hwctx-v14.txt`): all pass. The contexts are 0.84× vanilla over 31 results. Vanilla itself got faster in this step, by 0.92×.
- **ctxturns** has a new graph, `group`: groups of 2–16 items mixed with single ones, on DRAM queues and lanes. It passes with the default, 1, 130, 260, 400 and 511 waiting items, with groups of 1, 2 and 6, and without stealing or contexts. `-DKOIBL__TEST_STRICT` hangs it, as it must.
- **ctxmix, ctxsteal, wordwait, order, hostq, hostq_idle, pcat, pscan, spmc** pass, ctxmix (`SPREAD=2`) with 13 runs in a row, and the CPU backend's whole test set passes.
- **A bug found on the way:** `koibl_yield_on` could spin for good in a context (bringup.md B51).

### 4.8 Bridges between cells

*From user* (relayed from a side thread): "I think these should work similarly to the other queues. Write as much as is possible at once, don't make the sizes fixed."

With `-DKOIBL_HWCTX` most queues between cells run on lanes. A bridge (`q_p`, send, a ring, recv) is left for those with several consumers, too many producers, or a stage on the vanilla worker.

| | Before | `-DKOIBL_HWCTX` | Vanilla |
|---|---|---|---|
| What send writes at once | up to 64 items, once the ring has room for all 64 | what is there and fits in the ring | all that is there, once the ring has room for it |
| The largest frame | 64 items, fewer if the rings are small | the ring, and the 128-word buffer | the same, rounded down to a power of two |
| What stays together across the ring | a whole frame | each `koibl_emit_n` group | a whole frame |
| `q_p`'s capacity | the frame's | the queue's own | the frame's |
| Least capacity of a queue between cells | 64 | none | none |
| The largest group | 64 | the ring: 115 items with two rings in a tile, 67 with three | 64 with two or three rings |

- **How the groups' marks travel:** an item that belongs with the one before it has another sequence number in its `q_p` slot (ticket + 2 instead of + 1). In the ring, a frame has one bit an item behind its items. Nothing is marked when the ring alone feeds the queue, since nobody can come between.
- **recv** leaves what doesn't fit on the ring if it is the queue's only producer. If others share the queue, its items wait beside it for their turn, as any producer's do. Leaving them on the ring there too was 1% slower.
- **Vanilla's tiles don't know the groups,** only commits, and finding the end of a commit would have cost every commit of every program something. So vanilla waits for room for all of them.
- **A group larger than the ring** stops the run (`bsg_fail` in send) instead of hanging.

**Results,** cycles ÷ the version before (373748c). `tests/bridge` is new: 9 producers, 3 queues, groups of 1 to `most` items, with 1, 5 or all 9 producers in the other cell.

| `tests/bridge` | `-DKOIBL_HWCTX` | Vanilla |
|---|---|---|
| capacity 256, groups up to 40, all producers across | 0.65–0.68 | 0.60–0.68 |
| the same, 5 of 9 across | 0.77–0.86 | 0.70–0.81 |
| capacity 64, groups up to 16 | 0.99–1.11 | 0.94–1.04 |
| one producer across | 0.98–1.08 | 0.94–1.00 |

- **Small queues pay for the marks:** with a capacity of 64, contexts are about 5% slower on average.
- **A bug found on the way:** a stage's stack could overflow (bringup.md B53), in the version before too.
- **g1 across cells** is the same: 91 cycles an item with contexts, 122 vanilla.
- **Against vanilla, this test is 9% slower with contexts on average,** from 0.73× to 1.50× (`logs/vanilla-v16.txt`, `logs/hwctx-v16.txt`). With a capacity of 4 or 32 it is mostly faster, with 256 always slower: 1.26–1.50×. It has 12 stages that emit groups all the time and wait little, so the contexts bring nothing, and noting every group costs something.

### 4.9 Vanilla reserves nothing before a step either

*From user* (relayed from a side thread): "get it to just get rid of the automatic allocation."

**The problem:** before each step a vanilla worker reserved room on *every* output of the stage, at least one slot each. Three producers with groups of 3 and queues of 4 items could then stop for good: each held one slot in every queue, and nobody ever found 3 free in one. `tests/bridge` hit it about once in 30–150 runs (bringup.md B54). The bug is older than this milestone.

**The rule now,** on vanilla tiles, the CPU backend and `koibl_run_host`:

- A step starts with no room. The first `koibl_emit` on an output takes some, on that output only.
- If a group doesn't fit, the stage commits what it has, gives back the rest, and waits with nothing held.
- It runs again when its whole group fits on that output. A full queue that it isn't emitting to doesn't hold it up any more.
- Each queue remembers the sizes of the groups that had to wait, so whoever makes room knows when to wake a producer.
- Step functions (the bridges, host queues) can't wait half way, so they still get their room first.

What vanilla doesn't have is turns: who finds room first gets it.

**Cost,** cycles ÷ the same version with the reservation, KV260:

| Program | Ratio |
|---|---|
| kvg2 (7 configurations, one cell and two) | 0.99–1.02 |
| g1 | 0.99 |
| sharedq | 0.98 |
| bridge (48 cases) | 0.98 |
| yield (only waits, no queue) | 1.09 |
| switch (only `koibl_yield`) | 1.23 |

- **The first version was 3–5% slower** on g1 and sharedq. Every step now goes through `koibl__emit_wait`, which shared I-cache lines with the coroutine switch. It is smaller now and sits on lines that nothing else hot uses, and the worker lost 440 bytes, since step functions get their room out of line.
- **switch and yield** are slower because of where the test's own stage lands in the I-cache. Moving code by 64–256 bytes moved `switch` between 1.07 and 1.55.

**Checks:** the cases that hung ran about 2,000 times without a hang. Board sets: `logs/vanilla-v16.txt`, `logs/hwctx-v16.txt`. The contexts' tile code is the same but for one instruction and a part of setup.

### 4.10 Large shared queues: work per item

*From user*: "Yes", to speeding up large shared queues with contexts, where `tests/bridge` with 256-item queues took 1.26–1.50× vanilla's time.

Cycle counters around each part of the queues' code showed that neither the turn rules nor the contexts were the largest part. Most of it was code that waited for DRAM once per item. Two of the causes were in vanilla too.

| What was slow | Cost | Now | Where |
|---|---|---|---|
| The pop's copy loop ran out of registers and kept values on the stage's stack, which is in DRAM | about 60 cycles per four items | walks the slots in runs with one pointer (`koibl_mpmc_get`, `_put`, `_mark`) | both |
| `koibl_emit_n` copied one item at a time from the stage's stack | a round trip an item | four loads in flight | both |
| Looking for a waiting producer whose first group fits read its marks a bit at a time, a load each, for every producer | about 2,900 cycles a hand-out | each producer's first group size is in a word of its own (`round_first`) | contexts |
| Almost every producer that parked started a round | a hand-out per parked commit | only if it can change something: its group fits, or is smaller than what is waited for | contexts |
| `koibl__group` was a call, with a division, and made the stage save registers | about 200 cycles a group | in place, about 35 | contexts |
| Clearing and copying marks went item by item | a few cycles an item | word by word | contexts |

**Results,** `tests/bridge`, geometric means over 12 cases each (`logs/vanilla-v16.txt`, `hwctx-v16.txt` before, `-v17.txt` now):

| Capacity | Vanilla, now ÷ before | Contexts, now ÷ before | Contexts ÷ vanilla, before | Contexts ÷ vanilla, now |
|---|---|---|---|---|
| 4 | 1.01 | 0.99 | 0.92 | 0.90 |
| 32 | 0.99 | 0.91 | 0.96 | 0.88 |
| 64 | 0.94 | 0.87 | 1.15 | 1.07 |
| 256 | 0.84 | 0.79 | 1.37 | 1.28 |

| Other programs, now ÷ before | Vanilla | Contexts |
|---|---|---|
| g1, one cell | 0.92 | 0.95 |
| g1 stream across cells | 0.95 | 0.89 |
| sharedq | 0.96 | 0.93 |
| kvg2, kvg2 ordered, across cells | 1.02, 1.00 | 1.00, 1.01 |

- **256-item queues are still slower with contexts,** 1.18–1.39×, since vanilla got faster too. At w=1 with one producer across they are 20% slower, and that is hardly the contexts: without any (`KOIBL_HWCTX_NONE=1`) it was about the same. What is left is the turns (items that wait beside the queue are copied twice), the marks, and code that shares I-cache sets.
- **Who hands out the turns** was measured again: `KOIBL__HELP=1` stays the best over sharedq and bridge.
- **Moving `mq_fill`** off the pop's I-cache sets was tried twice and dropped. It helped some cases and made others up to 12% slower.
- **Slower:** vanilla's sharedq `even` at w=4 (1.12×) and `handles` across cells (1.07×). Neither was looked into; the other sizes of both tests are the same or faster, so placement is likely.

**Checks:** over 4,000 runs of the cases that hung before and of full queues with contexts, with 1–511 waiting items and without contexts or stealing. `ctxturns` with `-DKOIBL__TEST_STRICT` still hangs, as it must. Both board sets (18 of 18 each), the soak and the CPU tests pass.

## 5. Measurements

These are from before section 4.5.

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

**Tests:** `tests/ctxmix` has 57 stages that wait in every way koibl has. `SPREAD=seed` spreads them over the cells. `tests/ctxsteal` has six stages with uneven steps on four tiles, and fails if a stage ever runs outside its tile rectangle. `tests/ctxturns` has two graphs in which a stalled round could stop everything, and one whose producers close a full queue and go on. All pass on the CPU backend, on vanilla and with `-DKOIBL_HWCTX`, also with `-DKOIBL_DEBUG_HANDLES`.

## 6. What is still slower, and why

1. **ctxmix with one worker a cell, 1.03–1.21×.** It is the price of the turns (section 4), with no second worker to absorb it.
   - **Small commits:** an item costs more when few of them go at once, and a commit was at most the producer's bound (7–9 here). Section 4.5 removed the bound. Before, with bounds of 28 (`-DBOUND=28`, gone now), the loss in the worst layout (`SPREAD=4`) falls from 1.22× to 1.07×, and vanilla hardly changes. This section first said that the number of turns was the reason. It isn't: with more steps a turn (section 4.5) ctxmix doesn't get faster, and in one cell the larger bounds save 30% of the producers' time over the same 835 runs.
   - **Hand-outs:** about 1–2k cycles a turn, 0.4–1.7M cycles a run in a cell, because the items are written twice and every turn has its own round trips to DRAM. That is most of the 1.03–1.07× left. Handing out several producers' turns with one set of atomics would make it cheaper. Not built.
   - **Not the cause:** stealing (off: the same) and the contexts (without them it is slower still).
2. **A queue whose producers are all behind one bridge** (`SPREAD=5`, w=3: 1.12×): section 4.3.
3. **ctxsteal with very long steps** (`SPIN=4000`): 2.67M cycles against vanilla's 2.53M. All tiles are nearly full there, and each steal costs some 600 cycles.
4. **A plain wait of a stage that may be lent** costs about 40 cycles more than one that can't (switch).
5. **Queues with several consumers** (prefix-sum, g1's first queue) still use DRAM atomics.

## 7. Next

1. **Let tiles with worker stages steal too.**
2. **DMEM stacks** for shallow stages, if tile memory allows. They would make lending cheaper.

Not tested: 4×2 cells.
