# Review guide: the code so far, and where to go next

(2026-12-28, at commit c734f0b. *From Claude*, for the owner's review.)

This repo holds about 9,100 lines of our own code, plus a 490-line patch set:

- `koibl/`: about 3,400 lines.
- `tests/`: about 3,200 lines, of which kvg2 alone is 1,080.
- Benches, scripts, tools and the board: about 2,500 lines.
- `patches/`: 490 lines against ZynqParrot and bsg_replicant.

Not ours, and not for line-by-line review:

- `zynq-parrot/`, a submodule, never edited.
- `dependencies/koivg/`, a verbatim copy of koivg (see `PROVENANCE.md`), except for `kvg_dev.h`.
- `kvg_dev_gen.h`, which `tools/kvg/extract.py` generates from koivg.

The guide reads in order of risk: the parts where a bug costs the most come first.

## 1. Reading order

koibl's C side is one file, `koibl/koibl.h` (bringup.md B29). The tables below name its sections, which start with `/* ==== */` banners; the line counts are the sections'.

### 1.1 The runtime core: read every line (~1,150 lines)

| koibl.h section | Lines | What it is | What to check |
|---|---|---|---|
| Queues | 240 | Q1 ring, Q3 MPMC (credits, tickets, per-slot sequence words), Q4 counter | The Q3 protocol: the free mark and the producer wait added in cb764d5 (bringup.md B27). Every `fence`. That `ready` stays a correct count while consumers overshoot and refund. |
| Tiles: the worker loop | 378 | The scan, claim, step and commit loop; the coroutines (`koibl__coro_switch` in RV32 assembly, `koibl__coro_step`) | Claim and release (`amoswap`, fence, store 0). `has_work`'s "open before ready" ordering. The `pending` and `final` rules. Undoing reservations on `KOIBL_BLOCKED`. The 112-byte switch frame and its callee-saved set, fs0–fs11 included; DMEM mode's stack copy (`KOIBL_CORO_DMEM`); the cold-section placement (B30). |
| The stage API on the tiles | 160 | `koibl_io`, the stage descriptor, pop/emit/yield | Field layout against the descriptor's `_Static_assert`s (in the tiles' main). |
| Tiles: main and setup | 135 | Tile setup | Field layout of the descriptor against its `_Static_assert`s. |
| Ordered queues | 236 | Tickets, the chunk pool, the concatenation join, `KOIBL_MJOIN_DEFINE` | The pool's single-freer ring. The reserve (`keep`) and why the head ticket can always take a chunk. The monoid join's two combines per insert, with no inverse. |

These are the pieces whose bugs don't show on four tiles. B27's Q3 bug was in this layer and survived M1 to M5.

### 1.2 The compile path: read the shape, skim the details (~850 lines)

| File | Lines | What it is |
|---|---|---|
| `koibl/plugin/koibl_plugin.cpp` | 384 | The Clang plugin. It checks the device rules (no recursion, no function pointers, no unmarked mutable globals, no host calls), blanks host code for the tile file, and writes the stage tables and the call graph. |
| `koibl/driver/koiblcc` | 183 | The build. It runs the plugin, the tile build (bench.mk), the BlackParrot build and the optional x86 and `--hb` builds. |
| `koibl/koibl.h`: the top comment, Platform, Keywords, the descriptor, the host API | 222 | One header for every side: `__riscv_xlen == 32` picks the tiles, and the target or `KOIBL_PLATFORM_*` picks a host. |
| `koibl/driver/koibl-stack.py` | 66 | Stack depth per stage and the tile's free DMEM, from GCC's `-fstack-usage` and the plugin's call graph. |

What to judge here: whether the single-source model holds up. Each stage body is compiled twice, once for the tiles and once for the host, against two different `koibl_io` implementations. Keeping those two in step relies on the FP flags and on care.

### 1.3 Host runtimes: three of them (~1,400 lines)

