#!/usr/bin/env bash
# Run hammerblade-example on the KV260.
#
#   scripts/hb-board.sh package        # .bit -> .bit.bin, .dtbo, shell.json
#   scripts/hb-board.sh firmware       # install the firmware (xmutil's app)
#   scripts/hb-board.sh install        # the firmware, and for hammerblade
#                                      #   the sources: builds the control
#                                      #   program on the board
#   scripts/hb-board.sh load           # u-dma-buf + xmutil loadapp $HB_APP
#   scripts/hb-board.sh run [MC_PROG] [BP_PROG] [TILES_X] [TILES_Y]
#                                      # make the NBF here, run it there
#   scripts/hb-board.sh all [MC_PROG] [BP_PROG] [TILES_X] [TILES_Y]
#
# Defaults for run: hello hello_world 1 1 (as scripts/hb-sim.sh).
# Environment: HB_APP (hammerblade, the default, or manycore: the manycore
# alone, whose host is the ARM, scripts/hb-arm.sh), HB_FW (the firmware's
# name, xmutil's app: default HB_APP; e.g. manycore2c for the two-cell
# manycore build, milestone13.md, so it sits beside the 4x2), HB_BOARD (ssh host,
# default kv260), HB_TIMEOUT (run timeout
# in seconds, default 60; most programs take 1-25 s, hostq_bench 40-95 s), UDMABUF_BYTES (default 134217728 = 128 MiB, what
# ps.cpp's DRAM_ALLOCATE_SIZE_MB asks for).
#
# The board needs ~/hb/udmabuf/u-dma-buf.ko built (docs/bringup.md, phase 3).
# Logs: logs/hb-board-<mc>.<bp>.<X>x<Y>-<timestamp>.log
set -euo pipefail
REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
source "$REPO/scripts/env.sh"
source "$REPO/scripts/hb-bench.sh" >/dev/null
export IGNORE_CADENV=1

BOARD="${HB_BOARD:-kv260}"
APP="${HB_APP:-hammerblade}"
FWN="${HB_FW:-$APP}"                  # the firmware / xmutil app name
HB_TIMEOUT="${HB_TIMEOUT:-60}"
# 512 MB: bsg_cache_to_axi gives each of the 8 DMA ids a 64 MB window
# ({cache_id, addr[25:0]} + dram_base, top_zynq.sv:691-695).
UDMABUF_BYTES="${UDMABUF_BYTES:-536870912}"
EX="$ZP_DIR/cosim/$APP-example"      # HB_APP=manycore: the manycore alone (milestone9.md)
VIV="$EX/vivado"
OUT="$REPO/build/kv260"
FW="$OUT/fw"
STAGE="$OUT/stage"
BOOTGEN="${BOOTGEN:-$HOME/Xilinx/2026.2/Vivado/bin/bootgen}"
REMOTE_DIR='~/hb/stage'

do_package() {
    [[ -f "$VIV/${APP}_bd_1.bit" ]] || { echo "no $VIV/${APP}_bd_1.bit: run scripts/hb-fpga.sh" >&2; exit 1; }
    mkdir -p "$FW"
    cp "$VIV/${APP}_bd_1.bit" "$FW/$FWN.bit"
    # The FPGA manager loads a .bit.bin (the bitstream without its header).
    (cd "$FW" && echo "all: { $FWN.bit }" > $FWN.bif &&
        "$BOOTGEN" -arch zynqmp -image $FWN.bif -process_bitstream bin -w on > bootgen.log)
    sed "s/firmware-name = \"$APP.bit.bin\"/firmware-name = \"$FWN.bit.bin\"/" "$REPO/board/kv260/fpga/$APP.dts" |
        dtc -q -@ -I dts -O dtb -o "$FW/$FWN.dtbo" -
    echo '{"shell_type": "XRT_FLAT", "num_slots": "1"}' > "$FW/shell.json"
    ls -l "$FW/$FWN.bit.bin" "$FW/$FWN.dtbo" "$FW/shell.json"
}

do_stage() {
    local C="$ZP_DIR/cosim" I="$ZP_DIR/import"
    [[ -f "$VIV/${APP}_bd_1.map" ]] || { echo "no $VIV/${APP}_bd_1.map: run scripts/hb-fpga.sh" >&2; exit 1; }
    rm -rf "$STAGE"; mkdir -p "$STAGE/src" "$STAGE/include/board"
    cp "$C/src/main.cpp" "$EX/ps.cpp" "$EX/ps.hpp" "$STAGE/src/"
    cp "$REPO/board/kv260/include/bsg_zynq_pl.h" "$STAGE/include/board/"
    # Headers the control program includes (found with g++ -MM): the common
    # zynq-parrot ones, bsg_replicant's packet/EPA headers, and the machine
    # header Vivado's collateral step generated.
    cp "$C/include/common/"{bsg_argparse,bsg_printing,bsg_tag_bitbang,bsg_zynq_pl_base,bsg_zynq_pl_hardware,zynq_headers}.h "$STAGE/include/"
    cp "$I/bsg_replicant/libraries/"bsg_manycore_{bits,epa,errno,features,packet,request_packet,response_packet}.h "$STAGE/include/"
    cp "$VIV/bsg_manycore_machine.h" "$VIV/${APP}_bd_1.map" "$STAGE/"
    mv "$STAGE/bsg_manycore_machine.h" "$STAGE/include/"
    sed -n 's/^DEFINES += //p' "$EX/Makefile.design" | tr '\n' ' ' > "$STAGE/design.defines"
    cp "$REPO/board/kv260/Makefile" "$STAGE/"
}

