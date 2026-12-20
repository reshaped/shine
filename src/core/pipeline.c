// Block projection, directional lighting, seam reuse, and near-plane clipping.
// XMTRX holds the unscaled bound camera between blocks for AABB culling.
// Vertex loops temporarily load focal-scaled projected_camera, then restore it.
#include "seams_priv.h"
#include <shine/geometry.h>
#include <sh4zam/shz_mem.h>
#include <string.h>

enum {
    CACHE_LINE_BYTES      = 32u,
    OCRAM_BUDGET_BYTES    = 8192u,
    PACKED_PREFETCH_VERTS = 4u,
    FLOAT_PREFETCH_VERTS  = 2u,
    ARGB_ALPHA_MASK       = 0xff000000u,
    ARGB_CHAN_MASK        = 0xffu
};

_Static_assert(sizeof(ShineProjected) == CACHE_LINE_BYTES,
               "one projected point per cache line");
_Static_assert(sizeof(ShineWorkspace) <= OCRAM_BUDGET_BYTES,
               "block exceeds operand RAM");

// Read IEEE-754 bits directly so -ffast-math cannot assume finiteness.
static inline bool finite_pos(const float *p)
{
    uint32_t bits;
    memcpy(&bits, p, sizeof bits);
    return (bits - 1u) < 0x7f7fffffu;
}

bool shine_pipeline_init(ShinePipeline *p, const ShineView *view)
{
    if (!p || !view || view->light_count > SHINE_MAX_LIGHTS ||
        !finite_pos(&view->near_z) ||
        !finite_pos(&view->width) || !finite_pos(&view->height) ||
        !finite_pos(&view->focal_x) || !finite_pos(&view->focal_y))
        return false;

    p->view = view;
    p->ambient = shz_vec3_saturate(view->ambient);
    p->tint = p->ambient.x != 1 || p->ambient.y != 1 || p->ambient.z != 1;
    if (view->light_count == 1) {
        p->world_sun = shz_vec3_normalize_safe(view->lights[0].direction);
    } else if (view->light_count > 1) {
        // A row per direction evaluates four cosines with one FTRV.
        // Three dot products then combine the contributions into RGB.
        shz_vec3_t dir[SHINE_MAX_LIGHTS] = {0}, rgb[SHINE_MAX_LIGHTS] = {0};
        for (unsigned i = 0; i < view->light_count; ++i) {
            dir[i] = shz_vec3_normalize_safe(view->lights[i].direction);
            rgb[i] = view->lights[i].color;
        }
        p->directions.left = shz_vec4_init(dir[0].x, dir[1].x, dir[2].x, dir[3].x);
        p->directions.up = shz_vec4_init(dir[0].y, dir[1].y, dir[2].y, dir[3].y);
        p->directions.forward = shz_vec4_init(dir[0].z, dir[1].z, dir[2].z, dir[3].z);
        p->directions.pos = shz_vec4_init(0, 0, 0, 0);
        p->red = shz_vec4_init(rgb[0].x, rgb[1].x, rgb[2].x, rgb[3].x);
        p->green = shz_vec4_init(rgb[0].y, rgb[1].y, rgb[2].y, rgb[3].y);
        p->blue = shz_vec4_init(rgb[0].z, rgb[1].z, rgb[2].z, rgb[3].z);
    }
    shine_pipeline_bind(p, NULL, NULL);
    return true;
}

static inline const shz_mat4x4_t *camera(const ShinePipeline *p)
{
    return p->local ? &p->camera : &p->view->camera;
}

void shine_pipeline_resume(const ShinePipeline *p)
{
    shz_xmtrx_load_4x4(camera(p));
}

