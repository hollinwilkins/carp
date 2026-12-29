#!/usr/bin/env bash
# Multi-cell (multi-pod) HammerBlade in Verilator on the workstation, with
# bsg_replicant's bigblade-verilator platform: an x86 host program drives the
# simulated manycore over DPI (no BlackParrot). docs/research/r12-scale-out.md.
#
#   scripts/hb-multicell.sh setup            # clone bsg_replicant into build/, patch it
#   scripts/hb-multicell.sh run EXAMPLE [MACHINE]
#                                            # build and run examples/cuda/EXAMPLE,
#                                            # or our tests/multicell/EXAMPLE
#   scripts/hb-multicell.sh env              # print the environment (source <(...))
#
# MACHINE defaults to pod_X2Y2_ruche_X4Y2_hbm: 2x2 cells (pods) of 4x2 tiles.
# HB_THREADS sets Verilator's thread count (default: physical cores; on the
# 8-core workstation 8 beat 4 and 16). Logs go to logs/hb-multicell-*;
# LOG.mem has the simulator's peak RSS and swap. HB_MIN_FREE_GB: see do_run.
# The clone is build/replicant/bsg_replicant (from the zynq-parrot submodule's
# bsg_replicant, same commit), so the submodules stay clean; our changes to
# it are patches/replicant/*.patch. BaseJump STL and the manycore RTL come
# from zynq-parrot/import, the RISC-V toolchain from zynq-parrot/install.
set -euo pipefail
REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
RB="$REPO/build/replicant"
CLONE="$RB/bsg_replicant"

env_lines() {
    cat <<EOF
export BSG_F1_DIR=$CLONE
export BASEJUMP_STL_DIR=$REPO/zynq-parrot/import/basejump_stl
export BSG_MANYCORE_DIR=$REPO/zynq-parrot/import/bsg_manycore
export BLADERUNNER_ROOT=$RB/bladerunner
export IGNORE_CADENV=1
export BSG_PLATFORM=bigblade-verilator
export RISCV_GNU_PATH=$REPO/zynq-parrot/install
export PATH=$RB/bin:\$PATH
EOF
}

do_setup() {
    mkdir -p "$RB/bin" "$RB/bladerunner"
    # bsg_replicant expects bladerunner's verilator and a `python`
    ln -sfn /usr/share/verilator "$RB/bladerunner/verilator"
    ln -sfn "$(command -v python3)" "$RB/bin/python"
    [[ -d "$CLONE/.git" ]] || git clone -q "$REPO/zynq-parrot/import/bsg_replicant" "$CLONE"
    git -C "$CLONE" checkout -q "$(git -C "$REPO/zynq-parrot/import/bsg_replicant" rev-parse HEAD)"
    for p in "$REPO"/patches/replicant/*.patch; do
        if git -C "$CLONE" apply --check --reverse "$p" 2>/dev/null; then echo "already  $(basename "$p")"
        else git -C "$CLONE" apply "$p"; echo "applied  $(basename "$p")"; fi
    done
}

do_run() {
    local ex="$1" machine="${2:-pod_X2Y2_ruche_X4Y2_hbm}"
    eval "$(env_lines)"
    # EXAMPLE: a bsg_replicant example name, one of ours in tests/multicell/,
    # or a directory (koiblcc --hb's OUT/hb). The example Makefiles find
    # bsg_replicant with `git rev-parse`, so ours are copied into the clone.
    local src=""
    if [[ "$ex" == */* && -d "$ex" ]]; then
        src="$(cd "$ex" && pwd)"; ex="koibl-$(basename "$(dirname "$src")")"
    elif [[ -d "$REPO/tests/multicell/$ex" ]]; then
        src="$REPO/tests/multicell/$ex"
    fi
    local dir="$CLONE/examples/cuda/$ex"
    if [[ -n "$src" ]]; then
        mkdir -p "$dir"; cp -r "$src/." "$dir/"
    fi
    [[ -d "$dir" ]] || { echo "no example $ex" >&2; exit 1; }
    local log="$REPO/logs/hb-multicell-$ex.$machine-$(date +%Y%m%d-%H%M%S).log"
    mkdir -p "$REPO/logs"
    rm -f "$dir/exec.log"
    # Verilator threads: HB_THREADS, else one per physical core. Changing it
    # needs the machine's exec/ model rebuilt (delete it).
    local THREADS="${HB_THREADS:-$(lscpu -p=core | grep -v '^#' | sort -u | wc -l)}"
    # Memory: the HBM machines keep the whole simulated 8 GB part in RAM
    # (about 8.4 GB resident for pod_X2Y2_ruche_X4Y2_hbm). Refuse to start
    # unless HB_MIN_FREE_GB (default 10) is available, so the run never swaps.
    # One simulation at a time: each takes about 8 GB and every core
    # (HB_PARALLEL=1 allows more).
    if [[ "${HB_PARALLEL:-0}" != 1 ]] && pgrep -x simsc >/dev/null; then
        echo "hb-multicell: a simulation is already running (HB_PARALLEL=1 to start another)" >&2
        exit 1
    fi
    local need_kb=$(( ${HB_MIN_FREE_GB:-10} * 1024 * 1024 ))
    local avail_kb; avail_kb=$(awk '/^MemAvailable:/ {print $2}' /proc/meminfo)
    if (( avail_kb < need_kb )); then
        echo "hb-multicell: only $((avail_kb / 1024)) MB available, need ${HB_MIN_FREE_GB:-10} GB (HB_MIN_FREE_GB)" >&2
        exit 1
    fi
    local t0; t0=$(date +%s)
    # Sample the simulator's resident and swapped memory every 5 s.
    local mon="$log.mem"
    ( peak=0; swap=0
      while sleep 5; do
          p=$(pgrep -n -x simsc) || continue
          r=$(awk '/^VmRSS:/ {print $2}' "/proc/$p/status" 2>/dev/null) || continue
          w=$(awk '/^VmSwap:/ {print $2}' "/proc/$p/status" 2>/dev/null)
          (( ${r:-0} > peak )) && peak=$r
          (( ${w:-0} > swap )) && swap=$w
          echo "peak_rss_mb=$((peak / 1024)) peak_swap_mb=$((swap / 1024))" > "$mon"
      done ) &
    local mon_pid=$!
    # stdbuf: the recipe pipes simsc into tee, so its stdout would be fully
    # buffered and nothing would show until the run ends (bringup.md B23)
    stdbuf -oL -eL make -C "$dir" exec.log BSG_MACHINE_PATH="$CLONE/machines/$machine" RISCV_GNU_PATH="$RISCV_GNU_PATH" \
        BSG_VERILATOR_THREADS="$THREADS" -j"$(nproc)" > "$log.build" 2>&1 || true
    kill "$mon_pid" 2>/dev/null || true
    cp "$dir/exec.log" "$log" 2>/dev/null || true
    echo "== $ex on $machine: $(( $(date +%s) - t0 ))s; $(cat "$mon" 2>/dev/null || echo "memory not sampled"); log $log"
    if grep -q "peak_swap_mb=[1-9]" "$mon" 2>/dev/null; then echo "hb-multicell: WARNING: the simulator swapped" >&2; fi
    grep -E "BSG REGRESSION TEST|PASSED|FAILED|Abort" "$log" | tail -3
}

case "${1:-}" in
    setup) do_setup ;;
    env)   env_lines ;;
    run)   shift; do_run "$@" ;;
    *) sed -n '2,15p' "$0" | sed 's/^# \{0,1\}//'; exit 1 ;;
esac
