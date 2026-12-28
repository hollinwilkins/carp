# R4: Forward progress for bounded-queue pipelines

**Status:** analysis (2026-12-27). Sources: the Mac-side PhD thread's review (2026-12-27, labels kept below), the classic results in [R7](r7-related-work.md), and the hardware facts in [R3](r3-tile-execution-model.md) and [R5](r5-queues.md). It contains a proof sketch, not a proof. Nothing is implemented. **A forward-progress guarantee is required for the thesis (User).**
**Question:** Under what conditions does a pipeline of stages connected by bounded queues, run by a fixed set of persistent workers, always finish? And what does each condition cost?
**Answer:**
- **Acyclic pipelines with independent inputs are covered by a simple rule.** Workers never wait for unscheduled work. A step starts only when every output has room for that step's maximum output. Each queue holds at least one step's maximum output. Under these rules the pipeline always finishes, with **any number of workers ≥ 1** and **no spilling**.
- **That covers fewer resident tiles than stages (the residency requirement, User),** provided stages keep their state in memory between steps.
- **Joins and sorts break the rule.** A *join* is a stage that needs input from two queues together; a *sort* needs a whole key range before it can emit. Both can deadlock with bounded queues even in an acyclic graph. The fix is spilling, punctuation (markers that close a key range), or windowing, and the memory bound then depends on the data.
- **Cycles need their own argument:** a measure that strictly decreases, plus spill or priority on the feedback edges.
- **Scheduling policies** such as downstream-first priority affect speed and queue occupancy, not correctness.

## Contents

