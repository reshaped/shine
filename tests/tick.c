// Record ticks of random meshes and send them for both pictures. The UV of a
// corner says which mesh it is of and which corner it is. So each packet can be
// checked, in double precision, against the places of its corner in both ticks.
#include <assert.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <shine/tick.h>
#include "../src/pvr/stream_send.h"
#include <shine/pvr/packet.h>
#include <sh4zam/shz_xmtrx.h>

enum { MESHES = 60, CORNERS = 12, KEYS = 40, TEXT = 5 };
enum { MEMORY = 48 << 10, PACKET = 32, LIST = PACKET * 4 * (CORNERS + 1) * MESHES };

typedef struct {
    double x, y, z;
} Point;

typedef struct {
    size_t of[SHINE_HW_LIST_COUNT];
} Counts;

// Columns, of a matrix whose last row is 0, 0, 0, 1.
typedef struct {
    double c[4][3];
} Affine;

typedef struct {
    Affine world[2]; // the mesh's place in the last tick and in this one
    uint64_t key;
    ShineHwList list;
    bool is_points, is_in_place; // is_in_place: its list goes where shine_tick_runs says
    bool is_new;                 // the last tick doesn't have it
    ShineStreamCorner corners[CORNERS];
    ShinePointsCorner point_corners[CORNERS]; // the same, by the numbers of points
    float points[CORNERS][6];                 // each with a normal, which nothing reads
    ShineStreamRun runs[3];
} Mesh;

static Mesh meshes[MESHES];
static _Alignas(32) uint32_t headers[MESHES][8];
static uint32_t shades[CORNERS];
static _Alignas(32) ShinePointsPlace places[CORNERS];
static _Alignas(32) char memory[MEMORY];
static _Alignas(32) uint32_t sent[3][SHINE_HW_LIST_COUNT][LIST / 4];
static const uint32_t list_bytes[SHINE_HW_LIST_COUNT] = {LIST, LIST, LIST, LIST, LIST};
static const ShineStreamRun nothing = {NULL, NULL};
static const ShineWorldView screen = {.scale_x = 500, .scale_y = 480, .cx = 320, .cy = 240,
                                      .near_z = 0.1f, .width = 640, .height = 480};
static ShineTick tick;

static double random_in(double low, double high)
{
    return low + (high - low) * rand() / RAND_MAX;
}

static Affine times(const Affine *a, const Affine *b)
{
    Affine product;
    for (unsigned c = 0; c < 4; ++c)
        for (unsigned r = 0; r < 3; ++r) {
            product.c[c][r] = c == 3 ? a->c[3][r] : 0;
            for (unsigned i = 0; i < 3; ++i)
                product.c[c][r] += a->c[i][r] * b->c[c][i];
        }
    return product;
}

static Point transform(const Affine *m, const float p[3])
{
    double v[3];
    for (unsigned r = 0; r < 3; ++r)
        v[r] = m->c[0][r] * p[0] + m->c[1][r] * p[1] + m->c[2][r] * p[2] + m->c[3][r];
    return (Point){v[0], v[1], v[2]};
}

static shz_mat4x4_t rounded(const Affine *m)
{
    shz_mat4x4_t out;
    for (unsigned c = 0; c < 4; ++c) {
        for (unsigned r = 0; r < 3; ++r)
            out.elem2D[c][r] = (float)m->c[c][r];
        out.elem2D[c][3] = c == 3;
    }
    return out;
}

// The view of an eye that turned by yaw and then by pitch, in degrees.
static Affine view_from(double x, double y, double z, double yaw, double pitch)
{
    double s = sin(yaw * M_PI / 180), c = cos(yaw * M_PI / 180);
    double t = sin(pitch * M_PI / 180), d = cos(pitch * M_PI / 180);
    Affine turn = {{{c, s * t, s * d}, {0, d, -t}, {-s, c * t, c * d}, {0, 0, 0}}};
    Affine move = {{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}, {-x, -y, -z}}};
    return times(&turn, &move);
}

// The place of a mesh at a point of the world, turned at random. It takes 1,000
// steps of the mesh's grid to 1.
static Affine random_place(double x, double y, double z)
{
    Affine turn = view_from(0, 0, 0, random_in(0, 360), random_in(-90, 90));
    for (unsigned c = 0; c < 3; ++c)
        for (unsigned r = 0; r < 3; ++r)
            turn.c[c][r] *= 0.001;
    turn.c[3][0] = x, turn.c[3][1] = y, turn.c[3][2] = z;
    return turn;
}

static ShinePointsCorner point_corner(uint32_t uv, int point, bool ends_strip)
{
    return (ShinePointsCorner){uv, (ends_strip ? SHINE_PVR_EOL : SHINE_PVR_VERTEX) |
                                       ((uint32_t)(16 * point) & 0xffff)};
}

static ShineWorldView random_lens(void)
{
    ShineWorldView lens = screen;
    lens.scale_x *= (float)random_in(0.8, 1.25), lens.scale_y *= (float)random_in(0.8, 1.25);
    lens.cx += (float)random_in(-20, 20), lens.cy += (float)random_in(-20, 20);
    return lens;
}

// The view that screen shows as another lens shows this one.
static Affine through(const ShineWorldView *lens, const Affine *view)
{
    double x = lens->scale_x / screen.scale_x, y = lens->scale_y / screen.scale_y;
    double across = (lens->cx - screen.cx) / screen.scale_x;
    double down = (lens->cy - screen.cy) / screen.scale_y;
    Affine stretch = {{{x, 0, 0}, {0, y, 0}, {across, down, 1}, {0, 0, 0}}};
    return times(&stretch, view);
}

static void make_meshes(void)
{
    for (unsigned n = 0; n < MESHES; ++n) {
        Mesh *mesh = &meshes[n];
        *mesh = (Mesh){.list = (ShineHwList)(2 * (rand() % 3)), .is_points = n % 3 == 0,
                       .is_in_place = n % 4 < 2};
        double x = random_in(-3, 3), y = random_in(-2, 2), z = random_in(6, 30);
        mesh->world[0] = mesh->world[1] = random_place(x, y, z);
        if (n % 2) {
            // Some keys differ in the low half alone, and some in the high
            // half.
            mesh->key = n % 4 == 1 ? (uint64_t)7 << 32 | n : (uint64_t)n << 32 | 7;
            mesh->world[1] = random_place(x + random_in(-0.3, 0.3), y, z + random_in(-0.3, 0.3));
            mesh->is_new = n % 10 == 1;
        }
        for (unsigned i = 0; i < 8; ++i)
            headers[n][i] = i < 4 ? (uint32_t)rand() & 0x7fffffff : shine_f32_bits((float)i);
        for (unsigned i = 0; i < CORNERS; ++i) {
            uint32_t whose = n << 16 | i;
            bool ends = i == CORNERS - 1;
            int shade = ends ? -4 : 4 * (int)i;
            float *at = mesh->points[i];
            for (unsigned axis = 0; axis < 3; ++axis)
                at[axis] = (float)(int)random_in(-1000, 1000);
            mesh->corners[i] = (ShineStreamCorner){whose, (int16_t)at[0], (int16_t)at[1],
                                                   (int16_t)at[2], (int16_t)shade};
            mesh->point_corners[i] = point_corner(whose, (int)i, ends);
        }
        const void *first = mesh->is_points ? (void *)mesh->point_corners : mesh->corners;
        const void *end = mesh->is_points ? (void *)(mesh->point_corners + CORNERS)
                                          : (void *)(mesh->corners + CORNERS);
        mesh->runs[0] = (ShineStreamRun){headers[n], NULL};
        mesh->runs[1] = (ShineStreamRun){first, end};
        mesh->runs[2] = (ShineStreamRun){NULL, NULL};
    }
}

