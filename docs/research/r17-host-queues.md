# R17: host queues, and graphs that run until the host stops them

**Status:** design (2026-12-28), not built. Line numbers are in the carp tree and in our `zynq-parrot/import/bsg_replicant`.

**Question** (*from the user*, after M6):
- "If I execute a carp graph on a hammerblade device, will it continue to run indefinitely until I stop it?" No: `carp_run` is a batch run (below).
- On a design for long-running graphs: "There should be input and output queues that are driven by the host. A graph can have multiple host-managed input and output queues."

**Answer:**
- **Host queues.** A graph declares any number of *host input* and *host output* queues. To its stages they are ordinary queues (`carp_input`, `carp_output`, `carp_pop`, `carp_emit`). The host emits into host inputs and pops from host outputs *while the graph runs*.
- **A run splits into start, poll and wait.** `carp_start` launches the graph and returns. The host then emits, pops and polls as it likes. `carp_run` stays as start + wait.
- **Stopping is end of stream.** The host closes its inputs. End of stream then flows down the graph as it does today: each stage's `carp_pop` reports an exhausted input, the stage returns, and its outputs close. The host pops its outputs until they close, and `carp_wait` returns. A graph runs until the host closes its inputs, and no new mechanism is needed on the tiles to stop it.
- **The transport is the cross-cell bridge's ring, in DRAM.** The host plays the bridge's `send` for a host input and its `recv` for a host output. The ring is single-producer, single-consumer, so the host needs no atomics on device memory. The stages' side of the bridge (`carp__recv`, `carp__send`, `carp/carp.h:1580-1625`) is already written.
- **The hard part is cuda-lite, not carp.** Its only exported launch blocks until the kernel finishes, and the simulator only advances while the host is inside a cuda-lite call. A small patch in `patches/replicant/` adds a launch that returns and a poll that advances the simulator (below).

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
  - Every input is in device memory before `carp_run` starts (`carp_alloc`, `carp_write`).
  - A stage finishes when its function returns, and finishing closes its outputs (`finish_stage`, `carp/carp.h:1234`).
  - A worker leaves its loop when every stage has finished (`carp/carp.h:1314`).
  - `carp_run` returns the stats, and only then can the host read results.
- **The host waits blindly.**
  - On the board, BlackParrot polls a "done" mailbox word (`carp/carp.h:2621`).
  - On cuda-lite, the host calls `hb_mc_device_podv_kernels_execute` (`carp/carp.h:3452`), which blocks until every tile group finishes (`bsg_manycore_cuda.cpp:1900-1918`).
  - Neither has a timeout, and the host can't reach the graph during the run.
- **So a graph runs forever only by mistake:**
  - a stage that never returns;
  - `carp_yield_on` watching a word nobody changes.
  
  A cycle in the graph is refused before the run starts (`carp/carp.h:1941`, `2567`).

## The API

Host side. The names are a proposal, in carp's style (pop and emit, as the stages use):

```c
// Building (before carp_start). Stages connect to them with carp_input /
// carp_output as to any queue. cap: the queue's capacity, as carp_queue_new;
// ring: the host ring's size in words (records in flight between host and graph).
carp_queue *carp_host_input(carp_graph *g, int cap, int ring);
carp_queue *carp_host_output(carp_graph *g, int cap, int ring);

// Running.
carp_session *carp_start(carp_graph *g, carp_run_opts opts);
int  carp_host_emit(carp_queue *q, const uint32_t *items, int n); // n, or 0 if no room: never splits
int  carp_host_pop(carp_queue *q, uint32_t *buf, int max);       // items, or 0 if none yet
void carp_host_close(carp_queue *q);                              // end of stream on a host input
int  carp_host_done(carp_queue *q);                               // a host output: closed and empty
int  carp_poll(carp_session *s);                                  // never blocks; 1 when the run has ended
carp_run_stats carp_wait(carp_session *s);                        // blocks until it ends
```

