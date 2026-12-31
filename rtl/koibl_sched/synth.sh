#!/usr/bin/env bash
# One scheduler unit, synthesized alone: rtl/koibl_sched/synth.sh [STAGES|c ...] (default 64;
# a number is design B with that many ready bits, c is design C)
set -euo pipefail
D="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="$(cd "$D/../.." && pwd)"
OUT="${OUT:-$REPO/build/koibl_sched}"
source "${VIVADO_SETTINGS:-$HOME/Xilinx/2026.2/Vivado/settings64.sh}"
mkdir -p "$OUT"; cd "$OUT"
for s in "${@:-64}"; do
    vivado -mode batch -nojournal -nolog -source "$D/synth.tcl" -tclargs "$s" "$OUT" > "$OUT/synth_$s.log" 2>&1
    echo "$s: $(grep -E '^\| (CLB LUTs|CLB Registers)' "$OUT/util_$s.txt" | awk -F'|' '{gsub(/ /,"",$2); gsub(/ /,"",$3); printf "%s %s  ", $2, $3}')"
    grep -m1 -A2 "WNS(ns)" "$OUT/timing_$s.txt" | tail -1 | awk '{print "  WNS " $1 " ns"}'
done