- [Why ticket order alone is not enough](#why-ticket-order-alone-is-not-enough)
- [Model](#model)
- [Stages as state and step](#stages-as-state-and-step)
- [Classifying stages](#classifying-stages)
- [The guarantee for acyclic pipelines](#the-guarantee-for-acyclic-pipelines)
  - [Rules](#rules)
  - [Proof sketch](#proof-sketch)
  - [Fewer workers than stages](#fewer-workers-than-stages)
- [Where it breaks](#where-it-breaks)
  - [Joins](#joins)
  - [Sorts and other whole-input stages](#sorts-and-other-whole-input-stages)
  - [Cycles](#cycles)
  - [Tile-group stages](#tile-group-stages)
- [Waits inside a step](#waits-inside-a-step)
  - [Decoupled look-back](#decoupled-look-back)
- [What each fix costs](#what-each-fix-costs)
- [Writing stages in C](#writing-stages-in-c)
- [Open questions](#open-questions)

## Why ticket order alone is not enough

*(PhD thread, EXPLORED.)* Persistent workers that claim work in ticket order (`amoadd`) are safe when every wait points to **earlier** work, as in a scan. Bounded queues add waits that point to **later** work: a producer waits for space, which only a downstream consumer can free.

Example: 4 workers all claim items of stage A. The A→B queue fills, all 4 block on space, and no worker is free to run B. That is a deadlock in a two-stage acyclic pipeline. Cycles in the graph are a second, separate way to deadlock.

## Model

| Term | Meaning |
|---|---|
| Stage | A node of the pipeline graph, with code (`step`) and per-instance state |
| Queue | A bounded FIFO edge from one stage to another, capacity `C` items |
| Worker | A persistent tile that repeatedly picks a runnable stage and runs one `step` |
| Step | One call of a stage's `step` function: it consumes some input, emits at most `b` items on each output (a declared bound), updates state, and **returns in bounded time without waiting on other stages** |
| Runnable | The stage has input to consume (or, for a source, work left; or, for a stateful stage whose inputs are closed, state to flush) **and** each output queue has at least `b` free slots, reserved at the start of the step |
| Closed | A queue whose producer has finished and will emit nothing more |

Workers don't preempt steps. A tile *can* be interrupted ([R3](r3-tile-execution-model.md#interrupts)), but the model doesn't rely on it.

## Stages as state and step

*(User, proposed but not final: "treat stateless/stateful the same, as a monad". The PhD thread developed it.)*

```c
koi_status step(State *s, koi_queue *in, koi_queue *out);   // KOI_CONTINUE | KOI_YIELD | KOI_DONE
```

- A stateless stage has an empty `State`. In general this is the State monad (`s → (a, s)`), equivalently a Mealy machine or a fold.
- **Yielding saves only `sizeof(State)`**: not registers, not the stack. The scheduler knows each stage's state size statically, so it decides where state lives:
  - in tile memory while the stage is running;
  - in DRAM while the stage is parked.
- That makes **fewer resident tiles than stages** a scheduling choice, not a context-switching mechanism.
- **Output that fills mid-step:** either reserve before each step (the model above), or buffer pending output in `State` so `step` never stops halfway.
- **Parallel stateful stages:** when state transitions compose associatively (a monoid: premultiplied src-over, path monoids), a stateful stage can be split across tiles and combined with a scan. The state abstraction provides progress; the monoid provides parallelism.

## Classifying stages

*(PhD thread proposed four classes. Claude proposes merging the first two, tentative.)*

| PhD thread class | Example | Claude's view |
|---|---|---|
| 1. Stateless, bounded output | Paint decode, per-item transforms | Reserve, then run |
| 2. Stateless, unbounded output, resumable | Flatten, tile, bin | **The same as 1** once `step` has a declared per-step bound `b`: a big expansion is many steps, with the cursor in `State` |
| 3. Stateful | Sort, join, fine raster accumulating a tile | The real case: `State` may be large and must be spillable |
| 4. Sink | Final write-out | Never blocks; runnable whenever it has input |

So the distinctions that matter are **how big `State` is** (none, small, or large and spillable) and **what input a step needs**: any available item, or items from several queues together ([Joins](#joins)).

## The guarantee for acyclic pipelines

### Rules

1. **Non-blocking steps.** A step never waits for work that may not be scheduled ([Waits inside a step](#waits-inside-a-step)).
2. **Reserve before run.** A step starts only with `b` free slots reserved on each output.
3. **Capacity ≥ step bound.** Each queue's capacity is at least the producer's per-step bound `b`.
4. **Independent inputs.** A stage can take a step whenever *any* input queue has an item, or all its inputs are closed and it has state to flush.
5. **Work-conserving scheduler.** An idle worker always picks a runnable stage if one exists.
6. **Finite work.** Each step consumes an item, moves a source cursor or flushes state, and the scene is finite.

### Proof sketch

Suppose work remains, no step is running (running steps finish in bounded time, by rule 1), and no stage is runnable. Order the stages topologically and pick `s`, the **last** stage with pending work.
- Every stage after `s` has no pending work, so its input queues are empty.
- So every output queue of `s` has all `C ≥ b` slots free (rules 2 and 3).
- `s` has pending work, so it has input, or is an unfinished source, or has closed inputs and state to flush. By rule 4, `s` is runnable.

That contradicts the assumption. So whenever work remains, some step is running or some stage is runnable. By rule 5 a worker runs it, and by rule 6 only finitely many steps exist. The pipeline finishes.

Memory is bounded by `Σ C × item size + Σ state size`, with no spilling.

### Fewer workers than stages

The proof never counts workers, so **one worker is enough**. With `R` resident tiles and `S > R` stages, the scheduler parks a stage by moving its `State` to DRAM ([Stages as state and step](#stages-as-state-and-step)). The cost is state traffic and instruction-cache refills ([R3](r3-tile-execution-model.md#instruction-cache)), not deadlock.

## Where it breaks

### Joins

When a stage needs items from **two** inputs together (an ordered merge, a zip, a draw-order merge), rule 4 fails. This is the classic bounded-buffer artificial deadlock in reconvergent graphs (Parks, [R7](r7-related-work.md)):

```
     ┌─▶ B ─┐
A ───┤      ├─▶ D   (D needs one item from B and one from C)
     └─▶ C ─┘
```

If A emits many items for B before any for C:
- the B→D queue fills and D waits for C;
- A then can't reserve space on A→B, so it can't run;
- C gets nothing.

Deadlock, with every queue bounded. Fixes:
- **Spill** the full queue to DRAM (Parks' rule: grow the smallest full queue). This always works, but memory is then bounded only by the skew in the data.
- **Bound the skew statically.** If A's output pattern is known (synchronous dataflow), compute capacities that can't deadlock.
- **Make the join independent:** carry keys with items and merge later, so D can consume either input alone. Then rule 4 holds again.

### Sorts and other whole-input stages

A sort that emits a key range only after it has seen *all* items for that range holds state that grows with its input. Under the rules it's still runnable (it can always consume), but **its state is unbounded**. Options:

| Option | Memory | Cost |
|---|---|---|
| Spill state to DRAM | Up to the whole input: the baseline's worst case, but only when the data needs it | DRAM traffic |
| **Punctuation:** upstream emits "range closed" markers, so the sort finishes ranges early | State bounded by the open ranges | Upstream must know when a range is complete; it is easy when input is processed in key order |
| **Windowing / admission:** process the scene in screen bands; each band runs the front of the pipeline (re-cull) | State bounded by one band | Repeats front-end work per band |

For koivg the sort is per draw ([R6](r6-koivg-anatomy.md#how-stages-hand-off-data)). "Bin as early as possible" (User) points toward windowing by screen region, with punctuation per region. Choosing between these is the main research question for M4 (R4-Q2).

### Cycles

A feedback edge (re-queueing, recursive subdivision) breaks the topological argument. It needs:
- a **measure that strictly decreases**, such as subdivision depth or remaining error, so work is finite;
- the feedback edge must never be the reason a step can't run: give it spill or reserved capacity, and priority.

GRAMPS handled this with reserve/commit and per-queue capacity ([R7](r7-related-work.md)).

### Tile-group stages

A stage that needs `g` tiles at once (a tile group with barriers) must be started as a whole: all `g` workers at the same time. Otherwise members wait at a barrier for peers that may never be scheduled. Rules:
- the number of workers must be ≥ `g`;
- the scheduler starts a gang atomically or not at all.

## Waits inside a step

A wait inside a step is safe exactly when **the awaited event comes from a step that is already running and doesn't itself wait on unscheduled work** ([R5](r5-queues.md#which-waits-are-safe)). Formally: the wait-for graph among running steps is acyclic and only points to running steps. Then every wait ends in bounded time and rule 1 holds.

### Decoupled look-back

The single-pass scan of Merrill and Garland ([R7](r7-related-work.md)) is the standard example, and a good first microbenchmark *(PhD thread, PROPOSED)*:
1. A worker claims partition `p` with an `amoadd` ticket.
2. It publishes its local aggregate (one word plus `fence`).
3. It waits for the prefix from `p − 1`, possibly with `lr.w.aq`.

Every wait points to a lower ticket. A lower ticket was claimed earlier by a worker that is running, because partitions don't yield mid-scan. So the wait-for chain ends at partition 0, which publishes its prefix immediately. This holds with **any number of workers**, as long as tickets go out in order and a partition is never parked mid-scan.

If parking mid-scan is ever needed, *decoupled fallback* (the waiter computes the stalled predecessor's reduction itself) removes the dependence.

## What each fix costs

*(PhD thread listed the fixes; costs to be measured in M2.)*

| Fix | Guarantees | Cost to measure |
|---|---|---|
| Downstream-first priority (GRAMPS) | Nothing alone; keeps queues short and speed high | Scheduler decision time |
| Reserve before run | Rule 2 | One credit `amoadd` per step ([R5](r5-queues.md#q3-many-to-many-queue-in-dram)); wasted reservations when output is smaller than `b` |
| Yield instead of wait | Rule 1 | State save to DRAM, instruction-cache refill on switch |
| Spill to DRAM | Progress for joins, sorts and cycles | DRAM bandwidth and memory; the bound becomes data-dependent |
| Punctuation / windowing | Bounded sort state | Upstream bookkeeping, or repeated front-end work |

## Writing stages in C

*(User decided: koicc stays plain C, with no `async`/`await` keywords. The layering below was PROPOSED by the PhD thread.)*

1. **An explicit `State` struct and `step` function is the interface** the scheduler calls. It is always available and is plain C.
2. **Prototype with switch-based coroutine macros** (Protothreads, Tatham's "Coroutines in C"; `KOI_BEGIN`/`KOI_YIELD` via `case __LINE__`). Restrictions: locals don't survive a yield (they live in `State`), no yields inside called functions, no `switch` around a yield.
3. **Later, `koi_yield()` lowered by koicc.** The compiler splits the stage at each yield, finds the locals that are live across it, and generates `State` and `step`. This is the same transformation as barrier loop fission ([R2](r2-koicc-backend.md#barriers)), so one compiler pass serves both.

## Open questions

| ID | Question | Where |
|---|---|---|
| R4-Q1 | Turn the proof sketch into a proof (and maybe a model check of the scheduler with TLA+ or a small exhaustive simulator). | M4 |
| R4-Q2 | Sorts: spill, punctuation, or windowing for koivg's sort stage? What memory bound does each give on real scenes? | M4–M5 |
| R4-Q3 | Does any koivg stage need a true join (rule 4 failing), or can every join carry keys? | M4 |
| R4-Q4 | Reproduce the bounded-queue deadlock on the board (4 workers, all claiming producer work) and show that rules 1–3 remove it. | M2 microbenchmark |
| R4-Q5 | Cost of parking and resuming a stage (state to DRAM plus instruction refill) versus state size. | M2 |
