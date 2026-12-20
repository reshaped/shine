#ifndef SHINE_ACTOR_H
#define SHINE_ACTOR_H

#include <shine/material.h>
#include <shine/pipeline.h>
#include <shine/skin.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ShineActor ShineActor;

// Byte size needed to pack bone runs and shared weights for mesh.
// Returns 0 on invalid mesh or weights. Does not check bone_count or material.
size_t shine_actor_size(const ShineDynamicMesh *mesh, const ShineWeights *weights,
                        size_t weight_count);

// Pack an actor in max-aligned storage disjoint from mesh, weights, and
// material. Copies *mesh and consumes weights; borrows mesh arrays and
// optional material through the last draw. Rejection leaves storage intact.
ShineActor *shine_actor_prepare(void *storage, size_t bytes,
                                const ShineDynamicMesh *mesh,
                                const ShineWeights *weights, size_t weight_count,
                                size_t bone_count, const ShineMaterial *material);

// The first light drives the 0xRRGGBB highlight. Textured draws use
// offset color. Untextured draws add it to the base RGB with saturation.
// The setter ignores alpha. Pass zero to disable. The getter returns zero for NULL.
void shine_actor_set_highlight(ShineActor *actor, uint32_t rgb);
uint32_t shine_actor_highlight(const ShineActor *actor);

// Return the borrowed material or copied mesh, or NULL when actor is NULL.
const ShineMaterial *shine_actor_material(const ShineActor *actor);
const ShineDynamicMesh *shine_actor_mesh(const ShineActor *actor);

// Skin, light, and project bind vertices into workspace->points. Clobbers XMTRX.
// Pass NULL for identity, or a rigid/uniformly scaled instance transform.
// Pose holds bone_count rigid bind-to-posed matrices; use unit normals.
// INVALID leaves workspace untouched. CULLED means all vertices are behind
// near_z. Both CULLED and VISIBLE write points at original indices and counters.
ShineBlockResult shine_project_actor(const ShineView *view,
                                     const ShineActor *actor,
                                     const shz_mat4x4_t *transform,
                                     const shz_mat4x4_t *pose, size_t bone_count,
                                     bool unlit, ShineWorkspace *workspace);

#ifdef __cplusplus
}
#endif

#endif