void shine_pipeline_bind(ShinePipeline *p, const ShineMesh *mesh,
                         const shz_mat4x4_t *transform)
{
    const ShineView *view = p->view;
    const ShineGrid *grid = mesh ? mesh->grid : NULL;
    p->mesh = mesh;
    p->local = transform || grid;
    p->eye_ready = false;
    p->seams = NULL;
    p->cache = NULL;

    // Decode packed normal units in the lights, once per instance.
    float scale = grid ? (1.0f / (float)SHINE_PACKED_NORMAL_SCALE) : 1.0f;
    if (view->light_count == 1) {
        shz_vec3_t sun = p->world_sun;
        if (transform)
            sun = shz_vec3_normalize_safe(shz_vec3_dot3(
                sun, transform->left.xyz, transform->up.xyz, transform->forward.xyz));
        p->sun = grid ? shz_vec3_scale(sun, scale) : sun;
    } else if (view->light_count > 1 && p->local) {
        if (transform) {
            float square = shz_vec3_magnitude_sqr(transform->left.xyz);
            scale *= square > 0 ? shz_inv_sqrtf_fsrra(square) : 0;
            shz_xmtrx_load_apply_4x4(&p->directions, transform);
        } else {
            shz_xmtrx_load_4x4(&p->directions);
        }
        shz_xmtrx_scale(scale, scale, scale);
        shz_xmtrx_store_4x4(&p->local_directions);
    }

    // Positions, bounds and cones all share the same mesh grid.
    if (transform)
        shz_xmtrx_load_apply_4x4(&view->camera, transform);
    else
        shz_xmtrx_load_4x4(&view->camera);
    if (grid) {
        shz_xmtrx_translate(grid->origin[0], grid->origin[1], grid->origin[2]);
        shz_xmtrx_scale(grid->scale[0], grid->scale[1], grid->scale[2]);
    }
    if (p->local)
        shz_xmtrx_store_4x4(&p->camera);

    const shz_mat4x4_t *cam = camera(p);
    for (unsigned c = 0; c < 4; ++c) {
        p->projected_camera.col[c].x = cam->col[c].x * view->focal_x;
        p->projected_camera.col[c].y = cam->col[c].y * -view->focal_y;
        p->projected_camera.col[c].z = cam->col[c].z;
        p->projected_camera.col[c].w = cam->col[c].w;
    }
}

// For M*x + t, scale both eye and plane distances by -det(M). This
// removes the inverse and handles mirrored instances without a divide.
static shz_vec4_t model_eye(const shz_mat4x4_t *m)
{
    shz_vec3_t x = m->left.xyz, y = m->up.xyz, z = m->forward.xyz;
    shz_vec3_t a = shz_vec3_cross(y, z);
    shz_vec3_t b = shz_vec3_cross(z, x);
    shz_vec3_t c = shz_vec3_cross(x, y);
    return shz_vec3_vec4(shz_vec3_dot3(m->pos.xyz, a, b, c), -shz_vec3_dot(x, a));
}

static bool backfacing(const ShineBlock *block, shz_vec4_t eye)
{
    shz_vec3_t lo = shz_vec3_init(block->low[0], block->low[1], block->low[2]);
    shz_vec3_t hi = shz_vec3_init(block->high[0], block->high[1], block->high[2]);
    shz_vec3_t center = shz_vec3_scale(shz_vec3_add(lo, hi), 0.5f * eye.w);
    shz_vec3_t v = shz_vec3_sub(eye.xyz, center);
    shz_vec3_t axis = shz_vec3_init(block->axis[0], block->axis[1], block->axis[2]);
    // A negative scale swaps the plane bounds. Reject only when the
    // gap exceeds the worst deviation of any normal from the cone axis.
    float plane = eye.w > 0 ? block->plane_min : block->plane_max;
    float gap = plane * eye.w - shz_vec3_dot(v, axis);
    return gap > 0 && gap * gap > block->spread_squared * shz_vec3_magnitude_sqr(v);
}

