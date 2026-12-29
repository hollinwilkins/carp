# M2 P1 (docs/planning/milestone2.md): G1 through the koibl API, split by hand.
# Tile side; BlackParrot's side is bp/main.c.
BENCH_DEFS = -DKOIBL_STATS -I$(HB_REPO_ROOT)/tests/g1
# Link order matters: the worker loop and the stage code must not overlap
# modulo the 4 KB I-cache (M2 P1); cold code (main, koibl_main) goes last.
OBJECT_FILES = koibl_worker.o g1.o koibl_main.o koibl_bridge.o main.o
include ../../bench/manycore/common/bench.mk
vpath %.c $(HB_REPO_ROOT)/tests/g1_api $(HB_REPO_ROOT)/tests/g1
