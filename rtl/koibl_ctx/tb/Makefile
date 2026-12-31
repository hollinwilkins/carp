# The context unit against its model: make [OPS=...] [SEED=...]
OPS ?= 2000000
SEED ?= 1
run: obj/Vkoibl_ctx_unit
	obj/Vkoibl_ctx_unit $(OPS) $(SEED)
obj/Vkoibl_ctx_unit: ../koibl_ctx_unit.sv tb.cpp
	verilator -Wall -Wno-UNUSEDSIGNAL --cc --exe --build -j 4 -Mdir obj --top-module koibl_ctx_unit \
	  -CFLAGS "-O2" ../koibl_ctx_unit.sv tb.cpp
clean:
	rm -rf obj
.PHONY: run clean
