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
# 8-core workstation 8 beat 4 and 16). Logs go to logs/hb-multicell-*.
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
    local dir="$CLONE/examples/cuda/$ex"
    # Our own examples live in tests/multicell/EXAMPLE. The example Makefiles
    # find bsg_replicant with `git rev-parse`, so copy them into the clone.
    if [[ -d "$REPO/tests/multicell/$ex" ]]; then
        mkdir -p "$dir"; cp -r "$REPO/tests/multicell/$ex/." "$dir/"
    fi
    [[ -d "$dir" ]] || { echo "no example $ex" >&2; exit 1; }
    local log="$REPO/logs/hb-multicell-$ex.$machine-$(date +%Y%m%d-%H%M%S).log"
    mkdir -p "$REPO/logs"
    rm -f "$dir/exec.log"
    # Verilator threads: HB_THREADS, else one per physical core. Changing it
    # needs the machine's exec/ model rebuilt (delete it).
    local THREADS="${HB_THREADS:-$(lscpu -p=core | grep -v '^#' | sort -u | wc -l)}"
    local t0; t0=$(date +%s)
    make -C "$dir" exec.log BSG_MACHINE_PATH="$CLONE/machines/$machine" RISCV_GNU_PATH="$RISCV_GNU_PATH" \
        BSG_VERILATOR_THREADS="$THREADS" -j"$(nproc)" > "$log.build" 2>&1 || true
    cp "$dir/exec.log" "$log" 2>/dev/null || true
    echo "== $ex on $machine: $(( $(date +%s) - t0 ))s; log $log"
    grep -E "BSG REGRESSION TEST|PASSED|FAILED|Abort" "$log" | tail -3
}

case "${1:-}" in
    setup) do_setup ;;
    env)   env_lines ;;
    run)   shift; do_run "$@" ;;
    *) sed -n '2,15p' "$0" | sed 's/^# \{0,1\}//'; exit 1 ;;
esac
