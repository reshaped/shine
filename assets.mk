# Include after setting SHINE_ASSETS and SHINE_OUTPUT, if desired.
SHINE_ASSETS ?= assets
SHINE_OUTPUT ?= romdisk
SHINE_PYTHON ?= python3
shine_tools := $(dir $(lastword $(MAKEFILE_LIST)))tools
shine_baker := $(shine_tools)/shine-bake
shine_inputs := $(shine_baker) $(shine_tools)/mesh.py $(shine_tools)/texture.py \
                $(shine_tools)/world.py $(shine_tools)/shnw.py

$(SHINE_OUTPUT)/%.shn: $(SHINE_ASSETS)/%.glb $(shine_inputs)
	$(SHINE_PYTHON) $(shine_baker) "$<" -o "$@" $(SHINE_MESH_FLAGS)
$(SHINE_OUTPUT)/%.shn: $(SHINE_ASSETS)/%.gltf $(shine_inputs)
	$(SHINE_PYTHON) $(shine_baker) "$<" -o "$@" --depfile "$@.d" $(SHINE_MESH_FLAGS)
$(SHINE_OUTPUT)/%.sht: $(SHINE_ASSETS)/%.png $(shine_inputs)
	$(SHINE_PYTHON) $(shine_baker) "$<" -o "$@" $(SHINE_TEXTURE_FLAGS)
$(SHINE_OUTPUT)/%.shnw: $(SHINE_ASSETS)/%.obj $(shine_inputs)
	$(SHINE_PYTHON) $(shine_baker) "$<" -o "$@" $(SHINE_WORLD_FLAGS)

-include $(wildcard $(SHINE_OUTPUT)/*.shn.d)
