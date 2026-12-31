#!/usr/bin/env bash
# tests/multicell/ctx on the KV260, from the ARM (the test's own cuda-lite
# host; scripts/hb-arm.sh is for koibl programs):
#   rtl/koibl_ctx/board.sh build            # kernel.riscv and the host objects, here
#   rtl/koibl_ctx/board.sh run [NAME]       # copy, link on the board, load the firmware, run
# SEED SETS LEN ITEMS as in the test's Makefile. HB_FW (default manycore2ctx),
# HB_BOARD (kv260), HB_TIMEOUT (60). First: scripts/hb-board.sh package and
# firmware with HB_APP=manycore HB_FW=manycore2ctx, and scripts/hb-arm.sh install.
set -euo pipefail
REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
export HB_FW="${HB_FW:-manycore2ctx}"; BOARD="${HB_BOARD:-kv260}"
SEED="${SEED:-1}" SETS="${SETS:-8}" LEN="${LEN:-200}" ITEMS="${ITEMS:-4096}"
eval "$("$REPO/scripts/hb-multicell.sh" env)"
MACHINE="$REPO/board/kv260/machines/pod_X2Y1_mesh_X2Y2_hbm_one_pseudo_channel"
W="$BSG_F1_DIR/examples/cuda/ctx-board"; P="$REPO/build/kv260/ctx-prog"; R="$BSG_F1_DIR/libraries"
case "${1:-}" in
build)
    mkdir -p "$W" "$P"; cp "$REPO"/tests/multicell/ctx/* "$W/"
    rm -f "$W"/{progs.S,progs.rvo,kernel.rvo,kernel.riscv,crt.rvo,main.rvo}
    make -C "$W" kernel.riscv BSG_MACHINE_PATH="$MACHINE" RISCV_GNU_PATH="$RISCV_GNU_PATH" SEED="$SEED" SETS="$SETS" LEN="$LEN" > "$P/build.log" 2>&1
    cp "$W/kernel.riscv" "$P/"
    aarch64-linux-gnu-gcc -std=gnu11 -O2 -D_GNU_SOURCE -D_DEFAULT_SOURCE -D_BSD_SOURCE -DHB_MC_DEVICE_ID=0 -DTX=2 -DTY=2 \
        -DSETS="$SETS" -DITEMS="$ITEMS" -I"$REPO/board/zynq-replicant" -I"$R" -I"$R/features/dma" -I"$R/features/profiler" \
        -I"$R/features/tracer" -c "$W/main.c" -o "$P/host.o"
    ls -l "$P/kernel.riscv" "$P/host.o" ;;
run)
    n="${2:-ctx}"; D="hb/arm-manycore/prog/$n"
    ssh -o ConnectTimeout=10 "$BOARD" "mkdir -p $D"
    timeout 60 scp -q "$P/kernel.riscv" "$P/host.o" "$BOARD:$D/"
    timeout 120 ssh "$BOARD" "cd hb/arm-manycore && make -s prog/$n"
    HB_APP=manycore timeout 90 "$REPO/scripts/hb-board.sh" load > /dev/null
    log="$REPO/logs/ctx-board-$(date +%Y%m%d-%H%M%S).log"; mkdir -p "$REPO/logs"
    rc=0; ssh "$BOARD" "cd $D && sudo timeout ${HB_TIMEOUT:-60} stdbuf -oL -eL ./$n kernel.riscv ctx" 2>&1 | tee "$log" || rc=$?
    echo "== rc=$rc, log $log"; exit "$rc" ;;
*) sed -n '2,11p' "$0"; exit 2 ;;
esac
