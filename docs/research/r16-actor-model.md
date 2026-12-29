# R16: koibl as an actor system: what to take from Akka

**Status:** first pass (2026-12-28), from koibl's source and the Akka documentation. Nothing here is built. The Akka facts were checked against the Akka 2.11 docs (doc.akka.io), and each one cites the page it comes from. Not checked, so not used here: the release that added `MergeSequence`, the default buffer size of an `.async` boundary, and the Erlang VM's reduction budget.

**Question** (*from the user*): "What we are building is very similar to an actor model. The Akka actor model has very well defined patterns for routing and distributing messages. It also has a very tunable scheduler depending on workload. I am wondering what we can take from that world and apply to this project."

**Answer:**
- **The mapping is close, with one big difference.**
  - A koibl stage instance is an actor: private state (its State), one step at a time (its claim), driven by what is in its input.
  - A koibl queue is a bounded mailbox. A koibl worker tile is a dispatcher thread.
  - The difference: koibl is bounded and static. Every queue has a capacity, a step reserves its output room before it runs, and the graph is fixed before the run. Those are the rules that make koibl deadlock-free ([R4](r4-forward-progress.md)). Akka's mailboxes are unbounded by default, and actors are created at run time.
- **Two of Akka's routers koibl already has, under other names.**
  - kvg2's ticketed geoms are a *balancing pool*: routees share one mailbox, so whichever is idle takes the next message.
  - The R15 concatenation join is Akka Streams' `MergeSequence`: it merges partitioned streams of indexed elements back into index order.
  - The G×F queues are the per-pair FIFO guarantee: messages from one actor to another arrive in order.
- **What is worth taking is the scheduler's knobs and the routing vocabulary.**
  - *Throughput*: messages an actor handles before its thread moves on (Akka default 5). koibl handles 1 step per claim. On tiles with a 4 KB I-cache and 48.8 KB of kvg code, running a stage longer could pay directly (B4: a full I-cache refill costs about 4,400 cycles).
  - *Dispatchers per actor*: koibl could dedicate tiles to stages (affinity).
  - *Resizers* that pick a pool's size from measurements: koibl sweeps G, F, K and W by hand.
  - *Priority and control-aware mailboxes*: the oldest ticket first.
  - *Parking idle threads*: koibl spins.
  - *Operator fusion with explicit async boundaries*: fewer queues, and fewer of koibl's 12 stage slots used.
