# Milestone 11: explicit io types, typed handles over queue kinds

Status: **done** (2026-12-29), after M10, last of M12, M13, M10, M11 (*from user*, 2026-12-29). Runs "across cells" are on M13's two-cell bitstream, not the simulator (*from user*, 2026-12-29: "Don't bother with hardware simulation tests anymore"). Everything below is *from Claude* unless marked otherwise. *From user:* Claude makes the milestones' decisions and reports them at the end. Labels are explained in [overview.md](overview.md).

## Contents

- [1. Goal](#1-goal)
- [2. Decisions this milestone starts from](#2-decisions-this-milestone-starts-from)
- [3. Phases and results](#3-phases-and-results)
- [4. Design](#4-design)
- [5. Measurements](#5-measurements)
- [6. Open questions](#6-open-questions)

## 1. Goal

*From user* (2026-12-28): "I think we will want to build a library of specialized queues like this eventually. And if we can abstract over their API eventually too, that would be good so that the host can decide which is most efficient." (2026-12-29): "I wonder if the cost could be mitigated by some functions like `koibl_c2c_io *koibl_io_get_c2c(koibl_io *io, int port)` ... Then inner loops would execute quickly over the actual type," and of the handles: "It would be just like koibl_io, but with a specific input or output port number, and you wouldn't need to switch on type." Then: "the queues + benchmarks first, then the explicit io types" ([milestone10.md](milestone10.md) is the first).

*From user* (2026-12-29), on names: "Let's call it c2cdirect instead of just c2c," then, on the proposal to name the kinds by their producers and consumers rather than by where they run: "I like your naming suggestions. If the host queues have to be different, we can call them host_spsc."

The design is [R18](../research/r18-queue-library.md#typed-handles): `koibl_io` holds one typed state block per input and output, laid out by its queue's kind; a stage may ask once for a typed handle, a pointer to one block, and run its loop on that kind's inline code. The host still picks each queue's kind; a getter returns NULL when the kind isn't the one asked for, and the stage uses the generic `koibl_pop`/`koibl_emit`.

Kinds in M11, named for who may write and read them; where a queue lives (a cell, another cell, the host) is the host's choice:

| Kind | What | Was called | Today |
|---|---|---|---|
| `mpmc` | many producers, many consumers: `koibl_mpmc` in DRAM, emits buffered in DMEM and copied at commit | t2t | every queue a stage sees |
| `spsc` | one producer instance, one consumer instance: a ring with one writer per word, so no atomics; commits kept whole as frames (a length word, then the items); the closed flag in the tail word | c2c | the bridges' ring between cells, used only by the built-in send and recv |
| `spmc` | one producer instance, many consumers, in DRAM, emits written straight into the slots (no buffer, no copy at commit) | t2tdirect | nothing |
| `host_spsc` | the host's rings, only if they can't be `spsc` (P4) | | the host rings behind `koibl__ring_ops` |

What was called c2cdirect is not a kind: it is the host giving a producer an `spsc` output straight into the consumer's cell, so the send stage goes. The mirror case gives a consumer an `spsc` input, so recv goes.

Done when:
1. `koibl_io` has the per-output and per-input blocks, and with every queue `mpmc` the programs M8 and M9 run pass on x86, the board and across cells, within 3% of M9's cycles (the I-cache).
2. `spsc` is a kind behind `koibl_io`; send and recv are ordinary stages over it, and the bridges are no slower than M9's.
3. The host leaves out send for a single-instance producer and recv for a single-instance consumer; g1_koibl and kvg2 pass across cells that way, with cycles reported against the bridges.
4. The host queues are `spsc`, or `host_spsc` with the reason written down.
5. R18-Q1 is answered by a microbenchmark; `spmc` is built if it pays, chosen by the host for single-producer queues, and forced each way in the tests.
6. A debug build catches a handle field copy kept across a wait.

## 2. Decisions this milestone starts from

- **Handles are `koibl_io`'s blocks** (*from user*, R18-Q5's proposed answer). `io` is at the same DMEM address on every tile, so a handle follows a blocking stage between tiles; the resuming tile's worker refills the block. On the CPU runtime and `koibl_run_host`, `io` doesn't move.
- **The address rule and the field rule** ([R18, "The rules for a handle"](../research/r18-queue-library.md#the-rules-for-a-handle)): a block holds only local DMEM addresses of per-step state, global addresses of one tile's memory, and DRAM addresses; a stage copies a handle's fields into locals only in a loop that can't wait.
- **Kinds are named by their producers and consumers** (*from user*), not by where they run: what a stage may assume is set by how many write and read, which also decides atomics, in-place writes and whether a queue can cross cells.
- **The host chooses; stages may look.** No stage declares a required kind. The automatic choice is a table from the graph's facts (producer and consumer instances, cells) to kinds, with `koibl_queue_new_kind` as an override for tests. Where an `spsc` ring lives is part of that choice: the consumer's cell's DMEM (as the bridges' are now), or DRAM.
- **The generic path stays and stays small:** `koibl_emit(io, o, v)` keeps `mpmc` inline and calls out of line for other kinds, so a stage that never takes a handle pays one compare.
- **Getters take a direction:** `koibl_io_get_out_<kind>(io, o)`, `koibl_io_get_in_<kind>(io, i)`, since inputs and outputs are numbered apart; handle types are `koibl_<kind>_out` and `koibl_<kind>_in`.
- **`spsc` before `spmc`:** `spsc` exists and removes stages; `spmc` waits on R18-Q1.
- **As few implicit buffers as possible** (*from user*, 2026-12-29: "the less implicit buffers we have with these queue designs the better"). An implicit buffer is one the stage didn't ask for and the queue's capacity doesn't count: today's `q_p` before each send, and `mpmc`'s output buffer in DMEM. Direct `spsc` outputs remove the first and `spmc` the second. An `spsc` ring's DRAM overflow is not implicit: the program asks for it and sizes it, as part of the queue's capacity (`koibl_queue_new`'s `cap`) (*from user*).
- **An `spsc` ring lives in a tile's memory if it fits, and spills to DRAM** (*from user*, [4.5](#45-where-an-spsc-ring-lives)).
- **Not in M11:** pinning a consumer to its ring's tile for local reads (R18-Q2), broadcast (R18-Q3), and an ordered kind (after M10-Q3).

## 3. Phases and results

| Phase | What | Status |
|---|---|---|
| P1 | `koibl_io` restructured into `out_kind[]`, `in_kind[]` and per-kind blocks, `mpmc` only, on the tiles and the hosts; no regression | Done: blocks on the tiles (the host's `koibl_io` is opaque, so its blocks wait for P4); every output block starts with `koibl_out_head`. Board: switch and g1 unchanged, yield +2.0% |
| P2 | `spsc`: the bridge ring as a kind; send and recv as ordinary stages over it (`mpmc` in, `spsc` out; `spsc` in, `mpmc` out) | Done ([4.7](#47-p2-as-built)): send and recv are one step, `koibl__copy`; bridges as fast as P1's or faster (g1 across cells −6%, kvg and kvg2 within 1%) |
| P3 | The host leaves out send and recv for single-instance producers and consumers | Done ([4.8](#48-p3-as-built)): send goes for every single-instance producer; recv goes only where the ring holds the queue's capacity. kvg2 across cells −2.4% with 57% fewer steps, the rest within noise |
| P4 | Host queues: the host rings as `spsc`, or `host_spsc` | Done ([4.9](#49-p4-as-built)): `spsc`; the tiles' `koibl__send` and `koibl__recv` are gone. hostq, hostq_idle, hostq_bench and backends pass; hostq_bench's round trip is +5% at w=1, the same at w=4 |
| P5 | R18-Q1: a microbenchmark of in-place emits against the buffer and copy, by record length; `spmc` if it pays | Done ([4.10](#410-p5-spmc-is-dropped)): in place saves 13-16 cycles an item (3% at one item, 15% at 64), but only with a typed, strided emit; the layout `koibl_emit` could write in place costs every queue 5-8%. `spmc` is dropped |
| P6 | The debug check (a generation counter every wait bumps) | Done ([4.11](#411-p6-as-built)): spans (`koibl_out_span`, `koibl_out_wrote`) and the kind getters on tiles and hosts; `-DKOIBL_DEBUG_HANDLES` fails a run that writes a span after a wait with `KOIBL_ERR_HANDLE`, on one cell and across cells. The release build is unchanged (switch 645 on both) |
| P7 | Tests: x86 (jittered), the board, across cells; measurements | Done ([5](#5-measurements)): x86 suite (23 tests, jittered) passes; the board set passes on manycore2c, one cell and across cells, and the grid checks (backends, handles, hostq on the 4×2; backends, handles on BlackParrot's 2×2) pass. Against M10: switch +9.7%, everything else within ±1% or faster; `koibl_io` 240 bytes (−28), `koibl_worker` +180 bytes |
| P8 | Docs: bringup.md, R18, README's stage API, overview.md | Done: bringup.md B38, R18 (Q1 answered, Q5 built, the kinds table), overview.md. README is left alone: it has the user's own uncommitted edits, and M11 removed nothing from the stage API it describes |

## 4. Design

### 4.1 The blocks (P1)

```c
typedef struct { int *buf; int count, bound; koibl_mpmc *q; } koibl_mpmc_out;
typedef struct { uint32_t ring, size, tail, head; int count, bound; } koibl_spsc_out;   // ring: a global address
typedef struct { int *slot; int pos, end; koibl_mpmc *q; } koibl_spmc_out;

typedef struct koibl_io {
    ...                                 // final, pending, coro, wait, watch, seen, held, ...
    uint8_t out_kind[KOIBL_MAX_IO], in_kind[KOIBL_MAX_IO];
    union { koibl_mpmc_out mpmc; koibl_spsc_out spsc; koibl_spmc_out spmc; } out[KOIBL_MAX_IO];
    union { koibl_mpmc_in mpmc; koibl_spsc_in spsc; } in[KOIBL_MAX_IO];
} koibl_io;
```

The worker fills a stage's blocks from the queue table before a step (as it fills `in[]`, `out[]`, `buf[]`, `bound[]` now), by kind. The kind comes from the queue's descriptor, which the host writes. The host-side `koibl_io` (behind `koibl_hio`) gets the same getters, with blocks over its rings.

### 4.2 `spsc` (P2, P3)

The ring is today's bridge ring (koibl.h, "bridges"): words reached by global address, `tail` written only by the producer (2 × position + closed), `head` only by the consumer, positions modulo 2 × size, each commit one frame. As a kind:
- **Reserve:** a step needs `bound + 1` words of room (the frame's length word). The producer keeps its last read of `head` and loads it again, remotely, only when short, as send does; the worker's "can run" test uses the kept value.
- **Commit:** the frame, `koibl_fence`, then `tail`.
- **Pop:** whole frames only, so the consumer sees the producer's commits unsplit (milestone3.md 4.3 relies on this). A consumer waits on the tail word, which also carries the close.
- **Send and recv** become ordinary stages: send pops `mpmc` and emits `spsc`, recv the reverse. Their code is the generic pop and emit; the special step kinds (`KOIBL_KIND_SEND`, `KOIBL_KIND_RECV`) go.
- **Leaving them out (P3):** when a cross-cell queue's producer has one instance, the host makes that producer's output the `spsc` ring and drops `q_p` and send; when the consumer has one instance, its input is the ring and recv and `q` go.

### 4.3 Host queues (P4)

The host rings (`koibl__ring`, `koibl__ring_ops`, R17) are also single-writer rings. P4 compares them with the bridge ring: the frame format, the close, and that a send to the host may cut frames (koibl.h, "bridges": the host sees items, not commits). If one layout serves both, the host's queues are `spsc` and `koibl__ring_ops` shrinks to where the ring lives; otherwise they are `host_spsc` (*from user*), with the difference written down.

### 4.4 `spmc` (P5)

With one producer instance nobody else claims slots, so the producer owns `tail`. Before a step the worker reserves the output's bound as now; the block's `slot`, `pos` and `end` point at the reserved slots. `koibl_spmc_emit(h, v)` stores to `slot[pos++]`; when `pos == end`, an out-of-line call commits what was written (the slots' sequence words, then `tail`), reserves more, and may wait. Records stay contiguous because only this producer writes. The generic `koibl_emit` on such an output takes the same path, out of line.

### 4.5 Where an `spsc` ring lives

*From user* (2026-12-29): "tile's memory if it fits, spill to DRAM." This is the overall plan's rule (overview.md: "Spill to DRAM, keep data on chip when possible") and R5's spill design ([R5](../research/r5-queues.md#spilling-a-queue-to-dram)):
- **At setup** the host puts the ring in a tile's DMEM arena (`koibl_bridge_arena`, `KOIBL_BRIDGE_WORDS`) if there is room; if there isn't, the whole ring goes in DRAM.
- **At run time**, when a ring in DMEM is full, the producer writes to an overflow ring in DRAM and sets a flag the consumer reads. An `spsc` queue is in order, so every later commit goes to the overflow until it drains, and then the producer switches back.
- **Across cells** the overflow can't be in the consumer's cell's DRAM: the producer's DRAM addresses reach only its own cell. It goes in the producer's cell's DRAM, and a send stage moves it into the ring as room appears. That is what `q_p` and send do now, for every commit; with a direct `spsc` output, they handle only the overflow.

### 4.7 P2 as built

Where it differs from 4.1 and 4.2 (*from Claude*):
- **Kinds are a word, not arrays.** `koibl_io.kinds` holds 4 bits a port (inputs at 4 × i, outputs at 16 + 4 × o), and the worker's stage cache and `koibl_rt_stage` keep the same word (in the padding of `done`'s line, so `KOIBL_RT_STAGE_BYTES` stays 192). One store fills it each step, and 0 means every port is `mpmc`.
- **An `spsc` side is a `koibl_spsc` in its own cell's DRAM**: the ring's global address, its size, and the position (the producer's tail, or the consumer's current frame) with one more word (the head last read, or how much of the frame is taken). The queue table's entry for that queue holds each cell's own side (`koibl_desc_queue.init`, bits 8-11, `KOIBL_DESC_SPSC`). The host writes both sides, and tile 0 initializes nothing for them.
- **Emits go straight into the ring** (by remote stores) when the frame can't reach the ring's end, and otherwise into the step's DMEM buffer, copied at commit with the wrap. The first try kept frames contiguous with spare words past the end. That made `q_p`'s capacity follow the ring, but `koibl_mpmc` needs a power of two (it masks with `cap - 1`), and kvg across cells hung with a `q_p` of 42.
- **`q_p` is 64 when the cell's rings have room** for 64-item frames (`KOIBL_BRIDGE_MAX_BATCH`), else the producers' largest bound rounded up to a power of two. With 16, g1 across cells took 197 cycles an item against 126.
- **Rings share a tile's arena evenly**: ring *r* of a cell goes to tile *r* mod 4, so one ring a tile gets 248 words and two get 120 each (M9: 112 each, always).
- **Send and recv are `koibl__copy`**, an ordinary step function: it pops at most the output's room straight into its buffer (for send, the ring). Send's bound is `q_p`'s capacity, so it moves all that is ready, whole commits. `spsc` pops whole frames while they fit, so recv, whose bound holds a frame, moves the producer's commits unsplit. `KOIBL_KIND_SEND` and `KOIBL_KIND_RECV` stay for the host rings (P4).
- **The scan polls the ring itself**: a stage with an `spsc` input is ready when the tail word (a remote load, which also carries the close) is past its position. One with an `spsc` output has room when its last read of the head leaves a frame's worth, and otherwise it reads the head again. The bridges no longer use `KOIBL__WAIT_WORD`.
- **The I-cache decided the code's shape.** Every `spsc` path is out of line, but the tests stay in the shared step: a cold copy of the step for stages with an `spsc` port made g1 across cells 20% slower. Moving the worker's stage-cache setup out of line moved the stage code onto other sets and made g1 14% slower. The shape kept, with tests inline in `has_work`, `has_room` and `try_step`, has `koibl_worker` at 0x688 bytes against P1's 0x5e4.

### 4.8 P3 as built

- **A producer that is the only instance in its cell** gets the ring as its output: its frames are its commits (at most its bound), and `q_p` and send go. This is neutral or better on every program measured. It is the M11-Q3 case: g1, kvg and kvg2 don't stop more often (kvg and kvg2's draws and geoms each write their own queues).
- **A consumer that is its queue's only instance, fed by one ring and nothing else,** reads the ring only if the ring's size is at least the queue's capacity (`koibl_queue_new`'s `cap`). Otherwise recv stays and moves the ring into `q`. With no such test, kvg across cells took 15% longer and kvg2 8% longer: their 256-item queues were replaced by rings of 120 and 248 words, and a draw blocked on one full ring starves the other bands. That is the 4.5 spill's job; until it exists, the capacity the program asked for is kept by keeping `q`. Unrolling the consumer's remote loads (four in flight) changed nothing, which rules out load latency.
- `q` stays allocated, unused, for a consumer that reads the ring, so `koibl_queue_hwm` reads 0 there.
- `-DKOIBL_BRIDGE_DIRECT` (host) forces it: 0 is P2's bridges, 1 producers only, 2 consumers only, 3 (the default) both, under the rule above. Every program passes at 0 to 3.

### 4.9 P4 as built

The host rings needed no change. They already had the spsc layout: the same header words (`KOIBL__RT`, `KOIBL__RH`, `KOIBL__RD` are the tiles' `R_TAIL`, `R_HEAD`, `R_DATA`), frames of a length word then the items modulo the size, and the tail word's close bit. Their tiles' state blocks also match `koibl_spsc` word for word (ring, size, position, the other side's position). So:
- **A host queue's send and recv are `koibl__copy`**, like a bridge's. Tile 0's setup gives a `KOIBL_KIND_RECV` stage its State, a `koibl_spsc` on the ring in DRAM, as its one `spsc` input, and a `KOIBL_KIND_SEND` stage the same as its one `spsc` output. `koibl__dev_setup` writes that `koibl_spsc`. Nothing else on the ARM or BlackParrot side changed: `koibl__ring` and `koibl__ring_ops` remain the host's end of the same rings.
- **The split goes.** M7's send to the host cut a commit to fit the room left. A copy's frames are whole, of at most `KOIBL_BUF_WORDS` (128) items (its step buffer, for a frame that wraps). The host still sees items, not commits.
- **`host_spsc` is not needed**: one layout serves both, and `koibl__ring_ops` is only where the ring is and how the host reaches it.
- **Not done in P4**: a single-instance producer or consumer on a host queue could use the host's ring directly, as P3 does for bridges. Its send or recv stays. Done after P8 ([4.13](#413-host-queues-after-p8)).
- **The cost**: hostq_bench's round trip at w=1 is 9,564 cycles against M13's 9,102 (+5%, two runs), and the same at w=4 (9,100 against 9,108). With one worker, an idle scan now reads the send's and recv's `koibl_spsc` sides (DRAM), where recv had no input and send no output to test. Streams and the host's bulk transfers (stream, in, out) are within 1.5%.
- BlackParrot's backend runs the same tile code and descriptors. It was not run on the board in P4, because the BlackParrot bitstream is the old 2×2, kept for grid checks (*from user*, 2026-12-29). When it was, after P8, its round trip had regressed by 44% ([4.13](#413-host-queues-after-p8)).

### 4.6 The debug check (P6)

Under `KOIBL_DEBUG_HANDLES`, every block has a generation word that every wait increments, and the inline operations take the generation read when the stage copied the fields; a mismatch traps with the stage and output. The release build has neither. (As built, the count is per stage and a mismatch fails the run: [4.11](#411-p6-as-built).)

### 4.10 P5: `spmc` is dropped

`tests/emitbench` (M11-Q1, R18-Q1) runs one stage on one tile. It pushes 2,000 records of L items through a `koibl_mpmc` of its own and pops each back, either through a DMEM buffer the commit copies (what `koibl_emit` does) or straight into the slots (what `spmc` would do). Cycles per item, on manycore2c:

| L | copy | in place | saved |
|---|---|---|---|
| 1 | 513.5 | 500.2 | 2.6% |
| 4 | 195.3 | 180.8 | 7.4% |
| 16 | 125.3 | 109.3 | 12.8% |
| 64 | 106.9 | 90.5 | 15.3% |

The saving is the copy, 13-16 cycles an item. But an `mpmc` slot is `{seq, value}`, so the slots are strided: the generic `koibl_emit`, whose buffer is a plain array of items (and `koibl_out_span`'s `at`), can't be the slots. Splitting the slots into a sequence array and a value array would make them linear, and that was tried. It cost every queue: yield +8%, g1 +5%, and the benchmark's own copy path +8% (523.6 / 206.3 / 134.0 / 115.3), with in place only back where the interleaved copy was. (Not the layout itself, it turned out: [4.15](#415-why-spmc-slowed-the-other-queues-after-p8).) So in place pays only through a typed `koibl_spmc_emit` that knows the stride, for stages written against it, and only for records of 16 items or more. That is not worth a kind. A single-instance producer across cells already writes the ring in place (P3), which is where long records went in the programs measured. `spmc` is dropped, and the kinds stay `mpmc` and `spsc`.

### 4.11 P6 as built

- **Spans.** `koibl_out_span(io, o)` gives `{at, room, gen}`: where the next items go and how many fit before an emit would wait. On the tiles that is the step's buffer, or the ring itself for an `spsc` output that writes in place. `koibl_out_wrote(io, o, span, n)` adds n. A host has a per-output buffer (256 words, per thread on x86) that `koibl_out_wrote` emits. `koibl_io_get_out_mpmc`, `_spsc` and the `in` pair give a port's block, or NULL if its kind differs (always NULL on a host).
- **The check.** Under `-DKOIBL_DEBUG_HANDLES` a span carries the stage's generation, which every wait (`koibl__yield`, so every `koibl_pop`, `koibl_emit`, `koibl_yield` that blocks) and every commit inside a step increments. `koibl_out_wrote` with an older generation, or with more than `room`, drops the items and sets the descriptor's error word to `KOIBL_ERR_HANDLE` (4). `hb_collect` names it, and on a host the run's `error` is the same. The run goes on, so the test can read what happened.
- **The count lives in the stage's `koibl_coro`** (`dbg_gen`, its old padding word), not in the worker. A per-tile count missed the misuse: the stage resumed on another tile whose count happened to match. The host's `co_io` is rebuilt every step, so it keeps `gen` across the rebuild.
- **Release builds have none of it.** The first version kept the error pointer, its static and the fault function in every build, and switch went from 645 to 675 cycles (I-cache placement, as in P2). Under `#ifdef`, switch is 645 again and the binary's hot code is P4's.
- **`tests/handles`**: a generator that writes through spans and a checking sink. It passes on hb and cpu, with and without the debug build, and across cells (`HANDLES_SPREAD=1`, where the span is the bridge ring). `HANDLES_MISUSE=1` yields inside its fourth span, and the debug build reports `error=4` on every backend. handles, handles-debug and handles-misuse are in `scripts/koibl-cpu-test.sh`, and the x86 suite passes (23 tests, jittered).

### 4.12 `spmc` under `-DKOIBL_SPMC` (after P8)

*From user* (2026-12-29): "Bring back spmc under a macro guard. It would be good to come back to it to see if we can make it faster." It is the 4.4 design, built for the hb backend, and off by default. Without the macro, the tile code is byte-identical to the release build (`objdump -d` of g1_koibl's kernel compared), and switch is still 645.
- **The choice.** `hb_layout` marks a queue `KOIBL_DESC_SPMC` when it has one producer instance, in the queue's cell (not a bridge ring), including bridges' `q_p` and recv outputs. Only the producer's port is `spmc`; tile 0's `setup` gives its consumers an `mpmc` input. BlackParrot's and the CPU backends never choose it.
- **The block** `koibl_spmc_out {h, q, cap, t, lim, end}`: `end` is the reservation, `t` its first ticket (the producer owns the tail, so it knows its tickets before it emits), and `lim` how many slots from `t` are known free.
- **`koibl_spmc_emit(x, v)`** stores `v` straight into slot `t + count`. Every `KOIBL_SPMC_CHECK` items (8) it goes out of line, to check that many slots are free. At the reservation's end it commits and reserves again, which may wait.
- **The generic calls still work.** `koibl_emit` and spans write the DMEM buffer, and the commit copies it, as `mpmc` does. Mixing the two keeps the order: the first in-place emit copies what `koibl_emit` buffered, then sets `h.bound` to 0. A later `koibl_emit` then commits first. Under `KOIBL_SPMC`, `koibl_emit` tests `count >= bound`, not `==`.
- **The commit** writes the sequence words, `tail` (a plain store), and `ready`, and gives back the unused credits.
- **Not faster yet.** `tests/spmc` has one producer emitting 16,384 items in records of L, and a sink, on two workers. Cycles an item (`logs/m11-spmc-sweep.txt`):

| L | `koibl_emit` (mpmc) | `koibl_spmc_emit`, check 8 | check 64 |
|---|---|---|---|
| 1 | 68.9 | 87.8 | 76.2 |
| 16 | 67.8 | 72.0 | 70.2 |
| 64 | 70.4 | 70.3 | 71.8 |

  In a graph, the per-item cost is the consumer's pop and the queue's round trips, not the copy that emitbench isolated (13-16 cycles of 90-500). The in-place store is a remote store per item, where the copy batches them. And each typed emit loads `q`, `t`, `cap` and `lim` from `io`, where `koibl_emit` loads `buf` and `bound`.
- **Ways to make it faster:**
  - Keep `slot + 2t` and the mask in the block, so an emit is one address computation.
  - Check freeness once per reservation, with one remote load of `head` instead of per-slot sequence words.
  - Let consumers pop contiguous runs of an `spmc` queue without the per-slot sequence check (the producer is one writer, so `ready` alone orders them).
- **Tests.** `tests/spmc` passes on hb and cpu with and without the macro, with `SPMC_MIX=1` (both emits inside and across records) and at L = 1, 16 and 64. With `-DKOIBL_SPMC`, switch, yield, g1, prefix-sum, hostq, g1/kvg/kvg2 across cells, pscan L and pcat W2 all pass. spmc and spmc-on are in the x86 suite.

### 4.13 Host queues after P8

*From user* (2026-12-29): "finish up the items that are marked not done." The items were BlackParrot on the board, direct host-queue ports, and the spill (4.14).
- **BlackParrot on the board** (`scripts/hb-board.sh run PROG PROG 2 2`, the hammerblade bitstream). g1_koibl, yield, hostq, hostq_idle, hostq_bench, prefix-sum, handles, backends and switch all pass.
- **It found a regression.** hostq_bench's round trip at w=1 was 6,538 cycles, against 4,756 with M10's header and 4,537 with P3's (+44% from P4). With P3's send and recv step functions put back on P4's runtime it was 4,494, so the copy stages' paths were the cost. Two causes, both in the scan:
  - The scan tested room before work. A send's room is its `koibl_spsc` side, remote loads, so an idle send paid them on every scan. The scan now tests `has_work` first, which leaves switch, yield and g1 within noise (645 to 648).
  - An empty recv went through `has_work_k` on every scan. A recv whose ring is in DRAM (a host ring) and empty now waits on the ring's tail word, which `has_work` tests inline, as P3's recv did.
  - Together: BlackParrot 5,732; the ARM 9,119, back to M13's 9,102. On the ARM a cheaper test inside `has_room_k` alone made the round trip 14,000, which shows how much the cold code's placement costs there.
- **Direct ports** (`KOIBL_HOST_DIRECT`, default 3, as `KOIBL_BRIDGE_DIRECT`). A host queue whose only other end is one stage instance gets no send or recv: the stage gets the ring as its `spsc` port. The tiles' `koibl_spsc` sits after the ring (`KOIBL__RING_STATE`, written by `ring_new`), and `koibl_queue.spsc_eva` marks the queue for both backends' queue tables. As in P3, a consumer reads the ring directly only if the ring (1,024 words) holds the queue's capacity, and a producer writes it only if its bound fits a frame.
- **hostq_bench with BlackParrot as host, against M10:**

| Phase (cycles) | M10 w=1 / w=4 | now w=1 / w=4 |
|---|---|---|
| round trip | 4,756 / 4,080 | 2,979 / 2,932 |
| stream, an item | 228.1 / 158.8 | 150.7 / 153.4 |
| in, an item | 128.9 / 77.3 | 60.6 / 60.6 |
| out, an item | 95.2 / 67.6 | 65.7 / 65.9 |

  On the ARM the round trip stays at 9,120 (the ARM's side sets it), with 60% fewer steps.

### 4.14 The spill (4.5), as built

- **When it applies.** A direct producer (P3: the only instance in its cell, writing another cell's ring) gets an overflow ring of `KOIBL_BRIDGE_SPILL_WORDS` (1,024, at least two frames) in its own cell's DRAM, and a drain stage there (`koibl__copy`) from the overflow into the ring. This is `KOIBL_BRIDGE_SPILL`, default 1.
- **The producer's side** is a `koibl_spill`: the ring's `koibl_spsc` first, then its side of the overflow, then `count`, the items in the overflow not yet moved.
- **Who writes the ring.** The producer's port has kind `KOIBL_KIND_SPILL`. It writes the ring only while `count` is 0 and the ring has room. Otherwise it writes the overflow and adds to `count` after the frame. The drain's port has kind `KOIBL_KIND_DRAIN` and gets room only while `count` is above 0, so the two never write the ring together. It takes off what it moved after each frame lands, so frames stay in order.
- **Closing.** The producer's close closes the overflow. The drain closes the ring once the overflow is closed and empty.
- **The other half of 4.5 doesn't apply between cells.** It would put a ring in DRAM at setup when the arena has no room, but a cell's DRAM addresses reach only that cell. The ring has to be in tile memory, which both cells reach. A full arena still fails the run.
- **Results, two runs each, on manycore2c across cells** (`logs/m11-spill-ab.txt`):
  - kvg2: 21.82M against 23.42-23.65M cycles (−7.3%).
  - kvg: 41.75M against 42.07M (−0.8%).
  - g1_koibl and ordered kvg2: unchanged.
  - This answers M11-Q3. Producers did stop on full rings: P3 lost nothing against `q_p`, which had 64 items of room, but 1,024 words of overflow gains.
- **Tests.** `tests/spill` puts a slow sink in cell 1, so the ring fills (the drain's steps show the spill). It passes with bounds 1, 16 and 64, with sinks from fast to 200 iterations an item, and with a 130-word overflow. It is in the x86 suite.

### 4.15 Why `spmc` slowed the other queues (after P8)

*From user* (2026-12-29): "Look into why the SPMC queue slowed all queues down. Is it because of the additional switch case?" and "does it only slow down the generic koibl_io? Does it slow down the explicit koibl_spmc_output/input?" Short answers: it is not the layout and not the cost of the extra kind test. The test costs two instructions a commit, but it changes where the hot code lands in the I-cache, and that is the slowdown. The explicit `koibl_spmc_emit` is slower again, for its own reasons. All numbers are from manycore2c, one run each unless stated; repeated runs agree to about 0.1% (`logs/spmc-why-*.txt`).

- **The layout costs nothing.** `tests/slotbench` runs koibl_mpmc's protocol with the slot addressing chosen at run time. Every layout runs the same instructions from the same binary: interleaved `{seq, value}`, P5's split (values `cap` words on), the values one or two DRAM banks over, or 4 KB away. At L = 1, 16 and 64, copy and in place, every layout is within 0.2% of interleaved.
- **P5's numbers had two other causes.**
  - *emitbench's +8%.* In the split build gcc kept `cap` in a register for the pop, and spilled the bench's running `sum` to the stack: one load and one store an item. The stage's stack is in DRAM (its frame is too big for DMEM), so each is a remote access. The interleaved build keeps `sum` in a register. This is the bench's code, not the queue's.
  - *yield's +8%, g1's +5%.* Most likely I-cache placement, like the macro's cost below. The same build moved switch from 645 to 598 cycles, and that build didn't change the switch code at all.
- **The macro's cost on other queues.** With `-DKOIBL_SPMC`, cycles an item, against the release build:

| | release | macro, no queue `spmc` (`KOIBL_SPMC_AUTO=0`) | macro (g1's source queue is `spmc`) |
|---|---|---|---|
| yield w=1 (cycles) | 2,055,700 | 2,125,200 (+3.4%) | 2,125,500 (+3.4%) |
| g1 stream w=1 | 486.7 | 507.8 (+4.3%) | 514.8 (+5.8%) |
| g1 bulk w=1 | 600.3 | 619.0 (+3.1%) | 616.3 (+2.7%) |
| switch (per switch) | 601 | | 605 (+0.7%) |
| emitbench (all L) | | | ±0.05% |
| `tests/spmc` L=1, `koibl_emit` | 65.8 | 73.4 (+11.6%) | |

  Most of the cost is there with no `spmc` port at all, so it comes from the macro's code. emitbench's loop never enters the worker, and it doesn't move.
- **The bisect.** Each part of the macro's change, added alone to the release build (a temporary `KOIBL_EXP` mask, not kept):

| Change | yield w=1 | g1 stream w=1 | `tests/spmc` L=1 |
|---|---|---|---|
| `koibl_io`'s port blocks 32 bytes, as `koibl_spmc_out` makes them | −1.2% | +0.8% | +0.6% |
| the extra kind test in `koibl__commit` and `give_back` | **+7.0%** | **+5.2%** | −1.8% |
| `koibl_emit` tests `>=` | +0.3% | −0.4% | −1.2% |
| 1.5 KB more cold code, where spmc's is | 0.0% | +0.3% | +1.0% |
| all four | +5.0% | +5.8% | +7.7% |

  The kind test is the trigger. Its cost can't be the instructions: two more a commit, against 25 cycles an item lost in g1. And it makes `tests/spmc` faster. What it does change is gcc's function order: `koibl__commit` moves from 0x338 to 0x488, and the worker and everything after it move too. The hot code (worker, commit, emit_wait, pops, the coroutine switch and the stages) is about 5.7 KB. The vanilla core's I-cache is 4 KB and direct-mapped (`icache.sv:68`: index from the PC, one tag a block), so which pieces evict each other depends on the layout. Shifting all the code at once moves nothing (pads of 8-96 nops before it: yield and g1 within 0.6%), because that keeps the distances between functions. This is the same effect as M11's switch +9.7% ([bringup.md](../bringup.md) B38).
- **The explicit `koibl_spmc_emit` is slower again.** Cycles an item in `tests/spmc`:

| L | release (`koibl_emit`, mpmc) | macro: the `spmc` port, `koibl_emit` (`SPMC_GENERIC=1`) | macro: `koibl_spmc_emit` |
|---|---|---|---|
| 1 | 65.8 | 68.4 | 87.3 |
| 16 | 65.6 | 65.3 | 71.3 |
| 64 | 66.0 | **61.6** | 69.6 |

  On the same `spmc` port, the typed emit is 9-28% slower than `koibl_emit`. Each one goes out of line every `KOIBL_SPMC_CHECK` items to read sequence words. It also stores to DRAM once per item, where the copy batches its stores after a fence, and it loads its block's fields from DMEM. There is no `spmc` input: consumers read the queue as an `mpmc`, so their pops are unchanged.
- **The lead worth taking** (tried in 4.16: it was placement too). The `spmc` port in its generic mode beats the release `mpmc` at L = 64 by 6.6%, with the macro's placement cost included. Its producer owns the tail, so its commit stores `tail` instead of claiming it with an `amoadd`. A single-producer commit could get that for every one-producer queue, with `koibl_emit` and no typed API.
- **To make the macro free** (done in 4.16, with the hot code's order pinned; what is left is size). Test the `spmc` kind inside the `spsc` branch that is already there (`kind != 0`), so an `mpmc` commit runs exactly the release code. Then check the function order with `nm` against the release build: yield and g1 should match it.

### 4.16 The two leads of 4.15 (after P8)

*From user* (2026-12-29): "Follow your two leads." One failed and one half worked. Numbers are from manycore2c; repeated runs agree to 0.1-0.9% (`logs/lead-ab-*.txt`, `logs/pin-ab-*.txt`, `logs/pin2-ab-*.txt`).

- **Lead 1, a single-producer commit for the release build: dropped.** It made `spmc` a release kind. Every queue with one producer instance got it, with `koibl_emit` and no typed API: the reservation reads `tail` and `cap`, and the commit stores `tail` instead of claiming it with an `amoadd`. Built with its reserve and commit out of line, it is slower. In the same binary, an `spmc` queue against the same queue left `mpmc` (`-DKOIBL_SPMC_AUTO=0`), `tests/spmc` cycles an item:

| L | `mpmc` | `spmc` |
|---|---|---|
| 1 | 61.5 | 64.0 |
| 16 | 61.4 | 68.3 |
| 64 | 62.3 | 67.2 |

  The `amoadd` it saves is one round trip a commit. It costs more than that: the reservation waits on the `tail` load, the commit goes two calls deep, and a stage with a non-`mpmc` output tests its room out of line (`has_room_k`) on every scan. The code change also moved the hot code: g1 +13%, yield +2.5% against HEAD. 4.15's "generic mode is 6.6% faster" was placement too.
- **Lead 2, take the macro's kind tests off `mpmc`'s path: done, and the hot code pinned.**
  - *The tests.* `spmc`'s reserve and commit now branch from inside `spsc_reserve` and `spsc_commit`. Those already branch out of line for spill and drain. `koibl__commit`, `out_reserve` and `try_step`'s reservation are the release code with the macro on. `koibl_spmc_out` is now `{h, q, t, cap, lim, end}`: `try_step` stores an `spsc`'s pool at offset 16, which is now `t`, and the reservation sets `t` and `cap` again (both loads in one round trip).
  - *That wasn't enough.* gcc emits functions in an order that follows the call graph. Any reachable `spmc` function swapped `koibl__commit` and `has_work` (0x338 and 0x540 became 0x488 and 0x338). It did so with forward declarations moved, definitions moved, and even with indirect calls.
  - *The hot code's order is now fixed.* `KOIBL__HOT(NN)` puts each of `koibl__coro_switch`, `koibl__coro_step`, `koibl__commit`, `has_work`, `koibl_worker`, `koibl__yield`, `koibl_yield`, `koibl_stage_io`, `koibl_yield_on`, `koibl__try_pop`, `koibl__emit_wait`, `koibl_pop_n` and `koibl_pop_any` in its own `.text.koibl_hot.NN`. `koibl-tile.ld` links them in that order, after cuda-lite's `cuda_main.o`, ahead of the rest of `.text`. That is the order gcc gave HEAD. The release tile code is identical to HEAD's, instruction for instruction and at the same addresses, in yield, g1, switch, kvg2, spmc, prefix-sum, hostq, handles and order. The board agrees: yield w=1 2,056,330 against 2,056,460 cycles, g1 486.66 against 486.63.
  - *The macro's cost now.* With `-DKOIBL_SPMC` and no `spmc` queue (`KOIBL_SPMC_AUTO=0`), against the release build:

| | before (4.15) | now |
|---|---|---|
| g1 stream w=1 | +4.3% | −1.3% |
| g1 bulk w=1 | +3.1% | −2.0% |
| yield w=1 | +3.4% | +2.9% |
| switch | | −0.3% |
| prefix-sum | | +0.1% |
| kvg2 across cells | | +0.3% |
| `tests/spmc` L = 1 / 16 / 64 | +11.6% / / | +9.2% / +5.6% / +3.7% |

  - *What is left is size.* The macro build's hot runtime is 124 bytes bigger. Its port blocks are 32 bytes instead of 20, which changes the worker's addressing. It adds the `end` store, `give_back`'s test, and `emit_wait`'s choice of bound. So the stage code after it starts 124 bytes later, and each program moves by where its stages land. Making that free would mean holding the stage code at a fixed address, which moves the release layout. Not done.
- **The typed `koibl_spmc_emit`** is still slower than `koibl_emit`, against the release build: +34.7%, +10.8% and +7.9% at L = 1, 16 and 64. The ways to make it faster are in 4.12.

## 5. Measurements

P2, on manycore2c (one cell unless "across cells"), each run against the P1 header built the same day (logs `logs/m11-p2-v1-*.txt`, `logs/m11-p2-base-*.txt`):

| Program | P1 | P2 | |
|---|---|---|---|
| switch (cycles a switch) | 588 | 645 | +9.7%: `sw_coro` lands on `koibl__coro_step`'s first I-cache line |
| yield w=1 | 2,165,839 | 2,104,444 | −2.8% |
| g1_koibl w=1 / w=4 (cycles an item) | 497.84 / 124.45 | 483.76 / 122.42 | −2.8% / −1.6% |
| prefix-sum | 9,437,912 | 9,422,844 | −0.2% |
| g1_koibl across cells, w=4 | 133.61 | 125.60 | −6.0% |
| kvg across cells (D=2, F=3) | 42,197,697 | 42,007,021 | −0.5% |
| kvg2 across cells (G=2, F=3) | 23,314,090 | 23,514,787 | +0.9% |
| kvg2 across cells, ordered | 23,855,596 | 23,964,201 | +0.5% |

Switch is the one loss, and it is placement. The hot runtime (`koibl__coro_switch` to `koibl__try_pop`, about 3.5 KB) and a program's stage code don't fit the 4 KB I-cache together, so stage code always shares sets with some runtime function. In P1 switch's stage shared them with `koibl__commit`, which switch never calls; in P2 it shares them with `koibl__coro_step`, which every switch runs. Layouts that moved it back (`koibl_pop_n`, `koibl_pop_any` and `koibl__emit_wait` out of line) cost g1 10-14%.

P3, on manycore2c across cells, against the same build with `-DKOIBL_BRIDGE_DIRECT=0` (P2's bridges); logs `logs/m11-p3-*.txt`:

| Program | bridges | direct producers (1) | direct consumers (2, no capacity test) | both, capacity test (3, default) |
|---|---|---|---|---|
| g1_koibl, w=4 | 128.62 | 128.71 | 126.10 | 129.28 |
| kvg (D=2, F=3) | 42,316,940 | 42,587,855 | 45,363,810 | 42,633,540 |
| kvg2 (G=2, F=3) | 23,840,122 | 23,642,453 | 26,529,673 | 23,273,367 (steps 903 → 390) |
| kvg2, ordered | 23,834,457 | 23,945,688 | 24,173,037 | 23,781,352 |

g1 across cells varies ±3% from run to run with any setting (three runs each of 0 and 3: 125.4-131.5 and 128.3-133.4), so its column shows no difference. hostq across cells is the same in every column (its host queues aren't bridges).

P7, the milestone against M10 (5708ceb's header), both built and run on manycore2c the same day, one after the other (logs `logs/m11-p7-m10-set.txt`, `logs/m11-p7-m11-set.txt`). Every run passes.

| Program | M10 | M11 | |
|---|---|---|---|
| switch (cycles a switch) | 588 | 645 | +9.7% (placement, above) |
| yield w=1 | 2,124,314 | 2,100,161 | −1.1% |
| g1_koibl w=1 / w=4 (cycles an item) | 496.75 / 125.06 | 492.32 / 125.17 | −0.9% / +0.1% |
| prefix-sum | 9,431,527 | 9,444,055 | +0.1% |
| g1_koibl across cells, w=4 | 132.04 (2,760 steps) | 128.01 (1,713 steps) | −3.1% (noise is ±3%) |
| hostq across cells, w=1 / w=4 | 9,604,633 / 9,998,868 | 9,620,675 / 9,887,178 | +0.2% / −1.1% |
| kvg across cells | 42,492,939 (365 steps) | 42,597,219 (156 steps) | +0.2% |
| kvg2 across cells | 23,374,119 (886 steps) | 23,248,759 (386 steps) | −0.5% |
| kvg2 across cells, ordered | 23,985,046 (573 steps) | 23,846,856 (372 steps) | −0.6% |

hostq_bench's round trip at one worker is the one other loss (+5%, 4.9).

Sizes, from g1_koibl's kernel (`riscv32-unknown-elf-dramfs-nm -S`): `koibl_io` is 240 bytes against M10's 268 (M10 kept six arrays of `KOIBL_MAX_IO` per port, queue pointers, bounds, counts, buffers and both capacities; M11 has one block per port, a union of the kinds). `koibl_worker` is 1,672 bytes against 1,492 (+180, the kind tests in the scan and the step). The kernel's text is 10,960 bytes against 9,792 (+1,168: the `spsc` paths, `koibl__copy` and the spans), all of it outside the hot path except the worker's growth.

The plan's other comparisons were made in their phases: bridges as `spsc` stages against M10's in P2 (the P1 column above is M10's runtime with the blocks), and cross-cell programs without send and recv in P3. `spmc` was dropped in P5, so there is nothing to force off.

## 6. Open questions

- **M11-Q1** (P5), *answered*: Is the in-place gain worth having (R18-Q1)? A stage switch is about 423 cycles and the copy about 2 cycles a word, so it likely matters only for long records. If not, `spmc` is dropped. Answer: 13-16 cycles an item, only through a typed, strided emit; `spmc` is dropped ([4.10](#410-p5-spmc-is-dropped)).
- **M11-Q2** (P1): Does a union of blocks fit DMEM with `KOIBL_MAX_IO` outputs, or does `koibl_io` need blocks sized per stage (a table of offsets the worker uses)?
- **M11-Q3** (P3), *answered* ([4.14](#414-the-spill-45-as-built)): Does a producer that writes straight into another cell's ring stop more often than it does with send between them? With send, the producer emits into `q_p`, in its own cell's DRAM, and only send waits when the ring (`KOIBL_RING_WORDS`, 112 words) is full; `q_p` absorbs up to 64 more items meanwhile. Without send, a full ring stops the producer itself. Measure on g1_koibl and kvg2 across cells; if it does, the fix is the spill below (overflow into the producer's own DRAM, drained by a send stage), or a larger ring.
- **M11-Q4** (P2), *answered by user* (2026-12-29): "tile's memory if it fits, spill to DRAM." See [4.5](#45-where-an-spsc-ring-lives).