static inline uint32_t tint(uint32_t argb, shz_vec3_t rgb)
{
    uint32_t red = (uint32_t)(rgb.x * ((argb >> 16) & ARGB_CHAN_MASK));
    uint32_t green = (uint32_t)(rgb.y * ((argb >> 8) & ARGB_CHAN_MASK));
    uint32_t blue = (uint32_t)(rgb.z * (argb & ARGB_CHAN_MASK));
    return (argb & ARGB_ALPHA_MASK) | (red << 16) | (green << 8) | blue;
}

// Shared inputs are sparse and sorted by vertex. Culling can make any block
// the first visitor to a shared slot. Cache regions are byte-addressed.
typedef struct {
    const uint32_t *next, *end;
    uint8_t *valid;
    uint32_t entry;
} SeamStream;

typedef struct {
    SeamStream positions, normals;
    unsigned char *points;
    unsigned char *view_xy;
    unsigned char *light;
} Shared;

static inline SeamStream seam_stream(const uint32_t *begin, const uint32_t *end, uint8_t *valid)
{
    return (SeamStream){begin, end, valid, begin == end ? SHINE_SEAM_NO_SLOT : *begin};
}

SHZ_FORCE_INLINE uint32_t seam_slot(SeamStream *stream, unsigned i)
{
    uint32_t entry = stream->entry;
    if ((entry >> SHINE_SEAM_VERTEX_SHIFT) != i)
        return SHINE_SEAM_NO_SLOT;
    ++stream->next;
    stream->entry = stream->next == stream->end ? SHINE_SEAM_NO_SLOT : *stream->next;
    return entry & SHINE_SEAM_SLOT_MASK;
}

SHZ_FORCE_INLINE shz_vec3_t shade(const ShinePipeline *p, const ShineVertex *v,
                                  const ShinePackedVertex *packed, unsigned i,
                                  const uint8_t *map, shz_vec3_t *cache, bool single,
                                  Shared *shared)
{
    if (map && map[i] != i)
        return cache[map[i]];

    uint32_t slot = shared ? seam_slot(&shared->normals, i) : SHINE_SEAM_NO_SLOT;
    shz_vec3_t rgb;
    if (slot != SHINE_SEAM_NO_SLOT && shared->normals.valid[slot]) {
        memcpy(&rgb, shared->light + (size_t)slot * sizeof(shz_vec3_t), sizeof rgb);
    } else {
        shz_vec3_t n = packed ? shz_vec3_init(packed[i].nx, packed[i].ny, packed[i].nz)
                              : shine_load3(&v[i].nx);
        if (single) {
            float d = shz_fipr(p->sun.x, p->sun.y, p->sun.z, 0, n.x, n.y, n.z, 0);
            rgb = shz_vec3_scale(p->view->lights[0].color, shz_saturatef(d));
        } else {
            shz_vec4_t dots = shz_xmtrx_transform_vec4(shz_vec3_vec4(n, 0));
            rgb = shz_vec4_dot3(shz_vec4_saturate(dots), p->red, p->green, p->blue);
        }
        rgb = shz_vec3_saturate(shz_vec3_add(rgb, p->view->ambient));
        if (slot != SHINE_SEAM_NO_SLOT) {
            memcpy(shared->light + (size_t)slot * sizeof(shz_vec3_t), &rgb, sizeof rgb);
            shared->normals.valid[slot] = 1;
        }
    }
    if (map)
        cache[i] = rgb;
    return rgb;
}

