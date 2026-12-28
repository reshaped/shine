// A corner can use a point from an earlier mesh. Check its packet against
// the projection through the owning mesh's camera in double precision.
#include <assert.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "../src/pvr/stream_send.h"
#include <shine/pvr/packet.h>
#include <shine/pvr/uv16.h>

enum { MESHES = 12, MOST_POINTS = 40, STRIPS = 9, LONGEST = 12 };
enum { PLACES = MESHES * (MOST_POINTS + 1), CORNERS = MESHES * STRIPS * LONGEST };
static const float NEAR_Z = 0.1f;

typedef struct {
    float x, y, z;
} Point;

// An interleaved normal doubles the stride between positions.
typedef struct {
    Point at, normal;
} Vertex;

// x and y are screen coordinates in pixels. z is depth in view units.
typedef struct {
    double x, y, z;
} Projected;

typedef struct {
    shz_mat4x4_t camera;
    unsigned count, first; // places[first] holds this mesh's first projected point
    Point points[MOST_POINTS];
    Vertex vertices[MOST_POINTS];
    uint32_t shades[MOST_POINTS];
    ShineStreamRun runs[2 * STRIPS + 1];
} Mesh;

static Mesh meshes[MESHES];
static _Alignas(32) uint32_t headers[MESHES * STRIPS][8];
static _Alignas(8) ShinePointsCorner corners[CORNERS];
static _Alignas(32) ShinePointsPlace places[PLACES];
static _Alignas(32) uint32_t packets[(CORNERS + MESHES * STRIPS) * 8];

static const ShineWorldView screen = {
    .scale_x = 500, .scale_y = 460, .cx = 320, .cy = 240, .near_z = NEAR_Z, .width = 640, .height = 480,
};

static const shz_mat4x4_t identity = {
    .elem2D = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}, {0, 0, 0, 1}},
};

static float random_in(float low, float high)
{
    return low + (high - low) * (float)rand() / (float)RAND_MAX;
}

static unsigned random_below(unsigned limit)
{
    return (unsigned)rand() % limit;
}

static Point random_point(float reach)
{
    return (Point){random_in(-reach, reach), random_in(-reach, reach), random_in(-reach, reach)};
}

// For input coordinates in [-1, 1], each axis adds at most one unit of
// depth in either direction. The transformed depth lies in [z - 3, z + 3].
static shz_mat4x4_t random_camera(float z)
{
    shz_mat4x4_t m = {0};
    for (unsigned c = 0; c < 3; ++c)
        for (unsigned r = 0; r < 3; ++r)
            m.elem2D[c][r] = random_in(-1, 1);
    m.elem2D[3][0] = random_in(-2, 2);
    m.elem2D[3][1] = random_in(-2, 2);
    m.elem2D[3][2] = z;
    m.elem2D[3][3] = 1;
    return m;
}

static Projected project(const Mesh *mesh, Point p)
{
    double v[3];
    for (unsigned r = 0; r < 3; ++r) {
        const float (*m)[4] = mesh->camera.elem2D;
        v[r] = (double)m[0][r] * p.x + (double)m[1][r] * p.y + (double)m[2][r] * p.z + m[3][r];
    }
    return (Projected){screen.cx + screen.scale_x * v[0] / v[2], screen.cy + screen.scale_y * v[1] / v[2],
                   v[2]};
}

static void make_points(Mesh *mesh, unsigned count, float z)
{
    mesh->camera = random_camera(z);
    mesh->count = count;
    for (unsigned i = 0; i < count; ++i) {
        mesh->points[i] = random_point(1);
        mesh->vertices[i] = (Vertex){mesh->points[i], random_point(1)};
        mesh->shades[i] = i & 1 ? (uint32_t)rand() : shine_f32_bits(random_in(0, 1));
    }
}

