#ifndef SHINE_PVR_H
#define SHINE_PVR_H

#include <shine/actor.h>
#include <shine/seams.h>
#include <shine/pvr/packet.h>
#include <shine/shadow.h>
#include <shine/sprites.h>
#include <shine/stage.h>
#include <shine/writer.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum { SHINE_SOLID, SHINE_SHADOWS, SHINE_PUNCH, SHINE_BLENDED } ShineList;

typedef struct {
    // backfacing counts the subset of culled blocks rejected by normal cones.
    // A stage adds one to strips per drawn block, even if it contains several strips.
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
    uint32_t *cursor;
    ShineWriter *writer;
} ShinePvr;

// Pair an unchanged mesh with its material table, snapshotting list spans.
// Reinitialize if the mesh directory or material blend classes change.
// Failure leaves model untouched.
typedef struct {
    const ShineMesh *mesh;
    const ShineMaterial *materials;
    unsigned lists;
    struct { unsigned first, end; } span[SHINE_BLENDED + 1];
    const ShineSeams *seams;
    void *cache;
} ShineModel;

bool shine_model_init(ShineModel *model, const ShineMesh *mesh,
                      const ShineMaterial *materials, size_t count);

// Optional cross-block reuse. Supply scratch of seams->cache_bytes and keep
// both arrays alive for the model. One instance uses scratch at a time.
bool shine_model_reuse(ShineModel *model, const ShineSeams *seams,
                       void *cache, size_t bytes);

// Select a multi-material model, a single-material mesh, or a dynamic mesh.
// Mesh draws require material; models use model->materials.
// Immediate emitters stop at the first failed reservation and record rejected.
typedef struct {
    const shz_mat4x4_t *transform;
    const ShineModel *model;
    const ShineMaterial *material;
    const ShineMesh *mesh;
    ShineDynamicMesh dynamic;
} ShineGeometry;

// Call once per view at pvr's final address; do not copy or relocate pvr.
// cursor holds the last 32B-aligned SQ slot (SH-4 aperture 0xE0000000..0xE3FFFFE0).
// cursor/writer are borrowed. Failure leaves pvr unchanged.
bool shine_pvr_begin(ShinePvr *pvr, const ShineView *view, uint32_t *cursor);
bool shine_pvr_begin_writer(ShinePvr *pvr, const ShineView *view, ShineWriter *writer);
// Foreign TA writes can replace the active header. Invalidate the cached
// copy before the next emitter decides whether to reuse it.
static inline void shine_pvr_invalidate(ShinePvr *pvr)
{
    pvr->header[0] = 0;
    pvr->header_color = 0;
}

// Submit to an open list. Immediate emitters share one workspace across contexts;
// serialize each emit through completion. Invalidate after foreign headers.
void shine_emit_geometry(ShinePvr *pvr, const ShineGeometry *geometry, ShineList list);
void shine_emit_actor(ShinePvr *pvr, const ShineActor *actor,
                      const shz_mat4x4_t *transform,
                      const shz_mat4x4_t *pose, size_t bone_count,
                      const ShineMaterial *override_material);
void shine_emit_stage(ShinePvr *pvr, ShineStage *stage, ShineList list);
void shine_emit_stage_cells(ShinePvr *pvr, ShineStage *stage,
                            const uint16_t *cells, size_t count, ShineList list);
void shine_emit_stage_prepared(ShinePvr *pvr, ShineStage *stage, ShineList list);
void shine_emit_sprites(ShinePvr *pvr, const ShineSprites *sprites);
void shine_emit_particles(ShinePvr *pvr, const ShineParticles *particles);
void shine_emit_shadow(ShinePvr *pvr, const ShineShadow *shadow);

#ifdef __cplusplus
}
#endif
#endif
