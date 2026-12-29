# Milestone 11: explicit io types, typed handles over queue kinds

Status: **planned**, after M10 (2026-12-29). Everything below is *from Claude* unless marked otherwise. *From user:* Claude makes the milestones' decisions and reports them at the end. Labels are explained in [overview.md](overview.md).

## Contents

- [1. Goal](#1-goal)
- [2. Decisions this milestone starts from](#2-decisions-this-milestone-starts-from)
- [3. Phases and results](#3-phases-and-results)
- [4. Design](#4-design)
- [5. Measurements](#5-measurements)
- [6. Open questions](#6-open-questions)

## 1. Goal

*From user* (2026-12-28): "I think we will want to build a library of specialized queues like this eventually. And if we can abstract over their API eventually too, that would be good so that the host can decide which is most efficient." (2026-12-29): "I wonder if the cost could be mitigated by some functions like `koibl_c2c_io *koibl_io_get_c2c(koibl_io *io, int port)` ... Then inner loops would execute quickly over the actual type," and of the handles: "It would be just like koibl_io, but with a specific input or output port number, and you wouldn't need to switch on type." Then: "the queues + benchmarks first, then the explicit io types" ([milestone10.md](milestone10.md) is the first).

*From user* (2026-12-29), on the cell-to-cell kind: "Let's call it c2cdirect instead of just c2c."

The design is [R18](../research/r18-queue-library.md#typed-handles): `koibl_io` holds one typed state block per input and output, laid out by its queue's kind; a stage may ask once for a typed handle, a pointer to one block, and run its loop on that kind's inline code. The host still picks each queue's kind; a getter returns NULL when the kind isn't the one asked for, and the stage uses the generic `koibl_pop`/`koibl_emit`.

Kinds in M11:

| Kind | What | Replaces |
|---|---|---|
| `t2t` | today's many-to-many queue in DRAM (`koibl_mpmc`), with the output buffer in DMEM | nothing: the default |
| `t2tdirect` | one producer instance, in DRAM, emits written straight into the slots (no buffer, no copy at commit) | `t2t` for single-producer queues, if R18-Q1 says it pays |
| `c2cdirect` | one producer instance, writing straight into the bridge ring of the consumer's cell | the producer's queue and the send stage on a cross-cell queue |

Done when:
1. `koibl_io` has the per-output and per-input blocks, and with every queue `t2t` the programs M8 and M9 run pass on x86, the board and across cells, within 3% of M9's cycles (the I-cache).
2. R18-Q1 is answered by a microbenchmark; `t2tdirect` is built if it pays, chosen by the host for single-producer queues, and forced each way in the tests.
3. `c2cdirect` passes g1_koibl and kvg2 across cells in the simulator with the send stage gone for its queues, and its cycles are reported against the bridges.
4. A debug build catches a handle field copy kept across a wait.

## 2. Decisions this milestone starts from

- **Handles are `koibl_io`'s blocks** (*from user*, R18-Q5's proposed answer). `io` is at the same DMEM address on every tile, so a handle follows a blocking stage between tiles; the resuming tile's worker refills the block. On the CPU runtime and `koibl_run_host`, `io` doesn't move.
- **The address rule and the field rule** ([R18, "The rules for a handle"](../research/r18-queue-library.md#the-rules-for-a-handle)): a block holds only local DMEM addresses of per-step state, global addresses of one tile's memory, and DRAM addresses; a stage copies a handle's fields into locals only in a loop that can't wait.
- **The host chooses; stages may look.** No stage declares a required kind. The automatic choice is a table from the graph's facts (producer and consumer instances, cells) to kinds, with `koibl_queue_new_kind` as an override for tests.
- **The generic path stays and stays small:** `koibl_emit(io, o, v)` keeps `t2t` inline and calls out of line for other kinds, so a stage that never takes a handle pays one compare.
- **Getters take a direction:** `koibl_io_get_out_<kind>(io, o)`, `koibl_io_get_in_<kind>(io, i)`, since inputs and outputs are numbered apart.
- **Not in M11:** tile-memory rings (they need pinning, R18-Q2), broadcast (R18-Q3), and an ordered kind (after M10-Q3).

## 3. Phases and results

| Phase | What | Status |
|---|---|---|
| P1 | `koibl_io` restructured into `out_kind[]` and per-kind blocks, `t2t` only, on the tiles and the hosts; no regression | |
| P2 | R18-Q1: a microbenchmark of in-place emits against the buffer and copy, by record length | |
| P3 | `t2tdirect`: the kind, its handle, the host's choice; tests forced each way | |
| P4 | `c2cdirect`: the producer writes the bridge ring; the host drops the send stage for those queues | |
| P5 | The debug check (a generation counter every wait bumps) | |
| P6 | Tests: x86 (jittered), the board, across cells; measurements | |
| P7 | Docs: bringup.md, R18, README's stage API, overview.md | |

## 4. Design

### 4.1 The blocks (P1)

```c
typedef struct { int *buf; int count, bound; koibl_mpmc *q; } koibl_t2t_out;
typedef struct { int *slot; int pos, end; koibl_mpmc *q; } koibl_t2tdirect_out;
typedef struct { /* ring by global address, credits, frame state */ } koibl_c2cdirect_out;

typedef struct koibl_io {
    ...                                 // final, pending, coro, wait, watch, seen, held, ...
    uint8_t out_kind[KOIBL_MAX_IO], in_kind[KOIBL_MAX_IO];
    union { koibl_t2t_out t2t; koibl_t2tdirect_out direct; koibl_c2cdirect_out c2cdirect; } out[KOIBL_MAX_IO];
    union { koibl_t2t_in t2t; /* ... */ } in[KOIBL_MAX_IO];
} koibl_io;
```

The worker fills a stage's blocks from the queue table before a step (as it fills `in[]`, `out[]`, `buf[]`, `bound[]` now), by kind. The kind comes from the queue's descriptor, which the host writes. The host-side `koibl_io` (behind `koibl_hio`) gets the same getters, with blocks over its rings.

### 4.2 `t2tdirect` (P3)

With one producer instance nobody else claims slots, so the producer owns `tail`. Before a step the worker reserves the output's bound as now; the block's `slot`, `pos` and `end` point at the reserved slots. `koibl_t2tdirect_emit(h, v)` stores to `slot[pos++]`; when `pos == end`, an out-of-line call commits what was written (the slots' sequence words, then `tail`), reserves more, and may wait. Records stay contiguous because only this producer writes. The generic `koibl_emit` on such an output takes the same path, out of line.

### 4.3 `c2cdirect` (P4)

The host chooses `c2cdirect` for a cross-cell queue whose producer has one instance. The producer's block holds the ring's global address and its credits; emits write frames into the ring (in the consumer's cell, by remote stores) and commit by moving `tail`, as send does today. The host leaves out the producer-side queue and the send stage; the recv stage and the consumer's queue are unchanged.

### 4.4 The debug check (P5)

Under `KOIBL_DEBUG_HANDLES`, every block has a generation word that every wait increments, and the inline operations take the generation read when the stage copied the fields; a mismatch traps with the stage and output. The release build has neither.

## 5. Measurements

To come (P6): `koibl_io`'s size (largest block times `KOIBL_MAX_IO`, in 4 KB of DMEM) against M9's; the worker's fill cost and `koibl_worker`'s size; the programs' cycles against M9 with every queue `t2t`; then with `t2tdirect` and `c2cdirect` chosen, against the same programs with them forced off.

## 6. Open questions

- **M11-Q1** (P2): Is the in-place gain worth having (R18-Q1)? A stage switch is about 423 cycles and the copy about 2 cycles a word, so it likely matters only for long records. If not, P3 is dropped and M11 keeps the blocks for `c2cdirect`.
- **M11-Q2** (P1): Does a union of blocks fit DMEM with `KOIBL_MAX_IO` outputs, or does `koibl_io` need blocks sized per stage (a table of offsets the worker uses)?
- **M11-Q3** (P4): `c2cdirect`'s remote stores into another cell: the bridges' send does this now, but from a stage that only sends. Does a busy producer's emit rate stall on credits more than send did?
- **M11-Q4**: Final names for the kinds and getters.
