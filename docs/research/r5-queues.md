# R5: Queues on HammerBlade without compare-and-swap

**Status:** design study (2026-12-27). Built on the hardware facts in [R3](r3-tile-execution-model.md). Nothing implemented or measured yet; M2 measures every design here.
**Question:** How do we build bounded queues between pipeline stages from what the tiles have? That is: remote stores, remote loads, `amoadd`/`amoswap`/`amoor` on DRAM words, a 1-bit `amoswap` lock in tile memory, `fence`, and `lr.w.aq` sleep.
**Answer:** Four building blocks cover the pipeline's needs:
1. **Single-producer/single-consumer ring in the consumer's tile memory.** The cheapest: the consumer reads locally and can sleep on its tail word.
2. **Several producers into one tile** as one such ring per producer ("lanes"), with a shared doorbell word.
3. **Many-to-many queue in DRAM:** `amoadd` tickets, a credit counter with refunds, and a sequence word per slot, because commits finish out of order.
4. **Work counters** (`amoadd` over an index range) for stages whose whole input is already in memory.

In every design, producers **check space before taking a slot**, so a step never waits for a consumer that hasn't been scheduled. That property is what [R4](r4-forward-progress.md) needs.

## Contents

- [Primitives and their costs](#primitives-and-their-costs)
- [Q1: single-producer, single-consumer ring in tile memory](#q1-single-producer-single-consumer-ring-in-tile-memory)
- [Q2: several producers into one tile](#q2-several-producers-into-one-tile)
- [Q3: many-to-many queue in DRAM](#q3-many-to-many-queue-in-dram)
  - [Why each slot needs a sequence word](#why-each-slot-needs-a-sequence-word)
  - [Space checks without compare-and-swap](#space-checks-without-compare-and-swap)
- [Q4: work counters](#q4-work-counters)
- [Batching](#batching)
- [Spilling a queue to DRAM](#spilling-a-queue-to-dram)
- [Which waits are safe](#which-waits-are-safe)
- [Microbenchmarks for M2](#microbenchmarks-for-m2)
- [Open questions](#open-questions)

## Primitives and their costs

| Primitive | Cost (2×2 board, 20 MHz) | Notes |
|---|---|---|
| Remote store | Posted: the core continues | Counted against a credit limit (CSR 0xfc0) |
| `fence` | Until every outstanding request is acknowledged: about one round trip to the farthest target | `vanilla_core.sv:1416` |
| Wake through `lr.w.aq` | 10 cycles one way, 1 hop (B1) | Only on a word in the sleeper's own tile memory |
| Remote load | One round trip; to a vcache, more on a miss | To measure |
| `amoadd`/`amoswap`/`amoor` on DRAM | One round trip to the vcache, serialized at that bank | To measure. The only shared read-modify-write. |
| `amoswap` on tile memory | 1-bit lock only | Useful for a simple lock, not for counters |

Every queue below is built so that the **common path is posted stores plus local loads**. Round trips are paid once per batch, not per item.

## Q1: single-producer, single-consumer ring in tile memory

Layout, in the **consumer's** tile memory: `data[N]` and `tail`. In the **producer's** tile memory: `head` (the consumer's read position, sent back as credit).

```
producer (tile P)                         consumer (tile C)
-----------------                         -----------------
wait until tail - head_copy <= N - k      sleep: lr.w / lr.w.aq on tail
remote-store k items into C.data[...]     read items locally
fence                                     remote-store head into P.head_copy
remote-store C.tail += k   ── wakes C ──▶
```

- The **fence before the tail store** makes the data visible before the tail moves. Data and tail both go to C along one path, so the fence may turn out to be unnecessary if same-path ordering holds (R3-Q1). That would save a round trip per batch.
- The consumer's loads are local and cost almost nothing. It can sleep on `tail` instead of polling (B1: sleeping is cheaper than polling).
- **Size:** 4 KB of tile memory is shared with the stack ([R3](r3-tile-execution-model.md#local-memory)). A practical ring is 256–1024 B, i.e. 64–256 words.
- Upstream's `bsg_token_queue.h` is this pattern: send and receive counters per producer/consumer pair. Its own comments mark some of its wait conditions as wrong on wrap-around (`bsg_token_queue.h:79, 133`), so our version should use free-running counters compared by subtraction.

## Q2: several producers into one tile

A tile's memory can't do a remote fetch-and-add, so producers can't share a tail. Instead:
- **One Q1 ring per producer ("lanes"),** all in the consumer's memory. With `P` producers and a 1 KB budget, each lane is `1024 / P` bytes.
- **A shared doorbell word:** each producer stores to it after moving its tail. The consumer sleeps on the doorbell, then scans the lanes.
- **Lane order:** the consumer can merge lanes round-robin. If the stage needs a global order (e.g., draw order), the items must carry their key, and order is restored downstream (a sort or ordered merge).

This scales to a few producers per consumer. For many-to-many traffic use Q3.

## Q3: many-to-many queue in DRAM

Layout in DRAM (through the vcaches):
- `slot[N]`, each slot with a **sequence word** `seq` and its payload;
- `tail` and `head` ticket counters;
- `credits` (free slots) and `ready` (committed, unclaimed items).

**Produce k items:**
1. Take credits: `c = amoadd(&credits, -k)`. If `c < k`, refund with `amoadd(&credits, +k)` and don't produce now (yield).
2. Take tickets: `t = amoadd(&tail, k)`. The slots `t … t+k-1` are now this producer's.
3. Wait until each slot's `seq == ticket` (free for this lap). Write each payload, `fence`, then write each slot's `seq = ticket + 1`.
4. `amoadd(&ready, k)`.

**Consume up to k items:**
1. Take ready items: `r = amoadd(&ready, -k)`. If `r < k`, refund the shortfall.
2. Take tickets: `h = amoadd(&head, got)`.
3. For each slot, wait until `seq == ticket + 1` and read the payload. `fence`, then set `seq = ticket + N` (free for the next lap).
4. `amoadd(&credits, got)`.

*Correction (2026-12-28, [bringup.md](../bringup.md) B27):* step 1's credits bound how many items are in flight, not which slots are free. If a consumer stalls between taking ticket *t* and reading it, other consumers can read and refund N credits' worth of later tickets, and a producer then reuses slot *t* for ticket *t + N*. So the producer must wait for the free mark in step 3. That wait is bounded, because ticket *t − N* has already been taken (credits for *t* were refunded only after *t − N + 1* … reads), so its consumer is inside step 3. The first implementation had neither the free mark nor the wait. The CPU runtime caught the overwrite: a consumer spun on a `seq` that had moved on a lap, and an item was lost.

### Why each slot needs a sequence word

Producer A can take tickets 0–7, producer B tickets 8–15, and B can finish first. A counter alone can't say which slots are filled, so each slot carries its own "filled for lap L" marker. This is the per-slot sequence idea from Vyukov's bounded queue and the LMAX Disruptor ([R7](r7-related-work.md)). Those use compare-and-swap to *claim* slots; here `amoadd` does the claiming, and the credit counters keep it bounded.

### Space checks without compare-and-swap

`amoadd(-k)` followed by a refund can briefly drive `credits` negative. Then another producer may see too few credits and back off even though space exists. That costs throughput, never correctness:
- no producer ever takes a ticket without guaranteed space;
- no consumer ever takes a ticket without a committed item behind it, though maybe not *its* slot yet (step 3's wait).

The consumer's wait in step 3 is a wait for a producer that **has already started its step** and is writing. See [Which waits are safe](#which-waits-are-safe).

## Q4: work counters

When a stage's input is a whole array already in memory (scan outputs, a sorted buffer), no queue is needed. Workers claim chunks with `i = amoadd(&next, K)` until `i >= n`. This is CUDA's grid-stride loop made dynamic. The chunk size `K` trades atomic traffic against load balance, and M2 measures it.

## Batching

Every atomic is a round trip to one bank, and all workers serialize on it. So queues move **batches**:
- a producer gathers up to `k` items in local memory and publishes them with one credit/ticket pair;
- a consumer takes up to `k` at a time.

Batching interacts with bounded capacity: a step that emits at most `b` items needs `b` free slots before it starts ([R4](r4-forward-progress.md)), so `k ≤ b ≤ capacity`.

## Spilling a queue to DRAM

The user's decision: spill to DRAM, but keep data on chip when possible. With Q1/Q2 rings in tile memory:
- when the ring is full, the producer **switches to a DRAM overflow ring** (a Q1 or Q3 ring in DRAM) and sets a flag in the consumer's memory;
- if the stage needs FIFO order, all later items go to the overflow ring until it drains, and then the producer switches back;
- if order doesn't matter (keys carried with items), the consumer may read both.

Spilling turns "the producer must wait" into "the producer writes slower memory". It removes waits but costs DRAM bandwidth and memory. [R4](r4-forward-progress.md) discusses when spilling is *needed* for progress, and when it only helps speed.

## Which waits are safe

Every wait in these designs is one of two kinds:

| Kind | Example | Safe? |
|---|---|---|
| Wait for a step that is **already running** and doesn't itself wait on unscheduled work | Q3 consumer waiting for a slot's `seq`; decoupled look-back waiting for a lower ticket | **Yes:** the awaited step finishes in bounded time |
| Wait for work that **may not be scheduled** | A producer waiting for space before taking credits; a consumer waiting for a queue to fill | **No:** if every worker waits this way, nothing runs. Such stages must yield instead of waiting. |

This rule is the bridge to [R4](r4-forward-progress.md).

## Microbenchmarks for M2

| ID | Measures |
|---|---|
| B2 | Remote load, `amoadd` and `fence` latency to each vcache, hit and miss |
| B3 | Q1 ring throughput versus batch size `k`, with and without the fence before `tail` |
| B4 | Q2 with 2–3 producers into one consumer |
| B5 | Q3 throughput with every tile both producing and consuming; credit contention |
| B6 | Q4: `amoadd` chunk claiming versus `K` |

## Open questions

| ID | Question | Where |
|---|---|---|
| R5-Q1 | Is the fence before `tail` needed (same-path ordering, R3-Q1)? | M2 (B3) |
| R5-Q2 | Do any stages need global FIFO order across producers, or do keys always travel with items? | M4 |
| R5-Q3 | Would `amomin`/`amomax`, or a compare-and-swap in the vcache, simplify Q3 enough to be a hardware feature (M6)? | M6 |
