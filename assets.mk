# Set these before the include. SHINE_MESH_FLAGS, SHINE_TEXTURE_FLAGS and
# SHINE_WORLD_FLAGS hold shine-bake options. For one asset, set them on its
# target:
#
#   romdisk/sky.sht: SHINE_TEXTURE_FLAGS = --vq
SHINE_ASSETS ?= assets
SHINE_OUTPUT ?= romdisk
SHINE_PYTHON ?= python3
shine_tools := $(dir $(lastword $(MAKEFILE_LIST)))tools
shine_baker := $(shine_tools)/shine-bake
shine_inputs := $(shine_baker) $(wildcard $(shine_tools)/*.py) shine_force

$(SHINE_OUTPUT)/%.shn: $(SHINE_ASSETS)/%.glb $(shine_inputs)
	$(call shine_bake,$(SHINE_MESH_FLAGS))
$(SHINE_OUTPUT)/%.shn: $(SHINE_ASSETS)/%.gltf $(shine_inputs)
	$(call shine_bake,$(SHINE_MESH_FLAGS))
$(SHINE_OUTPUT)/%.sht: $(SHINE_ASSETS)/%.png $(shine_inputs)
	$(call shine_bake,$(SHINE_TEXTURE_FLAGS),$(shine_palette) $(call shine_option,--atlas,$(SHINE_TEXTURE_FLAGS)))
# A palette-only target still produces the texture alongside it.
.PRECIOUS: $(SHINE_OUTPUT)/%.sht
$(SHINE_OUTPUT)/%.shp: $(SHINE_OUTPUT)/%.sht
	@test -f "$@"
$(SHINE_OUTPUT)/%.shnw: $(SHINE_ASSETS)/%.obj $(shine_inputs)
	$(call shine_bake,$(SHINE_WORLD_FLAGS),$(call shine_option,--index,$(SHINE_WORLD_FLAGS)))

# Accept both --option path and --option=path.
shine_option = $(patsubst $(1)=%,%,$(filter $(1)=%,$(subst $(1) ,$(1)=,$(strip $(2)))))
shine_palette = $(if $(filter pal4 pal8,$(call shine_option,--format,$(SHINE_TEXTURE_FLAGS))),\
                     $(or $(call shine_option,--palette,$(SHINE_TEXTURE_FLAGS)),$(@:.sht=.shp)))

# Every make runs these recipes. They bake only if an input is newer or gone,
# the palette or index $(2) is gone, or the source or options $(1) changed.
.PHONY: shine_force
shine_bake = $(if $(shine_stale),$(shine_run))
shine_stale = $(filter-out shine_force,$?)$(filter-out $(wildcard $(2)),$(2))$(subst \
                  "$(shine_args)",,"$(shine_last_$@)")
shine_args = $(strip $< $(1))

# The output folder becomes the ROM disk, so depfiles go beside it. Each also
# records the source and options of its bake. Baking a mesh from hero.glb deletes
# the depfile of hero.gltf.
shine_deps := $(SHINE_OUTPUT).d
shine_depfile = $(shine_deps)/$*$(suffix $<).d
shine_hash := \#
shine_make_escape = $(subst $(shine_hash),\$(shine_hash),$(subst $$,$$$$,$(1)))
define shine_run
$(if $(filter %.shn,$@),@$(RM) $(shine_deps)/$*.glb.d $(shine_deps)/$*.gltf.d)
$(SHINE_PYTHON) $(shine_baker) "$<" -o "$@" --depfile "$(shine_depfile)" $(1)
@printf '%s\n' 'shine_last_$@ := $(subst ','\'',$(call shine_make_escape,$(shine_args)))' >> "$(shine_depfile)"
endef

# Read a depfile only while its source exists, so that hero.glb can replace
# hero.gltf. The rules in it must not set the default goal.
shine_goal := $(.DEFAULT_GOAL)
-include $(shell cd "$(SHINE_ASSETS)" 2>/dev/null && \
                 find -L . -name '*.glb' -o -name '*.gltf' -o -name '*.png' -o -name '*.obj' | \
                 sed 's| |\\ |g; s|.*|$(shine_deps)/&.d|')
.DEFAULT_GOAL := $(shine_goal)
