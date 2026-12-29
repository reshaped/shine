#ifndef SHINE_STAGE_H
#define SHINE_STAGE_H

#include <shine/material.h>
#include <shine/view.h>
#include <shine/world.h>
#include <shine/writer.h>

#ifdef __cplusplus
extern "C" {
#endif

// A coarse cell, drawn for a fine one far away, has this variant. The fine
// cell has variant 0 and holds SHINE_STAGE_LOD_TAG | the coarse cell's ID in
// ShineWorldCell::reserved.
#define SHINE_STAGE_LOD_VARIANT 0x8000u
#define SHINE_STAGE_LOD_TAG     0x80000000u

typedef struct ShineStage ShineStage;

// bytes and cells_bytes are multiples of align.
typedef struct {
    size_t bytes;       // for shine_stage_open and shine_stage_open_custom
    size_t cells_bytes; // for shine_stage_open_cells
    size_t align;
} ShineStageSize;

// Size and alignment of the storage for a stage. Only the file's header has to
// be loaded, but blob_bytes is the size of the whole file. Rejects stages past
// 32,768 cells. On invalid input every field is 0.
ShineStageSize shine_stage_size(const void *blob, size_t blob_bytes);

// The stage lives in storage and borrows blob. They must not overlap. Keep
// both, and don't change blob, until the last draw. Every open function
// returns storage on success and may overwrite it on failure.
//
// textures[i] is the texture of the source's material i. shine-bake --index
// lists the materials in that order. The entry of an untextured material is
// unused. The call copies what it needs from textures, and returns NULL if any
// material remains unbound.
ShineStage *shine_stage_open(void *storage, size_t storage_bytes,
                             const void *blob, size_t blob_bytes,
                             const ShineTexture *textures, size_t texture_count);

// resolve makes each material's header. Where it returns false, draws skip
// those blocks until a rebind. NULL keeps the headers in the file, which suit
// only untextured materials.
ShineStage *shine_stage_open_custom(void *storage, size_t storage_bytes,
                                    const void *blob, size_t blob_bytes,
                                    ShineResolveMaterial resolve, void *ctx);

// Open a stage that only draws the cells it is given. Without the tree that
// finds the cells in view, it takes about 64 bytes a cell less. shine_draw_stage
// and shine_stage_prepare_view reject it. Its materials keep the file's
// initial headers until shine_stage_rebind.
ShineStage *shine_stage_open_cells(void *storage, size_t storage_bytes,
                                   const void *blob, size_t blob_bytes);

// Bind every texture again, or only tex_slot after its texture moves. Both
// return the number of materials bound. Prepare the view again after either.
unsigned shine_stage_rebind(ShineStage *stage, const ShineTexture *textures,
                            size_t texture_count);
unsigned shine_stage_rebind_slot(ShineStage *stage, uint16_t tex_slot,
                                 const ShineTexture *texture);

// Draw a cell's coarse version once the cell is under detail_pixels wide on
// screen. The default is 48, and 0 never does. Cells you list yourself are
// drawn as listed.
void shine_stage_set_detail(ShineStage *stage, float detail_pixels)
    SHINE_TAKES_FLOATS(shine_stage_set_detail);

// The scene behind the stage, for world.h. The statistics add up over a
// picture.
ShineWorldScene *shine_stage_scene(ShineStage *stage);
const ShineWorldScene *shine_stage_scene_const(const ShineStage *stage);
const ShineWorldStats *shine_stage_stats(const ShineStage *stage);

// Find the cells in view. Returns the lists they use, as 1 << ShineWorldList
// bits. Invalid arguments return 0 and leave the stage unprepared. So does a
// rebind, or a shine.h frame that draws the stage.
unsigned shine_stage_prepare_view(ShineStage *stage, const ShineView *view);

// As above, for cells you list yourself. Refuses an ID that the stage lacks. A
// list longer than the stage's own cell count is borrowed until the last emit.
unsigned shine_stage_prepare_cells(ShineStage *stage, const ShineView *view,
                                   const uint16_t *cells, size_t cell_count);

// Send one list of the prepared view. Returns false for invalid arguments or
// when the writer is full. Packets already sent stay sent, and another call
// continues after them. See shine_world_scene_draw_ex.
bool shine_stage_emit_list(ShineStage *stage, ShineWorldList list,
                           ShineWriter *writer, ShinePvrHeader *active_header);

#ifdef __cplusplus
}
#endif

#endif
