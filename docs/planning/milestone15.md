# Milestone 15: koibl's scheduler in RTL

Status: **closed at H3** (2026-12-31, *from user*: design D with work stealing is "the basis for development going forward", and "Don't bother running M15s design"). The bypass (H3b) exists in RTL and cosim only; H4–H6 won't be built. The work goes on in [milestone16.md](milestone16.md). What was done: H0 done (§3.1); H1 (design B, §3.2) and H1c (design C, §3.3) done; H2 (§3.4) done in cosim, one cell and two; H3 (§3.5) bitstream and board set done, the tile's switch costs 4–14% and gets a bypass next (H3b) (formerly docs/planning/hw-scheduler.md). Everything below is *from Claude* unless marked otherwise. Labels are explained in [overview.md](overview.md).

## Contents

- [1. Why](#1-why)
- [2. Decisions this starts from](#2-decisions-this-starts-from)
- [3. Phases](#3-phases)
- [4. Design: the scheduler unit](#4-design-the-scheduler-unit)
- [5. Design sketch: the queue table](#5-design-sketch-the-queue-table)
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

- **A unit beside every tile, with work stealing over ready words in DRAM: design C** (*from user*: "Design C"; §4.0). Each tile's socket holds its vanilla core and a small unit, so no tile position is given up (Q1). Every stage has a home tile, and its ready bit lives in that tile's home word in DRAM. The unit runs the take protocol itself, with atomics on those words: its home word first, then, when that is empty, another tile's (a steal). It keeps no stage state of its own.
  - **This supersedes the pinned design.** The user first chose pinning (option 1: "I like option 1, and I think it is a fine tradeoff"), then asked for unpinned execution ("How could we design the scheduler to support unpinned execution of stages? Can the schedulers store their stage data in DRAM and access it with atomics somehow?").
  - **H0 measured what pinning costs** (§3.1): kvg 0–13%, and up to 1.6× on programs with few or uneven stages.
  - **The pinned unit H1 built** (ready bits in the unit's own SRAM, §3.2) stays as design B: home units with stealing by requests between units. It is the fallback if takes over DRAM show contention or latency in cosim.
- **`amoand` in the vcaches, issued by the units only.** `bsg_manycore_tile_vcache.sv:53` builds the vcaches with `vcache_amo_support_p` = swap, or, add. `bsg_cache` implements and, xor and min/max too. A patch (in `patches/`) adds `e_cache_amo_and`, so a unit can take and clear a bit in one atomic. The vanilla core stays unchanged and still issues only `amoswap`, `amoor` and `amoadd`; only the units issue `amoand`. (M14's `amoand.w` hang may have been the vcache refusing it as much as the core.)
- **The tile I-cache stays 4 KB** (*from user*: "I don't want to increase I-cache size"). The gains have to come from less code on the step path. An 8 KB I-cache bitstream was planned for H0 and dropped before it was built.
- **The scheduler unit first, the queue unit second.** The scheduler unit is bit vectors and a priority encoder, the simplest RTL here, and it removes the code that P4 showed is costly. The queue counter unit (§5) is harder (ordering, reorder windows), and it waits for the scheduler unit's numbers.
- **Queue data stays in DRAM, and the number of queues stays unlimited.** Only state and counters move into RTL. Each tile's unit holds the counters of the queues it owns, up to a fixed number (*from user*: "Also, you can limit the number of queues per tile to something reasonable"; Q7): 32 to start. A program may have any number of queues, but at most 32 owned by one tile, and the host refuses a placement with more, as it refuses others. That replaces the counter cache chosen first (*from user*: "I think a counter cache is the way to go"). With a fixed table there are no misses, no evictions and no write-backs during a run. Bulk mode's queues hold 14k items, and on-chip memory can't hold them. On-chip queues, where a push is a store and a pop is a load, are not planned.
- **The software path stays.** koibl runs on x86, with BlackParrot as the host, and on bitstreams without the unit. The unit is a build option, `-DKOIBL_HWSCHED`, as `-DKOIBL_READY` was. The x86 runtime gets a C model of the unit, so the protocol runs under the random interleavings of `scripts/koibl-cpu-test.sh`.
- **Simulation is allowed for this work** (*from user*). The unit is tested alone in Verilator, then inside a one-cell and a two-cell manycore in the zynq-parrot cosim, before any bitstream (§6). Board runs stay the final check.
- **No edits inside zynq-parrot or its submodules.** The unit's RTL lives in this repo (for example `rtl/koibl_sched/`). The hetero socket entry and the machine changes go in `patches/`, as the other upstream changes do.
- **No new core instructions.** Tiles talk to their unit with the loads and stores they already issue. The units issue atomics, `amoand` included, to the vcaches.

## 3. Phases

| Phase | What | Gate |
|---|---|---|
| H0 | Before any RTL, on today's software: what pinning costs, with every instance pinned to one tile through 1×1 tile rectangles (M14), against the same programs unpinned. And the cheap alternatives in software: `-Os` for koibl's runtime only, and running a runnable stage again without going back through the worker loop | The P4 table again, pinned and unpinned. If the masks come within 3% of the scan, H1–H4 are judged on what they add beyond H0's numbers |
| H1 | The scheduler unit's RTL, and its C model in the x86 runtime (`KOIBL_CPU_HWSCHED=1`). A Verilator testbench of the unit alone runs random operation sequences against the C model | Done for design B (§3.2), the unit with its own ready bits: the fallback |
| H1c | Design C (§4.0): the C model first, as real lock-free code over home words in memory in the x86 runtime (`__atomic_fetch_and`, `_or`, `_add`), with stealing and the running words, under jitter. Then the unit's RTL as a protocol engine with an outgoing request port, and a testbench whose memory model does the vcache's atomics (and, or, add, swap) with random latency, several units at once | The x86 suite passes on the model with stealing under jitter, and the stats show steals; the testbench runs 10^6 operations over 2 and 4 units against the model with no stage run twice at once and no wake lost; synthesis for size |
| H2 | Into the manycore through `bsg_manycore_hetero_socket`: a new type (for example 1) that holds the vanilla core and its unit, in every tile position. The vcache `amoand` patch. The host's placement pass gives each stage a home (H0's `KOIBL_PIN` rule), not a pin. The tile runtime under `-DKOIBL_HWSCHED`. Cosim: one cell, then two | The board set's programs pass in cosim, one cell and across cells. The hot path's size is measured with `layout.sh` |
| H3 | Bitstream (manycore2c with the unit) and the board set, A/B against P4's table and H0's | Reported cycles, utilization (LUTs, FFs, BRAMs) and timing at 40 MHz |
| H4 | The queue table (§5), the same way: model, unit testbench, cosim, bitstream | As H1–H3, plus the host refusing a placement with more than 32 queues on one tile |
| H5 | Sleep: a take that finds nothing holds its reply until a bit is set (Q3) | Idle tiles stop polling; no deadlock in cosim with every tile asleep and the host waking one |
| H6 | The whole scheduler (§5.1): runnability, reservations at the take, the io block written into the tile's DMEM, emits straight to the slots | As H1–H3; the tiles' hot runtime under 1 KB |

### 3.1 H0: what was measured (2026-12-30)

The board set on manycore2c (`logs/h0-set-*.txt`, against P5's `logs/m14-p5-set2.txt`) and kvg on shapes-16-256 (`logs/h0-kvg.txt`). Ratios are cycles against the same build unpinned (above 1 is slower). The default build reproduces P5 within 1.5% (switch 0.97, the rest 0.99–1.02).

- **Pinning** (`KOIBL_PIN=1`, koibl.h: every instance on one tile, §4's rule: instance i on tile i mod the rectangle's tiles, single-instance stages and bridges on the least-loaded tile, after the protos):
  - **kvg costs 0–13%.** D4 F4 1.027 (one cell) and 1.009 (across cells); D4 F2 1.013; D2 F2 1.050; D2 F4 1.129. kvg2 G4 F4 1.000, G2 F4 1.037, G1 F4 1.063, G3 F3 1.009, G4 F2 1.018.
  - **M14's 58.0M was a different layout.** `KVG_CONFIGS=8` puts all the draws on tile column 0 and the fines on the rest (whole protos on half a cell each). Run again here: D4 F4 58.2M against 32.9M unpinned (1.77×). That measured the imbalance between the two protos, not per-instance pinning.
  - **The board set:** switch, handles, spill, prefix-sum, hostq and g1 bulk within 1%. Losses where the stages are few or uneven against the tiles: backends 1.53–1.60, kvg2 across cells (G2 F3) 1.55, yield w=2/3 1.30–1.33, g1 stream w=4 1.21 (but w=2/3 0.94–0.95), g1 across cells 1.07.
  - **Where it loses:** the rule counts instances, not work, and every proto starts at tile 0. When a proto has fewer instances than tiles, the low tiles get one of each and the last tile little: kvg2 G2 F3 across cells puts both F3 protos on tiles 0–2 of the fines' cell, and kvg D2 F4 gives tiles 0 and 1 a draw and a fine each, tiles 2 and 3 a fine only.
- **`-Os` for the runtime only** (`-DKOIBL_RT_OS`): the hot code goes from 5,664 to 5,252 B, but nearly everything is slower: g1 stream 1.12–1.19, g1 bulk 1.13–1.16, backends 1.29–1.33, spill 1.14, handles across cells 1.16, yield 1.03–1.11. Only switch gains (0.75). Dropped.
- **Running a runnable stage again** without going back through the worker loop (`-DKOIBL_RERUN`, up to 16 steps while nothing more downstream on that tile is ready, 144 B more code): handles across cells 0.77 and handles 0.95, but switch 1.25 and g1 stream 1.04–1.06; the rest within 3%. Kept as an option, off.
- **The gate:** the masks don't come within 3% of the scan with either alternative, so H1–H4 are judged against P5's table, and pinning's own cost (above) is subtracted when they are.

### 3.2 H1: the unit, its model and its testbench (design B, 2026-12-30)

This is design B, the pinned unit with its own ready bits, built before the user chose design C (§2, §4.0). It stays as the fallback.


- **RTL:** `rtl/koibl_sched/koibl_sched_unit.sv`, `stages_p` ready bits (default 64, a multiple of 32 up to 512), one request a cycle on a plain valid/ready port, each answered by one reply in order (H2 puts a `bsg_manycore_endpoint` in front). Word addresses: TAKE 0, RELEASE 1, WAKE (`lo | hi << 16`) 2, SETUP (n) 3, STAT 4–7 (takes, empty takes, wakes, reruns), DONE 8, N 9, WAKE_BITS 32+w (`|=` a 32-bit word of bits), READY 64+w. Bits at or above n are never set; a release's rerun counts only for j < n.
- **The C model:** `koibl_hw_op` in koibl.h, the reference for the RTL.
- **The x86 runtime on the model** (`KOIBL_CPU_HWSCHED=2` since H1c, first `=1`; with the masks on): one unit per tile of the 2×2 cell under a mutex, every stage pinned (`koibl__pin`, as `KOIBL_PIN=1`), the masks' wake lists turned into WAKE_BITS stores. A worker takes from its tiles' units, steps, and releases with rerun when the step made progress or the stage can run by its own state, and with done once it finishes. With more threads than tiles, several share a unit, and the claim keeps them off one stage. `KOIBL_CPU_READY=2` prints each unit's counters.
- **Testbench** (`rtl/koibl_sched/tb`, `make [STAGES=n] [OPS=n]`): directed cases, then random operations with random gaps and back-pressure on the reply, every reply checked against the model. 10^6 operations pass at 32 and 64 stages, 3×10^5 at 512. Three mutations (a take that leaves a bit set, a wake range one short, done counted only with rerun) each fail it.
- **Synthesis alone** (`rtl/koibl_sched/synth.sh`, out of context on the KV260's part): 64 stages 734 LUTs and 248 FFs, 32 stages 424 and 215, with 22.8 ns of slack at 40 MHz. Eight units of 64 are about 5.9k LUTs, at the low end of §4's estimate.
- **The x86 suite on the model under jitter** passes every test (`KOIBL_CPU_HWSCHED=2 SEEDS=2 scripts/koibl-cpu-test.sh`, then `=1`: `logs/h1-cpu-hwsched.txt`; bringup.md B42).

### 3.3 H1c: design C, in the x86 runtime and in RTL (2026-12-30)

- **The x86 runtime** (`KOIBL_CPU_HWSCHED=1`, koibl.h's `hwc_take`, `hwc_release`, `worker_hwc`): §4.0's protocol as lock-free code with `__atomic_fetch_and`, `_or` and `_add`. Homes come from H0's placement rule (`koibl__pin`); `allow` from each stage's own tile rectangle, so a thief takes only what M14's rectangles let it. There is no claim word: a per-stage running count fails the run (error −3, "a stage ran on two tiles at once") if two tiles ever step one stage. Under jitter a worker yields between the claim and the mark now and then, to widen that window. `KOIBL_CPU_READY=2` prints takes, steals, lost claims, give-backs and empty takes.
  - **The x86 suite passes on it** under jitter (`KOIBL_CPU_HWSCHED=1 SEEDS=2 scripts/koibl-cpu-test.sh`, `logs/h1c-cpu-hwsched.txt`), every one of the 27 tests.
  - **The stats show stealing:** g1_koibl at 4 threads: 8–54% of takes are steals, depending on the phase. At 8 threads under jitter, 3–5% of takes lose a claim to another tile and about 1% give a bit back (the stage ran elsewhere).
  - **The checks catch the faults they are for.** Without the running bit's test (no give-back) a stage runs on two tiles at once on every seed tried. With a release that clears the ready bit, wakes are lost and the watchdog reports a deadlock.
- **The unit's RTL** (`rtl/koibl_sched/koibl_sched_c.sv`): a state machine with the tile's take, release and wake port and an outgoing memory port (load, store, amoor, amoand, amoadd, one request outstanding). It has no stage state; its registers are the home words' base and stride, W (words per tile), its allow row, the summary and done addresses, n, its tile and the tile count. A take is: the done count; per home word, loads of ready, running and allow; amoand to claim, amoor to mark running (and amoor twice to give back); then the summary cleared, home looked at again, the summary loaded, and the steal. That is 5 memory operations for a take at home, about 80 cycles at 16 each.
- **Its testbench** (`rtl/koibl_sched/tb/tb_c.cpp`, `make runc TILES=2|4`):
  - *exact:* 10^5 operations one at a time across the cell, each reply and the whole memory after it compared with a C++ reference of the protocol;
  - *concurrent:* 9×10^5 operations over 2 and 4 units at once, in rounds with fresh random layouts (1–64 stages per tile, random allow), the memory applying each request 1–24 cycles later, with back-pressure. Checks: no stage is taken while a tile holds it; takes are allowed; every claim a unit wins ends in its reply or its give-back; after a drain nothing is ready or running.
  - Both pass on two seeds. Three mutations (no give-back; no running check; a release that always sets the ready bit) each fail it.
- **Synthesis alone:** 1,173 LUTs and 533 FFs (16 tiles' worth of index arithmetic), with 19.0 ns of slack at 40 MHz. That is 1.6× design B's 64-stage unit, with no stage limit.
- **Q13, from the code:** `bsg_cache` already does `amoand` (its ALU, `bsg_cache.sv:715`) and returns the old value, as for `amoor`. Two things stop it today:
  - `bsg_manycore_link_to_cache.sv` decodes only swap, or and add, both for the cache opcode (lines 310–320) and the return type (line 164). An `e_remote_amoand` packet would get a wrong opcode and a credit return.
  - `bsg_manycore_tile_vcache_array.sv` doesn't pass `vcache_amo_support_p` down, so the default at `bsg_manycore_tile_vcache.sv:53` has to change.

  The patch is those two files: `patches/zynq-parrot/import/bsg_manycore/0001-vcache-amoand.patch` (now commit `a25a7e05` in the bsg_manycore fork).
- **Q13, in cosim** (`tests/multicell/amoand`, `scripts/hb-multicell.sh run amoand pod_X1Y1_ruche_X4Y2_hbm_one_pseudo_channel`, about 30 s): the host sends the vcache `e_remote_amoor`, `_amoadd` and `_amoand` packets on DRAM words, as the unit will.
  - **Without the patch,** amoor and amoadd are right, and amoand stops the simulation: `bsg_manycore_link_to_cache.sv:350: [BSG_ERROR] Invalid packet op: 0111`. M14's hang was probably this as much as the core.
  - **With it,** amoand returns the old value and leaves old & data, including a claim lost on a clear bit (`logs/q13-amoand-*.txt`).
  - The patch changes only the vcache side; the core still can't issue `amoand`. (The 2×2 mesh machine doesn't build in this flow: Verilator stops on ruche-row width warnings. The 4×2 ruche pod does.)

### 3.4 H2: the unit in every tile, in cosim (2026-12-31)

- **The tile** (`rtl/koibl_sched/koibl_tile.sv`, hetero type 9): the stock `bsg_manycore_proc_vanilla` (unchanged), a `bsg_manycore_endpoint_standard` for the unit, `koibl_sched_c`, and a link switch between the router's P port, the core's link and the unit's endpoint. The switch:
  - sends requests to tile EPA words 0x2000–0x20ff to the unit, whether they come from the router (another tile's WAKE, or the host) or from this tile's own core (its takes and releases never leave the tile);
  - sends the unit's DRAM loads and atomics out with reg_id 31, and routes int_wb responses with reg_id 31 back to the unit while it has one outstanding. A core load or atomic into x31 waits while the unit has a request out, and the unit waits while the core has one, so only one side ever expects such a response;
  - gives the core the credit protocol a vanilla router's P port gives it (3-element FIFOs, a credit a cycle after each dequeue), while the router, for a non-zero hetero type, has a plain valid/ready P port with 2-element FIFOs. Every input goes through a FIFO, so no valid depends on a ready.

  `rtl/koibl_sched/bsg_manycore_hetero_socket.sv` is the stock socket plus type 9, and `lint-tile.sh` lints it all with the manycore's own file list (clean). The unit's addresses are DRAM EVAs >> 2, turned into NPAs with `bsg_manycore_eva_to_npa`.
- **The machines** (`patches/replicant/0005`, `0006`): `pod_X1Y1_ruche_X4Y2_hbm_one_pseudo_channel_koibl` (one cell) and `pod_X2Y1_ruche_X4Y2_hbm_koibl` (two) set `BSG_MACHINE_HETERO_TYPE_VEC = default:9` and `KOIBL_TILE_RTL`, and `hardware.mk` then swaps in our socket and adds the unit's files. They need the vcache `amoand` patch (Q13) applied.
- **The unit alone, on 8 tiles** (`tests/multicell/hwsched`, about 35 s): every tile configures its unit, then takes, "runs" and releases 40 stages 4 times each, half the re-arms by a rerun release and half by a WAKE stored to the next tile's unit over the network. The kernel checks with an amoadd (into x31, the register the units' responses use) that no other tile holds a stage it holds. All 160 takes come out right, with claims lost and a steal among them, and the home words end clear.
- **The runtime** (`-DKOIBL_HWSCHED`, koibl.h): the worker loop is a TAKE load from the tile's own unit, the step, a fence, and a RELEASE store, with rerun set when `idle_bit` would have kept the bit (a yield, or the stage still runnable). -2 from the unit ends the run. `idle_bit`, the claim word and the scan's mask code are gone from the step path. Wake-ups stay in software, as amoors on the ready words, plus one on the summary bit.
  - **Homes are the mask words, for now:** home v is ready word v of the control block. Its running word takes line v's word 2, and the waiting mask moves to word 5. The summary is line 0's word 6, and allow[v] is the tile's existing `mymask[v]` (its tile rectangles). So `wake_j` and `wake_r` stay one amoor per word, and the host needed no change. The cost is that a cell of up to 32 stages has one home, which every tile takes from. Homes by placement (H0's rule, so a tile's own stages are its home) need either stages renumbered by home tile or a slot↔stage table on each tile, and `wake_r`'s ranges would then span homes. That comes next, measured against this.
- **Cosim, one cell** (`scripts/hb-cosim-set.sh`, `KOIBL_SET_ARGS=-DKOIBL_HWSCHED`, `logs/h2-cosim-hwsched-1cell.txt`, `-prefix.txt`, `logs/h2-g1-hwsched-*.txt`): switch, yield, g1_koibl (N_IDS=256, every phase), prefix-sum, backends, handles and spill all pass.
- **Cosim, two cells** (`pod_X2Y1_ruche_X4Y2_hbm_koibl`, `logs/h2-cosim-hwsched-2cell.txt`): protos (every case, including 71 stages in one cell, so three homes with stealing between them), g1-spread and handles-spread pass.
- **The hot runtime** (yield, `size -A` on `koibl_worker.o`'s `.text.koibl_hot.*`): 6,040 B without `-DKOIBL_HWSCHED`, 5,740 B with it. The worker is 96 B smaller, and section 14 is 204 B smaller with `idle_bit` gone, even after the summary amoor was added to the wakes.
- **The unit, made leaner after the first runs** (`koibl_sched_c.sv`, tb_c passes at 2 and 4 units):
  - the done count is loaded only when a take finds nothing;
  - allow[v][0] is kept after its first load, until the next configuration store (allow rows don't change during a run). A mutation that never clears it fails tb_c at once;
  - a rerun release or a give-back at the tile's own home sets no summary bit. The tile looks at its own home first on every take and may run the stage, so only thieves read the bit for it. tb_c can't show this one (every home tile is allowed its own stages), so it rests on that argument. The x86 model does the same, and the suite passes on it (`logs/h2-cpu-hwsched.txt`).

  A take at home goes from 6 memory operations to 4, and a rerun from 3 to 2. The cycles below are from the first version; the board set (H3) is on the second.
- **Cycles:** see §3.4.1. Before reset, the switch's registers hold Verilator's random start values, and the unit endpoints' credit counters print "counter overflow" once at time 3330. It is harmless: `bsg_counter_up_down` checks `reset_i === 0`, and reset is not yet high then.

### 3.4.1 H2 cycles in cosim, first version of the unit

Same programs, same machines, stock tiles (A) against koibl_tiles with `-DKOIBL_HWSCHED` (B); `logs/h2-cosim-{base,hwsched}-*.txt`, `logs/h2-g1-*.txt`. Cosim's DRAM is HBM2 through dramsim3, not the KV260's, so these are a direction, not H3's numbers.

| Program | A | B | B/A |
|---|---|---|---|
| switch, cycles per switch | 974 | 912 | 0.94 |
| yield w=1 / w=2 / w=3 / w=4 | 3.01M / 2.11M / 2.03M / 2.03M | 2.51M / 1.52M / 1.53M / 1.53M | 0.83 / 0.72 / 0.75 / 0.75 |
| g1 stream w=1 / 2 / 3 / 4, cycles/item (N_IDS=256) | 612 / 338 / 235 / 199 | 648 / 346 / 222 / 191 | 1.06 / 1.02 / 0.94 / 0.96 |
| prefix-sum | 12.93M | 11.72M | 0.91 |
| backends, hb default / reused | 640k / 648k | 555k / 547k | 0.87 / 0.84 |
| handles | 1.659M | 1.778M | 1.07 |
| spill (SPILL_N=1000) | 1.202M | 1.361M | 1.13 |
| g1-spread stream w=4, two cells | 202 | 213 | 1.06 |
| handles-spread, two cells | 956k | 1,024k | 1.07 |

Where a tile mostly switches between a few stages (switch, yield, backends, prefix-sum), the unit wins 6–28%: the step path is shorter and there is no claim word. Where steps are short and many tiles chase the same stages (handles, spill, g1 at w=1), it loses 6–13%. Each take there is a chain of dependent DRAM operations (about 16 cycles each), and the next TAKE also waits behind the previous release's atomics. The second version's cuts are aimed at those.

### 3.5 H3: the bitstream and the board set (2026-12-31)

- **The bitstream** (`manycore2ck`: manycore2c with koibl_tiles, `board/kv260/machines/pod_X2Y1_mesh_X2Y2_hbm_one_pseudo_channel_koibl`, `scripts/hb-fpga.sh`):
  - **Every tile's type comes from a copy of the array.** zynq-parrot's top can't set the tiles' hetero types: upstream hides `hetero_type_vec_p` from synthesis (`ifndef SYNTHESIS` in pod_mesh_array, pod_mesh_row and pod_mesh), so on the FPGA every tile takes `bsg_manycore_tile_compute_array_mesh`'s default. `rtl/koibl_sched/bsg_manycore_tile_compute_array_mesh.sv` is a copy whose default is type 9. `patches/zynq-parrot/0008` swaps it in, with our socket and the unit's files, when `KOIBL_TILE_RTL` is set. hb-fpga.sh sets it for a `_koibl` machine. Vivado's flow doesn't pass the Makefile's DEFINES on as Verilog defines, so a define can't do it.
  - **Vivado's memory:** stock manycore2c's synthesis peaks at 15.5 GB. With koibl_tiles it reached 18.9 GB, plus four parallel-synthesis helpers of 2.6 GB each, more than this host's 30 GB of RAM and 8 GB of swap. `set_param general.maxThreads 1` and `synth.maxThreads 1`, in a `Vivado_init.tcl` kept only for the build, remove the helpers. `THREADS=4` doesn't. The build then takes 51 minutes.
  - **Utilization and timing** (placed and routed, 40 MHz):

    | | manycore2c | manycore2ck | added |
    |---|---|---|---|
    | CLB LUTs | 78,277 (66.8%) | 93,310 (79.7%) | 15,033, about 1.9k per tile |
    | CLB registers | 24,684 | 29,628 | 4,944 |
    | LUT as memory | 8,614 | 11,144 | 2,530 (the switch's FIFOs) |
    | CLBs used | 88.3% | 97.5% | |
    | BRAM tiles, DSPs | 44, 16 | 44, 16 | 0 |
    | WNS | +12.05 ns | +11.94 ns | |

    Timing has 12 ns of slack in a 25 ns period, but CLBs are 97.5% used. A unit with a queue table (H4) won't fit beside 8 tiles as it is. It would need a smaller unit, fewer tiles, or a part with more fabric.
- **The board set** (`scripts/koibl-board-set.sh`, all 15 programs): it passes on both firmwares, with and without `-DKOIBL_HWSCHED`. A is stock manycore2c with the software scheduler (`logs/h3-set-base.txt`), K is manycore2ck with the software scheduler (`logs/h3-set-ck-sw.txt`), and H is manycore2ck with the unit (`logs/h3-set-hwsched.txt`). Cycles are tile cycles, so lower is better:

  | Program | A | K | H | K/A | H/K | H/A |
  |---|---|---|---|---|---|---|
  | switch, cycles per switch | 702 | 747 | 642 | 1.06 | 0.86 | 0.91 |
  | yield w=1 | 2.125M | 2.257M | 2.223M | 1.06 | 0.98 | 1.05 |
  | yield w=4 | 1.111M | 1.179M | 1.171M | 1.06 | 0.99 | 1.05 |
  | g1 stream w=1, cycles/item | 438.89 | 468.89 | 486.31 | 1.07 | 1.04 | 1.11 |
  | g1 stream w=4 | 116.73 | 125.58 | 128.39 | 1.08 | 1.02 | 1.10 |
  | g1 bulk w=4 | 285.43 | 291.50 | 291.64 | 1.02 | 1.00 | 1.02 |
  | prefix-sum | 6.851M | 6.845M | 6.838M | 1.00 | 1.00 | 1.00 |
  | backends, hb default | 0.456M | 0.522M | 0.508M | 1.14 | 0.97 | 1.11 |
  | handles | 1.279M | 1.335M | 1.490M | 1.04 | 1.12 | 1.16 |
  | spill | 4.703M | 5.383M | 6.035M | 1.14 | 1.12 | 1.28 |
  | hostq_bench stream w=4 | 536.78 | 533.92 | 534.54 | 0.99 | 1.00 | 1.00 |
  | g1-spread stream w=4 | 124.86 | 135.42 | 147.43 | 1.08 | 1.09 | 1.18 |
  | hostq-spread w=4 | 8.167M | 8.167M | 8.185M | 1.00 | 1.00 | 1.00 |
  | handles-spread | 3.037M | 3.300M | 3.165M | 1.09 | 0.96 | 1.04 |
  | kvg-spread | 30.687M | 32.777M | 32.842M | 1.07 | 1.00 | 1.07 |
  | kvg2-spread | 16.067M | 16.971M | 19.857M | 1.06 | 1.17 | 1.24 |
  | kvg2-order-spread | 17.739M | 18.965M | 19.104M | 1.07 | 1.01 | 1.08 |

- **What it shows:**
  - **The tile itself costs 4–14% (K/A)** on everything that waits on memory. prefix-sum and the host-bound programs are flat. Every packet the core sends or gets passes through one of the switch's FIFOs, so a remote load's round trip is 2 cycles longer than on a stock tile. That is pure overhead, and it comes first: the core's traffic needs a path past the FIFOs (H3b).
  - **The unit itself (H/K)** wins where a tile switches among a few stages (switch 0.86, backends 0.97, handles-spread 0.96). It is level on yield, g1 bulk and kvg, and loses where steps are short and tiles contend (handles and spill 1.12, g1-spread 1.09, kvg2-spread 1.17). In those, every take is a chain of dependent DRAM atomics, about 4 at home, and in this version every stage of a cell has the same home. The summary bit and placement by home (H2b) are aimed there.
  - **H3b, the bypass (RTL and cosim only, 2026-12-31):** every switch FIFO in `koibl_tile.sv` is now a `koibl_tile_bypass_fifo`. A packet that finds its FIFO empty goes on in the cycle it arrives. Readiness and credits still come from the FIFO's own state, so no valid depends on a ready, and lint is clean. In cosim on koibl_tiles without `-DKOIBL_HWSCHED` (`logs/h3b-cosim-ck-sw.txt`), switch takes 974 cycles per switch and g1 stream 612 / 332 / 237 / 201 cycles/item at w=1–4, the same as stock tiles' 974 and 612 / 338 / 235 / 199 (§3.4.1). So the tile's overhead is gone in cosim. With the unit, switch takes 830, 0.85 of stock (`logs/h3b-cosim-hwsched.txt`; its g1, handles and spill runs were cut off and not rerun). `tests/multicell/hwsched` passes (`logs/h3b-hwsched.txt`). **Not done:** the bitstream with the bypass and its board set. The R19 thread takes over from here (design D is the chosen basis).
  - **Cosim got the direction right** (§3.4.1) for switch, yield, prefix-sum and backends. It was more optimistic for the unit than the board is, because cosim's DRAM latency differs.

## 4. Design: the scheduler unit

### 4.0 Design C, as chosen: stealing over home words in DRAM

*From user*: "Design C". §4.0 describes the chosen design. The subsections after it (placement, state, operations, from "Where it sits" on) describe the per-tile unit with its own ready bits. That is design B, the fallback, and H1 built it (§3.2). Where they differ, §4.0 holds.

**The state, all in DRAM.** The host lays it out per cell, and tile 0's setup initializes it:

| Word | Per | What |
|---|---|---|
| `home_ready[t][w]` | tile t, word w | bit b: home stage 32w + b of tile t is maybe runnable |
| `home_run[t][w]` | tile t, word w | bit b: a tile is running that stage |
| `allow[thief][t][w]` | pair of tiles | bit b: the thief may run that stage (its tile rectangle) |
| `summary` | cell | bit t: tile t's home words may hold ready work (a hint) |
| `done_count` | cell | as today |

- **Spread over banks.** Each tile's ready and running words share one 32-byte line of their own, and the host spreads the tiles' lines over different vcache banks, so a tile's takes from its own words don't contend with the others'.
- **No stage limit.** A tile's home stages take as many words as they need, so there is no N per unit (Q2 goes away).

**A take**, the tile's one load from its unit:

1. **Home first.** Load `home_ready[me][w]` and `home_run[me][w]` together. A candidate is a bit that is ready and not running, lowest first, so downstream first.
2. **Claim:** `amoand(&home_ready[me][w], ~bit)`. If the old value doesn't hold the bit, another tile took it: try the next candidate.
3. **Mark it running:** `amoor(&home_run[me][w], bit)`. If the old value already holds the bit, the stage is running on another tile. A wake set its ready bit during that run. Give the bit back with `amoor(&home_ready[me][w], bit)` and try the next candidate.
4. **Steal.** If the home words have nothing, load `summary`, and from the tiles after this one, in turn, take from tile v's words the same way. The candidates are masked with `allow[me][v]`, so the tile rectangles still hold.
5. **Reply** with the stage's number, its home and bit, which the tile maps to the stage's descriptor in DRAM. Reply −1 when there is nothing, and −2 once `done_count` reaches the cell's stage count.

It costs about three dependent round trips at home, about 50 cycles, and a few more for a steal. Steps cost thousands of cycles. What P4 showed is costly is code on the tile, and that leaves the tile either way.

**A release**, the tile's one store:

- **rerun:** `amoor(&home_ready[h][w], bit)`, and `amoor(&summary, 1 << h)`.
- **Then always** `amoand(&home_run[h][w], ~bit)`.
- **done:** `amoadd(done_count, 1)`.

**A wake** (from a commit, a pop, a close, the queue table or a host) is `amoor` on the stage's home ready word and on `summary`. Wakes go to the home, wherever the stage last ran.

**Why no stage runs twice and no wake is lost**

- **The claim:**
  - Only an `amoand` that clears a set bit wins a stage.
  - Only the winner of the running bit runs it; one that finds the running bit set gives the ready bit back.
  - So at most one tile runs a stage at a time.
- **No wake is lost:**
  - A wake during a run sets the ready bit.
  - The bit stays set through the run's release, because a release only clears the running bit, and the stage is taken again.
  - A thief that grabs that bit while the stage still runs puts it back. That costs a spurious claim, never a lost bit.
- **The summary word is only a hint.** A tile always looks at its own home words first, so work is never lost through a stale summary bit, only a steal is delayed. A unit clears its summary bit when it finds its home words empty, then looks again and sets the bit back if they no longer are: the clear-then-test of M14's `idle_bit`, now in hardware.

**Affinity.** A stage runs on its home tile while that tile has the time, so its code stays in that tile's I-cache. It moves only when another tile is idle. Placement chooses homes (H0's `KOIBL_PIN` rule to start, by cost later: Q11). A bad home only costs some steals.

**The queue table (§5) is unchanged.** Each queue's counters live in its owner unit's table, the consumer's home tile, and whichever tile runs a producer or consumer sends that unit its operations. The table's crossings wake through `amoor`s on home words, as above.

**The unit's RTL** is a small state machine with a request port to the network (atomics and loads to the vcaches) and its tile's take and release port. Its registers hold its home words' base, the summary's and `done_count`'s addresses, the word count and the tile count. It has no stage SRAM.

**The software path** can run the same protocol. The x86 model uses real atomics (`__atomic_fetch_and`). Tiles without the unit keep the M14 masks, because the core has no `amoand`.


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

This replaces the worker loop's mask code, the claim and its release, `idle_bit`, `runnable`, `low_bit` and the `mine`/`batched` masks. The wake helpers become one store each (`wake_c` stores a queue's consumer range). Measured (§4.1): about 580 B of the step path goes. That is less than the masks added (920 B), because the wake rules on commit and pop stay in software until the queue table.

### 4.1 What it saves, measured

These are size mocks, not working code. On the P4 header (94403b3), each unit operation is replaced by one load or store to a fixed address, in the callers koibl has today. They are built for yield with `-DKOIBL_READY` and measured with `nm`. The tile runtime's hot code is everything from `koibl__coro_switch` up to the program's own stages. The step path leaves out `worker_init` (once a run, inlined in the worker today, and gone in P5) and `runnable` (only `poll` calls it, which is cold).

| Build | Hot runtime | Step path | Against the masks |
|---|---|---|---|
| Scan | 4,800 B | 4,424 B | −920 B |
| Masks (P4) | 5,680 B | 5,344 B | — |
| Scheduler unit | 5,288 B | 4,760 B | −584 B |
| Scheduler unit and queue table | 4,440 B | about 3,700 B | about −1,650 B |

- **The scheduler unit alone:** the worker loop goes from 624 B to 352 B, and `idle_bit` (164 B) and `runnable` (148 B) leave the path.
- **The queue table:** `koibl__commit` goes from 640 B to 288 B and `koibl__try_pop` from 820 B to 392 B. `commit_wake` (172 B), `wake_c` and most of `give_back` go too. The mock still links those three, so the table's step path takes them off by hand.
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

## 5. Design sketch: the queue table

The queue counters (credits, tail, ready, head, open) move into the unit, next to the ready bits, as a table of the queues its tile owns: 32 entries to start (*from user*: "Also, you can limit the number of queues per tile to something reasonable"). The data stays in DRAM slots. A program's queues are still unlimited; only those owned by one tile are bounded.

### Operations

Tiles name a queue by its owner tile's queue number i (0 to 31) and send to the owner's unit, in the request's address (`OP_BASE + op << k | i`), since a load carries no data and a queue's DRAM address doesn't fit beside the operation. The unit finds the queue's header through a table of header addresses (the descriptor's queue array), at setup only: the table's index is the owner tile's queue number.

- **reserve(i, n):** takes n credits and returns the ticket t, or −1 when there is no room.
- **commit(i, t, n):** the producer writes slots t to t + n − 1 in DRAM, fences, then commits. `ready` advances over the committed tickets in order.
- **pop(i, k):** returns a head ticket and a count, packed in one word; the consumer reads the slots.
- **free(i, t, n):** returns the credits once the slots are read.
- **close(i):** one producer fewer (`open`); at zero, the consumers wake.
- **flush:** at a run's end (or when the host asks) the unit writes every dirty entry back to its header, so the host's reads (`hwm`, the counters after a run) see the same values as today.
- **The sequence words go away.** They exist only because software can't make reserve, write and publish one step (bringup.md B27). The unit orders every operation on a queue.
- **The wake-ups move into hardware.** The unit sees every crossing (ready reaching the consumers' batch, credits returning past a producer's bound, a close), so it sets the ready bits itself. `commit_wake`, `wake_ready`, `wake_credits`, the `wk_*` fields and the 8-bit bound caches go. The wake data (the consumers' and producers' stage ranges, the batch, the bounds) is part of the table entry.

### The table

- **An entry** is one queue: the five counters, the wake data and the reorder window (below), about 300 bits. 32 entries are about 10 Kbit, one 36 Kbit block RAM per tile, with room to grow to 64 or more if programs need it.
- **Setup** fills the table from each queue's header in DRAM before a run. A **flush** writes the counters back after it, so the host still reads `hwm` and the counters as today. During a run the table is the only copy, so a queue costs no DRAM round trip and there are no misses.
- **The limit:** the host's placement counts the queues each tile owns, and `koibl_run` refuses a graph with more than 32 on one tile, with a message naming the tile. Spreading the consumers over more tiles is the way around it.
- **Each queue has one owner:** the unit of its consumer's tile, or of its first consumer instance's tile when there are several. Producers, on other tiles or in another cell, send their operations to that unit. A crossing wakes the owner's own stages directly, and other tiles' stages (the producers, other consumers) with a wake packet to their units. So a unit sends requests too, through the shared link (Q9).

### The hard part: order

Commits and frees can arrive out of ticket order (several producers or consumers on one queue). The unit holds them in a small per-entry window of pending (t, n) records until the gap closes (Q4). A full window makes the operation's reply wait. An entry with records pending is not evicted.

### On the tiles

`koibl__commit`, `koibl__try_pop`, the pop and emit slow paths and their wake code shrink to a few operations each. Measured with the scheduler unit (§4.1): the step path goes from 5,344 B to about 3,700 B. That fits in 4 KB, but not with a program's stages beside it (yield's are 1,112 B).

### 5.1 The whole scheduler (*from user*: "Could we move the entire scheduler into RTL?")

Most of it can move, but not all of it. With both units, the unit knows each queue's counters and each stage's bit, so the remaining software decisions can move too, if the unit also holds each stage's descriptor (ports, bounds, batch, kinds) as a table of its own tile's stages (at most N, Q2), filled at setup:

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

- **The unit grows** into a stage table, the queue table, a writer of io blocks (about 30 stores into a tile's DMEM per take, some tens of cycles, against today's software fetch), and every koibl rule: downstream-first priority, batches, bulk mode, closes and `final`, `koibl_yield_on`.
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
- **Q2. N, the stages a unit holds** (design B only; design C has no N, §4.0). This is a hardware limit again, after M14 removed the software one, but per tile: 32 or 64 stages on one tile is far beyond any program so far. The host refuses a placement that puts more on a tile, as `koibl_run` refuses others.
- **Q3. Held replies (sleep).** The unit holds its idle tile's take until a bit is set. The tile stalls on the load, which is the sleep M14's Q6 wanted. Each unit has one tile, so it holds at most one pending take, and the end of a run (`done == n`) releases it. Does a stalled load stop the tile from taking interrupts or the host's resets?
- **Q4. Out-of-order commits** in the queue unit: how big a window per queue, and what happens when it fills (the producer waits for its reply).
- **Q5. Atomics the core doesn't issue.** Is the unit's use of `amoadd` and `amoor` with new meanings enough, or would `amoand` and min/max from the vanilla core make the operations simpler? Adding them to the core is a change to bsg_manycore's decode (a patch), and it would also give the software masks their `amoand`.
- **Q6. BlackParrot** (*from user*: "Also, what unit wouldn't blackparrot use?"). BlackParrot runs koibl in two ways, and the unit matters differently to each:
  - **As the tiles' host** (`koibl_backend_bp`, the `hammerblade` design): BlackParrot only lays out the descriptor and starts the tiles through the mailbox; the tiles schedule themselves, as under the ARM. They use the unit as they would under the ARM. The work is a bitstream: the `hammerblade` design (replicant's 2×2 with BlackParrot) needs the unit's socket too, and its own machine file.
  - **Alone** (`koibl_run_host`, milestone2.md P4): a graph whose stages run on BlackParrot itself, one thread, with queues as rings in BlackParrot's memory and no claims or fences. It keeps its software scheduler. BlackParrot reaches the manycore only with uncached loads and stores across its bridge, far slower than its own cached memory, and with one thread it has no races for the unit to settle.
  - **Host queues, on either host:** the ARM or BlackParrot writes a host queue that a tile's recv stage reads. Today recv stages are polled (M14's Q4), because a host can't set a ready bit cheaply. Both hosts can store to a tile address, which is where the unit sits, so a host's push can be followed by one wake store to the unit, and recv stages stop being polled. This is a gain, not a gap: H2 checks it.
- **Q7. Queue limits** (*from user*: "Would the new hardware limit the number of queues we can have?"). The scheduler unit doesn't: it holds stage bits. A queue unit does, because its counters live in the unit.
  - First settled as a counter cache with homes in DRAM (*from user*: "I think a counter cache is the way to go"), which keeps queues unlimited.
  - Then as a fixed table per tile (*from user*: "Also, you can limit the number of queues per tile to something reasonable"): 32 queues owned per tile, refused above that. That costs no misses or evictions, and is much less RTL (§5).
- **Q8. The table's size.** 32 entries per tile to start. The programs' counts decide whether that should be 16 or 64: the queues each tile owns after placement, from the host's layout across the board set and kvg D4 F4.
- **Q9. The shared link.** How the socket wrapper splits incoming requests between the core and the unit (by address) and merges what both send out: the core's remote loads and stores, the unit's replies, its wake packets, and its loads and stores of the queue headers at setup and flush. That needs a small arbiter, and credits counted for both. And how long the core takes to reach its own unit, out to the router and back, against a DMEM access (cosim measures it).
- **Q10. Pinning's cost.** A stage can't move to an idle tile, so a cell runs only as fast as its busiest tile. H0 measured it (§3.1): 0–13% on kvg and kvg2 with every instance on its own tile, protos mixed per tile (draw k and fine k on tile k at D4 F4), against 1.77× for M14's whole-proto split. The board set loses most where stages are few or uneven against the tiles (backends 1.6, kvg2 G2 F3 across cells 1.55).
  - **Over-decomposed bands** (*from user*, via the side chat: F = 8 and 16, fine f on tile f mod 4) **can't be built today:** a stage has at most 4 inputs and 4 outputs (`KOIBL_STAGE_IO`, part of the descriptor and the tiles' 32-word stage image), so a draw feeds at most 4 fines and a fine reads at most 4 draws. Two things already do part of what it is for: kvg's bands are interleaved by tile row (row r belongs to fine r mod F), so every fine already holds dense and sparse rows; and at D4 F4 pinning costs 2.7%. Wider ports are a runtime change (descriptor, image, `KOIBL_LOCAL_IO`, the worker's port loops), to weigh if a program needs more than 4 instances per tile.
  - **The cheap next step:** start each proto's instances at the least-loaded tile, not tile 0, so protos with fewer instances than tiles fill different tiles (kvg2 G2 F3 across cells: loads 2, 2, 1, 1 instead of 2, 2, 2, 0).
  - **Later, if those aren't enough:**
    - *placement by cost:* the host spreads instances by measured or estimated per-band or per-draw cost;
    - *dynamic draws:* draws claim the next draw item from a shared counter (`koibl_count_claim`) instead of following the static owner table, and the end-of-draw marker tells each fine which draw instance sent draw d.
- **Q11. Placement: choosing homes.** With stealing, placement affects how often a stage runs away from home, and so its I-cache affinity, not whether it runs. The H0 rule (instance i on tile i mod the rectangle's tiles) is the start. Placement by cost (measured per-stage cycles from the units' counters), and kvg's band boundaries chosen per scene for equal work, come after H3's numbers.
- **Q12. Steal policy.** Which victim first: the next tile in turn, or the one whose summary bit has been set longest. Whether a steal takes one stage or several. Whether a tile waits a few rounds before stealing, to keep affinity, and whether it prefers its own protos' stages, which share code already in its I-cache. Cosim and the board decide.
- **Q13. The vcache `amoand` patch.** Settled (§3.3): two files, checked in cosim. Whether `vcache_amo_support_p` can be set from the pod or machine (a parameter passed down) or needs a default changed in `bsg_manycore_tile_vcache.sv` (a patch), and that the vcache's `amoand` returns the old value as `amoor` does. A cosim check before H2.
