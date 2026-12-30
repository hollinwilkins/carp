# R18: A library of queue kinds behind one API

*From user* (2026-12-28), after the question of whether emits could write
straight into a queue instead of a buffer: "I think we will want to build a
library of specialized queues like this eventually. And if we can abstract
over their API eventually too, that would be good so that the host can
decide which is most efficient."

Status: direction, not scheduled. This note records what exists, what the
abstraction must keep, and the choices it leaves open.

## Contents

- [What koibl has today](#what-koibl-has-today)
  - [koibl_io: a stage's view of its queues](#koibl_io-a-stages-view-of-its-queues)
- [Candidate kinds](#candidate-kinds)
- [What every kind must provide](#what-every-kind-must-provide)
- [Who chooses](#who-chooses)
- [Dispatch on the tiles](#dispatch-on-the-tiles)
- [Typed handles](#typed-handles)
  - [Handles are koibl_io's per-output blocks](#handles-are-koibl_ios-per-output-blocks)
  - [Kind names](#kind-names)
  - [The rules for a handle](#the-rules-for-a-handle)
  - [Costs to measure](#costs-to-measure)
- [Measuring](#measuring)
- [Open questions](#open-questions)

## What koibl has today

Stages already see one API (`koibl_pop*`, `koibl_emit*`, `koibl_room`,
`koibl_close`) over three transports, each picked by the host from the
graph's shape, not by the stage:

| Transport | Where | Used for | Source |
|---|---|---|---|
| Q3, many-to-many | DRAM, `{seq, value}` slots, credits + tickets | every queue between stages in one cell | `koibl_mpmc` in koibl.h, [R5](r5-queues.md#q3-many-to-many-queue-in-dram), B7 |
| Bridge ring (Q1-style) | one tile's DMEM (`koibl_bridge_arena`), named by global address | queues between cells | koibl.h "bridges", `KOIBL_RING_WORDS`, [R13](r13-multi-cell.md), milestone4.md 4.3 |
| Host ring | DRAM (board) or device memory (cuda-lite) | queues to and from the host stage | `koibl__ring`, `koibl__ring_ops` (`bp_ops`, `hb_ops`, `hm_ops`), [R17](r17-host-queues.md) |

**Only Q3 is a queue a stage touches.** The other two are built in the
graph: the host splits a queue whose producer and consumer are in different
cells into a Q3 queue in the producer's cell, a **send** stage, the ring, a
**recv** stage, and a Q3 queue in the consumer's cell. Host queues are the
same, with send and recv around a host ring (koibl.h, "bridges" and "Tiles:
bridges and host queues"). Send and recv are step functions of reserved
kinds (`KOIBL_KIND_SEND`, `KOIBL_KIND_RECV`) that any worker of their cell
runs: the ring's global address ({01, y, x, byte},
bsg_manycore_arch.h:35-40) reaches the tile that holds it from any tile, so
they need no pinning; their reads are remote loads when they run elsewhere.

- **What that costs:** an extra stage hop and an extra copy on every
  cross-cell and host queue, and scheduling slots for send and recv as if
  they were work.
- **What it buys:** the worker loop and `koibl_io` handle one queue kind,
  so its hot path stays small, which matters in a 4 KB I-cache (M7's
  switch analysis, bringup.md B31).

R5's Q1 (tile-memory ring, B5) and Q2 (lanes, B6) were measured in M1 but
never used between ordinary stages, and Q4 (work counter, B8) claims
indices rather than carrying items. R15's monoid join is a structure a
stage owns, not a queue.

### koibl_io: a stage's view of its queues

Every `koibl_pop`/`koibl_emit` goes through the `koibl_io` the stage is
given. It is not an abstraction over queue kinds; it holds one stage's
inputs and outputs, numbered in `koibl_consume`/`koibl_produce` order, and
the step's bookkeeping:

- **On the tiles** (koibl.h, the tiles' `koibl_io`): `in[i]` and `out[o]`
  point straight at `koibl_mpmc`; per output, `buf[o]` (the step's buffer
  in DMEM), `bound[o]` (room reserved) and `count[o]` (emitted so far);
  and the step's state: `final` (every input ended), `pending`, `coro`,
  `wait`/`watch`/`seen` (what a blocking stage waits on). It is a static
  **at the same DMEM address on every tile** ("The step's koibl_io, at the
  same DMEM address on every tile"), so a blocking stage keeps its `io`
  pointer when it goes on on another tile, whose worker refills it for the
  stage before resuming it. The buffers come from `pool`, also at a fixed
  DMEM address.
- **On the hosts** (the CPU runtime, `koibl_run_host`, the host stage): a
  different struct of the same name. Queues are behind `struct koibl_hio
  *h`, and the host stage reaches its rings through `koibl__ring_ops`,
  the one indirection over transports koibl has. A blocking stage's `io`
  is its instance's own (`s->co_io`) and doesn't move.

`koibl_io` is where a queue library's per-output state would live (see
[Typed handles](#typed-handles)).

So the abstraction exists in a closed form already. The library would
open it up: more kinds, chosen per queue, with a fixed contract.

## Candidate kinds

- **Single-producer, in DRAM, written in place.** The case that started
  this. With one producer nobody else claims tickets, so the producer can
  own `tail` and the stage's emits can go straight to the slots: no tile
  memory buffer and no copy at commit (about one local load and store per
  word saved; the DRAM stores happen either way). With many producers this
  doesn't work, because claiming slots before a step leaves holes that
  consumers taking tickets in order would spin on, for as long as the step
  runs. Most queues have one producer (in examples/prefix-sum, `items` and
  `sums` do; `tagged` has two).
- **Single-producer, single-consumer.** No per-slot sequence words: a
  plain ring with head and tail, so the slots are contiguous and a pop could
  read in place too.
- **Tile-memory rings (Q1, Q2).** Cheapest reads (B5, B6). The ring lives
  in one tile's DMEM, named by global address as the bridges' rings are, so
  it is correct with its consumer on any tile. The cheap reads need the
  consumer on the ring's own tile, which is pinning (R18-Q2); elsewhere its
  reads are remote loads.
- **Broadcast.** Every consumer sees every record (what "publish/subscribe"
  would mean; turned down as names for `koibl_produce`/`koibl_consume`
  because koibl's queues split records). Needs a read position per
  consumer, and credits held back until the slowest has read.
- **Ordered.** R15's ticketed fan-out and join as a queue kind, so a stage
  pops items in index order without owning the join itself.
- **The existing three**, under the same contract.

## What every kind must provide

The contract is what the worker and R4's forward-progress rules
([r4-forward-progress.md](r4-forward-progress.md)) rely on now:

1. **Reserve and unreserve** `bound` words of room before a step, all or
   nothing, so a step's commit never waits on its consumers (R4 rule 2).
2. **Commit** up to `bound` words, and refund the rest. `koibl_emit_n`'s
   records stay contiguous: no other producer's words between them.
3. **Try-pop** up to `max` words, never waiting longer than another tile's
   commit takes.
4. **A cheap "can run" test** for the worker's scan (`has_work`): room for
   every output's bound, or input ready.
5. **End of stream:** a count of open producers, and `koibl_close`.
6. **Statistics:** the high-water mark (`hwm`, `cpu_hwm`).
7. **The CPU runtime and `koibl_run_host`** need each kind too, so x86
   tests keep covering them.

## Who chooses

The host knows, at `koibl__check` time, each queue's producer and consumer
counts, the cells they are placed in, and the capacity. That already decides
Q3 vs bridge vs host ring. A library adds two ways to choose:

- **Automatic** (default): a table from the graph's facts to the kind
  measured fastest for them (one producer → single-producer kind, and so
  on).
- **A hint** at creation, for kinds the host can't infer (broadcast and
  ordered change what consumers see, so they must be asked for), e.g.
  `koibl_queue_new_kind(g, cap, KOIBL_Q_BROADCAST)`. `koibl_queue_new`
  stays as is.

## Dispatch on the tiles

Stage code is compiled before the graph exists, so the kind is known only
at run time. This note adopts [typed handles](#typed-handles); the other
ways to reach the right code, for the generic path and for comparison:

- **A switch on the kind at commit and pop**: one predictable branch per
  commit, not per emit. Emits stay buffered, so this alone can't give the
  in-place kinds their gain.
- **Point `io->buf[o]` into the queue.** For an in-place kind the reservation
  sets the buffer pointer to the next free run of slots in DRAM instead of
  tile memory. `koibl_emit` is unchanged (`io->buf[o][count++] = v`), and so
  is the stage's code. The runs must be contiguous: a ring without
  per-slot sequence words, with the reservation stopping at the ring's end
  (`koibl__emit_wait` already handles a full buffer by committing and
  reserving again). This looks like the best fit.
- **Function pointers per output in `koibl_io`**: an indirect call per emit,
  and more code in a 4 KB I-cache whose hot set is placement-sensitive
  (bringup.md, the M7 switch analysis). Last resort.
- **Plugin-specialized stage variants**: one compile per combination of
  output kinds. Too many combinations, and the graph is built after
  compiling.

## Typed handles

*From user* (2026-12-29): "I wonder if the cost could be mitigated by some
functions like `koibl_c2c_io *koibl_io_get_c2c(koibl_io *io, int port)`,
`koibl_t2t_io *koibl_io_get_t2t(...)`, `koibl_t2tdirect_io
*koibl_io_get_t2tdirect(...)`. Then inner loops would execute quickly over
the actual type."

The dispatch design this note adopts. A stage asks once, outside its loop,
for a typed handle to one of its inputs or outputs, then runs its loop on
inline functions specialized to that kind:

```c
koibl_spmc_out *d = koibl_io_get_out_spmc(io, 0);
if (d) {
    // the fast loop, on d's own emit
} else {
    // the generic loop, on koibl_emit(io, 0, v)
}
```

- **Why it helps.** The kind is resolved once per loop, not once per item.
  Only the kinds a stage uses add code, and that code lives in the stage.
  The worker loop and the generic `koibl_emit`/`koibl_pop` keep one queue
  kind on their hot path, which matters: about 200 bytes more in
  `koibl_worker` cost 16 cycles a switch in M7 (bringup.md B31).
- **What it can remove.** A cell-to-cell handle can write straight into the
  bridge ring, so the inserted send stage, its scheduling slot and its copy
  go away for stages that use it.
- **The host still chooses.** A getter returns NULL when the port isn't of
  that kind, and the stage falls back to the generic calls. Declaring a
  required kind, which `koibl__check` would enforce, would take the choice
  from the host (see [Who chooses](#who-chooses)), so it isn't the default;
  a stage might give a preference the host weighs instead.
- **Inputs and outputs are numbered apart** (`koibl_consume` and
  `koibl_produce` order), so getters need a direction:
  `koibl_io_get_out_mpmc(io, o)`, `koibl_io_get_in_mpmc(io, i)`; koibl's
  terms are input and output, not port. Names: see
  [Kind names](#kind-names).
- **Every typed path keeps the contract** above: reserve before the step,
  commit without waiting, records contiguous, end of stream and
  `koibl_close`, statistics. The slow parts (waits, refills, closing) stay
  out of line.

### Handles are koibl_io's per-output blocks

*From user* (2026-12-29): make the handle types "work as handles
themselves, that adjust depending on which tile they are running on ...
just like koibl_io, but with a specific input or output port number, and
you wouldn't need to switch on type."

`koibl_io` carries one typed state block per output (and per input), laid
out by its queue's kind, and a handle is a pointer to that block:

```c
typedef struct { int *buf; int count, bound; koibl_mpmc *q; } koibl_mpmc_out;     // today's fields, per output
typedef struct { uint32_t ring, size, tail, head; int count, bound; } koibl_spsc_out; // the bridges' ring
typedef struct { int *slot; int pos, end; koibl_mpmc *q; } koibl_spmc_out;         // writes in place

typedef struct koibl_io {
    ...
    uint8_t out_kind[KOIBL_MAX_IO];
    union { koibl_mpmc_out mpmc; koibl_spsc_out spsc; koibl_spmc_out spmc; } out[KOIBL_MAX_IO];
} koibl_io;

static inline koibl_spmc_out *koibl_io_get_out_spmc(koibl_io *io, int o) {
    return io->out_kind[o] == KOIBL_Q_SPMC ? &io->out[o].spmc : NULL;   // the only type check
}
static inline void koibl_spmc_emit(koibl_spmc_out *h, int v) {
    if (h->pos == h->end) koibl__spmc_more(h);   // out of line: commit, reserve, maybe wait
    h->slot[h->pos++] = v;                            // the handle's type says which code runs
}
```

- **No switch on kind in the loop:** the handle's C type picks the code;
  the getter is the one check.
- **It follows the stage between tiles with no refresh:** `io` is at the
  same DMEM address on every tile, so `&io->out[o].spmc` is the same
  pointer everywhere, and the tile that resumes the stage has filled the
  block for it. On the CPU runtime and `koibl_run_host`, `io` doesn't move.
- **The generic `koibl_emit(io, o, v)` stays** for stages that take no
  handle: a switch on `out_kind[o]`, or the common kind inline and the
  rest out of line.

### Kind names

*From user* (2026-12-29): "I like your naming suggestions. If the host
queues have to be different, we can call them host_spsc." Kinds are named
by who may write and read them, not by where they run, which is the
host's choice ([milestone11.md](../planning/milestone11.md)):

| Kind | Was called | What |
|---|---|---|
| `mpmc` | t2t | `koibl_mpmc`, today's queue |
| `spsc` | c2c | the bridges' ring: one writer per word, no atomics, commits as frames; can cross cells |
| `spmc` | t2tdirect | one producer, emits written straight into DRAM slots; dropped as a default in M11 (R18-Q1), kept as an experiment behind `-DKOIBL_SPMC` (milestone11.md 4.12) |
| `host_spsc` | | the host's rings, only if they can't be `spsc`; not needed: they are `spsc` (M11 P4) |

What was called c2cdirect is not a kind: it is a producer given an `spsc`
output into the consumer's cell, so the host leaves out the send stage.

### The rules for a handle

1. **Its block holds only addresses that mean the same thing wherever the
   stage runs:**
   - local DMEM addresses of per-step state the worker fills on every tile
     (`io`'s blocks, the output buffers);
   - global addresses of one tile's memory ({01, y, x, byte},
     bsg_manycore_arch.h:35-40), as the bridges' rings use;
   - DRAM addresses.

   Never a *local* address of memory that belongs to one tile (a ring in
   "my" DMEM): after a move it names the new tile's memory.
2. **The inline operations read through the handle's pointer.**
3. **A stage copies a handle's fields** (`slot`, `pos`, `end`, ...) into
   locals only in a loop that can't wait, and writes them back before
   anything that can. The slow path (commit, reserve, wait) may move the
   stage to another tile, whose worker refills the block; copies from
   before describe the old tile. The handle pointer itself stays valid
   across any number of waits.

   ```c
   koibl_spmc_out *h = koibl_io_get_out_spmc(io, 0);             // keep it as long as you like
   int *slot = h->slot, pos = h->pos, end = h->end;              // copies of its fields
   while (pos < end) slot[pos++] = next();                       // fine: nothing here waits
   h->pos = pos;                                                 // write back before...
   koibl_spmc_emit(h, v);                                        // ...anything that can wait
   ```

### Costs to measure

- `koibl_io` grows to its largest kind's block times `KOIBL_MAX_IO`, in
  4 KB of DMEM shared with the tile's stack, the buffers and the stages'
  local copies.
- The worker fills a layout per kind on its hot path: new code where about
  200 bytes cost 16 cycles a switch in M7 (bringup.md B31).

## Measuring

Each kind gets a microbenchmark in `bench/manycore/` (as q_ring, q_lanes
and q_mpmc are) and a column in the same tables as B5–B7, on the board.
The automatic choice should come from these numbers, and from the
end-to-end tests (g1_koibl, hostq, prefix-sum) run with the kind forced
each way.

## Open questions

- **R18-Q1.** Is the in-place gain worth having? A stage switch is about
  423 cycles (M7) and the copy about 2 cycles a word, so it likely matters
  only for stages that emit long records. Measure before building.
  **Answered** (M11 P5, `tests/emitbench`): in place saves 13-16 cycles an
  item, 3% at one-item records and 15% at 64. An `mpmc` slot is
  `{seq, value}`, so only a typed, strided emit gets it, and the linear
  layout the generic emit could use seemed to cost every queue 5-8% (it was
  code placement and a register spill, not the layout: milestone11.md 4.15). `spmc` is
  dropped as a default ([milestone11.md 4.10](../planning/milestone11.md#410-p5-spmc-is-dropped)), and
  kept behind `-DKOIBL_SPMC` to make faster (4.12: not yet faster in a graph).
- **R18-Q2.** Does pinning (for tile-memory kinds) fit the worker loop's
  "run the most downstream stage" rule without starving other stages?
- **R18-Q3.** Broadcast with consumers at different speeds: hold credits
  back for the slowest (a slow consumer stalls the rest), or let the queue
  spill to DRAM ([R5](r5-queues.md#spilling-a-queue-to-dram))?
- **R18-Q4.** Should the kind be visible to the stage at all (for example
  a pop that returns a pointer into the queue), or only to the host?
  [Typed handles](#typed-handles) answer this for stages that opt in: the
  host chooses, and a stage may look.
- **R18-Q5. When does a typed handle stop being valid?** A blocking stage
  that waits may go on on another tile, with another `koibl_io` and its
  buffers in that tile's DMEM. The options were: valid until the next wait
  (typed operations never wait, and the stage takes the handle again); waits
  go through the handle, which refreshes itself; or a handle holds only what
  survives a move. **Proposed answer** (*from user*, 2026-12-29): the last,
  with the handle as `koibl_io`'s typed block for one input or output;
  `io`'s fixed DMEM address makes it follow the stage
  ([Handles are koibl_io's per-output blocks](#handles-are-koibl_ios-per-output-blocks),
  [The rules for a handle](#the-rules-for-a-handle)). Left to check when
  building it: the costs above, and a debug build that catches a field
  copy kept across a wait (a generation counter every wait bumps).
  **Built** (M11): blocks per port, spans (`koibl_out_span`,
  `koibl_out_wrote`) and `-DKOIBL_DEBUG_HANDLES`, which counts each stage's
  waits in its coroutine and fails the run with `KOIBL_ERR_HANDLE`.
  `koibl_io` is 240 bytes (M10: 268) and `koibl_worker` 180 bytes larger
  ([milestone11.md 4.11, 5](../planning/milestone11.md#411-p6-as-built)).