static void init(void)
{
    assert(shine_tick_init(&tick, memory, MEMORY, KEYS, list_bytes));
}

static void begin_through(const ShineWorldView *lens, const Affine *view, bool is_cut)
{
    shz_mat4x4_t world_to_view = rounded(view);
    shine_tick_begin(&tick, lens, &world_to_view, is_cut);
}

static void begin(const Affine *view, bool is_cut)
{
    begin_through(&screen, view, is_cut);
}

static bool record_points(const Mesh *mesh, const ShineTickDraw *draw, bool is_linked,
                          bool may_be_near)
{
    ShineTickPoints points = {.points = mesh->points[0], .shades = shades, .places = places,
                              .stride = sizeof mesh->points[0], .count = CORNERS,
                              .is_linked = is_linked, .may_be_near = may_be_near};
    return shine_tick_points(&tick, draw, &points);
}

static bool record(const Mesh *mesh, unsigned when, const Affine *view, const float *color)
{
    Affine to_view = times(view, &mesh->world[when]);
    shz_mat4x4_t camera = rounded(&to_view);
    ShineTickDraw draw = {.camera = &camera, .key = mesh->key, .runs = mesh->runs, .color = color,
                          .list = mesh->list};
    if (mesh->is_in_place) {
        ShineStreamRun *runs = shine_tick_runs(&tick, 3);
        if (!runs)
            return false;
        memcpy(runs, mesh->runs, sizeof mesh->runs);
        draw.runs = runs;
    }
    return mesh->is_points ? record_points(mesh, &draw, false, false)
                           : shine_tick_stream(&tick, &draw, NULL, shades + 1);
}

// Send the tick to an array of sent. Returns how many packets each list got.
static Counts send(ShineTickPicture picture, unsigned to)
{
    uint32_t *cursors[SHINE_HW_LIST_COUNT];
    for (unsigned i = 0; i < SHINE_HW_LIST_COUNT; ++i)
        cursors[i] = sent[to][i];
    memset(sent[to], 0, sizeof sent[to]);
    shine_tick_send(&tick, picture, cursors);
    Counts counts;
    for (unsigned i = 0; i < SHINE_HW_LIST_COUNT; ++i)
        counts.of[i] = (size_t)(cursors[i] - sent[to][i]) / 8;
    return counts;
}

// Record two ticks. The second has its meshes in another order.
static void record_both(const Affine views[2], const ShineWorldView *last_lens, bool is_cut)
{
    init();
    begin_through(last_lens, &views[0], false);
    for (unsigned n = 0; n < MESHES; ++n)
        if (!meshes[n].is_new)
            assert(record(&meshes[n], 0, &views[0], NULL));
    begin(&views[1], is_cut);
    for (unsigned n = 0; n < MESHES; ++n)
        assert(record(&meshes[(n * 7 + 3) % MESHES], 1, &views[1], NULL));
}

// How far a packet is from the middle between its corner's places in two views.
static double distance_from(const uint32_t *packet, const Affine *a, const Affine *b)
{
    const Mesh *mesh = &meshes[packet[4] >> 16];
    const float *at = mesh->points[packet[4] & 0xffff];
    Point p = transform(a, at), q = transform(b, at);
    double z = (p.z + q.z) / 2;
    double x = screen.cx + screen.scale_x * (p.x + q.x) / 2 / z;
    double y = screen.cy + screen.scale_y * (p.y + q.y) / 2 / z;
    assert(fabs(shine_bits_f32(packet[3]) * z - 1) < 0.005);
    return hypot(shine_bits_f32(packet[1]) - x, shine_bits_f32(packet[2]) - y);
}

static bool is_vertex(const uint32_t *packet)
{
    return packet[0] >> 29 == 7;
}

// Send both pictures, and check the place of every corner in them. views and
// whens are of this tick, and then of the one before.
static void check_places(const Affine views[2], const unsigned whens[2])
{
    for (unsigned picture = 0; picture < 2; ++picture) {
        Counts counts = send((ShineTickPicture)picture, 0);
        unsigned seen = 0;
        for (unsigned list = 0; list < SHINE_HW_LIST_COUNT; ++list)
            for (size_t i = 0; i < counts.of[list]; ++i) {
                const uint32_t *packet = sent[0][list] + 8 * i;
                if (!is_vertex(packet))
                    continue;
                const Mesh *mesh = &meshes[packet[4] >> 16];
                assert(mesh->list == list);
                Affine now = times(&views[0], &mesh->world[whens[0]]);
                Affine last = times(&views[1], &mesh->world[whens[!mesh->is_new]]);
                const Affine *other = picture == SHINE_TICK_FINAL ? &now : &last;
                assert(distance_from(packet, &now, other) < 0.05);
                ++seen;
            }
        assert(seen == MESHES * CORNERS);
    }
}

// Every corner is at the middle of its places in the two ticks. A mesh that is
// new, or that has no key, moves only by the camera. So it does in the tick
// after a cut.
static void test_midpoint(void)
{
    for (unsigned n = 0; n < 60; ++n) {
        make_meshes();
        Affine views[2] = {
            view_from(100, 2, -50, random_in(-3, 3), random_in(-3, 3)),
            view_from(100 + random_in(-0.3, 0.3), 2, -50 + random_in(-0.3, 0.3), 0, 0),
        };
        for (unsigned i = 0; i < MESHES; ++i)
            for (unsigned when = 0; when < 2; ++when)
                meshes[i].world[when].c[3][0] += 100, meshes[i].world[when].c[3][2] -= 50;
        if (n % 3 == 2) // only the lens changes
            views[0] = views[1];
        const ShineWorldView last_lens = n % 3 ? random_lens() : screen;
        record_both(views, &last_lens, false);
        check_places((const Affine[]){views[1], through(&last_lens, &views[0])},
                     (const unsigned[]){1, 0});

        record_both(views, &last_lens, true);
        begin(&views[0], false);
        for (unsigned i = 0; i < MESHES; ++i) {
            meshes[i].is_new = false;
            assert(record(&meshes[i], 0, &views[0], NULL));
        }
        check_places((const Affine[]){views[0], views[1]}, (const unsigned[]){0, 1});
    }
}

// The camera turns 10 degrees about its eye. The mean of the two views is a bit
// smaller than the view at 5 degrees. So what it shows is that much farther out
// from the axis of the turn.
static void test_turn(void)
{
    static const double limits[2] = {1, 1.3}; // in pixels, for a turn to a side and one up
    const Affine middle = view_from(0, 0, 0, 0, 0);
    for (unsigned up = 0; up < 2; ++up) {
        make_meshes();
        const Affine views[2] = {view_from(0, 0, 0, up ? 0 : 5, up ? 5 : 0),
                                 view_from(0, 0, 0, up ? 0 : -5, up ? -5 : 0)};
        for (unsigned n = 0; n < MESHES; ++n)
            meshes[n].world[0] = meshes[n].world[1];
        record_both(views, &screen, false);
        Counts counts = send(SHINE_TICK_BETWEEN, 0);
        unsigned seen = 0;
        for (unsigned list = 0; list < SHINE_HW_LIST_COUNT; ++list)
            for (size_t i = 0; i < counts.of[list]; ++i) {
                const uint32_t *packet = sent[0][list] + 8 * i;
                float x = shine_bits_f32(packet[1]), y = shine_bits_f32(packet[2]);
                if (!is_vertex(packet) || x < 0 || x > 640 || y < 0 || y > 480)
                    continue;
                Affine to_view = times(&middle, &meshes[packet[4] >> 16].world[1]);
                assert(distance_from(packet, &to_view, &to_view) < limits[up]);
                ++seen;
            }
        assert(seen > MESHES * CORNERS / 2);
    }
}

