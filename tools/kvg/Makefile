# kvg-tool (x86, koicc) and kvg_dev_gen.h. Run from the repo: make -C tools/kvg
REPO := $(abspath ../..)
KOIVG := $(REPO)/dependencies/koivg
OUT := $(REPO)/build/kvg
KOICC ?= $(HOME)/.t3/projects/koicc/build/bin/koicc
CFLAGS := -O2 -g -I$(KOIVG) -I$(KOIVG)/dependencies/kb -Wno-unused-function -fno-fast-math -ffp-contract=off \
  -fno-builtin-sinf -fno-builtin-cosf -fno-builtin-atanf -fno-builtin-atan2f \
  -fno-builtin-powf -fno-builtin-asinf -fno-builtin-acosf

all: $(OUT)/kvg-tool $(KOIVG)/kvg_dev_gen.h

$(OUT)/kb.o: kb.c
	@mkdir -p $(OUT)
	cc -O2 -c -I$(KOIVG)/dependencies/kb $< -o $@

$(OUT)/kvg_tool.o: kvg_tool.c $(KOIVG)/koivg.h $(REPO)/tests/kvg/kvg_scene.h $(REPO)/tests/kvg/png.h
	@mkdir -p $(OUT)
	$(KOICC) $(CFLAGS) -c $< -o $@

# kvgm.o defines sinf & co. from kvg_math.h, so the reference links them
# instead of glibc's and matches the device bit for bit.
$(OUT)/kvgm.o: kvgm.c $(KOIVG)/kvg_math.h
	@mkdir -p $(OUT)
	cc -O2 -fno-fast-math -ffp-contract=off -I$(KOIVG) -c $< -o $@

$(OUT)/kvg-tool: $(OUT)/kvg_tool.o $(OUT)/kb.o $(OUT)/kvgm.o
	$(KOICC) $^ -o $@ -lm

$(KOIVG)/kvg_dev_gen.h: extract.py extract.roots extract.skip $(KOIVG)/koivg.h
	python3 extract.py $(KOIVG)/koivg.h $@ $$(cat extract.roots)

$(KOIVG)/kvg_math.h: mkmath.py
	python3 mkmath.py $(REPO)/zynq-parrot/import/black-parrot-sdk/riscv-gnu-toolchain/newlib/newlib/libm $@

.PHONY: all
