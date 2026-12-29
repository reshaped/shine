.PHONY: all clean shine-lib
.DEFAULT_GOAL := all

include $(KOS_BASE)/Makefile.rules
SHINE ?= ../..
SH4ZAM ?= $(SHINE)/../sh4zam
flags := -std=gnu17 -O3 -ffast-math -ffp-contract=fast \
         -fno-strict-aliasing -I$(SHINE)/include -isystem $(SH4ZAM)/include

all: build/prism.elf
# Prism never enables operand RAM, so don't let make pass SHINE_OCRAM on.
$(SHINE)/build/libshine.a: shine-lib
	$(MAKE) -C $(SHINE) all SH4ZAM="$(abspath $(SH4ZAM))" SHINE_OCRAM=
build/prism.o: prism.c Makefile
	@mkdir -p $(@D)
	kos-cc $(flags) -MD -MP -c $< -o $@
build/prism.elf: build/prism.o $(SHINE)/build/libshine.a
	kos-cc $^ -o $@

clean:
	$(RM) -r build

-include build/prism.d