- **Records stay whole.**
  - `carp_host_emit` writes its n items as one frame or none. The stage downstream sees them as one commit, as it sees a producer's commit today (milestone3.md 4.3).
  - `carp_host_pop` returns whole frames. A frame is one or more whole commits of the producers, the same unit a bridge moves (`carp/carp.h:1565`).
  - A frame must fit in the ring and in the internal `recv` stage's output bound. That bound is at most 128 words, carp's per-step output limit.
- **`carp_run(g, opts)` is unchanged.** It is `carp_wait(carp_start(g, opts))`, so every program today keeps working.
- **Several host queues per graph, in any cells.**
  - A host input's ring goes in its consumer's cell.
  - A host output's ring goes in its producer's cell.
  - `carp_poll` services every ring of the session.

## How a host queue works

```
host input:   host ==ring (DRAM)==> recv -> q -> stages
host output:  stages -> q -> send ==ring (DRAM)==> host
```

- **The ring** is the bridge layout: tail, closed and head words, then data (`carp/carp.h:1570-1575`). It lives in DRAM instead of a tile's DMEM. The bridges' rings take DMEM from a 256-word arena (`CARP_BRIDGE_WORDS`, `carp/carp.h:124`), too small for host traffic.
  - Tiles reach DRAM through their vcache.
  - The host reaches it through the same vcache: BlackParrot through the vcache window, cuda-lite through `hb_mc_manycore_write_mem`/`read_mem`.
  - Both sides therefore see one coherent copy.
- **Ordering** is the bridge's, with the host on one end:
  - The writer stores the frame, fences, then stores the tail.
  - The closer stores the last tail, fences, then sets closed.
  - The reader reads closed before the tail (`carp/carp.h:1610`).
  - The host's fence is `carp_bp_fence` on BlackParrot. On cuda-lite it is a fence on host requests.
- **Waiting costs no claims.**
  - Today an empty `recv` returns `CARP_BLOCKED` and the next scan claims it and tries again.
  - A host-input `recv` instead waits on its ring's tail word (`pending = CARP__WAIT_WORD`, `seen` = its head; step functions can already do this, `carp/carp.h:1250`). The scan tests that word with one load and no claim (`carp/carp.h:1203`).
  - A host-output `send` with a full ring waits on the head word the same way.
  - The bridges between cells get the same change for free.
- **Idle cost.** While the graph waits for the host, every scan loads each waiting ring word from DRAM: one load per host queue per scan. Measure it (plan step 4). The fallback is to back off in an idle worker, which adds latency.

## Stopping

- **Normal stop: close the host inputs.**
  1. `carp_host_close` on each host input sets the ring's closed word.
  2. Each `recv` returns once its ring is empty, and that closes its queue.
  3. End of stream flows down the graph.
  4. The host pops its outputs until `carp_host_done`.
  5. `carp_wait` returns the stats.

  Nothing in flight is lost.
- **Stages with no host input**, a generator for example, need a way to hear it.
  - The simplest way is a *control* host input: the generator `carp_try_pop`s it now and then and returns when it reports closed.
  - That needs no new primitive, and the stop arrives in order with everything else.
  - The alternative is a `carp_stopping()` word the host sets. It is cheaper for the stage, but it is a second stop path with its own ordering rules. Not proposed for now.
- **Abort** (drop everything now) is a different thing, and not proposed for the first version.
  - It would need the worker loop to check a word, and the loop's I-cache layout is tight (milestone6.md section 4.6).
  - A later run rebuilds the heap from scratch, so an aborted run leaves no state behind.
  - On the board, the existing `carp_stop` plus a fresh `carp_run` is enough for development.

## Forward progress with the host in the loop

[R4](r4-forward-progress.md)'s guarantee covers the graph's stages. The host is now a producer and a consumer outside the graph, and it brings one new way to deadlock:
- the host waits to emit into a full input ring,
- while the graph waits for the host to pop a full output ring.

