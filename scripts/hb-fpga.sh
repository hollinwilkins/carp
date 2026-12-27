#!/usr/bin/env bash
# Build the hammerblade-example bitstream for the KV260 with ZynqParrot's
# Vivado flow (cosim/hammerblade-example/vivado).
#
#   scripts/hb-fpga.sh [make-target...]     # default: fpga_build
#   scripts/hb-fpga.sh ip_package           # stop after packaging the IPs
#   THREADS=16 BOARDNAME=kv260 scripts/hb-fpga.sh
#
# Needs patches/zynq-parrot/0002-add-kv260-board.patch applied
# (scripts/zp-patches.sh apply).  Log: logs/hb-fpga-<target>-<timestamp>.log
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
rm -f "$ZP_DIR/cosim/hammerblade-example/vivado/"{config,vivado}.tcl

targets=("$@"); [[ ${#targets[@]} -eq 0 ]] && targets=(fpga_build)
LOG="$REPO/logs/hb-fpga-${targets[*]// /_}-$(date +%Y%m%d-%H%M%S).log"
mkdir -p "$REPO/logs"
start=$(date +%s)
make -C "$ZP_DIR/cosim/hammerblade-example/vivado" "${targets[@]}" 2>&1 | tee "$LOG"
rc=${PIPESTATUS[0]}
echo "== rc=$rc, $(( $(date +%s) - start ))s wall; log: $LOG"
exit "$rc"
