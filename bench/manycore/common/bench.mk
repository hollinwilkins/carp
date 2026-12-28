# Shared build for bench/manycore/<name>/ and tests/: a program's Makefile
# sets OBJECT_FILES (main.o plus any carp runtime objects, found through
# vpath) and BENCH_DEFS, then includes this file. Built out of tree with
# bsg_manycore's spmd makefiles; scripts/hb-bench.sh passes
# BSG_MANYCORE_DIR, BSG_MACHINE_PATH, RISCV_BIN_DIR and bsg_tiles_X/Y.
HB_REPO_ROOT := $(abspath $(dir $(lastword $(MAKEFILE_LIST)))/../../..)
CARP_DIR     := $(HB_REPO_ROOT)/carp

bsg_tiles_X ?= 2
bsg_tiles_Y ?= 2
OBJECT_FILES ?= main.o
BENCH_OPT ?= -O2

RISCV_GCC_EXTRA_OPTS = $(BENCH_OPT) $(BENCH_DEFS) \
    -I$(HB_REPO_ROOT)/bench/manycore/common -I$(CARP_DIR)/include -I$(CARP_DIR)/device

vpath %.c $(CARP_DIR)/device

all: main.riscv

include $(BSG_MANYCORE_DIR)/software/mk/Makefile.master

main.riscv: $(LINK_SCRIPT) $(OBJECT_FILES) $(SPMD_COMMON_OBJECTS) $(BSG_MANYCORE_LIB) crt.o
	$(RISCV_LINK) $(OBJECT_FILES) $(SPMD_COMMON_OBJECTS) -L. "-l:$(BSG_MANYCORE_LIB)" -o $@ $(RISCV_LINK_OPTS)

$(OBJECT_FILES): Makefile $(wildcard $(HB_REPO_ROOT)/bench/manycore/common/*.h $(CARP_DIR)/include/*.h $(CARP_DIR)/device/*.h)

include $(BSG_MANYCORE_DIR)/software/mk/Makefile.tail_rules
