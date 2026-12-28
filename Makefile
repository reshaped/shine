# SH4ZAM is the only target dependency. Override CROSS for a local toolchain.
CROSS ?= sh-elf-
HOSTCC ?= cc
PYTHON ?= python3
SH4ZAM ?= ../sh4zam
out := build$(if $(filter 1,$(SHINE_OCRAM)),/ocram)
# Some SH4ZAM 0.11.0 headers lack the combined matrix load.
shz := $(SH4ZAM)/include/sh4zam
ifeq (,$(shell grep -E 'void[[:space:]]+shz_xmtrx_load_add_4x4' "$(shz)/shz_xmtrx.h" 2>/dev/null))
matrix_load_flag := -DSHINE_SPLIT_MATRIX_LOAD
endif
flags := -std=gnu17 -ml -m4-single-only -mfsca -mfsrra -O3 -ffast-math \
         -ffp-contract=fast -ffreestanding -fno-strict-aliasing -DNDEBUG -DSHZ_SH4_DOT_FIPR \
         -ffunction-sections -fdata-sections -Iinclude -isystem $(SH4ZAM)/include $(matrix_load_flag)
ifeq ($(SHINE_OCRAM),1)
flags += -DSHINE_OCRAM
endif

.PHONY: all core pvr check clean
all: $(out)/libshine.a
core: $(out)/libshine_core.a
pvr: core $(out)/libshine_pvr.a

shz_tests := stream points stream_clip tick world runtime
host_bins := $(addprefix build/tests/,tiles $(shz_tests))
hw_bins := build/tests/hw_dc build/tests/hw_dc_arena
check: $(host_bins) $(hw_bins)
	./build/tests/tiles
	./build/tests/hw_dc
	./build/tests/hw_dc_arena
	./build/tests/stream
	./build/tests/points
	./build/tests/stream_clip
	./build/tests/tick
	$(PYTHON) tests/bake.py build/tests/world build/tests/runtime

build/tests/tiles: include/shine/pvr/tiles.h
$(hw_bins): tests/hw_dc.c src/pvr/hw_dc.c
build/tests/hw_dc_arena: arena_flag := -USHINE_HW_TEXTURE_BYTES '-DSHINE_HW_TEXTURE_BYTES=5u << 20'
build/tests/stream: src/pvr/stream.c src/pvr/stream_send.h $(SH4ZAM)/source/sw/shz_xmtrx_sw.c
build/tests/points: src/pvr/points.c src/pvr/stream.c src/pvr/stream_send.h \
                    $(SH4ZAM)/source/sw/shz_xmtrx_sw.c
build/tests/stream_clip: src/pvr/stream_clip.c src/pvr/stream.c src/pvr/points.c \
                         src/pvr/stream_send.h $(SH4ZAM)/source/sw/shz_xmtrx_sw.c
build/tests/tick: src/pvr/tick.c src/pvr/stream.c src/pvr/stream_clip.c src/pvr/points.c \
                  src/pvr/stream_send.h $(SH4ZAM)/source/sw/shz_xmtrx_sw.c
build/tests/world: src/core/world.c src/pvr/world.c src/pvr/world_cull.h src/pvr/world_stream.h \
                   $(SH4ZAM)/source/sw/shz_xmtrx_sw.c
build/tests/runtime: $(wildcard src/core/*.c src/pvr/*.c src/pvr/*.h) \
                     $(SH4ZAM)/source/sw/shz_matrix_sw.c $(SH4ZAM)/source/sw/shz_xmtrx_sw.c
$(hw_bins) $(addprefix build/tests/,$(shz_tests)): \
    $(wildcard include/*.h include/shine/*.h include/shine/pvr/*.h)
# The host tests compile SH4ZAM's inline implementations into each executable.
$(addprefix build/tests/,$(shz_tests)): $(wildcard $(shz)/*.h $(shz)/inline/*.h $(shz)/inline/*/*.h)
$(host_bins): build/tests/%: tests/%.c
$(host_bins) $(hw_bins): Makefile
	@mkdir -p $(@D)
	$(HOSTCC) -std=gnu17 -O3 -ffast-math -fno-strict-aliasing -Wall -Wextra -Werror \
	    -Iinclude -isystem $(SH4ZAM)/include $(matrix_load_flag) $(HOSTCFLAGS) $(arena_flag) $(filter %.c,$^) -lm -o $@

objects = $(patsubst src/%.c,$(out)/%.o,$(wildcard src/$(1)/*.c)) \
          $(patsubst src/%.S,$(out)/%.S.o,$(wildcard src/$(1)/*.S))
$(out)/libshine_core.a: $(call objects,core)
$(out)/libshine_pvr.a: $(call objects,pvr)
$(out)/libshine.a: $(call objects,core) $(call objects,pvr)

# When a source disappears, none of the remaining objects need be newer
# than the archive. Compare members in order, including repeated basenames.
.PHONY: check-members
$(out)/%.a: check-members
	@if test -f $@ && test -z "$(filter %.o,$?)" && \
	    test "$$($(CROSS)ar t $@)" = "$$(printf '%s\n' $(notdir $(filter %.o,$^)))"; then \
	    exit 0; \
	fi; \
	$(RM) $@ && $(CROSS)ar rcs $@ $(filter %.o,$^)

$(out)/%.o: src/%.c Makefile
	@mkdir -p $(@D)
	$(CROSS)gcc $(flags) $(CPPFLAGS) $(CFLAGS) -MD -MP -c $< -o $@

$(out)/%.S.o: src/%.S Makefile
	@mkdir -p $(@D)
	$(CROSS)gcc -ml -m4-single-only $(CPPFLAGS) -c $< -o $@

clean:
	$(RM) -r build

-include $(wildcard $(out)/*/*.d)
