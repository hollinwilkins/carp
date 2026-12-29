# M1 P5 (docs/planning/milestone1.md, section 4.5): the test graph G1.
N_IDS ?= 4096
BENCH_DEFS = -DN_IDS=$(N_IDS) -DKOIBL_STATS
OBJECT_FILES = main.o koibl_worker.o g1.o g1_run.o
include ../../bench/manycore/common/bench.mk
vpath %.c $(HB_REPO_ROOT)/tests/g1
