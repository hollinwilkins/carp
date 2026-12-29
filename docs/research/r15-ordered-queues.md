# R15: out-of-order work, in-order joins, and monoid joins

**Status:** plan steps 1-4 built and measured (2026-12-28; step 4, per-curve flattening by tag blocks with a line-count scan in the join, in [bringup.md B28](../bringup.md)): `koibl/include/koibl_order.h`, `tests/order`, and kvg2's `KVG2_ORDER=1`. Results in [bringup.md B24-B26](../bringup.md#r15-out-of-order-work-and-in-order-joins): the joins pass on x86 and the board at 1-4 workers; kvg2 on tickets and joins is byte-identical everywhere, 1-14% faster than `path % G` on the shapes scenes, 21-25% faster on a skewed scene with 2-4 geoms, and 7% faster across four cells in simulation. Line numbers are in our `dependencies/koivg/koivg.h` and the koibl tree.

**Question** (*from the user*, after M5):
- "We need to have queues that can run out of order operations, and then a way to join back together in order."
- "We also need a way to join items that are monoids efficiently. As items come in, there is an operation that can combine neighbors. Multiple disjoint segments are combined using the associative operation on the segments."
- And, before those, on a queue shared by all geoms: it needs "an upper bound of items", producers that "reserve all of the items they need at once", and a queue that "waits until production stops, then reorders".

