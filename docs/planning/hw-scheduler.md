# Proposal: koibl's scheduler in RTL (after M14)

Status: **proposed** (2026-12-30), not yet a numbered milestone. Everything below is *from Claude* unless marked otherwise. Labels are explained in [overview.md](overview.md).

## Contents

- [1. Why](#1-why)
- [2. Decisions this starts from](#2-decisions-this-starts-from)
- [3. Phases](#3-phases)
- [4. Design: the scheduler unit](#4-design-the-scheduler-unit)
- [5. Design sketch: the queue counter unit](#5-design-sketch-the-queue-counter-unit)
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

A unit on the mesh doesn't make a round trip any shorter: it is reached through the same network, at the same ~16 cycles. What it saves is instructions. Each operation that takes software a search, a claim and a re-test becomes one load or one store, and most of the hot runtime leaves the I-cache.

## 2. Decisions this starts from

- **The scheduler unit first, the queue unit second.** The scheduler unit is bit vectors and a priority encoder, the simplest RTL here, and it removes the code that P4 showed is costly. The queue counter unit (§5) is harder (ordering, reorder windows), and it waits for the scheduler unit's numbers.
- **Queue data stays in DRAM, and the number of queues stays unlimited.** Only state and counters move into RTL; a queue the unit has no room for keeps the software protocol (Q7). Bulk mode's queues hold 14k items, and on-chip memory can't hold them. On-chip queues, where a push is a store and a pop is a load, are not planned.
- **The software path stays.** koibl runs on x86, with BlackParrot as the host, and on bitstreams without the unit. The unit is a build option, `-DKOIBL_HWSCHED`, as `-DKOIBL_READY` was. The x86 runtime gets a C model of the unit, so the protocol runs under the random interleavings of `scripts/koibl-cpu-test.sh`.
- **Simulation is allowed for this work** (*from user*). The unit is tested alone in Verilator, then inside a one-cell and a two-cell manycore in the zynq-parrot cosim, before any bitstream (§6). Board runs stay the final check.
- **No edits inside zynq-parrot or its submodules.** The unit's RTL lives in this repo (for example `rtl/koibl_sched/`). The hetero socket entry and the machine changes go in `patches/`, as the other upstream changes do.
- **No new core instructions.** Tiles talk to the unit with the loads, stores and atomics they already issue. The vanilla core issues `amoswap`, `amoor` and `amoadd`. The network also carries `amoand`, `amoxor` and min/max (`bsg_manycore_pkg.sv`), so the unit can give those opcodes its own meanings if the core can be made to send them.

## 3. Phases

| Phase | What | Gate |
|---|---|---|
| H0 | Before any RTL, the cheap alternatives: an 8 KB I-cache bitstream (`bsg_machine_core_icache_entries_gp` 2048, tag width 11; set in `bsg_replicant/hardware/hardware.mk:300-302`, via `patches/`), `-Os` for koibl's runtime only, and running a runnable stage again without going back through the worker loop | The P4 table again. If the masks come within 3% of the scan, H1–H4 are judged on what they add beyond H0's numbers |
| H1 | The scheduler unit's RTL, and its C model in the x86 runtime (`KOIBL_CPU_HWSCHED=1`). A Verilator testbench of the unit alone runs random operation sequences against the C model | The unit and the model agree on 10^6 random operations, with every operation interleaved; the x86 suite passes on the model under jitter |
| H2 | Into the manycore through `bsg_manycore_hetero_socket` (a new type, for example 1, replacing one tile of each cell). The tile runtime under `-DKOIBL_HWSCHED`. Cosim: one cell, then two | The board set's programs pass in cosim, one cell and across cells. The hot path's size is measured with `layout.sh` |
| H3 | Bitstream (manycore2c with the unit) and the board set, A/B against P4's table and H0's | Reported cycles, utilization (LUTs, FFs, BRAMs) and timing at 40 MHz |
| H4 | The queue counter unit (§5), the same way: model, unit testbench, cosim, bitstream | As H1–H3 |
| H5 | Sleep: a take that finds nothing holds its reply until a bit is set (Q3) | Idle tiles stop polling; no deadlock in cosim with every tile asleep and the host waking one |

## 4. Design: the scheduler unit

### Where it sits

- **A hetero socket type.** `bsg_manycore_hetero_socket.sv` picks a tile's module by `hetero_type_p` (type 0 is `bsg_manycore_proc_vanilla`; types 1–8 are free, defaulting to `bsg_manycore_accel_default`). The unit is a new type at one tile position in each cell. Tiles reach it at that tile's address, as they reach another tile's DMEM. Its registers appear as a small address space.
- **On the network:** `bsg_manycore_endpoint_standard` replies to each request in order, the cycle after it accepts it, and handles only `amoswap` itself ("any atomic op other than amoswap has no effect"). The unit needs atomics with its own meaning and, for H5, replies it holds back. So it is built on the lower-level `bsg_manycore_endpoint`, which passes the whole packet (opcode, source x/y, address, data) and lets the unit send its replies itself.
- **Cost on manycore2c:** one tile of each 2×2 cell (three workers plus the unit). The cell shape that avoids this is Q1.

### State, per cell

| State | Size | Written by |
|---|---|---|
| `ready[N]` | one bit per stage instance: "maybe runnable" | wakes set; a take clears |
| `held[N]` | one bit per instance: a tile is running it | a take sets; a release clears |
| `allow[T][N]` | one bit per tile per instance, from the tile rectangles | tile 0's setup |
| `done`, `n` | stages finished, stages in the cell | release with done; setup |
| counters | takes, empty takes, wakes, re-runs | the unit (replaces `-DKOIBL_READY_STATS`) |

N is the unit's stage capacity (Q2: 256 would be 256 × (2 + T) bits of flip-flops or LUT RAM). The cell's stages are numbered downstream first, as today, so the lowest set bit is the most downstream stage.

### Operations

| Operation | Tile issues | The unit does | Returns |
|---|---|---|---|
| take | load from `TAKE` | j = the lowest bit of `ready & ~held & allow[src]`; clears `ready[j]`, sets `held[j]` | j; −1 when none; −2 once `done == n` |
| release | store `j \| rerun << 16 \| done << 17` to `RELEASE` | clears `held[j]`; `rerun` sets `ready[j]`; `done` counts one more finished stage | — |
| wake | store `lo \| hi << 16` to `WAKE` | sets `ready[lo..hi]` | — |
| setup | stores to `ALLOW`, `N`, `INIT` | writes `allow`, sets every `ready` bit, clears `held` and `done` | — |
| stats | loads from `STAT + k` | — | a counter |

`src` is the request packet's source coordinates; the unit maps it to a tile number in the cell.

### Why it can't lose a wake-up

- **A bit is the claim, as M14's first plan wanted.** The take clears the bit and marks the stage held in one step. No second tile can take a held stage.
- **A wake that lands while a stage is held** sets `ready[j]` and leaves `held[j]` set. At the release the stage becomes takeable again, and it runs once more, possibly for nothing.
- **This drops the software's re-test.** Today's `idle_bit` clears, fences and tests again to catch a wake between the step and the clear, and only the claim's holder clears a bit. Here, a step that made no progress just releases without `rerun`. Any wake since the take has already set the bit.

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

This replaces the worker loop's mask code, the claim and its release, `idle_bit`, `runnable`, `low_bit` and the `mine`/`batched` masks. The wake helpers become one store each (`wake_c` stores a queue's consumer range). By estimate, about 1.5 KB of hot code goes, more than the masks added.

### What stays in software at first

- **Polled stages** (spsc, spill, drain and spmc ports, and `koibl_yield_on`'s waiting word) are tested by idle tiles, as now. A `polled[N]` vector in the unit, which a take returns only when nothing else is ready, is the next step.
- **The crossing rules** (wake when `ready` crosses the consumers' batch, when credits cross a producer's bound) stay in software until the queue unit (§5) sees the counters itself.

## 5. Design sketch: the queue counter unit

The queue counters (credits, tail, ready, head, open) move into the unit, next to the ready bits. The data stays in DRAM slots.

- **reserve(q, n):** takes n credits and returns the ticket t, or −1 when there is no room.
- **commit(q, t, n):** the producer writes slots t to t + n − 1 in DRAM, fences, then commits. `ready` advances over the committed tickets in order.
- **pop(q, k):** returns a head ticket and a count; the consumer reads the slots.
- **free(q, t, n):** returns the credits once the slots are read.
- **The sequence words go away.** They exist only because software can't make reserve, write and publish one step (bringup.md B27). The unit orders every operation on a queue.
- **The wake-ups move into hardware.** The unit sees every crossing (ready reaching the consumers' batch, credits returning past a producer's bound, a close), so it sets the ready bits itself. `commit_wake`, `wake_ready`, `wake_credits`, the `wk_*` fields and the 8-bit bound caches go.
- **The hard part:** commits and frees that arrive out of ticket order (several producers or consumers on one queue). The unit has to hold them until the gap closes, which takes a small per-queue window of pending records (Q4).
- **On the tiles:** `koibl__commit`, `koibl__try_pop`, the pop and emit slow paths and their wake code shrink to a few operations each. Together with the scheduler unit, the hot path should fit in 4 KB with room for the stages' own code.

## 6. Testing

- **The C model** of the unit lives in the x86 runtime (`KOIBL_CPU_HWSCHED=1`), with the same operations, so every koibl test runs on it under jitter. It is also the reference for the RTL.
- **Unit testbench (Verilator).**
  - The unit alone, with a packet driver in place of the mesh: random takes, releases and wakes from several sources, checked against the C model after every reply.
  - Directed cases: a wake while a stage is held, takes when nothing is ready, done counting, and the `allow` filter.
  - bsg_manycore's `testbenches/mesh_example` shows how a packet master and slave are driven.
- **Cosim:** the zynq-parrot manycore cosim (Verilator) with the unit in its socket, one cell, then two (`scripts/hb-multicell.sh`'s flow). The board set's programs run there before a bitstream is built. Runs take about 100 s and 8 GB, so one at a time.
- **Board:** manycore2c with the unit, the board set on both paths: the unit, and the software masks on the same bitstream (the unit's tile then idles).

## 7. Measurements

- The P4 table again, for the unit and for H0's alternatives: switch, yield, g1 (stream and bulk, one cell and across cells), prefix-sum, backends, handles, spill, hostq and hostq_bench, kvg, kvg2.
- Hot path bytes (`layout.sh`) and cycles per step, against P4's 5.9 KB (scan) and 7.0 KB (masks).
- Utilization and timing at 40 MHz: the unit alone, and the whole design against manycore2c's.
- The cost of the lost tile: per-cell throughput with three workers and the unit against four workers on the masks.

## 8. Open questions

- **Q1. The cell shape.** Replacing a tile costs a quarter of a 2×2 cell. The options:
  - a 3×2 pod with five tiles and the unit, if it fits (manycore2c's 8 tiles and 8 vcaches use the 4×2 machine's fit);
  - one unit shared by both cells, at one round trip across the pods for the far cell;
  - the unit on the vcache row instead of a tile position, if the socket allows it.
- **Q2. N, the stages a unit holds.** This is a hardware limit again, after M14 removed the software one. The options are a size big enough for the programs we have (64 or 256), or a fallback to the software masks for a cell that has more.
- **Q3. Held replies (sleep).** The unit holds an idle tile's take until a bit is set. The tile stalls on the load, which is the sleep M14's Q6 wanted. It needs one pending take per tile in the unit, and a way to wake every tile at the end of a run. Does a stalled load stop the tile from taking interrupts or the host's resets?
- **Q4. Out-of-order commits** in the queue unit: how big a window per queue, and what happens when it fills (the producer waits for its reply).
- **Q5. Atomics the core doesn't issue.** Is the unit's use of `amoadd` and `amoor` with new meanings enough, or would `amoand` and min/max from the vanilla core make the operations simpler? Adding them to the core is a change to bsg_manycore's decode (a patch), and it would also give the software masks their `amoand`.
- **Q6. BlackParrot as the host.** BlackParrot's own runtime schedules stages too (`koibl_bp_*`). Does it use the unit, or keep its software path?
- **Q7. Queue limits** (*from user*: "Would the new hardware limit the number of queues we can have?"). The scheduler unit doesn't: it holds stage bits, and each queue's wake-up data (its consumers' range, its batch) stays in the queue's header in DRAM. The queue counter unit does, because its counters live in the unit. M14 removed that limit in software (P0, `KOIBL_MAX_QUEUES`). The options:
  - **A counter cache:** the unit keeps the counters of the queues in use and writes the others back to their DRAM headers, as a vcache does. There is no limit, but misses cost DRAM round trips, and this is the most RTL.
  - **Hybrid:** the unit takes up to Q queues (the hot mpmc queues, chosen by the host's layout), and the rest keep the software protocol. There is no limit, but there are two code paths on the tiles, the I-cache cost H4 is meant to remove.
  - **Size it big:** about 300 bits a queue (five 32-bit counters, the wake data, a small reorder window). 1,024 queues is about 300 Kbit, one UltraRAM (288 Kbit each, 64 on the K26). That is a limit, but well above any program so far; kvg D3 F3 across cells, with the bridges' queues, needs tens.
  - H4 starts with hybrid at a fixed Q, which keeps the software path as the overflow, and measures how many queues programs use.
