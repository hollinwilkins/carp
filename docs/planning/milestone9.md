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
| P1 | The zynq replicant platform; a koibl program's cuda-lite host built for the A53 and run on the existing bitstream | |
| P2 | manycore-example on the KV260 at 2×2 (no BlackParrot): utilization, timing, P1's programs | |
| P3 | A bigger machine, sized from P2; bitstream; P1's programs | |
| P4 | koiblcc and the scripts take the machine | |
| P5 | Tests with M8's (x86, both bitstreams, one multi-cell simulation); docs | |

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

## 5. Measurements

To come.

## 6. Open questions

- **M9-Q1** (P1): How fast is the ARM's access to the manycore? Every remote load is 4 AXI writes and 4 AXI reads across the PS–PL boundary, plus polling. The BlackParrot design also has GP1, a direct AXI-to-manycore MMIO bridge (`dest_x`/`dest_y` CSRs), that would make one word one AXI transaction.
- **M9-Q2** (P2): What does one tile cost in LUTs, and which mesh fits under ~80%?
