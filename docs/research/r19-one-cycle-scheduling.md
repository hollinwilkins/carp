# R19: Scheduling a tile's stages in one cycle

**Status:** design D is in RTL and measured (2026-12-31): [rtl/koibl_ctx](../../rtl/koibl_ctx). Its unit passes a model test, its core passes [tests/multicell/ctx](../../tests/multicell/ctx) in cosim, and it runs on the KV260, on all 8 tiles of the two-cell machine. koibl uses it with `-DKOIBL_HWCTX` ([M16](../planning/milestone16.md)), and the RTL is now in our bsg_manycore fork. Everything here is *from Claude* unless marked. Prior art: papers read for this note are marked **[read]**, abstracts, slides or search excerpts **[excerpt]**, and what is from memory **[memory]**, to be checked before it is cited (as in [R7](r7-related-work.md)).
**Question** (*from user*): "Warp scheduling is extremely fast, it schedules warps every cycle. I want you to explore designs where the tiles could be scheduled in 1 cycle based on queue readiness."
**Answer:**
- **Yes, the decision takes one cycle, and the whole switch two.** A GPU can pick a warp every cycle because every warp it picks from is already *resident*: registers, PC and readiness bits sit in the core. koibl's stages aren't. Their state is in DRAM, so a switch today is a search, a claim, a descriptor fetch and a register save, 400 to 4,700 cycles. No faster scheduler fixes that; the stages have to live in the tile.
- **Design D: resident stages.** Each tile gets 8 hardware contexts (a register bank in block RAM, and a PC). A stage instance owns one for the whole run. Each context has 8 *lanes*, hardware counters for its ends of queues: items ready, or slots free. A waiting context names lanes, and is ready while their counts are at their thresholds. A priority encoder picks the next one, combinationally.
- **Queue events come to the tile, instead of the tile going to look.** The producer writes the data, then stores `+n` to a counter in the consumer's tile. The consumer stores credits back. This is link-level credit flow control, applied to koibl's queues. It has no atomics and no polling, and since readiness is a function of the counters, no wake-up can be lost.
- **Measured on the KV260:** 2 cycles a switch (one instruction and one bubble), 28 cycles for a round trip between two waiting contexts on neighbouring tiles. **Cost:** 931 LUTs, 705 flip-flops and 2.5 block RAMs a tile, and in the whole bitstream 7,253 LUTs and 20 block RAMs for 8 tiles (73% of the LUTs used, was 67%). Slack at 40 MHz goes from 12.1 to 7.4 ns.
- **What it moves elsewhere:** the I-cache becomes the limit. Eight stages' hot code has to fit in 4 KB, or the 2-cycle switch is followed by 17-cycle line misses.
- **Milestone 15:** keep design C as level 2 (which stage is resident where, rarely), and put D's lanes where H4 to H6 had the queue table, sleep and the io-block writer. See [What changes in M15](#what-changes-in-milestone-15).

## Contents