// A turn too far to blend is a cut, though the program doesn't say so.
static void test_far_turn(void)
{
    for (unsigned degrees = 1; degrees < 180; ++degrees) {
        make_meshes();
        const Affine views[2] = {view_from(1, 0, 0, degrees, 0), view_from(0, 0, 0, 0, 0)};
        record_both(views, &screen, false);
        send(SHINE_TICK_BETWEEN, 0);
        send(SHINE_TICK_FINAL, 1);
        bool is_cut = !memcmp(sent[0], sent[1], sizeof sent[0]);
        assert(degrees < 45 ? !is_cut : degrees <= 60 || is_cut);
        assert(is_cut == (tick.max_move == 0 && tick.max_turn == 0));
    }
}

// About a slanted axis, a cut can come before 60 degrees, but not before 50.
static void test_slanted_turn(void)
{
    const Affine ahead = view_from(0, 0, 0, 0, 0);
    unsigned early = 0;
    for (unsigned n = 0; n < 2000; ++n) {
        const Affine view = view_from(0, 0, 0, random_in(-60, 60), random_in(-60, 60));
        double degrees = acos((view.c[0][0] + view.c[1][1] + view.c[2][2] - 1) / 2) * 180 / M_PI;
        init();
        begin(&ahead, false);
        begin(&view, false);
        bool is_cut = tick.max_turn == 0;
        assert(degrees < 50 ? !is_cut : degrees < 60.01 || is_cut);
        early += is_cut && degrees < 59.99;
    }
    assert(early);
}

// If a tick is equal to the last or cuts from it, both pictures have the bytes
// that the meshes have when they are sent without a tick.
static void test_equal_pictures(void)
{
    for (unsigned n = 0; n < 40; ++n) {
        bool is_cut = n & 1;
        make_meshes();
        Affine views[2] = {view_from(1, 2, 3, random_in(-3, 3), 0), view_from(1, 2, 3, 1, 2)};
        if (!is_cut) {
            views[0] = views[1];
            for (unsigned i = 0; i < MESHES; ++i)
                meshes[i].world[0] = meshes[i].world[1];
        }
        record_both(views, &screen, is_cut);
        assert(tick.max_move == 0 && tick.max_turn == 0);
        send(SHINE_TICK_BETWEEN, 0);
        send(SHINE_TICK_FINAL, 1);
        assert(!memcmp(sent[0], sent[1], sizeof sent[0]));

        memset(sent[2], 0, sizeof sent[2]);
        uint32_t *cursors[SHINE_HW_LIST_COUNT];
        for (unsigned i = 0; i < SHINE_HW_LIST_COUNT; ++i)
            cursors[i] = sent[2][i];
        ShineStreamLens lens = shine_stream_lens(&screen);
        for (unsigned i = 0; i < MESHES; ++i) {
            const Mesh *mesh = &meshes[(i * 7 + 3) % MESHES];
            Affine to_view = times(&views[1], &mesh->world[1]);
            shz_mat4x4_t camera = rounded(&to_view);
            shine_stream_camera(&camera, &lens);
            uint32_t **cursor = &cursors[mesh->list];
            if (mesh->is_points) {
                shine_points_project(mesh->points[0], sizeof mesh->points[0], shades, CORNERS,
                                     places, screen.near_z);
                *cursor = shine_points_send(mesh->runs, *cursor, places);
            } else {
                *cursor = shine_stream_send(mesh->runs, *cursor, shades + 1);
            }
        }
        assert(!memcmp(sent[1], sent[2], sizeof sent[1]));
    }
}

static double length(double x, double y, double z)
{
    return sqrt(x * x + y * y + z * z);
}

// In the picture between, a point that stands still is no farther from its
// place in this tick than the tick says, by its distance from either picture's
// eye.
static void test_margin(void)
{
    for (unsigned n = 0; n < 200; ++n) {
        const ShineWorldView last_lens = n % 2 ? random_lens() : screen;
        const Affine views[2] = {
            view_from(random_in(-2, 2), 1, 7, random_in(-9, 9), random_in(-9, 9)),
            view_from(0, 1, random_in(5, 9), random_in(-9, 9), random_in(-9, 9)),
        };
        const Affine last_view = through(&last_lens, &views[0]);
        init();
        begin_through(&last_lens, &views[0], false);
        begin(&views[1], false);
        double closest = 1;
        for (unsigned i = 0; i < 2000; ++i) {
            double size = i % 2 ? 50 : 1;
            const float at[3] = {(float)random_in(-size, size), (float)random_in(-size, size),
                                 (float)random_in(-size, size)};
            Point last = transform(&last_view, at), now = transform(&views[1], at);
            double moved = length(last.x - now.x, last.y - now.y, last.z - now.z) / 2;
            double distance = length(now.x, now.y, now.z);
            double between = length(last.x + now.x, last.y + now.y, last.z + now.z) / 2;
            double reach = tick.max_move + tick.max_turn * fmin(distance, between);
            assert(moved < reach + 1e-4);
            closest = fmin(closest, (reach - moved) / reach);
        }
        assert(closest < 0.45);
    }
}

// Whether the front of a square shows anywhere on the screen.
static bool shows(const Affine *to_view, double half_side)
{
    const double *x = to_view->c[0], *y = to_view->c[1], *middle = to_view->c[3];
    double front = (x[1] * y[2] - x[2] * y[1]) * middle[0] + (x[2] * y[0] - x[0] * y[2]) * middle[1]
                   + (x[0] * y[1] - x[1] * y[0]) * middle[2];
    double size = length(x[0], x[1], x[2]);
    if (front > -1e-3 * size * size) // from an eye that is hardly in front, too little shows
        return false;
    for (int i = -4; i <= 4; ++i)
        for (int j = -4; j <= 4; ++j) {
            const float at[3] = {(float)(half_side * i / 4), (float)(half_side * j / 4), 0};
            Point p = transform(to_view, at);
            if (p.z > screen.near_z && fabs(p.x * screen.scale_x) < screen.cx * p.z &&
                fabs(p.y * screen.scale_y) < screen.cy * p.z)
                return true;
        }
    return false;
}

static Affine mean(const Affine *a, const Affine *b)
{
    Affine middle;
    for (unsigned c = 0; c < 4; ++c)
        for (unsigned r = 0; r < 3; ++r)
            middle.c[c][r] = (a->c[c][r] + b->c[c][r]) / 2;
    return middle;
}

// The mesh in the picture between, as a list that shine_tick_view prepared has it.
// If it turned by over 60 degrees and kept its size, the middle of an axis is
// made as long as the axis is now. Over 150 degrees, it is the axis of now.
static Affine middle_of(const Affine *last, const Affine *now)
{
    Affine middle = mean(last, now);
    double cosines[3], squares[3];
    bool is_far = false;
    for (unsigned c = 0; c < 3; ++c) {
        const double *a = last->c[c], *b = now->c[c];
        squares[c] = b[0] * b[0] + b[1] * b[1] + b[2] * b[2];
        cosines[c] = (a[0] * b[0] + a[1] * b[1] + a[2] * b[2]) / squares[c];
        is_far |= cosines[c] < 0.5;
        if (fabs(a[0] * a[0] + a[1] * a[1] + a[2] * a[2] - squares[c]) > squares[c] / 8)
            return middle;
    }
    for (unsigned c = 0; is_far && c < 3; ++c)
        for (unsigned r = 0; r < 3; ++r)
            middle.c[c][r] = cosines[c] < -0.866 ? now->c[c][r]
                                                 : middle.c[c][r] / sqrt((1 + cosines[c]) / 2);
    return middle;
}