// Projection, UV decode and a single directional light share a source walk.
// Multiple lights need XMTRX for normals, so only they revisit the block.
SHZ_FORCE_INLINE ShineBlockResult project(const ShinePipeline *p, ShineWorkspace *work,
                                         const ShineVertex *v, const ShinePackedVertex *packed,
                                         const ShineGrid *grid, unsigned count,
                                         const uint8_t *positions, const uint8_t *normals,
                                         bool unlit, Shared *shared)
{
    const ShineView *view = p->view;
    float cx = view->width * 0.5f, cy = view->height * 0.5f;
    unsigned lights = unlit ? 0 : view->light_count;
    bool ambient = !unlit && !lights && p->tint;
    unsigned behind = 0, transformed = 0;
    shz_xmtrx_load_4x4(&p->projected_camera);
    for (unsigned i = 0; i < count; ++i) {
        if (packed) {
            if (!(i & 1) && i + PACKED_PREFETCH_VERTS < count)
                SHZ_PREFETCH(packed + i + PACKED_PREFETCH_VERTS);
        } else if (i + FLOAT_PREFETCH_VERTS < count) {
            SHZ_PREFETCH(v + i + FLOAT_PREFETCH_VERTS);
        }
        ShineProjected *dst = work->points + i;
#if SHZ_BACKEND == SHZ_SH4 && !defined(SHINE_OCRAM)
        shz_dcache_alloc_line(dst);
#endif
        uint32_t slot = shared ? seam_slot(&shared->positions, i) : SHINE_SEAM_NO_SLOT;
        if (positions && positions[i] != i) {
            dst->point = work->points[positions[i]].point;
            work->view_xy[i] = work->view_xy[positions[i]];
            behind += dst->point.inverse_z == 0;
        } else if (slot != SHINE_SEAM_NO_SLOT && shared->positions.valid[slot]) {
            memcpy(&dst->point, shared->points + (size_t)slot * sizeof(ShinePoint),
                   sizeof(ShinePoint));
            memcpy(&work->view_xy[i], shared->view_xy + (size_t)slot * sizeof(shz_vec2_t),
                   sizeof(shz_vec2_t));
            behind += dst->point.inverse_z == 0;
        } else {
            shz_vec3_t pos = packed ? shz_vec3_init(packed[i].x, packed[i].y, packed[i].z)
                                    : shine_load3(&v[i].x);
            shz_vec3_t eye = shz_xmtrx_transform_point3(pos);
            shz_vec2_t vxy = shz_vec2_init(eye.x, eye.y);
            work->view_xy[i] = vxy;
            if (__builtin_expect(eye.z >= view->near_z, 1)) {
                float inv = shz_invf_fsrra(eye.z);
                shine_store4(&dst->point.x, shz_fmaf(eye.x, inv, cx),
                             shz_fmaf(eye.y, inv, cy), eye.z, inv);
            } else {
                shine_store4(&dst->point.x, eye.x, eye.y, eye.z, 0.0f);
                ++behind;
            }
            ++transformed;
            if (slot != SHINE_SEAM_NO_SLOT) {
                memcpy(shared->points + (size_t)slot * sizeof(ShinePoint),
                       &dst->point, sizeof(ShinePoint));
                memcpy(shared->view_xy + (size_t)slot * sizeof(shz_vec2_t),
                       &vxy, sizeof(shz_vec2_t));
                shared->positions.valid[slot] = 1;
            }
        }
        uint32_t color;
        if (packed) {
            shine_store2(&dst->u,
                         shz_fmaf(packed[i].u, grid->uv_scale[0], grid->uv_origin[0]),
                         shz_fmaf(packed[i].v, grid->uv_scale[1], grid->uv_origin[1]));
            color = shine_packed_argb(packed + i);
        } else {
            shz_vec2_t uv = shine_load2(&v[i].u);
            shine_store2(&dst->u, uv.x, uv.y);
            color = v[i].argb;
        }
        if (lights == 1)
            color = tint(color, shade(p, v, packed, i, normals, work->light, true, shared));
        else if (ambient)
            color = tint(color, p->ambient);
        dst->argb = color;
        dst->oargb = 0;
    }
    work->behind = behind;
    work->transformed = transformed;
    if (behind == count) {
        shine_pipeline_resume(p);
        return SHINE_BLOCK_CULLED;
    }

    if (lights > 1) {
        shz_xmtrx_load_4x4(p->local ? &p->local_directions : &p->directions);
        for (unsigned i = 0; i < count; ++i) {
            ShineProjected *dst = work->points + i;
            shz_vec3_t rgb = shade(p, v, packed, i, normals, work->light, false, shared);
            dst->argb = tint(dst->argb, rgb);
        }
    }
    shine_pipeline_resume(p);
    return SHINE_BLOCK_VISIBLE;
}

