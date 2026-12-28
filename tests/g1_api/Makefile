# M2 P1 (docs/planning/milestone2.md): G1 through the carp API, split by hand.
# Tile side; BlackParrot's side is bp/main.c.
BENCH_DEFS = -DCARP_STATS -I$(HB_REPO_ROOT)/tests/g1
# Link order matters: the worker loop and the stage code must not overlap
# modulo the 4 KB I-cache (M2 P1); cold code (main, carp_main) goes last.
OBJECT_FILES = worker.o g1.o carp_main.o main.o
include ../../bench/manycore/common/bench.mk
vpath %.c $(CARP_DIR)/device $(HB_REPO_ROOT)/tests/g1_api $(HB_REPO_ROOT)/tests/g1
