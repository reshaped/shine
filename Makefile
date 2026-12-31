# Shine needs only SH4ZAM's headers. Set CROSS to your toolchain's prefix.
CROSS ?= sh-elf-
HOSTCC ?= cc
PYTHON ?= python3
SH4ZAM ?= ../sh4zam
out ?= build
outdir := $(out)$(if $(filter 1,$(SHINE_OCRAM)),/ocram)
# Some SH4ZAM 0.11.0 headers lack the combined matrix load.
shz := $(SH4ZAM)/include/sh4zam
ifeq (,$(shell grep -E 'void[[:space:]]+shz_xmtrx_load_add_4x4' "$(shz)/shz_xmtrx.h" 2>/dev/null))
matrix_load_flag := -DSHINE_SPLIT_MATRIX_LOAD
endif
# Match the program's SH-4 float ABI.
SHINE_PRECISION ?= -m4-single-only
flags := -std=gnu17 -ml $(SHINE_PRECISION) -mfsca -mfsrra -O3 -ffast-math \
         -ffp-contract=fast -ffreestanding -fno-strict-aliasing -DNDEBUG -DSHZ_SH4_DOT_FIPR \
         -ffunction-sections -fdata-sections -Iinclude -isystem $(SH4ZAM)/include $(matrix_load_flag)
ifeq ($(SHINE_OCRAM),1)
flags += -DSHINE_OCRAM
endif

.PHONY: all core pvr check clean
all: $(outdir)/libshine.a
core: $(outdir)/libshine_core.a
pvr: core $(outdir)/libshine_pvr.a

host_tests := $(patsubst %.c,build/%,$(wildcard tests/*.c)) build/tests/hw_dc_arena
asset_tests := build/tests/world build/tests/runtime
check: $(host_tests)
	@for test in $(filter-out $(asset_tests),$^); do echo ./$$test; ./$$test || exit 1; done
	$(PYTHON) tests/bake.py $(asset_tests)

# -MD also tracks SH4ZAM's inline code, which -MMD would skip as system headers.
host_cc = $(HOSTCC) -std=gnu17 -O3 -ffast-math -fno-strict-aliasing -Wall -Wextra -Werror \
          -Iinclude -isystem $(SH4ZAM)/include $(matrix_load_flag) $(HOSTCFLAGS) -MD -MP
host_objects := $(patsubst src/%.c,build/tests/lib/%.o,$(wildcard src/*/*.c)) \
                $(patsubst $(SH4ZAM)/source/%.c,build/tests/lib/%.o,$(wildcard $(SH4ZAM)/source/sw/*.c))
vpath %.c src $(SH4ZAM)/source
build/tests/lib/%.o: %.c Makefile
	@mkdir -p $(@D)
	$(host_cc) -c $< -o $@
# After a source is deleted, only its directory is newer than the archive.
build/tests/libshine.a: $(host_objects) src/core src/pvr $(SH4ZAM)/source/sw
	$(RM) $@ && ar rcs $@ $(host_objects)
build/tests/%: tests/%.c build/tests/libshine.a
	$(host_cc) $< build/tests/libshine.a -lm -o $@
# Test the driver again with the texture area one step larger. Compile each TU
# separately so -MD tracks both tests/hw_dc.c and src/pvr/hw_dc.c.
hw_dc_arena_flags := -USHINE_HW_TEXTURE_BYTES -DSHINE_HW_TEXTURE_BYTES=0x00400100u
build/tests/hw_dc_arena_test.o: tests/hw_dc.c Makefile
	@mkdir -p $(@D)
	$(host_cc) $(hw_dc_arena_flags) -c $< -o $@
build/tests/hw_dc_arena_drv.o: src/pvr/hw_dc.c Makefile
	@mkdir -p $(@D)
	$(host_cc) $(hw_dc_arena_flags) -c $< -o $@
build/tests/hw_dc_arena: build/tests/hw_dc_arena_test.o build/tests/hw_dc_arena_drv.o
	$(host_cc) $^ -lm -o $@

# Include the ABI in member names so switching back to older objects also
# rebuilds the archive.
objects = $(patsubst src/%.c,$(outdir)/%$(SHINE_PRECISION).o,$(wildcard src/$(1)/*.c)) \
          $(patsubst src/%.S,$(outdir)/%.S$(SHINE_PRECISION).o,$(wildcard src/$(1)/*.S))
$(outdir)/libshine_core.a: $(call objects,core)
$(outdir)/libshine_pvr.a: $(call objects,pvr)
$(outdir)/libshine.a: $(call objects,core) $(call objects,pvr)

# After a source is deleted, no object is newer than the archive, so compare its
# members with the list.
.PHONY: check-members
$(outdir)/%.a: check-members
	@if test -f $@ && test -z "$(filter %.o,$?)" && \
	    test "$$($(CROSS)ar t $@)" = "$$(printf '%s\n' $(notdir $(filter %.o,$^)))"; then \
	    exit 0; \
	fi; \
	$(RM) $@ && $(CROSS)ar rcs $@ $(filter %.o,$^)

$(outdir)/%$(SHINE_PRECISION).o: src/%.c Makefile
	@mkdir -p $(@D)
	$(CROSS)gcc $(flags) $(CPPFLAGS) $(CFLAGS) -MD -MP -c $< -o $@

$(outdir)/%.S$(SHINE_PRECISION).o: src/%.S Makefile
	@mkdir -p $(@D)
	$(CROSS)gcc -ml $(SHINE_PRECISION) $(filter -DSHINE_OCRAM,$(flags)) $(CPPFLAGS) -c $< -o $@

clean:
	$(RM) -r build $(out)

-include $(wildcard $(outdir)/*/*$(SHINE_PRECISION).d build/tests/*.d build/tests/lib/*/*.d)
