# Built out of tree with bsg_manycore's spmd makefiles. Called by
# scripts/hb-sim.sh / hb-board.sh with BSG_MANYCORE_DIR, BSG_MACHINE_PATH,
# bsg_tiles_X/Y set; override N_ITERS for short sim runs.
bsg_tiles_X ?= 2
bsg_tiles_Y ?= 2
N_ITERS ?= 100000

RISCV_GCC_EXTRA_OPTS ?= -O2 -DN_ITERS=$(N_ITERS)
OBJECT_FILES = main.o

all: main.riscv

include $(BSG_MANYCORE_DIR)/software/mk/Makefile.master

main.riscv: $(LINK_SCRIPT) $(OBJECT_FILES) $(SPMD_COMMON_OBJECTS) $(BSG_MANYCORE_LIB) crt.o
	$(RISCV_LINK) $(OBJECT_FILES) $(SPMD_COMMON_OBJECTS) -L. "-l:$(BSG_MANYCORE_LIB)" -o $@ $(RISCV_LINK_OPTS)

main.o: Makefile

include $(BSG_MANYCORE_DIR)/software/mk/Makefile.tail_rules