ShineBlockResult shine_project_dynamic_mesh(const ShinePipeline *p,
                                            const ShineDynamicMesh *mesh,
                                            bool unlit, ShineWorkspace *work)
{
    if (!p || !work || p->mesh || !mesh || !mesh->vertices ||
        mesh->vertex_count < 3 || mesh->vertex_count > SHINE_BLOCK_VERTICES)
        return SHINE_BLOCK_INVALID;
    return project(p, work, mesh->vertices, NULL, NULL, mesh->vertex_count,
                   NULL, NULL, unlit, NULL);
}

SHZ_FORCE_INLINE ShineBlockResult project_vertices(const ShinePipeline *p, const ShineBlock *block,
                                                  bool unlit, ShineWorkspace *work, Shared *shared)
{
    const ShineMesh *mesh = p->mesh;
    const uint8_t *positions = shine_position_map(mesh, block);
    const uint8_t *normals = shine_normal_map(mesh, block);
    if (mesh->grid)
        return project(p, work, NULL, shine_packed_vertices(mesh, block), mesh->grid,
                       block->vertex_count, positions, normals, unlit, shared);
    return project(p, work, shine_vertices(mesh, block), NULL, NULL,
                   block->vertex_count, positions, normals, unlit, shared);
}

// Isolate the stream cursors from the ordinary projection loop.
static SHZ_NO_INLINE ShineBlockResult project_shared(ShinePipeline *p, const ShineBlock *block,
                                                    const uint32_t *offset, bool unlit,
                                                    ShineWorkspace *work)
{
    const ShineSeams *seams = p->seams;
    const uint32_t *entries = seams->entries;
    unsigned char *raw = p->cache;
    uint8_t *valid = raw + shine_seam_valid_offset(seams->positions, seams->normals);
    Shared shared = {
        .positions = seam_stream(entries + offset[0], entries + offset[1], valid),
        .normals = seam_stream(entries + offset[1], entries + offset[2], valid + seams->positions),
        .points = raw + shine_seam_points_offset(),
        .view_xy = raw + shine_seam_viewxy_offset(seams->positions),
        .light = raw + shine_seam_light_offset(seams->positions)
    };
    return project_vertices(p, block, unlit, work, &shared);
}

ShineBlockResult shine_project_block(ShinePipeline *p, unsigned index, bool double_sided,
                                     bool unlit, ShineWorkspace *work)
{
    if (!p || !work || !p->mesh || index >= p->mesh->block_count)
        return SHINE_BLOCK_INVALID;
    const ShineView *view = p->view;
    const ShineMesh *mesh = p->mesh;
    const ShineBlock *block = mesh->blocks + index;
    work->behind = work->transformed = 0;
    if (!shine_box_visible(block->low, block->high, view->focal_x, -view->focal_y,
                           view->width * 0.5f, view->height * 0.5f))
        return SHINE_BLOCK_CULLED;

    if (!double_sided && mesh->has_cones && block->spread_squared >= 0) {
        if (!p->eye_ready) {
            p->eye = model_eye(camera(p));
            p->eye_ready = true;
        }
        if (p->eye.w != 0 && backfacing(block, p->eye))
            return SHINE_BLOCK_BACKFACING;
    }

    if (p->seams) {
        const uint32_t *offset = p->seams->offsets + SHINE_SEAM_OFFSET_STRIDE * index;
        if (offset[0] != offset[1] ||
            (!unlit && view->light_count && offset[1] != offset[2]))
            return project_shared(p, block, offset, unlit, work);
    }
    return project_vertices(p, block, unlit, work, NULL);
}