- [Where the cycles go today](#where-the-cycles-go-today)
- [What the mesh allows](#what-the-mesh-allows)
- [Prior art](#prior-art)
- [The spectrum](#the-spectrum)
- [Design D](#design-d)
- [Why it can't lose a wake-up or deadlock](#why-it-cant-lose-a-wake-up-or-deadlock)
- [koibl's stages on it](#koibls-stages-on-it)
- [The I-cache](#the-i-cache)
- [Design E: a thread every cycle](#design-e-a-thread-every-cycle)
- [What was built and measured](#what-was-built-and-measured)
- [Work stealing](#work-stealing)
- [What changes in milestone 15](#what-changes-in-milestone-15)
- [Open questions](#open-questions)

## Where the cycles go today

On manycore2c (two cells of 2×2 tiles, 40 MHz), from the [bring-up log](../bringup.md) and [milestone 15](../planning/milestone15.md):

| Part of a switch | Cycles | Why |
|---|---|---|
| A whole step of `yield`, on the scan | ~4,700 | Mostly the I-cache: a 5.9 KB step path in a 4 KB cache |
| `tests/switch`, one switch, scan / ready masks | 404–606 / 1,002 | Search, claim, re-test, commit |
| Fetching a stage's descriptor when every step switches | ~260 | State lives in DRAM |
| Saving and restoring a coroutine's registers | ~190 | One register file |
| One DRAM load, or an atomic whose result is used | 14–18 | Mesh and vcache |
| One I-cache line miss | ~17 | Mesh and vcache; ~4,400 for all 4 KB |

None of these is the decision itself. Making the decision faster (design B and C's units) removes the search and its code. It leaves the claim, the descriptor and the register save, which exist because a stage isn't resident.

## What the mesh allows

Three costs are set by distance, whatever the scheduler:

- **Anything across the mesh costs a round trip.** A neighbour tile's DMEM is 9 cycles away, DRAM behind a vcache 10–14 on a hit, and each hop adds 2 to a round trip. So a one-cycle decision can only use state in the same tile.
- **News takes one way, about 10 cycles.** A counter in the consumer's tile is that much out of date. That is harmless when it can only be out of date in the safe direction: a count of items ready is never too high, and neither is a count of free slots.
- **A 16-byte instruction line takes ~17 cycles**, more than eight switches.

So the design rule is: decide on local state, have every event pushed to where it is used, and never fetch at a switch.

## Prior art

**Processors that switch in about a cycle all keep the threads resident.**

| Work | What it does | For us |
|---|---|---|
| **Niagara** (Kongetira, Aingaran, Olukotun; IEEE Micro 2005) **[read]** | 4 threads a pipeline, "zero cycle switch penalty": a *thread select* stage after fetch. Each thread has its registers, instruction buffer and store buffer; the L1 caches are shared. A thread is deselected on a miss, a trap or a long operation | The nearest whole design to E. Its threads wait on instruction hazards, ours on queues |
| **Tera MTA** (from Asanović's lecture notes) **[read]**; paper: Alverson et al., ICS 1990 **[memory]** | Up to 128 streams, a different one every cycle; a stream issues at most every 21 cycles. No data cache: ~150-cycle memory is hidden by other streams. Full/empty bits on memory words | Full/empty bits are a 1-item queue in every word. The cost is slow single threads |
| **Barrel processors: CDC 6600 PPUs, HEP** (same notes) **[read]** | A fixed rotation of threads; the pipeline needs no interlocks | Simple, but a tile with one ready stage would run at a fraction of its speed |
| **XMOS xCORE** (US8347312) **[read]**; 4-stage pipeline, 8 threads a core **[excerpt]** | A hardware *run set* served round-robin. A channel end's ready bit suspends a thread and resumes it, with no polling and no interrupts | The closest in spirit: communication readiness drives the thread scheduler. Its channels are ports and links, not bounded queues with thresholds |
| **Multithreaded soft cores** (Labrecque, Steffan; FPL 2007) **[read]** | On an FPGA: register files in block RAM indexed by thread. Multithreading made the processor 33%, 77% and 106% more area-efficient at 3, 5 and 7 stages, partly by dropping hazard logic | Banks are nearly free in block RAM: the same finding as ours |
| **Sparcle / Alewife** **[memory]** | Coarse-grained: a register-window switch on a remote miss, about 14 cycles | A switch on an event, without a second thread in the pipe |

**GPU warp schedulers pick among resident warps, and residency is a second, slower scheduler.**

| Work | What it does | For us |
|---|---|---|
| **Scoreboards; GTO and CCWS** (Rogers, O'Connor, Aamodt; MICRO 2012) **[read]** | A warp is eligible when its operands are ready. *Greedy then oldest* beats round-robin on cache-bound programs: the old warps keep their lines. CCWS limits how many warps share the cache | Same shape as ours, with the queue counts as the scoreboard. Our order is fixed: downstream first |
| **Two-level scheduling** (Narasiman et al.; MICRO 2011) **[read]** | Warps in fetch groups (4 of 8), so that they don't all stall at once | Few active, more resident |
| **A current NVIDIA GPU** (Huerta et al.; arXiv 2503.20481) **[read]** | The compiler sets stall counts and dependence counters in each instruction, instead of scoreboards. One instruction a sub-core a cycle, greedy then youngest. Each sub-core has its own small instruction cache with a stream prefetcher, and an instruction miss switches the warp | Readiness as *counters software names*, as our lanes are. And they treat instruction supply as part of the scheduler |
| **The work distributor** (thread blocks to cores) **[memory]** | Blocks become resident when slots are free, and stay until they end | Level 2 is allowed to be slow. Design C fits there |

**Dataflow machines fire on arriving data.**

| Work | What it does | For us |
|---|---|---|
| **MIT tagged-token** (Arvind, Nikhil) **[memory]**; **Monsoon** (Papadopoulos, Culler; ISCA 1990) **[excerpt]** | An instruction fires when its operands' tokens match; Monsoon replaces the associative match with presence bits at an explicit address in a frame | A lane is Monsoon's presence bit widened to a count, at an address the producer knows |
| **TRIPS / EDGE** (MICRO 2006), **WaveScalar** (MICRO 2003) **[read]** | Dataflow inside blocks of up to 128 instructions; instructions that stay in place in the cache | Too fine for us: our unit of scheduling is a step of tens to thousands of instructions |

**Hardware task queues shorten the software scheduler, without residency.**

| Work | What it does | For us |
|---|---|---|
| **Carbon** (Kumar, Hughes, Nguyen; ISCA 2007), as modelled in the ADM paper **[read]** | A global task unit, and a local one at each core that prefetches a task, so the next one is there when a task ends | The same idea as designs B and C |
| **ADM** (Sanchez, Yoo, Kozyrakis; ASPLOS 2010) **[read]** | Short messages between threads, straight to and from registers; the scheduler stays in software. Up to 70% over Carbon when tuned. A message handler costs ~50 cycles with its interrupt | Pushing events is what matters. Our handler is an adder: 1 cycle, no interrupt |
| **Task Superscalar** (Etsion et al.; MICRO 2010) **[excerpt]** | Tasks through an out-of-order front end, under 60 ns a task | For task graphs unknown in advance. Ours is fixed at launch |

**Stream machines and NoCs supply the queue protocol.**

| Work | What it does | For us |
|---|---|---|
| **Raw** (ISCA 2004) **[read]**; **StreamIt on Raw** (Gordon et al.; ASPLOS 2002) **[excerpt]** | Network ports are registers in the bypass paths: 3 cycles from ALU to ALU between neighbours. StreamIt fuses and splits filters to fit one a tile | The lower bound for a queue between tiles. It needs static rates, or stalls the whole tile |
| **Imagine**, **Merrimac** (SC 2003) **[read for Merrimac]** | A stream register file holds what one kernel makes for the next; memory latency is hidden by stream loads | Rings in DMEM play this part |
| **Credit flow control** (Dally and Towles ch. 16; Becker et al.) **[excerpt]** | The sender holds a count of the receiver's free buffers. Full rate needs buffers for one round trip | Our queue protocol. A ring needs a round trip (~28 cycles here) of items to run at full rate |

What seems not to be there: bounded *software* queues, with thresholds and batches, as the ready test of a one-cycle thread scheduler on a manycore. XMOS is the closest. That claim needs a proper search before it goes in the thesis.

## The spectrum

Free on the test bed before this: about 39k LUTs and 100 block RAMs. "Switch" is from the end of one stage's step to the first instruction of the next one's.

| Design | Switch, cycles | Area a tile | RTL | koibl |
|---|---|---|---|---|
| **(a) Software** (now) | 404–1,002 measured; ~4,700 with I-cache misses | 0 | none | none. The floor is a claim, a descriptor and a register save: ~200–300 |
| **(b) Design C** (M15) | ~100–300, estimated: one load for the take, then the descriptor, the io block and the call | 1,173 LUTs, 533 FFs (synthesized) | Beside the core, in its socket | A new worker loop. Any stage may run on any tile |
| **(c) Design D**: resident contexts and lanes | **2, measured on the board** | **931 LUTs, 705 FFs, 2.5 BRAMs** (synthesized) | In the core: register banks, ID, the network receiver | Stages keep a context for the run; queues become one lane per producer and consumer |
| **(d) Design E**: a thread every cycle, on D | 0 to 1, and hides loads too | D's + 1.5–3k LUTs (hand estimate) | Through the whole pipeline | As D |

(c) costs about the same area as (b), because register banks go into block RAM, which the design has spare.

The step from (b) to (c) isn't a faster scheduler; it is residency. What it gives up is that any tile can run any stage. H0 measured that loss with pinned stages: kvg 0–13%, and up to 1.6× for programs with few or uneven stages.

## Design D

```
 producer tile                              consumer tile
 data -> ring slots (remote stores) ------> DMEM ring
 +n   -> lane word  (remote store)  ------> [count >= thr] --level--.
                                             8 ctx x 8 lanes        v
 [free >= thr] <----- +n credits (store) <-- after the read    masks -> ready -> pick
                                                                               |
                                          PC and register bank <- ctx <--------'   1 cycle
```

**A context** is a bank of the integer and FP register files and a saved PC. A bank is just more address bits on the register file, which moves from LUT RAM to block RAM.

**A lane** is one end of one single-producer, single-consumer queue: a 16-bit count, a threshold, a *closed* bit, and a level that is always `count >= threshold | closed`. For an input the count is items ready and the threshold the batch; for an output, free slots and the step's bound b.

**A wait** is one CSR write whose value is two masks, *any* and *all*. The context is ready while

```
(any == 0  |  any & level)  &  (all & ~level) == 0
```

`csrw WAIT, x0` is a yield. **The pick**, each cycle, is the lowest-numbered context of the first group that isn't empty:

1. at their thresholds, where a yielder counts once a round;
2. with any input at all: a partial batch, worth running only when nothing better is;
3. the yielders again.

Number contexts downstream first, and this is GRAMPS's and koibl's order. The running context takes part, so a stage that still has work goes on without a switch.

**If no context is ready the core stalls** in the wait, and resumes the cycle after a counter changes. That is M14's Q6 and M15's H5 (sleep), for free.

**In the pipeline.** The wait resolves in ID. That is the first stage where it isn't speculative, since branches resolve in EXE. It holds there until nothing long is in flight (remote loads, atomics, divides), so a response needs no context tag. Then IF is emptied and fetches the new PC: one bubble. Short operations still in flight carry their bank down the pipe, and forwarding compares banks. Stores and fences need nothing.

| CSR | Read | Write |
|---|---|---|
| 0x7C0+k | lane k: count, closed | take n |
| 0x7C8 | | open a lane: threshold, input, id |
| 0x7D0 | | wait (the switch) |
| 0x7D1 | running context, alive mask | |
| 0x7D2 / 0x7D3 | | spawn a context / end this one |
| 0x7D4 / 5 / 7 | cycles / idle cycles / switches | |
| 0x7D6 | | add to a lane of this tile |

From other tiles, lane words are at tile EPA 0x2100–0x213F (words): a store adds, or closes with bit 31; a load reads.

## Why it can't lose a wake-up or deadlock

**No lost wake-up.** The classic race is: a stage tests its queue, finds it empty, an item arrives and rings nobody, and the stage sleeps. It needs a test and a sleep that are separate from the event. Here nobody is rung. The event changes a count, the level follows from the count, and the pick reads the levels every cycle for every waiting context. An item that arrives before, during or after the wait leaves the same level.

**No false readiness.** The producer sends data and then the count. Both go to the same tile, and the mesh's routing is dimension-ordered, so they arrive in order (bringup.md B3). This is why the ring is in the consumer's DMEM. A ring in DRAM takes another path, and needs a fence (3–4 cycles plus the outstanding stores) before the count.

**The network can't be blocked for good.** A lane operation from the network waits only in a cycle where the core's own lane instruction *issues*. If it waited while one merely sat in ID, two tiles could block each other: each one's stalled instruction waiting for a response queued behind the other's lane store.

**Progress** is [R4](r4-forward-progress.md)'s argument, unchanged. A step runs only when its inputs are there and each output has b slots, so it never blocks half-way. A queue with several producers or consumers becomes one lane pair for each, with a fixed share of the capacity, each share at least b. A pool of slots that lanes borrow from would use memory better, but slots lent to a stalled producer could leave every other one short of b, and then the argument fails.

**Fairness.** The order is strict priority. A context that is always ready starves a yielder below its place in the order, for as long as it stays ready. With bounded queues that ends when its inputs run dry or its outputs fill, unless it is itself a pure yield loop; those take turns.

## koibl's stages on it

- **A resident stage is a loop:** wait, run the step on the items in place, take, send counts and credits. The worker loop, the claim, `has_work`, the descriptor fetch and the coroutine switch all go. Blocking stages (thread stages) wait in the middle of their code and keep their registers.
- **DMEM is the real limit**, as on a GPU. Each context needs a stack (256–384 B) and its rings. Four to six stages a tile is realistic, not always eight.
- **Queue items** move from DRAM into DMEM where they fit. Big items stay in DRAM, and the ring holds handles.
- **MPMC queues** are split into lanes by the host at launch. 8 lanes a context is a limit on fan-in and fan-out. A stage with more needs a relay stage or two contexts.
- **Ordered queues** ([R15](r15-ordered-queues.md)) need nothing new for one producer. With many, the consumer waits on the lane whose turn it is.
- **More stages than contexts:** the host refuses, or several share a context as today's software loop. Level 2 (moving a stage) is a slow, rare operation.

## The I-cache

It stays at 4 KB (*from user*), 256 lines, direct-mapped. Co-resident stages now share it at switch rate, so:

- The runtime on the step path has to shrink from 5.9–7.0 KB to a few hundred bytes. Lanes do this: a push is two or three instructions beyond the data.
- That leaves ~3.5 KB for the stages, so about 450 B each for eight, or two or three real kernels.
- **Put instances of one prototype on the same tile.** They share code, as a GPU's warps share a kernel. This is the cheapest rule, and the reverse of spreading each prototype over all tiles.
- **Colour the rest:** order hot functions so that one tile's stages don't overlap (`KOIBL__HOT` does this for the runtime already).
- **Batches spread what misses remain:** a threshold of 8 pays a line miss once for 8 items. That is what thresholds are for, now that the switch itself doesn't need amortizing.

## Design E: a thread every cycle

D switches at waits. E would pick a thread every cycle, and so also hide the 10–40 cycles of a remote load and the 17 of an instruction miss. On this core it needs:

- a thread tag through every stage, and a PC, a scoreboard and fcsr for each thread;
- a table in the core from response tags to {thread, register}: a request carries a 5-bit register id, and nothing else comes back with the response;
- an instruction buffer or replay for each thread, since one stalled in ID would block the rest.

It is worth building only if D shows tiles stalled on loads with other contexts ready. D already lets a stage split a load from its use with a wait, but D's wait drains loads first, so it doesn't hide them. A middle step is to tag responses with the bank and drop that drain.

## What was built and measured

The RTL is in our bsg_manycore fork (`v/vanilla_bean/koibl_ctx_unit.sv`, `koibl_ctx_regfile.sv`, and changes to the core and its tile), built with `KOIBL_HWCTX=1`; without it a tile is upstream's. (Until 2027-01-01 it was a patch for a copy of zynq-parrot.) [rtl/koibl_ctx](../../rtl/koibl_ctx) has its tests, its synthesis script and `koibl_ctx.h` for tile code.

**The unit against a model** (`rtl/koibl_ctx/tb`): 8 million random operations, 1.0 million switches, stalled and flushed waits, spawns and exits, and network operations at the same time. No difference.

**The core, in cosim** (`tests/multicell/ctx`, 2×2 tiles of the one-cell machine):

- *Isolation:* random programs of integer, FP, divide, DRAM, atomic, branch, yield and lane instructions, each run alone and then as one of eight on a tile. Registers and memory must come out the same. Four seeds of 6 sets of 8 programs, about 600 switches a tile each: no difference.
- *Can the test fail?* The RTL was broken on purpose in seven ways: no drain before a switch, forwarding across banks (integer, FP), and the wrong bank for each kind of write. Six fail the test. The FP forwarding one passed at first, until the generator was made to write a register just before a switch and read the same number just after. The seventh (a response takes MEM's bank tag, not the running context's) is equivalent: a load has moved its own tag into MEM by the time it can be answered.
- *Speed:*

| | Cosim | KV260 |
|---|---|---|
| Two contexts that only yield, a switch | 2.08 cycles, loop included | 2.08 |
| A wait that goes on in the same context | 1.1 | 1.1 |
| Chain of 4 stages in one tile, an item, 4 switches | 67.5 | 62.3 |
| The same by batches of 4, 1 switch an item | 55.8 | 50.3 |
| Token to a waiting context next door and back | 27 | 28 |
| Tile-to-tile stream, both ends on each tile, an item | 38–40 | 34 |

The board ran 4,096 items where cosim ran 128, so its figures hold less start-up. A yield loop is 32 waits, a decrement and a branch, which is the 0.08.

Going one item at a time through the chain costs a fifth more than by fours. On today's runtime it would be hundreds of times more, so batch size stops being a scheduling decision.

**Area and timing**, one tile's processor alone (`rtl/koibl_ctx/synth.sh`, out of context, 40 MHz):

| | LUTs | FFs | BRAM | DSP | Slack |
|---|---|---|---|---|---|
| Stock | 6,003 | 1,619 | 4.5 | 2 | +15.9 ns |
| With 8 contexts | 6,934 | 2,324 | 7 | 2 | +13.2 ns |
| The unit alone | 894 | 505 | 0 | 0 | +21.7 ns |

**The bitstream** (manycore2c's machine, firmware `manycore2ctx`, 37 minutes to build), against manycore2c's ([milestone 13](../planning/milestone13.md)):

| | LUTs | CLBs | BRAM | DSP | Slack at 40 MHz |
|---|---|---|---|---|---|
| manycore2c | 78,277 (66.8%) | 88% | 44 | 16 | +12.05 ns |
| With contexts | 85,530 (73.0%) | 94% | 64 | 16 | +7.42 ns |

The longest path is now in the context unit: from an FP operand, through its integer result and the forwarding muxes, to a lane's count and level bits. Registering a lane's operand would cut it.

**On the KV260** (`rtl/koibl_ctx/board.sh`):

- `ctx` on both cells: 7 seeds, 248 sets of 8 random programs, about 260,000 switches over the 8 tiles. No difference.
- *Existing software is unaffected.* The board set (`scripts/koibl-board-set.sh`, 15 entries, koibl at 1edcef0) passes on both firmwares. Over its 39 measurements the cycles with contexts are 0.999 of those without (geometric mean; 0.97 to 1.02 each).

**Not tested:** koibl on contexts, rings in DRAM, interrupts with contexts on, and lanes across cells.

## Work stealing

*From user*: "I want to use your design as the basis for development going forward. The one feature I think it is missing is work stealing. Can that be implemented in hardware?", and "Work stealing needs to respect stage masks". Built and run on the KV260 (2026-12-31).

**A tile lends a step, and the stage stays.** Its counters, PC, registers and ring don't move, so producers and consumers needn't know, and a wake-up can't go to the wrong tile. The home's unit is the only arbiter:

1. **Ask.** A thief loads one word from another tile's unit (EPA word 0x2140).
2. **Grant.** In one cycle, the unit picks a context that is ready at its thresholds, isn't running or lent, waits at a point that allows lending, is settled (below), and may run on the sender. It marks the context lent and answers with its number, or with 0. The home takes its lowest ready context, a thief gets the highest.
3. **Run.** The thief runs the step on the home's memory: the same code, with the tile's address added to each local pointer.
4. **Give back.** Fence, then the takes and credits, then a store to the unit. If the stage is at its end, the thief says so, and the home runs that step itself.

**Stage masks.** Each context holds its stage's tile rectangle (`koibl_desc_stage.tiles`), and the unit checks the sender's coordinates against it. They come from the packet, not from the thief's software. Tiles of other cells are refused.

**A lent context is neither picked nor lent again,** so a stage never runs twice at once and its items stay in order.

**Two rules about memory order,** because the two tiles' stores take different ways:

- *The home must be settled.* The unit lends a context only once every request the home sent before its wait has been answered. It sees that in the same signals `fence` waits for, so the home itself never stalls.
- *The thief must fence* before it gives the context back.

**What a stage has to do.** At a wait that allows lending (`KCTX_LEND`), everything a step changes is in memory, not in registers. A stage in the middle of its code doesn't set the bit, so it can't be lent.

**The thief is a context too.** Its wait (`kctx_wait_idle`) is ready only after no other context of the tile has been for a given number of cycles, so stealing never delays the tile's own work by more than one ask or one stolen step. The software picks the victim and backs off.

**Checked:**

- *The unit against its model:* 4 seeds of 2 million operations, about 11,400 steals. Nine broken versions (a mask side ignored, other cells let in, not settled, lent twice, and so on) all fail.
- *`tests/multicell/ctx` on the KV260,* 7 runs on both cells, and 4 in cosim. Tile 0 has 8 times the others' work in three stages: one allowed on any tile, one on its column, one on its row. Every item arrives once and in order, and no step runs outside its rectangle.
- *Memory order:* three tiles ask for one stage without a pause, right behind stores held up by cache misses. Steps that read stale memory:

| | Cosim | KV260 |
|---|---|---|
| As designed | 0 of 4,096 | 0 of 65,536 a cell, each run |
| The thief doesn't fence | 168 of 1,024 | 5,740 and 5,395 of 65,536 |
| The home needn't be settled | 429 of 4,096 | not built |

- *Existing software:* koibl's board set passes (15 programs). Its 35 tile-side cycle counts are 0.998 of stock manycore2c's (geometric mean, 0.94 to 1.05).

**What it gains,** on that load, KV260. Three stages of equal weight can go at most about 2.9 times as fast on 4 tiles:

| Loop iterations an item | Without stealing | With | |
|---|---|---|---|
| 0 (about 650 cycles a step) | 2.01M cycles | 1.05M | 1.9× |
| 10 | 2.83M | 1.37M | 2.1× |
| 40 | 4.90M | 2.23M | 2.2× |
| 200 | 15.9M | 6.74M | 2.4× |

Steps under about 650 cycles weren't measured. A steal has fixed costs (the ask, remote reads, the fence, I-cache misses), so there must be a length below which it doesn't pay.

**Cost:** 96 LUTs and 90 FFs a tile (7,030 and 2,414, out of context). The bitstream has 86,862 LUTs (74.2%), 93.8% of the CLBs, and +5.5 ns of slack at 40 MHz (it was 85,530, 94% and +7.4 ns).

**Added for koibl's stages** (M16): a give-back that carries a new wait, a store to 0x8520 + 4 × context. A blocking stage doesn't stop where its old wait was, so the thief must say what it waits for now. The bitstream then has 86,991 LUTs (74.3%) and +6.5 ns of slack.

**Not done:** choosing victims by load, stealing by the hardware itself while a tile is idle, and a stage whose ring is in DRAM.

## What changes in milestone 15

| Phase | Now | With D |
|---|---|---|
| H2, H3: design C in the socket | The scheduler | Go on. It is the path for programs with more stages than contexts, and level 2 for residency and stealing |
| H4: queue table | 32 queues a tile, in the unit beside the core | Lanes, in the core: 64 counters a tile, by context |
| H5: sleep | Held replies | Done: a wait with nobody ready stalls the core |
| H6: reservations, the io block written into DMEM | To build | Not needed for resident stages: credits are the reservation, and the stage reads its ring in place |
| New: **D1** | | koibl's single-producer queues on lanes, stages placed on contexts by the host; the board set against H0's pinned figures |
| New: **D2** | | MPMC split into lanes; the I-cache placement rules above |

M15 §2 decided "No new core instructions" and that the vanilla core stays unchanged. D breaks the second (it adds CSRs, not instructions). **That is the user's decision to make**, and the reason D is a separate patch and bitstream.

**Recommended:** finish H2 and H3 as planned, since C is needed either way, and do D1 before H4. D1 on `yield`, `switch` and the g1 stream shows whether 2-cycle switches reach whole programs. If the hot code of co-resident stages doesn't fit the I-cache, they won't, and H4 to H6 as planned would have hit the same wall.

## Open questions

- **R19-Q1. How much of D reaches kvg?** Its stages do real work in each step, so the switch is a small part. The gain there would come from less runtime code and cheaper queues. Only D1 will tell.
- **R19-Q2. Static residency and uneven stages.** H0's 1.6× on programs with few stages applies to D. Answered in part by [work stealing](#work-stealing): lending steps gives 1.9–2.4× on an uneven load. How much of H0's loss it wins back in koibl's programs is not measured.
- **R19-Q3. Does the drain before a switch cost much?** It is up to a DRAM round trip when a stage waits right after a load. If it shows, tag responses with their bank.
- **R19-Q4. The switch in IF.** Resolved like `jal`, it would cost one cycle instead of two. It needs a wait known at fetch and a way to undo one squashed by a branch.
- **R19-Q5. fcsr and the `lr` reservation are shared** by a tile's contexts. A stage must not wait between `lr` and `lr.aq`, and rounding modes must agree.
