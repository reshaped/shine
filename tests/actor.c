// Check the exact colors of an actor, lit, highlighted and cut by the near
// plane, then its blended vertices against a skin in double precision.
#include <shine/actor.h>
#include <assert.h>
#include <math.h>
#include <stdlib.h>

static const uint8_t strips[] = {3, 0, 1, 2};
static const ShineWeights weights[3] = {{.weight = {1}}, {.weight = {1}}, {.weight = {1}}};
static const shz_mat4x4_t identity = {
    .elem2D = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}, {0, 0, 0, 1}},
};
static ShineView view = {
    .camera = {.elem2D = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}, {0, 0, 0, 1}}},
    .width = 640, .height = 480, .focal_x = 500, .focal_y = 500, .near_z = 1,
};
static ShineWorkspace work;

static ShineActor *prepare(const ShineDynamicMesh *mesh)
{
    static _Alignas(max_align_t) uint8_t storage[1024];
    ShineActor *actor = shine_actor_prepare(storage, sizeof storage, mesh, weights, 3, 1, NULL);
    assert(actor);
    return actor;
}

static void invalid_strips(void)
{
    const ShineVertex vertices[3] = {0};
    const uint8_t bad[][4] = {{3, 0, 1, 3}, {4, 0, 1, 2}};
    _Alignas(max_align_t) uint8_t storage[1024] = {0};
    for (unsigned i = 0; i < 2; ++i) {
        ShineDynamicMesh mesh = {vertices, bad[i], 3, sizeof bad[i]};
        assert(!shine_actor_size(&mesh, weights, 3));
        assert(!shine_actor_prepare(storage, sizeof storage, &mesh, weights, 3, 1, NULL));
    }
    for (unsigned i = 0; i < sizeof storage; ++i)
        assert(!storage[i]);
}

// Black lights leave the ambient color alone and still raise a highlight.
static void lit(void)
{
    // The normal's cosine to the light and to the eye is 0.75, so the
    // highlight's strength is 0.5 to the fourth power.
    const ShineVertex triangle[3] = {
        {-1, 0, 5, 0.66143783f, 0, -0.75f, 0, 0, 0x802345ff},
        { 1, 0, 5, 0.66143783f, 0, -0.75f, 0, 0, 0x802345ff},
        { 0, 1, 5, 0.66143783f, 0, -0.75f, 0, 0, 0x802345ff},
    };
    const ShineDynamicMesh mesh = {triangle, strips, 3, sizeof strips};
    ShineActor *actor = prepare(&mesh);
    shine_actor_set_highlight(actor, 0x4080ff);
    view.ambient = shz_vec3_init(0, 0.5f, 1);
    for (unsigned lights = 0; lights <= 2; ++lights) {
        view.light_count = lights;
        for (unsigned i = 0; i < lights; ++i)
            view.lights[i].direction = shz_vec3_init(0, 0, -1);
        assert(shine_project_actor(&view, actor, NULL, &identity, 1, false, &work) ==
               SHINE_BLOCK_VISIBLE);
        for (int i = 0; i < 3; ++i) {
            // Lighting truncates 34.5 to 0x22. The highlight rounds 15.9 to 0x10.
            assert(work.points[i].argb == 0x800022ff);
            assert(work.points[i].oargb == (lights ? 0x040810 : 0));
        }

        ShinePipeline pipeline;
        assert(shine_pipeline_init(&pipeline, &view));
        assert(shine_project_dynamic_mesh(&pipeline, &mesh, false, &work) ==
               SHINE_BLOCK_VISIBLE);
        for (int i = 0; i < 3; ++i)
            assert(work.points[i].argb == 0x800022ff);
    }
}

// The plane at Z = 1 cuts both edges a quarter of the way from the back.
static void cut(void)
{
    const ShineVertex triangle[3] = {
        { 0, 0, 0, 0, 0, -1, 0, 0, 0x10ff2003},
        {-1, 0, 4, 0, 0, -1, 0, 0, 0x50003006},
        { 1, 0, 4, 0, 0, -1, 0, 0, 0x50003006},
    };
    const ShineDynamicMesh mesh = {triangle, strips, 3, sizeof strips};
    assert(shine_project_actor(&view, prepare(&mesh), NULL, &identity, 1, true, &work) ==
           SHINE_BLOCK_VISIBLE);
    ShineClip clip;
    assert(shine_clip_workspace_triangle(&view, &work, 0, 1, 2, &clip) == 4);
    // Blue rounds from 3.75 to 4.
    assert(clip.edge[0].argb == 0x20bf2404);
    assert(clip.edge[1].argb == 0x20bf2404);
}

