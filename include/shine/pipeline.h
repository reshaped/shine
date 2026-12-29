#ifndef SHINE_PIPELINE_H
#define SHINE_PIPELINE_H

#include <shine/mesh.h>
#include <shine/project.h>
#include <shine/view.h>
#include <stdalign.h>

#ifdef __cplusplus
extern "C" {
#endif

// In front of the near plane, point holds pixels, view Z and 1/Z. Behind it,
// inverse_z is zero, and x and y are view coordinates times the focal length.
// oargb is an actor's highlight.
typedef struct {
    alignas(32) ShinePoint point;
    float u, v;
    uint32_t argb, oargb;
} ShineProjected;

// Scratch space for one block. Use cached RAM normally. view_xy keeps each
// point before the divide by Z, for clipping.
typedef struct {
    union {
        ShineProjected points[SHINE_BLOCK_VERTICES];
        ShineScreenPos world_pos[SHINE_BLOCK_VERTICES]; // for stages, in a SHINE_OCRAM build
    };
    alignas(32) shz_vec3_t light[SHINE_BLOCK_VERTICES];
    alignas(32) shz_vec2_t view_xy[SHINE_BLOCK_VERTICES];
    unsigned behind, transformed;
} ShineWorkspace;

typedef enum {
    SHINE_BLOCK_INVALID,
    SHINE_BLOCK_CULLED,
    SHINE_BLOCK_BACKFACING,
    SHINE_BLOCK_VISIBLE
} ShineBlockResult;

// Private to the functions below.
typedef struct {
    const ShineView *view;
    const ShineMesh *mesh;
    shz_mat4x4_t camera, projected_camera, directions, local_directions;
    shz_vec4_t red, green, blue, eye;
    shz_vec3_t ambient, world_sun, sun;
    bool local, tint, eye_ready;
} ShinePipeline;

// Take a view and its lights, with no mesh and an identity transform.
// View dimensions, focal lengths, and near_z must be finite and positive.
// Keep the view unchanged until the next initialization.
bool shine_pipeline_init(ShinePipeline *pipeline, const ShineView *view);

// Bind a mesh from shine_mesh_open, or NULL for dynamic meshes. Pass NULL for
// an identity transform. Lighting assumes a rigid or uniformly scaled
// transform. The transform is copied and the mesh is borrowed.
void shine_pipeline_bind(ShinePipeline *pipeline, const ShineMesh *mesh,
                         const shz_mat4x4_t *transform);

// Projection leaves the instance in XMTRX. Restore it here if other work
// used XMTRX between blocks.
void shine_pipeline_resume(const ShinePipeline *pipeline);

// Project and shade a block or dynamic mesh. SHINE_BLOCK_INVALID leaves
// workspace untouched. Other results set behind and transformed. Use points
// only after SHINE_BLOCK_VISIBLE. If behind is then zero, no strip needs
// clipping.
ShineBlockResult shine_project_block(ShinePipeline *pipeline, unsigned index,
                                     bool double_sided, bool unlit,
                                     ShineWorkspace *workspace);
ShineBlockResult shine_project_dynamic_mesh(const ShinePipeline *pipeline,
                                            const ShineDynamicMesh *mesh,
                                            bool unlit,
                                            ShineWorkspace *workspace);

typedef struct {
    ShineProjected edge[2];
    const ShineProjected *vertices[4];
} ShineClip;

// Clip a triangle to the near plane. ia, ib and ic index workspace->points in
// winding order, and view is the one that projected them. Returns how many of
// clip->vertices to send as one strip: 0, 3 or 4. They point into workspace
// and clip, so send them before either changes. Triangles that share an edge
// are cut at the same points.
unsigned shine_clip_workspace_triangle(const ShineView *view,
                                       const ShineWorkspace *workspace,
                                       unsigned ia, unsigned ib, unsigned ic,
                                       ShineClip *clip);

#ifdef __cplusplus
}
#endif
#endif
