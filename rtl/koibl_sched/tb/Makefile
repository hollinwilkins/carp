# The scheduler unit against its C model (milestone15.md H1):
#   make            stages 64, 10^6 random ops
#   make STAGES=512 OPS=200000
#   make runc TILES=2       design C (koibl_sched_c), 10^6 operations over 2 units
STAGES ?= 64
OPS ?= 1000000
SEED ?= 1
ROOT := $(abspath ../../..)
OBJ := obj_$(STAGES)

run: $(OBJ)/Vkoibl_sched_unit
	$(OBJ)/Vkoibl_sched_unit $(OPS) $(SEED)

# the model is C (koibl.h isn't C++): built apart, linked in
$(OBJ)/model.o: model.c $(ROOT)/koibl/koibl.h
	mkdir -p $(OBJ)
	cc -O2 -std=gnu11 -I$(ROOT)/koibl -c model.c -o $@

$(OBJ)/Vkoibl_sched_unit: ../koibl_sched_unit.sv tb.cpp $(OBJ)/model.o
	verilator -Wall --cc --exe --build -j 4 -Mdir $(OBJ) -Gstages_p=$(STAGES) \
	  -CFLAGS "-O2 -DSTAGES=$(STAGES)" -LDFLAGS "$(abspath $(OBJ)/model.o) -lpthread" \
	  ../koibl_sched_unit.sv tb.cpp

# design C: TILES units sharing one memory
TILES ?= 4
OBJC := objc_$(TILES)
runc: $(OBJC)/Vkoibl_sched_c
	$(OBJC)/Vkoibl_sched_c $(OPS) $(SEED)

$(OBJC)/Vkoibl_sched_c: ../koibl_sched_c.sv tb_c.cpp
	verilator -Wall --cc --exe --build -j 4 -Mdir $(OBJC) --top-module koibl_sched_c \
	  -CFLAGS "-O2 -DTILES=$(TILES)" ../koibl_sched_c.sv tb_c.cpp

clean:
	rm -rf obj_*
.PHONY: run runc clean