static void skin(const ShineWeights *w, const shz_mat4x4_t *pose,
                 const double in[4], double out[3])
{
    double sum = 0;
    for (int k = 0; k < SHINE_MAX_WEIGHTS; ++k)
        sum += w->weight[k];
    for (int row = 0; row < 3; ++row) {
        out[row] = 0;
        for (int k = 0; k < SHINE_MAX_WEIGHTS; ++k) {
            if (!w->weight[k])
                continue;
            for (int c = 0; c < 4; ++c)
                out[row] += w->weight[k] / sum * pose[w->bone[k]].elem2D[c][row] * in[c];
        }
    }
}

static void blended(void)
{
    // Bones 0 and 3 turn the normal opposite ways.
    static const shz_mat4x4_t pose[4] = {
        {.elem2D = {{1, 0, 0, 0}, {0, -1, 0, 0}, {0, 0, -1, 0}, {0, 0, 5, 1}}},
        {.elem2D = {{0.6f, 0.8f, 0, 0}, {-0.8f, 0.6f, 0, 0}, {0, 0, 1, 0}, {1, 0, 6, 1}}},
        {.elem2D = {{0.8f, 0, 0.6f, 0}, {0, 1, 0, 0}, {-0.6f, 0, 0.8f, 0}, {0, 1, 7, 1}}},
        {.elem2D = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}, {0, 0, 8, 1}}},
    };
    enum { COUNT = 9, SHARED = 3, REPEATED = 4, CANCELED = 5 };
    ShineWeights mixed[COUNT] = {
        {{2, 255}, {255, 0}},
        {{1, 2}, {1, 1}},
        {{1, 2, 3}, {1, 2, 3}},
        [SHARED] = {{2, 1}, {2, 2}},
        [REPEATED] = {{1, 1}, {3, 4}},
        [CANCELED] = {{3, 0}, {1, 1}},
        {{3, 0, 2, 3}, {1, 2, 1, 4}},
        {{3, 1, 0, 2}, {1, 2, 3, 4}},
        {{2}, {1}},
    };
    ShineVertex bind[COUNT];
    for (int i = 0; i < COUNT; ++i)
        bind[i] = (ShineVertex){i - 4, i & 1, i & 2, 0, 0.6f, -0.8f, i, -i, 0xffffffff};
    const ShineDynamicMesh mesh = {bind, strips, COUNT, sizeof strips};

    size_t bytes = shine_actor_size(&mesh, mixed, COUNT);
    void *storage = malloc(bytes);
    assert(!shine_actor_prepare(storage, bytes - 1, &mesh, mixed, COUNT, 4, NULL));
    ShineActor *actor = shine_actor_prepare(storage, bytes, &mesh, mixed, COUNT, 4, NULL);
    assert(actor);

    view.ambient = shz_vec3_init(0, 0, 0);
    view.light_count = 1;
    view.lights[0].direction = shz_vec3_init(0, 0, -1);
    view.lights[0].color = shz_vec3_init(1, 1, 1);
    assert(shine_project_actor(&view, actor, NULL, pose, 4, false, &work) ==
           SHINE_BLOCK_VISIBLE);
    for (int i = 0; i < COUNT; ++i) {
        const ShineProjected *p = &work.points[i];
        double at[3], n[3];
        skin(&mixed[i], pose, (double[]){bind[i].x, bind[i].y, bind[i].z, 1}, at);
        assert(fabs(p->point.x - (320 + 500 * at[0] / at[2])) < 1e-3);
        assert(fabs(p->point.y - (240 - 500 * at[1] / at[2])) < 1e-3);
        assert(fabs(p->point.z - at[2]) < 1e-5);
        assert(p->u == i && p->v == -i);

        skin(&mixed[i], pose, (double[]){0, 0.6, -0.8, 0}, n);
        // The normal that cancels gives way to bone 3's.
        double lit = i == CANCELED ? 0.8 : -n[2] / hypot(hypot(n[0], n[1]), n[2]);
        assert(fabs((p->argb & 0xff) - 255 * fmax(lit, 0)) < 1.01);
    }
    free(storage);

    // 1:1 and 2:2 are one blend, and a bone named twice is rigid. Undo either
    // and the actor needs another blend.
    mixed[SHARED].weight[1] = 3;
    size_t more = shine_actor_size(&mesh, mixed, COUNT);
    assert(more > bytes);
    mixed[REPEATED].bone[1] = 2;
    assert(shine_actor_size(&mesh, mixed, COUNT) > more);
}

