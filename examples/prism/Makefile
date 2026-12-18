.PHONY: all clean shine-lib
.DEFAULT_GOAL := all

include $(KOS_BASE)/Makefile.rules
SHINE ?= ../..
SH4ZAM ?= $(abspath $(SHINE)/../sh4zam)
SH4ZAM_LIB ?= -lsh4zam
flags := -std=gnu17 -O3 -ffast-math -ffp-contract=fast -fno-strict-aliasing \
         -I$(SHINE)/include -isystem $(SH4ZAM)/include
out := $(SHINE)/build
dest := build
ifeq ($(SHINE_OCRAM),1)
flags += -DSHINE_OCRAM
out := $(out)/ocram
dest := $(dest)/ocram
endif

all: $(dest)/prism.elf
$(out)/libshine.a: shine-lib
	$(MAKE) -C $(SHINE) all SHINE_OCRAM=$(SHINE_OCRAM) SH4ZAM="$(SH4ZAM)"
$(dest)/prism.o: prism.c Makefile
	@mkdir -p $(@D)
	kos-cc $(flags) -MD -MP -c $< -o $@
$(dest)/prism.elf: $(dest)/prism.o $(out)/libshine.a
	kos-cc $(flags) $^ $(SH4ZAM_LIB) -lm -o $@

clean:
	$(RM) -r build

-include $(dest)/prism.d
