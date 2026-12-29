# Milestone 9: the ARM as host, and a bigger array on the KV260

Status: **in progress** (started 2026-12-29). Everything below is *from Claude* unless marked otherwise. *From user:* Claude makes the milestones' decisions and reports them at the end. Labels are explained in [overview.md](overview.md).

## Contents

- [1. Goal](#1-goal)
- [2. Decisions this milestone starts from](#2-decisions-this-milestone-starts-from)
- [3. Phases and results](#3-phases-and-results)
- [4. Design](#4-design)
- [5. Measurements](#5-measurements)
- [6. Open questions](#6-open-questions)

## 1. Goal

*From user* (2026-12-29): "Can we get rid of the BlackParrot core on the FPGA for testing? Will this allow us to deploy a larger HammerBlade array?" Then, on the proposal below: "Yes, I want M9 as you have proposed it." And: "Do M9 before you run any long-running tests" (M8's board and multi-cell runs wait for M9's, and run together).

The proposal, as sent:
- A 2×2 pod plus BlackParrot uses 82,359 of the xck26's 117,120 CLB LUTs (70.3%, [bringup.md](../bringup.md) 3.4). BlackParrot is about 39K of them ([R1](../research/r1-blackparrot-host.md)), so a manycore-only design has room for roughly 3–4 times the tiles (an estimate; P2 measures it).
- Upstream already has the design: `zynq-parrot/cosim/manycore-example`, the manycore with the ARM driving it over GP0.
- The host side of koibl moves to the Cortex-A53 under Linux. BlackParrot stays as a build option (the `hammerblade` app).
- koiblcc takes the machine's dimensions.

Done when:
1. A koibl program built by koiblcc runs on the KV260 with the ARM as its host: the same programs M8 runs on BlackParrot (switch, g1_koibl, order, yield, hostq, hostq_bench, hostq_idle, kvg, kvg2, prefix-sum) pass.
2. A manycore-only bitstream with more than 4 tiles is built, meets timing, and runs those programs.
3. koiblcc builds for that machine; the old 2×2 BlackParrot flow still works.

## 2. Decisions this milestone starts from

- **The ARM host is cuda-lite.** bsg_replicant's runtime (loader, memory manager, `hb_mc_device_*`) talks to the hardware only through a *platform* (`libraries/bsg_manycore_platform.h`: transmit, receive, config ROM, credits, fence, cycle counter). koibl already has a cuda-lite host (`KOIBL_PLATFORM_HB`, M4), which runs in the multi-cell simulator. A replicant platform for zynq-parrot's GP0 FIFOs makes that same host run on the A53, with no new host code in koibl.
- **Develop the host on the existing bitstream.** hammerblade-example's PL already has the ARM's manycore endpoint (`bsg_manycore_endpoint_to_fifos`, the FIFOs ps.cpp loads the NBF through) and the config ROM, and BlackParrot stays frozen until ps.cpp releases it. P1 needs no new bitstream.
- **The platform lives in this repo** (`board/zynq-replicant/`), not in the submodules, with the runtime's sources compiled from the bsg_replicant checkout (it is a dependency we build, not vendor: dozens of files, and the platform API is internal to it).
- **Machines live in this repo too** (`board/kv260/machines/<name>/Makefile.machine.include`); bsg_replicant's `hardware.mk` generates the ROM and headers into that directory (`BSG_MACHINE_PATH`).
- **Mesh, not ruche,** for the KV260: ruche links cost LUTs and pay off on wide arrays.

## 3. Phases and results

| Phase | What | Status |
|---|---|---|
| P1 | The zynq replicant platform; a koibl program's cuda-lite host built for the A53 and run on the existing bitstream | Done (ef7fbd2): 10 of 10 programs pass |
| P2 | manycore-example on the KV260 at 2×2 (no BlackParrot): utilization, timing, P1's programs | Sized from the BlackParrot build's routed design instead (§5.2); no 2×2 manycore-only bitstream |
| P3 | A bigger machine, sized from P2; bitstream; P1's programs | Done: 4×2 (`board/kv260/machines`, patch 0006), 10 of 10 programs pass (§5.3) |
| P4 | koiblcc and the scripts take the machine | Done (7c747e9, e0510cd, 9d165a5) |
| P5 | Tests with M8's (x86, both bitstreams, one multi-cell simulation); docs | Done: x86, the BlackParrot flow (milestone8.md §5), the ARM flow on both bitstreams and the simulation pass; bringup.md B34 |

## 4. Design

### 4.1 The platform (P1)

`board/zynq-replicant/bsg_manycore_platform.cpp`, modelled on `platforms/bigblade-fpga/bsg_manycore_platform.cpp`, over `bsg_zynq_pl` (`board/kv260/include/bsg_zynq_pl.h`):

| Platform call | zynq-parrot |
|---|---|
| `init` | ps.cpp's bring-up: tag-bitbang reset of the manycore, `SYS_RESETN`, u-dma-buf DRAM into `DRAM_BASE`; drain the request FIFO |
| `transmit` (request) | 4 words into `EP_REQ_FIFO_DATA`, each after `EP_REQ_FIFO_CTR` says there is room |
| `receive` (response, request) | 4 words from `MC_RSP_FIFO_DATA` / `MC_REQ_FIFO_DATA`, each after its counter is non-zero |
| `get_config_at` | `ROM_ADDR` then `ROM_DATA` |
| `fence` | `CREDIT_COUNT` (credits in use) back to 0 |
| `get_cycle` | the A53's clock in manycore cycles (`ACLK_MHZ`); the PL has no cycle counter on GP0 |

Profiler, tracer and DMA are bsg_replicant's `noimpl` features.

**At most 2 loads in flight.** The PL holds about 4 load responses: the endpoint's returned FIFO (3 entries, `rev_fifo_els_gp[0]`) and the shell's 4-word FIFO. When it is full, more responses are dropped: `returned_fifo_full_o` has only a "TODO: Assert". The runtime keeps up to `HB_MC_CONFIG_IO_REMOTE_LOAD_CAP` loads in flight. When the ROM gave 8, responses 2–5 of a burst were lost and the host hung. The platform clamps the cap to `ZYNQ_REMOTE_LOAD_CAP` (2).

**Kernel start and polling.** bsg_replicant's kernel loop calls `receive` with a timeout of 0. `patches/replicant/0004` and the platform give it the meaning that `HB_MC_TIMEOUT` comes back after timeout+1 empty looks.

### 4.2 The tile program and the machine (P4)

`koiblcc --cuda` builds `tile/kernel.riscv`, a cuda-lite kernel (crt.o and cuda-lite's `main` first; `_sp` 0xffc), with the M8 stack table. `--machine DIR` (or `KOIBL_MACHINE`) reads DIR's `Makefile.machine.include` for the mesh, the vcache and the DRAM bank. Both builds then size `bsg_global_X/Y`, `IO_X_INDEX`, `bsg_group_size`, `_bsg_elf_dram_size` and `_bsg_elf_vcache_size` from it. The tile group defaults to the whole mesh. `scripts/hb-arm.sh` builds a program with these options. It compiles the host side for the A53 against bsg_replicant's headers and links it on the board with that design's runtime (`~/hb/arm-$HB_DESIGN`).

## 5. Measurements

### 5.1 P1: the ARM as host, on the BlackParrot bitstream (2×2, BlackParrot held in reset)

| Program | Wall | |
|---|---|---|
| prefix-sum | 1.75 s | n=10000: 6,076,792 cycles (M7, BlackParrot host: 5,656,948) |
| switch | 1.94 s | |
| g1_koibl | 3.48 s | |
| order | 2.58 s | |
| yield | 2.15 s | |
| hostq | 3.39 s | |
| hostq_bench | 92.81 s | |
| hostq_idle | 7.35 s | |
| kvg | 20.98 s | shapes-16-256, no PNG |
| kvg2 | 14.29 s | same |

All pass. Wall time includes the bitstream reload and the kernel load. Cycles are the A53's clock in manycore cycles (§4.1).

### 5.2 Utilization (M9-Q2), from the BlackParrot build's routed design

| Block | LUTs |
|---|---|
| The whole design | 82,359 (70% of 117,120) |
| BlackParrot | 38,930 |
| Manycore, 2×2 | 37,906 |
| One tile (core 5.9K, router 1.3K) | ~7.2K |
| One vcache (4 of them: 2 per column) | ~2.25K |
| The rest (shell, AXI, DMA) | ~5.5K |

Without BlackParrot, a 4×2 mesh (8 tiles, 8 vcaches) comes to about 5.5K + 8 × 7.2K + 8 × 2.25K ≈ 81K LUTs, near the BlackParrot design's 70%. By the same count, 3×3 (9 tiles, 6 vcaches) is about 84K (72%), and 4×3 (12 tiles, 8 vcaches) about 110K (94%), which does not fit. 4×2 is the pick: a power-of-two width like the machines bsg_replicant ships, and the 4×2 tile group koibl's cuda-lite host already assumes (`KOIBL_HB_TG`). 3×3 is M9-Q3. The manycore's worst path is 14.3 ns (the vanilla core's execute pipeline), inside 40 MHz's 25 ns. The design's worst path was in BlackParrot.

### 5.3 P3: the manycore alone, 4×2 at 40 MHz

The bitstream: 78,334 LUTs (67%), 44 BRAM tiles, 16 DSPs; WNS +11.19 ns at 40 MHz (25 ns period); about 33 minutes to build. The first build hung every koibl program: two vcaches on one wormhole link shared a DMA id, and with it a DRAM window (bringup.md B34). Patch 0006 fixes it. `dram-probe` passes on the fixed bitstream.

All ten programs pass on the whole 4×2 mesh, with tile group = mesh:

| Program | 4×2, 40 MHz | 2×2, 20 MHz (§5.1) | Kernel time, 4×2 / 2×2 |
|---|---|---|---|
| switch, cycles per switch | 617 | 425 | 0.73 |
| g1_koibl stream w=4, cycles/item | 133.06 | 97.20 | 0.68 |
| order scan w=1, cycles | 1,375,198 | 927,158 | 0.74 |
| yield w=1, cycles | 2,314,680 | 1,498,084 | 0.77 |
| hostq_bench latency w=1, round trip | 9,100 | 5,966 | 0.76 |
| kvg stream D=2 F=2 w=4, cycles | 62,189,729 | 42,994,358 | 0.72 |
| kvg2 stream G=1 F=3 w=4, cycles | 24,920,362 | 17,596,130 | 0.71 |
| prefix-sum n=10000, cycles | 9,458,509 | 6,076,792 | 0.78 |

Cycles are the A53's clock converted at ACLK_MHZ (§4.1), so they include the host's time. At twice the clock, a program costs about 1.45× the cycles, which is about 0.72× the time. DRAM and the A53 work in nanoseconds, so their share costs twice the cycles at 40 MHz. These runs use up to 4 workers (the programs' sweeps); the four extra tiles are there for wider graphs and more cells.

## 6. Open questions

- **M9-Q1** (P1): How fast is the ARM's access to the manycore? Every remote load is 4 AXI writes and 4 AXI reads across the PS–PL boundary, plus polling. The BlackParrot design also has GP1, a direct AXI-to-manycore MMIO bridge (`dest_x`/`dest_y` CSRs), that would make one word one AXI transaction.
- **M9-Q2** (P2): What does one tile cost in LUTs, and which mesh fits under ~80%? About 7.2K per tile plus 2.25K per vcache; 4×2 (§5.2).
- **M9-Q3** (P3): Would 3×3 (one tile more than 4×2, at about the same LUTs) build and meet 40 MHz, and does the manycore's address hashing accept a width of 3?
