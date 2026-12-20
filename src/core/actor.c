// Packed actor bone runs and single-pass bind-to-workspace projection.
// Preparation owns the packed layout; projection scatters to original indices.
#include <shine/actor.h>
#include <sh4zam/shz_mem.h>
#include <sh4zam/shz_scalar.h>
#include <sh4zam/shz_xmtrx.h>
#include <stdalign.h>
#include <string.h>

enum {
    ACTOR_SECTION_ALIGN = 4u,
    ACTOR_RGB_MASK      = 0x00ffffffu,
    ACTOR_ALPHA_MASK    = 0xff000000u,
    ACTOR_CHAN_MASK     = 0xffu,
    GROUP_RIGID         = -1,
    GROUP_RARE          = -2
};

static const float HIGHLIGHT_CUTOFF = 0.5f;
static const float HIGHLIGHT_SCALE  = 1.0f / (1.0f - 0.5f);

typedef struct {
    uint16_t first, count;
} Span;

typedef struct {
    float factor[SHINE_MAX_WEIGHTS];
    uint8_t bone[SHINE_MAX_WEIGHTS];
    uint16_t first, count;
    uint8_t active;
    uint8_t pad[3];
} TupleRun;

typedef struct {
    float factor[SHINE_MAX_WEIGHTS];
    uint8_t bone[SHINE_MAX_WEIGHTS];
    uint16_t vertex;
    uint8_t active;
    uint8_t pad;
} BlendedVertex;

struct ShineActor {
    ShineDynamicMesh mesh;
    const ShineMaterial *material;
    uint32_t highlight_rgb;
    uint16_t bone_count;
    uint16_t tuple_count;
    uint16_t blended_count;
    uint16_t pad;
};

_Static_assert(SHINE_BLOCK_VERTICES <= UINT16_MAX,
               "actor vertex counts fit in uint16_t");
_Static_assert(alignof(Span) <= ACTOR_SECTION_ALIGN &&
               alignof(TupleRun) <= ACTOR_SECTION_ALIGN &&
               alignof(BlendedVertex) <= ACTOR_SECTION_ALIGN &&
               alignof(uint16_t) <= ACTOR_SECTION_ALIGN &&
               alignof(ShineActor) >= ACTOR_SECTION_ALIGN,
               "packed actor sections fit ACTOR_SECTION_ALIGN");

typedef struct {
    uint16_t weight[SHINE_MAX_WEIGHTS];
    uint8_t bone[SHINE_MAX_WEIGHTS];
    uint8_t active;
} CanonWeight;

typedef struct {
    size_t bones_off;
    size_t tuples_off;
    size_t rare_off;
    size_t indices_off;
    size_t total;
} ActorOffsets;

static inline size_t align_section(size_t off)
{
    return (off + (ACTOR_SECTION_ALIGN - 1u)) & ~(size_t)(ACTOR_SECTION_ALIGN - 1u);
}

static inline ActorOffsets actor_offsets(unsigned bones, unsigned tuples,
                                         unsigned rare, unsigned indexed)
{
    ActorOffsets o;
    o.bones_off = align_section(sizeof(ShineActor));
    o.tuples_off = align_section(o.bones_off + (size_t)bones * sizeof(Span));
    o.rare_off = align_section(o.tuples_off + (size_t)tuples * sizeof(TupleRun));
    o.indices_off = align_section(o.rare_off + (size_t)rare * sizeof(BlendedVertex));
    o.total = align_section(o.indices_off + (size_t)indexed * sizeof(uint16_t));
    return o;
}

static inline const Span *actor_bone_spans_c(const ShineActor *a, const ActorOffsets *o)
{
    return (const Span *)((const uint8_t *)a + o->bones_off);
}

static inline const TupleRun *actor_tuples_c(const ShineActor *a, const ActorOffsets *o)
{
    return (const TupleRun *)((const uint8_t *)a + o->tuples_off);
}