enum { HALF_SIDE = 30000 }; // of a square, in steps, to fill the grid as a baker would

// Cull a square for both pictures. Returns whether either list has it.
static bool lists_square(const shz_mat4x4_t *camera, uint64_t key)
{
    static const ShineStreamCorner corners[4] = {
        {0, -HALF_SIDE, -HALF_SIDE, 0, 0}, {0, HALF_SIDE, -HALF_SIDE, 0, 4},
        {0, -HALF_SIDE, HALF_SIDE, 0, 8}, {0, HALF_SIDE, HALF_SIDE, 0, -4},
    };
    static _Alignas(8) ShineStreamPlane plane = {.z = SHINE_STREAM_STEEPEST};
    plane.d = shine_bits_f32(4); // the count of corners
    static _Alignas(32) ShineStreamChunk chunk = {
        .corners = corners, .planes = &plane, .clusters = 1, .radius = 1.415f * HALF_SIDE,
    };
    ShineStreamRun runs[3], cut[3];
    const ShineStreamChunk *crossing[2];
    const ShineStreamView view = shine_tick_view(&tick, camera, key);
    ShineStreamRun *stop = shine_stream_cull(&chunk, 1, &view, runs, crossing);
    shine_stream_cull_near(crossing, &view, stop - 1, cut);
    return runs[0].first || cut[0].first;
}

// Cull a square, such as a door, that turns about one of its edges. The eye of
// the picture between can be in front of it when this tick's eye is behind.
// Every third square is a shadow on the floor, which its camera flattens.
static void test_cull(void)
{
    // The light goes along (0.3, -1, 0.4), and the floor is 1 below the eye.
    const Affine onto_floor = {{{1, 0, 0}, {0.3, 0, 0.4}, {0, 0, 1}, {0.3, -1, 0.4}}};
    static const double limits[5] = {0, 5, 20, 20, 180}; // of a square's turn, in degrees
    // In the last of these sizes, a camera's determinant is so small that its
    // square is 0.
    static const double sizes[4] = {1, 1, 0.05, 0.0005};
    unsigned only_between = 0, hidden = 0;
    for (unsigned n = 0; n < 20000; ++n) {
        const ShineWorldView last_lens = n % 2 ? random_lens() : screen;
        const Affine views[2] = {
            view_from(random_in(-0.2, 0.2), 0, 0, random_in(-3, 3), random_in(-3, 3)),
            view_from(0, 0, random_in(-0.2, 0.2), 0, 0),
        };
        const double most = limits[n % 5], size = sizes[n % 11 % 4], far = random_in(0, 20);
        Affine turn = view_from(HALF_SIDE, 0, 0, random_in(-most, most), 0);
        turn.c[3][0] += HALF_SIDE;
        Affine world[2] = {random_place(random_in(-far, far), random_in(-far, far), far)};
        for (unsigned c = 0; c < 3; ++c)
            for (unsigned r = 0; r < 3; ++r)
                world[0].c[c][r] *= 1000 * size / HALF_SIDE;
        const uint64_t key = n % 4 ? 1 : 0;
        world[1] = key ? times(&world[0], &turn) : world[0];
        if (n % 3 == 0)
            for (unsigned when = 0; when < 2; ++when)
                world[when] = times(&onto_floor, &world[when]);
        Affine last = times(&views[0], &world[0]), now = times(&views[1], &world[1]);
        shz_mat4x4_t last_camera = rounded(&last), camera = rounded(&now);
        init();
        begin_through(&last_lens, &views[0], false);
        const ShineTickDraw draw = {.camera = &last_camera, .key = key, .runs = &nothing};
        assert(shine_tick_stream(&tick, &draw, NULL, NULL));
        begin(&views[1], false);

        const bool is_listed = lists_square(&camera, key);
        last = through(&last_lens, &last);
        const Affine between = middle_of(&last, &now);
        bool shows_now = shows(&now, HALF_SIDE), shows_between = shows(&between, HALF_SIDE);
        assert(is_listed || !(shows_now || shows_between));
        only_between += shows_between && !shows_now;
        hidden += !is_listed;
    }
    // Planes alone would hide about 6,000, and the sides of the screen alone about
    // 8,200.
    assert(only_between > 200 && hidden > 9500);
}

enum { WHEEL = 7 }; // its key
static ShineStreamCorner wheel[CORNERS];

static void make_wheel(unsigned axle)
{
    for (unsigned i = 0; i < CORNERS; ++i) {
        double angle = 2 * M_PI * i / CORNERS;
        int16_t at[3];
        at[axle] = i % 2 ? 100 : -100;
        at[(axle + 1) % 3] = (int16_t)(400 * cos(angle));
        at[(axle + 2) % 3] = (int16_t)(400 * sin(angle));
        wheel[i] = (ShineStreamCorner){i, at[0], at[1], at[2], i == CORNERS - 1 ? -4 : 0};
    }
}

static Affine roll(unsigned axle, double degrees)
{
    double c = cos(degrees * M_PI / 180), s = sin(degrees * M_PI / 180);
    unsigned y = (axle + 1) % 3, z = (axle + 2) % 3;
    Affine turn = {{{0}}};
    turn.c[axle][axle] = 1;
    turn.c[y][y] = c, turn.c[y][z] = s, turn.c[z][y] = -s, turn.c[z][z] = c;
    return turn;
}

static void record_wheel(const Affine *to_view, bool is_prepared)
{
    static const uint32_t header[8] = {0x80840000};
    static const ShineStreamRun runs[3] = {{header, NULL}, {wheel, wheel + CORNERS}, {NULL, NULL}};
    shz_mat4x4_t camera = rounded(to_view);
    ShineTickDraw draw = {.camera = &camera, .key = WHEEL, .runs = runs};
    if (is_prepared)
        shine_tick_view(&tick, &camera, WHEEL);
    assert(shine_tick_stream(&tick, &draw, NULL, shades));
    // The same mesh in another list.
    draw.camera = NULL, draw.list = SHINE_HW_LIST_TRANS_POLY;
    assert(shine_tick_stream(&tick, &draw, NULL, shades));
}

// Check wheel number n of a picture, in both of its lists.
static void check_wheel(ShineTickPicture picture, unsigned n, const Affine *to_view)
{
    send(picture, 0);
    for (unsigned i = 0; i < CORNERS; ++i) {
        const float at[3] = {wheel[i].x, wheel[i].y, wheel[i].z};
        Point p = transform(to_view, at);
        double x = screen.cx + screen.scale_x * p.x / p.z;
        double y = screen.cy + screen.scale_y * p.y / p.z;
        for (unsigned list = 0; list <= SHINE_HW_LIST_TRANS_POLY; list += 2) {
            const uint32_t *packet = sent[0][list] + 8 * (n * (CORNERS + 1) + 1 + i);
            assert(is_vertex(packet) && packet[4] == i);
            assert(hypot(shine_bits_f32(packet[1]) - x, shine_bits_f32(packet[2]) - y) < 0.05);
        }
    }
}

