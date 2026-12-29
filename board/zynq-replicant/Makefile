# Builds a koibl program's cuda-lite host for the ARM, ON THE BOARD (aarch64
# gcc/g++), with bsg_replicant's runtime over the zynq platform
# (docs/planning/milestone9.md 4.1). scripts/hb-board.sh stages:
#   replicant/        bsg_replicant's libraries/ (build/replicant's patched clone)
#   platform/         this directory
#   zp/               zynq-parrot's host headers, board/<board>/include, and the
#                     design's ps.hpp
#   design.defines    the design's DEFINES += lines (Makefile.design)
#   design.map        -D<port>_ADDR_BASE=... from Vivado's handoff
#   prog/NAME/        the program's host objects and kernel.riscv
# The runtime is built once into lib/ (make lib) and reused by programs.

CC  ?= gcc
CXX ?= g++
R   := replicant
DESIGN_DEFINES := $(addprefix -D,$(shell cat design.defines))
MAP_DEFINES    := $(shell cat design.map)
ifeq ($(findstring HP1_ADDR_BASE,$(MAP_DEFINES)),)
MAP_DEFINES += -DHP1_ADDR_BASE=0
endif
INC := -Iplatform -I$(R) -I$(R)/xcl -I$(R)/features/dma -I$(R)/features/profiler -I$(R)/features/tracer
COMMON := -O2 -fPIC -D_GNU_SOURCE -D_BSD_SOURCE -D_DEFAULT_SOURCE $(INC)
LIB_C   := bsg_manycore_config_id_to_string.c bsg_manycore_memsys.c bsg_manycore_regression.c
LIB_CXX := bsg_manycore.cpp bsg_manycore_epa.cpp bsg_manycore_bits.cpp bsg_manycore_config.cpp \
    bsg_manycore_cuda.cpp bsg_manycore_elf.cpp bsg_manycore_eva.cpp bsg_manycore_loader.cpp \
    bsg_manycore_memory_manager.cpp bsg_manycore_origin_eva_map.cpp bsg_manycore_print_int_responder.cpp \
    bsg_manycore_printing.cpp bsg_manycore_request_packet_id.cpp bsg_manycore_responder.cpp \
    bsg_manycore_tile.cpp bsg_manycore_uart_responder.cpp bsg_manycore_trace_responder.cpp \
    bsg_manycore_vcache.cpp features/dma/noimpl/bsg_manycore_dma.cpp \
    features/profiler/noimpl/bsg_manycore_profiler.cpp features/tracer/noimpl/bsg_manycore_tracer.cpp
LIB_OBJ := $(addprefix lib/,$(LIB_C:.c=.o) $(LIB_CXX:.cpp=.o)) lib/zynq_platform.o

lib/%.o: $(R)/%.c
	@mkdir -p $(dir $@)
	$(CC) -std=gnu11 $(COMMON) -c $< -o $@
lib/%.o: $(R)/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) -std=c++14 $(COMMON) -c $< -o $@
lib/zynq_platform.o: platform/bsg_manycore_platform.cpp design.defines design.map
	@mkdir -p lib
	$(CXX) -std=c++14 $(COMMON) $(DESIGN_DEFINES) $(MAP_DEFINES) -DZP_PS_HPP='"ps.hpp"' -Izp/board -Izp -c $< -o $@
lib/libkoibl_hb.a: $(LIB_OBJ)
	ar rcs $@ $^
lib: lib/libkoibl_hb.a

# make prog/NAME: link prog/NAME/*.o (the program's cuda-lite host, compiled
# on the workstation with aarch64-linux-gnu-gcc by scripts/hb-board.sh) with
# the runtime.
prog/%: lib/libkoibl_hb.a FORCE
	$(CXX) prog/$*/*.o lib/libkoibl_hb.a -o prog/$*/$* -lm -lpthread
FORCE:

.PHONY: lib FORCE