static inline const BlendedVertex *actor_blended_c(const ShineActor *a, const ActorOffsets *o)
{
    return (const BlendedVertex *)((const uint8_t *)a + o->rare_off);
}

static inline const uint16_t *actor_indices_c(const ShineActor *a, const ActorOffsets *o)
{
    return (const uint16_t *)((const uint8_t *)a + o->indices_off);
}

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

static bool same_tuple(const CanonWeight *a, const CanonWeight *b)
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
    unsigned bones, tuples, rigid_verts, tuple_verts, rare_verts;
    ActorOffsets offsets;
} ActorLayout;

// Classify every vertex once: rigid, shared multi-bone tuple, or rare vertex.
static size_t measure_actor(const ShineDynamicMesh *mesh, const ShineWeights *weights,
                            size_t count, CanonWeight *canon,
                            int16_t *group, ActorLayout *L)
{
    if (!mesh || !mesh->vertices || !mesh->strips || !weights ||
        mesh->vertex_count < 3 || mesh->vertex_count > SHINE_BLOCK_VERTICES ||
        count != mesh->vertex_count)
        return 0;

    *L = (ActorLayout){0};
    for (size_t i = 0; i < count; ++i) {
        if (!canonicalize(&weights[i], &canon[i], &L->bones))
            return 0;
        group[i] = GROUP_RARE;
    }

    bool claimed[SHINE_BLOCK_VERTICES] = {false};
    for (size_t i = 0; i < count; ++i) {
        if (canon[i].active == 1) {
            ++L->rigid_verts;
            group[i] = GROUP_RIGID;
            claimed[i] = true;
            continue;
        }
        if (claimed[i])
            continue;
        unsigned matches = 1;
        for (size_t j = i + 1; j < count; ++j) {
            if (!claimed[j] && same_tuple(&canon[i], &canon[j]))
                ++matches;
        }
        // Two or more vertices sharing a multi-bone tuple amortize one 3x4 blend.
        if (matches >= 2) {
            int16_t tid = (int16_t)L->tuples++;
            L->tuple_verts += matches;
            for (size_t j = i; j < count; ++j) {
                if (!claimed[j] && same_tuple(&canon[i], &canon[j])) {
                    claimed[j] = true;
                    group[j] = tid;
                }
            }
        } else {
            ++L->rare_verts;
            group[i] = GROUP_RARE;
            claimed[i] = true;
        }
    }

    L->offsets = actor_offsets(L->bones, L->tuples, L->rare_verts,
                               L->rigid_verts + L->tuple_verts);
    return L->offsets.total;
}

size_t shine_actor_size(const ShineDynamicMesh *mesh, const ShineWeights *weights,
                        size_t weight_count)
{
    CanonWeight canon[SHINE_BLOCK_VERTICES];
    int16_t group[SHINE_BLOCK_VERTICES];
    ActorLayout L;
    return measure_actor(mesh, weights, weight_count, canon, group, &L);
}

