#!/usr/bin/env bash
# Build a ZynqParrot design's bitstream for the KV260 with its Vivado flow
# (cosim/<design>-example/vivado).
#
#   scripts/hb-fpga.sh [make-target...]     # default: fpga_build
#   scripts/hb-fpga.sh ip_package           # stop after packaging the IPs
#   THREADS=16 BOARDNAME=kv260 scripts/hb-fpga.sh
#   HB_DESIGN=manycore HB_MACHINE_PATH=board/kv260/machines/pod_X1Y1_mesh_X4Y2_hbm_one_pseudo_channel \
#       scripts/hb-fpga.sh               # the manycore alone, 4x2 (milestone9.md)
#
# HB_DESIGN: hammerblade (BlackParrot and the manycore, the default) or
# manycore. HB_MACHINE_PATH: the bsg_replicant machine (default: the design's,
# pod_X1Y1_mesh_X2Y2_hbm_one_pseudo_channel).
# KOIBL_HWCTX=1: our tiles, with eight hardware contexts each (firmware
# manycore2ctx, milestone16.md); without it, upstream's tiles (manycore2c).
# Needs the submodule's koibl branch (it has the KV260 board).  Log: logs/hb-fpga-<target>-<timestamp>.log
set -euo pipefail
REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
source "$REPO/scripts/env.sh"
export IGNORE_CADENV=1

export BOARDNAME="${BOARDNAME:-kv260}"
export VIVADO_SETTINGS="${VIVADO_SETTINGS:-$HOME/Xilinx/2026.2/Vivado/settings64.sh}"
export VIVADO_MODE=batch           # upstream default "tcl" pauses between stages
export THREADS="${THREADS:-$(nproc)}"
# config.tcl and vivado.tcl (options, and the VSOURCES/DEFINES lists) are
# written once and never refreshed (Makefile.vivado:12-71), so regenerate
# them on every run to pick up option and file-list changes.
DESIGN="${HB_DESIGN:-hammerblade}"
VIV="$ZP_DIR/cosim/$DESIGN-example/vivado"
[[ -n "${HB_MACHINE_PATH:-}" ]] && export BSG_MACHINE_PATH="$(cd "$HB_MACHINE_PATH" && pwd)"
# a *_koibl machine (milestone15.md H3): every tile a koibl_tile, whose RTL
# manycore-example's Makefile.hardware adds to the file list
[[ "${BSG_MACHINE_PATH:-}" == *_koibl ]] && export KOIBL_TILE_RTL="$REPO/rtl/koibl_sched"
export KOIBL_HWCTX="${KOIBL_HWCTX:-0}"
rm -f "$VIV/"{config,vivado}.tcl

targets=("$@"); [[ ${#targets[@]} -eq 0 ]] && targets=(fpga_build)
LOG="$REPO/logs/hb-fpga-$DESIGN-${targets[*]// /_}-$(date +%Y%m%d-%H%M%S).log"
mkdir -p "$REPO/logs"
start=$(date +%s)
make -C "$VIV" "${targets[@]}" 2>&1 | tee "$LOG"
rc=${PIPESTATUS[0]}
echo "== rc=$rc, $(( $(date +%s) - start ))s wall; log: $LOG"
exit "$rc"
