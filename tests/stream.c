// Project the original triangles in double precision to check which clusters
// must survive culling and where their corners land on the screen.
#include <assert.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "../src/pvr/stream_send.h"
#include <shine/pvr/header.h>
#include <shine/pvr/uv16.h>

_Static_assert(_Alignof(ShineStreamChunk) >= 32 && _Alignof(ShineStreamPlane) >= 8 &&
               _Alignof(ShinePointsCorner) >= 8, "SH-4 loads require aligned arrays");

enum { CHUNKS = 40, CLUSTERS = 6, STRIPS = 6, LONGEST = 10 };
enum { END_SHADES = 20, SHADES = 60 }; // Negative shade offsets mark strip ends.
enum { MOST = CHUNKS * CLUSTERS * STRIPS * LONGEST };

static ShineStreamCorner corners[MOST];
static ShineStreamPlane planes[CHUNKS][CLUSTERS];
static ShineStreamChunk chunks[CHUNKS];
static _Alignas(32) uint32_t packets[(MOST + CHUNKS) * 8];
static ShineStreamRun runs[CHUNKS * (CLUSTERS + 1) + 1];

typedef struct {
    double x, y, z;
} Point;

// Each triangle uses three consecutive corners. Odd triangles reverse
// the winding of the first triangle in the strip.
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

// Pass whole strips. The last corner's negative shade stops the lookahead.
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

// The strip spacing is 700 grid steps. Before rounding, rough bounds the
// displacement along axis in multiples of that spacing. Return the next free corner.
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
            int number = i + 1 == count ? -1 - rand() % END_SHADES : rand() % (SHADES - END_SHADES);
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
            chunk->header[i] = 0x80000000u + n / 2 * 256 + i; // Each pair shares a header.
        for (const ShineStreamCorner *p = clusters[0]; p < c; ++p) {
            Point from_center = add_scaled(place(p), -1, center);
            chunk->radius = fmaxf(chunk->radius, 1.0001f * (float)sqrt(dot(from_center, from_center)));
        }
        for (unsigned i = 0; i < CLUSTERS; ++i)
            planes[n][i] = plane_of(clusters[i], clusters[i + 1], chunk->center);
    }
}

static const Point even_steps[3] = {{1e-3, 0, 0}, {0, 1e-3, 0}, {0, 0, 1e-3}};

// Each vector in steps gives one grid step in world coordinates.
// The camera looks along ahead, which must have a nonzero x or z.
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

// Project the grid onto a plane along parallel light rays.
static void flatten(Point steps[3])
{
    Point up = random_unit(), light = add_scaled(up, 0.8, random_unit());
    for (unsigned i = 0; i < 3; ++i)
        steps[i] = add_scaled(steps[i], -dot(up, steps[i]) / dot(up, light), light);
}

// Turn by angle radians about the eye, then translate by move view units.
// Choose the rotation axis and direction of travel independently.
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

// Winding refers to front faces on the screen.
typedef struct {
    shz_mat4x4_t camera;
    const ShineWorldView *view;
    bool counterclockwise;
} Picture;

// The result combines screen coordinates in pixels with depth in view units.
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

// Count only front faces past the near plane with a corner strictly inside
// the viewport. The area cutoff applies to twice the area in square pixels.
// test_enclosing_triangle covers a triangle that surrounds the viewport.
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
    return on && (t.odd != picture->counterclockwise ? -area : area) > 1e-3;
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

// Each run must start in a chunk with the current header. Each header must
// differ from the previous one and have a run immediately after it.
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

static void set_cull_mode(ShineStreamChunk *chunk, unsigned count, bool counterclockwise)
{
    for (; count; --count, ++chunk) {
        uint32_t *isp = &chunk->header[SHINE_HEADER_ISP_WORD];
        *isp = (*isp & ~SHINE_ISP_CULL_MASK) | (counterclockwise ? 3u : 2u) << SHINE_ISP_CULL_SHIFT;
    }
}

// A cluster visible from either camera must survive the first cull.
static void test_cluster_visibility(void)
{
    unsigned sent = 0, needed = 0, crossed = 0;
    for (unsigned n = 0; n < 3000; ++n) {
        const bool still = n % 3 == 0;
        const double move = still ? 0 : random_in(0, 4), turn = n % 3 == 1 ? random_in(0, 0.4) : 0;
        const bool camera_mirrors = n % 4 == 2, camera_flattens = n % 4 == 3;
        const ShineWorldView *view = rand() & 1 ? &upright : &upside_down;
        // Flattening the grid leaves either winding possible.
        const bool counterclockwise = camera_flattens ? rand() & 1 : camera_mirrors != (view == &upside_down);

        Point steps[3];
        memcpy(steps, even_steps, sizeof(steps));
        if (n & 1) // stretch and shear
            for (unsigned i = 0; i < 3; ++i)
                steps[i] = add_scaled(steps[i], 0.55e-3, random_unit());
        if (n % 5 == 0) // Rounding can obscure the winding of a very thin grid.
            steps[1] = scaled(pow(10, random_in(-9, -1)), steps[1]);
        if (camera_mirrors)
            steps[1] = scaled(-1, steps[1]);
        if (camera_flattens)
            flatten(steps);
        Point eye = scaled(random_in(5, 70), random_unit());
        Point ahead = add_scaled(scaled(-1, eye), random_in(0, 30), random_unit());

        const Picture first = {look(eye, ahead, steps), view, counterclockwise};
        const Picture second = {turn_and_move(&first.camera, 0.99 * turn, 0.99 * move), view, counterclockwise};
        set_cull_mode(chunks, CHUNKS, counterclockwise);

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
    assert(4 * sent < 7 * needed); // Bound the extra clusters sent for a stationary camera.
    set_cull_mode(chunks, CHUNKS, false);
}

// Distinct headers and alternating visible clusters force the maximum
// run count when the first cluster of each chunk shows.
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

    apart[0].clusters = UINT32_MAX;
    size_t bound = (size_t)(UINT32_MAX / 2u) + 3u;
    assert(shine_stream_room(apart, 1) ==
           (bound > SIZE_MAX / sizeof(*runs) ? 0 : bound));
    size_t limit = SIZE_MAX / sizeof(*runs);
    assert(shine_stream_add_chunk(limit - 2, 1) == limit);
    assert(!shine_stream_add_chunk(limit - 1, 1));
}