- **What not to take:**
  - unbounded mailboxes;
  - blocking sends with a timeout (a step must never wait, R4 rule 1);
  - at-most-once delivery and dead letters (koibl loses nothing);
  - supervision and restart (tiles don't fail the way services do);
  - spawning actors at run time.
- **The research question this opens:** can koibl's scheduler be made *tunable by workload*, as Akka's is, without giving up the R4 guarantees? And can routing become a graph-level choice that the runtime lowers to the cheapest queue that keeps the guarantees? (A partition router needs no MPMC queue: it can use SPSC rings, which avoids [B27](../bringup.md)'s 18% Q3 cost.)

## Contents

- [The mapping](#the-mapping)
- [Where koibl already matches Akka](#where-koibl-already-matches-akka)
- [What to take](#what-to-take)
- [What not to take](#what-not-to-take)
- [Where koibl differs from actors on purpose](#where-koibl-differs-from-actors-on-purpose)
- [Plan](#plan)
- [Open questions](#open-questions)
- [Sources](#sources)

## The mapping

| Akka | koibl | Notes |
|---|---|---|
| Actor (state, behaviour, one message at a time) | Stage instance: State in DRAM, the step function, the claim word (koibl.h's worker loop, `amoswap` on `claim`) | koibl's "one at a time" is a claim any worker can take. Akka's is a mailbox scheduled on one dispatcher thread at a time. |
| Message | A queue item (a 32-bit word) or a record of words | koibl moves words; large data stays in shared memory (pools, the scene) |
| Mailbox | Input queue (Q3 MPMC in DRAM, koibl.h's queues) | Always bounded, and possibly shared by several instances |
| Dispatcher and its threads | The worker tiles running `koibl_worker` | One dispatcher per cell. Every worker serves every stage. |
| `throughput` (messages per actor per turn) | 1 step per claim; a step pops up to its batch and emits up to its bound | Pass 0 of the scan prefers full batches (`koibl_batch`) |
| Router: pool or group | Hand wiring in the host code: G×F queues, ticket counters | No router abstraction in koibl yet |
| Backpressure (Akka Streams demand, `request(n)`) | Credits: a step reserves `bound` slots on every output first | koibl's is per step, and it is never a wait: no room, no run |
| Asynchronous boundary (Streams `.async`) | Every queue | koibl has no fusion, so every edge is a queue |
| Remoting, cluster | Cells; send → ring → recv bridges (koibl.h's tile bridges) | Placement by `koibl_place`; static |
| Cluster sharding (entities by shard id) | `band_cell(f)`, static `path % G`, the static ticket split between cells (R15) | No coordinator, no rebalancing |
| Supervision | None. Errors are flags in State; the CPU runtime has a deadlock watchdog | |

## Where koibl already matches Akka

- **Balancing pool = tickets, or one shared queue.** In Akka's BalancingPool "all routees share the same mailbox", so an idle routee takes the next message ([routing](https://doc.akka.io/libraries/akka-core/current/routing.html)). That is a koibl Q3 queue with several consumer instances, and it is R15's ticket counter. Both were the fix for M5's static `path % G`.
- **`MergeSequence` = the concatenation join.** Akka Streams' `MergeSequence` merges "a linear sequence partitioned across multiple sources". Each element carries an index that starts at 0 with no gaps, and the operator emits as soon as the next expected index is present ([MergeSequence](https://doc.akka.io/libraries/akka-core/current/stream/operators/MergeSequence.html)). R15's `koibl_cjoin` is the same contract, with bounded memory: the window W, a chunk pool, and a reserve for the head ticket.
- **`mapAsync` vs `mapAsyncUnordered` = ordered and unordered fan-out.** `mapAsync(parallelism)` runs up to `parallelism` elements at once and keeps upstream order in its output; `mapAsyncUnordered` emits in completion order ([mapAsync](https://doc.akka.io/libraries/akka-core/current/stream/operators/Source-or-Flow/mapAsync.html)). kvg2 with `KVG2_ORDER=1` is `mapAsync(G)` over draw groups, with W as the parallelism bound.
- **Per-pair ordering = the G×F queues.** Akka guarantees only that "for a given pair of actors, messages sent directly from the first to the second will not be received out-of-order" ([message delivery reliability](https://doc.akka.io/libraries/akka-core/current/general/message-delivery-reliability.html)). kvg2's first design gave each (geom, band) pair its own queue for exactly that guarantee, and needed `owner[d]` to merge.
- **Work pulling = geoms taking tickets.** Akka's reliable delivery has a WorkPullingProducerController, where workers ask for work ([reliable delivery](https://doc.akka.io/libraries/akka-core/current/typed/reliable-delivery.html); marked "may change"). koibl's geoms pull from the counter.
- **`batch`, which folds elements under backpressure, is close to the monoid join.** `batch` folds incoming elements with a seed and an aggregate function while downstream backpressures, and backpressures itself once full ([batch](https://doc.akka.io/libraries/akka-core/current/stream/operators/Source-or-Flow/batch.html)). R15's monoid join folds runs of tickets with an associative operation. The difference: `batch` folds whatever has arrived, and the join folds in ticket order.

So koibl has reinvented a fair part of Akka's routing and Streams vocabulary. Making those pieces first-class would make graphs shorter and choices explicit. The pieces themselves are not new.

*Decision (owner, 2026-12-28):* koibl keeps its own names (stage, queue, pop/emit, cjoin and the rest). Akka's names are used here only for comparison. A new first-class piece taken from Akka gets a koibl-style name.

## What to take

Ordered by expected value for this project: the cost to try, and whether the tiles measure it well.

### T1. Throughput per claim, and stage affinity (the scheduler's knobs)

- **Akka:** `akka.actor.default-dispatcher.throughput`, default 5: "messages an actor processes before the thread moves on". `throughput-deadline-time`, default `0ms` (no deadline), caps the turn in time ([configuration reference](https://doc.akka.io/libraries/akka-core/current/general/configuration-reference.html)). Dispatchers are chosen per actor, and a PinnedDispatcher "dedicates a unique thread for each actor" ([dispatchers](https://doc.akka.io/libraries/akka-core/current/typed/dispatchers.html)).
- **koibl now:** a worker claims a stage, runs one step, releases it, and rescans from the most downstream stage (koibl.h, the worker loop's `koibl_worker`). Every step can land a different stage's code in a 4 KB I-cache, and kvg's tile text is 48.8 KB (B15). A refill costs up to about 4,400 cycles (B4), comparable to a short step.
- **Take:**
  - a per-stage (or per-graph) `throughput` T: run up to T steps on a claim while the stage has work and room;
  - a cycle deadline that bounds the turn;
  - optional affinity: a stage prefers, or is limited to, a subset of a cell's workers.
- **The R4 check:** a longer turn only delays rescans. Every step still reserves before it runs, so no wait is added. Downstream-first priority weakens, and queue occupancy rises, which is a measurable cost.
- **Measure:** kvg2 and g1_koibl on the board, T in {1, 2, 4, 8}, with affinity on or off. Watch cycles, steps, queue high-water marks, and I-cache misses if a counter can be read. Try it on the CPU runtime first, for correctness.

### T2. Routers as graph constructs, lowered to the cheapest queue

- **Akka:** the routing logics are RoundRobin, Random, SmallestMailbox, Broadcast, ScatterGatherFirstCompleted, TailChopping and ConsistentHashing ([routing](https://doc.akka.io/libraries/akka-core/current/routing.html)). A *pool* router creates its routees; a *group* router addresses routees created elsewhere.
- **koibl now:** routing is host code. kvg2 builds G×F queues, an owner table, counters, pools and joins by hand, and switches between them with `#if`.
- **Take:** a koibl-level router a graph declares, which the runtime lowers:

| Router | koibl lowering | Queue it allows |
|---|---|---|
| balancing (shared) | one queue, n consumers; or a ticket counter | Q3 MPMC (needed) |
| partition (consistent hash by key) | n queues, one per routee: kvg2's rows → bands | One producer per queue: SPSC rings or Q2 lanes, cheaper than Q3 |
| round robin | n queues, producer-side index | as partition |
| broadcast | every routee's queue (end-of-group markers) | as partition |
| ordered merge (`MergeSequence`) | R15's concatenation join | pool + join |
| ordered fold | R15's monoid join | join |

- Partition is where the cost lies. With one producer and one consumer per queue, Q3's credits, tickets and free marks (B27: +18% on g1_koibl) aren't needed at all, and a Q1 ring or Q2 lane is enough. koibl decides the queue kind from the router instead of always using Q3.
- **Measure:** kvg2's band input as partition rings against Q3; g1_koibl's bin → acc edge (a partition by key) the same way.

### T3. Idle parking

- **Akka:** an idle dispatcher's threads are parked by its executor (fork-join or thread pool; [dispatchers](https://doc.akka.io/libraries/akka-core/current/typed/dispatchers.html)).
- **koibl now:** an idle worker rescans in a loop, and every scan reads each stage's `done`, `claim`, `pending` and queue counters in DRAM. A geom out of chunks returns `KOIBL_BLOCKED` and is rescanned. B25 counted up to 2.9M refused pool takes in one run. On 4 tiles this is wasted vcache bandwidth. On 128 it becomes contention on exactly the lines everyone polls.
- **Take:** a worker that finds nothing sleeps on a doorbell word in its own DMEM (`koibl_wait_change` in koibl.h's tile primitives, already used by Q1). A commit to a queue with a sleeping consumer rings it with one remote store. A pool `give` rings a starved producer.
- **Measure:** at 4 tiles, only that nothing slows down. The real measurement is at scale (R12): vcache requests per frame and cycles, with and without parking.

### T4. Priority: oldest ticket first, control messages first

- **Akka:** UnboundedPriorityMailbox and UnboundedStablePriorityMailbox (FIFO among equal priorities); UnboundedControlAwareMailbox delivers `ControlMessage`s first ([mailboxes](https://doc.akka.io/libraries/akka-core/current/typed/mailboxes.html)).
- **koibl now:**
  - The scan order is fixed, downstream first.
  - R15's pool keeps a reserve for the head ticket, a priority by age in memory, not in scheduling.
  - Young geoms spin on a full pool (the "starved" counts) while the geom holding the head ticket waits its turn in the scan.
- **Take:** a scheduling priority. The worker first tries the stage instance holding the oldest ticket in flight (for kvg2, the geom whose ticket equals `join.h`), then scans as now. Markers and closes are already small. "Control first" would only matter in a shared queue.
- **Measure:** skew-256-512 at 4×2 and 3×3, where B25 and B28 saw the most starvation. Watch cycles and the starved count.

### T5. Resizing and online tuning

- **Akka:** a pool router can resize itself. DefaultResizer (`lower-bound`, `upper-bound`, `pressure-threshold`, `rampup-rate`, `backoff-threshold`, `backoff-rate`, `messages-per-resize`) reacts to pressure, and OptimalSizeExploringResizer explores pool sizes using performance metrics. Both are off by default, and only one can be on ([configuration reference](https://doc.akka.io/libraries/akka-core/current/general/configuration-reference.html)).
- **koibl now:** G, F, the curve block K, the window W and the line window L are compile-time constants found by sweeps (`KVG_CONFIGS`; B21, B25, B28). The best G×F differs by scene: on skew, 4×4 is best and 4×2 is 60% slower.
- **Take:** koibl can't add instances during a run, but it can cap how many instances of a pool are *active* (the window W is already such a cap for tickets). It can also retune between runs, and rendering has many frames. An exploring tuner across frames sets the active G, W and K from the last frames' cycles and queue pressure, the way OptimalSizeExploringResizer does across messages.
- **Measure:** a sequence of frames of one scene: frames until the tuner settles, and its cycles against the best fixed config from the sweep.

### T6. Fusion with explicit asynchronous boundaries

- **Akka Streams:** operators are fused onto one actor, and auto-fusing has been on unconditionally since 2.5 (the setting "does not have any effect"). `.async` marks an asynchronous boundary ([stream configuration](https://doc.akka.io/libraries/akka-core/current/general/stream/stream-configuration.html)).
- **koibl now:**
  - Every stage edge is a queue, and a cell holds at most 12 stages (`KOIBL_MAX_STAGES`).
  - Fusion is done by hand when it matters. R15 suggests fusing a join's owner into a bridge's `send`, and kvg2's geom does flatten and tile walk in one stage.
- **Take:** a 1:1 edge between two stages with one instance each could be fused by the graph builder into one stage that calls both steps. The output bound of the first is the input of the second, so there is no queue, no claim, and one stage slot instead of two. A queue stays wherever the graph marks an async boundary, or wherever instance counts differ.
- **Measure:** kvg2's order → band edge (one order per band) fused against unfused.

### T7. Sharding across cells

- **Akka:** Cluster Sharding places entities by a shard id taken from the message. The default shard id is `abs(hashCode(entityId)) mod number-of-shards`. `LeastShardAllocationStrategy` puts a new shard in the region with the fewest, and rebalancing moves shards from the most loaded regions to the least ([cluster sharding](https://doc.akka.io/libraries/akka-core/current/typed/cluster-sharding.html)).
- **koibl now:** everything across cells is static: `band_cell(f)`, R15's planned fixed ticket split, the bridge wiring. R15 notes that a slow block in one cell stalls every consumer at it.
- **Take:** a coordinator in one cell hands out ticket *blocks* to producer cells over bridges, as a shard coordinator allocates shards. A cell that drains its block asks for another. Order is unaffected: each block is still joined in its cell and merged by ticket. This is R15-Q4's "ticket bridge" option, with sharding's vocabulary and allocation policies.
- **Measure:** only meaningful at several cells, so it waits for R12.

## What not to take

- **Unbounded mailboxes, and bounded ones that block the sender.**
  - Akka's default mailbox is unbounded.
  - Its bounded mailbox blocks the sender for up to `mailbox-push-timeout-time` (default 10 s).
  - NonBlockingBoundedMailbox drops to dead letters instead ([mailboxes](https://doc.akka.io/libraries/akka-core/current/typed/mailboxes.html), [configuration reference](https://doc.akka.io/libraries/akka-core/current/general/configuration-reference.html)).
  - koibl's progress argument needs bounded queues, a reservation before every step, and a step that never waits (R4).
- **At-most-once delivery and dead letters.** koibl's queues lose nothing. The stages count on that, and so do the byte-identical checks.
- **Supervision and restart.** In Akka a failed actor is restarted by its parent. A koibl step that fails is a bug or a hardware fault, and restarting it would hide the bug. The useful part is error *propagation*: a stage reporting a fault to the host with its state, which the CPU runtime's watchdog dump begins to do.
- **Spawning at run time, and addressing.** koibl's graph is fixed before the run, because its descriptor, queue layout and stage cache are fixed in DMEM. Dynamic actors would need dynamic queue allocation, and the R4 argument for a graph that can change. That is not worth it before T1–T5 are measured.

## Where koibl differs from actors on purpose

- **Shared memory alongside messages.** Actors share nothing. koibl stages share the scene, the target, chunk pools and joins in DRAM, and only small descriptors and markers move through queues. R15's joins rely on it: a chunk is written once and handed over by index. On a manycore with a shared DRAM space this is the cheap way to move data. The actor discipline is kept for *control*: who may touch a chunk, and when, is decided by messages.
- **Determinism.** Akka gives no order across senders. koibl's kvg pipeline must be byte-identical to koivg, so whatever crosses instances out of order is put back in order by a join. Koibl graphs behave more like Kahn process networks with bounded channels (deterministic, whatever the schedule) than like actors. The joins are what restore that determinism after an out-of-order fan-out. *From Claude*, not checked against the KPN literature for this note: Kahn (1974) and Parks's bounded scheduling of process networks (1995) are the theory to read before claiming more.
- **The scheduler is the program's.** Akka's dispatcher is tuned by configuration. koibl's worker loop is small enough (134 lines) that tunables like T1 and T4 are a few lines each, and every change can be checked by the CPU runtime's interleaving tests before the board.

## Plan

1. **T1 (throughput and affinity).**
   - A `throughput` per stage in `koibl_batch`'s style (`koibl_throughput(s, T)`), honored by the worker loop and the CPU runtime. Affinity as a worker mask per stage.
   - Measure kvg2 (shapes-16-256 sweep, skew, 1024-512) and g1_koibl on the board.
   - It is the cheapest change, and the I-cache gives it a direct mechanism to show.
2. **T4 (oldest ticket first).** A hint word per join (the head ticket's instance), read first by the scan. Measure on skew at 4×2 and 3×3.
3. **T2 (routers).**
   - `koibl_router_new(g, kind, n)`, with partition lowered to rings.
   - Rewrite kvg2's wiring on it, and check the image stays byte-identical.
   - Measure partition rings against Q3.
4. **T6 (fusion)** in the graph builder, measured on order → band.
5. **T5 (frame-to-frame tuning)**, once kvg2 renders sequences of frames.
6. **T3 (parking) and T7 (sharding)** at scale, with R12.

Each step: CPU runtime first (`scripts/koibl-cpu-test.sh` with jitter), then the board, results as B-entries in [bringup.md](../bringup.md).

## Open questions

| ID | Question | Where it gets answered |
|---|---|---|
| R16-Q1 | Does running a stage for T steps per claim pay for itself on the tiles (I-cache, claims) more than it costs in queue occupancy and downstream-first order? | Plan step 1 |
| R16-Q2 | Which kvg2 stages benefit from affinity, and does pinning lose the balance that free claims give? | Plan step 1 |
| R16-Q3 | Does scheduling the oldest ticket's geom first remove most of the pool starvation? | Plan step 2 |
| R16-Q4 | How much of B27's Q3 cost do partition routers remove from real graphs? | Plan step 3 |
| R16-Q5 | Can a frame-to-frame tuner match the best fixed (G, F, K, W) from a sweep, and how many frames does it take? | Plan step 5 |
| R16-Q6 | At 128 tiles, how much DRAM traffic is idle scanning, and does parking recover it? | Plan step 6, with R12 |

## Sources

Akka documentation (Akka 2.11, doc.akka.io, read 2026-12-28):
- Dispatchers: https://doc.akka.io/libraries/akka-core/current/typed/dispatchers.html
- Configuration reference (dispatcher throughput, resizers, mailbox defaults): https://doc.akka.io/libraries/akka-core/current/general/configuration-reference.html
- Classic routing (router logics, pool vs group, BalancingPool): https://doc.akka.io/libraries/akka-core/current/routing.html
- Typed routers: https://doc.akka.io/libraries/akka-core/current/typed/routers.html
- Mailboxes: https://doc.akka.io/libraries/akka-core/current/typed/mailboxes.html
- Message delivery reliability (per-pair ordering): https://doc.akka.io/libraries/akka-core/current/general/message-delivery-reliability.html
- Streams `mapAsync`: https://doc.akka.io/libraries/akka-core/current/stream/operators/Source-or-Flow/mapAsync.html
- Streams `MergeSequence`: https://doc.akka.io/libraries/akka-core/current/stream/operators/MergeSequence.html
- Streams `batch`: https://doc.akka.io/libraries/akka-core/current/stream/operators/Source-or-Flow/batch.html
- Stream configuration (fusion): https://doc.akka.io/libraries/akka-core/current/general/stream/stream-configuration.html
- Cluster sharding: https://doc.akka.io/libraries/akka-core/current/typed/cluster-sharding.html
- Reliable delivery (work pulling): https://doc.akka.io/libraries/akka-core/current/typed/reliable-delivery.html

Licensing, for anyone who wants to read Akka's source: Akka is under the Business Source License 1.1 (https://akka.io/bsl/license). Apache Pekko (https://pekko.apache.org/) is the Apache-licensed fork of Akka 2.6.x, made before that change. Read Pekko's source to keep clear of license questions.

koibl: `koibl/koibl.h` (the worker loop, queues, tile primitives and ordered queues; before B29 these were `koibl/device/worker.c`, `koibl_queue.h`, `prim.h` and `koibl/include/koibl_order.h`), `tests/kvg2/kvg2.c`; measurements B4, B15, B25, B27 and B28 in [bringup.md](../bringup.md).
