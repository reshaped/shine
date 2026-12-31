// Packed actor bone runs and single-pass bind-to-workspace projection.
// Preparation owns the packed layout; projection scatters to original indices.
#include "finite.h"
#include "tint.h"
#include <shine/actor.h>
#include <shine/project.h>
#include <sh4zam/shz_mem.h>
#include <sh4zam/shz_scalar.h>
#include <sh4zam/shz_xmtrx.h>
#include <stdalign.h>

enum { ACTOR_RGB_MASK = 0x00ffffffu };

static const float HIGHLIGHT_CUTOFF = 0.5f;
static const float HIGHLIGHT_SCALE  = 1.0f / (1.0f - 0.5f);

// The vertices posed by one weighted sum of bone matrices.
typedef struct {
    float factor[SHINE_MAX_WEIGHTS];
    uint8_t bone[SHINE_MAX_WEIGHTS]; // ascending
    uint8_t active;
    uint16_t count;
} Blend;

// Two uint16_t arrays follow the blends: the number of rigid vertices on each
// bone, then the vertex indices, bone by bone and then blend by blend.
struct ShineActor {
    ShineDynamicMesh mesh;
    const ShineMaterial *material;
    uint32_t highlight_rgb;
    uint16_t bone_count, blend_count;
    Blend blends[];
};

_Static_assert(SHINE_BLOCK_VERTICES <= UINT16_MAX,
               "actor vertex counts fit in uint16_t");

typedef struct {
    uint16_t weight[SHINE_MAX_WEIGHTS];
    uint8_t bone[SHINE_MAX_WEIGHTS];
    uint8_t active;
    uint16_t first; // the first vertex of the blend, or this one if rigid
} CanonWeight;

static unsigned gcd_u(unsigned a, unsigned b)
{
    while (b) {
        unsigned t = a % b;
        a = b;
        b = t;
    }
    return a;
}

// A blended matrix depends only on bone IDs and weight ratios.
// Merge repeated IDs, sort by bone and divide out the common factor
// so equivalent blends share a run.
static bool canonicalize(const ShineWeights *w, CanonWeight *out, unsigned *max_bone)
{
    uint8_t bones[SHINE_MAX_WEIGHTS] = {0};
    unsigned weights[SHINE_MAX_WEIGHTS] = {0};
    unsigned n = 0;
    for (unsigned j = 0; j < SHINE_MAX_WEIGHTS; ++j) {
        if (!w->weight[j])
            continue;
        uint8_t b = w->bone[j];
        if ((unsigned)b + 1u > *max_bone)
            *max_bone = (unsigned)b + 1u;
        bool merged = false;
        for (unsigned k = 0; k < n; ++k) {
            if (bones[k] == b) {
                weights[k] += w->weight[j];
                merged = true;
                break;
            }
        }
        if (!merged) {
            bones[n] = b;
            weights[n] = w->weight[j];
            ++n;
        }
    }
    if (!n)
        return false;

    for (unsigned i = 1; i < n; ++i) {
        uint8_t b = bones[i];
        unsigned wt = weights[i];
        unsigned k = i;
        while (k > 0 && bones[k - 1] > b) {
            bones[k] = bones[k - 1];
            weights[k] = weights[k - 1];
            --k;
        }
        bones[k] = b;
        weights[k] = wt;
    }
    unsigned g = weights[0];
    for (unsigned i = 1; i < n; ++i)
        g = gcd_u(g, weights[i]);

    *out = (CanonWeight){.active = (uint8_t)n};
    for (unsigned i = 0; i < n; ++i) {
        out->bone[i] = bones[i];
        out->weight[i] = (uint16_t)(weights[i] / g);
    }
    return true;
}

static bool same_blend(const CanonWeight *a, const CanonWeight *b)
{
    if (a->active != b->active)
        return false;
    for (unsigned i = 0; i < a->active; ++i) {
        if (a->bone[i] != b->bone[i] || a->weight[i] != b->weight[i])
            return false;
    }
    return true;
}