**The rule:** the host never waits on one host queue without servicing the others.
- `carp_host_emit`, `carp_host_pop` and `carp_poll` never block, so a host loop that emits what fits, pops what's there and polls follows the rule by construction.
- An output ring that fills while the host is busy elsewhere makes the graph wait for the host. That is backpressure, not a deadlock, as long as the host comes back to pop.
- `carp_wait` blocks, so it must not leave the outputs unattended. While it waits, it pops every host output into a host-side buffer that grows as needed, and `carp_host_pop` reads that buffer afterwards. A `carp_wait` called before the inputs are closed is an error, because the run can't end.
- The CPU runtime's watchdog (bringup.md B27) catches a host that breaks the rule.

## Per platform

| Platform | Start, poll, wait | Ring access | New code |
|---|---|---|---|
| x86 CPU runtime | the worker threads start; poll checks the done count | host memory, C11 atomics for ordering | API, rings; the jittered tests run here first |
| `carp_run_host` (one thread) | `carp_poll` runs one scan of steps | host memory | a scan as a function |
| BlackParrot (board) | split the mailbox launch (`carp/carp.h:2617-2624`) into start and poll | DRAM through the vcache window | small |
| cuda-lite (simulation, multi-cell) | needs a non-blocking launch and poll: patch | `write_mem`/`read_mem` on DRAM | patch plus host side |

**cuda-lite** is the platform that needs outside work:
- `hb_mc_device_podv_kernels_execute` launches and then blocks until every tile group finishes (`bsg_manycore_cuda.cpp:1900-1918`). The launch half, `hb_mc_device_podv_try_launch_tile_groups` (line 1794), isn't in the header. The wait half is `static` (line 1812).
- In Verilator the simulator advances only inside host calls. `hb_mc_platform_receive` loops on `top->eval()` (`platforms/common/dpi/library/bsg_manycore_platform.cpp:349-366`) and accepts only a timeout of -1 (line 343). A host thread doing `write_mem` alongside a blocked `kernels_execute` would race on the one simulator.
- **Patch** (`patches/replicant/0004`):
  - export a launch that returns;
  - add a poll that receives without blocking (timeout 0: one `eval`, then "not ready") and handles finish packets as the wait loop does.
  
  Polling also keeps the request FIFO drained, so tiles that print don't stall while the host is busy with the rings.
- A no-patch workaround exists, but I'd avoid it:
  - call the unexported launch, poll carp's done counter with `read_mem`, then call `kernels_execute` to collect the finishes.
  - It depends on an internal symbol.
  - Nothing drains the request FIFO while the host polls, so a tile that prints a lot would stall the run.

## Plan

1. **API and x86.**
   - `carp_host_input`/`output`, `carp_start`/`poll`/`wait`, rings with wait-on-word.
   - `tests/hostq`: an echo graph with two host inputs and three host outputs, random record sizes, closed at random points. It also includes a generator stopped by a control input and a host that stops popping for a while (backpressure).
   - Passes `carp-cpu-test.sh` jittered.
2. **Board.**
   - BlackParrot start/poll/wait; rings in DRAM through the window.
   - Measure: round-trip latency per record; throughput against ring size; one run kept alive across 10⁶ records.
3. **cuda-lite.** The replicant patch, then host queues in several cells. The echo test with a host input per cell.
4. **Idle and bridges.**
   - Measure the scan's cost while it waits on host rings.
   - Move the cell-to-cell bridges to wait-on-word and measure against M4's numbers.
5. **Write-up.** bringup.md, this file's status, the stage API docs in carp.h.

A natural first real user is kvg2 as a service. The host sends a scene per frame on one host input and gets bands back on a host output, with one graph kept alive across frames. That's a later milestone.

## Open questions

- **Names.** `carp_host_input`/`carp_host_output`, `carp_host_emit`/`carp_host_pop` and `carp_session` are proposals.
- **Records larger than 128 words** through a host input. Today a frame is one `recv` step, capped by carp's per-step output limit. Splitting would need a record protocol on top.
- **Abort.** Whether long-running graphs need one beyond closing inputs, and what it may cost the worker loop.
- **Host-side batching on cuda-lite.** Every `write_mem` is a round of packets. Writing a frame and its tail in one call, and reading many frames per `read_mem`, may matter more than anything on the tile side.