static void far_back_clip_and_lighting_parity(void)
{
    // Back vertices at z = -2^30 must not collapse both near-plane cuts to front.
    ShineView v = shine_view(shz_vec3_init(0, 0, 0), shz_vec3_init(0, 0, -1), 90, 640, 480);
    v.focal_x = 320.0f;
    v.focal_y = 320.0f;
    v.near_z = 1.0f;
    ShinePipeline pipe;
    assert(shine_pipeline_init(&pipe, &v));
    static const uint8_t one_tri[] = {3, 0, 1, 2};
    const ShineVertex verts[3] = {
        {-0x1p29f, 0.0f, 0x1p30f, 0, 0, 1, 0, 0, 0xffffffffu},
        { 0x1p29f, 0.0f, 0x1p30f, 0, 0, 1, 1, 0, 0xffffffffu},
        { 0.0f,    0.5f, -1.5f,   0, 0, 1, 0.5f, 1, 0xffffffffu},
    };
    const ShineDynamicMesh mesh = {verts, one_tri, 3, sizeof one_tri};
    assert(shine_project_dynamic_mesh(&pipe, &mesh, true, &work) == SHINE_BLOCK_VISIBLE);
    ShineClip clip;
    unsigned count = shine_clip_workspace_triangle(&v, &work, 0, 1, 2, &clip);
    assert(count == 3);
    assert(fabsf(clip.edge[0].point.x - 400.0f) < 0.05f || fabsf(clip.edge[0].point.x - 240.0f) < 0.05f);
    assert(fabsf(clip.edge[1].point.x - 400.0f) < 0.05f || fabsf(clip.edge[1].point.x - 240.0f) < 0.05f);
    assert(fabsf(clip.edge[0].point.x - clip.edge[1].point.x) > 159.0f);

    // Negative ambient and >1 normal length must match between dynamic mesh and actor.
    ShineView lv = view;
    lv.ambient = shz_vec3_init(-0.5f, 0.5f, 1.5f);
    lv.light_count = 1;
    lv.lights[0].direction = shz_vec3_init(0, 0, -1);
    lv.lights[0].color = shz_vec3_init(0.5f, 0.5f, 0.5f);
    const ShineVertex lit_v[3] = {
        {-1, -1, 5, 0, 0, -2, 0, 0, 0xffffffffu},
        { 1, -1, 5, 0, 0, -2, 1, 0, 0xffffffffu},
        { 0,  1, 5, 0, 0, -2, 0, 1, 0xffffffffu},
    };
    const ShineDynamicMesh lit_mesh = {lit_v, one_tri, 3, sizeof one_tri};
    const ShineWeights rigid[3] = {{{0}, {1}}, {{0}, {1}}, {{0}, {1}}};
    shz_mat4x4_t id;
    shz_mat4x4_init_identity(&id);
    size_t sz = shine_actor_size(&lit_mesh, rigid, 3);
    void *buf = malloc(sz);
    ShineActor *actor = shine_actor_prepare(buf, sz, &lit_mesh, rigid, 3, 1, NULL);
    assert(actor && shine_pipeline_init(&pipe, &lv));
    ShineWorkspace work_mesh, work_actor;
    assert(shine_project_dynamic_mesh(&pipe, &lit_mesh, false, &work_mesh) == SHINE_BLOCK_VISIBLE);
    assert(shine_project_actor(&lv, actor, NULL, &id, 1, false, &work_actor) == SHINE_BLOCK_VISIBLE);
    for (int i = 0; i < 3; ++i)
        assert(work_mesh.points[i].argb == work_actor.points[i].argb);
    free(buf);
}

int main(void)
{
    invalid_strips();
    lit();
    cut();
    blended();
    far_back_clip_and_lighting_parity();
    return 0;
}