typedef struct {
    CanonWeight vertex[SHINE_BLOCK_VERTICES];
    unsigned bones, blends;
} ActorLayout;

// Kept out of line so that its two callers, both cold, share one copy.
static __attribute__((noinline)) size_t
measure_actor(const ShineDynamicMesh *mesh, const ShineWeights *weights,
              size_t count, ActorLayout *L)
{
    // The actor borrows immutable strips and draws them without rechecking indices.
    ShineDynamicMesh checked;
    if (!mesh || !weights || count != mesh->vertex_count ||
        !shine_dynamic_mesh_init(&checked, mesh->vertices, count, mesh->strips, mesh->strip_bytes))
        return 0;

    L->bones = L->blends = 0;
    for (unsigned v = 0; v < count; ++v) {
        CanonWeight *w = &L->vertex[v];
        if (!canonicalize(&weights[v], w, &L->bones))
            return 0;
        unsigned first = w->active == 1 ? v : 0;
        while (first < v && !same_blend(&L->vertex[first], w))
            ++first;
        w->first = (uint16_t)first;
        if (w->active > 1 && first == v)
            ++L->blends;
    }
    return sizeof(ShineActor) + L->blends * sizeof(Blend) +
           (L->bones + count) * sizeof(uint16_t);
}

size_t shine_actor_size(const ShineDynamicMesh *mesh, const ShineWeights *weights,
                        size_t weight_count)
{
    ActorLayout L;
    return measure_actor(mesh, weights, weight_count, &L);
}

ShineActor *shine_actor_prepare(void *storage, size_t bytes,
                                const ShineDynamicMesh *mesh,
                                const ShineWeights *weights, size_t weight_count,
                                size_t bone_count, const ShineMaterial *material)
{
    ActorLayout L;
    size_t need = measure_actor(mesh, weights, weight_count, &L);
    if (!need || !storage || ((uintptr_t)storage & (alignof(ShineActor) - 1u)) ||
        bytes < need || L.bones > bone_count || (material && !material->header[0]))
        return NULL;

    ShineActor *a = storage;
    *a = (ShineActor){
        .mesh = *mesh,
        .material = material,
        .bone_count = (uint16_t)L.bones,
        .blend_count = (uint16_t)L.blends,
    };
    uint16_t *rigid_count = (uint16_t *)(a->blends + L.blends);
    uint16_t *index = rigid_count + L.bones;

    // Only the indices change order. Strips and projected points still
    // refer to the original bind vertices.
    for (unsigned b = 0; b < L.bones; ++b) {
        const uint16_t *run = index;
        for (unsigned v = 0; v < weight_count; ++v) {
            if (L.vertex[v].active == 1 && L.vertex[v].bone[0] == b)
                *index++ = (uint16_t)v;
        }
        rigid_count[b] = (uint16_t)(index - run);
    }

    Blend *blend = a->blends;
    for (unsigned v = 0; v < weight_count; ++v) {
        const CanonWeight *w = &L.vertex[v];
        if (w->active == 1 || w->first != v)
            continue;
        const uint16_t *run = index;
        for (unsigned i = v; i < weight_count; ++i) {
            if (L.vertex[i].first == v)
                *index++ = (uint16_t)i;
        }
        *blend = (Blend){.active = w->active, .count = (uint16_t)(index - run)};
        unsigned sum = 0;
        for (unsigned k = 0; k < w->active; ++k)
            sum += w->weight[k];
        float inv_sum = 1.0f / (float)sum;
        for (unsigned k = 0; k < w->active; ++k) {
            blend->bone[k] = w->bone[k];
            blend->factor[k] = (float)w->weight[k] * inv_sum;
        }
        ++blend;
    }
    return a;
}

void shine_actor_set_highlight(ShineActor *actor, uint32_t rgb)
{
    if (actor)
        actor->highlight_rgb = rgb & ACTOR_RGB_MASK;
}

uint32_t shine_actor_highlight(const ShineActor *actor)
{
    return actor ? actor->highlight_rgb : 0;
}