**Answer:**
- **Two pieces: a ticketed fan-out and an ordered join.** A source gives each item a ticket (its place in the order) from an `amoadd` counter. Any instance takes any ticket and works on it out of order. A join downstream releases what the tickets produced in ticket order.
- **The join is a monoid join.** Each ticket brings a value. The join keeps the disjoint *runs* of consecutive tickets it has seen, each with the in-order combination of its values. A new ticket merges with the run ending just before it and the run starting just after it: at most two combines, O(1) work, and *n* − 1 combines for *n* tickets. The operation must be associative, not commutative.
- **The ordered join of variable-length output is the same join with concatenation as the monoid.** A run's value is a list of chunks (head and tail pointers). Combining two runs links two lists in O(1). Small monoids (counts, sums, transforms) collapse each run to a few words. Sequences become chunk lists. One structure, one progress argument.
- **No reorder step is needed.** The join releases the *head run* (the run that starts at the oldest unreleased ticket) as it grows. Nothing waits for production to stop. That is the difference from "wait, then reorder" and from cuRE's sort of its input queue (below).
- **Memory is bounded and nothing deadlocks if the oldest open ticket never waits on anything but the consumer.** A window *W* caps tickets in flight. Younger tickets take chunks from a pool and block (`KOIBL_BLOCKED`) when it runs low. A small reserve in the pool is kept for the head ticket. Every wait then points at an older ticket, which is [R4's look-back argument](r4-forward-progress.md#decoupled-look-back).
- **For kvg2:** the G×F queues and the `owner[d]` merge become F joins, one per band, and geoms take draws from a counter instead of `path % G`. That is the load balance M5 lacks. Later, the same join gives per-curve flattening its offsets and line numbers by scan (koivg's path monoid, `koivg.h:10392`).
- **The open problem is across cells.** A ticket counter can't be shared across cells: no cell can do atomics on another's memory ([R13](r13-multi-cell.md), `koibl_bridge.c:6`). Dynamic tickets work within a cell. Across cells, tickets must be split statically or handed out by one cell over a bridge ([below](#across-cells)).

## Contents

- [Why: what kvg2 does now](#why-what-kvg2-does-now)
- [Terms](#terms)
- [Fan-out: tickets](#fan-out-tickets)
- [The monoid join](#the-monoid-join)
- [Concatenation: the ordered join](#concatenation-the-ordered-join)
- [Bounds and forward progress](#bounds-and-forward-progress)
- [Where the join runs, without compare-and-swap](#where-the-join-runs-without-compare-and-swap)
- [Monoids koivg needs](#monoids-koivg-needs)
- [Prior work](#prior-work)
- [kvg2 on ordered queues](#kvg2-on-ordered-queues)
- [Across cells](#across-cells)
- [Parallel scans: four to benchmark](#parallel-scans-four-to-benchmark)
- [Plan](#plan)
- [Open questions](#open-questions)

## Why: what kvg2 does now

kvg2 keeps draw order with R11's ordered merge ([R11](r11-koivg-cpu-backend.md#draw-order-the-ordered-merge)):
- geom *g* owns the draws whose path is *g* mod *G* (`tests/kvg2/kvg2.c:588`) and handles them in draw order;
- every geom has a queue to every band, so there are G×F queues (`kvg2.c:595-616`);
- band *f* pops only from `q[owner[d]][f]` for its next draw *d* (`kvg2.c:458`), and moves on at the end-of-group marker (`kvg2.c:463-474`).

What that costs:
- **Static load balance.** One large path stalls its geom however many workers are idle. A band waiting on that geom can't touch other geoms' ready records.
- **G×F queues**, against koibl's limits of 32 queues and 12 stages per cell (`koibl/include/koibl_desc.h:9-10`). Across cells every cross-cell queue adds a `q_p`, a send, a recv and a ring, so the four-cell run (G2F3) needed 12 queues and put 8 stages in cell 0.
- **Paths, not curves, are the unit of work**, because a path's lines must be numbered in order, and flatten numbers them as it walks the path (R14).

## Terms

- **Ticket** *s*: an item's place in the order, 0, 1, 2, …
- **Segment**: what one ticket produces for one join: a value, or a sequence of records. It may be empty.
- **Open / closed**: a ticket is open while its producer may still add to its segment.
- **Run** [*a*, *b*]: consecutive closed tickets the join has combined, with value *m_a* ⊕ … ⊕ *m_b*.
- **Head**: the oldest ticket the join hasn't released, *h*. The head run is the run starting at *h*.
- **Window** *W*: tickets *s* with *h* ≤ *s* < *h* + *W* may be handed out; no others.

## Fan-out: tickets

A **ticketed source** hands out tickets with `koibl_count_claim` (`koibl/device/koibl_queue.h:194`), an `amoadd` on a DRAM word. For kvg2 the ticket is the draw group's first draw index, so no table is needed. Instances of the worker stage claim the next ticket when they finish the last one, so:
- the oldest open ticket is always held by an instance that is working on it (an instance holds one ticket at a time and claims in order);
- any number of instances share the work, with no `path % G`.

The admission check is one load: claim only if the counter is below *h* + *W*, where the join publishes *h* to a DRAM word. Otherwise the step returns `KOIBL_BLOCKED`.

## The monoid join

**State** in a window of *W* slots, slot *s* mod *W*:
- `done[s]`: closed and inserted;
- at a run's first slot: its last ticket and its value;
- at a run's last slot: its first ticket.

This is the usual interval trick: only a run's two ends are kept up to date.

**Insert** closed ticket *s* with value *m*:

```
a = s; b = s; v = m
if s > h and done[s-1]:   a = start_of[s-1];   v = value[a] ⊕ v      // L: the run ending at s-1
if done[s+1]:             b = end_of[s+1];     v = v ⊕ value[s+1]    // R: the run starting at s+1
done[s] = 1; end_of[a] = b; value[a] = v; start_of[b] = a
if a == h: release (below)
```

The combines are in ticket order: L's value, then *m*, then R's. So the monoid needs associativity only. Each insert touches at most three slots and does at most two combines.

**Release**, three kinds:
- **Reduce per group.** When the head run reaches the end of a group (a draw group, a path), emit its value and start the next group. A group boundary needs no special support: the *segmented* version of a monoid (a value plus a "starts a group" flag, combined with the flag resetting the value) is itself a monoid. Keep groups inside the window, or emit a group's partial value when its run reaches *h* + *W* − 1.
- **Exclusive scan.** When the head run [*h*, *b*] grows, tickets *h* … *b* get their prefixes in order: start from the value of everything released so far, then fold in each ticket's own value. That needs each ticket's own value kept until release: *W* values. It is a sequential pass in the join, one combine per ticket.
- **Concatenation.** Hand the head run's chunks to the consumer as they fill ([next section](#concatenation-the-ordered-join)).

Releasing advances *h* and clears the released slots, which lets more tickets be handed out.

## Concatenation: the ordered join

Concatenation of sequences is a monoid with the empty sequence as identity. With chunk lists as values it is cheap:
- a producer writes its records into fixed-size **chunks** taken from the join's pool (DRAM, like Q3's slots);
- a ticket's value is the list of its chunks; combining two runs links the first run's tail chunk to the second's head chunk;
- the consumer reads the head run's chunks in order and returns each to the pool when done.

**The head streams.** The consumer need not wait for the head ticket to close. A full chunk of an open ticket is appended to that ticket's slot; if the ticket is *h*, the consumer reads it at once. So for the oldest ticket the join behaves like a FIFO, and the band can start on a draw group as soon as its first chunk is full. Younger tickets' chunks wait in the pool until their run becomes the head.

**Only references move.** Combining and releasing touch chunk descriptors, never records. cuRE makes the same choice for the same reason: its rasterizer queues hold references into a triangle buffer, so its reordering "only need[s] to move lightweight triangle references" (cuRE §4, p. 140:5).

Chunk size is a tradeoff to measure (R15-Q1): small chunks waste less pool on mostly empty younger segments; large chunks need fewer descriptors and pool operations.

## Bounds and forward progress

**What is bounded:**
- tickets in flight: *W*, so per-ticket state (a geom's deep stack and window) is *W* × its size;
- the join's window: *W* slots (and *W* values for a scan);
- records: the pool, *P* chunks.

None of that grows with the scene.

**What may wait, and on what:**
1. **A producer of a younger ticket** (*s* > *h*) takes a chunk only if more than *R* chunks are free, *R* the head's reserve. Otherwise its step returns `KOIBL_BLOCKED` (with `koibl_yield` if it is mid-flatten) and frees its worker.
2. **The producer of the head ticket** may take any free chunk, the reserve included. It waits only for the consumer to return chunks, which it does as it reads the head's chunks. With *R* ≥ 2 (one chunk being filled, one being read) the head always moves.
3. **The consumer** waits only for the head ticket's next chunk or its close.
4. **A new ticket** waits only for the window, which moves when the head is released.

Every wait points at the head ticket or the consumer. The head ticket is held by a running instance (see [Fan-out](#fan-out-tickets)), and it waits on nothing but the consumer, which waits on nothing but the head. So the wait-for chain always ends, with any number of workers. This is R4's decoupled look-back argument ([R4](r4-forward-progress.md#decoupled-look-back)) with the one change that a younger ticket may be parked mid-work, because blocking frees its worker rather than spinning.

**Several joins.** A kvg2 geom writes a segment into every band's join (most of them empty or small). The globally oldest open ticket *t*₀ may still be younger than some join's head *h_f*, while the band behind that join finishes earlier tickets. But every ticket before *t*₀ is closed, so band *f* can always release up to *t*₀ without help, and then *t*₀ becomes the head there too. So "the oldest open ticket never waits on anything but consumers" still holds, per join.

**Which ticket is the head** is read from the join's published *h*. A producer that reads a stale *h* only thinks it is younger than it is, which is safe (it uses fewer chunks).

## Where the join runs, without compare-and-swap

HammerBlade has no compare-and-swap. DRAM has `amoadd`, `amoswap` and `amoor`; tile memory has only a 1-bit `amoswap` lock ([R3](r3-tile-execution-model.md), `bsg_manycore_endpoint_standard.sv:182-183, 259`). An insert touches three slots, so the options are:

| Option | How | Cost |
|---|---|---|
| **A. In the consumer** | Producers push (ticket, value or chunk descriptor) onto an ordinary Q3 queue. The consumer's step pops them in any order and does the inserts. An instance runs on one worker at a time, so the consumer has exclusive access with no locks. | One small record per chunk through Q3; inserts on the consumer's time |
| **B. A join stage** | As A, but a separate stage does the inserts and emits in order: a scan that feeds several consumers, or a join whose consumer is busy | One more hop |
| **C. Locks per slot** | Producers insert themselves, taking slot locks with `amoswap` in ticket order | Lock traffic on every insert; waits inside a step |
| **D. cuRE's way** | Completion bits plus a consumer-side sort ([Prior work](#prior-work)) | A sort per batch; ordering only, not monoids |

**Recommendation: A**, with B for scans. A is what cuRE's rasterizers do (exclusive access to their own input queue), but with an O(1) insert in place of a radix sort.

## Monoids koivg needs

koivg's GPU backend computes these with whole-buffer scans. Streamed through the join they need no frame-sized buffers:

| Monoid | Where | What it gives |
|---|---|---|
| Path monoid | `kvg__path_monoid_combine`, `koivg.h:10392` (type `:1999`) | Per tag: point offset, transform index, subpath start. The setup per-curve flattening needs (`kvg__flatten_segments_at`, `:12227`) |
| Coverage monoid | `kvg__coverage_monoid_combine`, `:10533` (type `:2036`) | Per draw: coverage index and tag bits (kvg2's draw groups use `kvg__coverage_tag_previous`) |
| Draw and layer monoids | `:10641`, `:10722` | Draw and layer offsets |
| Line count (sum) | new | Each curve's first line number: the exclusive scan of lines per curve. Replaces the GPU's bump counter (`kvg__lines_alloc`, used at `:12571`), whose line numbers depend on thread timing |
| Bounding box (min/max) | GPU: atomic min/max on `bboxes` | Per path. The vcaches have no `amomin`/`amomax` ([R3](r3-tile-execution-model.md)), so a join is the natural way to combine them here |
| Concatenation | this note | Ordered tile records to the bands |

## Prior work

**GRAMPS** (Sugerman et al., TOG 28(1), 2009):
- Queues are "strictly FIFO by default". A graph may tag a queue unordered, because "maintaining FIFO order limits parallelism within instanced stages and incurs costs associated with tracking and buffering out-of-order packets" (§3.3, p. 4:5).
- Shader stages keep order by **prereservation**: GRAMPS reserves output packets as input packets arrive, so "the commit order of output packets corresponds exactly to the order of input packets" (§3.3.3, p. 4:5). That is the user's "reserve all at once"; it works because a shader instance's output size is fixed.
- The Direct3D graph gives each input a sequence number, and "a singleton ReOrder (RO) stage" restores total order before the rasterizer (§4.1, p. 4:7).
- Ordered queues cost memory: "when instances complete out of order … GRAMPS cannot make their output available downstream or reclaim it until the missing stragglers arrive" (§6, p. 4:9).

The monoid join differs in two ways: segment sizes are variable (koivg's tiles per draw are not known before the walk), and the head streams, so a straggler holds back only what is behind it, within the window and pool.

**cuRE** (Kenzel, Kerbl, Schmalstieg, Steinberger; TOG 37(4), 2018), §4 "Primitive order", pp. 140:5-140:7:
- Geometry blocks add triangles to rasterizer queues in arbitrary order. "We cannot afford the bandwidth for a fragment reorder buffer", so order is restored *before* rasterization, by the rasterizer, which has "exclusive access … to its input queue".
- Completion is tracked with a bitmask ring, one bit per primitive, set when a primitive is queued or culled. The lowest unset bit gives *p_arr*: everything below it is accounted for. "A simple counter is not a viable alternative … as updating it would require serialization."
- The rasterizer sorts its queue by primitive id with a block-wide radix sort in a sliding window, and consumes only up to the complete prefix *p_rdy*.
- Restoring primitive order "costs up to 20% of performance" (§7, p. 140:9).

cuRE's *p_arr* is exactly a monoid join over "done" flags: the end of the head run. The difference is that its join is a scan for the first zero bit, and the order is restored by sorting references. The monoid join inserts in O(1) and orders by construction, so it never sorts.

**Decoupled look-back** (Merrill and Garland, 2016): a single-pass scan where partitions are claimed in ticket order and each waits on its predecessors. Measured on our tiles at 31.3, 18.6, 14.9 and 13.0 cycles per element with 1-4 workers ([bringup.md B9](../bringup.md); `bench/manycore/scan_lookback`). It is faster than a join when tickets finish nearly in order, but it can't park a ticket mid-work: a partition that waits holds its worker. The join tolerates any completion order and any parking.

**Parks** (bounded-buffer deadlock in reconvergent graphs; [R4](r4-forward-progress.md#joins)): the ordered join is R4's "make the join independent: carry keys with items and merge later", with the bound on skew set by *W* and the pool.

## kvg2 on ordered queues

```
counter ──tickets──> geom[G] ──chunks of tile records, by band──> join[f] ──in order──> band[f]
                       (any draw group)                           (one per band, in band f's step)
```

- **geom**: claims the next draw group (ticket = its first draw) when the window allows. Flattens and tile-walks as now, writing each tile record into the chunk of the record's band. Pushes a chunk descriptor to that band's input queue when a chunk fills, and closing descriptors to every band at the end of the group (the end-of-group marker, now carrying the ticket).
- **band**: pops descriptors in any order, inserts them (option A), and reads the head run's chunks. At each group's close it sorts, draws strips and blends as now.
- **Queues:** F input queues and F pools, instead of G×F queues. *G* is limited only by stages per cell.
- **Memory:** the band still collects a whole group before sorting (R14: the per-draw, per-row barrier), so its record buffer stays. The pool adds *P* chunks per band, and *W* bounds the geoms' stacks and windows as now.

## Across cells

Atomics never cross a cell: a tile's DRAM addresses reach only its own cell, and tile memory takes remote loads and stores but no `amoadd` (`koibl/device/koibl_bridge.c:6-14`). What crosses is a bridge, a single-producer single-consumer ring in one tile's memory in the receiving cell, where `send` writes the frames and `tail` and `recv` writes `head`, each word with one writer (`koibl_bridge.c:369-414`). So:

- **Tickets are dynamic within a cell and split statically between cells.** Each cell that runs producers has its own counter. Its local numbers 0, 1, 2, … map to global tickets by a fixed split the host computes before the run: blocks of *K* draw groups dealt round robin to the producer cells (with two producer cells and *K* = 4: groups 0-3 to cell 0, 4-7 to cell 1, 8-11 to cell 0, …). Interleaving, not contiguous ranges, keeps every cell near the ticket the consumers need next; *K* trades how far the cells drift apart against per-block overhead. Blocks could also be cut by estimated cost (path tags) rather than count.
- **Each producer cell joins its own tickets before they cross.** A cell runs one join per consumer; its output, that cell's tickets in order, is an ordinary queue that crosses through a bridge. The join's owner can be the bridge's `send`, fused, to save a stage.
- **The consumer merges ordered streams by the fixed split.** Ticket *t* comes from cell (*t* / *K*) mod *cells*, so the consumer reads that cell's stream until *t*'s end marker. This is R11's ordered merge, with its proof ([R11](r11-koivg-cpu-backend.md#why-the-merge-cant-deadlock)), at cell granularity.
- **Rings stay plain FIFOs.** Only already-ordered streams cross, so the front of a ring is never a younger ticket waiting on pool space while the head is stuck behind it (the problem a pool in the consumer's cell would have).
- **Wiring is all-to-all.** Every producer cell has a ring to every consumer (any path can touch any row): *P* × *C* rings and, in each consumer's cell, *P* recvs. With koibl's 12 stages per cell that fits one band per band cell up to 10 or so producer cells; more bands per cell need one ring per (producer cell, consumer cell) pair with frames tagged by band, demultiplexed by one recv. Much larger machines would want a two-level exchange.
- **Balance between cells is static.** A slow block in one cell stalls every consumer at that block once the other cells' windows and rings fill.

With one producer cell (kvg2's `KVG_SPREAD`: geoms in cell 0, bands in cells 1-3) no split is needed: every ticket is dynamic in cell 0, the order stages live in cell 0, and their output queues are bridged to the bands like any other cross-cell queue. That is what plan step 3 builds.

## Parallel scans: four to benchmark

A monoid join has one owner, so one tile at a time does every insert and
release. The producers already compute the values in parallel; the owner
does the bookkeeping, one queue pop, an insert of at most two combines, and
a release of one more combine per ticket. That is a bottleneck only when
tickets are small and the combine is cheap, so the owner's fixed cost per
ticket outweighs a producer's work (R15-Q3).

*From user* (2026-12-29): "I think 1 and 2 would be good implementations to
benchmark against each other, in addition to the existing implementation."
The three for a monoid join, then a fourth for concatenation:

| | Name | How | Serial part | Order of results |
|---|---|---|---|---|
| **J** | The join (today) | A producer sends (ticket, value) per ticket; the owner inserts and releases an exclusive scan | everything but the values | in order, from the owner |
| **R** | Reduce, scan, propagate | A producer combines a block of *K* items and writes their local prefixes in place; the owner (J) scans the block totals; a propagate stage with many instances adds each block's prefix to its items | one ticket per *K* items | any order, per block |
| **L** | Decoupled look-back | No owner. A producer publishes its block's total with flag A, walks back over its predecessors until a flag P, publishes its inclusive prefix with P, and writes its items | none; a walk per block | any order, per block |

**L in koibl:**
- **Each descriptor word has one writer, so it needs no compare-and-swap.**
  The flag shares the word with a value of 30 bits or less, as in
  `scan_lookback`; a wider value is written first, then `koibl_fence`, then
  the flag.
- **A waiting producer parks.** It returns `KOIBL_BLOCKED` after
  `koibl_yield_on` the word it reads, so it doesn't hold its worker. That
  answers the objection under [Prior work](#prior-work), with the
  following argument. Call *t* the oldest ticket without flag A. Every
  ticket before *t* has published its total, so *t*'s walk reaches ticket
  0's P without waiting. The walk may be long (up to the window), but it
  always ends. Its producer is running, since an instance holds one ticket
  and claims in order. So the wait-for chain ends at *t*, as for the join
  (see [Bounds and forward progress](#bounds-and-forward-progress)).
- **The window** is kept as for the join: descriptors in a ring of *W*
  slots, a ticket claimed only once the slot's previous ticket has P.
- **Across cells it doesn't work as is:** a walk reads its predecessors'
  words with loads, and DRAM addresses reach only their own cell. Within a
  cell, then, with the [per-cell split](#across-cells) between cells.

**R** is the join with tickets *K* times coarser and a stage added after
it. Per-curve flattening does the first part already (B28). Its release
still adds the line-count prefix to the records in the owner, which R
moves into the propagate stage.

**W, scan the lengths, then write in place** (*from user*, 2026-12-29:
"option 4 would be good to add to the benchmark"). For concatenation, when
the output is a buffer rather than a stream. The ordered join
(`koibl_cjoin`) has one owner read every chunk, in order. W instead scans
only the segments' lengths, a monoid, by J, R or L. Each producer then
writes its records straight to its offset in the output, in parallel, and
no record passes through the owner.
- **The length must be known before writing.** For koivg it isn't (tiles
  per draw are found by the walk), so W has two forms to measure:
  - **W2, two passes:** count, then write once the offset is known. The
    work is done twice.
  - **W1, one pass and a copy:** write into the producer's own scratch,
    then copy to the offset. A copy of every record, by many tiles at once.
- **The head still streams if the consumer watches the scan:** everything
  below the scan's complete prefix is written, or will be once its
  producer's copy ends, so a done count per ticket says how far the
  consumer may read.
- **The output is bounded by the whole result, not by the pool.** The
  join's pool bounds records in flight to *P* chunks; W's buffer holds
  every record, so it fits results the host can size before the run.

**What to measure.** A koibl graph benchmark: an exclusive scan of *N*
values in DRAM into an output array, checked against a sequential scan, in
three graphs, J, R and L. For W, a second benchmark: an ordered
concatenation of variable-length segments (some empty, some long) into an
output array, checked against a sequential concatenation, with the ordered
join against W1 and W2 (each with its best length scan). Swept:
- block size *K*: 1, 16, 256 (J's *K* = 1 is today's prefix-sum example);
- producers: 1 up to the workers in the cell;
- work per item, even and uneven (a few items 100 times slower), because
  L's walks wait when tickets finish out of order and J's don't;
- segment lengths, for W: their spread, and the fraction that are empty;
- the monoid: a 32-bit add, and a wider one with a costlier combine (an
  affine map, or kvg2's path monoid).

Report cycles per element (per record for W), the owner's share of busy
cycles (J, R, the ordered join), the walk length and its DRAM loads (L),
the memory each needs (W's buffer against the join's pool), and each
variant's code size. Run on
the CPU runtime for correctness, then the simulator for cycles, one run at
a time. The raw `scan_lookback` (B9) is the floor for L without koibl's
stage costs.

## Plan

1. **Join library** (`koibl/device/koibl_join.h`): window, insert, release for a value monoid and for chunk concatenation, running in a consumer's step (option A). Tests in the style of `bench/manycore/q_mpmc`:
   - an exclusive scan of integers, tickets completed in a random order by several producers, against a sequential scan;
   - concatenation of variable-length segments (some empty, some longer than the pool's free space), against sequential output;
   - a test that the head always moves with the pool at its reserve.
2. **kvg2 on ordered queues**: ticketed geoms and F joins, byte-identical against the current kvg2 and koivg, on x86 and the board. Compare cycles with G×F, and per-scene imbalance (a scene with one large path).
3. **Across cells**: per-cell joins and a static split between cells, in the simulator.
4. **Per-curve flattening** (done, B28): tickets for blocks of K path tags; each block replays its path's state up to its first tag (rather than reading it from the path-monoid scan, so the lines are bit-identical to koivg's CPU flatten), and the join's release adds the line-count scan to the records' line numbers.

What was built differs from the plan in small ways:
- the concatenation join walks per-ticket chunk lists from the head (no run merging is needed when the value is a list released in order); run merging is in the monoid join;
- every join's owner is a separate stage (option B) in kvg2, so the same graph works across cells, where the band can't read cell 0's pool;
- a join's window size is written by the host with h, because producers read it before the owner's first step.

## Open questions

| ID | Question | Where it gets answered |
|---|---|---|
| R15-Q1 | Chunk size, pool size *P* and reserve *R* for kvg2's records: what is the cost in cycles and memory? | Plan step 2 |
| R15-Q2 | Window *W*: how far ahead must geoms run to hide one slow draw group? | Plan step 2 |
| R15-Q3 | Is an insert on the band's time (option A) cheap enough, or does it need its own stage (B)? | Plan steps 1-2. **Partly answered** (M10 §5.1, the scan benchmark): a join owner pays about 700 cycles per ticket on the tiles, a bottleneck only for tickets of one item; from 16 items per ticket it is out of the way. |
| R15-Q4 | Across cells: per-cell joins plus a merge, or a reserve per sending cell in one join? Static ticket split, or a ticket bridge? | Plan step 3 |
| R15-Q5 | Per-curve flattening: does the path-monoid scan plus line-count scan beat per-path flattening once geoms balance by cost? | Answered (B28): yes on uneven paths, 9–10% with 3–4 geoms at K = 16; +2% with one geom; no change when paths fit one block |
| R15-Q6 | Which scan is fastest, and where: the join (J), reduce-scan-propagate (R) or decoupled look-back (L), by block size, producers, unevenness and monoid? And for concatenation, the ordered join or writing in place after a length scan (W1, W2)? | [Parallel scans](#parallel-scans-four-to-benchmark). **Answered** (M10 §5): no single winner. Look-back (L) is 12–20% faster than the join for even work and 4.3× at one item per ticket, but up to 2.6× slower with uneven work. R never pays. For concatenation, W1 beats the join by 43% on near-even lengths and ties it on very uneven ones; W2 loses to both. |
