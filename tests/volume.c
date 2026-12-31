// Extrude a cube away from random lights and view the volume from random eyes,
// every other one inside it. Each volume must be closed, and must hold exactly
// the points that the cube shades.
#include <shine/mesh.h>
#include <shine/volume.h>
#include <assert.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

enum { CORNERS = 8, FACES = 12, LAYOUTS = 3 };

// The cube reaches from -1 to 1. Bits 0, 1 and 2 of a corner's index choose its
// side in x, y and z.
static const uint16_t cube[3 * FACES] = {
    0, 2, 1, 1, 2, 3, 4, 5, 6, 5, 7, 6, 0, 1, 4, 1, 5, 4,
    2, 6, 3, 3, 6, 7, 0, 4, 2, 2, 4, 6, 1, 3, 5, 3, 7, 5,
};
static const ShineCaster *caster;

// The corners as bare positions, with normals and as whole vertices. The bytes
// after each position are NaN, since nothing may read them.
static const size_t strides[LAYOUTS] = {12, 24, sizeof(ShineVertex)};
static _Alignas(4) uint8_t records[LAYOUTS][CORNERS * sizeof(ShineVertex)];

// to_light is in the cube's own space. The shadow extends from the cube by
// -reach * to_light.
typedef struct {
    ShineView view;
    shz_mat4x4_t model;
    shz_vec3_t to_light;
    float reach;
} Scene;

static float random_in(float low, float high)
{
    return low + (high - low) * (float)rand() / (float)RAND_MAX;
}

static shz_vec3_t random_point(float half)
{
    return shz_vec3_init(random_in(-half, half), random_in(-half, half), random_in(-half, half));
}

// Take a point of a cube that reaches from -half to half, and move it down the
// shadow by a random part of its length.
static shz_vec3_t random_near(const Scene *scene, float half)
{
    return shz_vec3_add(random_point(half),
                        shz_vec3_scale(scene->to_light, -random_in(0, scene->reach)));
}

typedef enum { LIT, SHADED, TOO_CLOSE } Shade;

// Follow the line from p toward the light, with to_light as the unit. The cube
// shades p if the line leaves it after p and within reach. TOO_CLOSE marks a
// point whose answer hangs on a length under 0.01.
static Shade shade(const Scene *scene, shz_vec3_t p)
{
    double enter = -1e9, leave = 1e9;
    for (int axis = 0; axis < 3; ++axis) {
        double a = (-1 - p.e[axis]) / (double)scene->to_light.e[axis];
        double b = (1 - p.e[axis]) / (double)scene->to_light.e[axis];
        enter = fmax(enter, fmin(a, b));
        leave = fmin(leave, fmax(a, b));
    }
    if (fmin(fabs(leave - enter), fmin(fabs(leave), fabs(leave - scene->reach))) < 0.01)
        return TOO_CLOSE;
    return enter < leave && leave > 0 && leave < scene->reach ? SHADED : LIT;
}

// About half of the models mirror the cube.
static Scene random_scene(bool eye_in_shadow)
{
    Scene scene = {.to_light = random_point(1), .reach = random_in(1, 5)};
    shz_mat4x4_t *m = &scene.model;
    do {
        m->left = shz_vec3_vec4(random_point(1), 0);
        m->up = shz_vec3_vec4(random_point(1), 0);
        m->forward = shz_vec3_vec4(random_point(1), 0);
    } while (fabsf(shz_vec3_dot(shz_vec3_cross(m->left.xyz, m->up.xyz), m->forward.xyz)) < 0.2f);
    m->pos = shz_vec3_vec4(random_point(4), 1);

    shz_vec3_t eye;
    do
        eye = random_near(&scene, eye_in_shadow ? 1 : 8);
    while (eye_in_shadow && shade(&scene, eye) != SHADED);
    scene.view = shine_view(shz_mat4x4_transform_point3(m, eye),
                            shz_mat4x4_transform_point3(m, random_near(&scene, 8)), 70, 640, 480);
    return scene;
}

static bool extrude(ShineShadow *out, void *storage, size_t bytes, const Scene *scene, int layout)
{
    shz_vec3_t to_light = shz_mat4x4_transform_vec3(&scene->model, scene->to_light);
    return shine_volume(out, storage, bytes, caster, records[layout], strides[layout],
                        &scene->model, &scene->view, to_light,
                        scene->reach * shz_vec3_magnitude(to_light));
}

static const ShineShadowPoint *corner(const ShineShadow *s, size_t i)
{
    return &s->points[s->indices[i]];
}

