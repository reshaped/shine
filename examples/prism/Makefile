.PHONY: all clean shine-lib
.DEFAULT_GOAL := all

SHINE ?= ../..
SH4ZAM ?= $(SHINE)/../sh4zam
CROSS ?= sh-elf-
SHINE_PRECISION ?= -m4-single-only
cc := $(CROSS)gcc -ml $(SHINE_PRECISION) -mfsca -mfsrra
prism := build/prism$(SHINE_PRECISION).o
flags := -std=gnu17 -O3 -ffast-math -ffp-contract=fast -ffreestanding -DNDEBUG \
         -fno-strict-aliasing -DSHZ_SH4_DOT_FIPR -ffunction-sections -fdata-sections \
         -I$(SHINE)/include -isystem $(SH4ZAM)/include

all: build/prism.elf
$(SHINE)/build/libshine.a: shine-lib
	$(MAKE) -C $(SHINE) all SH4ZAM="$(abspath $(SH4ZAM))" SHINE_OCRAM=
$(prism): prism.c Makefile
	@mkdir -p $(@D)
	$(cc) $(flags) $(CPPFLAGS) $(CFLAGS) -MD -MP -c $< -o $@
build/prism.elf: $(prism) $(SHINE)/build/libshine.a start.S prism.ld
	$(cc) $(CPPFLAGS) $(LDFLAGS) -nostdlib -Wl,-T,prism.ld,--gc-sections start.S $(filter %.o %.a,$^) -lc -lgcc -o $@

clean:
	$(RM) -r build

-include $(prism:.o=.d)