| koibl.h section | Lines | Runs a graph on |
|---|---|---|
| BlackParrot: koibl_run on the board's tiles | 196 | The board. BlackParrot writes the descriptor, and the tiles run it through their mailboxes. |
| cuda-lite: several cells in simulation | 422 | Several cells in simulation. An x86 host over cuda-lite splits cross-cell queues into send, ring and recv (M4). |
| x86: the CPU runtime | 313 | The workstation, on threads: the tiles' worker loop over the real Q3 code, with a watchdog and jitter (B27). |
| Host: the host stage (M7) | ~680 | Every platform, with the graph running: the host's `koibl_io` (frames, buffers, `koibl_poll`/`koibl_wait`), rings in host memory (x86) or in device DRAM with the tiles' send and recv steps (board, cuda-lite). Check the buffer policy in `sess_service`, the fence before every tail, and `koibl__recv_bound`. |
| Host: koibl_run_host, one thread | 113 | The workstation or BlackParrot, on one thread (`koibl_run_host`). |
| Host: graph objects, building a graph, coroutines; x86: buffers | 492 | Building and checking a graph; host coroutines for blocking stages (ucontext on x86, `koibl__swap` on BlackParrot); x86 buffers. |

Most likely to hold a latent bug: the cuda-lite host's bridge layout, together with the tiles' bridges (78 lines). Multi-cell has only run in hours-long simulations, at two configurations.

### 1.4 The renderer on koibl (~1,600 lines)

| File | Lines | What it is |
|---|---|---|
| `tests/kvg2/kvg2.c` | 1,080 | M5 plus R15: geom, order and band stages; the host graph; checks against koivg's row CRCs; `KVG2_ORDER`, `KVG2_CURVES` and `KVG_SPREAD` switches |
| `tests/kvg/kvg.c` | 503 | M3: koivg's CPU-backend stages as koibl stages (the baseline kvg2 replaced) |

Read `kvg2.c` for its design, not its style. It is research code, with a driver and benchmark matrix in the same file. Its claim to check: every pixel is byte-identical to koivg's CPU backend because the band rebuilds koivg's exact inputs (line renumbering, sort order) from records, and `flatten_range` replays koivg's arithmetic.

### 1.5 Tests, benches, tools: spot-check

- **`tests/`:**
  - g1, g1_koibl, yield and order check one runtime feature each.
  - `tests/plugin` checks the plugin's diagnostics.
  - `tests/multicell` is the M4 launch test.
- **`bench/manycore/`:** the M1 microbenchmarks behind R3–R5 (primitive latency, queue costs, deadlock).
- **`tools/kvg/`:** `kvg_tool.c` makes the scenes and reference CRCs; `extract.py` makes `kvg_dev_gen.h`; `mkmath.py` makes the tiles' math functions.
- **`scripts/`:** `hb-board.sh`, `hb-sim.sh`, `hb-multicell.sh` and `koibl-cpu-test.sh` are the entry points.
- **`patches/`:** five against ZynqParrot (among them the KV260 board port) and three against replicant (simulator speed).

## 2. How to check it yourself

- **Workstation, minutes:** `scripts/koibl-cpu-test.sh`. It builds six programs and runs each at 1–8 threads under random interleavings. `KOIBL_CPU_WORKERS`, `KOIBL_CPU_JITTER` and `KOIBL_CPU_SEED` reproduce a failure.
- **Board, minutes per program:**
  ```
  HB_BENCH_ARGS="..." scripts/hb-board.sh run PROG PROG 2 2
  ```
  It reloads hammerblade if another project's app is loaded.
- **Multi-cell simulation, about an hour per run:** `scripts/hb-multicell.sh`.
- **Results:** in `docs/bringup.md` (B1–B28), with each run's command and log path.

## 3. What I think is weak

Ordered by how much each one should worry you:

1. **The concurrency protocols are tested, not proven.**
   - Q3, the bridges, the claim protocol and the R15 pool and join all argue their correctness in prose (R4, R5, R13, R15).
   - B27's bug lived in exactly such an argument: R5 said "space was guaranteed by credits".
   - The CPU runtime now shakes out interleavings, but random testing misses rare ones.
   - These protocols are small enough to model-check exhaustively: a few hundred lines of TLA+ or a CBMC/GenMC harness over koibl.h's queues themselves.
2. **Every performance number comes from 4 tiles at 20 MHz, or from 4 cells in simulation.**
   - The R15 wins (up to 25%, then another 10%) are about balance among 2–4 geoms.
   - The designs that will decide scaling are untested at size:
     - one ticket counter and one join owner per band;
     - the worker's linear scan over all stages;
     - every queue in DRAM through the vcaches;
     - all-to-all bridges between cells.
   - Expect the join owner and the counter to become hot spots at 128 tiles.
