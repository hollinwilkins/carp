#!/usr/bin/env bash
# LUTs, block RAM and timing of the contexts: rtl/koibl_ctx/synth.sh ZYNQ_PARROT_DIR [stock|ctx|unit ...]
# The tree's RTL is copied; the copy gets the patch or not (apply.sh).
set -euo pipefail
D="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ZP="$(cd "$1" && pwd)"; shift
OUT="${OUT:-$(cd "$D/../.." && pwd)/build/koibl_ctx}"
set +u; source "${VIVADO_SETTINGS:-$HOME/Xilinx/2026.2/Vivado/settings64.sh}"; set -u
mkdir -p "$OUT"; cd "$OUT"
STL="$ZP/import/basejump_stl"
for n in "${@:-stock ctx unit}"; do for name in $n; do
    T="$OUT/tree_$name"; rm -rf "$T"; mkdir -p "$T/import/bsg_manycore/imports" "$T/cosim/manycore-example"
    cp -r "$ZP/import/bsg_manycore/"{v,machines} "$T/import/bsg_manycore/"
    ln -s "$ZP/import/bsg_manycore/imports/HardFloat" "$T/import/bsg_manycore/imports/HardFloat"
    cp "$ZP/cosim/manycore-example/Makefile.hardware" "$T/cosim/manycore-example/"
    "$D/apply.sh" revert "$T" >/dev/null 2>&1 || true
    [[ "$name" == stock ]] || "$D/apply.sh" apply "$T" >/dev/null
    M="$T/import/bsg_manycore"
    make -s --no-print-directory -f - BASEJUMP_STL_DIR="$STL" BSG_MANYCORE_DIR="$M" DESIGN_DIR=/none DESIGN_VSRC_DIR=/none \
        COSIM_VSRC_DIR=/none > files_$name.txt <<MK
include $T/cosim/manycore-example/Makefile.hardware
all:
	@printf '%s\n' \$(filter $STL/% $M/%,\$(VPACKAGES) \$(VSOURCES))
MK
    sed -i '/testbenches/d;/mask_write_bit_synth.sv/d' files_$name.txt   # (the second: Vivado can't, and a tile has none)
    vivado -mode batch -nojournal -nolog -source "$D/synth.tcl" -tclargs "$name" "$OUT" "$OUT/files_$name.txt" \
        "$STL/bsg_misc,$STL/bsg_cache,$STL/bsg_noc,$STL/bsg_tag,$STL/bsg_fpu,$M/v,$M/v/vanilla_bean,$M/imports/HardFloat/source,$M/imports/HardFloat/source/RISCV" \
        > "synth_$name.log" 2>&1 || { grep -m5 ERROR "synth_$name.log"; exit 1; }
    echo "$name: $(grep -E '^\| (CLB LUTs|CLB Registers|Block RAM Tile|DSPs)' util_$name.txt | awk -F'|' '{gsub(/^ +| +$/,"",$2); gsub(/ /,"",$3); printf "%s %s, ", $2, $3}') WNS $(grep -m1 -A2 'WNS(ns)' timing_$name.txt | tail -1 | awk '{print $1}') ns"
done; done