const ShineMaterial *shine_actor_material(const ShineActor *actor)
{
    return actor ? actor->material : NULL;
}

const ShineDynamicMesh *shine_actor_mesh(const ShineActor *actor)
{
    return actor ? &actor->mesh : NULL;
}

// Scale each channel by f in [0, 1] and round to the nearest integer.
static inline uint32_t scale_rgb(uint32_t rgb, float f)
{
    uint32_t r = channel(((rgb >> 16) & ARGB_CHAN_MASK) * f + 0.5f);
    uint32_t g = channel(((rgb >> 8) & ARGB_CHAN_MASK) * f + 0.5f);
    uint32_t b = channel((rgb & ARGB_CHAN_MASK) * f + 0.5f);
    return (r << 16) | (g << 8) | b;
}

typedef struct {
    unsigned count;
    shz_vec3_t dirs[SHINE_MAX_LIGHTS];
    shz_vec3_t colors[SHINE_MAX_LIGHTS];
    shz_vec3_t ambient;
    shz_vec3_t view_dir;
    shz_vec3_t half_dir;
    uint32_t highlight_rgb;
    bool tint_amb;
} ActorLighting;

// Project and shade one run from bind vertices. NULL fallback_bone selects
// rigid bone-local shading; non-NULL supplies the blended fallback bone.
static void project_run(const ShineView *view, const shz_mat4x4_t *cam_model,
                        const shz_mat4x4_t *bone, const shz_mat4x4_t *fallback_bone,
                        const ShineVertex *bind, const uint16_t *indices,
                        unsigned count, const ActorLighting *L,
                        ShineWorkspace *work, unsigned *behind)
{
    shz_xmtrx_load_apply_4x4(cam_model, bone);

    // A rigid bone preserves angles. Rotate each light into bone space
    // once and leave the normals alone. A blend can change their lengths,
    // so blended vertices need individual normal transforms.
    shz_vec3_t local_dirs[SHINE_MAX_LIGHTS] = {0};
    shz_vec3_t local_half = shz_vec3_init(0, 0, 0);
    if (!fallback_bone && L->count >= 1) {
        for (unsigned li = 0; li < L->count; ++li) {
            local_dirs[li] = shz_vec3_normalize_safe(
                shz_vec3_dot3(L->dirs[li], bone->left.xyz, bone->up.xyz, bone->forward.xyz));
        }
        if (L->highlight_rgb) {
            shz_vec3_t lv = shz_vec3_normalize_safe(
                shz_vec3_dot3(L->view_dir, bone->left.xyz, bone->up.xyz, bone->forward.xyz));
            local_half = shz_vec3_normalize_safe(shz_vec3_add(local_dirs[0], lv));
        }
    }

    float cx = view->width * 0.5f, cy = view->height * 0.5f;
    float near_z = view->near_z;
#if SHZ_BACKEND == SHZ_SH4
    const bool alloc_lines = shine_project_p1_aligned((const float *)work->points);
#endif
    for (unsigned i = 0; i < count; ++i) {
        if (i + 2 < count)
            SHZ_PREFETCH(&bind[indices[i + 2]]);
        unsigned vi = indices[i];
        const ShineVertex *src = &bind[vi];
        ShineProjected *dst = &work->points[vi];
#if SHZ_BACKEND == SHZ_SH4
        if (alloc_lines)
            shz_dcache_alloc_line(dst);
#endif

        shz_vec3_t eye = shz_xmtrx_transform_point3(shine_load3(&src->x));
        work->view_xy[vi] = shz_vec2_init(eye.x, eye.y);
        if (__builtin_expect(eye.z >= near_z, 1)) {
            float inv = shz_invf_fsrra(eye.z);
            shine_store4(&dst->point.x, shz_fmaf(eye.x, inv, cx),
                         shz_fmaf(eye.y, inv, cy), eye.z, inv);
        } else {
            shine_store4(&dst->point.x, eye.x, eye.y, eye.z, 0.0f);
            ++*behind;
        }
        shz_vec2_t uv = shine_load2(&src->u);
        shine_store2(&dst->u, uv.x, uv.y);

        uint32_t color = src->argb;
        uint32_t oargb = 0;
        if (L->count >= 1) {
            shz_vec3_t sn = shine_load3(&src->nx);
            shz_vec3_t n_eval;
            const shz_vec3_t *dirs_eval;
            shz_vec3_t half_eval;
            if (fallback_bone) {
                shz_vec3_t mn = shz_vec3_init(
                    bone->col[0].x * sn.x + bone->col[1].x * sn.y + bone->col[2].x * sn.z,
                    bone->col[0].y * sn.x + bone->col[1].y * sn.y + bone->col[2].y * sn.z,
                    bone->col[0].z * sn.x + bone->col[1].z * sn.y + bone->col[2].z * sn.z);
                shz_vec3_t fb = shz_vec3_init(
                    fallback_bone->col[0].x * sn.x + fallback_bone->col[1].x * sn.y + fallback_bone->col[2].x * sn.z,
                    fallback_bone->col[0].y * sn.x + fallback_bone->col[1].y * sn.y + fallback_bone->col[2].y * sn.z,
                    fallback_bone->col[0].z * sn.x + fallback_bone->col[1].z * sn.y + fallback_bone->col[2].z * sn.z);
                n_eval = shz_vec3_normalize_or(mn, shz_vec3_normalize_safe(fb));
                dirs_eval = L->dirs;
                half_eval = L->half_dir;
            } else {
                n_eval = sn;
                dirs_eval = local_dirs;
                half_eval = local_half;
            }

            shz_vec3_t sum = L->ambient;
            float d0 = 0.0f;
            for (unsigned li = 0; li < L->count; ++li) {
                float d = shz_fipr(dirs_eval[li].x, dirs_eval[li].y, dirs_eval[li].z, 0.0f,
                                   n_eval.x, n_eval.y, n_eval.z, 0.0f);
                if (li == 0)
                    d0 = d;
                if (d > 0.0f) {
                    if (d > 1.0f)
                        d = 1.0f;
                    sum = shz_vec3_add(sum, shz_vec3_scale(L->colors[li], d));
                }
            }
            color = tint(color, shz_vec3_saturate(sum));
            if (L->highlight_rgb && d0 > 0.0f) {
                float h = shz_fipr(half_eval.x, half_eval.y, half_eval.z, 0.0f,
                                   n_eval.x, n_eval.y, n_eval.z, 0.0f);
                if (h > HIGHLIGHT_CUTOFF) {
                    if (h > 1.0f)
                        h = 1.0f;
                    float s = (h - HIGHLIGHT_CUTOFF) * HIGHLIGHT_SCALE;
                    s *= s;
                    s *= s;
                    oargb = scale_rgb(L->highlight_rgb, s);
                }
            }
        } else if (L->tint_amb) {
            color = tint(color, L->ambient);
        }
        dst->argb = color;
        dst->oargb = oargb;
    }
}