ShineActor *shine_actor_prepare(void *storage, size_t bytes,
                                const ShineDynamicMesh *mesh,
                                const ShineWeights *weights, size_t weight_count,
                                size_t bone_count, const ShineMaterial *material)
{
    CanonWeight canon[SHINE_BLOCK_VERTICES];
    int16_t group[SHINE_BLOCK_VERTICES];
    ActorLayout L;
    size_t need = measure_actor(mesh, weights, weight_count, canon, group, &L);
    if (!need || !storage || ((uintptr_t)storage & (alignof(ShineActor) - 1u)) ||
        bytes < need || L.bones > bone_count || (material && !material->header[0]))
        return NULL;

    uint8_t *base = (uint8_t *)storage;
    memset(base, 0, need);
    ShineActor *a = (ShineActor *)base;
    a->mesh = *mesh;
    a->material = material;
    a->bone_count = (uint16_t)L.bones;
    a->tuple_count = (uint16_t)L.tuples;
    a->blended_count = (uint16_t)L.rare_verts;

    Span *bones = (Span *)(base + L.offsets.bones_off);
    TupleRun *tuples = (TupleRun *)(base + L.offsets.tuples_off);
    BlendedVertex *rare = (BlendedVertex *)(base + L.offsets.rare_off);
    uint16_t *idx = (uint16_t *)(base + L.offsets.indices_off);

    // Only the indices change order. Strips and projected points still
    // refer to the original bind vertices.
    uint16_t cursor = 0;
    for (unsigned b = 0; b < L.bones; ++b) {
        bones[b].first = cursor;
        for (unsigned v = 0; v < mesh->vertex_count; ++v) {
            if (group[v] == GROUP_RIGID && canon[v].bone[0] == b)
                idx[cursor++] = (uint16_t)v;
        }
        bones[b].count = (uint16_t)(cursor - bones[b].first);
    }

    // Every member has the same weight ratios, so the first supplies
    // the normalized factors for the entire run.
    for (unsigned t = 0; t < L.tuples; ++t) {
        TupleRun *tr = &tuples[t];
        tr->first = cursor;
        bool seeded = false;
        for (unsigned v = 0; v < mesh->vertex_count; ++v) {
            if (group[v] != (int16_t)t)
                continue;
            if (!seeded) {
                unsigned sum = 0;
                for (unsigned k = 0; k < canon[v].active; ++k)
                    sum += canon[v].weight[k];
                float inv_sum = 1.0f / (float)sum;
                tr->active = canon[v].active;
                for (unsigned k = 0; k < canon[v].active; ++k) {
                    tr->bone[k] = canon[v].bone[k];
                    tr->factor[k] = (float)canon[v].weight[k] * inv_sum;
                }
                seeded = true;
            }
            idx[cursor++] = (uint16_t)v;
        }
        tr->count = (uint16_t)(cursor - tr->first);
    }

    // A unique blend carries its vertex index directly, saving a run descriptor.
    unsigned ri = 0;
    for (unsigned v = 0; v < mesh->vertex_count; ++v) {
        if (group[v] != GROUP_RARE)
            continue;
        unsigned sum = 0;
        for (unsigned k = 0; k < canon[v].active; ++k)
            sum += canon[v].weight[k];
        float inv_sum = 1.0f / (float)sum;
        BlendedVertex *bv = &rare[ri++];
        bv->vertex = (uint16_t)v;
        bv->active = canon[v].active;
        for (unsigned k = 0; k < canon[v].active; ++k) {
            bv->bone[k] = canon[v].bone[k];
            bv->factor[k] = (float)canon[v].weight[k] * inv_sum;
        }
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

// Read IEEE-754 bits directly so -ffast-math cannot assume finiteness.
static inline bool finite_pos(const float *p)
{
    uint32_t bits;
    memcpy(&bits, p, sizeof bits);
    return (bits - 1u) < 0x7f7fffffu;
}

static inline uint32_t scale_rgb(uint32_t rgb, float f)
{
    if (!(f > 0.0f))
        return 0;
    if (f > 1.0f)
        f = 1.0f;
    uint32_t r = (uint32_t)(((rgb >> 16) & ACTOR_CHAN_MASK) * f + 0.5f);
    uint32_t g = (uint32_t)(((rgb >> 8) & ACTOR_CHAN_MASK) * f + 0.5f);
    uint32_t b = (uint32_t)((rgb & ACTOR_CHAN_MASK) * f + 0.5f);
    if (r > ACTOR_CHAN_MASK) r = ACTOR_CHAN_MASK;
    if (g > ACTOR_CHAN_MASK) g = ACTOR_CHAN_MASK;
    if (b > ACTOR_CHAN_MASK) b = ACTOR_CHAN_MASK;
    return (r << 16) | (g << 8) | b;
}

static inline uint32_t tint_argb(uint32_t argb, shz_vec3_t rgb)
{
    uint32_t r = (uint32_t)(rgb.x * ((argb >> 16) & ACTOR_CHAN_MASK));
    uint32_t g = (uint32_t)(rgb.y * ((argb >> 8) & ACTOR_CHAN_MASK));
    uint32_t b = (uint32_t)(rgb.z * (argb & ACTOR_CHAN_MASK));
    return (argb & ACTOR_ALPHA_MASK) | (r << 16) | (g << 8) | b;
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

// When blended normals cancel, fall back to the highest active bone ID,
// matching shine_skin's sorted-bone finish order.
static inline uint8_t fallback_bone_index(const uint8_t bones[SHINE_MAX_WEIGHTS],
                                          unsigned active)
{
    return bones[active - 1u];
}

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
    for (unsigned i = 0; i < count; ++i) {
        if (i + 2 < count)
            SHZ_PREFETCH(&bind[indices[i + 2]]);
        unsigned vi = indices[i];
        const ShineVertex *src = &bind[vi];
        ShineProjected *dst = &work->points[vi];
#if SHZ_BACKEND == SHZ_SH4 && !defined(SHINE_OCRAM)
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
                if (d > 0.0f)
                    sum = shz_vec3_add(sum, shz_vec3_scale(L->colors[li], d));
            }
            color = tint_argb(color, shz_vec3_saturate(sum));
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
            color = tint_argb(color, L->ambient);
        }
        dst->argb = color;
        dst->oargb = oargb;
    }
}

