# Milestone 10: parallel scans and joins, benchmarked against the join

Status: **done** (2026-12-29), third of M12, M13, M10, M11 (*from user*). The board runs are on manycore2c, one cell of 2×2 (*from user*, 2026-12-29: "Once manycore2c is working, we should use it for all of our testing"), not M9's 4×2, so up to 4 producers in a cell. Everything below is *from Claude* unless marked otherwise. *From user:* Claude makes the milestones' decisions and reports them at the end. Labels are explained in [overview.md](overview.md).

## Contents

- [1. Goal](#1-goal)
- [2. Decisions this milestone starts from](#2-decisions-this-milestone-starts-from)
- [3. Phases and results](#3-phases-and-results)
- [4. Design](#4-design)
- [5. Measurements](#5-measurements)
- [6. Open questions](#6-open-questions)

## 1. Goal

*From user* (2026-12-29): "There is only a single tile that performs the scans, right? Is there any way we could parallelize this across tiles?" Of the four ways proposed: "I think 1 and 2 would be good implementations to benchmark against each other, in addition to the existing implementation," and "option 4 would be good to add to the benchmark." Then: "Make milestone document for each of these. I think the queues + benchmarks first, then the explicit io types" (this is the first; [milestone11.md](milestone11.md) is the second).

A monoid join (`KOIBL_MJOIN`) or concatenation join (`koibl_cjoin`) has one owner, a stage instance that runs on one tile at a time and does every insert and release ([R15](../research/r15-ordered-queues.md#where-the-join-runs-without-compare-and-swap)). The producers compute in parallel; the owner's work per ticket is serial. M10 builds the alternatives from [R15's "Parallel scans: four to benchmark"](../research/r15-ordered-queues.md#parallel-scans-four-to-benchmark) and measures them against the join:

| | Variant | Serial part |
|---|---|---|
| **J** | The join, as it is | every insert and release |
| **R** | Reduce, scan, propagate: blocks of *K* items, the join scans block totals, a propagate stage adds the prefixes | one ticket per *K* items |
| **L** | Decoupled look-back: no owner; each block walks back to an inclusive prefix | none |
| **W1, W2** | Concatenation by a length scan, then each producer writes its records at its offset (W1: one pass and a copy from scratch; W2: count, then write) | the length scan |

Done when:
1. Two benchmark programs, an exclusive scan (J, R, L) and an ordered concatenation (the join, W1, W2), pass against a sequential reference on the CPU runtime (jittered, with the watchdog) and on the board.
2. Their sweeps (section 5) have numbers on the board, on M9's largest machine, and R15-Q3 and R15-Q6 are answered.
3. If R, L or W beats the join by 10% or more where kvg2 runs (its block sizes, its producers), kvg2 uses it and stays byte-identical; otherwise the reason is written down.

## 2. Decisions this milestone starts from

- **After M9.** The cycle runs wait for M9 (*from user*: "Do M9 before you run any long-running tests"), and M9's bigger array gives more producers than the 2×2's three workers, which is where a single owner would show. Code and CPU-runtime checks can start earlier; one simulation or board run at a time.
- **No new queue kinds.** Every variant runs on today's `koibl_io` and queues. J and R send descriptors and prefixes through ordinary queues; L's descriptors and W's output are structures in DRAM that the stages own, as the joins are ([R18](../research/r18-queue-library.md#what-koibl-has-today): a join "is a structure a stage owns, not a queue"). So M10 doesn't wait for M11. Wrapping a winner as an "ordered" queue kind is M10-Q3.
- **The look-back and length-scan helpers go in koibl.h**, next to the joins, in the same 32-bit-word layouts so BlackParrot, the ARM, the tiles and x86 agree on them. R needs no new library code beyond a propagate example; J is unchanged.
- **L parks instead of spinning.** A walk that finds a predecessor not yet published calls `koibl_yield_on` on that word. R15 argues this can't deadlock: the oldest ticket without a total never waits.
- **L and W work within a cell.** A walk reads its predecessors' words and W's producers write the output, which DRAM addresses allow only inside a cell. Across cells they use R15's per-cell split, as the joins do.
- **The benchmarks are koibl programs, not bare tile code**, so they measure what a stage pays (scheduling, queues, parking). `bench/manycore/scan_lookback` (B9) stays as the floor for L.

## 3. Phases and results

| Phase | What | Status |
|---|---|---|
| P1 | `tests/pscan`: an exclusive scan, J as the prefix-sum example does it, with the sweep's knobs; passes on the CPU runtime | Done (tests/pscan, J) |
| P2 | R: block reduce in the producers, the join on block totals, a propagate stage | Done (R) |
| P3 | L: `koibl_lookback` in koibl.h (descriptor ring, publish, walk with parking); jittered CPU runs with the watchdog | Done: one descriptor per ticket, not a ring (§4.3, M10-Q4) |
| P4 | `tests/pcat`: an ordered concatenation, the join against W1 and W2 (length scan by the best of J, R, L) | Done (tests/pcat; the length scan is L) |
| P5 | The sweeps on the board (2×2 and M9's machine), one run at a time; R15-Q3 and R15-Q6 answered | Done on manycore2c (§5): 84 pscan and 48 pcat runs, no errors; R15-Q3 and R15-Q6 answered |
| P6 | kvg2 on the winner, if it wins (done-when 3); byte-identical on x86 and the board | Not done, by done-when 3: W1 doesn't win where kvg2 runs (§5.3) |
| P7 | Docs: bringup.md, R15, overview.md | Done (bringup B37, R15, overview) |

## 4. Design

### 4.1 The scan benchmark (P1-P3)

`tests/pscan`: the host writes *N* values to DRAM and checks the output array against a sequential exclusive scan. Built with `-DVARIANT=J|R|L`, and the knobs `-DK` (items per ticket), `-DPROD` (producer instances), `-DSLOW` (one item in *SLOW* takes 100 times the work; 0 is even work) and `-DMONOID=add|affine` (a 32-bit add, or a map *x* ↦ *ax* + *b* mod 2^32, two words, with a costlier combine).

- **J:** producers take tickets of *K* items (`koibl_ticket_take`), combine them, and send (ticket, value) to the owner, which inserts (`KOIBL_MJOIN`) and, as the head run grows, writes each released ticket's prefix. With *K* = 1 this is examples/prefix-sum's graph.
- **R:** as J, but a producer also writes its block's local prefixes in place; the owner sends (ticket, prefix) to a propagate stage with *PROD* instances, which adds the prefix to the block's items.
- **L:** producers only. Each publishes its block's total with flag A in slot *s* mod *W* of a DRAM descriptor ring, then walks back: P ends the walk, A combines and goes on, empty parks on the word. It publishes its inclusive prefix with P and writes its items. A value of 30 bits or less shares the word with the flag; a wider one is written, then `koibl_fence`, then the flag. A ticket is taken only once its slot's previous ticket has P (the window).

### 4.2 The concatenation benchmark (P4)

`tests/pcat`: ticket *s* makes a segment of a length drawn from a seeded distribution (`-DEMPTY` percent empty, `-DSPREAD` the longest over the mean), each record a function of (*s*, index) so the host can check the output against a sequential concatenation.

- **The join:** `koibl_cjoin` and a pool, as kvg2 uses them; the owner copies the head's chunks to the output.
- **W2:** a producer counts its segment, publishes the length to the length scan, waits for its offset, then generates and writes the records there.
- **W1:** a producer generates into its own scratch in DRAM, publishes the length, waits for its offset, and copies.
- **Streaming:** each ticket publishes a done word after its last write; a consumer reads up to the oldest ticket not done. The benchmark measures the time to the last record and, for the streaming case, to the first.

### 4.3 What changed from the plan

- **The look-back has one descriptor per ticket**, not a ring of W reused slots. In a ring, a walker can still be reading slot s when ticket s + W rewrites it, and the tiles' remote loads may complete in any order, so a check-after-read doesn't settle it. With one descriptor per ticket every field is written once, before the state word that announces it. The benchmarks know their ticket count; a stream of unknown length needs the ring (M10-Q4).
- **A value always has its own words**, apart from the state word (no 30-bit packing): one more load per step of a walk.
- **The sweep runs on one cell of manycore2c** (4 workers, 1–4 producers), not M9's 4×2, *from user*. Scans and length scans stay within a cell (§2).
- **pcat measures the time to the last record only**; the streaming "done word" and time to the first record are not built.

## 5. Measurements

Board, ARM host, manycore2c (one cell of 2×2 tiles, 4 workers), 40 MHz, 2026-12-29. Raw rows: `logs/m10-pscan-manycore2c-20261229-125320.tsv` and `logs/m10-pcat-manycore2c-20261229-130523.tsv` (`scripts/m10-sweep.sh`). Every run's output matches the host's sequential reference.

### 5.1 The exclusive scan (tests/pscan, N = 16384, WORK = 8)

Cycles per item; *P* producers.

| K | Work | Monoid | J, P=1 | J, P=4 | R, P=4 | L, P=1 | L, P=4 |
|---|---|---|---|---|---|---|---|
| 1 | even | add | 694 | 756 | 834 | 582 | **174** |
| 16 | even | add | 239 | 98 | 105 | 279 | **81** |
| 256 | even | add | 231 | 84 | 75 | 255 | **74** |
| 16 | even | affine | 255 | 117 | 124 | 313 | **94** |
| 1 | slow 1 in 7 | add | 3,092 | **1,095** | 1,265 | 3,279 | 2,846 |
| 16 | slow 1 in 7 | add | 2,948 | **770** | 782 | 3,325 | 850 |
| 256 | slow 1 in 7 | add | 2,940 | 765 | **758** | 3,301 | 841 |

- **J is the owner's at K = 1:** 694–756 cycles per item from 1 to 4 producers. One ticket's pop, insert, release and write cost the owner about 700 cycles, more than a producer's work, so more producers don't help (R15-Q3).
- **From K = 16 the owner is out of the way:** J, R and L scale about the same, and L is 12–20% faster at P = 4 (it has no owner stage, queue or descriptor hop).
- **L is worst with uneven work** (2.6× J at K = 1): an L producer waits for its prefix before it takes its next ticket, so one slow item holds every producer behind it. J's producers send their totals and go on.
- **R never pays at these sizes:** its propagate pass reads and writes every item again. It ties L only at K = 256.

### 5.2 The ordered concatenation (tests/pcat, 1024 segments, mean 16 records, WORK = 8)

Cycles per record at P = 4 (P = 1 in brackets).

| Spread | Empty | Join (C) | W1 | W2 |
|---|---|---|---|---|
| 1 | 0% | 156 (351) | **89** (259) | 133 (500) |
| 1 | 30% | 169 (331) | **111** (271) | 153 (467) |
| 16 | 0% | 132 (333) | **130** (242) | 174 (483) |
| 16 | 30% | 144 (309) | **144** (247) | 185 (444) |

Spread *S*: one segment in 16 has *S* × 16 records; the others 1–31. With *S* = 1 lengths are near-even.

- **W1 is the fastest everywhere, by 43% on near-even lengths**, but only 1–2% when one segment in 16 is 16 times the mean: its look-back, like pscan's, holds the producers behind a long segment.
- **W2's counting pass costs a second generation**, more than the join's copy, at WORK = 8.
- At P = 1 every variant is serial; W1 is still cheapest (no owner, one copy).

### 5.3 kvg2 (done-when 3)

kvg2's ordered joins are concatenations (R15 step 3): geom tickets write tile records into chunks, and each band's order stage streams them to its band. kvg2 stays on the join:
- its segments are paths, very uneven (spread 16 and more), where W1 is within 2% of the join, not 10%;
- its producers per cell are 1–3, where W1's gain is smaller still;
- its bands consume the join's head as it streams; W would need the streaming done word (§4.3), and a W1 scratch the size of the longest path's tiles (M10-Q2).

## 6. Open questions

- **M10-Q1** (P3): Does parking on a predecessor's word cost more than spinning, when tickets finish nearly in order? `koibl_yield_on` gives the worker away; a short spin first might pay off. Not measured: L parks only.
- **M10-Q2** (P4): W1's scratch is per producer instance. How large, and what does a segment longer than it do: spill to a second scratch, or fall back to the join? The benchmark sizes it for the longest segment; open.
- **M10-Q3** (P5): Is there one winner, or does the host pick by block size and producers (an "ordered" queue kind, [R18](../research/r18-queue-library.md#candidate-kinds), for M11 or later)? **No single winner**: L for even work, J for uneven work and for tickets that make streams; W1 for concatenation with even lengths. A host choice by measured unevenness is possible but not built.
- **M10-Q4** (P3): A look-back over a ring of reused descriptors, for streams of unknown length: reuse needs every walker past a slot before it is rewritten (an epoch per slot, or a window on the slowest walker).