// Compare points and not indices, as each cut face adds its own points.
static bool same_point(const ShineShadowPoint *a, const ShineShadowPoint *b)
{
    return !memcmp(a, b, sizeof *a);
}

static bool same_volume(const ShineShadow *a, const ShineShadow *b)
{
    if (a->triangle_count != b->triangle_count)
        return false;
    for (size_t i = 0; i < 3 * a->triangle_count; ++i)
        if (!same_point(corner(a, i), corner(b, i)))
            return false;
    return true;
}

// In a closed volume every edge occurs an even number of times. An edge between
// equal points has no length and doesn't count.
static bool closed(const ShineShadow *s)
{
    size_t corners = 3 * s->triangle_count;
    for (size_t i = 0; i < corners; ++i) {
        const ShineShadowPoint *a = corner(s, i), *b = corner(s, i % 3 == 2 ? i - 2 : i + 1);
        unsigned uses = 0;
        for (size_t j = 0; j < corners; ++j) {
            const ShineShadowPoint *c = corner(s, j), *d = corner(s, j % 3 == 2 ? j - 2 : j + 1);
            uses += (same_point(a, c) && same_point(b, d)) ||
                    (same_point(a, d) && same_point(b, c));
        }
        if (uses % 2 && !same_point(a, b))
            return false;
    }
    return true;
}

// Twice the signed area of the triangle a, b, (x, y).
static double area(const ShineShadowPoint *a, const ShineShadowPoint *b, double x, double y)
{
    return (a->x - x) * (b->y - y) - (b->x - x) * (a->y - y);
}

// A volume holds a point if an odd number of its faces are in front of it.
static bool holds(const ShineShadow *s, double x, double y, double inv_z)
{
    bool odd = false;
    for (size_t i = 0; i < 3 * s->triangle_count; i += 3) {
        const ShineShadowPoint *a = corner(s, i), *b = corner(s, i + 1), *c = corner(s, i + 2);
        double u = area(b, c, x, y), v = area(c, a, x, y), w = area(a, b, x, y);
        if ((u < 0) == (v < 0) && (v < 0) == (w < 0))
            odd ^= (u * a->inv_z + v * b->inv_z + w * c->inv_z) / (u + v + w) > inv_z;
    }
    return odd;
}

static void random_volumes(void)
{
    size_t size = shine_volume_size(caster);
    void *storage = malloc(size), *spare = malloc(size);
    unsigned seen[] = {[LIT] = 0, [SHADED] = 0, [TOO_CLOSE] = 0}, empty = 0;
    for (int n = 0; n < 4000; ++n) {
        Scene scene = random_scene(n % 2);
        ShineShadow volume, other;
        assert(extrude(&volume, storage, size, &scene, 0));
        for (int layout = 1; layout < LAYOUTS; ++layout) {
            assert(extrude(&other, spare, size, &scene, layout));
            assert(same_volume(&other, &volume));
        }
        // Less storage gives the same volume or none.
        if (extrude(&other, spare, (size_t)rand() % size, &scene, 0))
            assert(same_volume(&other, &volume));

        assert(closed(&volume));
        empty += !volume.triangle_count;
        const ShineView *view = &scene.view;
        for (int i = 0; i < 50; ++i) {
            shz_vec3_t p = random_near(&scene, 1.5f);
            shz_vec3_t at = shz_mat4x4_transform_point3(
                &view->camera, shz_mat4x4_transform_point3(&scene.model, p));
            Shade expected = shade(&scene, p);
            if (expected == TOO_CLOSE || at.z < 1.01f * view->near_z)
                continue;
            double inv_z = 1.0 / at.z;
            double x = view->width / 2 + view->focal_x * at.x * inv_z;
            double y = view->height / 2 - view->focal_y * at.y * inv_z;
            assert(holds(&volume, x, y, inv_z) == (expected == SHADED));
            ++seen[expected];
        }
    }
    assert(seen[LIT] > 10000 && seen[SHADED] > 10000 && empty);
    free(storage);
    free(spare);
}

