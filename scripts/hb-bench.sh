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