static uint32_t mix_color(uint32_t a, uint32_t b, float t)
{
    uint32_t result = 0;
    for (unsigned shift = 0; shift < 32; shift += 8) {
        float from = (a >> shift) & ARGB_CHAN_MASK;
        float to = (b >> shift) & ARGB_CHAN_MASK;
        result |= (uint32_t)(from + t * (to - from) + 0.5f) << shift;
    }
    return result;
}

// Always interpolate from back to front. Adjacent triangles visit their
// shared edge in opposite directions but need identical rounding at the cut.
static void crossing_xy(const ShineView *view, const ShineProjected *back,
                        const ShineProjected *front, float fx, float fy,
                        ShineProjected *out)
{
    const ShinePoint *a = &back->point, *b = &front->point;
    float cx = view->width * 0.5f, cy = view->height * 0.5f;
    float t = shz_saturatef(shz_divf(view->near_z - a->z, b->z - a->z));
    float inv = shz_invf_fsrra(view->near_z);
    out->point = (ShinePoint){cx + (a->x + t * (fx - a->x)) * inv,
                              cy + (a->y + t * (fy - a->y)) * inv, view->near_z, inv};
    out->u = back->u + t * (front->u - back->u);
    out->v = back->v + t * (front->v - back->v);
    out->argb = mix_color(back->argb, front->argb, t);
    out->oargb = (back->oargb | front->oargb) ? mix_color(back->oargb, front->oargb, t) : 0;
}

static unsigned clip_triangle_xy(const ShineView *view,
                                 const ShineProjected *const input[3],
                                 const shz_vec2_t *const xy[3],
                                 ShineClip *clip)
{
    float cx = view->width * 0.5f, cy = view->height * 0.5f;
    unsigned prev_i = 2;
    unsigned n = 0, hits = 0;
    for (unsigned i = 0; i < 3; ++i) {
        const ShineProjected *p = input[i];
        const ShineProjected *prev = input[prev_i];
        if ((p->point.inverse_z == 0) != (prev->point.inverse_z == 0)) {
            bool p_front = p->point.inverse_z != 0;
            const ShineProjected *back = p_front ? prev : p;
            const ShineProjected *front = p_front ? p : prev;
            const shz_vec2_t *fxy = p_front ? xy[i] : xy[prev_i];
            if (front->point.z > view->near_z) {
                float fx = fxy ? fxy->x : (front->point.x - cx) * front->point.z;
                float fy = fxy ? fxy->y : (front->point.y - cy) * front->point.z;
                crossing_xy(view, back, front, fx, fy, &clip->edge[hits]);
                clip->vertices[n++] = &clip->edge[hits++];
            }
        }
        if (p->point.inverse_z)
            clip->vertices[n++] = p;
        prev_i = i;
    }
    if (n < 3)
        return 0;
    // Clipping walks the perimeter. Swap the last pair so the second
    // triangle in the strip keeps the first triangle's winding.
    if (n == 4) {
        const ShineProjected *tmp = clip->vertices[2];
        clip->vertices[2] = clip->vertices[3];
        clip->vertices[3] = tmp;
    }
    return n;
}

unsigned shine_clip_triangle(const ShineView *view, const ShineProjected *a,
                             const ShineProjected *b, const ShineProjected *c,
                             ShineClip *clip)
{
    const ShineProjected *const input[3] = {a, b, c};
    const shz_vec2_t *const xy[3] = {NULL, NULL, NULL};
    return clip_triangle_xy(view, input, xy, clip);
}

unsigned shine_clip_workspace_triangle(const ShineView *view,
                                       const ShineWorkspace *work,
                                       unsigned ia, unsigned ib, unsigned ic,
                                       ShineClip *clip)
{
    const ShineProjected *const input[3] = {
        &work->points[ia], &work->points[ib], &work->points[ic]
    };
    const shz_vec2_t *const xy[3] = {
        &work->view_xy[ia], &work->view_xy[ib], &work->view_xy[ic]
    };
    return clip_triangle_xy(view, input, xy, clip);
}
