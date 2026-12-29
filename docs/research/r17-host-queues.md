# R17: host queues, and graphs that run until the host stops them

**Status:** built in M7 ([milestone7.md](../planning/milestone7.md), 2026-12-28) on x86, the board and cuda-lite across cells. Designed the same day and revised: the host is a stage (*from user*). Line numbers are in the koibl tree and in our `zynq-parrot/import/bsg_replicant`. Differences from this design: the host refills an input's buffer only once it is empty (a host that never popped ran BlackParrot's malloc into the koibl heap, milestone7.md 5.1); the closed mask lives in the stage's `pending` word, not a word of its own; hostq's generator stops on a blocking `koibl_pop` of its control queue, since `koibl_try_pop` returns 0 for both empty and ended.

**Question** (*from the user*, after M6):
- "If I execute a koibl graph on a hammerblade device, will it continue to run indefinitely until I stop it?" No: `koibl_run` is a batch run (below).
- On a design for long-running graphs: "There should be input and output queues that are driven by the host. A graph can have multiple host-managed input and output queues."
- On the API: "Can we reuse koibl_io, koibl_emit, koibl_pop, koibl_close for the queue operations, and just define them differently on host/device?" Yes: the host is a stage, `koibl_close` works in stages too, and host coroutines, if needed, use minicoro.h (*from user*).

**Answer:**
- **The host is a stage of the graph.** `koibl_host_stage(g)` gives the host a place in the graph. The usual `koibl_produce` and `koibl_consume` connect it to the queues it feeds and the queues it reads, up to `KOIBL_MAX_IO` of each, in any cells. To the other stages these are ordinary queues.
- **The host uses the stage API.** `koibl_start` launches the graph and returns the host's `koibl_io`. The host then calls `koibl_emit`, `koibl_emit_n`, `koibl_pop`, `koibl_try_pop`, `koibl_room` and `koibl_close` on it, the calls a stage makes, defined differently on the host. `koibl_wait` closes what is still open, drains and waits. `koibl_run` stays as start then wait.
- **`koibl_close(io, o)` is new on both sides.** It closes one output early. A stage still closes the rest by returning.
- **Stopping is end of stream.** The host closes its outputs. End of stream then flows down the graph as it does today: each stage's `koibl_pop` reports an exhausted input, the stage returns, and its outputs close. The host pops until its inputs are exhausted, and `koibl_wait` returns. A graph runs until the host closes, and the tiles need no new stop mechanism.
- **The host can't deadlock the graph.** Whenever the host waits, in `koibl_pop`, in a `koibl_emit` with no room, or in `koibl_wait`, it also pops every one of its inputs into a growing host-side buffer. The blocking calls are safe on the host, as they are in a stage.
- **The transport is the cross-cell bridge's ring, in DRAM.** The host plays the bridge's `send` for a queue it feeds and its `recv` for a queue it reads. The ring is single-producer, single-consumer, so the host needs no atomics on device memory. The stages' side (`koibl__recv`, `koibl__send`, `koibl/koibl.h:1580-1625`) is already written.
- **The hard part is cuda-lite, not koibl.** Its only exported launch blocks until the kernel finishes, and the simulator only advances while the host is inside a cuda-lite call. A small patch in `patches/replicant/` adds a launch that returns and a poll that advances the simulator (below).

## Contents