static size_t project_mesh(const Mesh *mesh, bool use_interleaved, ShinePointsPlace *to)
{
    ShineStreamLens lens = shine_stream_lens(&screen);
    shine_stream_camera(&mesh->camera, &lens);
    if (use_interleaved)
        return shine_points_project(&mesh->vertices->at.x, sizeof(Vertex), mesh->shades, mesh->count, to,
                                    NEAR_Z);
    return shine_points_project(&mesh->points->x, sizeof(Point), mesh->shades, mesh->count, to, NEAR_Z);
}

static ShinePointsCorner corner_of(int point, bool ends_strip)
{
    return (ShinePointsCorner){
        .uv = shine_uv16_pack(random_in(-2, 2), random_in(-2, 2)),
        .control = (ends_strip ? SHINE_PVR_EOL : SHINE_PVR_VERTEX) | ((uint32_t)(16 * point) & 0xffff),
    };
}

// About a third of the corners choose among all meshes built so far,
// including their own. The rest use their own mesh.
static void make_body(void)
{
    ShinePointsCorner *c = corners;
    unsigned headers_used = 0, next = 0;
    for (unsigned n = 0; n < MESHES; ++n) {
        Mesh *mesh = &meshes[n];
        make_points(mesh, 1 + random_below(MOST_POINTS), 5);
        mesh->first = next;
        next += (mesh->count + 1) & ~1u;

        ShineStreamRun *run = mesh->runs;
        for (unsigned strips = random_below(STRIPS); strips; --strips) {
            if (random_below(3) == 0) {
                uint32_t *header = headers[headers_used++];
                for (unsigned i = 0; i < 8; ++i)
                    header[i] = (uint32_t)rand();
                *run++ = (ShineStreamRun){header, NULL};
            }
            const ShinePointsCorner *start = c;
            for (unsigned left = 1 + random_below(LONGEST); left; --left) {
                const Mesh *owner = random_below(3) ? mesh : &meshes[random_below(n + 1)];
                int point = (int)(owner->first + random_below(owner->count)) - (int)mesh->first;
                *c++ = corner_of(point, left == 1);
            }
            *run++ = (ShineStreamRun){start, c};
        }
        *run = (ShineStreamRun){NULL, NULL};
    }
}

// An odd point count leaves one unused slot after the mesh.
static const Mesh *owner_of(unsigned index)
{
    const Mesh *mesh = &meshes[MESHES - 1];
    while (mesh->first > index)
        --mesh;
    assert(index - mesh->first < mesh->count);
    return mesh;
}

static unsigned check_packets(const Mesh *mesh, const uint32_t *end)
{
    const uint32_t *at = packets;
    unsigned borrowed = 0;
    for (const ShineStreamRun *run = mesh->runs; run->first; ++run) {
        if (!run->end) {
            assert(!memcmp(at, run->first, 32));
            at += 8;
            continue;
        }
        for (const ShinePointsCorner *c = run->first; c != run->end; ++c, at += 8) {
            int number = (int16_t)c->control / 16;
            unsigned index = (unsigned)((int)mesh->first + number);
            const Mesh *owner = owner_of(index);
            Projected p = project(owner, owner->points[index - owner->first]);
            bool ends_strip = c + 1 == run->end;
            assert((at[0] & 0xffff0000u) == (ends_strip ? SHINE_PVR_EOL : SHINE_PVR_VERTEX));
            assert(fabs(shine_bits_f32(at[1]) - p.x) < 0.01 && fabs(shine_bits_f32(at[2]) - p.y) < 0.01);
            assert(fabs(shine_bits_f32(at[3]) * p.z - 1) < 1e-5);
            assert(at[4] == c->uv && at[6] == owner->shades[index - owner->first]);
            borrowed += number < 0;
        }
    }
    assert(at == end);
    return borrowed;
}

static void test_bodies(void)
{
    unsigned borrowed = 0;
    for (unsigned body = 0; body < 40; ++body) {
        make_body();
        // Keep earlier projections available for corners with negative point numbers.
        for (const Mesh *mesh = meshes; mesh < meshes + MESHES; ++mesh) {
            assert(!project_mesh(mesh, body & 1, places + mesh->first));
            borrowed += check_packets(mesh, shine_points_send(mesh->runs, packets, places + mesh->first));
        }
    }
    assert(borrowed > 1000);
}

