# Sourced by hb-sim.sh and hb-board.sh (needs env.sh first).
#
# hb_prebuild_mc PROG TILES_X TILES_Y DESTDIR
#   If bench/manycore/PROG/Makefile or tests/PROG/Makefile exists in this repo,
#   build that program
#   out of tree with bsg_manycore's spmd makefiles and leave it as
#   DESTDIR/PROG.riscv32, so Makefile.collateral's %.riscv32 rule (which only
#   knows software/spmd/PROG) is not used. Extra make variables (e.g.
#   N_ITERS=200) come from $HB_BENCH_ARGS.
hb_prebuild_mc() {
    local prog="$1" tx="$2" ty="$3" dest="$4"
    # A koibl program: tests/PROG/PROG.c (no Makefile) or examples/PROG/PROG.c.
    # koiblcc builds the tile program; hb_prebuild_bp builds BlackParrot's
    # from koiblcc's PROG.koibl.host.c.
    local kdir=""
    if [[ -f "$HB_REPO/tests/$prog/$prog.c" && ! -f "$HB_REPO/tests/$prog/Makefile" ]]; then kdir=tests
    elif [[ -f "$HB_REPO/examples/$prog/$prog.c" ]]; then kdir=examples; fi
    if [[ -n "$kdir" ]]; then
        bsg_tiles_X="$tx" bsg_tiles_Y="$ty" "$HB_REPO/koibl/driver/koiblcc" \
            "$HB_REPO/$kdir/$prog/$prog.c" --no-cpu ${HB_BENCH_ARGS:-} >/dev/null || { echo "koiblcc failed: $prog" >&2; return 1; }
        cp "$HB_REPO/build/koibl/$prog/tile/main.riscv" "$dest/$prog.riscv32"
        echo "== built $kdir/$prog with koiblcc (${tx}x${ty})"
        return 0
    fi
    local dir="$HB_REPO/bench/manycore/$prog"
    [[ -f "$dir/Makefile" ]] || dir="$HB_REPO/tests/$prog"
    [[ -f "$dir/Makefile" ]] || return 0
    local machine=pod_X1Y1_mesh_X2Y2_hbm_one_pseudo_channel
    local imp="$ZP_DIR/import"
    # shellcheck disable=SC2086
    rm -f "$dir"/*.o "$dir"/*.a "$dir"/main.riscv   # no reliable clean target
    IGNORE_CADENV=1 make -s -C "$dir" main.riscv \
        RISCV_BIN_DIR="$ZP_DIR/install/bin" \
        BSG_MANYCORE_DIR="$imp/bsg_manycore" \
        BSG_MACHINE="$machine" \
        BSG_MACHINE_PATH="$imp/bsg_replicant/machines/$machine" \
        bsg_tiles_X="$tx" bsg_tiles_Y="$ty" ${HB_BENCH_ARGS:-} 2>&1 \
        | grep -v "paths.mk" || true
    [[ -f "$dir/main.riscv" ]] || { echo "bench build failed: $dir" >&2; return 1; }
    cp "$dir/main.riscv" "$dest/$prog.riscv32"
    echo "== built ${dir#$HB_REPO/} (${tx}x${ty}${HB_BENCH_ARGS:+, $HB_BENCH_ARGS})"
}

# hb_prebuild_bp BP_PROG MC_PROG OUTDIR
#   If tests/BP_PROG/bp/main.c exists, build it for BlackParrot as
#   OUTDIR/BP_PROG.riscv and print OUTDIR (pass it to Makefile.collateral as
#   ZP_RISCV_DIR, where %.riscv64 finds BP programs). A koibl program
#   (koiblcc built MC_PROG == BP_PROG) is its PROG.koibl.host.c with
#   koibl.c, built with BlackParrot's toolchain and HB_BENCH_ARGS' -D, -I,
#   -f and -O options; the tiles' mailbox is at KOIBL_MBOX_ADDR. For a
#   hand-written tests/BP_PROG/bp, the tile program's koibl_mbox address
#   (from MC_PROG's ELF) goes into OUTDIR/BP_PROG/mbox.h.
#   Prints nothing for an upstream BP program (e.g. hello_world).
hb_prebuild_bp() {
    local bp="$1" mc="$2" out="$3"
    local bin="$ZP_DIR/install/bin"
    local host="$HB_REPO/build/koibl/$bp/$bp.koibl.host.c"
    if [[ -f "$host" && "$bp" == "$mc" ]]; then
        local args=() a src
        for a in ${HB_BENCH_ARGS:-}; do [[ "$a" == -[DIfO]* ]] && args+=("$a"); done
        src="$HB_REPO/examples/$bp"; [[ -f "$src/$bp.c" ]] || src="$HB_REPO/tests/$bp"
        mkdir -p "$out"; rm -f "$out/$bp.riscv"
        "$bin/riscv64-unknown-elf-gcc" -O2 -march=rv64gc -mabi=lp64d \
            -fno-fast-math -ffp-contract=off -fno-math-errno ${args[@]+"${args[@]}"} \
            --specs=dramfs.specs --specs=perch.specs -ffunction-sections -Wl,--gc-sections \
            -I"$src" -I"$HB_REPO/koibl" -o "$out/$bp.riscv" "$host" "$HB_REPO/koibl/koibl.c" -lm 2>&1 |
            grep -v "RWX permissions" >&2 || true
        [[ -f "$out/$bp.riscv" ]] || { echo "bp build failed: $host" >&2; return 1; }
        echo "$out"
        return 0
    fi
    local src="$HB_REPO/tests/$bp/bp"
    [[ -f "$src/main.c" ]] || return 0
    local elf="$HB_REPO/tests/$mc/main.riscv"
    [[ -f "$elf" ]] || elf="$HB_REPO/bench/manycore/$mc/main.riscv"
    mkdir -p "$out/$bp"
    "$bin/riscv64-unknown-elf-nm" "$elf" |
        awk '$3 == "koibl_mbox" { printf "#define KOIBL_MBOX 0x%sU\n", $1; f = 1 }
             END { if (!f) print "#error koibl_mbox not in the tile program" }' > "$out/$bp/mbox.h"
    # bp/flags: extra compiler flags for this program ($HB_REPO is expanded).
    # koibl.c's BlackParrot side finds the mailbox at KOIBL_MBOX_ADDR, 0x10 in
    # koiblcc's builds; a bench.mk build puts it elsewhere.
    local flags="-DKOIBL_MBOX_ADDR=$(awk '{ print $3 }' "$out/$bp/mbox.h")"
    [[ -f "$src/flags" ]] && flags+=" $(eval echo "$(cat "$src/flags")")"
    rm -f "$out/$bp.riscv"
    # shellcheck disable=SC2086
    "$bin/riscv64-unknown-elf-gcc" -O2 -march=rv64gc -mabi=lp64d \
        --specs=dramfs.specs --specs=perch.specs -ffunction-sections -Wl,--gc-sections \
        -I"$out/$bp" -I"$HB_REPO/koibl" -I"$src" $flags \
        -o "$out/$bp.riscv" "$src"/*.c "$HB_REPO"/koibl/koibl.c 2>&1 | grep -v "RWX permissions" >&2 || true
    [[ -f "$out/$bp.riscv" ]] || { echo "bp build failed: $src" >&2; return 1; }
    echo "$out"
}
