# Shine needs only SH4ZAM's headers. Set CROSS to your toolchain's prefix.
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
# Match the program's SH-4 float ABI.
SHINE_PRECISION ?= -m4-single-only
flags := -std=gnu17 -ml $(SHINE_PRECISION) -mfsca -mfsrra -O3 -ffast-math \
         -ffp-contract=fast -ffreestanding -fno-strict-aliasing -DNDEBUG -DSHZ_SH4_DOT_FIPR \
         -ffunction-sections -fdata-sections -Iinclude -isystem $(SH4ZAM)/include $(matrix_load_flag)
ifeq ($(SHINE_OCRAM),1)
flags += -DSHINE_OCRAM
endif

.PHONY: all core pvr check clean
all: $(out)/libshine.a
core: $(out)/libshine_core.a
pvr: core $(out)/libshine_pvr.a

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
# Test the driver again with the texture area one step larger. It rebuilds
# whenever hw_dc does.
build/tests/hw_dc_arena: build/tests/hw_dc
	$(host_cc) -USHINE_HW_TEXTURE_BYTES -DSHINE_HW_TEXTURE_BYTES=0x00400100u \
	    tests/hw_dc.c src/pvr/hw_dc.c -lm -o $@

# Include the ABI in member names so switching back to older objects also
# rebuilds the archive.
objects = $(patsubst src/%.c,$(out)/%$(SHINE_PRECISION).o,$(wildcard src/$(1)/*.c)) \
          $(patsubst src/%.S,$(out)/%.S$(SHINE_PRECISION).o,$(wildcard src/$(1)/*.S))
$(out)/libshine_core.a: $(call objects,core)
$(out)/libshine_pvr.a: $(call objects,pvr)
$(out)/libshine.a: $(call objects,core) $(call objects,pvr)

# After a source is deleted, no object is newer than the archive, so compare its
# members with the list.
.PHONY: check-members
$(out)/%.a: check-members
	@if test -f $@ && test -z "$(filter %.o,$?)" && \
	    test "$$($(CROSS)ar t $@)" = "$$(printf '%s\n' $(notdir $(filter %.o,$^)))"; then \
	    exit 0; \
	fi; \
	$(RM) $@ && $(CROSS)ar rcs $@ $(filter %.o,$^)

$(out)/%$(SHINE_PRECISION).o: src/%.c Makefile
	@mkdir -p $(@D)
	$(CROSS)gcc $(flags) $(CPPFLAGS) $(CFLAGS) -MD -MP -c $< -o $@

$(out)/%.S$(SHINE_PRECISION).o: src/%.S Makefile
	@mkdir -p $(@D)
	$(CROSS)gcc -ml $(SHINE_PRECISION) $(CPPFLAGS) -c $< -o $@

clean:
	$(RM) -r build

-include $(wildcard $(out)/*/*$(SHINE_PRECISION).d build/tests/*.d build/tests/lib/*/*.d)