static void test_near_plane(void)
{
    unsigned too_near = 0, past = 0;
    for (unsigned n = 0; n < 400; ++n) {
        Mesh *mesh = meshes;
        make_points(mesh, 1 + random_below(MOST_POINTS), random_in(-2, 2));
        mesh->points[0] = mesh->vertices[0].at = (Point){0, 0, 0};
        // Every fifth mesh puts point 0 just before, on or just past the near plane.
        static const float beside[3] = {0.999f, 1, 1.001f};
        const float *z = n % 5 ? NULL : &beside[n / 5 % 3];
        if (z)
            mesh->camera.elem2D[3][2] = NEAR_Z * *z;
        size_t returned = project_mesh(mesh, n & 1, places), expected = 0;
        if (z)
            assert((places[0].inverse_z < 0) == (*z <= 1));
        for (unsigned i = 0; i < mesh->count; ++i) {
            Projected p = project(mesh, mesh->points[i]);
            bool is_past = p.z > NEAR_Z, is_too_near = places[i].inverse_z < 0;
            if (fabs(p.z - NEAR_Z) > 1e-6)
                assert(is_too_near == !is_past);
            if (is_past && !is_too_near)
                assert(fabs(places[i].x - p.x) < 0.02 * (1 + fabs(p.x) / 100) &&
                       fabs(places[i].y - p.y) < 0.02 * (1 + fabs(p.y) / 100));
            assert(places[i].shade == mesh->shades[i]);
            expected += is_too_near;
        }
        assert(returned == expected);
        too_near += expected;
        past += mesh->count - expected;
    }
    assert(too_near > 1000 && past > 1000);
}

// Squaring this depth overflows a float. Clipping still needs the negative
// inverse_z marker. The input ends after z despite the stride of sizeof(Vertex).
static void test_far_behind(void)
{
    const float xyz[3] = {0, 0, -0x1p65f};
    const uint32_t shade = 0xff112233u;
    const ShineStreamLens lens = shine_stream_lens(&screen);
    shine_stream_camera(&identity, &lens);
    assert(shine_points_project(xyz, sizeof(Vertex), &shade, 1, places, NEAR_Z) == 1);
    assert(places[0].inverse_z == -1.0f && places[0].shade == shade);
}

static void test_intensities(void)
{
    const uint32_t normals[] = {0x7fc00000u, 0x80000000u, 0x001ff000u};
    const float xyz[][3] = {{0, 0, 2}, {1, 0, 2}, {0, 1, 2}};
    const _Alignas(8) ShinePointsCorner strip[] = {
        {0, SHINE_PVR_VERTEX}, {0, SHINE_PVR_VERTEX | 16u}, {0, SHINE_PVR_EOL | 32u},
    };
    const ShineStreamRun runs[] = {shine_points_corners(strip, 3), {NULL, NULL}};
    float shades[3];
    shine_stream_light(normals, shades, 3, shz_vec3_init(0.5f, 0.25f, 0), 0.125f);
    const ShineStreamLens lens = shine_stream_lens(&screen);
    shine_stream_camera(&identity, &lens);
    assert(!shine_points_project(xyz[0], sizeof xyz[0], shades, 3, places, NEAR_Z));
    assert(shine_points_send(runs, packets, places) == packets + 24);
    for (unsigned i = 0; i < 3; ++i)
        assert(packets[8 * i + 6] == shine_f32_bits(shades[i]));
}

static void test_empty_list(void)
{
    const ShineStreamRun end = {NULL, NULL};
    assert(shine_points_send(&end, packets, places) == packets);
}

int main(void)
{
    test_empty_list();
    test_bodies();
    test_near_plane();
    test_far_behind();
    test_intensities();
    return 0;
}
