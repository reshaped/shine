#ifndef SHINE_ACTOR_H
#define SHINE_ACTOR_H

#include <shine/material.h>
#include <shine/pipeline.h>
#include <shine/skin.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ShineActor ShineActor;

// Storage for an actor, in bytes. Zero if mesh or weights is invalid.
size_t shine_actor_size(const ShineDynamicMesh *mesh, const ShineWeights *weights,
                        size_t weight_count);

// Build an actor in storage, which must be aligned as malloc's is and overlap
// no other argument. The actor copies *mesh. It borrows the mesh's arrays and
// the material until the last draw. weights can go after the call. material
// can be NULL, but shine_draw_actor needs one. Returns NULL on failure, and
// leaves storage unchanged.
ShineActor *shine_actor_prepare(void *storage, size_t bytes,
                                const ShineDynamicMesh *mesh,
                                const ShineWeights *weights, size_t weight_count,
                                size_t bone_count, const ShineMaterial *material);

// Add a 0xRRGGBB highlight where the first light falls. Zero turns it off.
void shine_actor_set_highlight(ShineActor *actor, uint32_t rgb);
uint32_t shine_actor_highlight(const ShineActor *actor);

// Return the borrowed material or copied mesh, or NULL when actor is NULL.
const ShineMaterial *shine_actor_material(const ShineActor *actor);
const ShineDynamicMesh *shine_actor_mesh(const ShineActor *actor);

// Skin, light and project the mesh into workspace->points, in vertex order.
// transform may be NULL, or a rigid or evenly scaled matrix. pose holds
// bone_count rigid matrices from bind to posed space. Normals must be unit
// length. SHINE_BLOCK_CULLED means that every vertex is behind near_z.
// SHINE_BLOCK_INVALID leaves workspace untouched. Clobbers XMTRX.
ShineBlockResult shine_project_actor(const ShineView *view,
                                     const ShineActor *actor,
                                     const shz_mat4x4_t *transform,
                                     const shz_mat4x4_t *pose, size_t bone_count,
                                     bool unlit, ShineWorkspace *workspace);

#ifdef __cplusplus
}
#endif

#endif