3. **The fixed limits shape every design.**
   - The limits: 12 stages, 32 queues and 4 inputs/outputs per stage in a cell; 128 words of output per step; 64-item bridge frames.
   - kvg2 already works around them: the 9-record step limit across cells (B26), and G×F graphs capped near G = F = 4.
   - They come from tile DMEM (4 KB, shared with the stack). They are not arbitrary, but they decide what graphs are possible.
4. **The Q3 fix costs 18% on queue-only traffic** (g1_koibl). kvg2 doesn't notice. A cheaper sound design may exist:
   - batch the producer's free-mark check;
   - or run queues with one producer per lane, as Q2 does, where the free mark is implicit.
5. **Busy-waiting everywhere.**
   - Workers spin through scans. Geoms waiting for chunks count "starved" in the millions (B25). Consumers spin on sequence words.
   - On tiles that costs vcache bandwidth, not power. At scale it is contention.
   - `koibl_wait_change` (sleep on a tile word) exists, but the scheduler doesn't use it.
6. **Two copies of every stage body, three host runtimes.** It's flexible, but there are more places for behaviour to drift. The CPU runtime tests the host-compiled stage code, not the tile build.
7. **The renderer lives in `tests/`.**
   - kvg2.c mixes the pipeline, the host setup and a benchmark matrix.
   - kvg (M3) and kvg2 duplicate scene handling.
   - That's fine for research. It's a problem if kvg2 is the product.

What I'd keep without hesitation:

- the step model: no step waits on another stage (R4), every step reserves its output room, and `pending` and `final` are explicit;
- byte-identical checks against koivg everywhere;
- the CPU runtime as the gate before the board;
- the lab notebook's habit of a command and a log path for every number.

## 4. Where to go next: options and my opinion

| Option | What | Answers | Cost |
|---|---|---|---|
| A. Scale-out | Synthesize a 16×8 pod for an AWS F2 VU47P (R12-Q1), then run kvg2 on 128 tiles; Verilator for several pods | Whether koibl's design (DRAM queues, claims, one join owner) scales: the project's central question | Cloud time; F2 shell porting (R12-Q2); weeks |
| B. Harden | Model-check Q3, the bridges, the claim protocol and the pool/join; CI running `koibl-cpu-test.sh` and the plugin tests on every commit | Confidence that the runtime is correct, before numbers at scale | Days; no hardware |
| C. Cheaper Q3 | A sound queue without the 18% (lanes, or a batched free check), measured on the board | Queue cost, which grows with tile count | Days; the board |
| D. Renderer as a library | Move kvg2's pipeline out of `tests/`, one scene path, and koivg's GPU-style stages (tiles, coarse, fine) beyond the CPU backend's per-draw loop | Whether koibl runs koivg's real pipeline, not only its CPU backend | Weeks |
| E. Compiler | koicc-style lowering of `koibl_yield` and of stage cursors (R2, R12) | Less hand-written state machine in each stage | Weeks; research-heavy |

**My recommendation:**

1. **B first, briefly.** About a week: model-check the four protocols and set up CI. Scale-out multiplies whatever race is left, and a race on a 128-tile FPGA or an hours-long simulation is far more expensive to find than one in a model checker. B27 showed there is at least one class we weren't looking for.
2. **Then A, starting with R12-Q1 (synthesis only).** It's cheap and decides whether F2 is viable before any FPGA time is bought. Everything koibl claims about performance is still at 4 tiles. Instrument kvg2 for the likely hot spots (counter, join owner, scan length) so the first 128-tile run says *why*, not only how fast.
3. **Fold C into A.** Queue cost should be measured at the scale where it matters, not tuned on 4 tiles.
4. **Hold D and E until A has numbers.** If the join owner or the DRAM queues don't scale, the renderer's shape on koibl changes, and a library built now would be rebuilt.

The decision only the owner can make: whether the project's goal is **koibl as a runtime** (then B → A, and kvg2 stays a benchmark) or **koivg on HammerBlade as a renderer** (then D rises, and A becomes a question of which renderer design to scale).
