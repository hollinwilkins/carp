# Shared build for bench/manycore/<name>/ and tests/: a program's Makefile
# sets OBJECT_FILES (main.o plus any of the carp runtime's tile parts,
# carp_worker.o and carp_main.o, built here from carp/carp.c) and
# BENCH_DEFS, then includes this file. Built out of tree with
# bsg_manycore's spmd makefiles; scripts/hb-bench.sh passes
# BSG_MANYCORE_DIR, BSG_MACHINE_PATH, RISCV_BIN_DIR and bsg_tiles_X/Y.
HB_REPO_ROOT := $(abspath $(dir $(lastword $(MAKEFILE_LIST)))/../../..)
CARP_DIR     := $(HB_REPO_ROOT)/carp

bsg_tiles_X ?= 2
bsg_tiles_Y ?= 2
OBJECT_FILES ?= main.o
BENCH_OPT ?= -O2

RISCV_GCC_EXTRA_OPTS = $(BENCH_OPT) $(BENCH_DEFS) \
    -I$(HB_REPO_ROOT)/bench/manycore/common -I$(CARP_DIR)

all: main.riscv

include $(BSG_MANYCORE_DIR)/software/mk/Makefile.master

main.riscv: $(LINK_SCRIPT) $(OBJECT_FILES) $(SPMD_COMMON_OBJECTS) $(BSG_MANYCORE_LIB) crt.o
	$(RISCV_LINK) $(OBJECT_FILES) $(SPMD_COMMON_OBJECTS) -L. "-l:$(BSG_MANYCORE_LIB)" -o $@ $(RISCV_LINK_OPTS)

$(OBJECT_FILES): Makefile $(wildcard $(HB_REPO_ROOT)/bench/manycore/common/*.h) $(CARP_DIR)/carp.h

# carp's tile runtime in three objects (carp.h: CARP_IMPL_WORKER, CARP_IMPL_MAIN,
# CARP_IMPL_BRIDGE: host queues' send and recv, milestone7.md), so a program's
# link order can keep the worker loop and the stages apart in the I-cache.
# The recipe is Makefile.builddefs' %.o rule.
carp_worker.o: $(CARP_DIR)/carp.c
	$(RISCV_GCC) $(RISCV_GCC_OPTS) $(OPT_LEVEL) $(spmd_defs) -DCARP_IMPL_WORKER -c $(INCS) $< -o $@ 2>&1 | tee $*.comp.log
carp_main.o: $(CARP_DIR)/carp.c
	$(RISCV_GCC) $(RISCV_GCC_OPTS) $(OPT_LEVEL) $(spmd_defs) -DCARP_IMPL_MAIN -c $(INCS) $< -o $@ 2>&1 | tee $*.comp.log
carp_bridge.o: $(CARP_DIR)/carp.c
	$(RISCV_GCC) $(RISCV_GCC_OPTS) $(OPT_LEVEL) $(spmd_defs) -DCARP_IMPL_BRIDGE -c $(INCS) $< -o $@ 2>&1 | tee $*.comp.log

include $(BSG_MANYCORE_DIR)/software/mk/Makefile.tail_rules
