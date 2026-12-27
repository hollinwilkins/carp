#!/usr/bin/env bash
# Build and run ZynqParrot's hammerblade-example in Verilator cosim.
#
#   scripts/hb-sim.sh [MC_PROG] [BP_PROG] [TILES_X] [TILES_Y] [-- extra make args]
#   scripts/hb-sim.sh                              # hello + hello_world on 1x1
#   scripts/hb-sim.sh hello hello_world 2 2        # all 4 tiles of the 2x2 pod
#   scripts/hb-sim.sh bsg_barrier_amoadd_test hello_world 2 2
#
# MC_PROG is a directory in bsg_manycore/software/spmd; BP_PROG is any
# <name>.riscv under zynq-parrot/riscv (built by `make prep_lite`).
#
# Env: TRAPMON=1 binds sim/debug/bp_trap_monitor.sv (prints every BP trap);
#      REBUILD=1 forces re-verilation.
# Logs: logs/hb-sim-<mc>.<bp>.<X>x<Y>-<timestamp>.log
set -euo pipefail
REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
source "$REPO/scripts/env.sh"
source "$REPO/scripts/hb-bench.sh"

MC="${1:-hello}"; BP="${2:-hello_world}"; TX="${3:-1}"; TY="${4:-1}"
shift $(( $# < 4 ? $# : 4 )); [[ "${1:-}" == "--" ]] && shift
SIMDIR="$ZP_DIR/cosim/hammerblade-example/verilator"
LOG="$REPO/logs/hb-sim-$MC.$BP.${TX}x${TY}-$(date +%Y%m%d-%H%M%S).log"
mkdir -p "$REPO/logs"

BUILD_ARGS="-j $(nproc)"
[[ "${TRAPMON:-0}" == 1 ]] && BUILD_ARGS+=" $REPO/sim/debug/bp_trap_monitor.sv"

cd "$SIMDIR"
# Make only tracks sources, not BUILD_ARGS; force a rebuild when asked.
[[ "${REBUILD:-0}" == 1 ]] && rm -rf obj_dir
# Per-program collateral is cached by name; always regenerate it.
rm -f ./*.nbf combined.riscv ./*.riscv32 ./*.rv64o
hb_prebuild_mc "$MC" "$TX" "$TY" "$SIMDIR"

# skip_zeros=0: the Verilator harness randomizes all initial state
# (cosim/include/verilator/bsg_zynq_pl.h: randReset(2)), including the DRAM
# model, so NBF loading must write zero words too.  See docs/bringup.md.
start=$(date +%s)
{
  make build BUILD_ARGS="$BUILD_ARGS"
  make run NBF_FILE="$MC.$BP.nbf" bsg_tiles_X="$TX" bsg_tiles_Y="$TY" skip_zeros=0 "$@"
} 2>&1 | tee "$LOG" | grep -aE --line-buffered \
  "BSG PASS|BSG FAIL|finish packet|FAIL packet|nonzero code|Manycore>>|Hello|BP-TRAP|Errant|%Error|error:" \
  | grep -av "BP-TRAP\] t=\(50000\|100000\) " || true
echo "== $(( $(date +%s) - start ))s wall; full log: $LOG"
grep -aq "BSG PASS" "$LOG"