// A wheel turns about its axle while it and the camera move. Once it turns by
// over 60 degrees, it has its own size in the picture between.
static void test_wheel(void)
{
    const Affine views[2] = {view_from(0, 1, 0, 3, 2), view_from(0.1, 1, 0.2, 0, 1)};
    for (unsigned n = 0; n < 3 * 180; ++n) {
        const unsigned axle = n / 180, degrees = n % 180;
        make_wheel(axle);
        Affine place = random_place(random_in(-2, 2), 0, random_in(8, 20)), cameras[2];
        const Affine turn = roll(axle, degrees);
        init();
        for (unsigned when = 0; when < 2; ++when) {
            cameras[when] = times(&views[when], &place);
            begin(&views[when], false);
            record_wheel(&cameras[when], true);
            place = times(&place, &turn);
            place.c[3][0] += 0.2;
        }
        if (degrees >= 55 && degrees <= 65) // the camera turns too
            continue;
        const Affine between = middle_of(&cameras[0], &cameras[1]);
        check_wheel(SHINE_TICK_BETWEEN, 0, &between);
        check_wheel(SHINE_TICK_FINAL, 0, &cameras[1]);
        const double *spoke = between.c[(axle + 1) % 3];
        double size = 1000 * length(spoke[0], spoke[1], spoke[2]);
        assert(size < 1.001 && size > (degrees < 60 ? 0.86 : 0.999));
    }
}

// What the tick finds of a wheel is for the draws of that wheel alone: not for a
// mesh with the same key, and not for one that has its place in a later tick.
static void test_after_wheel(void)
{
    const Affine view = view_from(0, 0, 0, 0, 0), place = random_place(0, 0, 9);
    const Affine turn = roll(0, 90), turned = times(&place, &turn), middle = mean(&place, &turned);
    make_wheel(0);
    init();
    for (unsigned when = 0; when < 4; ++when) {
        begin(&view, false);
        record_wheel(when % 2 ? &turned : &place, when == 1);
    }
    check_wheel(SHINE_TICK_BETWEEN, 0, &middle);
    begin(&view, false);
    record_wheel(&place, true);
    record_wheel(&turned, true);
    check_wheel(SHINE_TICK_BETWEEN, 1, &turned);
}

// A light straight down and a level camera flatten a shadow. Through a lens of
// powers of two, nothing is rounded, and the determinant is exactly 0. This tick
// has the back of the shadow. But its caster turned over and shrank, so the
// picture between has the front.
static void test_exactly_flat(void)
{
    const ShineWorldView lens = {.scale_x = 512, .scale_y = 512, .cx = 256, .cy = 256,
                                 .near_z = 0.125f, .width = 512, .height = 512};
    const Affine ahead = view_from(0, 0, 0, 0, 0);
    const Affine back = {{{0x1p-19, 0, 0}, {0, 0, 0x1p-19}, {0, 0, 0}, {0, -1, 4}}};
    Affine front = back;
    front.c[0][0] *= -3;
    const shz_mat4x4_t last_camera = rounded(&front), camera = rounded(&back);
    init();
    begin_through(&lens, &ahead, false);
    const ShineTickDraw draw = {.camera = &last_camera, .key = 1, .runs = &nothing};
    assert(shine_tick_stream(&tick, &draw, NULL, NULL));
    begin_through(&lens, &ahead, false);
    assert(!lists_square(&camera, 0));
    assert(lists_square(&camera, 1));
}

// A color multiplies the headers of both of a mesh's lists, in copies of them.
static void test_colors(void)
{
    static const float tint[4] = {1, 0.5f, 0.25f, 2};
    make_meshes();
    const Affine view = view_from(0, 0, 0, 0, 0);
    init();
    begin(&view, false);
    for (unsigned n = 0; n < 4; ++n) {
        meshes[n].list = SHINE_HW_LIST_OPAQUE_POLY;
        assert(record(&meshes[n], 1, &view, n & 1 ? tint : NULL));
    }
    const shz_mat4x4_t camera = rounded(&meshes[5].world[1]);
    const ShineTickDraw draw = {.camera = &camera, .runs = &nothing, .color = tint};
    assert(shine_tick_stream(&tick, &draw, meshes[5].runs, shades + 1));
    send(SHINE_TICK_BETWEEN, 0);
    for (unsigned at = 0; at < 5; ++at) {
        const unsigned n = at < 4 ? at : 5;
        const uint32_t *header = sent[0][0] + 8 * at * (CORNERS + 1);
        assert(!memcmp(header, headers[n], 16));
        for (unsigned i = 0; i < 4; ++i) {
            assert(shine_bits_f32(header[4 + i]) == (float)(4 + i) * (n & 1 ? tint[i] : 1));
            assert(shine_bits_f32(headers[n][4 + i]) == (float)(4 + i));
        }
    }
}

// A mesh can be in several lists. Its next draw has the same camera and key again,
// or leaves out the camera.
static void test_shared_matrix(void)
{
    make_meshes();
    const Affine views[2] = {view_from(0, 0, 0, 2, 0), view_from(0, 0, 0, 0, 0)};
    Mesh *mesh = &meshes[1]; // it has a key
    mesh->list = SHINE_HW_LIST_OPAQUE_POLY;
    assert(shine_tick_init(&tick, memory, MEMORY, 1, list_bytes));
    begin(&views[0], false);
    assert(record(mesh, 0, &views[0], NULL));
    begin(&views[1], false);
    const ShineTickDraw rest = {.runs = mesh->runs, .list = SHINE_HW_LIST_PUNCH_POLY};
    assert(!shine_tick_stream(&tick, &rest, NULL, shades + 1));
    assert(record(mesh, 1, &views[1], NULL));
    mesh->list = SHINE_HW_LIST_TRANS_POLY;
    assert(record(mesh, 1, &views[1], NULL));
    assert(shine_tick_stream(&tick, &rest, NULL, shades + 1));
    send(SHINE_TICK_BETWEEN, 0);
    assert(is_vertex(sent[0][0] + 8));
    const uint32_t *opaque = sent[0][SHINE_HW_LIST_OPAQUE_POLY];
    assert(!memcmp(opaque, sent[0][SHINE_HW_LIST_TRANS_POLY], LIST));
    assert(!memcmp(opaque, sent[0][SHINE_HW_LIST_PUNCH_POLY], LIST));

    // Another key has no place in a table of one, and what goes on from it has
    // no matrix. A mesh without a key needs no place.
    assert(!record(&meshes[5], 1, &views[1], NULL));
    assert(!shine_tick_stream(&tick, &rest, NULL, shades + 1));
    assert(shine_tick_packets(&tick, SHINE_HW_LIST_PUNCH_POLY, 1));
    assert(!shine_tick_stream(&tick, &rest, NULL, shades + 1));
    assert(record(&meshes[2], 1, &views[1], NULL));
    assert(shine_tick_stream(&tick, &rest, NULL, shades + 1));
}