// The plane tests are all positive. Switching the header from mode 2 to
// mode 3 must hide the chunk regardless of the previous header.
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
    const uint32_t *end = shine_stream_send(runs, packets, table + END_SHADES);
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
            assert(at[4] == c->uv && at[6] == table[END_SHADES + c->shade / 4]);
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

// The triangle covers the viewport although none of its corners lies inside.
// Moving it closer puts the last corner behind the near plane.
static void test_enclosing_triangle(void)
{
    const ShineStreamCorner c[] = {
        {0, -600, -500, 0, 0}, {0, 600, -500, 0, 4}, {0, 0, 600, -100, -4},
    };
    ShineStreamPlane plane = {.d = shine_bits_f32(3)};
    ShineStreamChunk chunk = {.corners = c, .planes = &plane, .clusters = 1, .radius = 800};
    set_cull_mode(&chunk, 1, false);
    ShineWorldView screen = upright;
    screen.scale_x = screen.scale_y = 2000;
    ShineStreamLens lens = shine_stream_lens(&screen);
    shz_mat4x4_t camera = {.elem2D = {{.001f, 0, 0, 0}, {0, .001f, 0, 0},
                                      {0, 0, .001f, 0}, {0, 0, 1, 1}}};
    const ShineStreamChunk *crossing[2];
    ShineStreamView view = shine_stream_view(&camera, &lens, 0, 0);
    assert(shine_stream_cull(&chunk, 1, &view, runs, crossing) == runs + 3);
    assert(!crossing[0] && runs[1].first == c && runs[1].end == c + 3);

    const uint32_t normals[] = {0, 0x40000000u, 0x7fc00000u};
    float shades[3];
    shine_stream_light(normals, shades, 3, shz_vec3_init(1, 0, 0), 0.25f);
    shine_stream_camera(&camera, &lens);
    assert(shine_stream_send(runs, packets, shades + 1) == packets + 4 * 8);
    assert(packets[14] == shine_f32_bits(shades[1]));
    assert(packets[22] == shine_f32_bits(shades[2]));
    assert(packets[30] == shine_f32_bits(shades[0]));

    camera.col[3].z = 0.15f;
    view = shine_stream_view(&camera, &lens, 0, 0);
    assert(shine_stream_cull(&chunk, 1, &view, runs, crossing) == runs + 1);
    assert(crossing[0] == &chunk && !crossing[1]);
}

// Changing the units of the view leaves this two-sided triangle 160 pixels
// wide. The fourth power of each of the two smaller steps rounds to zero
// in single precision.
static void test_small_grid(void)
{
    static const ShineStreamCorner c[] = {
        {0, -16000, -16000, 0, 0}, {0, 16000, -16000, 0, 0}, {0, 0, 16000, 0, -4},
        {0, 16000, -16000, 0, 0}, {0, -16000, -16000, 0, 0}, {0, 0, 16000, 0, -4},
    };
    static _Alignas(8) ShineStreamPlane plane;
    static _Alignas(32) ShineStreamChunk chunk = {
        .corners = c, .planes = &plane, .clusters = 1, .radius = 24000,
    };
    plane.d = shine_bits_f32(6);
    set_cull_mode(&chunk, 1, false);
    const float steps[] = {1e-6f, 1e-12f, 0x1p-40f};
    for (unsigned i = 0; i < sizeof steps / sizeof *steps; ++i) {
        float step = steps[i];
        ShineWorldView screen = upright;
        screen.near_z = 10000 * step;
        const ShineStreamLens lens = shine_stream_lens(&screen);
        const shz_mat4x4_t camera = {.elem2D = {{step, 0, 0, 0}, {0, step, 0, 0},
                                               {0, 0, step, 0}, {0, 0, 100000 * step, 1}}};
        const ShineStreamView view = shine_stream_view(&camera, &lens, 0, 0);
        const ShineStreamChunk *crossing[2];
        assert(shine_stream_cull(&chunk, 1, &view, runs, crossing) == runs + 3);
        assert(!crossing[0] && runs[1].first == c && runs[1].end == c + 6);
    }
}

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
    test_cluster_visibility();
    test_room();
    test_sides();
    test_packets();
    test_behind();
    test_small_grid();
    test_enclosing_triangle();
    test_light();
    return 0;
}
