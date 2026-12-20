#ifndef SHINE_STAGE_H
#define SHINE_STAGE_H

#include <shine/material.h>
#include <shine/view.h>
#include <shine/world.h>
#include <shine/writer.h>

#ifdef __cplusplus
extern "C" {
#endif

// Variant flag marking a baked coarse LOD substitute cell in SHNW.
// Fine cells keep variant == 0 and store (SHINE_STAGE_LOD_TAG | coarse_cell)
// in ShineWorldCell::reserved. The BVH leaf encloses both versions.
#define SHINE_STAGE_LOD_VARIANT 0x8000u
#define SHINE_STAGE_LOD_TAG     0x80000000u

typedef struct ShineStage ShineStage;

typedef struct {
    size_t bytes;
    size_t align;
} ShineStageSize;

// Backing size and alignment needed to open a compiled SHNW stage.
// Reads only the leading ShineWorldHeader; blob_bytes is the full file size.
// Rejects stages past 32,768 cells and returns {0, 0} on invalid input.
ShineStageSize shine_stage_size(const void *blob, size_t blob_bytes);

// Keep storage and the immutable SHNW blob disjoint and alive through the last draw.
// Both open functions return storage on success and may overwrite it on failure.
// The table form copies texture bindings and returns NULL if any material remains unbound.
ShineStage *shine_stage_open(void *storage, size_t storage_bytes,
                             const void *blob, size_t blob_bytes,
                             const ShineTexture *textures, size_t texture_count);

// A custom resolver can leave materials unbound. Draws skip those blocks
// until a rebind succeeds. A NULL resolver keeps the file's initial headers.
ShineStage *shine_stage_open_custom(void *storage, size_t storage_bytes,
                                    const void *blob, size_t blob_bytes,
                                    ShineResolveMaterial resolve, void *ctx);

// Rebind all materials or patch one moved texture slot.
// Both return the number of materials bound. Prepare the view again after changing bindings.
unsigned shine_stage_rebind(ShineStage *stage, const ShineTexture *textures,
                            size_t texture_count);
unsigned shine_stage_rebind_slot(ShineStage *stage, uint16_t tex_slot,
                                 const ShineTexture *texture);

// Projected pixel diameter (using view depth) below which coarse LOD applies.
// Defaults to 48 pixels. Zero disables substitution. Explicit cell lists
// always select the supplied IDs.
void shine_stage_set_detail(ShineStage *stage, float detail_pixels);

// Access the underlying SHNW scene and accumulated frame statistics.
ShineWorldScene *shine_stage_scene(ShineStage *stage);
const ShineWorldScene *shine_stage_scene_const(const ShineStage *stage);
const ShineWorldStats *shine_stage_stats(const ShineStage *stage);

// Prepare frustum planes and BVH visibility once for a ShineView.
// Returns the active ShineWorldList bitmask (bits 0..2). Invalid arguments
// clear preparation without advancing the stamp or resetting statistics.
unsigned shine_stage_prepare_view(ShineStage *stage, const ShineView *view);

// Prepare frustum planes for an explicit cell list, skipping BVH traversal.
// Rejects counts above UINT_MAX or any out-of-range cell ID. Keep cells alive
// through the last emission when cell_count exceeds the stage's cell count.
unsigned shine_stage_prepare_cells(ShineStage *stage, const ShineView *view,
                                   const uint16_t *cells, size_t cell_count);

// Emit one prepared list into a typed ShineWriter. Returns false on invalid
// arguments or when writer capacity runs out. Incomplete emission keeps
// committed packets and stamps; see shine_world_scene_draw_ex to retry.
bool shine_stage_emit_list(ShineStage *stage, ShineWorldList list,
                           ShineWriter *writer, ShinePvrHeader *active_header);

#ifdef __cplusplus
}
#endif

#endif
