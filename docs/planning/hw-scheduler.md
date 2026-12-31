# Proposal: koibl's scheduler in RTL (after M14)

Status: **proposed** (2026-12-30), not yet a numbered milestone. Everything below is *from Claude* unless marked otherwise. Labels are explained in [overview.md](overview.md).

## Contents

- [1. Why](#1-why)
- [2. Decisions this starts from](#2-decisions-this-starts-from)
- [3. Phases](#3-phases)
- [4. Design: the scheduler unit](#4-design-the-scheduler-unit)
- [5. Design sketch: the queue counter cache](#5-design-sketch-the-queue-counter-cache)
- [6. Testing](#6-testing)
- [7. Measurements](#7-measurements)
- [8. Open questions](#8-open-questions)

## 1. Why

M14's P4 A/B (milestone14.md, `logs/m14-p4-set-ready2.txt` against `logs/m14-p4-set-scan2.txt`) found that the ready masks' cost on the tiles is code, not memory traffic:

- **Remote operations are cheap.** `tests/opbench` on manycore2c measured these costs in cycles, each with the empty loop's cost taken off:

| Operation | Cycles |
|---|---|
| DRAM load | ~16 |
| Atomic whose result is used | ~16 |
| `amoadd` or `amoor` whose result is not used | 2–3 |
| `fence` | 4 |

  A ready-mask step adds a few of these, about 100 cycles.
- **The I-cache is not.** The 4 KB direct-mapped I-cache refills a 16-byte line in about 17 cycles, through the mesh from the vcaches. yield's step path is about 5.9 KB on the scan and 7.0 KB on the masks, so every step refetches its whole path. The masks' extra 1.1 KB predicts about 1,170 cycles a step; yield w=1 measures 1,150.
- **The result:** the masks cost 20–35% on programs with small steps:

| Program | Masks ÷ scan |
|---|---|
| yield | 1.28–1.35 |
| g1 stream | 1.21–1.29 |
| switch | 1.22 |
| programs with real work in each step (kvg, kvg2, prefix-sum, hostq) | 0.99–1.02 |

Most of the tiles' hot code is the scheduler and the queue protocol: the worker loop (2,000 B), `koibl__try_pop` (820 B), `koibl__commit` (640 B), `has_work`, the pop and emit slow paths, and the wake-up helpers. A stage's own code is a few hundred bytes.

*From user:* "What about moving parts of the scheduler into RTL, like queues or the masks?" and "Write it up in planning, you could use the simulator for this work."

A unit on the mesh wouldn't make a round trip any shorter, at the same ~16 cycles; a unit beside each tile (§2) makes its tile's takes shorter, but that's not the main gain either. What it saves is instructions. Each operation that takes software a search, a claim and a re-test becomes one load or one store, and most of the hot runtime leaves the I-cache.

## 2. Decisions this starts from

- **A unit beside every tile, partitioned by pinning** (*from user*: "I like option 1, and I think it is a fine tradeoff"). Each tile's socket holds its vanilla core and a small unit. Every stage instance is pinned to one tile, and its ready bit lives in that tile's unit. That tile alone takes it, so the units never need to agree with each other, and no tile position is given up (Q1). The price is that a stage can't move to an idle tile; H0 measures what that costs (Q10).
- **The scheduler unit first, the queue unit second.** The scheduler unit is bit vectors and a priority encoder, the simplest RTL here, and it removes the code that P4 showed is costly. The queue counter unit (§5) is harder (ordering, reorder windows), and it waits for the scheduler unit's numbers.
- **Queue data stays in DRAM, and the number of queues stays unlimited.** Only state and counters move into RTL. The queue unit is a cache of counters whose home is each queue's header in DRAM (*from user*: "I think a counter cache is the way to go"; Q7), so it holds the queues in use, not every queue. Bulk mode's queues hold 14k items, and on-chip memory can't hold them. On-chip queues, where a push is a store and a pop is a load, are not planned.
- **The software path stays.** koibl runs on x86, with BlackParrot as the host, and on bitstreams without the unit. The unit is a build option, `-DKOIBL_HWSCHED`, as `-DKOIBL_READY` was. The x86 runtime gets a C model of the unit, so the protocol runs under the random interleavings of `scripts/koibl-cpu-test.sh`.
- **Simulation is allowed for this work** (*from user*). The unit is tested alone in Verilator, then inside a one-cell and a two-cell manycore in the zynq-parrot cosim, before any bitstream (§6). Board runs stay the final check.
- **No edits inside zynq-parrot or its submodules.** The unit's RTL lives in this repo (for example `rtl/koibl_sched/`). The hetero socket entry and the machine changes go in `patches/`, as the other upstream changes do.
- **No new core instructions.** Tiles talk to the unit with the loads, stores and atomics they already issue. The vanilla core issues `amoswap`, `amoor` and `amoadd`. The network also carries `amoand`, `amoxor` and min/max (`bsg_manycore_pkg.sv`), so the unit can give those opcodes its own meanings if the core can be made to send them.

## 3. Phases

| Phase | What | Gate |
|---|---|---|
| H0 | Before any RTL, on today's software: what pinning costs, with every instance pinned to one tile through 1×1 tile rectangles (M14), against the same programs unpinned. And the cheap alternatives: an 8 KB I-cache bitstream (`bsg_machine_core_icache_entries_gp` 2048, tag width 11; set in `bsg_replicant/hardware/hardware.mk:300-302`, via `patches/`), `-Os` for koibl's runtime only, and running a runnable stage again without going back through the worker loop | The P4 table again, pinned and unpinned. If the masks come within 3% of the scan, H1–H4 are judged on what they add beyond H0's numbers |
| H1 | The scheduler unit's RTL, and its C model in the x86 runtime (`KOIBL_CPU_HWSCHED=1`). A Verilator testbench of the unit alone runs random operation sequences against the C model | The unit and the model agree on 10^6 random operations, with every operation interleaved; the x86 suite passes on the model under jitter |
| H2 | Into the manycore through `bsg_manycore_hetero_socket`: a new type (for example 1) that holds the vanilla core and its unit, in every tile position. The host's placement pass (every instance to one tile). The tile runtime under `-DKOIBL_HWSCHED`. Cosim: one cell, then two | The board set's programs pass in cosim, one cell and across cells. The hot path's size is measured with `layout.sh` |
| H3 | Bitstream (manycore2c with the unit) and the board set, A/B against P4's table and H0's | Reported cycles, utilization (LUTs, FFs, BRAMs) and timing at 40 MHz |
| H4 | The queue counter cache (§5), the same way: model (with a small cache, so misses and evictions run in every x86 test), unit testbench, cosim, bitstream. First blocking on a miss; non-blocking later if the numbers ask for it | As H1–H3, plus a program with more queues than entries (kvg D4 F4 across cells, or a synthetic chain) passing with evictions |
| H5 | Sleep: a take that finds nothing holds its reply until a bit is set (Q3) | Idle tiles stop polling; no deadlock in cosim with every tile asleep and the host waking one |
| H6 | The whole scheduler (§5.1): runnability, reservations at the take, the io block written into the tile's DMEM, emits straight to the slots | As H1–H3; the tiles' hot runtime under 1 KB |

## 4. Design: the scheduler unit

### Where it sits

- **In every tile's socket, beside the core.** `bsg_manycore_hetero_socket.sv` picks each tile position's module by `hetero_type_p` (type 0 is `bsg_manycore_proc_vanilla`; types 1–8 are free, defaulting to `bsg_manycore_accel_default`). A new type wraps the vanilla core and the unit, and every tile position of a cell gets it. No position is given up.
- **One network link, shared.** A socket has one link to its router. The wrapper sends incoming requests in the unit's address range (a block of the tile's address space above DMEM) to the unit and the rest to the core, and merges their replies and requests going out (Q9).
- **The core reaches its own unit at its own tile's address.** That needs no change inside the core, but the request goes out to the router and back. That's less than a mesh round trip, but not free; cosim measures it (Q9). A path from the core's own address decode, as fast as a DMEM access, is a later change inside the vanilla core, if the numbers ask for it.
- **Other tiles and the hosts reach a tile's unit** at that tile's address, as they reach its DMEM. That's how wake-ups arrive.
- **The endpoint:** `bsg_manycore_endpoint_standard` replies to each request in order, the cycle after it accepts it, and handles only `amoswap` itself ("any atomic op other than amoswap has no effect"). The unit needs atomics with its own meaning and, for H5, replies it holds back. So it is built on the lower-level `bsg_manycore_endpoint`, which passes the whole packet (opcode, source x/y, address, data) and lets the unit send its replies itself.
- **Area:** manycore2c uses 78,277 of 117,120 LUTs (66.8%) and 44 of 144 block RAMs. A scheduler unit for 64 stages is likely 0.5–1.5k LUTs, so 4–12k for eight. That's an estimate; H1 synthesizes one. The LUTs have room. Packing is the limit: 88% of the CLBs are already in use, so place and route may struggle before the LUTs run out. Timing has +12 ns of slack at 40 MHz.

### Placement: every instance on one tile

- **The host pins each instance to one tile** of its tile rectangle, in `koibl_run`'s layout:
  - instance i of a proto goes to tile i mod the rectangle's size, so the default (instances = the cell's tiles) puts one on each tile;
  - a stage of the old API (one instance) goes to the rectangle's least-loaded tile.
- **A tile's stages** are numbered downstream first in its own unit, so the lowest set bit is still the most downstream stage.
- **Several consumers of one queue on several tiles** (several instances of a proto) are woken in each of their tiles' units: one store each, as M14's "wake all" (its Q7).
- **The I-cache gains too.** A tile runs only its own stages, so only their code competes with the runtime in its I-cache. That was the point of tile rectangles in M14.

### State, per tile

| State | Size | Written by |
|---|---|---|
| `ready[N]` | one bit per stage of this tile: "maybe runnable" | wakes set; a take clears; a release with `rerun` sets |
| `done`, `n` | this tile's stages finished, and its stages | release with done; setup |
| counters | takes, empty takes, wakes, re-runs | the unit (replaces `-DKOIBL_READY_STATS`) |

N is a unit's stage capacity (Q2), per tile now, so 32 or 64 is a lot. There is no `held` vector and no per-tile filter: only the tile itself takes from its unit, and it runs one stage at a time.

### Operations

| Operation | Issued by | The unit does | Returns |
|---|---|---|---|
| take | its own tile: load from `TAKE` | j = the lowest bit of `ready`; clears it | j; −1 when none; −2 once `done == n` |
| release | its own tile: store `j \| rerun << 16 \| done << 17` to `RELEASE` | `rerun` sets `ready[j]`; `done` counts one more finished stage | — |
| wake | any tile or host: store a bit mask (or `lo \| hi << 16`) to `WAKE` | sets those `ready` bits | — |
| setup | its own tile: stores to `N`, `INIT` | sets every `ready` bit, clears `done` | — |
| stats | loads from `STAT + k` | — | a counter |

A tile finishes when its own stages have all finished (−2). The run ends, as today, when every tile has.

### Why it can't lose a wake-up

- **The bit is the claim, as M14's first plan wanted, and only one tile can claim.** The take clears the bit, and no other tile takes from this unit.
- **A wake that lands while the stage runs** sets its bit again, and the stage runs once more after this step, possibly for nothing.
- **This drops the software's re-test.** Today's `idle_bit` clears, fences and tests again to catch a wake between the step and the clear, and only the claim's holder clears a bit. Here, a step that made no progress releases without `rerun`. Any wake since the take has already set the bit.

### The worker loop under `-DKOIBL_HWSCHED`

```c
for (;;) {
    const int j = *take;                      // one load
    if (j < 0) { if (j == -2) break; continue; }
    fetch(j);                                  // the descriptor, one round trip (P5)
    const int ran = try_step(g, &cl);
    *release = j | rerun(ran) << 16 | done(j) << 17;   // one store
}
```

This replaces the worker loop's mask code, the claim and its release, `idle_bit`, `runnable`, `low_bit` and the `mine`/`batched` masks. The wake helpers become one store each (`wake_c` stores a queue's consumer range). Measured (§4.1): about 580 B of the step path goes. That is less than the masks added (920 B), because the wake rules on commit and pop stay in software until the queue cache.

### 4.1 What it saves, measured

These are size mocks, not working code. On the P4 header (94403b3), each unit operation is replaced by one load or store to a fixed address, in the callers koibl has today. They are built for yield with `-DKOIBL_READY` and measured with `nm`. The tile runtime's hot code is everything from `koibl__coro_switch` up to the program's own stages. The step path leaves out `worker_init` (once a run, inlined in the worker today, and gone in P5) and `runnable` (only `poll` calls it, which is cold).

| Build | Hot runtime | Step path | Against the masks |
|---|---|---|---|
| Scan | 4,800 B | 4,424 B | −920 B |
| Masks (P4) | 5,680 B | 5,344 B | — |
| Scheduler unit | 5,288 B | 4,760 B | −584 B |
| Scheduler unit and queue cache | 4,440 B | about 3,700 B | about −1,650 B |

- **The scheduler unit alone:** the worker loop goes from 624 B to 352 B, and `idle_bit` (164 B) and `runnable` (148 B) leave the path.
- **The queue cache:** `koibl__commit` goes from 640 B to 288 B and `koibl__try_pop` from 820 B to 392 B. `commit_wake` (172 B), `wake_c` and most of `give_back` go too. The mock still links those three, so the table's step path takes them off by hand.
- **What remains**, about 3.7 KB:

| Part | Size |
|---|---|
| try_step: the io block, the reserves, the step, the commits | 888 B |
| has_work | 308 B |
| The pop and emit calls and their slow paths | about 800 B |
| The coroutine switch and step | 500 B |
| The commit and pop themselves | about 680 B |

  §5.1 is about this part.

### What stays in software at first

- **Polled stages** (spsc, spill, drain and spmc ports, and `koibl_yield_on`'s waiting word) are tested by idle tiles, as now. A `polled[N]` vector in the unit, which a take returns only when nothing else is ready, is the next step.
- **The crossing rules** (wake when `ready` crosses the consumers' batch, when credits cross a producer's bound) stay in software until the queue unit (§5) sees the counters itself.

## 5. Design sketch: the queue counter cache

The queue counters (credits, tail, ready, head, open) move into the unit, next to the ready bits, as a cache. Each queue's home is its header in DRAM; the unit holds the counters of the queues in use (*from user*: "I think a counter cache is the way to go"). The data stays in DRAM slots. There is no limit on queues, as after M14.

### Operations

Tiles name a queue by its cell-local index i, in the request's address (`OP_BASE + op << k | i`), since a load carries no data and a queue's DRAM address doesn't fit beside the operation. The unit finds the queue's header through a table of header addresses (the descriptor's queue array, which tile 0's setup points it at).

- **reserve(i, n):** takes n credits and returns the ticket t, or −1 when there is no room.
- **commit(i, t, n):** the producer writes slots t to t + n − 1 in DRAM, fences, then commits. `ready` advances over the committed tickets in order.
- **pop(i, k):** returns a head ticket and a count, packed in one word; the consumer reads the slots.
- **free(i, t, n):** returns the credits once the slots are read.
- **close(i):** one producer fewer (`open`); at zero, the consumers wake.
- **flush:** at a run's end (or when the host asks) the unit writes every dirty entry back to its header, so the host's reads (`hwm`, the counters after a run) see the same values as today.
- **The sequence words go away.** They exist only because software can't make reserve, write and publish one step (bringup.md B27). The unit orders every operation on a queue.
- **The wake-ups move into hardware.** The unit sees every crossing (ready reaching the consumers' batch, credits returning past a producer's bound, a close), so it sets the ready bits itself. `commit_wake`, `wake_ready`, `wake_credits`, the `wk_*` fields and the 8-bit bound caches go. The wake data (the consumers' and producers' stage ranges, the batch, the bounds) is part of the cached entry.

### The cache

- **An entry** is one queue: its index (the tag), the five counters, the wake data, the reorder window (below) and a dirty bit, about 300 bits. C entries; 64 to 256 are one or two block RAMs, or part of an UltraRAM (288 Kbit). Associativity is Q8.
- **The header in DRAM** becomes one 32-byte line holding all of it, written and read by the unit only. Today the counters sit on separate lines to spread the tiles' atomics over vcache banks; with one owner, one line is one round trip.
- **A miss:** the unit loads the header line through its own port on the network (the endpoint's outgoing requests, as a tile's remote loads), evicting a victim entry first if it's dirty (a store of its line). Each miss costs a DRAM round trip or two, more than the ~16 cycles of an operation that hits, so the hit rate on the programs we have is the number to watch. H4 starts **blocking**: an operation that misses holds the unit until its entry is in. A non-blocking version (a few outstanding misses, other queues served meanwhile) comes only if blocking costs too much.
- **Victims:** least recently used, never an entry with pending reorder records, never one with a miss outstanding.
- **Each queue has one owner:** the unit of its consumer's tile, or of its first consumer instance's tile when there are several. Producers, on other tiles or in another cell, send their operations to that unit. A crossing wakes the owner's own stages directly, and other tiles' stages (the producers, other consumers) with a wake packet to their units. So a unit sends requests too, through the shared link (Q9).

### The hard part: order

Commits and frees can arrive out of ticket order (several producers or consumers on one queue). The unit holds them in a small per-entry window of pending (t, n) records until the gap closes (Q4). A full window makes the operation's reply wait. An entry with records pending is not evicted.

### On the tiles

`koibl__commit`, `koibl__try_pop`, the pop and emit slow paths and their wake code shrink to a few operations each. Measured with the scheduler unit (§4.1): the step path goes from 5,344 B to about 3,700 B. That fits in 4 KB, but not with a program's stages beside it (yield's are 1,112 B).

### 5.1 The whole scheduler (*from user*: "Could we move the entire scheduler into RTL?")

Most of it can move, but not all of it. With both units, the unit knows each queue's counters and each stage's bit, so the remaining software decisions can move too, if the unit also holds each stage's descriptor (ports, bounds, batch, kinds) as another cache over the stage array in DRAM:

- **Runnability.** A take returns only a stage with work and room: the unit compares ready with the batch and credits with the bounds itself. `has_work`, `has_room`, `poll`'s tests and the batch rules (Q2 of M14) leave the tiles.
- **Reservations at the take.** The unit reserves every output's room, and assigns its tickets, before it replies. The reserve loop and its undo in `try_step` go.
- **The io block, written for the tile.** The unit sits beside its tile's DMEM, so it can write the stage's `koibl_io` (ports, tickets, bounds) into it before it replies: through the network as a remote store would, or through a port of its own on the DMEM if the socket gives it one. The tile then calls the step with no setup.
- **Emits straight to the slots.** With tickets known at the take, `koibl_emit` writes the item to its DRAM slot, not to the DMEM buffer the commit copies today. That is one buffer fewer (the fewer-buffers rule). The step's release then carries each output's count, and that store is the commit.
- **Pops from a grant.** For a stage with a batch, the take can grant up to that many input tickets, so a pop reads its slots with no operation until the release gives back the unused part.

What can't move:

- **The step itself**, and its reads and writes of the queues' data.
- **The coroutine switch** (500 B). It saves and restores the core's own registers, which only the core can do, so blocking stages keep `koibl__coro_switch` and `koibl__coro_step`. A blocking stage's wait (a pop on an empty input) becomes a release that tells the unit which input it waits on.
- **Ports of other kinds** (spsc bridges, the spill, host queues, spmc) stay in software unless they move into the unit too. Until then they keep a software path, and that path costs the I-cache again for the programs that use them.

What it would leave on a tile is take, the step, the coroutine switch, the inline pop and emit, and release. By estimate that is under 1 KB of runtime, against 5.3 KB today, so the I-cache would hold a program's stages beside it.

The cost is the unit's size and its verification:

- **The unit grows** into a stage descriptor cache, the counter cache, a writer of io blocks (about 30 stores into a tile's DMEM per take, some tens of cycles, against today's software fetch), and every koibl rule: downstream-first priority, batches, bulk mode, closes and `final`, `koibl_yield_on`.
- **Errors get harder to see:** a wrong rule in RTL shows only through a test. The C model (§6) carries that weight.

This is H6, after H4 and H5, and only if H3 and H4's numbers show the I-cache is still the limit.

## 6. Testing

- **The C model** of the unit lives in the x86 runtime (`KOIBL_CPU_HWSCHED=1`), with the same operations, so every koibl test runs on it under jitter. It is also the reference for the RTL.
- **Unit testbench (Verilator).**
  - The unit alone, with a packet driver in place of the mesh: random takes and releases from its tile and wakes from several sources, checked against the C model after every reply.
  - Directed cases: a wake while a stage runs, takes when nothing is ready, done counting, and the shared link (requests for the core and the unit at once).
  - bsg_manycore's `testbenches/mesh_example` shows how a packet master and slave are driven.
- **Cosim:** the zynq-parrot manycore cosim (Verilator) with the unit in its socket, one cell, then two (`scripts/hb-multicell.sh`'s flow). The board set's programs run there before a bitstream is built. Runs take about 100 s and 8 GB, so one at a time.
- **Board:** manycore2c with the units, the board set on both paths: the units, and the software masks on the same bitstream (the units then idle).

## 7. Measurements

- The P4 table again, for the unit and for H0's alternatives: switch, yield, g1 (stream and bulk, one cell and across cells), prefix-sum, backends, handles, spill, hostq and hostq_bench, kvg, kvg2.
- Hot path bytes (`layout.sh`) and cycles per step, against P4's 5.9 KB (scan) and 7.0 KB (masks).
- Utilization and timing at 40 MHz: the unit alone, and the whole design against manycore2c's.
- Pinning's cost: the board set pinned against unpinned on the software masks (H0), then the units against both.
- Each tile's take and release latency, the core reaching its own unit through the router (cosim).

## 8. Open questions

- **Q1. The cell shape** (*from user*: "Why do we lose one of four tiles per cell?"). Settled: no tile is lost. A unit in a tile position of its own would have cost one of a 2×2 cell's four cores. The options were:
  - a 3×2 cell;
  - a node on the vcache row;
  - the host link (too slow);
  - one unit for both cells;
  - a unit beside every tile.
  The user chose the last, partitioned by pinning (§2, §4): "I like option 1, and I think it is a fine tradeoff."
- **Q2. N, the stages a unit holds.** This is a hardware limit again, after M14 removed the software one, but per tile: 32 or 64 stages on one tile is far beyond any program so far. The host refuses a placement that puts more on a tile, as `koibl_run` refuses others.
- **Q3. Held replies (sleep).** The unit holds its idle tile's take until a bit is set. The tile stalls on the load, which is the sleep M14's Q6 wanted. Each unit has one tile, so it holds at most one pending take, and the end of a run (`done == n`) releases it. Does a stalled load stop the tile from taking interrupts or the host's resets?
- **Q4. Out-of-order commits** in the queue unit: how big a window per queue, and what happens when it fills (the producer waits for its reply).
- **Q5. Atomics the core doesn't issue.** Is the unit's use of `amoadd` and `amoor` with new meanings enough, or would `amoand` and min/max from the vanilla core make the operations simpler? Adding them to the core is a change to bsg_manycore's decode (a patch), and it would also give the software masks their `amoand`.
- **Q6. BlackParrot** (*from user*: "Also, what unit wouldn't blackparrot use?"). BlackParrot runs koibl in two ways, and the unit matters differently to each:
  - **As the tiles' host** (`koibl_backend_bp`, the `hammerblade` design): BlackParrot only lays out the descriptor and starts the tiles through the mailbox; the tiles schedule themselves, as under the ARM. They use the unit as they would under the ARM. The work is a bitstream: the `hammerblade` design (replicant's 2×2 with BlackParrot) needs the unit's socket too, and its own machine file.
  - **Alone** (`koibl_run_host`, milestone2.md P4): a graph whose stages run on BlackParrot itself, one thread, with queues as rings in BlackParrot's memory and no claims or fences. It keeps its software scheduler. BlackParrot reaches the manycore only with uncached loads and stores across its bridge, far slower than its own cached memory, and with one thread it has no races for the unit to settle.
  - **Host queues, on either host:** the ARM or BlackParrot writes a host queue that a tile's recv stage reads. Today recv stages are polled (M14's Q4), because a host can't set a ready bit cheaply. Both hosts can store to a tile address, which is where the unit sits, so a host's push can be followed by one wake store to the unit, and recv stages stop being polled. This is a gain, not a gap: H2 checks it.
- **Q7. Queue limits** (*from user*: "Would the new hardware limit the number of queues we can have?"). The scheduler unit doesn't: it holds stage bits. A queue unit holding every queue's counters would, and M14 removed that limit in software (P0, `KOIBL_MAX_QUEUES`). The options were a counter cache (no limit; misses cost DRAM round trips; the most RTL), a hybrid (the unit takes up to Q queues and the rest stay in software: two code paths on the tiles, the I-cache cost H4 is meant to remove), or a unit big enough for any program so far (~300 bits a queue, 1,024 in one UltraRAM, but a limit). Settled (*from user*): "I think a counter cache is the way to go" (§5).
- **Q8. The cache's shape.** Its number of entries C, and whether it is fully associative (a CAM over C tags: fine at 64, costly at 256 in LUTs) or set-associative on the queue index. Per tile, each cache holds only the queues its tile owns, so C can be small (16 or 32). The programs' working sets decide: the queues a tile owns and touches between two steps, from the x86 model's counts.
- **Q9. The shared link.** How the socket wrapper splits incoming requests between the core and the unit (by address) and merges what both send out: the core's remote loads and stores, the unit's replies, wake packets and cache misses. That needs a small arbiter, and credits counted for both. And how long the core takes to reach its own unit, out to the router and back, against a DMEM access (cosim measures it).
- **Q10. Pinning's cost.** A stage can't move to an idle tile, so a cell runs only as fast as its busiest tile. H0 measures how much that is on the board set and kvg, on today's software. If a program loses a lot, the host can place by cost (instances of the heavy proto on separate tiles, light stages together), or run more instances of the heavy proto, one per tile, since protos make that one number.
