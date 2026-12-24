// Lay random strips out as streams, and look at them from all around. A plain
// projection of every triangle says what has to be sent, and where to.
#include <assert.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "../src/pvr/stream_send.h"
#include <shine/pvr/header.h>
#include <shine/pvr/uv16.h>

enum { CHUNKS = 40, CLUSTERS = 6, STRIPS = 6, LONGEST = 10 };
enum { ENDS = 20, SHADES = 60 }; // a table's shades below 0, and all of them
enum { MOST = CHUNKS * CLUSTERS * STRIPS * LONGEST };

static ShineStreamCorner corners[MOST];
static _Alignas(8) ShineStreamPlane planes[CHUNKS][CLUSTERS];
static _Alignas(32) ShineStreamChunk chunks[CHUNKS];
static _Alignas(32) uint32_t packets[(MOST + CHUNKS) * 8];
static ShineStreamRun runs[CHUNKS * (CLUSTERS + 1) + 1];

typedef struct {
    double x, y, z;
} Point;

// Three corners in a row of a strip. Every second triangle of a strip winds the
// other way, and those are odd.
typedef struct {
    const ShineStreamCorner *corners;
    bool odd;
} Triangle;

static double random_in(double low, double high)
{
    return low + (high - low) * rand() / RAND_MAX;
}

static double dot(Point a, Point b)
{
    return a.x * b.x + a.y * b.y + a.z * b.z;
}

