# koibl-plugin.so: built against koicc's pinned LLVM 21.1.8 (R10). Like
# koicc's koi-plugin, a MODULE without Clang's libraries: Clang's symbols
# come from the clang that loads it.
LLVM ?= $(HOME)/.cache/koi-deps/llvm-21.1.8
CXX := $(LLVM)/bin/clang++
CXXFLAGS := -shared -fPIC -std=c++17 -O2 -fno-rtti -Wall -Wno-unused-parameter \
    -I$(LLVM)/include $(filter -D%,$(shell $(LLVM)/bin/llvm-config --cxxflags))
OUT ?= ../../build/plugin

$(OUT)/koibl-plugin.so: koibl_plugin.cpp Makefile
	@mkdir -p $(OUT)
	$(CXX) $(CXXFLAGS) -o $@ $<
