#ifndef SHINE_PIPELINE_H
#define SHINE_PIPELINE_H

#include <shine/mesh.h>
#include <shine/project.h>
#include <shine/view.h>
#include <stdalign.h>

#ifdef __cplusplus
extern "C" {
#endif

// In front of the near plane, point holds pixels, view Z and 1/Z.
// Behind it, inverse_z is zero and x,y are still scaled view coordinates.
// oargb occupies the trailing word of the 32-byte cache line for highlights.
typedef struct {
    alignas(32) ShinePoint point;
    float u, v;
    uint32_t argb, oargb;
} ShineProjected;

// One caller-owned block, aligned to 32 bytes. Use cached RAM normally.
// Under SHINE_OCRAM, mesh points and stage positions share this overlay.
// view_xy retains scaled view X/Y for exact near-plane clipping.
typedef struct {
    union {
        ShineProjected points[SHINE_BLOCK_VERTICES];
        ShineScreenPos world_pos[SHINE_BLOCK_VERTICES];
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

typedef struct ShineSeams ShineSeams;

// Prepared view and instance state. Initialize through the functions below.
typedef struct {
    const ShineView *view;
    const ShineMesh *mesh;
    shz_mat4x4_t camera, projected_camera, directions, local_directions;
    shz_vec4_t red, green, blue, eye;
    shz_vec3_t ambient, world_sun, sun;
    bool local, tint, eye_ready;
    const ShineSeams *seams;
    unsigned char *cache;
} ShinePipeline;

// Prepare up to SHINE_MAX_LIGHTS directional lights and bind identity.
// View dimensions, focal lengths, and near_z must be finite and positive.
// Keep the view unchanged until the next initialization.
bool shine_pipeline_init(ShinePipeline *pipeline, const ShineView *view);

// Bind a mesh from shine_mesh_open, or NULL for dynamic meshes. Pass NULL
// for an identity transform. Lighting assumes a rigid or uniformly scaled
// transform. The matrix is consumed here and the mesh remains borrowed.
// Binding detaches the previous instance's optional seam cache.
void shine_pipeline_bind(ShinePipeline *pipeline, const ShineMesh *mesh,
                         const shz_mat4x4_t *transform);

// Projection leaves the instance in XMTRX. Restore it here if other work
// used XMTRX between blocks.
void shine_pipeline_resume(const ShinePipeline *pipeline);

// Project and shade a block or dynamic mesh, reusing maps and seams.
// SHINE_BLOCK_INVALID leaves workspace untouched. Other results set behind
// and transformed. Submit points only on SHINE_BLOCK_VISIBLE; a zero behind
// count on SHINE_BLOCK_VISIBLE means every strip can be drawn directly.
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

// Supply a triangle in winding order. Zero means no triangle survived.
// Otherwise the first three or four pointers form one strip. They refer
// to the inputs and clip->edge, so keep both alive until emission.
unsigned shine_clip_triangle(const ShineView *view, const ShineProjected *a,
                             const ShineProjected *b, const ShineProjected *c,
                             ShineClip *clip);

// Use the workspace's scaled view coordinates before perspective division.
// Reconstructing them from rounded screen pixels can move a shared cut edge.
unsigned shine_clip_workspace_triangle(const ShineView *view,
                                       const ShineWorkspace *workspace,
                                       unsigned ia, unsigned ib, unsigned ic,
                                       ShineClip *clip);

#ifdef __cplusplus
}
#endif
#endif
