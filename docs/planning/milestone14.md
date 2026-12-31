# Milestone 14: stage protos, and ready masks in DRAM in place of the tiles' stage table

Status: **done** (2026-12-30): P0–P6, every done-when item (§3). The masks lose 3–65% to the scan on the runtime's microbenchmarks and are within 3% on kvg, kvg2, prefix-sum and hostq (§4.5, §4.6). Everything below is *from Claude* unless marked otherwise. *From user:* Claude makes the milestones' decisions and reports them at the end. Labels are explained in [overview.md](overview.md).

## Contents

- [1. Goal](#1-goal)
- [2. Decisions this milestone starts from](#2-decisions-this-milestone-starts-from)
- [3. Phases](#3-phases)
- [4. Design](#4-design)
- [5. Measurements](#5-measurements)
- [6. Open questions](#6-open-questions)

## 1. Goal

*From user* (2026-12-30), on the worker's stage cache (`local_stage ls[12]`, 1,200 of the 4,096 bytes of DMEM on every tile, bringup.md B40): "This is really expensive to store this in each tile." "I think we need to get rid of the table from tile memory entirely. What about an array of ready-to-run stages in DRAM?" "Eventually we will want to pin stage types to tiles. So make it a mask per stage type in each cell." "Make sure to remove the limit on queue slots, as that is not needed."

*From user*, on how stages are placed:

> I think we should redesign scheduling stages on tiles, here is how I propose it should work:
> - For each graph, define stages as a function + host args. Call this a stage_proto.
> - Define how many cells high/wide a graph will be.
> - For each stage_proto, use a cell mask to define where that stage can run.
> - For each tile, allow an additional, optional mask to define where a stage_proto can run. Defaults to all tiles in the cell.
> - Use the combination to determine where stages can run

And on the questions that raised:

> 1. It means A [one or more instances in every cell of the mask]. Per cell, allow configuring how many instances of the stage can run. Default to max number of tiles in a cell.
> 2. Sure, I was imagining this would still be one argument on the device side, that just gets the initial state from the host, but is copied per instance. We need a way to get a stage instance's cell index, instance index within a cell, and global index. Maybe these are function calls, or additional arguments to a stage. I prefer function calls or macros.
> 3. When you bind a queue between two stage_protos across cells, you need to define which two cells are involved. So you can never have consumers spanning multiple cells.
> 4. Sure [koibl_run refuses a placement where a proto can't run]
> 5. Rectangles, no bitmasks

Today each stage is made one at a time (`koibl_stage_new`, `koibl_place` for its cell), and each worker copies every stage's static descriptor into its DMEM once per run, then scans all of them between steps (`koibl_worker`, `has_work`, `has_room`). M14 makes two changes:
- **Stage protos.** A graph has a grid of cells. A stage_proto is a function plus its initial state, with a rectangle of cells and a rectangle of tiles where it runs, and a number of instances per cell.
- **Ready masks in DRAM.** One mask per proto in each cell replaces the scan. A tile takes a ready instance from a mask its tile rectangle allows, loads that one instance's descriptor, runs a step and keeps nothing per stage.

Done when:
1. Programs build graphs from stage protos on a grid of cells, with cell and tile rectangles and instance counts. A stage finds its indexes through macros.
2. No per-stage table is left in tile memory: DMEM holds only the running stage's context.
3. The 12-stage limit per cell (`KOIBL_WORKER_MAX_STAGES`) is gone.
4. There is no limit on queue slots. `KOIBL_MAX_QUEUES` goes: the host sizes the descriptor's queue array, its own graph and its layout arrays for the graph it has, so the bridges' added queues (bringup.md B40: 3 per bridged queue with the spill) never fail a run. The stage descriptors are sized the same way, so `KOIBL_MAX_STAGES` goes too.
5. kvg, written with protos, runs D4 F4 across the two cells of manycore2c, the config B40 couldn't run.
6. Every program passes on x86 (with random interleavings) and on manycore2c. Cycles are reported against the scan (M13/B40), so wins and losses are known.

## 2. Decisions this milestone starts from

From the user (§1):
- **A stage_proto is a function plus host args.** On the device it is still one argument, the stage's state. The host gives the initial state once, and koibl copies it for each instance.
- **A graph has a grid of cells**, so many wide and so many high. Rectangles refer to that grid, not to the machine, and the graph's grid must fit the machine's cells.
- **A cell rectangle per proto.** The proto has instances in every cell of the rectangle.
- **Instances per cell are configurable.** The default is the number of tiles in a cell.
- **A tile rectangle per proto**, optional, in tile coordinates within a cell. It limits which tiles may run the proto's instances. The default is the whole cell.
- **Indexes through macros or function calls:** the instance's cell, its index within the cell and its global index.
- **A queue binds two protos in two named cells**, the producer cell and the consumer cell, which may be the same. A queue's consumers are never in more than one cell.
- **A binding may name an instance** on either end (*from user*, 2026-12-30: "Let's do instance index in bind for now. It may be useful to build binding patterns on top of this in the future, depending on the workload"). Without one, the end is every instance of the proto in that cell.
- **`koibl_run` refuses a placement that can't run** (§4, validation).
- **Rectangles, not bitmasks**, for cells and tiles.
- **No limit on queue slots.**

From Claude:
- **Ready masks, not a FIFO of stage numbers.** This is the user's "array of ready-to-run stages", stored as bits:
  - Setting a bit that is already set does nothing, so several producers waking one consumer need no "already queued" flag.
  - Find-first-set gives priority. Today's scan order is downstream first, which drains queues before they fill and keeps bounded queues small. A FIFO would lose that.
  - One `amoand` both takes and claims an instance (§4).
- **One mask per proto in each cell** (*from user*: "a mask per stage type in each cell"). Bit *i* of proto *p*'s mask in cell *c* is *p*'s instance *i* in *c*. Protos are numbered downstream first. The host's bridge kinds (send, recv, drain) are protos too, with one instance in their cell.
- **The tile rectangle is a hard limit:** a tile never runs a proto outside it. That is the pinning the first plan had as a later phase, now given by the program. There is no stealing outside the rectangle.
- **The bit is the claim.** An instance whose bit is clear is either not runnable or running, so no second tile can take it. A wake-up that arrives while it runs sets the bit again, and the instance runs once more after the current step, possibly finding nothing to do. This replaces the `claim` word and its `amoswap`.
- **The old API stays as a wrapper.** `koibl_stage_new` makes a proto with one instance, and `koibl_place(s, c)` sets its cell rectangle to the one cell `c`. Queues between such stages bind those cells. Every current test runs unchanged.
- **The scan stays the default until the A/B (P4) says otherwise.** The masks are built behind `-DKOIBL_READY`.

## 3. Phases

| Phase | What | Gate |
|---|---|---|
| P0 | No queue-slot limit: `koibl_desc` points to a queue array the host allocates in DRAM at the graph's size; the host's graph, layout and bridge arrays grow as needed (x86 runtime too). Independent of the rest, so it goes first | **Done** ([4.1](#41-p0-as-built)): x86 suite and board set pass (`scripts/koibl-board-set.sh`, `logs/m14-p0-set*.txt`); kvg D3 F3 across cells with the spill on, shapes-1024-512: 1,073M cycles (spill off, B40: 1,356M) |
| P1 | Stage protos on the host and the x86 runtime: the grid, cell and tile rectangles, instance counts, per-instance copies of the state, the index macros, queue bindings by cell and instance, the binding patterns, validation. The old API as wrappers. The scan still schedules: each instance is a stage to it | **Done** ([4.2](#42-p1-as-built)): the x86 suite passes unchanged, and `tests/protos` (indexes, `koibl_bind`, all four patterns, five refused placements) passes on x86 under jitter; on the board with P3 |
| P2 | Ready masks on the x86 runtime: one mask per proto per cell, the tile rectangles, wake-ups, the bit as the claim. The deadlock watchdog and random interleavings run over it | **Done** ([4.3](#43-p2-as-built)): the x86 suite passes on both schedulers, every test under random interleavings (`scripts/koibl-cpu-test.sh` runs each case on the scan and on the masks); 12 seeds clean on the masks |
| P3 | Ready masks on the tiles, behind `-DKOIBL_READY`: the mask block in DRAM, take and fetch, wake on commit, pop, close and yield, each tile's proto word from the rectangles. The host lays out the masks and the per-proto descriptor arrays | **Done** ([4.4](#44-p3-as-built)): the board set passes on manycore2c, one cell and two, with the masks (`logs/m14-p3-set-ready.txt`) and on the scan (`logs/m14-p3-set-scan.txt`), tests/protos included (tile pinning checked on the tiles) |
| P4 | A/B against the scan: switch, g1, yield, prefix-sum, hostq_bench, kvg and kvg2 on one cell and two, with the hot runtime's order pinned (`KOIBL__HOT`). DMEM freed | **Done** ([4.5](#45-p4-as-built)): both schedulers pass the board set (`logs/m14-p4-set-ready2.txt`, `logs/m14-p4-set-scan2.txt`). The masks cost 3–35% on the runtime's microbenchmarks, all of it I-cache: the runtime's step path is ~1.1 KB longer, and those programs refetch their whole path every step. The real programs (kvg, kvg2, hostq, prefix-sum) are within 2.1%. The masks become the default in P5 (done-when 6: the losses are reported). DMEM is freed in P5, with the stage cache |
| P5 | Masks become the default. `ls[]`, `KOIBL_WORKER_MAX_STAGES` and `KOIBL_MAX_STAGES` go. kvg rewritten with protos (draw and fine as two protos, D and F as instance counts). kvg D4 F4 across cells, and a run with tile rectangles that pin draw and fine apart | **Done** ([4.6](#46-p5-as-built)): the masks are the only scheduler on the tiles and the x86 default; no stage table or stage limit is left (71 stages in a cell pass, `tests/protos`). kvg D4 F4 runs across cells: 30.2M cycles on shapes-16-256 and 905M on shapes-1024-512, 0.86× and 0.84× of B40's best 8-tile runs. DMEM free: 512 → 1,664 bytes. The board set passes (`logs/m14-p5-set2.txt`) |
| P6 | Docs: bringup, overview, R-notes | **Done**: bringup.md B41, overview.md's status and M14 section, R3's measured atomics. Grid check: the 4×2 single cell passes g1_koibl, yield, switch and handles |

## 4. Design

### 4.1 P0, as built

- **The host's graph** holds `koibl_stage **` and `koibl_queue **`, grown by doubling (`koibl__grow`). Each stage and queue is allocated once (`koibl__stage_slot`, `koibl__queue_slot`), so the pointers a program holds stay valid, and the slots a run's teardown frees are used again.
- **The descriptor** (`koibl_desc`, magic `0xca4b0006`) holds the addresses of its queue and stage arrays, `q` and `s`, which the host writes to DRAM at the graph's size. Tile 0's setup reads them there.
- **Every host table sized by the old limits** is sized by the graph now: the order and the run state of `koibl_run_host` (`koibl__rh_free`), the CPU runtime's queue table, and `hb_layout`'s tables. `hb_layout` bounds its queue table by 1 + 3 × cells entries per queue, the most the bridges add.
- **The one limit left** is `KOIBL_CELL_MAX_STAGES` (12): a cell's stages, with the bridges' added, must fit the tiles' stage cache. BlackParrot and `hb_layout` refuse more with that message, and tile 0's setup checks it too. P5 takes it away.
- **The board set** is now a script: `scripts/koibl-board-set.sh OUT [NAME...]`, 14 programs on manycore2c, one cell and across cells.

### The host API (sketch; names settle in P1)

```c
koibl_graph *g = koibl_graph_new_grid(2, 1);                  // cells wide, high
draw_t init = { ... };                                        // copied per instance
koibl_stage_proto *draw = koibl_stage_proto_new(g, kvg_draw, &init, sizeof init);
koibl_proto_cells(draw, (koibl_rect){ 0, 0, 1, 1 });          // cell rectangle: x, y, w, h
koibl_proto_tiles(draw, (koibl_rect){ 0, 0, 2, 1 });          // optional; default the whole cell
koibl_proto_instances(draw, 0, 0, 4);                         // cell (0,0): 4 instances; default: tiles in a cell
koibl_queue *q = koibl_bind(g, (koibl_end){ draw, { 0, 0 }, k },             // producer: proto, cell, instance k
                               (koibl_end){ fine, { 1, 0 }, KOIBL_ANY }, 256);   // consumer: every instance in the cell; capacity
```

- **Instances.** Each instance gets its own copy of the initial state, in its cell's DRAM. The host can read an instance's state after the run (`koibl_state_read` with an instance).
- **The global index** numbers instances cell by cell, in row-major order over the grid, then by index within the cell.
- **Queues.** Each end of a binding is a proto, a cell and an instance index, or `KOIBL_ANY` for every instance of the proto in that cell. With `KOIBL_ANY` on the consumer end, any consumer instance in the cell may take any item. The same cell is an ordinary queue. Two cells are a bridge, as today. kvg binds `draw` instance *k* to `fine` instance *f*, one queue each, as its `q[k][f]` today.
- **Binding patterns** (*from user*: "Include the binding patterns you listed in this milestone, I want to see them"). Helpers on `koibl_bind`, each making ordinary bindings, so the runtime sees nothing new:
  - `koibl_bind_all(g, from, to, cap, bound, qs)`: every producer instance to every consumer instance, a queue each. `qs` gets them row-major by producer instance. kvg's `q[k][f]` is `koibl_bind_all(draw in cell 0, fine in cell 1)`.
  - `koibl_bind_each(g, from, to, cap, bound, qs)`: instance *i* to instance *i*. The two cells' instance counts must match.
  - `koibl_bind_split(g, from, to_proto, cells, cap, bound, qs)`: each producer instance gets one output per cell of the rectangle `cells`, in row-major order, and each queue's consumer end is `KOIBL_ANY` in its cell. This is the partition across cells: the producer picks the cell by output port.
  - `koibl_bind_merge(g, from, to, cap, bound)`: every producer instance in the cell into one queue (`KOIBL_ANY` on the producer end), for one consumer instance or all.
  - A pattern's `from` and `to` are a proto and a cell. Ports are added in binding order, so every instance of a proto ends with the same ports, which one stage function needs (validation checks it).

### On the device

```c
void kvg_fine(void *state, koibl_io *io) {
    fine_t *s = state;                  // this instance's copy
    int c = koibl_cell_index();         // the instance's cell, row-major in the graph's grid
    int i = koibl_instance_index();     // its index within the cell
    int g = koibl_global_index();       // its index among all the proto's instances
    int n = koibl_instance_count();     // the proto's instances in this cell
    ...
}
```

The macros read the running instance's context, which the tile fetched when it took the instance (in `koibl_io`, as `koibl_stage_io()` is found today). There are also `koibl_cell_x()`, `koibl_cell_y()` and `koibl_global_count()`.

### Validation (`koibl_run`)

`koibl_run` refuses a graph when:
- a proto's cell rectangle leaves the graph's grid, or its tile rectangle leaves the cell, or either is empty;
- a cell's instance count is below 1;
- a binding's producer cell is outside the producer proto's cell rectangle, or its consumer cell outside the consumer's, or an instance index is not below that cell's instance count;
- two instances of one proto end up with different numbers of inputs or outputs, or different bounds on an output;
- the graph's grid doesn't fit the machine's cells.

A stage must still wait or yield rather than spin. With narrow tile rectangles, fewer tiles share a proto, so a stage that spins starves sooner.

### 4.2 P1, as built

- **Instances are ordinary stages.** A proto makes its instances once, when its cells and counts are fixed: at its first binding, at `koibl_proto_count` or `koibl_proto_stage`, or when a run starts. They go into `g->stages` in one block per grid cell, row-major, so every runtime runs them as it runs `koibl_stage_new`'s, and the scan still schedules them. Setting a proto's cells, tiles or counts after that is an error.
- **Ports in binding order.** `koibl_proto_produce` and `koibl_proto_consume` attach an end to a queue made with `koibl_queue_new`, and `koibl_bind` makes the queue and attaches both. The patterns call `koibl_bind` in an order that gives every instance of a proto the same ports. Before a run, `koibl__prepare` refuses a proto whose instances ended with different ports.
- **The indexes are a 32-byte header before each State** (`koibl_inst_info`): in DRAM on the tiles (`bp_layout`, `hb_layout`) and in host memory for `koibl_run_host` and the CPU runtime (`koibl__state_new`). The macros read `koibl_state()[-1]`, so they cost the scheduler nothing. A stage made with `koibl_stage_new` is instance 0 of 1 in its cell.
- **Grids.** `koibl_graph_new` has the machine's cells in a row. On a machine with more than one cell, a grid with more cells than it has is refused. On x86 and BlackParrot (one cell), any grid runs: the cells are logical, so a program written for two cells is tested on x86 unchanged.
- **Tiles per cell** come from the backend (`koibl_cell_tiles`): the tile group on hb, 2×2 on BlackParrot and on x86.
- **The tile rectangle is recorded on each instance** (`koibl_stage.tiles`) and checked against the cell, but nothing enforces it until the masks (P2, P3).
- **A pre-existing flake** (Q10): tests/order's concat deadlocks in about 1 in 100 jittered x86 runs, at d3a13a7 too (before M14). Every lane of the concat producers waits in `koibl_yield_on` while the reorder waits for their input.

### 4.3 P2, as built

`KOIBL_CPU_READY=1` turns them on in the CPU runtime; the scan stays the default until P5.

- **Words.** One word per proto per cell (a `koibl_stage_new` stage shares a word with the others of its cell that have the same tile rectangle), at most 32 instances a word, in downstream-first order. Every bit starts set.
- **Taking.** A worker loads its words in order and, when one is nonzero, takes the whole word with `amoswap(word, 0)`, keeps one bit (a random one under jitter) and gives the others back with `amoor`: the tiles have no `amoand` (§4.4), and x86 runs their protocol. With the bit kept, the worker tests the stage (`has_room && has_work`, as the scan does before a claim), then claims it with the claim word, steps it, releases the claim, tests again, and sets the bit if the stage can still run. A bit taken for a stage that can't run is dropped: the event that makes it runnable sets it again. A failed claim is dropped too: the runner tests again after its release.
- **Wake-ups by crossing, from the atomics' old values.** A commit wakes the queue's consumers only if `ready` was ≤ 0 before it (pops in flight take it below 0). A pop that gives back what it over-claimed wakes them if that took `ready` from ≤ 0 to above it. Credits coming back (a pop, an unreserve, a commit's leftover, a failed reserve's give-back) wake the producers only if they crossed a producer's bound (old < the largest bound, new ≥ the smallest). A close wakes the consumers always. Bulk mode wakes on closes only. The mpmc operations gained `_w` variants that return those old values (`koibl_mpmc_try_pop_w`, `_commit_w`, `_reserve_w`; `unreserve` returns the credits before); the tiles will use them in P3.
- **Waking only on crossings matters.** Waking on every pop and commit gave 96% empty takes on kvg; with crossings and the test before the claim, the steps that ran without moving anything equal the scan's (311 on kvg and kvg2, both schedulers), and takes that found the stage unable to run are 0.05–0.21 per step (kvg 0.12, kvg2 0.05, g1_koibl 0.21, order 0.08). `KOIBL_CPU_READY=2` prints these counts, `=3` per stage; `KOIBL_CPU_SCAN_STATS=1` prints the scan's.
- **Q3 (`koibl_yield_on`).** Polled: a worker that finds no bit tests every stage waiting on a word and sets the bits of those whose word changed. On the tiles this becomes a per-cell list of waiting instances.
- **Q7: wake all.** A commit sets every consumer instance's bit in the cell: one `amoor` per word, the same atomic as waking one. Waking one can miss: the chosen instance may wait on another input. The spurious takes above are the cost.
- **Tile rectangles.** Worker t stands for tile (t % 2, t / 2 % 2) of a 2×2 cell (with fewer than 4 threads, each takes several tiles), and takes only the words whose rectangle holds one of its tiles. The scan honours the rectangles too. `koibl_tile_x()`, `koibl_tile_y()` give the tile running a step (`__bsg_x`, `__bsg_y` on the tiles), and tests/protos checks that pinned protos ran only on their tiles.
- **Q10, found.** The order flake was a lost wake-up in `koibl_pool`, not the scheduler: a failed take lowers `avail` and restores it, so a producer waiting on `avail` could see it come back to the value it read and sleep with a chunk free. The pool has a `gen` word that only goes up (every give, every failed take), and order, pcat and kvg2 wait on it: 0 of 400 seeds failed after, at 8 workers. One scan failure came up since (order, seed 4, 3 workers, in one full suite run) and has not come back in 30 reruns and a 25-seed check.

### 4.4 P3, as built

- **One word per cell, bit j for the cell's stage j** (its place in the downstream-first order), not a word per proto: while the stage cache holds a cell's stages (12 at most, until P5), they all fit one word, and the lowest set bit is the most downstream stage. The ready word and a waiting word are words 1 and 2 of the `done_count` line, which every tile loads each round anyway, so the host lays out nothing new. P5, without the cache, needs more words, one per proto as planned.
- **No `amoand` on the tiles.** The vanilla core issues `amoswap`, `amoor` and `amoadd` only (`bsg_vanilla_pkg.sv`); the first board run hung on `amoand.w`. P3 took the whole word (`amoswap 0`), kept its first bit and gave the rest back (`amoor`). P4 replaced that with the claim protocol of §4.5, in which a bit stays set while its stage runs.
- **Wake bits in the queue.** Tile 0's setup writes each of the cell's mpmc queues' consumer bits, producer bits and producer bounds into three padding words of the queue's `cap` line (`wk_c`, `wk_p`, `wk_b`). A wake-up is one remote load of them and one `amoor`, and only on the crossings of §4.3. Only queues the cell initializes are written: a cell's queue table lists the other cells' queues too, and their setups cleared each other's bits (the second hang).
- **Polled, as Q3 and Q4 expected.** A stage with any spsc, spill, drain or spmc port (bridges' send and recv, host queues' send and recv, a spill's drain) is tested every eighth round and on every empty one. A stage waiting on a word sets its bit in the waiting word; a poller takes the word, tests those stages, arms the runnable ones and gives the rest back.
- **Tile rectangles** travel in `koibl_desc_stage.tiles` (x | y << 8 | w << 16 | h << 24), and each tile builds the mask of the stages it may run. The scan honours it too. Tile 0's setup returns `KOIBL_ERR_TILES` when a rectangle holds no worker tile. `KOIBL_DESC_MAGIC` is 0xca4b0007.
- **The stage cache stays** for P3 (the descriptor fetch is P5's), so DMEM is unchanged; the masks replace the scan's search only.

### 4.5 P4, as built

**The protocol (protocol B, tiles and x86 alike).** A set bit means "maybe runnable", no longer "taken".
- A worker walks the set bits of its ready word that its tile rectangles allow, downstream first, and claims a stage with the claim word, as the scan did: `if (s->claim || amoswap(&s->claim, 1)) continue`.
- Only the claim's holder clears a bit (`idle_bit`): after a step that made no progress (other than a yield, pending 1), or one that now waits on an input or a word.
  - It tests the stage first and keeps the bit if the stage can still run.
  - Then it clears exactly its bit with `amoadd(-bit)` (wakers only set bits, so the bit it read is still set), fences, tests again, and sets the bit again if a wake-up came in between.
- Wakers only `amoor`. Each wake is a crossing, judged from the atomics' old values:
  - commits, and pops' give-backs, when `ready` crosses the consumers' largest batch;
  - returned credits, when they cross a producer's bound (the cached largest first, then the smallest);
  - closes and `finish_stage`, always.
- Bulk mode wakes on closes only.

**Q2, batches.** The wake on a commit waits for the consumers' batch (`wk_b`: min and max producer bound, largest consumer batch, 8 bits each). A partial batch runs when a tile finds nothing to do: an idle tile tests its `batched` stages, as the scan's second pass did. Before this, g1 stream at w=4 took 1,223 steps where the scan took 833; after it, the counts are within 10%.

**Polling (Q3, Q4).** A stage with any non-mpmc port, and any stage set in the waiting word, is tested on every eighth round and on every empty one. `set_pending` keeps the waiting word: it sets or clears the stage's bit when its pending word moves into or out of `KOIBL__WAIT_WORD`.

**Q1, contention.** It doesn't show at 4 tiles. `-DKOIBL_READY_STATS` counts each tile's rounds, claims, empty claims, clears and wakes (`koibl stats cell N` in the hb host's output). Yield w=1 runs 462 steps, with 233 clears and 234 wakes, and no claim is lost to another tile.

**Where the time goes.** `tests/opbench` times one operation on a DRAM word from one tile (cycles a time, less the empty loop):

| load | dependent atomic | atomic nothing waits on | store | fence | store + fence |
|---|---|---|---|---|---|
| 15.7–16.8 | 15.4–16.9 | 1.7–3.1 | 2.0–3.1 | 3.3–4.4 | 17.1–18.2 |

So the masks' extra atomics and fence on a step cost about 100 cycles. The rest of the gap is the I-cache:
- The scan's yield w=1 step takes about 4,700 cycles, which is a full refill of the 4 KB direct-mapped I-cache (about 4,400 cycles, or 17 cycles a 16-byte line; bringup.md). Its path (runtime plus stages) is 5.9 KB, so every step refetches it.
- The masks lengthen the hot path to 7.0 KB: the worker grows by 308 bytes and the commit by 120, and `idle_bit`, `runnable`, `commit_wake`, `give_back` and `wake_c` are added.
- That is 1.1 KB, about 68 lines, or 1,170 cycles a step. The measured difference is 1,150.

The fixes found on the way, each from `layout.sh` (symbol addresses against I-cache indexes):
- `__builtin_ctz` called libgcc's `__ctzsi2`, which landed on the hot lines; `low_bit` is an inline loop.
- Everything the step doesn't need went out of line and to the cold section: the wake-ups, give-backs, the waiting word's bit and the per-stage setup (`worker_init_more`).
- The yield group (`koibl__yield`, `koibl_yield`, `koibl_stage_io`, `koibl_yield_on`) moved after `koibl__try_pop` (sections 09a–09d), which had wrapped round onto `koibl__coro_switch`.
- An idle delay was tried and removed: it penalized every blocked step.

**The A/B** (manycore2c, cycles, masks ÷ scan, `logs/m14-p4-set-*2.txt`):

| Program | Masks ÷ scan |
|---|---|
| switch | 1.22 |
| yield w=1–4 | 1.28–1.35 |
| g1_koibl stream w=1–4 (one cell; across cells 1.26) | 1.21–1.29 |
| g1_koibl bulk w=1–4 | 1.03–1.05 |
| backends (hb) | 1.16–1.19 |
| spill (two cells) | 1.16 |
| handles; across cells | 0.86; 1.15 |
| prefix-sum | 1.00 |
| hostq_bench | 0.97–1.00 |
| hostq across cells, w=1–4 | 0.99–1.01 |
| kvg D2 F3, across cells | 1.011 |
| kvg2 across cells; in order | 1.021; 1.016 |

The programs that lose are the ones whose steps are a few items of trivial work, so a step is mostly runtime and every runtime byte is fetched again. Programs with real stage work (kvg, kvg2, prefix-sum, hostq) are within 2.1%. The 3% gate of §5 fails on the microbenchmarks. They are outside it only in the sense §5 allows: the cost is the I-cache, not the protocol. P5 makes the masks the default anyway: P5's goals (no stage cache, no stage limit) need them, and done-when 6 asks that the losses be reported, which is this table. P5's descriptor fetch replaces the cache's copy at the start of a run, and its own cost is measured there.

### 4.6 P5, as built

**One scheduler on the tiles.** The scan's tile code is gone (`-DKOIBL_READY` with it). On x86 the masks are the default and `KOIBL_CPU_READY=0` is the scan, which `scripts/koibl-cpu-test.sh` still runs on every case.

**No per-stage table in DMEM** (done-when 2):
- Tile 0's setup writes each stage's static words as a 128-byte image, `koibl_stage_img`, in the layout of the tile's copy.
  - The first half holds what a test of the stage reads: its port counts and kinds, its queues and its bounds.
  - The second half holds what a step adds: its function, State, output capacities and wake-up thresholds.
- A tile copies the image when it claims the stage (`fetch`) and keeps it while it runs that stage again (`cl_j`). `poll` copies only the first half, into a second slot (`pl`).
- The copy runs eight loads, then their eight stores. A fully unrolled copy (two round trips, 376 bytes) made tests/switch slower than this loop (four round trips, 192 bytes): 1,299 cycles a switch against 1,002. On a step's path, the code's bytes cost more than its trips (§4.5).
- DMEM holds the two copies (148 bytes each) and the tile's first word of its own mask. Data and bss end at 2,176 bytes where the scan's ended at 3,104, and free DMEM goes from 512 to 1,664 bytes (yield's stack report).

**No stage limit** (done-when 3):
- `KOIBL_CELL_MAX_STAGES`, `KOIBL_WORKER_MAX_STAGES` and their checks on the hosts and in setup are gone. Port and bound limits stay: a stage's ports (`KOIBL_STAGE_IO`, 4) and the step buffer (`KOIBL_BUF_WORDS`).
- The cell's control block (`koibl_desc.done_count`, `KOIBL__CTL_BYTES`) has one line per 32 stages: line 0's word 0 is the done count, and each line holds its stages' ready, waiting, polled and batched masks. After those come a line of `-DKOIBL_READY_STATS` counters and each worker tile's words of the stages its tile rectangles allow.
- A queue's wake-up targets are stage ranges (`lo | hi << 16`), not bits: `wake_r` sets them across words.
- The worker reads line 0 first (the done count and the first ready word), and the other words only when the first holds nothing it can run.
- tests/protos' `many` case has 70 producers merged into one consumer, 71 stages in one cell: three mask words, and a producer range across all of them. It passes on x86 and the board.

**kvg on protos** (done-when 5):
- draw and fine are two protos with D and F instances, bound all to all (`koibl_bind_all`). An instance finds its k or f with `koibl_instance_index()` and its cell's buffers with `koibl_cell_index()`.
- With `KVG_SPREAD` the fines run in cell 1. `KVG_CONFIGS=7` (D4 F4) now runs across cells, and `KVG_CONFIGS=8` pins the draws to the cell's first tile column and the fines to the rest (`koibl_proto_tiles`).

| Run (manycore2c, millions of cycles) | shapes-16-256 | shapes-1024-512 |
|---|---|---|
| D4 F4 across cells (P5) | 30.2 | 905 |
| B40's best 8 tiles | 35 (D2 F4) | 1,081 (D4 F2) |
| B40's best 4 tiles | 33 (D4 F4) | 1,314 (D4 F4) |
| D4 F4, one cell (P5) | 33.0 | — |
| D4 F4, one cell, pinned apart (P5) | 58.0 | — |
| D2 F2, one cell, pinned apart (P5) | 60.5 | — |

Pinned apart, each function has half the cell's tiles, and kvg's load isn't half and half. This is the imbalance B40 found when the functions were split across cells.

**The A/B, final** (masks ÷ scan, `logs/m14-p5-set2.txt` against `logs/m14-p4-set-scan2.txt`):

| Program | P4 masks | P5 |
|---|---|---|
| switch | 1.22 | 1.65 |
| yield w=1–4 | 1.28–1.35 | 1.30–1.34 |
| g1_koibl stream w=1–4; across cells | 1.21–1.29; 1.26 | 1.22–1.37; 1.36 |
| g1_koibl bulk w=1–4 | 1.03–1.05 | 1.01–1.03 |
| backends (hb) | 1.16–1.19 | 1.15–1.19 |
| spill (two cells) | 1.16 | 1.18 |
| handles; across cells | 0.86; 1.15 | 0.93; 1.23 |
| prefix-sum | 1.00 | 1.00 |
| hostq_bench stream | 0.97–1.00 | 0.97 |
| hostq across cells | 0.99–1.01 | 0.98–1.01 |
| kvg D2 F3 across cells | 1.011 | 1.014 (protos) |
| kvg2 across cells; in order | 1.021; 1.016 | 1.027; 1.028 |

What the fetch costs:
- tests/switch runs 16 coroutines on 4 tiles, so every switch fetches: about 260 cycles of the 1,002, against 740 a switch with P4's cached copy and 606 on the scan.
- Programs that run one stage a while keep their copy, and those with real work per step stay within 3% (kvg, kvg2, prefix-sum, hostq).
- Q5's residency helps only the first kind. A smaller fetch path, or a hot path that fits the I-cache, is what would close the rest.

### Layout in DRAM, per cell (the first plan)

- **The mask block:** one word per proto in the cell, in priority order, aligned to the vcache's 32-byte lines (8 protos per line). More than 32 instances of a proto in a cell take further words.
- **Per proto:** the descriptor array for its instances in the cell, indexed by bit number. Each descriptor holds the static fields the cache holds today (step, state, ports, bounds, capacities, batch, kinds), the instance's indexes, and the flags that change (done, pending), in one 128-byte block, so a fetch is one round trip of pipelined loads.
- **Each tile's proto word:** at start, each tile works out from the tile rectangles which protos it may run. It keeps the result in DMEM: one bit per proto, a few words at most.

### Taking work

1. Load the mask words of the protos this tile may run. They are independent non-blocking loads, so they cost one round trip together.
2. Pick the first proto with a nonzero word, in priority order, and in that word the lowest set bit.
3. `amoand` that word with the bit cleared. If the returned old value had the bit set, the instance is this tile's. If not, another tile took it: go back to step 1.
4. Fetch the instance's descriptor, test it (`has_work`/`has_room` as today, as a check now rather than a search), and run a step.
5. After the step, commit, then fence, then re-test. If the instance can still run, set its bit again. A source does this after every step until it finishes.

### Who sets a bit

| Event | Bit set | How the setter knows |
|---|---|---|
| A commit makes a queue reach its consumers' batch, or any input count for batch 1 | The consumer instance's, for a bound instance. For `KOIBL_ANY`: one consumer instance's in the consumer cell (the lowest whose bit is clear and that isn't done), or all of them (Q7) | The `amoadd` on `ready` returns the old count |
| A pop frees room for producers that wait on a full output | The waiting producers' | Their `pending` words say they wait on room |
| A close | Every consumer instance of the queue | Always |
| A bridge ring's commit (send, a direct producer, the drain) | recv's, or the direct consumer's | As for a commit |
| `koibl_yield` | Its own, after the step | Always: a yield means run again |
| `koibl_yield_on(word, seen)` | Open: the writer of `word` is user code (Q3) | — |

Bulk mode sets each instance's bit when all its inputs are closed, which is the same rule as a close.

### Tile memory

DMEM keeps the running instance's descriptor (128 B), the tile's proto word and the `koibl_io` block it already has. Of today's 1,200 B, about 1,060 come back. A tile running the same instance again may keep its descriptor resident and skip the fetch (Q5).

Tile rectangles also help the I-cache. Today any tile may run any stage, and a full refill of the 4 KB I-cache costs about 4,400 cycles (bringup.md, phase 3's I-cache notes). A tile limited to one or two protos keeps their code resident.

## 5. Measurements

- Cycles, scan against masks, one cell and two: switch, g1_koibl (stream, bulk), yield w1, prefix-sum, hostq_bench, kvg D2 F2 and D4 F2, kvg2.
- Per step: atomics and DRAM round trips (take, fetch, set again), from the tile trace or counters.
- DMEM: data and bss end, and the free bytes, from koiblcc's stack report.
- After P5: kvg D4 F4 across cells, against B40's best 8-tile runs, and with tile rectangles that keep draw and fine on separate tiles.
- Masks become the default (P5) if no program in the board set is more than 3% slower than the scan, outside what the I-cache placement checks explain. Otherwise P4 finds the cost first, and the plan is revised.

## 6. Open questions

- **Q1. Contention.** Every tile's atomics hit one mask line in one vcache bank. At 4 tiles per cell this should be fine. P4 measures it, and larger cells may need a line per group of tiles. P4: not seen at 4 tiles (§4.5).
- **Q2. Batches.** Today's scan has two passes: full batches first, then any work. With masks, a bit is set when `ready` reaches the batch, so a partial batch needs a second rule: set the bit when no other bit is set in the cell, or when the input closes. P4: an idle tile tests its batched stages (§4.5).
- **Q3. `koibl_yield_on`.** P2: polled (§4.3). The watched word is written by user code, which doesn't know whose bit to set. The options are a per-cell "polled" mask whose instances are re-tested on every empty round, as the scan does today, or a `koibl_notify(word)` the writer calls.
- **Q4. The host's queues.** Can the ARM's or BlackParrot's writes to a host queue set a bit with an atomic? If not, the host's recv stages stay polled, like Q3.
- **Q5. Fetch cost.** One round trip per step, against a switch of 425–600 cycles. Keeping the last instance's descriptor resident when it runs again may save most of it. P5: four round trips and 192 bytes of code; resident while the tile runs the same stage again. About 260 cycles a switch when every switch fetches (§4.6).
- **Q6. Sleep.** Idle tiles spin on the mask line at first. `lr.w.aq` works on a tile's own DMEM, so sleeping would need the setter to also store a wake word into an idle tile's DMEM.
- **Q7. Waking consumers of a shared queue.** When several instances in a cell consume one queue, a commit can wake one of them or all of them. Waking one keeps spurious steps down. Waking all is simpler and can't miss. P2: wake all (§4.3).
- **Q8. Queues to one instance.** Settled (*from user*): `koibl_bind` takes an instance index on either end (§2, §4).
- **Q9. Default instance count.** The default is the number of tiles in a cell (*from user*). Where a proto's tile rectangle is smaller, more instances than tiles that may run them is allowed, since instances are coroutines, but it may not be what a program wants. P1 keeps the user's default and reports what the kvg rewrite shows.
- **Q10. tests/order's concat under jitter.** It deadlocks in about 1 in 100 jittered x86 runs, before M14 too (§4.2). Found in P2: a lost wake-up in `koibl_pool` (§4.3). One unexplained scan failure since, not reproduced.
