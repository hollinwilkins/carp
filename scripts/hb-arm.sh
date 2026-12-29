#!/usr/bin/env bash
# koibl programs on the KV260 with the ARM (Cortex-A53, Linux) as their host
# (docs/planning/milestone9.md): koibl's cuda-lite host (KOIBL_PLATFORM_HB)
# on bsg_replicant's runtime, over the zynq platform in board/zynq-replicant.
#
#   scripts/hb-arm.sh install           # stage the runtime and build it on the board
#   scripts/hb-arm.sh run PROG [ARGS]   # build PROG here, link and run it there
#
# PROG is tests/PROG/PROG.c or examples/PROG/PROG.c; ARGS go to koiblcc
# (-D, -I, -f, -O). The tile program is the cuda-lite kernel (koiblcc --hb,
# built in build/replicant's clone: scripts/hb-multicell.sh setup); the host
# objects are compiled here with aarch64-linux-gnu-gcc and linked on the
# board with the runtime.
# Environment: HB_BOARD (default kv260), HB_TIMEOUT (default 300 s),
# HB_DESIGN (hammerblade, the BlackParrot bitstream, the default), and
# bsg_tiles_X/Y (the cell's tile group, default the machine's 2x2).
# Logs: logs/hb-arm-<prog>-<timestamp>.log
set -euo pipefail
REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
source "$REPO/scripts/env.sh" >/dev/null
BOARD="${HB_BOARD:-kv260}"
HB_TIMEOUT="${HB_TIMEOUT:-300}"
DESIGN="${HB_DESIGN:-hammerblade}"
EX="$ZP_DIR/cosim/$DESIGN-example"
MAP="$EX/vivado/${DESIGN}_bd_1.map"
MACHINE="${HB_MACHINE_PATH:-$ZP_DIR/import/bsg_replicant/machines/pod_X1Y1_mesh_X2Y2_hbm_one_pseudo_channel}"
TX="${bsg_tiles_X:-2}" TY="${bsg_tiles_Y:-2}"
STAGE="$REPO/build/kv260/arm"
REMOTE='hb/arm'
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
    local out="$REPO/build/koibl/$prog" defs=(-DKOIBL_HB_TG_X="$TX" -DKOIBL_HB_TG_Y="$TY")
    "$REPO/koibl/driver/koiblcc" "$src" --hb "${defs[@]}" "$@" >/dev/null
    # The kernel, built in the clone (the example Makefile finds it with git).
    local kdir="$BSG_F1_DIR/examples/cuda/koibl-arm-$prog"
    rm -rf "$kdir"; mkdir -p "$kdir"; cp -r "$out/hb/." "$kdir/"
    make -s -C "$kdir" kernel.riscv BSG_MACHINE_PATH="$MACHINE" TILE_GROUP_DIM_X="$TX" TILE_GROUP_DIM_Y="$TY" \
        RISCV_GNU_PATH="$RISCV_GNU_PATH" > "$kdir/build.log" 2>&1 ||
        { tail -20 "$kdir/build.log" >&2; echo "kernel build failed: $kdir/build.log" >&2; exit 1; }
    # The host objects, for the A53.
    local p="$STAGE/prog/$prog"
    rm -rf "$p"; mkdir -p "$p"
    local cflags=(-std=gnu11 -O2 -g -fno-fast-math -ffp-contract=off -fno-math-errno
                  -D_GNU_SOURCE -D_DEFAULT_SOURCE -D_BSD_SOURCE -DKOIBL_PLATFORM_HB -DHB_MC_DEVICE_ID=0
                  -I"$REPO/board/zynq-replicant" -I"$R" -I"$R/features/dma" -I"$R/features/profiler"
                  -I"$R/features/tracer" -I"$REPO/koibl" -I"$(dirname "$src")" "${defs[@]}" "$@")
    aarch64-linux-gnu-gcc "${cflags[@]}" -Dmain=koibl__user_main -c "$out/hb/$prog.koibl.host.c" -o "$p/host.o"
    aarch64-linux-gnu-gcc "${cflags[@]}" -c "$out/hb/koibl_host.c" -o "$p/koibl.o"
    cp "$kdir/kernel.riscv" "$p/"
    rsync -a "$p" "$BOARD:$REMOTE/prog/"
    ssh "$BOARD" "cd $REMOTE && make -s prog/$prog"
    # A fresh PL for every run: the tiles' and vcaches' state outlives a reset
    # (bringup.md B18). The PL may hold another project's app.
    HB_APP="$DESIGN" "$REPO/scripts/hb-board.sh" load > /dev/null
    local log="$REPO/logs/hb-arm-$prog-$(date +%Y%m%d-%H%M%S).log"
    mkdir -p "$REPO/logs"
    echo "== $prog on $BOARD ($DESIGN, ${TX}x${TY}), log $log"
    local start rc
    start=$(date +%s.%N)
    set +e
    ssh "$BOARD" "cd $REMOTE/prog/$prog && sudo timeout $HB_TIMEOUT ./$prog kernel.riscv $prog" 2>&1 | tee "$log"
    rc=${PIPESTATUS[0]}
    set -e
    echo "== rc=$rc, $(printf '%.2f' "$(echo "$(date +%s.%N) - $start" | bc)")s wall" | tee -a "$log"
    return "$rc"
}

cmd="${1:-}"; shift || true
case "$cmd" in
    stage)   do_stage ;;
    install) do_install ;;
    run)     do_run "$@" ;;
    *) sed -n '2,17p' "$0" | sed 's/^# \{0,1\}//'; exit 1 ;;
esac