// If two meshes have one key, each is culled and sent by its own camera. So the
// second draw sends what it would without the first. The meshes are far away, at
// the near plane, and off to both sides.
static void test_repeated_key(void)
{
    enum { PLACES = 4, KEY = 17 };
    static const double places_of[PLACES][3] = {{0, 0, 20}, {0, 0, 1}, {-12, 0, 15}, {12, 0, 15}};
    static _Alignas(8) ShineStreamPlane plane; // it hides nothing
    static _Alignas(32) ShineStreamChunk chunk;
    make_meshes();
    plane.d = shine_bits_f32(CORNERS);
    chunk = (ShineStreamChunk){.corners = meshes[1].corners, .planes = &plane, .clusters = 1,
                               .radius = 1733};
    memcpy(chunk.header, headers[1], sizeof chunk.header);
    const Affine views[2] = {view_from(0.1, 0, 0, 2, 0), view_from(0, 0, 0, 0, 0)};
    shz_mat4x4_t cameras[PLACES];
    for (unsigned i = 0; i < PLACES; ++i) {
        const Affine place = random_place(places_of[i][0], places_of[i][1], places_of[i][2]);
        cameras[i] = rounded(&place);
    }
    unsigned drawn = 0;
    for (unsigned n = 0; n < PLACES * PLACES * 4; ++n) {
        const bool has_past = n & 1;
        const ShineTickPicture picture = n & 2 ? SHINE_TICK_FINAL : SHINE_TICK_BETWEEN;
        const shz_mat4x4_t *first = &cameras[n / 4 % PLACES], *second = &cameras[n / 4 / PLACES];
        for (unsigned alone = 0; alone < 2; ++alone) {
            ShineTickDraw draw = {.camera = first, .key = KEY, .runs = &nothing};
            init();
            begin(&views[0], false);
            assert(!has_past || shine_tick_stream(&tick, &draw, NULL, NULL));
            begin(&views[1], false);
            assert(alone || shine_tick_stream(&tick, &draw, NULL, NULL));

            ShineStreamRun runs[3], cut[3];
            const ShineStreamChunk *crossing[2];
            const ShineStreamView view = shine_tick_view(&tick, second, KEY);
            ShineStreamRun *stop = shine_stream_cull(&chunk, 1, &view, runs, crossing);
            shine_stream_cull_near(crossing, &view, stop - 1, cut);
            draw.camera = second, draw.runs = runs;
            assert(shine_tick_stream(&tick, &draw, cut, shades + 1));
            drawn += send(picture, alone).of[0] > 0;
        }
        assert(!memcmp(sent[0], sent[1], sizeof sent[0]));
    }
    assert(drawn > PLACES * PLACES * 4);
}

// A list that has no room refuses its mesh. The mesh's next list is smaller and
// would fit, but can't have the matrix of the mesh before.
static void test_refused_runs(void)
{
    make_meshes();
    const Affine view = view_from(0, 0, 0, 0, 0);
    init();
    begin(&view, false);
    assert(record(&meshes[0], 1, &view, NULL));
    const ShineTickDraw rest = {.runs = meshes[1].runs, .list = SHINE_HW_LIST_PUNCH_POLY};
    assert(shine_tick_stream(&tick, &rest, NULL, shades + 1));
    assert(!shine_tick_runs(&tick, MEMORY / sizeof(ShineStreamRun)));
    assert(!shine_tick_stream(&tick, &rest, NULL, shades + 1));
    assert(record(&meshes[2], 1, &view, NULL));
}

// A body stops at the mesh that has no room. The next ones would take points
// that were never projected.
static void test_broken_body(void)
{
    make_meshes();
    const Affine view = view_from(0, 0, 0, 0, 0);
    const uint32_t small[SHINE_HW_LIST_COUNT] = {PACKET * (CORNERS + 4)};
    const shz_mat4x4_t camera = rounded(&meshes[0].world[1]);
    static const ShineStreamRun only_header[2] = {{headers[0], NULL}, {NULL, NULL}};
    ShineTickDraw whole = {.camera = &camera, .runs = meshes[0].runs}, part = whole;
    part.runs = only_header;
    assert(shine_tick_init(&tick, memory, MEMORY, KEYS, small));
    begin(&view, false);
    assert(record_points(&meshes[0], &whole, false, false));
    assert(record_points(&meshes[0], &part, true, false));
    assert(!record_points(&meshes[0], &whole, true, false));
    assert(!record_points(&meshes[0], &part, true, false));
    assert(record_points(&meshes[0], &part, false, false));
}

// A draw without room for a cut ends its body if a point of the body so far is
// too near. The point can be the draw's own, or one of the mesh before, and the
// draw can be another list of that mesh. What is linked after it isn't sent
// either, though it has room for a cut. The next body is.
static void test_unexpected_near(void)
{
    make_meshes();
    const Affine view = view_from(0, 0, 0, 0, 0);
    const Affine near = random_place(0, 0, 0);
    const shz_mat4x4_t far_camera = rounded(&meshes[0].world[1]), near_camera = rounded(&near);
    for (unsigned n = 0; n < 6; ++n) {
        const bool is_own_point = n % 3 == 0, is_other_list = n % 3 == 1;
        // One list is for what is sent of the body, one for what isn't, and one
        // for the next body.
        const ShineTickDraw first = {.camera = is_own_point ? &far_camera : &near_camera,
                                     .runs = meshes[0].runs, .list = SHINE_HW_LIST_PUNCH_POLY};
        ShineTickDraw dropped = {.camera = is_own_point ? &near_camera : &far_camera,
                                 .runs = meshes[0].runs, .list = SHINE_HW_LIST_TRANS_POLY};
        const ShineTickDraw next = {.camera = &far_camera, .runs = meshes[0].runs};
        const ShineTickDraw rest = {.runs = meshes[0].runs, .list = SHINE_HW_LIST_TRANS_POLY};
        ShineTickPoints projected = {.places = places};
        init();
        begin(&view, false);
        assert(record_points(&meshes[0], &first, false, !is_own_point));
        if (is_other_list)
            assert(shine_tick_points(&tick, &rest, &projected));
        else
            assert(record_points(&meshes[0], &dropped, true, false));
        dropped.camera = &far_camera;
        assert(record_points(&meshes[0], &dropped, true, true));
        projected.may_be_near = true;
        assert(shine_tick_points(&tick, &rest, &projected));
        assert(record_points(&meshes[0], &next, false, false));
        const Counts counts = send(n < 3 ? SHINE_TICK_BETWEEN : SHINE_TICK_FINAL, 0);
        assert(counts.of[SHINE_HW_LIST_PUNCH_POLY] && !counts.of[SHINE_HW_LIST_TRANS_POLY]);
        assert(counts.of[SHINE_HW_LIST_OPAQUE_POLY] == CORNERS + 1);
    }
}

// A mesh that comes into view is halfway there in the picture between, if it
// was recorded with an empty list while it didn't show.
static void test_hidden(void)
{
    make_meshes();
    const Affine view = view_from(0, 0, 0, 0, 0);
    Mesh *mesh = &meshes[1];
    init();
    begin(&view, false);
    ShineStreamRun *empty = shine_tick_runs(&tick, 1);
    *empty = nothing;
    const shz_mat4x4_t camera = rounded(&mesh->world[0]);
    const ShineTickDraw hidden = {.camera = &camera, .key = mesh->key, .runs = empty};
    assert(shine_tick_stream(&tick, &hidden, NULL, NULL));
    assert(shine_tick_runs(&tick, 1) == empty); // it took no memory
    assert(send(SHINE_TICK_FINAL, 0).of[0] == 0);
    begin(&view, false);
    assert(record(mesh, 1, &view, NULL));
    send(SHINE_TICK_BETWEEN, 0);
    for (unsigned i = 1; i <= CORNERS; ++i)
        assert(distance_from(sent[0][mesh->list] + 8 * i, &mesh->world[0], &mesh->world[1]) < 0.05);
}

// Every way that a draw takes memory and packets.
typedef enum { PLAIN, COLORED, IN_PLACE, CUT, COLORED_CUT, NEAR_POINTS, PACKETS, KINDS } Kind;