static void blend_matrix(shz_mat4x4_t *out, const shz_mat4x4_t *pose, const Blend *blend)
{
    const shz_mat4x4_t *m0 = &pose[blend->bone[0]];
    float w0 = blend->factor[0];
    for (unsigned c = 0; c < 4; ++c) {
        out->col[c].x = m0->col[c].x * w0;
        out->col[c].y = m0->col[c].y * w0;
        out->col[c].z = m0->col[c].z * w0;
        out->col[c].w = c == 3 ? 1.0f : 0.0f;
    }
    for (unsigned k = 1; k < blend->active; ++k) {
        const shz_mat4x4_t *mk = &pose[blend->bone[k]];
        float wk = blend->factor[k];
        for (unsigned c = 0; c < 4; ++c) {
            out->col[c].x = shz_fmaf(mk->col[c].x, wk, out->col[c].x);
            out->col[c].y = shz_fmaf(mk->col[c].y, wk, out->col[c].y);
            out->col[c].z = shz_fmaf(mk->col[c].z, wk, out->col[c].z);
        }
    }
}

ShineBlockResult shine_project_actor(const ShineView *view,
                                     const ShineActor *actor,
                                     const shz_mat4x4_t *transform,
                                     const shz_mat4x4_t *pose, size_t bone_count,
                                     bool unlit, ShineWorkspace *work)
{
    if (!view || !actor || !pose || !work || actor->bone_count > bone_count ||
        view->light_count > SHINE_MAX_LIGHTS ||
        !finite_pos(&view->near_z) ||
        !finite_pos(&view->width) || !finite_pos(&view->height) ||
        !finite_pos(&view->focal_x) || !finite_pos(&view->focal_y))
        return SHINE_BLOCK_INVALID;

    // Pre-fold focal scales and actor-to-world transform once per actor.
    shz_mat4x4_t cam_model;
    if (transform) {
        shz_xmtrx_load_apply_4x4(&view->camera, transform);
        shz_xmtrx_store_4x4(&cam_model);
    } else {
        cam_model = view->camera;
    }
    for (unsigned c = 0; c < 4; ++c) {
        cam_model.col[c].x *= view->focal_x;
        cam_model.col[c].y *= -view->focal_y;
    }

    ActorLighting L = {0};
    L.count = unlit ? 0 : view->light_count;
    L.ambient = shz_vec3_saturate(view->ambient);
    L.tint_amb = !unlit && !L.count &&
                 (L.ambient.x != 1.0f || L.ambient.y != 1.0f || L.ambient.z != 1.0f);
    L.highlight_rgb = actor->highlight_rgb;
    for (unsigned li = 0; li < L.count; ++li) {
        shz_vec3_t dir = shz_vec3_normalize_safe(view->lights[li].direction);
        if (transform) {
            dir = shz_vec3_normalize_safe(shz_vec3_dot3(
                dir, transform->left.xyz, transform->up.xyz, transform->forward.xyz));
        }
        L.dirs[li] = dir;
        L.colors[li] = view->lights[li].color;
    }

    // The first light supplies the highlight. A single view direction
    // approximates the direction to the eye across the whole actor.
    if (L.count >= 1 && L.highlight_rgb) {
        shz_vec3_t view_dir = shz_vec3_normalize_safe(shz_vec3_init(
            -view->camera.col[0].z, -view->camera.col[1].z, -view->camera.col[2].z));
        if (transform) {
            view_dir = shz_vec3_normalize_safe(shz_vec3_dot3(
                view_dir, transform->left.xyz, transform->up.xyz, transform->forward.xyz));
        }
        L.view_dir = view_dir;
        L.half_dir = shz_vec3_normalize_safe(shz_vec3_add(L.dirs[0], view_dir));
    }

    const ShineVertex *bind = actor->mesh.vertices;
    const uint16_t *rigid_count = (const uint16_t *)(actor->blends + actor->blend_count);
    const uint16_t *run = rigid_count + actor->bone_count;
    unsigned behind = 0;

    for (unsigned b = 0; b < actor->bone_count; ++b) {
        if (!rigid_count[b])
            continue;
        project_run(view, &cam_model, &pose[b], NULL, bind,
                    run, rigid_count[b], &L, work, &behind);
        run += rigid_count[b];
    }

    shz_mat4x4_t blended_mtx;
    for (unsigned i = 0; i < actor->blend_count; ++i) {
        const Blend *blend = &actor->blends[i];
        blend_matrix(&blended_mtx, pose, blend);
        // If a blended normal cancels, use the highest bone's, as shine_skin does.
        const shz_mat4x4_t *fallback_bone = &pose[blend->bone[blend->active - 1]];
        project_run(view, &cam_model, &blended_mtx, fallback_bone, bind,
                    run, blend->count, &L, work, &behind);
        run += blend->count;
    }

    work->behind = behind;
    work->transformed = actor->mesh.vertex_count;
    return behind == actor->mesh.vertex_count ? SHINE_BLOCK_CULLED : SHINE_BLOCK_VISIBLE;
}
