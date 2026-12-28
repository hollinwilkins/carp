#!/usr/bin/env bash
# Run a manycore benchmark on the KV260 and print cycles per operation.
#
#   scripts/hb-bench-run.sh PROG [MAKE_VAR=VALUE ...]
#
# PROG is bench/manycore/PROG or tests/PROG (anything hb_prebuild_mc finds).
# MAKE_VAR=VALUE pairs (e.g. N_ITERS=1000) are passed to the program's build.
# The program brackets phase p with stores to host EPAs 0x1300+4p and
# 0x1380+4p (payload: operation count) and reports values at 0x1400+4i
# (bench/manycore/common/bench.h); ps timestamps each with t_ns= (patch 0001).
# Phase names come from PROG/phases.tsv ("index<TAB>name") when present.
# Environment: HB_MC_HZ (manycore clock, default 20000000), HB_TILES
# ("X Y", default "2 2"), and hb-board.sh's HB_BOARD and HB_TIMEOUT.
set -euo pipefail
REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PROG="${1:?usage: hb-bench-run.sh PROG [VAR=VALUE ...]}"; shift
export HB_BENCH_ARGS="$*"
read -r TX TY <<< "${HB_TILES:-2 2}"
"$REPO/scripts/hb-board.sh" run "$PROG" hello_world "$TX" "$TY" || true
LOG="$(ls -t "$REPO"/logs/hb-board-"$PROG".hello_world."${TX}x${TY}"-*.log | head -1)"
NAMES=""
for d in "$REPO/bench/manycore/$PROG" "$REPO/tests/$PROG"; do
    [[ -f "$d/phases.tsv" ]] && NAMES="$d/phases.tsv"
done
python3 "$REPO/scripts/hb-bench-parse.py" "$LOG" "${HB_MC_HZ:-20000000}" "$NAMES"
