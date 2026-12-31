#!/bin/sh
# Lint koibl_tile and the hetero socket copy with the manycore's own file list
# (milestone15.md H2). Extra arguments go to verilator.
cd "$(dirname "$0")"
R=$(cd ../.. && pwd)
L=$(mktemp)
cat > $L <<MK
BSG_MANYCORE_DIR := $R/zynq-parrot/import/bsg_manycore
BASEJUMP_STL_DIR := $R/zynq-parrot/import/basejump_stl
include \$(BSG_MANYCORE_DIR)/machines/arch_filelist.mk
all: ; @echo \$(addprefix -I,\$(VINCLUDES)) \$(VHEADERS) \$(filter-out %/bsg_manycore_hetero_socket.sv,\$(VSOURCES))
MK
F=$(make -s -f $L all); rm -f $L
exec verilator --lint-only -Wall -Wno-fatal -Wno-DECLFILENAME -Wno-UNUSEDSIGNAL -Wno-UNUSEDPARAM -Wno-PINCONNECTEMPTY \
  --top-module koibl_lint_top $F bsg_manycore_hetero_socket.sv koibl_sched_c.sv koibl_tile.sv tb/lint_top.sv "$@"
