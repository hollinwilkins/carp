# Milestone 10: parallel scans and joins, benchmarked against the join

Status: **planned**, after M13: the order is M12, M13, M10, M11 (*from user*, 2026-12-29: "m12,m10,m11", then "just get m13 done after the current milestone"; planned after M9). *From user* (2026-12-29): "Don't bother with hardware simulation tests anymore, we will use the 2x2x2 FPGA when it is ready": cycle runs are on the board. Everything below is *from Claude* unless marked otherwise. *From user:* Claude makes the milestones' decisions and reports them at the end. Labels are explained in [overview.md](overview.md).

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
| P1 | `tests/pscan`: an exclusive scan, J as the prefix-sum example does it, with the sweep's knobs; passes on the CPU runtime | |
| P2 | R: block reduce in the producers, the join on block totals, a propagate stage | |
| P3 | L: `koibl_lookback` in koibl.h (descriptor ring, publish, walk with parking); jittered CPU runs with the watchdog | |
| P4 | `tests/pcat`: an ordered concatenation, the join against W1 and W2 (length scan by the best of J, R, L) | |
| P5 | The sweeps on the board (2×2 and M9's machine), one run at a time; R15-Q3 and R15-Q6 answered | |
| P6 | kvg2 on the winner, if it wins (done-when 3); byte-identical on x86 and the board | |
| P7 | Docs: bringup.md, R15, overview.md | |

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

## 5. Measurements

To come (P5). The sweep, for each variant:
- *K*: 1, 16, 256;
- producers: 1 up to the cell's workers, on the 2×2 and on M9's machine;
- even and uneven work;
- the two monoids; for `tests/pcat`, the spread of lengths and the fraction empty.

Reported: cycles per element (per record for `pcat`), the owner's share of busy cycles (J, R, the join), the walk's length and its loads (L), memory (W's buffer and scratch against the join's pool) and code size.

## 6. Open questions

- **M10-Q1** (P3): Does parking on a predecessor's word cost more than spinning, when tickets finish nearly in order? `koibl_yield_on` gives the worker away; a short spin first might pay off.
- **M10-Q2** (P4): W1's scratch is per producer instance. How large, and what does a segment longer than it do: spill to a second scratch, or fall back to the join?
- **M10-Q3** (P5): Is there one winner, or does the host pick by block size and producers (an "ordered" queue kind, [R18](../research/r18-queue-library.md#candidate-kinds), for M11 or later)?
