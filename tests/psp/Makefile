# Test programs for the PSP's part, on a PC (Linux; g++, python3, and pspdev for the vector unit's code). See docs/PSP.md.
#   make                    the four programs, into build/
#   make check              VEC=1 against VEC=0, and a few pictures to look at, into build/
#   make VEC=0              without the vector unit: the integer code the game falls back to
#   make HORNET=../../old O=build-old      the same programs with another version's sources, to compare with
HORNET ?= ../..
VEC ?= 1
O ?= build/$(if $(filter 1,$(VEC)),vec,int)
S := $(HORNET)/src
PSPDEV ?= /usr/local/pspdev

CXXFLAGS := -std=c++20 -O1 -w -no-pie -fno-pie -ffunction-sections -fno-strict-aliasing -DHORNET_PSP=1 -DPSP \
            -DSPE_FAST_WH=1 $(if $(filter 1,$(VEC)),-DHORNET_VEC_C=1) -Ifake -I. -I$(S) -I$(HORNET)/third_party -I$(O)/gen
SRC := $(filter-out %/unported.cpp,$(wildcard $(S)/game/*.cpp)) $(wildcard $(S)/sat/*.cpp) \
       $(S)/gfx/vdp1_list.cpp $(S)/gfx/renderer_psp.cpp $(wildcard $(S)/gfx/rotation.cpp)
OBJ := $(patsubst $(S)/%.cpp,$(O)/%.o,$(SRC)) $(if $(filter 1,$(VEC)),$(O)/vfpu_c.o)
HEADERS := $(wildcard $(S)/game/*.h $(S)/gfx/*.h $(S)/sat/*.h) soft_gu.h fake/pspgu.h

all: $(O)/race $(O)/faces $(O)/lists $(if $(filter ../..,$(HORNET)),$(O)/buttons)

$(O)/%.o: $(S)/%.cpp $(HEADERS) | $(O)/gen/registry.inc
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@
$(O)/%.o: %.cpp $(HEADERS) | $(O)/gen/registry.inc
	$(CXX) $(CXXFLAGS) -c $< -o $@
$(O)/gen/registry.inc:
	@mkdir -p $(O)/gen
	python3 $(HORNET)/tools/port/draft.py gen $(O)/gen

# vfpu.S as C: assembled for the PSP, and read back from the machine code
$(O)/vfpu_c.c: $(S)/game/vfpu.S $(HORNET)/tools/psp/vec2c.py
	@mkdir -p $(O)
	$(PSPDEV)/bin/psp-gcc -c -o $(O)/vfpu.o $<
	PSPDEV=$(PSPDEV) python3 $(HORNET)/tools/psp/vec2c.py $(O)/vfpu.o | sed 's/void dv_\([a-z_]*\)_c(/void dv_\1(/' > $@
$(O)/vfpu_c.o: $(O)/vfpu_c.c
	$(CC) -O2 -fno-pie -c $< -o $@

$(O)/race $(O)/faces $(O)/lists $(O)/buttons: $(O)/%: $(O)/%.o $(OBJ)
	$(CXX) -no-pie -static -Wl,--gc-sections -Wl,--unresolved-symbols=ignore-all -o $@ $^

# The pace control alone, against simulated costs.
build/pace: pace.cpp $(S)/app/pace.h $(S)/app/smooth_time.h
	@mkdir -p build
	$(CXX) -std=c++20 -O1 -Wall -I$(S) -o $@ $<

check: build/pace
	build/pace
	$(MAKE) VEC=1
	$(MAKE) VEC=0
	PSPDEV=$(PSPDEV) python3 check.py build/vec build/int

clean:
	rm -rf build
.PHONY: all check clean
.SECONDARY:
