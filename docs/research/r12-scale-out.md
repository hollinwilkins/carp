# R12: Hardware for koi's full pipeline on several HammerBlade cells, and context save/restore

**Status:** first pass (2026-12-27). It is based on this repo's own measurements, the bsg_replicant machine and platform lists, and AWS's published F2 specs. Nothing here has been built.

**Question** (*from the user*): What hardware would we need to run koivg's real pipeline (its GPU kernels, not the CPU backend's per-draw loop) on several HammerBlade cells? Does the 2×2 grid we have now force koibl to save and restore stage contexts?

**Answer:**
- **The 2×2 KV260 is out of room.** A 2×2 pod plus BlackParrot uses 70.3% of the xck26's CLB LUTs ([bringup.md](../bringup.md), phase 4 utilization). It runs at 20 MHz. We can't grow the grid there, so it stays the development and correctness platform.
- **The next step is one 16×8 pod on an AWS F2 FPGA.** The VU47P has 2.85 M logic cells, about 11 times the xck26's 256 K. It also has 16 GiB of HBM, which matches HammerBlade's HBM machines (`pod_X1Y1_ruche_X16Y8_hbm`). An f2.6xlarge has one FPGA. See [Option B](#option-b-one-16-8-pod-on-aws-f2).
- **Several cells means simulation.** bsg_replicant has multi-pod machines (`pod_X2Y2_ruche_X16Y8_hbm`, `pod_X4Y4_ruche_X16Y8_hbm`) for its Verilator platform. Two or more 16×8 pods are very unlikely to fit one VU47P, and the F2 cards aren't linked to each other. Several cells therefore means Verilator on a many-core cloud CPU, which can be AWS or GCP. See [Option C](#option-c-several-pods-in-simulation).
- **Yes, a small grid forces context save/restore**, and koibl is one step from it. A koibl State already lives in DRAM, so switching stages costs no registers. What hurts is a step that must stop partway: today each such stage keeps a hand-written cursor (`kvg_draw`'s send phase, [tests/kvg/kvg.c](../../tests/kvg/kvg.c)). This milestone added `koibl_deep_call`, which gives a stage instance its own DRAM stack. Adding `koibl_yield()` on top would make a step a coroutine that can stop anywhere and resume on any tile. See [Context save/restore](#context-saverestore).

## Contents

- [What the full pipeline asks of the hardware](#what-the-full-pipeline-asks-of-the-hardware)
- [Option A: the KV260](#option-a-the-kv260)
- [Option B: one 16×8 pod on AWS F2](#option-b-one-16-8-pod-on-aws-f2)
- [Option C: several pods in simulation](#option-c-several-pods-in-simulation)
- [Context save/restore](#context-saverestore)
- [Recommendation](#recommendation)
- [Open questions](#open-questions)

## What the full pipeline asks of the hardware

- **Code.** koivg's GPU path is a chain of compute kernels ([R6](r6-koivg-anatomy.md)). In koibl, each kernel becomes a stage kind. The M3 tile program, which has only the CPU backend's per-draw work and fine, is already **48.8 KB of text**, against a 4 KB I-cache per tile. `kvg__cpu_flatten_path` alone is 7.7 KB, `kvg__cpu_draw_strips` 7.2 KB and `kvg__flatten_euler` 5.6 KB (`nm --size-sort`, `build/koibl/kvg/tile/main.riscv`). The full pipeline is several times that.
  - With fewer tiles than stages, every stage switch on a tile refetches its code from DRAM.
  - With a 16×8 pod, each stage kind can have its own tiles. Its code then stays resident, the way M2's link-order fix kept the worker resident ([bringup.md B13](../bringup.md)).
- **Stack.** koivg's flattener and stroker need 2.7 KB of stack even with no inlining. That exceeds what 4 KB of DMEM leaves after the runtime (1.6 KB free). M3 runs them on a DRAM stack (`koibl_deep_call`). That is correct but slow, because every spill goes through the vcache. More DMEM per tile is the hardware fix; it is a parameter of the tile RTL.
- **Memory bandwidth.** The fine stage reads and writes a float target (16 B per pixel). Strips, alphas and queues stream through DRAM. The KV260's DDR, behind 4 vcaches at 20 MHz, is not the limit yet: a vcache miss adds only about 30 cycles ([bringup.md](../bringup.md), M1 P4). At real clocks, HBM matters.
- **Host.** BlackParrot reaches DRAM through MMIO windows at 24–59 cycles a word ([bringup.md](../bringup.md), M1). That is fine for setup but too slow to upload a big scene every frame. A real host with DMA (the ARM on Zynq, or x86 over PCIe on F2) should load scenes directly.

## Option A: the KV260

| | |
|---|---|
| Grid | 2×2, one pod; BlackParrot as host |
| Clock | 20 MHz (aclk) |
| Room | 70.3% of LUTs used. A 4×4 or larger grid does not fit |
| Use | Correctness, bit-exact checks, scheduling experiments where stages outnumber tiles |

## Option B: one 16×8 pod on AWS F2

- **Hardware** (AWS): f2.6xlarge, 1 × VU47P, 2.85 M system logic cells, 9,024 DSPs, 16 GiB HBM, 64 GiB DDR4 per FPGA, 24 vCPUs. Also f2.12xlarge (2 FPGAs) and f2.48xlarge (8 FPGAs). The shell's main clock is fixed at 250 MHz on F2.
- **Fit** (*Claude*, an estimate): about 11 times the xck26's logic. The 2×2 pod plus BlackParrot takes about 82 K LUTs. A 16×8 pod is 32 times as many tiles, but BlackParrot and the shell glue don't scale with tiles. Whether 128 tiles plus 16–32 vcaches fit at a useful clock is **open** (R12-Q1). A 16×8 pod is the size HammerBlade itself shipped as one pod (128 tiles; 2 BlackParrots per 128-tile pod in the BlackParrot integration).
- **Port work** (*Claude*):
  - bsg_replicant still has `libraries/platforms/deprecated/aws-fpga`, the F1 flow, where an x86 host drives the manycore over PCIe. F2 uses a new HDK whose clock recipes are kept compatible with F1's, so that flow is the starting point, not zynq-parrot.
  - BlackParrot becomes optional: the x86 host can run koibl's host library. We already have `koibl/host/x86`; it would need a real device backend in place of `koibl_run_host`.
  - The HBM needs a vcache-to-HBM adapter. The `_hbm` machines model one; F2's HBM ports are AXI.
- **Cost** (*research*): F2 is billed by the hour. AWS says it is up to 60% better in price-performance than F1. Builds (Vivado) can run on a non-FPGA instance.

## Option C: several pods in simulation

- bsg_replicant has multi-pod machines: `pod_X2Y2_ruche_X16Y8_hbm` (4 pods, 512 tiles) and `pod_X4Y4_ruche_X16Y8_hbm` (16 pods, 2,048 tiles: the BigBlade ASIC's size). It also has `bigblade-*` platforms for the taped-out chip.
- **Speed** (*Claude*, from our own Verilator): the 2×2 pod plus BlackParrot simulates at about 5.6 k cycles/s ([bringup.md](../bringup.md), phase 2). A 16×8 pod has 32 times the tiles. Expect well under 1 k cycles/s on one thread, better with Verilator's `--threads` on a 64–192-vCPU instance. M3's 256×256 scene takes about 66 M cycles on 4 tiles. A pod would cut that, but simulation is still hours per frame: fine for small scenes, not for sweeps.
- **Cloud** (*Claude*): this needs CPU and memory only, so GCP and AWS both work (for example a c4/c7i-class 96–192 vCPU instance). Only Option B needs AWS.
- **Real multi-cell hardware** (*Claude*): two VU47Ps on an f2.12xlarge are not linked to each other except through the host, so cells split across FPGAs would talk over PCIe. That model works for frame-level or tile-row partitioning between cells (each cell renders its rows; [milestone3.md 4.2](../planning/milestone3.md#42-the-graph)'s row interleave already splits work this way). It doesn't work for one mesh spanning cells.

## Context save/restore

**Why the small grid forces it** (*user*, agreed): with 4 tiles and many stage kinds, every tile runs every stage. A step must be able to stop when its output is full and resume later, possibly on another tile.

**What koibl has now** (*from M1–M3*):
- A State lives in DRAM and is used in place. A step runs to completion and never waits ([R4](r4-forward-progress.md)). So switching stages saves nothing: the context is the State.
- A step that has more output than fits must keep a cursor in its State and resume from it. `kvg_draw` does this: it makes the whole draw's strips into scratch (spilled to DRAM), then sends them over as many steps as needed. That works, but every stage with a loop needs its own state machine, and the scratch must hold a whole draw.
- `koibl_deep_call` (M3) runs a function on a per-instance DRAM stack, because koivg's code is too deep for DMEM.

**The next step** (*Claude*): add `koibl_yield()`, usable inside a `koibl_deep_call` function.
1. It saves `ra`, `sp` and `s0`–`s11` (and `fs0`–`fs11`) at the top of the instance's DRAM stack: 26 words, about 26 remote stores.
2. It marks the instance pending and returns to the worker, which commits what the step emitted.
3. The worker's next step of that instance restores the registers and continues inside the loop, on whichever tile claimed it.

Effects:
- **Stages are written as plain loops.** `kvg_draw` would emit strips as `kvg__cpu_draw_strips` makes them and yield when an output is full. There is no scratch for a whole draw and no send cursor: bin early, at the instruction level.
- **Forward progress keeps R4's rules.** A suspended instance holds no queue room: room is reserved per step and committed at the yield. It holds only its own State and stack. The merge proof in R11 is unchanged, because yields only add points where a step may end.
- **Cost:** a save plus a restore is about 52 remote accesses through the vcache, against refetching a stage's code (several KB) into the I-cache on a switch. The I-cache is the bigger cost, which is why more tiles (Option B) matter more than a faster save.
- **Hardware help, optional:** more DMEM per tile would keep deep stacks on-tile, and a larger I-cache would cut switch cost. Both are RTL parameters. The milestone rules allow hardware changes on KV260 and in simulation.

## Recommendation

(*Claude*, for the user to decide)
1. Finish M3 on the KV260 (correctness, streaming against bulk, measurements).
2. Add `koibl_yield` as part of the next milestone and rewrite `kvg_draw` with it, still on the KV260. This is the context save/restore the 2×2 grid forces.
3. Port koivg's GPU kernels as stages on the KV260 for correctness. Then move to **one 16×8 pod on an f2.6xlarge** for performance.
4. For several cells, use Verilator on a large CPU instance (GCP or AWS). Use a second F2 FPGA only for cell-per-FPGA, row-partitioned frames.

## Open questions

- **R12-Q1** (open): does a 16×8 pod with HBM vcaches fit a VU47P, and at what clock? Answer it by synthesizing `pod_X1Y1_ruche_X16Y8_hbm` for the VU47P (Vivado on a build instance), before paying for F2 time.
- **R12-Q2** (open): what does the deprecated `aws-fpga` platform need for F2's HDK (shell interface, clocks, HBM)?
- **R12-Q3** (open): how fast does Verilator simulate a 16×8 pod with `--threads` on a 96–192 vCPU instance?

Sources: [AWS EC2 F2](https://aws.amazon.com/ec2/instance-types/f2/), [F2 launch post](https://aws.amazon.com/blogs/aws/now-available-second-generation-fpga-powered-amazon-ec2-instances-f2), [F2 clock recipes](https://awsdocs-fpga-f2.readthedocs-hosted.com/latest/hdk/docs/Clock-Recipes-User-Guide.html), [EC2 accelerated instance specs](https://docs.aws.amazon.com/AWSEC2/latest/UserGuide/using_cluster_computing.html), [BlackParrot group: 2 BP per 128-tile pod](https://groups.google.com/g/black-parrot/c/UgwG6QlVkIw), [HammerBlade (ISCA 2024)](https://www.csl.cornell.edu/~zhiruz/pdfs/hammerblade-isca2024.pdf).
