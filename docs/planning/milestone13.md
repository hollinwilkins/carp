# Milestone 13: two cells on the FPGA

Status: **done** (2026-12-29), second of M12, M13, M10, M11 (*from user*, 2026-12-29: "just get m13 done after the current milestone"). The bitstream (P1) is being built early, *from user* (2026-12-29): "While you are working on M10-12, can you get the bitstream compiling for the 2 x 2 x 2 HammerBlade grid that milestone 13 will need? Run it in the background." Everything below is *from Claude* unless marked otherwise. *From user:* Claude makes the milestones' decisions and reports them at the end. Labels are explained in [overview.md](overview.md).

## Contents

- [1. Goal](#1-goal)
- [2. Decisions this milestone starts from](#2-decisions-this-milestone-starts-from)
- [3. Phases and results](#3-phases-and-results)
- [4. Design](#4-design)
- [5. Measurements](#5-measurements)
- [6. Open questions](#6-open-questions)

## 1. Goal

*From user* (2026-12-29): "Now that we can deploy up to 8 tiles on the FPGA, we should configure the HammerBlade grid to be 2 cells of 2x2 tiles, so we can run multi-cell tests on the FPGA."

Until now, multi-cell koibl (bridges, cross-cell queues, `G1_SPREAD`) has run only in Verilator (`scripts/hb-multicell.sh`, 2×2 pods of 4×2 tiles, about 100 s and 8 GB per run). M13 puts two cells, pods of 2×2 tiles, on the KV260 beside each other, so the multi-cell tests run on the board in seconds.

Done when:
1. A manycore-only bitstream with 2×1 pods of 2×2 tiles meets timing at 40 MHz and loads on the KV260 next to the 4×2 one (a separate firmware app).
2. dram-probe passes on it, with every vcache of both pods writing its own DRAM window.
3. The koibl hb backend opens it as two cells, and tests/multicell, g1_koibl with `G1_SPREAD=1`, and the hostq tests pass on the board.
4. Cycles are reported against the Verilator multi-cell runs and the single-cell 4×2 board runs.

## 2. Decisions this milestone starts from

- **The manycore-only design.** BlackParrot and 8 tiles don't fit together (M9: the 4×2 manycore alone uses 67% of the LUTs), so the ARM A53 is the host, as in M9.
- **Same tile count as the 4×2 machine.** 2 pods × 2×2 tiles is 8 tiles and 8 vcaches, the same resources and the same 16 DMA ids, so it should fit like the 4×2 build and use the same DRAM layout.
- **Mesh, not ruche.** The KV260 machines use `e_network_mesh` with ruche factor 1, like M9's. Upstream's multi-pod machines are ruche, but the manycore-example top is built for a mesh.

## 3. Phases and results

| Phase | What | State |
|---|---|---|
| P1 | The machine `board/kv260/machines/pod_X2Y1_mesh_X2Y2_hbm_one_pseudo_channel` (the 4×2 machine with pods_x = 2, tiles 2×2, host and origin at x = 2); the top's pods in a row (patch 0007, now a commit in the zynq-parrot fork); the bitstream: fit and timing | Done: 78,277 LUTs (66.8%), WNS +12.05 ns at 40 MHz, 31.5 min; firmware `manycore2c` |
| P2 | Firmware as its own app (the design is still `manycore`, so `hb-board.sh` needs a firmware name apart from the design); dram-probe across both pods; stock replicant tests per pod | Done: firmware `manycore2c` (`HB_FW`); dram-probe passes on all 8 vcaches of both cells (217 checks) |
| P3 | koibl on two cells on the board: multicell, g1_koibl spread, hostq; whatever the ARM replicant platform needs for a second pod | Done: no host changes needed; g1_koibl spread, hostq spread, kvg and kvg2 spread (both orders) pass; the ten programs pass both backends |
| P4 | Measurements and docs (bringup, overview) | Done (§5); manycore2c is the default test bed (*from user*) |

## 4. Design

**The top (patch 0007).** cosim/manycore-example/v/top_zynq.sv already passes `num_pods_x/y` to `bsg_manycore_pod_mesh_array` and counts `pods_x` in its DMA fan-out, but it sizes its I/O row, its north and south links and its pod tag for one pod. The patch:
- widens the I/O row and the north and south links to `mc_tiles_x_lp = pods_x * pod_tiles_x` columns (the array's `[S:N][pods_x][tiles_x]` ports are the same bits);
- broadcasts the one reset tag to every pod;
- refuses `pods_y > 1`, whose east and west links are per pod row and are not wired.

I/O router x sits at global x `tiles_x + x`, which is column `x` of the pod row, so pod p's tile t at `(p+1)*tiles_x + t` has an I/O router above it. The DMA id is still the vcache's x from bit `$clog2(ruche)` (patch 0006); across x = 2..5 the low two bits are distinct.

**Building it beside the 4×2.** Both builds use cosim/manycore-example/vivado, and its generated collateral (`bsg_bladerunner_pkg.sv`, the configuration ROM, `bsg_manycore_machine.h`) has no prerequisites (`Makefile.collateral`), so a machine change is ignored unless they are deleted. The 4×2 build's products were moved to `build/kv260/vivado-manycore-4x2/`, and its firmware is kept as `build/kv260/fw/manycore-4x2.*`.

## 5. Measurements

The bitstream (P1): 78,277 LUTs (66.8%) placed, against the 4×2's 78,334; WNS +12.05 ns at 40 MHz (25 ns); 1,893 s to build. Its products are kept in `build/kv260/vivado-manycore2c/`, and the firmware is `build/kv260/fw/manycore2c.*`, installed as the board app `manycore2c`. *From user* (2026-12-29): "Once manycore2c is working, we should use it for all of our testing. The only testing we should do with the old 2x2 is to make sure that the HB backend can support different grid configurations." `scripts/hb-arm.sh` now defaults to it.

Multi-cell programs on the board (ARM host, 40 MHz, logs `logs/hb-arm-*-20261229-124*`):

| Program | Cells | Result |
|---|---|---|
| g1_koibl `-DG1_SPREAD=1 -DG1_PHASES=0x108` | accumulators in cell 1 | PASS; stream w=4 132.12 cycles/item, against 125.10 in one cell (+5.6% for the crossing) |
| hostq `-DHOSTQ_SPREAD=1` | work and gen in cell 1 | PASS |
| kvg `-DKVG_SPREAD=1 -DKVG_CONFIGS=2` | draws in cell 0, fine in cell 1 | PASS, byte-identical; D=2 F=3 w=8 42,549,779 cycles |
| kvg2 `-DKVG_SPREAD=1 -DKVG_CONFIGS=2` | geom in cell 0, bands in cell 1 | PASS, byte-identical; G=2 F=3 w=4 23,672,647 cycles |
| kvg2 `-DKVG_SPREAD=1 -DKVG2_ORDER=1` | the same, with ordered joins | PASS |

Each run takes 2–7 s, against about 100 s and 8 GB for a Verilator multi-cell run. kvg and kvg2 with their default config set refuse to spread: their queues' bounds exceed `KOIBL_BRIDGE_MAX_BATCH` (64), a check that predates M13; `KVG_CONFIGS=2` is the set M4 made for several cells.

One cell of manycore2c against the 4×2 (hb backend, the same programs): switch 588 cycles per switch (617), g1 stream w=4 125.10 (133.06), yield w=1 2,124,268 (2,314,956), prefix-sum 9,435,651 (9,477,497), hostq_bench round trip 9,102 (9,100). A 2×2 cell is a little faster per item than the 4×2 mesh: shorter routes. All ten programs pass on both backends.

## 6. Open questions

- M13-Q1: does the ARM replicant platform (`board/zynq-replicant/bsg_manycore_platform.cpp`) handle a second pod as it stands (pod coordinates, per-pod DRAM, the pod tag reset)? **Yes**: replicant reads two pods from the bitstream's ROM, and koibl's hb backend opens two cells, with no change.
- M13-Q2: is one reset tag broadcast to both pods enough, or does replicant expect to reset pods one at a time? **Enough**: the platform has one tag client, and both pods start clean on every load.
- M13-Q3: does one I/O row across both pods slow cross-pod traffic, which the bridges care about, compared with the Verilator machine? Partly answered: g1's crossing costs 5.6% per item at w=4. The Verilator machine (2×2 pods of 4×2, ruche) is too different for a direct comparison.