static void blend_matrix(shz_mat4x4_t *out, const shz_mat4x4_t *pose,
                         const uint8_t bones[SHINE_MAX_WEIGHTS],
                         const float factors[SHINE_MAX_WEIGHTS],
                         unsigned active)
{
    const shz_mat4x4_t *m0 = &pose[bones[0]];
    float w0 = factors[0];
    for (unsigned c = 0; c < 4; ++c) {
        out->col[c].x = m0->col[c].x * w0;
        out->col[c].y = m0->col[c].y * w0;
        out->col[c].z = m0->col[c].z * w0;
        out->col[c].w = c == 3 ? 1.0f : 0.0f;
    }
    for (unsigned k = 1; k < active; ++k) {
        const shz_mat4x4_t *mk = &pose[bones[k]];
        float wk = factors[k];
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

    ActorOffsets off = actor_offsets(actor->bone_count, actor->tuple_count,
                                     actor->blended_count, 0);
    const Span *bones = actor_bone_spans_c(actor, &off);
    const TupleRun *tuples = actor_tuples_c(actor, &off);
    const BlendedVertex *rare = actor_blended_c(actor, &off);
    const uint16_t *idx = actor_indices_c(actor, &off);
    const ShineVertex *bind = actor->mesh.vertices;
    unsigned behind = 0;

    for (unsigned b = 0; b < actor->bone_count; ++b) {
        if (!bones[b].count)
            continue;
        project_run(view, &cam_model, &pose[b], NULL, bind,
                    idx + bones[b].first, bones[b].count, &L, work, &behind);
    }

    shz_mat4x4_t blended_mtx;
    for (unsigned t = 0; t < actor->tuple_count; ++t) {
        const TupleRun *tr = &tuples[t];
        blend_matrix(&blended_mtx, pose, tr->bone, tr->factor, tr->active);
        const shz_mat4x4_t *fb = &pose[fallback_bone_index(tr->bone, tr->active)];
        project_run(view, &cam_model, &blended_mtx, fb, bind,
                    idx + tr->first, tr->count, &L, work, &behind);
    }

    for (unsigned r = 0; r < actor->blended_count; ++r) {
        const BlendedVertex *bv = &rare[r];
        blend_matrix(&blended_mtx, pose, bv->bone, bv->factor, bv->active);
        const shz_mat4x4_t *fb = &pose[fallback_bone_index(bv->bone, bv->active)];
        project_run(view, &cam_model, &blended_mtx, fb, bind,
                    &bv->vertex, 1, &L, work, &behind);
    }

    work->behind = behind;
    work->transformed = actor->mesh.vertex_count;
    return behind == actor->mesh.vertex_count ? SHINE_BLOCK_CULLED : SHINE_BLOCK_VISIBLE;
}
