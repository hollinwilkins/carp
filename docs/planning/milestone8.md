# Milestone 8: koiblcc builds the tile program on its own

Status: **in progress** (started 2026-12-29). Everything below is *from Claude* unless marked otherwise. *From user:* Claude makes the milestones' decisions and reports them at the end. Labels are explained in [overview.md](overview.md).

## Contents

- [1. Goal](#1-goal)
- [2. Decisions this milestone starts from](#2-decisions-this-milestone-starts-from)
- [3. Phases and results](#3-phases-and-results)
- [4. Design](#4-design)
- [5. Measurements](#5-measurements)
- [6. Open questions](#6-open-questions)

## 1. Goal

*From user* (2026-12-29):
- "Not drive the HammerBlade manycore from BlackParrot by default. `koiblcc` should not be specialized for BlackParrot. If we want to run code on BlackParrot, we should use `koiblcc --emit` and the specialized BlackParrot toolchain to finish compilation."
- "If the library for HammerBlade is small, we should include it in `koiblcc` so it has no external dependencies."
- "Let's use the HammerBlade toolchain for compiling HammerBlade stages" (after an experiment with LLVM's RISC-V backend, below).
- On the host/tile interface: "Definitely give mailboxes a fixed address. Give the host the ability to size the stack heap for stages, with a sensible default. Allow stages to allocate their own space in the stack heap based on their known fixed-size requirements." Then: "At setup."
- On defaults: a plain `koiblcc foo.c` builds the tile program only; `--cpu` stays the opt-in for the CPU runtime's program.

Until M7, `koiblcc foo.c` built two programs, the tiles' and BlackParrot's, and the BlackParrot build depended on the tile build twice: `mbox.h` (the tiles' mailbox address, read from the tile ELF) and `stacks.c` (each blocking stage's stack size, from the tile compile). The tile program came from bsg_manycore's spmd makefiles through `bench/manycore/common/bench.mk`, so koiblcc needed the zynq-parrot checkout as well as its toolchain.

After M8:
- `koiblcc foo.c` builds the tile program with the HammerBlade toolchain (`riscv32-unknown-elf-dramfs-gcc`) and the bsg_manycore pieces vendored in `dependencies/bsg_manycore`, and writes the plugin's sources. No zynq-parrot checkout is read, only its installed toolchain.
- No host build depends on a tile build. The mailbox is at a fixed address; the tiles size their coroutine stacks themselves at setup, from a table linked into the tile program, in a region the host sizes.
- BlackParrot is one host among others: `scripts/hb-bench.sh` compiles `foo.koibl.host.c` with BlackParrot's toolchain.

## 2. Decisions this milestone starts from

- **The HammerBlade GCC, not LLVM, for tile code** (*from user*). An LLVM 21 build of prefix-sum's tile program linked with `ld.lld` (after giving the generated linker script explicit memory regions, which lld needs) and was 30% larger in text (11,968 bytes against 9,160 in functions; `koibl_worker` 1,668 against 1,492). With a 4 KB I-cache whose hot set is placement-sensitive (M7), that would need its own measurement campaign. The toolchain choice stays as it was.
- **Vendor only what the tile build reads** (*from user*: "this is the pattern"). clang's dependency output on every tile compile (koibl.c's three parts, a dev.c, the library, crt.S) lists nine bsg_manycore files. bsg_printf.c is not referenced by koibl, so it isn't linked.
- **koiblcc owns its linker script**, `koibl/driver/koibl-tile.ld`: bsg_manycore's generator output for the board's parameters, plus the mailbox's fixed place. The generator itself isn't vendored: its parameters are fixed for this machine.
- **Stacks are assigned at setup** (*from user*), by tile 0, before any stage runs, so a heap that is too small fails the run at launch with the bytes needed.

## 3. Phases and results

| Phase | What | Status |
|---|---|---|
| P1 | Vendor bsg_manycore's tile pieces; koiblcc builds the tile program itself (no bench.mk) | Done (ecec964) |
| P2 | The mailbox at a fixed address; the stack table in the tile program; stacks assigned by tile 0's setup from a host-sized stack heap | Done (0ee74ec) |
| P3 | BlackParrot out of koiblcc: hb-bench.sh builds it from `foo.koibl.host.c` | Done (a859201) |
| P4 | Tests: x86, the board (against M7), one multi-cell simulation | Done: all pass (§5) |
| P5 | Docs | Done (bringup.md B33) |

## 4. Design

### 4.1 The tile build

koiblcc runs the HammerBlade GCC directly, with the flags the spmd makefiles used (`make print-opts` in M7, `bsg_manycore/software/mk/Makefile.builddefs:86-101`) and the board machine's values (`bsg_replicant/machines/pod_X1Y1_mesh_X2Y2_hbm_one_pseudo_channel/Makefile.machine.include`), in the same order, so the code is the same as M7's. Objects, in link order: `koibl_worker.o`, `foo.koibl.dev.o`, `koibl_main.o`, `koibl_bridge.o`, the stack table, then the library archive (`bsg_tile_config_vars.o`, `bsg_set_tile_x_y.o`), newlib (`-lc -lm -lgcc`) and `crt.o`, as `bench.mk` linked them.

The toolchain is `$ZP_DIR/install/bin` (scripts/env.sh), or `KOIBL_HB_BIN`.

### 4.2 The mailbox

`koibl_mbox` goes in its own section, `.dmem.koibl_mbox`, which the linker script places after crt.S's interrupt table (8 bytes, `_interrupt_arr`, padded to 0x10): address `KOIBL_MBOX_ADDR` (0x10) in every tile's DMEM. The script asserts that the table fits under 0x10 and that `koibl_mbox` is at 0x10. A host writes the descriptor and the go word there without knowing the tile build. Hand-written BlackParrot tests (tests/*/bp) keep their `mbox.h` from the ELF.

### 4.3 Stacks

- `koibl-stack.py` writes `koibl__kind_stack[]` (bytes per stage kind) before the link, and it is linked into the tile program. It runs again after the link for the DMEM report.
- `koibl_run_opts.stack_heap` (bytes, 0: `KOIBL_STACK_HEAP_DEFAULT`, 1 MB) sizes a region the host allocates when the graph has blocking stages: one per cell, in that cell's DRAM. The descriptor carries its address and size.
- Tile 0's setup walks the stages as before; for each blocking stage it picks the mode (DMEM when the need fits `KOIBL_CORO_DMEM`, else DRAM, as `koibl__coro_plan` did on the host) and takes the bytes from the heap, 128-aligned. If the heap is short, setup writes the total needed into the descriptor and returns `KOIBL_ERR_STACKS`; the host reports both numbers.
- The host still allocates each blocking stage's 32-byte `koibl_coro` record and fills in its State; the tile fills in stack, bytes and mode.
- `KOIBL_DESC_MAGIC` changes, so a host and a tile program from different versions fail at setup instead of misreading the descriptor.

### 4.4 Outputs

| Command | Writes |
|---|---|
| `koiblcc foo.c` | `foo.koibl.dev.c`, `foo.koibl.host.c`, `tile/main.riscv`, `stack.txt` |
| `koiblcc foo.c --cpu` | the same, and `foo.cpu` |
| `koiblcc foo.c --emit[=DIR]` | `foo.koibl.dev.c`, `foo.koibl.host.c` only |
| `koiblcc foo.c --hb` | the bsg_replicant example directory (unchanged) |

A host finishes with its own toolchain: `cc foo.koibl.host.c koibl/koibl.c` (the CPU runtime), or BlackParrot's `riscv64-unknown-elf-gcc --specs=dramfs.specs --specs=perch.specs foo.koibl.host.c koibl/koibl.c` (scripts/hb-bench.sh).

## 5. Measurements

The tile build (prefix-sum, the mailbox program): `koibl_mbox` at 0x10; `koibl__kind_stack` {464, 480} bytes; DMEM data ends at 2064, leaving 1232 bytes. Its BlackParrot side, from `hb_prebuild_bp`, is 188 KB.

x86 (`SEEDS=2 scripts/koibl-cpu-test.sh`, all 10 programs): pass.

The board, BlackParrot as host (hammerblade bitstream, 2×2), against M7 (2026-12-29, logs `logs/hb-board-*-20261229-11*`). All 12 programs pass: switch, g1_koibl, order, yield, hostq, hostq_bench, hostq_idle, kvg, kvg2, prefix-sum, and the hand-written g1_api, g1_bp and bp_mmio.

| Measure | M7 | M8 |
|---|---|---|
| switch, cycles per switch | 423 | 421 |
| g1_koibl stream w=1/2/3/4, cycles/item | 371.44 / 179.14 / 121.15 / 91.83 | 369.36 / 179.49 / 121.72 / 91.88 |
| yield w=1, cycles | 1,492,150 | 1,491,945 |
| order scan w=1, cycles | 871,010 | 872,649 |
| prefix-sum n=10000, cycles | 5,656,948 | 5,667,780 |
| hostq_bench latency w=1 / w=4 | 4438 / 3818 | 4756 / 4080 |
| hostq_bench stream w=1 / w=4 | 228.3 / 155.7 | 228.1 / 158.8 |
| hostq_bench in w=1 / w=4 | 128.4 / 76.7 | 128.9 / 77.3 |

The tiles' numbers are M7's to within 0.3%. hostq_bench's latency is 7% higher, the same on a second run. It is the one measure that goes through BlackParrot's host stage for each record; B32 (after M7) moved BlackParrot's host coroutines to minicoro, the likely cause (not checked).

One multi-cell simulation (`pod_X2Y2_ruche_X4Y2_hbm`, 2×2 cells of 4×2 tiles; g1_koibl with `-DN_IDS=256 -DG1_PHASES=0x108 -DG1_SPREAD=1`, built with `koiblcc --hb`): PASS, stream w=4 122.59 cycles per item in 180 steps (M7: 124.00 in 178). 96 s of wall time, 8.2 GB peak RSS.

The hand-written tests (`tests/*/Makefile`, bench.mk and their own bsg_link.ld) put the mailbox at 0x8, not 0x10. They hung until `KOIBL_MBOX_ADDR` became a default that `hb_prebuild_bp` overrides from the tile ELF.

## 6. Open questions

- **M8-Q1.** `koibl-stack.py` reads only the number from each `.su` line, not GCC's `static`/`dynamic` qualifier, and counts library functions (no `.su`) as 0. The plugin should reject VLAs and `alloca` in device code, and the tool should bound library calls.
- **M8-Q2.** `--hb` still builds its tiles through bsg_replicant's makefiles, without the stack table (stages get the 8 KB default). Answered by M9: `koiblcc --cuda` builds the cuda-lite kernel itself, with the table. `--hb` stays for the multi-cell simulation.
- **M8-Q3.** `koibl-stack.py`'s list of runtime frames assumes the mailbox program's `main`; a cuda-lite kernel enters through cuda-lite's `main` and `koibl_kernel`, so its runtime frames are counted from a different root.
