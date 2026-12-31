#!/usr/bin/env bash
# koibl programs on the KV260 with the ARM (Cortex-A53, Linux) as their host
# (docs/planning/milestone9.md): koibl's cuda-lite host (KOIBL_PLATFORM_HB)
# on bsg_replicant's runtime, over the zynq platform in board/zynq-replicant.
#
#   scripts/hb-arm.sh install           # stage the runtime and build it on the board
#   scripts/hb-arm.sh run PROG [ARGS]   # build PROG here, link and run it there
#   scripts/hb-arm.sh compare PROG [ARGS]   # the same binary on the hb backend,
#                                       # then the cpu one (the A53's 4 cores)
#                                       # (milestone12.md)
#
# PROG is tests/PROG/PROG.c or examples/PROG/PROG.c; ARGS go to koiblcc
# (-D, -I, -f, -O). The tile program is a cuda-lite kernel (koiblcc --cuda);
# the host objects are compiled here with aarch64-linux-gnu-gcc against
# bsg_replicant's headers (build/replicant's clone: scripts/hb-multicell.sh
# setup) and linked on the board with the runtime, which is built there once
# per design (its GP0 map differs).
# Environment: HB_BOARD (default kv260), HB_TIMEOUT (default 60 s; most programs take 1-25 s, hostq_bench 50-95 s),
# The default is the test bed (*from user*: "Once manycore2c is working, we
# should use it for all of our testing"): manycore2c, two cells of 2x2
# (milestone13.md). Other grids only check the HB backend's shapes:
# HB_DESIGN: manycore (the manycore alone, the default) or hammerblade (the
# BlackParrot bitstream, BlackParrot frozen); HB_MACHINE_PATH: the machine
# (default for manycore: board/kv260/machines/pod_X2Y1_mesh_X2Y2_hbm_one_pseudo_channel;
# pod_X1Y1_mesh_X4Y2_hbm_one_pseudo_channel is the 4x2; for hammerblade,
# replicant's 2x2); HB_FW: the firmware to load (default manycore2c for the
# two-cell machine, manycore2ck for its _koibl twin, manycore2ctx for a
# program built with -DKOIBL_HWCTX, else the design). The runtime is per design, so
# manycore2c shares manycore's.
# bsg_tiles_X/Y: the cell's tile group (default the whole mesh).
# HB_ENV: variables for the program, e.g. HB_ENV="KOIBL_BACKEND=cpu KOIBL_DEBUG=1".
# Logs: logs/hb-arm-<prog>-<timestamp>.log
set -euo pipefail
REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
source "$REPO/scripts/env.sh" >/dev/null
BOARD="${HB_BOARD:-kv260}"
HB_TIMEOUT="${HB_TIMEOUT:-60}"
DESIGN="${HB_DESIGN:-manycore}"
EX="$ZP_DIR/cosim/$DESIGN-example"
MAP="$EX/vivado/${DESIGN}_bd_1.map"
if [[ "$DESIGN" == manycore ]]; then
    MACHINE="${HB_MACHINE_PATH:-$REPO/board/kv260/machines/pod_X2Y1_mesh_X2Y2_hbm_one_pseudo_channel}"
else
    MACHINE="${HB_MACHINE_PATH:-$ZP_DIR/import/bsg_replicant/machines/pod_X1Y1_mesh_X2Y2_hbm_one_pseudo_channel}"
fi
MACHINE="$(cd "$MACHINE" && pwd)"
# the firmware: the two-cell machine is manycore2c, with koibl's tiles
# (milestone15.md, H3) manycore2ck; any other is its design's
FW_ASKED="${HB_FW:-}"
if [[ -z "${HB_FW:-}" ]]; then
    case "$(basename "$MACHINE")" in
        pod_X2Y1_mesh_X2Y2_hbm_one_pseudo_channel) HB_FW=manycore2c ;;
        pod_X2Y1_mesh_X2Y2_hbm_one_pseudo_channel_koibl) HB_FW=manycore2ck ;;
        *) HB_FW="$DESIGN" ;;
    esac
fi
export HB_FW
read -r GX GY < <(make -s --no-print-directory -f - <<MK
include $MACHINE/Makefile.machine.include
all:
	@echo \$(BSG_MACHINE_GLOBAL_X) \$(BSG_MACHINE_GLOBAL_Y)
MK
)
TX="${bsg_tiles_X:-$GX}" TY="${bsg_tiles_Y:-$GY}"
STAGE="$REPO/build/kv260/arm-$DESIGN"
REMOTE="hb/arm-$DESIGN"
eval "$("$REPO/scripts/hb-multicell.sh" env)"     # BSG_F1_DIR: the patched bsg_replicant clone
R="$BSG_F1_DIR/libraries"

do_stage() {
    [[ -f "$MAP" ]] || { echo "no $MAP: build the $DESIGN bitstream (scripts/hb-fpga.sh)" >&2; exit 1; }
    [[ -d "$R" ]] || { echo "no $R: scripts/hb-multicell.sh setup" >&2; exit 1; }
    local C="$ZP_DIR/cosim"
    rm -rf "$STAGE"; mkdir -p "$STAGE/zp/board" "$STAGE/prog"
    rsync -a --exclude 'platforms/' --exclude '*.o' --exclude '*.so*' "$R/" "$STAGE/replicant/"
    cp -r "$REPO/board/zynq-replicant" "$STAGE/platform"
    mv "$STAGE/platform/Makefile" "$STAGE/Makefile"
    cp "$C/include/common/"{bsg_argparse,bsg_printing,bsg_tag_bitbang,bsg_zynq_pl_base,bsg_zynq_pl_hardware,zynq_headers}.h "$STAGE/zp/"
    cp "$REPO/board/kv260/include/bsg_zynq_pl.h" "$STAGE/zp/board/"
    cp "$EX/ps.hpp" "$STAGE/zp/"
    sed -n 's/^DEFINES += //p' "$EX/Makefile.design" | tr '\n' ' ' > "$STAGE/design.defines"
    cp "$MAP" "$STAGE/design.map"
}

