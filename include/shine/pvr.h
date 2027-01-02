#ifndef SHINE_PVR_H
#define SHINE_PVR_H

#include <shine/actor.h>
#include <shine/pvr/packet.h>
#include <shine/shadow.h>
#include <shine/splat.h>
#include <shine/sprites.h>
#include <shine/stage.h>
#include <shine/writer.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    SHINE_SOLID,
    SHINE_SHADOWS,
    SHINE_PUNCH,
    SHINE_BLENDED,
    SHINE_TRANS_SHADOWS
} ShineList;

typedef struct {
    // backfacing is the part of culled that normal cones rejected. A stage
    // adds one to strips per drawn block, even if it contains several strips.
    // queued counts the draws that wait for shine_end. rejected counts refused
    // draws, and emits that failed.
    unsigned blocks, culled, backfacing, transformed;
    unsigned strips, vertices, clipped_triangles, headers, hardware_sprites;
    unsigned queued, rejected;
} ShineStats;

typedef struct {
    ShineView view;
    ShineStats stats;
    ShinePipeline pipeline;
    uint32_t header[4];
    uint32_t header_color;
    uint32_t *cursor; // The writer's dest in SHINE_WRITE_SQ mode, or NULL.
    ShineWriter *writer;
} ShinePvr;

typedef struct {
    const ShineMesh *mesh;
    const ShineMaterial *materials;
    unsigned lists;
    struct { unsigned first, end; } span[SHINE_BLENDED + 1];
} ShineModel;

// Pair a mesh with its materials. The model borrows both and records which
// blocks go to which list, so initialize it again if a material's blend mode
// changes. A failed call leaves model unchanged.
bool shine_model_init(ShineModel *model, const ShineMesh *mesh,
                      const ShineMaterial *materials, size_t count);

// Set model, or mesh and material, or dynamic and material.
typedef struct {
    const shz_mat4x4_t *transform;
    const ShineModel *model;
    const ShineMaterial *material;
    const ShineMesh *mesh;
    ShineDynamicMesh dynamic;
} ShineGeometry;

// Call once per view at pvr's final address; do not copy or relocate pvr.
// An invalid view or writer returns false and leaves pvr unchanged.
//
// pvr borrows the writer through its last emit. Between emits a TA or RAM
// writer can move to another list. Begin again to switch to or from the store
// queues, or to give them another cursor.
bool shine_pvr_begin(ShinePvr *pvr, const ShineView *view, ShineWriter *writer);

// Call after sending a header of your own to the list, or when starting
// another list or resuming one whose active header may have changed, so that
// the next emit sends its header again.
static inline void shine_pvr_invalidate(ShinePvr *pvr)
{
    pvr->header[0] = 0;
    pvr->header_color = 0;
}

// Send to the open list. All ShinePvrs share one workspace, so finish one call
// before another starts. An emit that runs out of room stops there and adds
// one to stats.rejected.
void shine_emit_geometry(ShinePvr *pvr, const ShineGeometry *geometry, ShineList list);
void shine_emit_actor(ShinePvr *pvr, const ShineActor *actor,
                      const shz_mat4x4_t *transform,
                      const shz_mat4x4_t *pose, size_t bone_count,
                      const ShineMaterial *override_material);
// shine_emit_stage and shine_emit_stage_cells first prepare the stage for
// pvr's view. shine_emit_stage_prepared uses the stage's last preparation. If
// that failed or has been cleared, the call sends nothing and adds one to
// stats.rejected.
void shine_emit_stage(ShinePvr *pvr, ShineStage *stage, ShineList list);
void shine_emit_stage_cells(ShinePvr *pvr, ShineStage *stage,
                            const uint16_t *cells, size_t count, ShineList list);
void shine_emit_stage_prepared(ShinePvr *pvr, ShineStage *stage, ShineList list);
void shine_emit_sprites(ShinePvr *pvr, const ShineSprites *sprites);
void shine_emit_particles(ShinePvr *pvr, const ShineParticles *particles);
void shine_emit_splats(ShinePvr *pvr, const ShineSplatBatch *splats);
void shine_emit_shadow(ShinePvr *pvr, const ShineShadow *shadow);
void shine_emit_exclusion_shadow(ShinePvr *pvr, const ShineShadow *shadow);
void shine_emit_trans_shadow(ShinePvr *pvr, const ShineShadow *shadow);

#ifdef __cplusplus
}
#endif
#endif
