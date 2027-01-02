# Milestone 7: the host as a stage

Status: **in progress** (started 2026-12-28). Everything below is *from Claude* unless marked otherwise. *From user:* Claude makes the milestones' decisions and reports them at the end. Labels are explained in [overview.md](overview.md). The design is [R17](../research/r17-host-queues.md); this file is the plan and the record.

## Contents

- [1. Goal](#1-goal)
- [2. Decisions this milestone starts from](#2-decisions-this-milestone-starts-from)
- [3. Phases and results](#3-phases-and-results)
- [4. Design](#4-design)
- [5. Measurements](#5-measurements)
- [6. Open questions](#6-open-questions)

## 1. Goal

*From user* (2026-12-28):
- "There should be input and output queues that are driven by the host. A graph can have multiple host-managed input and output queues."
- "Can we reuse koibl_io, koibl_emit, koibl_pop, koibl_close for the queue operations, and just define them differently on host/device?" Then, on making the host a stage and adding `koibl_close` to stages as well: "Yes to both."
- "If you need a host-side coroutine library, use minicoro.h."

Until M6 a run is a batch. The host writes every input to device memory, `koibl_run` blocks until every stage has returned, and only then does the host read results. M7 lets the host take part while the graph runs:

```c
koibl_stage *host = koibl_host_stage(g);
koibl_produce(host, jobs, 16);          // the host feeds jobs
koibl_consume(host, results);           // and reads results
...
koibl_io *io = koibl_start(g, opts);
koibl_emit_n(io, 0, job, n);
int k = koibl_pop(io, 0, buf, max);     // waits; 0: results closed and empty
koibl_close(io, 0);                     // end of stream on jobs
koibl_run_stats st = koibl_wait(io);
```

A graph then runs for as long as the host keeps its outputs open.

Done when:
1. A graph with several host-fed and host-read queues passes on x86 (CPU runtime, jittered; and `koibl_run_host`), on the board, and across cells in the simulator. The test covers random record sizes, closes at random points, a stage that closes one output early with `koibl_close`, a generator stopped by a control queue, and backpressure (a host that stops popping for a while).
2. One run on the board stays alive across at least 10⁶ records and ends cleanly when the host closes.
3. The board's round-trip latency and throughput through host queues are measured. M6's board numbers (g1_koibl, kvg2) don't regress.
4. Everything that ran before still runs: `koibl-cpu-test.sh`, the plugin tests, every program on the board, g1_koibl across cells.

## 2. Decisions this milestone starts from

- R17 as revised: the host is a stage, the host uses the stage API, and `koibl_close` works on both sides.
- koibl keeps its names (stage, queue, pop/emit). The new names are `koibl_host_stage`, `koibl_start`, `koibl_poll`, `koibl_wait` and `koibl_close`.
- Host coroutines, if any are written or reworked, use minicoro.h. The host stage itself needs none (4.3).

## 3. Phases and results

| Phase | Status | Result |
|---|---|---|
| P1 API, x86 and `koibl_close` | done | `tests/hostq` passes on the CPU runtime (1-4 workers, 12 jitter seeds with 2, 3 and 8 threads) and on `koibl_run_host`, with 1024- and 24-word host rings; every other program still passes `koibl-cpu-test.sh` |
| P2 board | done | `tests/hostq` passes on the KV260 at 1-4 workers, with 1024- and 24-word rings, with the same counts as x86; `tests/hostq_bench` moves 1M items each way and ends cleanly. M6's programs pass; `tests/switch` is 4% slower and g1_koibl's streaming phase 2-4% (I-cache layout, section 5) |
| P3 cuda-lite (replicant patch, several cells) | done | `tests/hostq -DHOSTQ_SPREAD=1` (work in cell 1, gen in cell 2, so the host rings are in two other cells' DRAM) passes in the 2x2-cell simulator at 1 and 4 workers; g1_koibl across cells passes, 10% faster than M6 (section 5.2) |
| P4 idle cost and the bridges | done | An idle host queue costs a busy graph 2% at one worker (8% with four idle queues) and nothing measurable at four workers; the bridges between cells, now waiting on the ring's word, are 10% faster on g1_koibl (section 5.3, 5.2) |
| P5 write-up | done | This file, [R17](../research/r17-host-queues.md), bringup.md B31, the API comment in koibl.h, overview.md, review-guide.md |

## 4. Design

### 4.1 The host stage

- `koibl_host_stage(g)` returns a stage kept *outside* the graph's stage array, in `g->host`. `koibl_consume` and `koibl_produce` work on it as on any stage. Its queues count it as their producer or consumer, so `koibl__check`'s "every queue has a producer and a consumer" holds.
- Because it isn't in the array:
  - the cycle check never sees it: host → A → host is allowed (R17, forward progress);
  - no runtime schedules it;
  - each platform's run adds what carries its queues (4.2).
- The bound of a host output is the largest frame the host sends in one commit. It becomes the output bound of the internal `recv` stage that carries it. As for any stage, the host's bounds must fit in koibl's 128-word output buffer.
- One host stage per graph.

### 4.2 Rings

A host queue's transport is the cross-cell bridge's ring, in DRAM:
- **Host output o** (a queue q the host feeds): host → ring → `recv` → q. `recv` replaces the host as q's producer.
- **Host input i** (a queue q the host reads): q → `send` → ring → host. `send` replaces the host as q's consumer.

The ring format changes, for the bridges too:
- **Positions run modulo 2·size.** Today the tail and head are uint32 word counts, and the slot is `count % size`. With a size that isn't a power of two (the bridges use 112), the slot sequence breaks when the count wraps at 2³². A graph that runs indefinitely would reach that. Positions modulo 2·size never wrap wrongly, and full and empty stay distinguishable.
- **The closed flag is in the tail word:** `tail = 2·position + closed` (since 2027-01-02 the flag is the word's top bit and the rest is the plain position, `KOIBL_TAIL_CLOSED`). The reader reads one word. Waiting on that word (4.4) then wakes the reader both when data arrives and when the ring closes. With a separate closed word, a reader that went to sleep on an unchanged tail would never see the close.

### 4.3 The host's koibl_io

- The host's io is a third kind of `koibl_io` on the host build, next to step and blocking stages. It has `io->host` set, pointing at the run's session. The host definitions of `koibl_try_pop`, `koibl_pop`, `koibl_pop_n`, `koibl_pop_any`, `koibl_emit`, `koibl_emit_n`, `koibl_room` and `koibl_close` check it first. `koibl_state`, `koibl_stage_io`, `koibl_yield` and `koibl_yield_on` abort on it.
- **Emits** go into a frame per output: at most `bound` words, sent when full, and at the host's next wait, poll, pop or close. Every emit since the last of those is one commit, as every emit in a stage's step is one commit. `koibl_emit_n` keeps its items together, as in a stage.
- **Pops** read a growing host-side buffer per input. Every host wait, poll, pop and close first drains every host input's ring into its buffer. So the graph never waits on the host for long, and the host can't deadlock it (R17).
- **Waits** loop: service the rings (flush frames, drain inputs), check, then let the run advance. Advancing is per platform:
  - x86 CPU runtime: yield the thread;
  - `koibl_run_host`: run one scan of the graph;
  - board: spin;
  - cuda-lite: the patched poll that advances the simulator.

  No coroutine is involved: the host stage is the program's own thread.
- **The session** stays valid after `koibl_wait`, so the host can pop what `koibl_wait` drained. The next `koibl_start` on the graph frees it. Only one run is active at a time.

### 4.4 Waiting on ring words

- `recv` and `send` are step functions. Today an empty `recv` returns `KOIBL_BLOCKED`, and every scan claims it and tries again.
- Now `recv` sets `pending = KOIBL__WAIT_WORD` on its ring's tail word, with `seen` the value it last read. `send` with a full ring waits on the head word the same way. The scan tests the word with one load and no claim.
- The worker loop stores a step function's wait word on `KOIBL_BLOCKED`, as it already does for blocking stages.

### 4.5 koibl_close in a stage

- `koibl_close(io, o)` in a stage:
  1. commits what the step emitted on o so far, and gives back the rest of o's reservation;
  2. fences, then decrements o's open count;
  3. marks o closed in the stage's descriptor.
- The worker reserves nothing on a closed output, `has_room` ignores it, and `finish_stage` skips it.
- An emit on a closed output is an error.
- A tile reads the closed mask from DRAM after it claims a stage, into its local copy, so the scan reads no extra word. A tile whose copy is stale may skip the stage while a closed queue is full. Only a delay: the tile that closed the output has the fresh mask and still runs the stage.
- On the tiles the mask lives in the stage's `pending` word, bits 16 and up; the low 16 bits are the wait, read signed. `KOIBL_RT_STAGE_BYTES` stays 192. (P1 gave the mask its own word and the descriptor 224 bytes; P2 folded it in, so `has_work` reads the mask with the wait it already loads.)
- `has_work` leaves the word it read in a DMEM static (`pend_word`) for `try_step`. An `int *` out-parameter made `koibl_worker` about 200 bytes bigger and a switch 16 cycles slower (section 5).

### 4.6 Per platform

| Platform | Host queues | Advancing a wait | Start and end |
|---|---|---|---|
| x86 CPU runtime | rings in host memory; `send`/`recv` steps mirror the tiles' line by line; C11 atomics for ordering | `sched_yield` | threads start; done count |
| `koibl_run_host` | direct: the host's frames go straight into the queue rings | one scan | the scan loop, split into start and scan |
| board | rings in the koibl heap through the vcache window | spin | the mailbox launch split into start and poll |
| cuda-lite | rings in the cell's DRAM; `memcpy` to and from the device | patched poll | patched launch and poll |

- The CPU runtime's watchdog counts the host's ring traffic as progress, so a graph waiting on a thinking host isn't a deadlock.
- On the tiles, `send` and `recv` are built for the board as well as cuda-lite. Their I-cache footprint matters only to graphs that use them, but every program's layout shifts, so M6's board numbers get checked again (P2).

## 5. Measurements

### 5.1 The board (P2)

KV260, 2x2 tiles, 2026-12-28. Logs `logs/hb-board-{hostq,hostq_bench,switch,g1_carp,order,yield}.*-20261228-1[5-9]*`.

`tests/hostq_bench`, cycles per item (round trip for latency):

| Phase | w=1 | w=4 |
|---|---|---|
| latency (one record there and back) | 4438 | 3818 |
| stream (host → tiles → host, 1M items) | 228.3 | 155.7 |
| in (host → sink) | 128.4 | 76.7 |
| out (generator → host) | 93.3 | 67.6 |

- Traffic from the tiles to the host is bounded by BlackParrot's uncached DRAM loads through the vcache window: each word it reads is a round trip.
- **The host's buffers must not grow without bound** (fixed in P2). The first `out` run wrote thousands of "Errant request packet" lines and BlackParrot exited with 128: the host kept draining output rings into a buffer nobody popped, and malloc ran into the koibl heap. Now an input is drained only while its buffer is empty, except inside `koibl_wait`, which drains everything so a full ring can't deadlock the run; and BlackParrot fails loudly if a buffer reaches 0x84000000.
- A recv stage's bound is `max(host bound, min(64, queue capacity))` (`koibl__recv_bound`): with the host's bound alone (often 1) `in` ran at 236 cycles per item at w=1.

M6's programs, against a worktree at edf7583 run the same day (kvg and kvg2: M6's B30 logs, `-20261228-1506*`):

| Program | M7 | M6 |
|---|---|---|
| switch, cycles per switch | 423 | 405 |
| g1_koibl stream w=1..4 | 371.44 / 179.14 / 121.15 / 91.83 | 355.77 / 172.65 / 118.86 / 89.09 |
| g1_koibl bulk w=1..4 | 437.23 / 300.11 / 299.56 / 281.70 | 438.28 / 298.63 / 299.51 / 281.54 |
| g1_koibl on BlackParrot (`koibl_run_host`) | 472.71 | 449.89 |
| order scan w=1 | 871,010 | ~900,000 (B30) |
| yield w=1 | 1,492,137 | 1.50M (B30) |
| kvg stream D=1 F=1 w=1 / D=2 F=2 w=4 | 86,961,875 / 42,890,756 | 86,943,493 / 42,897,522 |
| kvg2 stream G=1 F=1 w=1 / G=2 F=2 w=4 | 46,648,716 / 24,226,711 | 46,751,881 / 24,110,446 |

- **switch** went 405 → 448 over P1 and P2 before any tuning. Bisecting on the board: M6's `has_work`/`try_step` in the P2 tree ran at 406; adding only the decode of the pending word and the closed check cost 28 cycles, of which 16 came from passing the word back through an `int *` (gcc then grew `koibl_worker` by ~200 bytes). With the word in a DMEM static, branch hints on the new branches and `finish_stage` in the cold section: 423.
- **g1_koibl's streaming phase** depends on placement, not instruction counts: its hot set (~5 KB with the stages) is bigger than the 4 KB I-cache, so the stages share sets with `koibl__commit`, `koibl__coro_step` and `has_work`. One intermediate P2 build ran stream w=1 at 348.25 (faster than M6) and the final one at 371.44, with only the worker loop changed. Same lesson as B18 and B30; no attempt here to pin the layout.
- **On BlackParrot** `koibl_run_host` became start, scan and finish (so a host stage can advance it); its state moved into `struct koibl__rh`, and each scan checks `s->closed` per output. 5%, on the path where BlackParrot runs the graph itself.

### 5.2 cuda-lite, several cells (P3)

Simulator `pod_X2Y2_ruche_X4Y2_hbm`, 2026-12-28; logs `logs/hb-multicell-carp-{hostq-mc,g1s}.*-20261228-18*`.

- **Patch 0004** (`patches/replicant/`): `hb_mc_device_podv_kernels_start` and `hb_mc_device_podv_kernels_poll`, and a DPI receive that accepts a timeout. The first version stopped after a fixed number of `top->eval()` calls and so could stop outside the clock window. The next `hb_mc_manycore_get_cycle` then failed the counter's assertion (`read() must be called when clk_i == 1`). The timeout now counts only tries that were in the window and found the FIFO empty (`NOT_VALID`).
- **The simulator runs only while the host talks to it.** The host's ring loads and stores are packets, so they move the simulation on. On cuda-lite `koibl_cycles()` also polls once while a `koibl_start` run is live, so a host that spins on the clock (hostq's stall) doesn't stop time.
- A host queue's ring sits in the DRAM of the cell where its device-side stage runs: the recv stage of a fed queue goes with the queue's consumers, the send stage of a read queue with its first producer. A producer in another cell then reaches it through an ordinary bridge (not exercised by hostq, whose producers share a cell).
- `tests/hostq` (150–200 jobs, 10–19 tokens, 5,000-cycle stalls): w=1 288,003 cycles in 70 steps; w=4 140,332 in 134 steps; PASS, 213 s of wall time.
- **g1_koibl across cells** (`-DN_IDS=256 -DG1_PHASES=0x108 -DG1_SPREAD=1`): stream w=4 124.00 cycles per item in 178 steps, against 137.49 in 173 for M6 (B30). The bridges use the new ring format and wait on the ring's word (`KOIBL__WAIT_WORD`) instead of polling.

### 5.3 What an idle host queue costs (P4)

`tests/hostq_idle` on the KV260: gen emits 200,000 items to sink, which sends their sum to the host; the host also holds K outputs open, each to a stage that waits on it, and closes them once it has the sum. Cycles per item until the host has the sum; "plain" is gen and sink under `koibl_run` with no host stage.

| Workers | plain | K = 0 | K = 1 | K = 4 |
|---|---|---|---|---|
| 1 | 88.03 | 89.50 | 91.28 | 96.60 |
| 4 | 44.48 | 44.56 | 44.60 | 44.65 |

- Each idle queue's recv stage waits on its ring's tail word (`KOIBL__WAIT_WORD`), so every scan of every worker loads that word from DRAM: about 2% per idle queue when one worker does everything. With four workers the scans run on workers that would be idle anyway.
- A host stage with nothing idle (K = 0) costs 1.7% at one worker: the send stage that carries `done` and its scans.

All of done-when holds: `koibl-cpu-test.sh` and the plugin tests pass; on the board hostq, hostq_bench, hostq_idle, g1_koibl, order, yield, switch, kvg and kvg2 pass; hostq and g1_koibl pass across cells. The regressions against M6 are the I-cache ones in 5.1.

## 6. Open questions

From R17: records over 128 words, abort, a cap on the host's buffers, more than one host stage.