do_install() {
    do_stage
    ssh "$BOARD" "mkdir -p $REMOTE"
    rsync -a --delete --exclude 'lib/' --exclude 'prog/' "$STAGE/" "$BOARD:$REMOTE/"
    ssh "$BOARD" "cd $REMOTE && make -s -j4 lib && ls -l lib/libkoibl_hb.a"
}

do_run() {
    local prog="$1"; shift
    local src="$REPO/tests/$prog/$prog.c"
    [[ -f "$src" ]] || src="$REPO/examples/$prog/$prog.c"
    [[ -f "$src" ]] || { echo "no tests/$prog/$prog.c or examples/$prog/$prog.c" >&2; exit 1; }
    # -DKOIBL_HWCTX programs need the tiles with hardware contexts (rtl/koibl_ctx)
    if [[ " $* " == *" -DKOIBL_HWCTX "* && "$HB_FW" != manycore2ctx ]]; then
        [[ -z "$FW_ASKED" ]] || { echo "hb-arm: -DKOIBL_HWCTX runs on HB_FW=manycore2ctx, not $HB_FW" >&2; exit 1; }
        export HB_FW=manycore2ctx
    fi
    local out="$REPO/build/koibl/$prog-arm" defs=(-DKOIBL_HB_TG_X="$TX" -DKOIBL_HB_TG_Y="$TY")
    bsg_tiles_X="$TX" bsg_tiles_Y="$TY" "$REPO/koibl/driver/koiblcc" "$src" --cuda --no-cpu --machine "$MACHINE" \
        -o "$out" "$@" >/dev/null
    # The host objects, for the A53.
    local p="$STAGE/prog/$prog"
    rm -rf "$p"; mkdir -p "$p"
    local cflags=(-std=gnu11 -O2 -g -fno-fast-math -ffp-contract=off -fno-math-errno
                  -D_GNU_SOURCE -D_DEFAULT_SOURCE -D_BSD_SOURCE -DKOIBL_PLATFORM_HB -DHB_MC_DEVICE_ID=0
                  -I"$REPO/board/zynq-replicant" -I"$R" -I"$R/features/dma" -I"$R/features/profiler"
                  -I"$R/features/tracer" -I"$REPO/koibl" -I"$(dirname "$src")" "${defs[@]}" "$@")
    aarch64-linux-gnu-gcc "${cflags[@]}" -Dmain=koibl__user_main -c "$out/$prog.koibl.host.c" -o "$p/host.o"
    aarch64-linux-gnu-gcc "${cflags[@]}" -c "$REPO/koibl/koibl.c" -o "$p/koibl.o"
    cp "$out/tile/kernel.riscv" "$p/"
    # Short timeouts on every board step: a wedged board fails the run, not hangs it.
    timeout 60 rsync -a -e "ssh -o ConnectTimeout=10" "$p" "$BOARD:$REMOTE/prog/" || { echo "hb-arm: copy to $BOARD failed or timed out" >&2; return 1; }
    timeout 120 ssh -o ConnectTimeout=10 "$BOARD" "cd $REMOTE && make -s prog/$prog" || { echo "hb-arm: build on $BOARD failed or timed out" >&2; return 1; }
    # A fresh PL for every run: the tiles' and vcaches' state outlives a reset
    # (bringup.md B18). The PL may hold another project's app.
    HB_APP="$DESIGN" timeout 90 "$REPO/scripts/hb-board.sh" load > /dev/null || { echo "hb-arm: loading $DESIGN timed out or failed" >&2; return 1; }
    local log="$REPO/logs/hb-arm-$prog-$(date +%Y%m%d-%H%M%S).log"
    mkdir -p "$REPO/logs"
    echo "== $prog on $BOARD ($DESIGN, $(basename "$MACHINE"), ${TX}x${TY}), log $log"
    local start rc
    start=$(date +%s.%N)
    set +e
    ssh "$BOARD" "cd $REMOTE/prog/$prog && sudo env ${HB_ENV:-} timeout $HB_TIMEOUT stdbuf -oL -eL ./$prog kernel.riscv $prog" 2>&1 | tee "$log"
    rc=${PIPESTATUS[0]}
    set -e
    echo "== rc=$rc, $(printf '%.2f' "$(echo "$(date +%s.%N) - $start" | bc)")s wall" | tee -a "$log"
    return "$rc"
}

do_compare() {   # the program's one binary with KOIBL_BACKEND=hb, then =cpu
    local prog="$1" env0="${HB_ENV:-}" b rc=0 sum=""
    for b in hb cpu; do
        HB_ENV="$env0 KOIBL_BACKEND=$b" do_run "$@" || rc=1
        local log; log="$(ls -t "$REPO"/logs/hb-arm-"$prog"-*.log | head -1)"
        sum+="$b: $(grep -E ': (PASS|FAIL)$' "$log" | tail -1), $(grep -o '[0-9.]*s wall' "$log" | tail -1)"$'\n'
    done
    printf '== %s\n%s' "$prog" "$sum"
    return "$rc"
}

cmd="${1:-}"; shift || true
case "$cmd" in
    stage)   do_stage ;;
    install) do_install ;;
    run)     do_run "$@" ;;
    compare) do_compare "$@" ;;
    *) sed -n '2,17p' "$0" | sed 's/^# \{0,1\}//'; exit 1 ;;
esac