// A record is 32 bytes on the SH-4, and more where addresses take 8. Beside it,
// each takes a matrix, a list or two, and headers. The list of a mesh has 3 runs
// with its end. An empty one has only the end.
enum { RECORD = 6 * sizeof(void *) + 8, MATRIX = 64, HEADER = 32 };
enum { RUNS = 3 * sizeof(ShineStreamRun) };
#define LINES(bytes) (((bytes) + 31) / 32 * 32)

static const struct {
    size_t bytes, packets;
} sizes[KINDS] = {
    [PLAIN] = {MATRIX, 1 + CORNERS},
    [COLORED] = {MATRIX + LINES(RUNS) + HEADER, 1 + CORNERS},
    [IN_PLACE] = {MATRIX + LINES(RUNS), 1 + CORNERS},
    [CUT] = {MATRIX + LINES(RUNS), 1 + 4 * CORNERS},
    [COLORED_CUT] = {MATRIX + LINES(1) + LINES(RUNS) + HEADER, 1 + 4 * CORNERS},
    [NEAR_POINTS] = {MATRIX, 1 + 4 * CORNERS},
    [PACKETS] = {PACKET * TEXT, TEXT},
};

// The meshes that record_kind draws: one of points, and one of a stream.
static unsigned mesh_of(Kind kind)
{
    return kind == NEAR_POINTS ? 0 : 2;
}

static bool record_kind(Kind kind)
{
    static const float white[4] = {1, 1, 1, 1};
    const Mesh *mesh = &meshes[mesh_of(kind)];
    const shz_mat4x4_t camera = rounded(&mesh->world[1]);
    const bool has_cut = kind == CUT || kind == COLORED_CUT;
    ShineTickDraw draw = {.camera = &camera, .runs = has_cut ? &nothing : mesh->runs,
                          .color = kind == COLORED || kind == COLORED_CUT ? white : NULL};
    if (kind == NEAR_POINTS)
        return record_points(mesh, &draw, false, true);
    if (kind == PACKETS) {
        uint32_t *packets = shine_tick_packets(&tick, SHINE_HW_LIST_OPAQUE_POLY, TEXT);
        if (packets)
            memset(packets, 0, PACKET * TEXT);
        return packets;
    }
    if (kind == IN_PLACE) {
        ShineStreamRun *runs = shine_tick_runs(&tick, 3);
        if (!runs)
            return false;
        memcpy(runs, mesh->runs, sizeof mesh->runs);
        draw.runs = runs;
    }
    return shine_tick_stream(&tick, &draw, has_cut ? mesh->runs : NULL, shades + 1);
}

// Record one kind of draw until one is refused, and check that all before it
// are sent whole. Returns how many those are.
static size_t fill(Kind kind)
{
    const Affine view = view_from(0, 0, 0, 0, 0);
    begin(&view, false);
    size_t count = 0;
    while (record_kind(kind))
        ++count;
    size_t packets = kind == PACKETS ? TEXT : 1 + CORNERS; // for nothing is cut
    assert(send(SHINE_TICK_FINAL, 0).of[0] == count * packets);
    for (size_t i = 0; i < count * packets && kind != PACKETS; ++i) {
        const uint32_t *packet = sent[0][0] + 8 * i;
        if (i % packets)
            assert(packet[4] == (mesh_of(kind) << 16 | (i % packets - 1)));
        else
            assert(!memcmp(packet, headers[mesh_of(kind)], PACKET));
    }
    return count;
}

// Fill the tick's memory with each kind of draw, and then a list of the TA. It
// takes as many draws as fit, and writes nothing past its memory.
static void test_full(void)
{
    enum { GUARD = 64 };
    make_meshes();
    size_t least = 0; // what the tick and 4 keys take
    while (!shine_tick_init(&tick, memory, least, 4, list_bytes))
        ++least;
    for (Kind kind = 0; kind < KINDS; ++kind) {
        for (size_t bytes = least; bytes < least + 3000; bytes += 20) {
            assert(shine_tick_init(&tick, memory, bytes, 4, list_bytes));
            memset(memory + bytes, 0x55, GUARD);
            // A tick can use only whole lines of its memory.
            assert(fill(kind) == (bytes / 32 * 32 - least) / (RECORD + sizes[kind].bytes));
            assert(kind != IN_PLACE || !shine_tick_runs(&tick, 3));
            for (unsigned i = 0; i < GUARD; ++i)
                assert(memory[bytes + i] == 0x55);
        }
        for (uint32_t packets = 0; packets < 200; packets += 3) {
            const uint32_t small[SHINE_HW_LIST_COUNT] = {PACKET * packets};
            assert(shine_tick_init(&tick, memory, MEMORY, 4, small));
            assert(fill(kind) == packets / sizes[kind].packets);
            assert(fill(kind) == packets / sizes[kind].packets); // each tick has the whole list
        }
    }
}

// Fill the table of keys. What it has can come again, and any other key is
// refused. The keys differ in the low half alone, or in the high half.
static void test_full_keys(void)
{
    make_meshes();
    const Affine view = view_from(0, 0, 0, 0, 0);
    Mesh *mesh = &meshes[1];
    for (unsigned size = 0; size < 2 * KEYS; ++size) {
        const unsigned most = size / 2;
        assert(shine_tick_init(&tick, memory, MEMORY, most, list_bytes));
        begin(&view, false);
        for (unsigned n = 0; n <= most; ++n) {
            uint64_t number = (unsigned)rand() % 100000 * KEYS + n + 1; // no two are equal
            mesh->key = size % 2 ? number << 32 | 7 : (uint64_t)7 << 32 | number;
            assert(record(mesh, 1, &view, NULL) == (n < most));
            assert(record(mesh, 1, &view, NULL) == (n < most));
        }
        assert(record(&meshes[2], 1, &view, NULL));
    }
}

// The memory that the header asks for is always enough, and so are its limits.
static void test_limits(void)
{
    enum { MOST_KEYS = 65534, MOST_PACKETS = 65535 };
    enum { OWN = sizeof(void *) == 4 ? 640 : 704 }; // for the tick itself
    static _Alignas(32) char large[PACKET * (MOST_PACKETS + 2) + OWN];
    const uint32_t bytes[SHINE_HW_LIST_COUNT] = {sizeof large};
    for (unsigned keys = 0; keys <= MOST_KEYS; keys += keys < 100 ? 1 : 317)
        assert(shine_tick_init(&tick, large, 160 * (size_t)keys + OWN, keys, bytes));
    assert(shine_tick_init(&tick, large, 160 * (size_t)MOST_KEYS + OWN, MOST_KEYS, bytes));
    assert(!shine_tick_init(&tick, large, 320 * (size_t)MOST_KEYS, MOST_KEYS + 1, bytes));

    const Affine view = view_from(0, 0, 0, 0, 0);
    assert(shine_tick_init(&tick, large, sizeof large, 0, bytes));
    begin(&view, false);
    assert(!shine_tick_packets(&tick, SHINE_HW_LIST_OPAQUE_POLY, MOST_PACKETS + 1));
    assert(shine_tick_packets(&tick, SHINE_HW_LIST_OPAQUE_POLY, MOST_PACKETS));
}