// The cube is clear of the near plane, with the light straight above. Its two lit
// faces make four triangles, and the four edges around them make eight.
static void storage_limits(void)
{
    enum { ENOUGH = 24 * CORNERS + 25 * FACES };
    const ShineView view = shine_view(shz_vec3_init(0, 0, 9), shz_vec3_init(0, 0, 0), 70, 640, 480);
    const shz_vec3_t up = shz_vec3_init(0, 1, 0);
    const uint8_t *at = records[0];
    _Alignas(4) uint8_t storage[ENOUGH + 4];
    ShineShadow s;
    assert(shine_volume(&s, storage, ENOUGH, caster, at, 12, NULL, &view, up, 3));
    assert(s.triangle_count == 12 && closed(&s));

    s.triangle_count = 99;
    assert(!shine_volume(&s, storage, ENOUGH - 1, caster, at, 12, NULL, &view, up, 3));
    assert(!shine_volume(&s, storage + 2, ENOUGH, caster, at, 12, NULL, &view, up, 3));
    assert(!shine_volume(&s, storage, ENOUGH, caster, NULL, 12, NULL, &view, up, 3));
    assert(!shine_volume(&s, storage, ENOUGH, caster, at + 2, 12, NULL, &view, up, 3));
    assert(!shine_volume(&s, storage, ENOUGH, caster, at, 14, NULL, &view, up, 3));

    // Infinity, NaN and zero fail anywhere. FLT_MAX fails as a direction, since
    // the square of its length overflows.
    const uint32_t bits[] = {0x7f800000, 0x7fc00000, 0, 0x7f7fffff};
    for (int i = 0; i < 4; ++i) {
        float bad;
        memcpy(&bad, &bits[i], sizeof bad);
        const shz_vec3_t to_light = shz_vec3_init(0, bad, 0);
        assert(!shine_volume(&s, storage, ENOUGH, caster, at, 12, NULL, &view, to_light, 3));
        assert(i == 3 || !shine_volume(&s, storage, ENOUGH, caster, at, 12, NULL, &view, up, bad));
        if (i < 3) {
            ShineView bad_v = view;
            bad_v.width = bad;
            assert(!shine_volume(&s, storage, ENOUGH, caster, at, 12, NULL, &bad_v, up, 3));
            bad_v = view;
            bad_v.height = bad;
            assert(!shine_volume(&s, storage, ENOUGH, caster, at, 12, NULL, &bad_v, up, 3));
            bad_v = view;
            bad_v.focal_x = bad;
            assert(!shine_volume(&s, storage, ENOUGH, caster, at, 12, NULL, &bad_v, up, 3));
            bad_v = view;
            bad_v.focal_y = bad;
            assert(!shine_volume(&s, storage, ENOUGH, caster, at, 12, NULL, &bad_v, up, 3));
        }
    }
    assert(s.triangle_count == 99);

    // Far-back diagonal extrusion across near_z must stay closed without collapsing or overflowing.
    const ShineView close = shine_view(shz_vec3_init(0, 0, -2.0005f), shz_vec3_init(0, 0, 0), 70, 640, 480);
    const shz_vec3_t diag = shz_vec3_init(0.3f, 0.2f, 1.0f);
    size_t full = shine_volume_size(caster);
    void *big = malloc(full);
    assert(big);
    assert(shine_volume(&s, big, full, caster, at, 12, NULL, &close, diag, 0x1p30f));
    assert(closed(&s));
    assert(shine_volume(&s, big, full, caster, at, 12, NULL, &close, diag, 0x1p65f));
    assert(closed(&s));
    free(big);
}

// Every edge must join two faces that agree on which side is out.
static void unusable_meshes(void *storage, size_t bytes)
{
    uint16_t turned[3 * FACES];
    memcpy(turned, cube, sizeof turned);
    turned[0] = cube[1];
    turned[1] = cube[0];
    assert(!shine_caster_prepare(storage, bytes, CORNERS, turned, FACES));
    assert(!shine_caster_prepare(storage, bytes, CORNERS, cube, FACES - 2));
}

int main(void)
{
    size_t bytes = shine_caster_size(CORNERS, FACES);
    void *storage = malloc(bytes);
    unusable_meshes(storage, bytes);
    assert(!shine_caster_prepare(storage, bytes - 1, CORNERS, cube, FACES));
    caster = shine_caster_prepare(storage, bytes, CORNERS, cube, FACES);
    assert(caster);

    memset(records, 0xff, sizeof records);
    for (int layout = 0; layout < LAYOUTS; ++layout) {
        for (int i = 0; i < CORNERS; ++i) {
            const float at[3] = {i & 1 ? 1 : -1, i & 2 ? 1 : -1, i & 4 ? 1 : -1};
            memcpy(records[layout] + i * strides[layout], at, sizeof at);
        }
    }
    random_volumes();
    storage_limits();
    free(storage);
}