- [What happens now](#what-happens-now)
- [The API](#the-api)
- [How a host queue works](#how-a-host-queue-works)
- [Stopping](#stopping)
- [Forward progress with the host in the loop](#forward-progress-with-the-host-in-the-loop)
- [Per platform](#per-platform)
- [Plan](#plan)
- [Open questions](#open-questions)

## What happens now

- **A run is a batch.**
  - Every input is in device memory before `koibl_run` starts (`koibl_alloc`, `koibl_write`).
  - A stage finishes when its function returns, and finishing closes its outputs (`finish_stage`, `koibl/koibl.h:1234`).
  - A worker leaves its loop when every stage has finished (`koibl/koibl.h:1314`).
  - `koibl_run` returns the stats, and only then can the host read results.
- **The host waits blindly.**
  - On the board, BlackParrot polls a "done" mailbox word (`koibl/koibl.h:2621`).
  - On cuda-lite, the host calls `hb_mc_device_podv_kernels_execute` (`koibl/koibl.h:3452`), which blocks until every tile group finishes (`bsg_manycore_cuda.cpp:1900-1918`).
  - Neither has a timeout, and the host can't reach the graph during the run.
- **So a graph runs forever only by mistake:**
  - a stage that never returns;
  - `koibl_yield_on` watching a word nobody changes.
  
  A cycle in the graph is refused before the run starts (`koibl/koibl.h:1941`, `2567`).

## The API

New host-side calls are four, plus one call new on both sides:

```c
// Building (before koibl_start).
koibl_stage *koibl_host_stage(koibl_graph *g);   // the host's place in the graph; one per graph

// Running.
koibl_io *koibl_start(koibl_graph *g, koibl_run_opts opts);   // launches; returns the host's io
int koibl_poll(koibl_io *io);                   // never blocks; 1 when the run has ended
koibl_run_stats koibl_wait(koibl_io *io);        // closes the host's open outputs, drains, waits

// Both sides: closes output o now (end of stream on that queue).
void koibl_close(koibl_io *io, int o);
```

The host's io takes the stage calls, with host meanings:

| Call | In a stage | On the host |
|---|---|---|
| `koibl_emit`, `koibl_emit_n` | into the step's reserved room; commits when the step ends; waits for room by yielding | each call is one commit (one record, never split); waits for ring room by polling |
| `koibl_pop` | waits by yielding; 0 when the input is exhausted | waits by polling; 0 when the input is exhausted |
| `koibl_try_pop`, `koibl_room` | as now | the host buffer and the ring's free space |
| `koibl_close` | closes output o early; returning closes the rest | closes output o: the ring's closed word |
| `koibl_state`, `koibl_stage_io`, `koibl_yield`, `koibl_yield_on` | as now | an error |

Example:

```c
koibl_stage *host = koibl_host_stage(g);
koibl_produce(host, in_q, 64);            // host output 0: the host feeds in_q
koibl_consume(host, out_q);               // host input 0: the host reads out_q
koibl_consume(work, in_q); koibl_produce(work, out_q, 64);

koibl_io *io = koibl_start(g, opts);
koibl_emit_n(io, 0, rec, n);              // one record into in_q
int k = koibl_pop(io, 0, buf, max);       // waits; 0 = out_q closed and empty
koibl_close(io, 0);                       // end of stream on in_q
koibl_run_stats st = koibl_wait(io);
```

- **Dispatch.** The host build already defines the stage calls for stages that run on a host (`koibl_run_host`, the x86 CPU runtime; `koibl/koibl.h:701-729`). The host's io is a third kind of `koibl_io` next to step and blocking stages, and those definitions dispatch on it. The tile definitions don't change: the tiles never see the host's io, only the internal `recv` and `send` stages that carry the rings.
- **Records stay whole.**
  - A host `koibl_emit_n` is one frame. The stage downstream sees it as one commit, as it sees a producer's commit today (milestone3.md 4.3).
  - A host `koibl_pop` returns items from whole frames. A frame is one or more whole commits of the producers, the unit a bridge moves (`koibl/koibl.h:1565`).
  - A frame must fit in the ring and in the internal `recv` stage's output bound, at most 128 words, koibl's per-step output limit.
- **The host batches writes.** Frames go into a host-side buffer and reach the ring at the host's next wait or poll, or when the buffer fills. On cuda-lite every `write_mem` is a round of packets, so this may matter more than anything on the tile side.
- **The cycle check** (`koibl/koibl.h:1941`) leaves the host stage out. Host to A to host is a cycle, but the host never waits without draining its inputs (below), so it can't close a waiting loop.
- **Wrong-kind calls** (a stage-only call on the host's io, or the host's io inside a stage) are caught when the program runs, not when it compiles: the type is the same.
- **The plugin** restricts what stage code calls. Check that it accepts `koibl_pop` and friends in `__host__` functions.


## How a host queue works

```
host output o:  host ==ring (DRAM)==> recv -> q -> stages
host input i:   stages -> q -> send ==ring (DRAM)==> host
```

- **The ring** is the bridge layout: tail, closed and head words, then data (`koibl/koibl.h:1570-1575`). It lives in DRAM instead of a tile's DMEM. The bridges' rings take DMEM from a 256-word arena (`KOIBL_BRIDGE_WORDS`, `koibl/koibl.h:124`), too small for host traffic.
  - Tiles reach DRAM through their vcache.
  - The host reaches it through the same vcache: BlackParrot through the vcache window, cuda-lite through `hb_mc_manycore_write_mem`/`read_mem`.
  - Both sides therefore see one coherent copy.
  - Placement: the ring of a queue the host feeds goes in DRAM of its consumer's cell; the ring of a queue the host reads goes in its producer's cell. Host waits and `koibl_poll` service every ring.
- **Ordering** is the bridge's, with the host on one end:
  - The writer stores the frame, fences, then stores the tail.
  - The closer stores the last tail, fences, then sets closed.
  - The reader reads closed before the tail (`koibl/koibl.h:1610`).
  - The host's fence is `koibl_bp_fence` on BlackParrot. On cuda-lite it is a fence on host requests.
- **Waiting costs no claims.**
  - Today an empty `recv` returns `KOIBL_BLOCKED` and the next scan claims it and tries again.
  - The `recv` behind a host output instead waits on its ring's tail word (`pending = KOIBL__WAIT_WORD`, `seen` = its head; step functions can already do this, `koibl/koibl.h:1250`). The scan tests that word with one load and no claim (`koibl/koibl.h:1203`).
  - The `send` behind a host input, with a full ring, waits on the head word the same way.
  - The bridges between cells get the same change for free.
- **Idle cost.** While the graph waits for the host, every scan loads each waiting ring word from DRAM: one load per host queue per scan. Measure it (plan step 4). The fallback is to back off in an idle worker, which adds latency.

## Stopping

- **Normal stop: the host closes its outputs.**
  1. `koibl_close(io, o)` on each output the host feeds sets the ring's closed word, after the last frame. `koibl_wait` closes any the host left open.
  2. Each `recv` returns once its ring is empty, and that closes its queue.
  3. End of stream flows down the graph.
  4. The host pops until `koibl_pop` reports its inputs exhausted, or lets `koibl_wait` collect them into its buffers.
  5. `koibl_wait` returns the stats.

  Nothing in flight is lost.
- **`koibl_close` in a stage.** A stage that is done with one output closes it early instead of holding it open until it returns. On the tiles that is the `amoadd` on the queue's open count that `finish_stage` does now (`koibl/koibl.h:1234`), after a fence. The stage remembers it, so `finish_stage` skips that output. Emitting to a closed output is an error.
- **Stages that read nothing from the host**, a generator for example, need a way to hear the stop.
  - The simplest way is a *control* queue from the host: the generator `koibl_try_pop`s it now and then, and returns when the queue is closed and empty.
  - That needs no new primitive, and the stop arrives in order with everything else.
  - The alternative is a `koibl_stopping()` word the host sets. It is cheaper for the stage, but it is a second stop path with its own ordering rules. Not proposed for now.
- **Abort** (drop everything now) is a different thing, and not proposed for the first version.
  - It would need the worker loop to check a word, and the loop's I-cache layout is tight (milestone6.md section 4.6).
  - A later run rebuilds the heap from scratch, so an aborted run leaves no state behind.
  - On the board, the existing `koibl_stop` plus a fresh `koibl_run` is enough for development.


## Forward progress with the host in the loop

[R4](r4-forward-progress.md)'s guarantee covers the graph's stages. The host stage is outside the scheduler, and it brings one new way to deadlock:
- the host waits to emit into a full ring,
- while the graph waits for the host to pop a full ring the other way.

**The host drains whenever it waits.** Every host wait (`koibl_pop`, `koibl_emit` with no room, `koibl_wait`) polls the run and pops every one of the host's inputs into a host-side buffer that grows as needed. A later `koibl_pop` or `koibl_try_pop` reads that buffer first.
- So the graph never waits on the host for long, and the loop above can't close.
- The cost is host memory, which grows only while the host emits without reading.
- A host that never waits, never pops and never polls stalls the graph through backpressure. That is a stall the host can end, not a deadlock.
- The CPU runtime's watchdog (bringup.md B27) catches a stall that lasts.


## Per platform

| Platform | Start, poll, wait | Ring access | New code |
|---|---|---|---|
| x86 CPU runtime | the worker threads start; poll checks the done count | host memory, C11 atomics for ordering | API, rings; the jittered tests run here first |
| `koibl_run_host` (one thread) | `koibl_poll` runs one scan of steps | host memory | a scan as a function |
| BlackParrot (board) | split the mailbox launch (`koibl/koibl.h:2617-2624`) into start and poll | DRAM through the vcache window | small |
| cuda-lite (simulation, multi-cell) | needs a non-blocking launch and poll: patch | `write_mem`/`read_mem` on DRAM | patch plus host side |

**Host coroutines.** The host stage needs none: it is the program's own thread, and its waits are poll loops. Stages that run on a host already use coroutines: ucontext on x86, a hand-written `koibl__swap` on BlackParrot (`koibl/koibl.h:2385`). If that code is reworked, or another host coroutine is needed, use [minicoro.h](https://github.com/edubart/minicoro) (*from user*). Check its RV64 support and its allocator hooks for BlackParrot's freestanding build before switching.

**cuda-lite** is the platform that needs outside work:
- `hb_mc_device_podv_kernels_execute` launches and then blocks until every tile group finishes (`bsg_manycore_cuda.cpp:1900-1918`). The launch half, `hb_mc_device_podv_try_launch_tile_groups` (line 1794), isn't in the header. The wait half is `static` (line 1812).
- In Verilator the simulator advances only inside host calls. `hb_mc_platform_receive` loops on `top->eval()` (`platforms/common/dpi/library/bsg_manycore_platform.cpp:349-366`) and accepts only a timeout of -1 (line 343). A host thread doing `write_mem` alongside a blocked `kernels_execute` would race on the one simulator.
- **Patch** (`patches/replicant/0004`):
  - export a launch that returns;
  - add a poll that receives without blocking (timeout 0: one `eval`, then "not ready") and handles finish packets as the wait loop does.
  
  Polling also keeps the request FIFO drained, so tiles that print don't stall while the host is busy with the rings.
- A no-patch workaround exists, but I'd avoid it:
  - call the unexported launch, poll koibl's done counter with `read_mem`, then call `kernels_execute` to collect the finishes.
  - It depends on an internal symbol.
  - Nothing drains the request FIFO while the host polls, so a tile that prints a lot would stall the run.

## Plan

1. **API and x86.**
   - `koibl_host_stage`, the host's io, `koibl_start`/`poll`/`wait`, `koibl_close` on both sides, rings with wait-on-word.
   - `tests/hostq`: an echo graph with two host outputs and three host inputs, random record sizes, closed at random points. It also includes a generator stopped by a control queue, a stage that closes one output early, and a host that stops popping for a while (backpressure).
   - Passes `koibl-cpu-test.sh` jittered. `koibl_run_host` too: there the host's waits run scans of the graph.
2. **Board.**
   - BlackParrot start/poll/wait; rings in DRAM through the window.
   - Measure: round-trip latency per record; throughput against ring size; one run kept alive across 10⁶ records.
3. **cuda-lite.** The replicant patch, then host queues in several cells. The echo test with a host queue per cell.
4. **Idle and bridges.**
   - Measure the scan's cost while it waits on host rings.
   - Move the cell-to-cell bridges to wait-on-word and measure against M4's numbers.
5. **Write-up.** bringup.md, this file's status, the stage API docs in koibl.h.

A natural first real user is kvg2 as a service. The host sends a scene per frame and gets bands back, with one graph kept alive across frames. That's a later milestone.


## Open questions

- **Records larger than 128 words** from the host. Today a frame is one `recv` step, capped by koibl's per-step output limit. Splitting would need a record protocol on top.
- **Abort.** Whether long-running graphs need one beyond closing, and what it may cost the worker loop.
- **The host's buffers.** Whether the growing buffer needs a cap, and what the host should do at it.
- **More than one host stage**, for a host program with several threads, each feeding its own queues. One per graph for now.