// A list takes no more than one burst of the store queues can send, whatever
// size it is given. That burst starts in the first 64 KiB of the TA's 8 MiB.
static void test_longest_list(void)
{
    enum { LONGEST_RUN = 1 << 14 };
    static const ShineStreamCorner corners[LONGEST_RUN]; // only their addresses are read
    static const uint32_t endless[SHINE_HW_LIST_COUNT] = {UINT32_MAX, UINT32_MAX};
    const Affine view = view_from(0, 0, 0, 0, 0);
    const shz_mat4x4_t camera = rounded(&view);
    ShineStreamRun runs[2] = {{corners, NULL}, {NULL, NULL}};
    ShineTickDraw draw = {.camera = &camera, .runs = runs};
    for (draw.list = 0; draw.list < 2; ++draw.list) {
        assert(shine_tick_init(&tick, memory, MEMORY, 0, endless));
        begin(&view, false);
        size_t bytes = 0;
        for (size_t length = LONGEST_RUN; length; length /= 2)
            for (runs[0].end = corners + length; shine_tick_stream(&tick, &draw, NULL, shades);)
                bytes += PACKET * length;
        assert(bytes == SHINE_SQ_TA_BURST_BYTES);
        assert(0x10000 + bytes == 8 << 20);
    }
}

// Packets go out as they came in, in their order among the meshes. A record of
// none sends nothing.
static void test_packets(void)
{
    make_meshes();
    const Affine views[2] = {view_from(0, 0, 0, 9, 0), view_from(0, 0, 0, 0, 0)};
    meshes[0].list = meshes[1].list = SHINE_HW_LIST_TRANS_POLY;
    init();
    begin(&views[0], false);
    begin(&views[1], false);
    uint32_t text[8 * TEXT];
    for (unsigned i = 0; i < 8 * TEXT; ++i)
        text[i] = (uint32_t)rand();
    assert(record(&meshes[0], 1, &views[1], NULL));
    assert(shine_tick_packets(&tick, SHINE_HW_LIST_TRANS_POLY, 0));
    memcpy(shine_tick_packets(&tick, SHINE_HW_LIST_TRANS_POLY, TEXT), text, sizeof text);
    assert(record(&meshes[1], 1, &views[1], NULL));
    for (unsigned picture = 0; picture < 2; ++picture) {
        Counts counts = send((ShineTickPicture)picture, 0);
        assert(counts.of[SHINE_HW_LIST_TRANS_POLY] == 2 * (CORNERS + 1) + TEXT);
        assert(!memcmp(sent[0][SHINE_HW_LIST_TRANS_POLY] + 8 * (CORNERS + 1), text, sizeof text));
    }
}

// Record a strip that the near plane may cut, and a body of three meshes. The
// strips of the second and the third take points of the first. The third is in
// another list too.
static void record_near(const Affine *to_view, bool has_key)
{
    static ShinePointsCorner linked[2][CORNERS];
    static ShineStreamRun lists[2][3];
    static ShinePointsPlace body[3 * CORNERS];
    shz_mat4x4_t camera = rounded(to_view);
    ShineTickDraw draw = {.camera = &camera, .key = has_key ? 1 : 0, .runs = &nothing,
                          .list = SHINE_HW_LIST_OPAQUE_POLY};
    assert(shine_tick_stream(&tick, &draw, meshes[1].runs, shades + 1));

    draw.camera = NULL;
    for (unsigned n = 0; n < 3; ++n) {
        const Mesh *mesh = &meshes[3 * n];
        draw.runs = mesh->runs;
        if (n) {
            for (unsigned i = 0; i < CORNERS; ++i) {
                int point = i % 3 ? (int)i : (int)i - (int)(n * CORNERS);
                linked[n - 1][i] = point_corner(i, point, i == CORNERS - 1);
            }
            lists[n - 1][0] = mesh->runs[0];
            lists[n - 1][1] = (ShineStreamRun){linked[n - 1], linked[n - 1] + CORNERS};
            draw.runs = lists[n - 1];
        }
        const ShineTickPoints points = {
            .points = mesh->points[0], .shades = shades, .places = body + n * CORNERS,
            .stride = sizeof mesh->points[0], .count = CORNERS,
            .is_linked = n > 0, .may_be_near = true,
        };
        assert(shine_tick_points(&tick, &draw, &points));
    }
    const ShineTickPoints projected = {.places = body + 2 * CORNERS, .may_be_near = true};
    draw.list = SHINE_HW_LIST_TRANS_POLY;
    assert(shine_tick_points(&tick, &draw, &projected));
}

// If an edge is almost level with the near plane, rounding moves its cut along
// it. So a corner on the plane may be half a pixel off.
static bool is_same_corner(const uint32_t *a, const uint32_t *b)
{
    float inverse_z = shine_bits_f32(b[3]);
    float limit = inverse_z * screen.near_z > 0.999f ? 0.5f : 0.01f;
    for (unsigned i = 1; i < 3; ++i) {
        float x = shine_bits_f32(a[i]), y = shine_bits_f32(b[i]);
        if (fabsf(x - y) > limit + 1e-3f * fabsf(y))
            return false;
    }
    return fabsf(shine_bits_f32(a[3]) - inverse_z) < 1e-3f * inverse_z;
}

// The eye is among the meshes, so the near plane cuts most of them. The picture
// between has the packets of a tick whose camera is the mean of the two.
static void test_near_plane(void)
{
    enum { WHOLE = 4 * (CORNERS + 1) };
    unsigned cut = 0;
    double nearest = 0; // as 1 / z
    for (unsigned n = 0; n < 400; ++n) {
        make_meshes();
        const Affine views[2] = {
            view_from(random_in(-0.2, 0.2), 0, 0, random_in(-3, 3), 0),
            view_from(random_in(-0.2, 0.2), 0, 0, 0, random_in(-3, 3)),
        };
        Affine world = random_place(random_in(-0.5, 0.5), random_in(-0.5, 0.5), random_in(-1, 4));
        Affine last = times(&views[0], &world), now = times(&views[1], &world);
        Affine middle = mean(&last, &now);
        init();
        begin(&views[0], false);
        record_near(&last, true);
        begin(&views[1], false);
        record_near(&now, true);
        Counts counts = send(SHINE_TICK_BETWEEN, 0);
        // The other list has only the third mesh, which is the last in this
        // one.
        size_t count = counts.of[0], third = counts.of[SHINE_HW_LIST_TRANS_POLY];
        assert(third && !memcmp(sent[0][SHINE_HW_LIST_TRANS_POLY],
                                sent[0][0] + 8 * (count - third), PACKET * third));

        begin(&views[1], true);
        record_near(&middle, false);
        assert(send(SHINE_TICK_FINAL, 1).of[0] == count);
        for (size_t packet = 0; packet < count; ++packet) {
            const uint32_t *p = sent[0][0] + 8 * packet, *q = sent[1][0] + 8 * packet;
            assert(p[0] == q[0]);
            if (!is_vertex(p))
                continue;
            assert(is_same_corner(p, q));
            assert(shine_bits_f32(p[3]) > 0);
            nearest = fmax(nearest, shine_bits_f32(p[3]));
        }
        send(SHINE_TICK_BETWEEN, 0);
        assert(!memcmp(sent[0], sent[1], sizeof sent[0]));
        cut += count != WHOLE;
    }
    assert(cut > 100 && cut < 390);
    assert(fabs(nearest * screen.near_z - 1) < 0.001);
}

int main(void)
{
    for (unsigned i = 0; i < CORNERS; ++i)
        shades[i] = shine_f32_bits((float)i / CORNERS);
    test_midpoint();
    test_near_plane();
    test_turn();
    test_far_turn();
    test_slanted_turn();
    test_equal_pictures();
    test_margin();
    test_cull();
    test_exactly_flat();
    test_wheel();
    test_after_wheel();
    test_colors();
    test_shared_matrix();
    test_repeated_key();
    test_refused_runs();
    test_broken_body();
    test_unexpected_near();
    test_hidden();
    test_full();
    test_full_keys();
    test_limits();
    test_longest_list();
    test_packets();
    return 0;
}
