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
- [Candidate kinds](#candidate-kinds)
- [What every kind must provide](#what-every-kind-must-provide)
- [Who chooses](#who-chooses)
- [Dispatch on the tiles](#dispatch-on-the-tiles)
- [Typed handles](#typed-handles)
- [Measuring](#measuring)
- [Open questions](#open-questions)

## What koibl has today

Stages already see one API (`koibl_pop*`, `koibl_emit*`, `koibl_room`,
`koibl_close`) over three queue implementations, each picked by the host
from the graph's shape, not by the stage:

| Kind | Where | Used for | Source |
|---|---|---|---|
| Q3, many-to-many | DRAM, `{seq, value}` slots, credits + tickets | every queue between stages | `koibl_mpmc` in koibl.h, [R5](r5-queues.md#q3-many-to-many-queue-in-dram), B7 |
| Bridge ring (Q1-style) | a tile's DMEM | queues between cells; the host inserts bridge stages | koibl.h `KOIBL_RING_WORDS`, [R13](r13-multi-cell.md), milestone4.md 4.3 |
| Host ring | DRAM (board) or device memory (cuda-lite) | queues to and from the host stage | `koibl__ring`, `koibl__ring_ops` (`bp_ops`, `hb_ops`, `hm_ops`), [R17](r17-host-queues.md) |

R5's Q1 (tile-memory ring, B5) and Q2 (lanes, B6) were measured in M1 but
never used between ordinary stages, and Q4 (work counter, B8) claims
indices rather than carrying items. R15's monoid join is a structure a
stage owns, not a queue.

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
- **Tile-memory rings (Q1, Q2).** Cheapest reads (B5, B6), but the ring
  lives in one tile, so its consumer stage must always run there. Today any
  worker runs any stage, so this needs stage pinning first.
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
at run time. Ways to reach the right code:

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
koibl_t2tdirect_io *d = koibl_io_get_out_t2tdirect(io, 0);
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
  `koibl_io_get_out_t2t(io, o)`, `koibl_io_get_in_t2t(io, i)`. Final names
  are open; koibl's terms are input and output, not port.
- **Every typed path keeps the contract** above: reserve before the step,
  commit without waiting, records contiguous, end of stream and
  `koibl_close`, statistics. The slow parts (waits, refills, closing) stay
  out of line.
- **Handle validity is the open question** (R18-Q5).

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
  that waits may go on on another tile, with another `koibl_io`: its output
  buffers are in that tile's DMEM, and `koibl_stage_io()` exists because
  `io` changes across a wait (koibl.h, "The running blocking stage's State
  and koibl_io"). A handle taken before a wait may point into the old
  tile's memory after it. Options:
  - valid until the next wait: typed operations never wait (they report
    "would wait" instead, as a `try_` form does), and the stage takes the
    handle again after anything that can wait;
  - waits go through the handle, which refreshes itself from
    `koibl_stage_io()` when the stage goes on;
  - a handle holds only what survives a move (the queue's DRAM address, its
    kind) and finds the tile-local parts through the current `koibl_io` on
    each slow path.

  The choice decides the API's shape, so it comes before the first typed
  kind. A debug build could catch a stale handle by checking a
  generation counter that every wait bumps.

  **Proposed answer** (*from user*, 2026-12-29: make the handle types "work
  as handles themselves, that adjust depending on which tile they are
  running on ... just like koibl_io, but with a specific input or output
  port number, and you wouldn't need to switch on type"): a handle is a
  pointer to one output's (or input's) typed state block inside
  `koibl_io`:

  ```c
  typedef struct koibl_io {
      ...
      uint8_t out_kind[KOIBL_MAX_IO];
      union { koibl_t2t_out t2t; koibl_t2tdirect_out direct; koibl_c2c_out c2c; } out[KOIBL_MAX_IO];
  } koibl_io;
  // the getter is the only type check; koibl_t2tdirect_emit(h, v) runs that kind's code alone
  koibl_t2tdirect_out *koibl_io_get_out_t2tdirect(koibl_io *io, int o);
  ```

  - It moves with the stage for free: on the tiles `io` is a static at
    the same DMEM address on every tile (koibl.h, "The step's koibl_io,
    at the same DMEM address on every tile"), so `&io->out[o].direct` is
    the same pointer everywhere, and the tile that resumes the stage has
    filled the block for it. On the CPU runtime and `koibl_run_host`,
    `io` is the stage instance's own (`s->co_io`) and doesn't move.
  - The rules left:
    - A handle's block holds only addresses that mean the same thing
      wherever the stage runs: local DMEM addresses of per-step state the
      worker fills on every tile (`io`'s blocks, the output buffers),
      global addresses of one tile's memory ({01, y, x, byte},
      bsg_manycore_arch.h:35-40), and DRAM addresses. Never a *local*
      address of memory that belongs to one tile (a ring in "my" DMEM):
      after a move it names the new tile's memory.
    - The inline operations read through the handle's pointer.
    - A stage copies a handle's fields (`slot`, `pos`, `end`, ...) into
      locals only in a loop that can't wait, and writes them back before
      anything that can, since the slow path (commit, reserve, wait) may
      move it to another tile, whose worker refills the block. The handle
      pointer itself stays valid across waits.
  - The generic `koibl_emit(io, o, v)` stays, with the switch on
    `out_kind[o]` (or the common kind inline and the rest out of line).
  - Costs to measure: `koibl_io` grows to its largest kind times
    `KOIBL_MAX_IO` in 4 KB of DMEM, and the worker fills a layout per kind
    on its hot path.
  - Tile-memory kinds (Q1, Q2) are covered for correctness: their ring
    is named by global address, as the bridges' rings between cells are
    today (`koibl_bridge_arena`; koibl.h, "bridges": send and recv run on
    any tile of their cell). Their speed, local reads, needs the consumer
    on the ring's own tile, which is pinning (R18-Q2); elsewhere its reads
    are remote loads.
