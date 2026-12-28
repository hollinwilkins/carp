# M1 P6 (docs/planning/milestone1.md): G1 with BlackParrot as host.
# Tile side; BlackParrot's side is bp/main.c.
N_IDS ?= 4096
BENCH_DEFS = -DN_IDS=$(N_IDS) -DCARP_STATS -I$(HB_REPO_ROOT)/tests/g1
OBJECT_FILES = main.o worker.o g1.o g1_run.o
include ../../bench/manycore/common/bench.mk
vpath %.c $(CARP_DIR)/device $(HB_REPO_ROOT)/tests/g1_bp $(HB_REPO_ROOT)/tests/g1
