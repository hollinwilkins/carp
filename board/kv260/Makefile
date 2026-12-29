# Builds the hammerblade-example control program ON THE KV260 (aarch64 g++).
# scripts/hb-board.sh stages this file next to:
#   src/      main.cpp ps.cpp ps.hpp          (from zynq-parrot/cosim)
#   include/  bsg_zynq_pl.h (ours, board/kv260/include) + the upstream headers
#   design.defines   the DEFINES += lines of hammerblade-example/Makefile.design
#   hammerblade_bd_1.map   -D<port>_ADDR_BASE=... from Vivado's handoff
#
# This stands in for cosim/mk/Makefile.zynq + Makefile.host, minus pybind11.

CXX ?= g++

DESIGN_DEFINES := $(shell cat design.defines)
# APP=manycore for manycore-example (scripts/hb-board.sh stages its map).
APP ?= hammerblade
MAP_DEFINES    := $(shell cat $(APP)_bd_1.map)

CFLAGS += -O2 -std=c++14
# bsg_replicant's bsg_manycore_features.h requires both (Makefile.host:21)
CFLAGS += -D_BSD_SOURCE -D_DEFAULT_SOURCE
CFLAGS += $(addprefix -D,$(DESIGN_DEFINES))
CFLAGS += $(MAP_DEFINES)
# HP1 is PL-internal (top_0/hp1_axi -> bram_0), so the .map has no PS
# address for it; zynq_headers.h still wants one when HP1_ENABLE is set.
ifeq ($(findstring HP1_ADDR_BASE,$(MAP_DEFINES)),)
CFLAGS += -DHP1_ADDR_BASE=0
endif
CFLAGS += -Iinclude/board -Isrc -Iinclude

control-program: src/main.cpp src/ps.cpp $(wildcard include/*.h include/board/*.h) design.defines $(APP)_bd_1.map
	$(CXX) $(CFLAGS) src/main.cpp src/ps.cpp -o $@ -lpthread

clean:
	rm -f control-program

.PHONY: clean
