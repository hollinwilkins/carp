# Milestone 11: explicit io types, typed handles over queue kinds

Status: **planned**, after M10, last of M12, M13, M10, M11 (*from user*, 2026-12-29). Runs "across cells" are on M13's two-cell bitstream, not the simulator (*from user*, 2026-12-29: "Don't bother with hardware simulation tests anymore"). Everything below is *from Claude* unless marked otherwise. *From user:* Claude makes the milestones' decisions and reports them at the end. Labels are explained in [overview.md](overview.md).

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
| P1 | `koibl_io` restructured into `out_kind[]`, `in_kind[]` and per-kind blocks, `mpmc` only, on the tiles and the hosts; no regression | |
| P2 | `spsc`: the bridge ring as a kind; send and recv as ordinary stages over it (`mpmc` in, `spsc` out; `spsc` in, `mpmc` out) | |
| P3 | The host leaves out send and recv for single-instance producers and consumers | |
| P4 | Host queues: the host rings as `spsc`, or `host_spsc` | |
| P5 | R18-Q1: a microbenchmark of in-place emits against the buffer and copy, by record length; `spmc` if it pays | |
| P6 | The debug check (a generation counter every wait bumps) | |
| P7 | Tests: x86 (jittered), the board, across cells; measurements | |
| P8 | Docs: bringup.md, R18, README's stage API, overview.md | |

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

### 4.6 The debug check (P6)

Under `KOIBL_DEBUG_HANDLES`, every block has a generation word that every wait increments, and the inline operations take the generation read when the stage copied the fields; a mismatch traps with the stage and output. The release build has neither.

## 5. Measurements

To come (P7): `koibl_io`'s size (largest block times `KOIBL_MAX_IO`, in 4 KB of DMEM) against M9's; the worker's fill cost and `koibl_worker`'s size; the programs' cycles against M9 with every queue `mpmc`; the bridges as `spsc` stages against M9's; cross-cell programs with send and recv left out; then with `spmc` chosen, against the same programs with it forced off.

## 6. Open questions

- **M11-Q1** (P5): Is the in-place gain worth having (R18-Q1)? A stage switch is about 423 cycles and the copy about 2 cycles a word, so it likely matters only for long records. If not, `spmc` is dropped.
- **M11-Q2** (P1): Does a union of blocks fit DMEM with `KOIBL_MAX_IO` outputs, or does `koibl_io` need blocks sized per stage (a table of offsets the worker uses)?
- **M11-Q3** (P3): Does a producer that writes straight into another cell's ring stop more often than it does with send between them? With send, the producer emits into `q_p`, in its own cell's DRAM, and only send waits when the ring (`KOIBL_RING_WORDS`, 112 words) is full; `q_p` absorbs up to 64 more items meanwhile. Without send, a full ring stops the producer itself. Measure on g1_koibl and kvg2 across cells; if it does, the fix is the spill below (overflow into the producer's own DRAM, drained by a send stage), or a larger ring.
- **M11-Q4** (P2), *answered by user* (2026-12-29): "tile's memory if it fits, spill to DRAM." See [4.5](#45-where-an-spsc-ring-lives).