static Point cross(Point a, Point b)
{
    return (Point){a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}

static Point scaled(double t, Point a)
{
    return (Point){t * a.x, t * a.y, t * a.z};
}

static Point add_scaled(Point a, double t, Point b)
{
    return (Point){a.x + t * b.x, a.y + t * b.y, a.z + t * b.z};
}

static Point unit(Point a)
{
    return scaled(1 / sqrt(dot(a, a)), a);
}

static Point random_unit(void)
{
    Point p = {random_in(-1, 1), random_in(-1, 1), random_in(-1, 1)};
    return dot(p, p) > 0.01 ? unit(p) : random_unit();
}

static Point place(const ShineStreamCorner *c)
{
    return (Point){c->x, c->y, c->z};
}

static unsigned count_of(const ShineStreamPlane *plane)
{
    return shine_f32_bits(plane->d) & 0xff;
}

// Returns how many triangles it lists.
static unsigned list_triangles(const ShineStreamCorner *first, const ShineStreamCorner *end,
                               Triangle *triangles)
{
    unsigned count = 0;
    bool odd = false;
    for (const ShineStreamCorner *c = first; c < end; ++c) {
        if (c->shade < 0) {
            odd = false;
        } else if (c[1].shade >= 0) {
            triangles[count++] = (Triangle){c, odd};
            odd = !odd;
        }
    }
    return count;
}

// The unit normal, on the side from which the triangle is clockwise.
static Point normal(Triangle t)
{
    Point a = place(t.corners);
    Point n = cross(add_scaled(place(t.corners + 2), -1, a), add_scaled(place(t.corners + 1), -1, a));
    return scaled((t.odd ? -1 : 1) / sqrt(dot(n, n)), n);
}

// A patch of strips around axis. Rough is how far their corners leave a plane,
// and 0 makes it flat. Returns the corner after the last.
static ShineStreamCorner *lay_strips(ShineStreamCorner *c, Point middle, Point axis, double rough)
{
    Point across = unit(cross(axis, random_unit())), down = cross(across, axis);
    unsigned strips = 1 + (unsigned)rand() % STRIPS;
    for (unsigned s = 0; s < strips; ++s) {
        unsigned count = 3 + (unsigned)rand() % (LONGEST - 2);
        for (unsigned i = 0; i < count; ++i, ++c) {
            Point p = add_scaled(middle, 700.0 * (i >> 1), across);
            p = add_scaled(p, 700.0 * (s + (i & 1)), down);
            p = add_scaled(p, rough * random_in(-700, 700), axis);
            int number = i + 1 == count ? -1 - rand() % ENDS : rand() % (SHADES - ENDS);
            *c = (ShineStreamCorner){
                .uv = shine_uv16_pack((float)random_in(-2, 2), (float)random_in(-2, 2)),
                .x = (int16_t)p.x, .y = (int16_t)p.y, .z = (int16_t)p.z, .shade = (int16_t)(4 * number),
            };
        }
    }
    return c;
}

static ShineStreamPlane plane_of(const ShineStreamCorner *first, const ShineStreamCorner *end,
                                 const float center[3])
{
    const Point middle = {center[0], center[1], center[2]};
    Triangle triangles[STRIPS * LONGEST];
    unsigned count = list_triangles(first, end, triangles);
    Point axis = {0, 0, 0};
    for (unsigned i = 0; i < count; ++i)
        axis = add_scaled(axis, 1, normal(triangles[i]));
    axis = unit(axis);

    double cosine = 1, rise = -1e9;
    for (unsigned i = 0; i < count; ++i) {
        Point n = normal(triangles[i]);
        Point c = add_scaled(middle, -1, place(triangles[i].corners));
        cosine = fmin(cosine, dot(n, axis));
        rise = fmax(rise, dot(n, c) / dot(n, axis));
    }
    bool hides = cosine > 0.1;
    double cotangent = cosine / sqrt(fmax(1 - cosine * cosine, 1e-12));
    double steep = hides ? fmin(cotangent, SHINE_STREAM_STEEPEST) : 0;
    Point slope = scaled(steep, axis);
    float d = (float)(steep * rise - dot(slope, middle));
    d += fabsf(d) / 16384;
    uint32_t corner_count = (uint32_t)(end - first);
    return (ShineStreamPlane){(float)slope.x, (float)slope.y, (float)slope.z,
                              shine_bits_f32((shine_f32_bits(d) & ~UINT32_C(0xff)) | corner_count)};
}

static void bake(void)
{
    ShineStreamCorner *c = corners;
    for (unsigned n = 0; n < CHUNKS; ++n) {
        ShineStreamChunk *chunk = &chunks[n];
        const ShineStreamCorner *clusters[CLUSTERS + 1] = {c};
        Point center = scaled(random_in(0, 20000), random_unit());
        for (unsigned i = 0; i < CLUSTERS; ++i) {
            double rough = 0.1 * (i % 4);
            c = lay_strips(c, add_scaled(center, random_in(0, 3000), random_unit()), random_unit(), rough);
            clusters[i + 1] = c;
        }
        *chunk = (ShineStreamChunk){
            .corners = clusters[0], .planes = planes[n], .clusters = CLUSTERS,
            .center = {(float)center.x, (float)center.y, (float)center.z},
        };
        for (unsigned i = 0; i < 8; ++i)
            chunk->header[i] = 0x80000000u + n / 2 * 256 + i; // chunks 0 and 1 are alike, 2 and 3...
        for (const ShineStreamCorner *p = clusters[0]; p < c; ++p) {
            Point from_center = add_scaled(place(p), -1, center);
            chunk->radius = fmaxf(chunk->radius, 1.0001f * (float)sqrt(dot(from_center, from_center)));
        }
        for (unsigned i = 0; i < CLUSTERS; ++i)
            planes[n][i] = plane_of(clusters[i], clusters[i + 1], chunk->center);
    }
}

static const Point even_steps[3] = {{1e-3, 0, 0}, {0, 1e-3, 0}, {0, 0, 1e-3}};

// A camera at eye that looks along ahead. Steps are the grid's three axes, each
// one step long, in the space that eye is in.
static shz_mat4x4_t look(Point eye, Point ahead, const Point steps[3])
{
    Point z = unit(ahead), x = unit((Point){z.z, 0, -z.x}), y = cross(z, x);
    shz_mat4x4_t m;
    for (unsigned i = 0; i < 3; ++i)
        m.col[i] = shz_vec4_init((float)dot(x, steps[i]), (float)dot(y, steps[i]),
                                 (float)dot(z, steps[i]), 0);
    m.col[3] = shz_vec4_init((float)-dot(x, eye), (float)-dot(y, eye), (float)-dot(z, eye), 1);
    return m;
}

// Flatten the grid into the shadow that a far light throws on a plane.
static void flatten(Point steps[3])
{
    Point up = random_unit(), light = add_scaled(up, 0.8, random_unit());
    for (unsigned i = 0; i < 3; ++i)
        steps[i] = add_scaled(steps[i], -dot(up, steps[i]) / dot(up, light), light);
}

// The camera once it has turned about its eye by an angle, and then moved.
static shz_mat4x4_t turn_and_move(const shz_mat4x4_t *camera, double angle, double move)
{
    const Point axis = random_unit(), way = random_unit();
    shz_mat4x4_t m = *camera;
    for (unsigned i = 0; i < 4; ++i) {
        Point p = {m.col[i].x, m.col[i].y, m.col[i].z};
        Point q = add_scaled(scaled(cos(angle), p), sin(angle), cross(axis, p));
        q = add_scaled(q, (1 - cos(angle)) * dot(axis, p), axis);
        if (i == 3)
            q = add_scaled(q, move, way);
        m.col[i] = shz_vec4_init((float)q.x, (float)q.y, (float)q.z, m.col[i].w);
    }
    return m;
}

static const ShineWorldView upright = {.scale_x = 500, .scale_y = 480, .cx = 300, .cy = 250,
                                       .near_z = 0.1f, .width = 640, .height = 480};
static const ShineWorldView upside_down = {.scale_x = 500, .scale_y = -480, .cx = 300, .cy = 250,
                                           .near_z = 0.1f, .width = 640, .height = 480};

// A picture's camera, and whether what shows in it is counterclockwise.
typedef struct {
    shz_mat4x4_t camera;
    const ShineWorldView *view;
    bool mirrored;
} Picture;

// The place of a corner on the screen, and how far ahead it is.
static Point project(const Picture *picture, const ShineStreamCorner *c)
{
    const shz_vec4_t *m = picture->camera.col;
    const ShineWorldView *view = picture->view;
    const double at[4] = {c->x, c->y, c->z, 1};
    Point p = {0, 0, 0};
    for (unsigned i = 0; i < 4; ++i)
        p = add_scaled(p, at[i], (Point){m[i].x, m[i].y, m[i].z});
    return (Point){view->cx + view->scale_x * p.x / p.z, view->cy + view->scale_y * p.y / p.z, p.z};
}

static bool all_past_near(const Picture *picture, const ShineStreamCorner *c, const ShineStreamCorner *end)
{
    for (; c < end; ++c)
        if (project(picture, c).z <= picture->view->near_z)
            return false;
    return true;
}

// Whether the TA draws a triangle that has a corner on the screen.
static bool shows(const Picture *picture, Triangle t)
{
    Point p[3];
    bool on = false;
    for (unsigned i = 0; i < 3; ++i) {
        p[i] = project(picture, t.corners + i);
        if (p[i].z <= picture->view->near_z)
            return false;
        on |= p[i].x > 0 && p[i].x < picture->view->width && p[i].y > 0 && p[i].y < picture->view->height;
    }
    double area = (p[1].x - p[0].x) * (p[2].y - p[0].y) - (p[2].x - p[0].x) * (p[1].y - p[0].y);
    return on && (t.odd != picture->mirrored ? -area : area) > 1e-3;
}

static bool is_listed(const ShineStreamRun *list, const ShineStreamCorner *c)
{
    for (; list->first; ++list)
        if (list->end && (const void *)c >= list->first && (const void *)c < list->end)
            return true;
    return false;
}

static bool is_crossing(const ShineStreamChunk *const *crossing, const ShineStreamChunk *chunk)
{
    for (; *crossing; ++crossing)
        if (*crossing == chunk)
            return true;
    return false;
}

static const ShineStreamChunk *chunk_of(const ShineStreamCorner *c)
{
    unsigned n = CHUNKS - 1;
    while (chunks[n].corners > c)
        --n;
    return &chunks[n];
}

// Each run comes under its own chunk's header, and no header is sent for
// nothing: it differs from the one before it, and has a run.
static void check_headers(const ShineStreamRun *list)
{
    const uint32_t *header = NULL;
    for (; list->first; ++list) {
        if (list->end) {
            assert(header && !memcmp(header, chunk_of(list->first)->header, 32));
        } else {
            assert(!header || memcmp(header, list->first, 32));
            assert(list[1].end);
            header = list->first;
        }
    }
}

// Have the TA draw what is clockwise on the screen, or what is counterclockwise.
static void set_cull_mode(ShineStreamChunk *chunk, unsigned count, bool counterclockwise)
{
    for (; count; --count, ++chunk) {
        uint32_t *isp = &chunk->header[SHINE_HEADER_ISP_WORD];
        *isp = (*isp & ~SHINE_ISP_CULL_MASK) | (counterclockwise ? 3u : 2u) << SHINE_ISP_CULL_SHIFT;
    }
}

// One list serves both pictures of a tick, though the camera changes between.
static void test_nothing_seen_is_missing(void)
{
    unsigned sent = 0, needed = 0, crossed = 0;
    for (unsigned n = 0; n < 3000; ++n) {
        const bool still = n % 3 == 0;
        const double move = still ? 0 : random_in(0, 4), turn = n % 3 == 1 ? random_in(0, 0.4) : 0;
        const bool camera_mirrors = n % 4 == 2, camera_flattens = n % 4 == 3;
        const ShineWorldView *view = rand() & 1 ? &upright : &upside_down;
        // A flat mesh can be seen from either side.
        const bool mirrored = camera_flattens ? rand() & 1 : camera_mirrors != (view == &upside_down);

        Point steps[3];
        memcpy(steps, even_steps, sizeof(steps));
        if (n & 1) // stretch and shear
            for (unsigned i = 0; i < 3; ++i)
                steps[i] = add_scaled(steps[i], 0.55e-3, random_unit());
        if (n % 5 == 0) // down to so thin that rounding alone says which way it faces
            steps[1] = scaled(pow(10, random_in(-9, -1)), steps[1]);
        if (camera_mirrors)
            steps[1] = scaled(-1, steps[1]);
        if (camera_flattens)
            flatten(steps);
        Point eye = scaled(random_in(5, 70), random_unit());
        Point ahead = add_scaled(scaled(-1, eye), random_in(0, 30), random_unit());

        const Picture first = {look(eye, ahead, steps), view, mirrored};
        const Picture second = {turn_and_move(&first.camera, 0.99 * turn, 0.99 * move), view, mirrored};
        set_cull_mode(chunks, CHUNKS, mirrored);

        ShineStreamLens lens = shine_stream_lens(view);
        ShineStreamView cull = shine_stream_view(&first.camera, &lens, (float)move, (float)turn);
        const ShineStreamChunk *crossing[CHUNKS + 1];
        ShineStreamRun *end = shine_stream_cull(chunks, CHUNKS, &cull, runs, crossing);
        assert(end <= runs + shine_stream_room(chunks, CHUNKS) && !end[-1].first && !end[-1].end);
        check_headers(runs);

        for (unsigned i = 0; i < CHUNKS; ++i) {
            const ShineStreamCorner *c = chunks[i].corners;
            const bool crosses = is_crossing(crossing, &chunks[i]);
            crossed += crosses;
            for (unsigned k = 0; k < CLUSTERS; ++k) {
                const ShineStreamCorner *stop = c + count_of(&planes[i][k]);
                const bool listed = is_listed(runs, c);
                assert(listed == is_listed(runs, stop - 1));
                assert(!listed || (!crosses && all_past_near(&first, c, stop) && all_past_near(&second, c, stop)));

                Triangle triangles[STRIPS * LONGEST];
                bool seen = false;
                for (unsigned t = list_triangles(c, stop, triangles); t--;)
                    seen |= shows(&first, triangles[t]) || shows(&second, triangles[t]);
                assert(listed || crosses || !seen);
                if (still && !crosses) {
                    sent += listed;
                    needed += seen;
                }
                c = stop;
            }
        }
    }
    assert(needed > 50000 && crossed > 1000);
    assert(4 * sent < 7 * needed); // without the planes it would be over 2 to 1
    set_cull_mode(chunks, CHUNKS, false);
}

// A list is longest if every chunk needs a header of its own and every second
// cluster shows.
static void test_room(void)
{
    static ShineStreamChunk apart[CHUNKS];
    static _Alignas(8) ShineStreamPlane by_turns[CHUNKS][CLUSTERS];
    for (unsigned n = 0; n < CHUNKS; ++n) {
        apart[n] = chunks[n];
        apart[n].header[7] = n;
        apart[n].planes = by_turns[n];
        apart[n].clusters = CLUSTERS - n % 2;
        for (unsigned i = 0; i < CLUSTERS; ++i) {
            uint32_t d = shine_f32_bits(i % 2 ? -1e9f : 1e9f) & ~UINT32_C(0xff);
            by_turns[n][i].d = shine_bits_f32(d | count_of(&planes[n][i]));
        }
    }
    shz_mat4x4_t camera = look((Point){0, 0, -100}, (Point){0, 0, 1}, even_steps);
    ShineStreamLens lens = shine_stream_lens(&upright);
    ShineStreamView view = shine_stream_view(&camera, &lens, 0, 0);
    const ShineStreamChunk *crossing[CHUNKS + 1];
    ShineStreamRun *end = shine_stream_cull(apart, CHUNKS, &view, runs, crossing);
    assert(end == runs + shine_stream_room(apart, CHUNKS));
}

// The product of every plane with the eye is far above 0 here. So a chunk shows
// under cull mode 2 and not under mode 3, whatever chunk came before it.
static void test_sides(void)
{
    static _Alignas(32) ShineStreamChunk pair[2];
    static _Alignas(8) ShineStreamPlane far[CLUSTERS];
    const uint32_t d = shine_f32_bits(1e9f) & ~UINT32_C(0xff);
    for (unsigned i = 0; i < CLUSTERS; ++i)
        far[i].d = shine_bits_f32(d | count_of(&planes[0][i]));
    shz_mat4x4_t camera = look((Point){0, 0, -100}, (Point){0, 0, 1}, even_steps);
    ShineStreamLens lens = shine_stream_lens(&upright);
    ShineStreamView view = shine_stream_view(&camera, &lens, 0, 0);
    for (unsigned shown = 0; shown < 2; ++shown) {
        for (unsigned n = 0; n < 2; ++n) {
            pair[n] = chunks[0];
            pair[n].planes = far;
            set_cull_mode(&pair[n], 1, n != shown);
        }
        const ShineStreamChunk *crossing[3];
        ShineStreamRun *end = shine_stream_cull(pair, 2, &view, runs, crossing);
        assert(!crossing[0] && end == runs + 3);
        assert(runs[0].first == pair[shown].header && runs[1].first == chunks[0].corners);
    }
}

static void test_packets(void)
{
    const Point steps[3] = {{1e-3, 0, 0}, {0, 1.5e-3, 0}, {0, 0, 1e-3}};
    const Picture picture = {look((Point){10, 20, -60}, (Point){-1, -2, 6}, steps), &upright, false};
    ShineStreamLens lens = shine_stream_lens(&upright);
    ShineStreamView view = shine_stream_view(&picture.camera, &lens, 0, 0);
    const ShineStreamChunk *crossing[CHUNKS + 1];

    // Lit strips and strips with colors of their own can share a table.
    uint32_t table[SHADES];
    for (unsigned i = 0; i < SHADES; ++i)
        table[i] = i & 1 ? (uint32_t)rand() : shine_f32_bits((float)i / SHADES);

    shine_stream_cull(chunks, CHUNKS, &view, runs, crossing);
    shine_stream_camera(&picture.camera, &lens);
    const uint32_t *end = shine_stream_send(runs, packets, table + ENDS);
    const uint32_t *at = packets;
    for (const ShineStreamRun *run = runs; run->first; ++run) {
        if (!run->end) {
            assert(!memcmp(at, run->first, 32));
            at += 8;
            continue;
        }
        for (const ShineStreamCorner *c = run->first; c != run->end; ++c, at += 8) {
            Point p = project(&picture, c);
            assert((at[0] & 0xf0000000u) == (c->shade < 0 ? SHINE_PVR_EOL : SHINE_PVR_VERTEX));
            assert(fabs(shine_bits_f32(at[1]) - p.x) < 0.01 && fabs(shine_bits_f32(at[2]) - p.y) < 0.01);
            assert(fabs(shine_bits_f32(at[3]) * p.z - 1) < 1e-4);
            assert(at[4] == c->uv && at[6] == table[ENDS + c->shade / 4]);
        }
    }
    assert(at == end && at > packets + 8 * 1000);

    runs[0] = (ShineStreamRun){NULL, NULL};
    assert(shine_stream_send(runs, packets, table) == packets);
}

static void test_behind(void)
{
    shz_mat4x4_t away = look((Point){60, 0, 0}, (Point){1, 0, 0.1}, even_steps);
    ShineStreamLens lens = shine_stream_lens(&upright);
    ShineStreamView view = shine_stream_view(&away, &lens, 0, 0);
    const ShineStreamChunk *crossing[CHUNKS + 1];
    ShineStreamRun *end = shine_stream_cull(chunks, CHUNKS, &view, runs, crossing);
    assert(!crossing[0] && end == runs + 1 && !runs[0].first);
}

// Pack a normal as shine_stream_light takes it.
static uint32_t packed(Point n)
{
    const double parts[3] = {n.x, n.y, n.z};
    uint32_t bits = 0;
    for (unsigned i = 0; i < 3; ++i)
        bits = bits << 10 | ((uint32_t)(int)fmin(floor(512 * parts[i]), 511) & 0x3ff);
    return bits << 2;
}

static void test_light(void)
{
    enum { COUNT = 200 };
    const Point light = {0.3, -0.6, 0.2};
    const float ambient = 0.25f;
    Point n[COUNT] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}, {0, 0, 0}};
    uint32_t normals[COUNT];
    float shades[COUNT];
    for (unsigned i = 0; i < COUNT; ++i) {
        if (i > 6)
            n[i] = random_unit();
        normals[i] = packed(n[i]);
    }
    shine_stream_light(normals, shades, COUNT, shz_vec3_init((float)light.x, (float)light.y, (float)light.z),
                       ambient);
    for (unsigned i = 0; i < COUNT; ++i)
        assert(fabs(shades[i] - ambient - fmax(0, dot(n[i], light))) < 1.1 / 512);
}

int main(void)
{
    bake();
    test_nothing_seen_is_missing();
    test_room();
    test_sides();
    test_packets();
    test_behind();
    test_light();
    return 0;
}
