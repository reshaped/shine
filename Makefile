# SH4ZAM is the only target dependency. Override CROSS for a local toolchain.
CROSS ?= sh-elf-
HOSTCC ?= cc
PYTHON ?= python3
SH4ZAM ?= ../sh4zam
out := build$(if $(filter 1,$(SHINE_OCRAM)),/ocram)
flags := -std=gnu17 -ml -m4-single-only -mfsca -mfsrra -O3 -ffast-math \
         -ffp-contract=fast -ffreestanding -fno-strict-aliasing -DNDEBUG -DSHZ_SH4_DOT_FIPR \
         -ffunction-sections -fdata-sections -Iinclude -isystem $(SH4ZAM)/include
ifeq ($(SHINE_OCRAM),1)
flags += -DSHINE_OCRAM
endif

.PHONY: all core pvr check clean
all: $(out)/libshine.a
core: $(out)/libshine_core.a
pvr: core $(out)/libshine_pvr.a

host_tests := tiles hw_dc stream points stream_clip tick world runtime
check: $(addprefix build/tests/,$(host_tests))
	./build/tests/tiles
	./build/tests/hw_dc
	./build/tests/stream
	./build/tests/points
	./build/tests/stream_clip
	./build/tests/tick
	$(PYTHON) tests/bake.py build/tests/world build/tests/runtime

build/tests/tiles: include/shine/pvr/tiles.h
build/tests/hw_dc: src/pvr/hw_dc.c include/shine/dc_hw.h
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
build/tests/stream build/tests/points build/tests/stream_clip build/tests/tick build/tests/world \
build/tests/runtime: $(wildcard include/*.h include/shine/*.h include/shine/pvr/*.h)
build/tests/%: tests/%.c Makefile
	@mkdir -p $(@D)
	$(HOSTCC) -std=gnu17 -O3 -ffast-math -fno-strict-aliasing -Wall -Wextra -Werror \
	    -Iinclude -isystem $(SH4ZAM)/include $(HOSTCFLAGS) $(filter %.c,$^) -lm -o $@

objects = $(patsubst src/%.c,$(out)/%.o,$(wildcard src/$(1)/*.c)) \
          $(patsubst src/%.S,$(out)/%.S.o,$(wildcard src/$(1)/*.S))
$(out)/libshine_core.a: $(call objects,core)
$(out)/libshine_pvr.a: $(call objects,pvr)
$(out)/libshine.a: $(call objects,core) $(call objects,pvr)
$(out)/%.a:
	$(RM) $@
	$(CROSS)ar rcs $@ $^

$(out)/%.o: src/%.c Makefile
	@mkdir -p $(@D)
	$(CROSS)gcc $(flags) $(CPPFLAGS) $(CFLAGS) -MD -MP -c $< -o $@

$(out)/%.S.o: src/%.S Makefile
	@mkdir -p $(@D)
	$(CROSS)gcc -ml -m4-single-only $(CPPFLAGS) -c $< -o $@

clean:
	$(RM) -r build

-include $(wildcard $(out)/*/*.d)