do_firmware() {
    [[ -f "$FW/$FWN.bit.bin" ]] || do_package
    scp -q "$FW/$FWN.bit.bin" "$FW/$FWN.dtbo" "$FW/shell.json" "$BOARD:/tmp/"
    ssh "$BOARD" "set -e
        sudo mkdir -p /lib/firmware/xilinx/$FWN
        sudo mv /tmp/$FWN.bit.bin /tmp/$FWN.dtbo /tmp/shell.json /lib/firmware/xilinx/$FWN/"
}

do_install() {
    do_firmware
    # Only hammerblade has BlackParrot's control program; the other designs
    # are run from the ARM (scripts/hb-arm.sh).
    [[ "$APP" == hammerblade ]] || return 0
    do_stage
    ssh "$BOARD" "mkdir -p $REMOTE_DIR"
    rsync -a --delete "$STAGE/" "$BOARD:${REMOTE_DIR#\~/}/"
    ssh "$BOARD" "cd $REMOTE_DIR && make -s control-program && ls -l control-program"
}

do_load() {
    ssh "$BOARD" "set -e
        if [ ! -e /dev/udmabuf0 ]; then
            sudo insmod ~/hb/udmabuf/u-dma-buf.ko udmabuf0=$UDMABUF_BYTES
        fi
        printf 'udmabuf0 phys_addr=%s size=%s\n' \$(cat /sys/class/u-dma-buf/udmabuf0/phys_addr) \$(cat /sys/class/u-dma-buf/udmabuf0/size)
        sudo xmutil unloadapp >/dev/null 2>&1 || true
        sudo xmutil loadapp $FWN
        sudo xmutil listapps | grep -w $FWN"
}

do_run() {
    local MC="${1:-hello}" BP="${2:-hello_world}" TX="${3:-1}" TY="${4:-1}"
    local nbf="$MC.$BP.nbf"
    local LOG="$REPO/logs/hb-board-$MC.$BP.${TX}x${TY}-$(date +%Y%m%d-%H%M%S).log"
    mkdir -p "$REPO/logs"
    # Same collateral flow as hb-sim.sh (skip_zeros=0), built in the
    # verilator directory, which has the NBF rules (Makefile.collateral).
    # The BlackParrot program (a koibl program's host side, or tests/BP/bp,
    # which needs the tile ELF's koibl_mbox) is built after the tile program
    # and found through ZP_RISCV_DIR.
    (cd "$EX/verilator" && rm -f ./*.nbf combined.riscv ./*.riscv32 ./*.riscv64 ./*.rv64o &&
        hb_prebuild_mc "$MC" "$TX" "$TY" "$EX/verilator" &&
        bpdir="$(hb_prebuild_bp "$BP" "$MC" "$REPO/build/bp")" &&
        make -s "$nbf" NBF_FILE="$nbf" bsg_tiles_X="$TX" bsg_tiles_Y="$TY" skip_zeros=0 \
            ${bpdir:+ZP_RISCV_DIR="$bpdir"}) >/dev/null
    scp -q "$EX/verilator/$nbf" "$BOARD:${REMOTE_DIR#\~/}/"
    # BlackParrot's caches keep their contents across ps.cpp's reset: with
    # the bitstream left loaded, BlackParrot runs the previous run's program
    # (seen in M1 P6), and so do the tiles, through the manycore's caches
    # (bringup.md B18). Reload the bitstream whenever the NBF (both programs)
    # changes, and after a failed run. The board remembers the last NBF's
    # checksum.
    # Other projects share the board and load their own apps (pico-f8,
    # allo-explore): the PL may not hold hammerblade at all. The active app
    # is the one whose slot->handle column reads 0->N.
    local bpsum active
    bpsum="$(md5sum < "$EX/verilator/$nbf" | cut -d' ' -f1)"
    active="$(ssh "$BOARD" "sudo xmutil listapps" | awk '$NF ~ /^0->/ { print $1 }')"
    if [[ "$active" != "$APP" ]]; then
        echo "== the PL holds '${active:-nothing}', not $APP: loading $APP"
        do_load >/dev/null
        ssh "$BOARD" "echo $bpsum > ~/hb/last_bp.md5"
    elif [[ "$(ssh "$BOARD" "cat ~/hb/last_bp.md5 2>/dev/null")" != "$bpsum" ]]; then
        echo "== NBF changed: reloading the bitstream"
        do_load >/dev/null
        ssh "$BOARD" "echo $bpsum > ~/hb/last_bp.md5"
    fi
    echo "== $nbf (${TX}x${TY}) on $BOARD, log $LOG"
    local start rc
    start=$(date +%s.%N)
    set +e
    ssh "$BOARD" "cd $REMOTE_DIR && sudo timeout $HB_TIMEOUT ./control-program +c_args=$nbf" 2>&1 | tee "$LOG"
    rc=${PIPESTATUS[0]}
    set -e
    echo "== rc=$rc, $(printf '%.2f' "$(echo "$(date +%s.%N) - $start" | bc)")s wall" | tee -a "$LOG"
    [[ $rc -eq 0 ]] || ssh "$BOARD" "rm -f ~/hb/last_bp.md5"
    [[ $rc -eq 0 ]] && grep -q "BSG PASS" "$LOG"
}

cmd="${1:-}"; shift || true
case "$cmd" in
    package) do_package ;;
    firmware) do_firmware ;;
    stage)   do_stage ;;
    install) do_install ;;
    load)    do_load ;;
    run)     do_run "$@" ;;
    all)     do_package; do_install; do_load; do_run "$@" ;;
    *) sed -n '2,22p' "$0" | sed 's/^# \{0,1\}//'; exit 1 ;;
esac
