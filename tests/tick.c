// The UV word identifies each corner by its mesh index in the high half
// and its corner index in the low half. This lets the test check positions
// in double precision even when the draw order changes.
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

// These columns omit the fixed last row (0, 0, 0, 1).
typedef struct {
    double c[4][3];
} Affine;

typedef struct {
    Affine world[2]; // In record_both, 0 is the previous tick and 1 is this tick.
    uint64_t key;
    ShineHwList list;
    bool is_points, is_in_place; // An in-place list uses the tick's run storage.
    bool is_new;                 // absent from the previous tick
    ShineStreamCorner corners[CORNERS];
    ShinePointsCorner point_corners[CORNERS]; // same strip, indexed by point
    float points[CORNERS][6];                 // an unused normal doubles the stride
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

// Place a randomly oriented mesh at (x, y, z). One world unit spans
// 1,000 grid steps.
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

// Fold the lens change into the view matrix so the reference projection
// can use the fixed screen for both ticks.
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
            // Vary one half at a time to catch comparisons that ignore half the key.
            mesh->key = n % 4 == 1 ? (uint64_t)7 << 32 | n : (uint64_t)n << 32 | 7;
            mesh->world[1] = random_place(x + random_in(-0.3, 0.3), y, z + random_in(-0.3, 0.3));
            mesh->is_new = n % 10 == 1;
        }
        for (unsigned i = 0; i < 8; ++i)
            headers[n][i] = i < 4 ? (uint32_t)rand() & 0x7fffffff : shine_f32_bits((float)i);
        for (unsigned i = 0; i < CORNERS; ++i) {
            uint32_t corner_id = n << 16 | i;
            bool ends = i == CORNERS - 1;
            int shade = ends ? -4 : 4 * (int)i;
            float *at = mesh->points[i];
            for (unsigned axis = 0; axis < 3; ++axis)
                at[axis] = (float)(int)random_in(-1000, 1000);
            mesh->corners[i] = (ShineStreamCorner){corner_id, (int16_t)at[0], (int16_t)at[1],
                                                   (int16_t)at[2], (int16_t)shade};
            mesh->point_corners[i] = point_corner(corner_id, (int)i, ends);
        }
        mesh->runs[0] = shine_stream_header(headers[n]);
        mesh->runs[1] = mesh->is_points ? shine_points_corners(mesh->point_corners, CORNERS)
                                        : shine_stream_corners(mesh->corners, CORNERS);
        mesh->runs[2] = shine_stream_end();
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

// Return the packet count for each list in sent[to].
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

// Shuffle the second tick so only the keys can identify moving meshes.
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

// Project the midpoint in view space and check the packet's reciprocal
// depth. Return the distance in pixels from the projected midpoint.
static double midpoint_error(const uint32_t *packet, const Affine *a, const Affine *b)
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

// Both arrays put the current tick first. A new mesh keeps its current
// world transform even under the previous view.
static void check_places(const Affine views[2], const unsigned world_indices[2])
{
    for (unsigned picture = 0; picture < 2; ++picture) {
        Counts counts = send((ShineTickPicture)picture, 0);
        bool emitted[MESHES][CORNERS] = {0};
        unsigned seen = 0;
        for (unsigned list = 0; list < SHINE_HW_LIST_COUNT; ++list)
            for (size_t i = 0; i < counts.of[list]; ++i) {
                const uint32_t *packet = sent[0][list] + 8 * i;
                if (!is_vertex(packet))
                    continue;
                unsigned n = packet[4] >> 16, corner = packet[4] & 0xffff;
                assert(n < MESHES && corner < CORNERS);
                assert(!emitted[n][corner]);
                emitted[n][corner] = true;
                const Mesh *mesh = &meshes[n];
                assert(mesh->list == list);
                Affine now = times(&views[0], &mesh->world[world_indices[0]]);
                Affine last = times(&views[1], &mesh->world[world_indices[!mesh->is_new]]);
                const Affine *other = picture == SHINE_TICK_FINAL ? &now : &last;
                assert(midpoint_error(packet, &now, other) < 0.05);
                ++seen;
            }
        assert(seen == MESHES * CORNERS);
    }
}

// New meshes and meshes without keys move only with the camera. A cut
// still records the transforms that the following tick needs.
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

// Averaging views five degrees to either side of the midpoint scales the
// axes perpendicular to the turn by cos(5 degrees). After projection, yaw
// stretches the picture vertically and pitch stretches it horizontally.
static void test_turn(void)
{
    static const double limits[2] = {1, 1.3}; // pixel limits for yaw and pitch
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
                assert(midpoint_error(packet, &to_view, &to_view) < limits[up]);
                ++seen;
            }
        assert(seen > MESHES * CORNERS / 2);
    }
}

// A large camera turn causes a cut even when the caller requests a blend.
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

// For identical views or a cut, both pictures must agree byte for byte
// with a direct draw of the current meshes.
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

// The motion bound must cover a stationary point's displacement between
// the two pictures, even using the smaller distance to the eye.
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

static double triple(const double x[3], const double y[3], const double z[3])
{
    return (x[1] * y[2] - x[2] * y[1]) * z[0] + (x[2] * y[0] - x[0] * y[2]) * z[1]
           + (x[0] * y[1] - x[1] * y[0]) * z[2];
}

// Sample a 9 by 9 grid on the front of the square. Any visible sample
// requires the culler to keep the square.
static bool shows(const Affine *to_view, double half_side)
{
    const double *x = to_view->c[0];
    double front = triple(x, to_view->c[1], to_view->c[3]);
    double size = length(x[0], x[1], x[2]);
    if (front > -1e-3 * size * size) // Exclude back faces and nearly edge-on views.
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

// For a rigid turn by angle a, the cross products of corresponding unit
// axes sum to 2 sin(a) times the unit vector along the axle. Use Rodrigues'
// formula to turn the current axes back by a / 2, independently of the renderer.
static Affine middle_of(const Affine *last, const Affine *now)
{
    Affine middle = mean(last, now);
    double axis[3] = {0}, squares[3], trace = 0;
    for (unsigned c = 0; c < 3; ++c) {
        const double *a = last->c[c], *b = now->c[c];
        squares[c] = b[0] * b[0] + b[1] * b[1] + b[2] * b[2];
        double previous = a[0] * a[0] + a[1] * a[1] + a[2] * a[2];
        if (!squares[c] || fabs(previous - squares[c]) > squares[c] / 8)
            return middle;
        double dot = a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
        double product = sqrt(squares[c] * previous);
        trace += dot / product;
        for (unsigned r = 0; r < 3; ++r) {
            unsigned j = (r + 1) % 3, k = (r + 2) % 3;
            axis[r] += (a[j] * b[k] - a[k] * b[j]) / product;
        }
    }
    for (unsigned c = 0; c < 3; ++c) {
        unsigned d = (c + 1) % 3;
        double ab = 0, xy = 0;
        for (unsigned r = 0; r < 3; ++r) {
            ab += last->c[c][r] * last->c[d][r];
            xy += now->c[c][r] * now->c[d][r];
        }
        if (fmax(fabs(ab), fabs(xy)) > 0.01 * fmin(squares[c], squares[d]))
            return middle;
    }
    double before = triple(last->c[0], last->c[1], last->c[2]);
    double after = triple(now->c[0], now->c[1], now->c[2]);
    if (trace >= 2 || (before < 0) != (after < 0))
        return middle;
    if (trace < 1 - sqrt(3.0)) {
        memcpy(middle.c, now->c, 3 * sizeof middle.c[0]);
        return middle;
    }
    double norm = length(axis[0], axis[1], axis[2]);
    for (unsigned r = 0; r < 3; ++r)
        axis[r] /= norm;
    double c = sqrt((1 + trace) / 4), s = sqrt(1 - c * c);
    for (unsigned i = 0; i < 3; ++i) {
        const double *v = now->c[i];
        double along = v[0] * axis[0] + v[1] * axis[1] + v[2] * axis[2];
        for (unsigned r = 0; r < 3; ++r) {
            unsigned j = (r + 1) % 3, k = (r + 2) % 3;
            middle.c[i][r] = c * v[r] - s * (axis[j] * v[k] - axis[k] * v[j])
                             + (1 - c) * along * axis[r];
        }
    }
    return middle;
}

enum { HALF_SIDE = 30000 }; // grid steps from the center to one side of the square

// Return true if the square survives culling in either the regular or cut list.
static bool cull_square(const shz_mat4x4_t *camera, uint64_t key)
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

// A door turns about one edge. The camera can see its front between ticks
// even when the current view sees its back. Every third case projects the
// door's shadow onto the floor.
static void test_cull(void)
{
    // Light travels along (0.3, -1, 0.4) toward the floor at y = -1.
    const Affine onto_floor = {{{1, 0, 0}, {0.3, 0, 0.4}, {0, 0, 1}, {0.3, -1, 0.4}}};
    static const double limits[5] = {0, 5, 20, 20, 180}; // maximum turn in degrees
    // At the smallest size the squared determinant rounds to zero in float.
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

        const bool is_listed = cull_square(&camera, key);
        last = through(&last_lens, &last);
        const Affine between = middle_of(&last, &now);
        bool shows_now = shows(&now, HALF_SIDE), shows_between = shows(&between, HALF_SIDE);
        assert(is_listed || !(shows_now || shows_between));
        only_between += shows_between && !shows_now;
        hidden += !is_listed;
    }
    // Include squares visible only between ticks and reject a culler that
    // keeps too many hidden squares.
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

static _Alignas(32) const uint32_t wheel_header[8] = {0x80840000};
static const ShineStreamRun wheel_runs[3] = {
    {wheel_header, NULL}, {wheel, wheel + CORNERS}, {NULL, NULL},
};

static void record_wheel(const Affine *to_view, bool is_prepared)
{
    shz_mat4x4_t camera = rounded(to_view);
    ShineTickDraw draw = {.camera = &camera, .key = WHEEL, .runs = wheel_runs};
    if (is_prepared)
        shine_tick_view(&tick, &camera, WHEEL);
    assert(shine_tick_stream(&tick, &draw, NULL, shades + 1));
    draw.camera = NULL, draw.list = SHINE_HW_LIST_TRANS_POLY;
    assert(shine_tick_stream(&tick, &draw, NULL, shades + 1));
}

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
            for (unsigned j = 1; j <= 3; ++j)
                assert((packet[j] & 0x7f800000u) != 0x7f800000u);
            assert(fabs(shine_bits_f32(packet[3]) * p.z - 1) < 0.001);
            assert(hypot(shine_bits_f32(packet[1]) - x, shine_bits_f32(packet[2]) - y) < 0.05);
        }
    }
}

// For a fast turn about the axle the wheel should keep its size in the
// picture between ticks, even while the camera moves.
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
        if (degrees >= 55 && degrees <= 65) // Camera motion shifts the 60-degree threshold.
            continue;
        const Affine between = middle_of(&cameras[0], &cameras[1]);
        check_wheel(SHINE_TICK_BETWEEN, 0, &between);
        check_wheel(SHINE_TICK_FINAL, 0, &cameras[1]);
        const double *spoke = between.c[(axle + 1) % 3];
        double size = 1000 * length(spoke[0], spoke[1], spoke[2]);
        assert(size < 1.001 && size > (degrees < 60 ? 0.86 : 0.999));
    }
}

// At 75 degrees no individual axis turns by 60. At 120, restoring the
// lengths of the three means separately stretches the axle by a factor
// of sqrt(2). Check both angles with unequal scales and both windings.
static void test_diagonal_turn(void)
{
    const Affine view = view_from(0, 0, 0, 0, 0);
    make_wheel(2);
    for (int sign = -1; sign <= 1; sign += 2) {
        const Affine start = {{{sign * 0.002, 0, 0}, {0, .001, 0}, {0, 0, .0005}, {0, 0, 5}}};
        for (int angle = 75; angle <= 120; angle += 45) {
            double radians = angle * M_PI / 180;
            double c = cos(radians), s = sin(radians) / sqrt(3), d = (1 - c) / 3;
            const Affine turn = {{{c + d, d + s, d - s}, {d - s, c + d, d + s},
                                  {d + s, d - s, c + d}, {0, 0, 0}}};
            Affine end = times(&turn, &start);
            end.c[3][0] = 0.5, end.c[3][1] = 0, end.c[3][2] = 5;
            const Affine middle = middle_of(&start, &end);
            init();
            begin(&view, false);
            record_wheel(&start, true);
            begin(&view, false);
            record_wheel(&end, true);
            check_wheel(SHINE_TICK_BETWEEN, 0, &middle);
            check_wheel(SHINE_TICK_FINAL, 0, &end);
        }
    }
}

// At 60 degrees per tick the wheel must keep the linear mean. At 150
// degrees it must keep the halfway orientation. Rounding at different
// positions must never switch between the two rules or snap to the end.
static void test_turn_cutoffs(void)
{
    const Affine view = view_from(0, 0, 0, 0, 0);
    const Affine start = {{{.001, 0, 0}, {0, .001, 0}, {0, 0, .001}, {0, 0, 5}}};
    make_wheel(2);
    for (unsigned step = 60; step <= 150; step += 90) {
        Affine last = start;
        init();
        begin(&view, false);
        record_wheel(&last, true);
        for (unsigned i = 1; i <= 12; ++i) {
            const Affine turn = roll(2, step * i);
            const Affine half = roll(2, step * (i - 0.5));
            const Affine now = times(&start, &turn);
            const Affine middle = step == 60 ? mean(&last, &now) : times(&start, &half);
            begin(&view, false);
            record_wheel(&now, true);
            check_wheel(SHINE_TICK_BETWEEN, 0, &middle);
            last = now;
        }
    }
}

// A rigid half turn about the diagonal makes all three means parallel,
// though no single axis turns by 150 degrees. Use the final orientation
// there. Keep the mean for the other cases, including the flat shadow
// that also turns through 180 degrees.
static void test_turn_limits(void)
{
    const Affine ahead = view_from(0, 0, 0, 0, 0);
    const Affine place = {{{.001, 0, 0}, {0, .001, 0}, {0, 0, .001}, {0, 0, 5}}};
    const Affine diagonal = {{{-1./3, 2./3, 2./3}, {2./3, -1./3, 2./3},
                              {2./3, 2./3, -1./3}, {0, 0, 0}}};
    enum { RIGID, FLAT, THIN, SHEARED, REFLECTED, FLAT_HALF_TURN, CASES };
    make_wheel(2);
    for (unsigned n = 0; n < CASES; ++n) {
        Affine start = place;
        if (n == FLAT || n == FLAT_HALF_TURN)
            start.c[2][2] = 0;
        if (n == THIN || n == SHEARED)
            start.c[2][2] = 0x1p-40;
        if (n == SHEARED)
            start.c[2][0] = 0.001;
        const Affine turn = roll(2, n == FLAT_HALF_TURN ? 180 : 90);
        Affine end = times(&start, n == RIGID ? &diagonal : &turn);
        if (n == REFLECTED)
            end.c[2][2] = -end.c[2][2];
        end.c[3][0] += 0.5;
        Affine middle = mean(&start, &end);
        if (n == RIGID)
            memcpy(middle.c, end.c, 3 * sizeof end.c[0]);
        init();
        begin(&ahead, false);
        record_wheel(&start, true);
        begin(&ahead, false);
        record_wheel(&end, true);
        check_wheel(SHINE_TICK_BETWEEN, 0, &middle);
        check_wheel(SHINE_TICK_FINAL, 0, &end);
    }

    // Just past 150 degrees, small scale changes must leave every axis
    // in its final orientation.
    const Affine turn = roll(0, 151), end = times(&place, &turn);
    Affine previous = place;
    previous.c[0][0] *= 1.05;
    previous.c[1][1] *= 1.05;
    previous.c[2][2] *= 0.95;
    make_wheel(0);
    init();
    begin(&ahead, false);
    record_wheel(&previous, true);
    begin(&ahead, false);
    record_wheel(&end, true);
    check_wheel(SHINE_TICK_BETWEEN, 0, &end);
}

// A turn correction applies to one draw. It must expire before the next
// tick or a second draw with the same key.
static void test_turn_lifetime(void)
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
    record_wheel(&turned, false); // same key, independent draw without a view
    check_wheel(SHINE_TICK_BETWEEN, 1, &turned);
}

// Preparing a turn must preserve the runs. A refused wheel must leave
// all its space for the next mesh.
static void test_prepared_wheel(void)
{
    const Affine view = view_from(0, 0, 0, 0, 0);
    const Affine place = {{{.001, 0, 0}, {0, .001, 0}, {0, 0, .001}, {0, 0, 5}}};
    const Affine turn = roll(2, 90), turned = times(&place, &turn);
    const Affine between = middle_of(&place, &turned);
    const shz_mat4x4_t start = rounded(&place), end = rounded(&turned);
    make_wheel(2);
    for (unsigned first = 0; first < 2; ++first) {
        init();
        begin(&view, false);
        record_wheel(&place, true);
        begin(&view, false);
        ShineStreamRun *runs = first ? shine_tick_runs(&tick, 3) : NULL;
        shine_tick_view(&tick, &end, WHEEL);
        if (!first)
            runs = shine_tick_runs(&tick, 3);
        assert(runs && runs == shine_tick_runs(&tick, 3));
        memcpy(runs, wheel_runs, sizeof wheel_runs);
        ShineTickDraw draw = {.camera = &end, .key = WHEEL, .runs = runs};
        assert(shine_tick_stream(&tick, &draw, NULL, shades + 1));
        draw.camera = NULL, draw.list = SHINE_HW_LIST_TRANS_POLY;
        assert(shine_tick_stream(&tick, &draw, NULL, shades + 1));
        // A points draw can reuse the camera, but needs the uncorrected
        // mean to stay joined to its neighbors. Project even with no strips.
        const float xyz[] = {400, 0, 0};
        const ShineTickPoints points = {.points = xyz, .shades = shades, .places = places,
                                        .stride = sizeof xyz, .count = 1};
        draw.runs = &nothing;
        assert(shine_tick_points(&tick, &draw, &points));
        check_wheel(SHINE_TICK_BETWEEN, 0, &between);
        assert(fabs(places[0].x - (screen.cx + screen.scale_x * 0.2 / 5)) < 0.05);
        check_wheel(SHINE_TICK_FINAL, 0, &turned);
    }
    for (unsigned fits = 0; fits < 2; ++fits) {
        size_t bytes = shine_tick_size(1, 1) + (fits ? 64 : 32);
        assert(shine_tick_init(&tick, memory, bytes, 1, list_bytes));
        begin(&view, false);
        ShineTickDraw draw = {.camera = &start, .key = WHEEL, .runs = &nothing};
        assert(shine_tick_stream(&tick, &draw, NULL, NULL));
        begin(&view, false);
        // Discarding a prepared view must leave the arena intact.
        shine_tick_view(&tick, &end, WHEEL);
        shine_tick_view(&tick, &end, WHEEL);
        draw.camera = &end, draw.runs = wheel_runs;
        assert(shine_tick_stream(&tick, &draw, NULL, shades + 1) == fits);
        if (!fits) {
            draw.camera = &start;
            assert(shine_tick_stream(&tick, &draw, NULL, shades + 1));
        }
        assert(send(SHINE_TICK_BETWEEN, 0).of[0] == CORNERS + 1);
        const uint32_t *v = sent[0][0] + 8;
        const Affine *expected = fits ? &between : &place;
        const float at[3] = {wheel[0].x, wheel[0].y, wheel[0].z};
        Point p = transform(expected, at);
        assert(fabs(shine_bits_f32(v[1]) - screen.cx - screen.scale_x * p.x / p.z) < 0.05);
    }
}

// Changing the sign and scale of X brings the front of the square into
// view between ticks. With either sign of Z, the determinants of the current
// and mean matrices have opposite signs. Their product rounds to zero in float.
static void test_reversed_winding(void)
{
    const Affine ahead = view_from(0, 0, 0, 0, 0);
    const double s = 0x1p-25;
    for (int sign = -1; sign <= 1; sign += 2) {
        const Affine back = {{{s, 0, 0}, {0, s, 0}, {0, 0, sign * s}, {0, 0, 0.25}}};
        Affine front = back;
        front.c[0][0] *= -3;
        const Affine between = mean(&front, &back);
        assert(!shows(&back, HALF_SIDE) && shows(&between, HALF_SIDE));
        const shz_mat4x4_t camera = rounded(&back), last = rounded(&front);
        init();
        begin(&ahead, false);
        ShineTickDraw draw = {.camera = &camera, .key = 1, .runs = &nothing};
        assert(shine_tick_stream(&tick, &draw, NULL, NULL));
        draw.camera = &last, draw.key = 2;
        assert(shine_tick_stream(&tick, &draw, NULL, NULL));
        shz_mat4x4_t flat = camera;
        flat.col[2].z = sign * s * 0x7p-20;
        draw.camera = &flat, draw.key = 3;
        assert(shine_tick_stream(&tick, &draw, NULL, NULL));
        begin(&ahead, false);
        assert(!cull_square(&camera, 1)); // unchanged winding still culls
        assert(cull_square(&camera, 2));
        // The mean has a reliable determinant, but this tick's sign is uncertain.
        flat.col[2].z = sign * s * 0x3p-20;
        assert(cull_square(&flat, 3));
    }
}

// The shadow's zero Z column makes its determinant exactly zero. The lens
// scales and center are powers of two to keep the projection exact. The
// caster turned over and shrank, so this tick sees the back of the shadow
// and the picture between sees the front.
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
    assert(!cull_square(&camera, 0));
    assert(cull_square(&camera, 1));
}

// Tint copies of the headers in both lists and preserve the originals.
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

// Later lists of one mesh may repeat the camera and key or omit the camera.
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

    // A new key cannot fit in this one-slot table. Refusing the draw also
    // breaks the chain of draws that reuse its camera. Keyless meshes still fit.
    assert(!record(&meshes[5], 1, &views[1], NULL));
    assert(!shine_tick_stream(&tick, &rest, NULL, shades + 1));
    assert(shine_tick_packets(&tick, SHINE_HW_LIST_PUNCH_POLY, 1));
    assert(!shine_tick_stream(&tick, &rest, NULL, shades + 1));
    assert(record(&meshes[2], 1, &views[1], NULL));
    assert(shine_tick_stream(&tick, &rest, NULL, shades + 1));

    // A refused packet block breaks the chain just as a refused mesh does.
    assert(!shine_tick_packets(&tick, SHINE_HW_LIST_PUNCH_POLY, UINT16_MAX + 1u));
    assert(!shine_tick_stream(&tick, &rest, NULL, shades + 1));
}

// Each draw with a repeated key needs its own camera for culling and
// projection. Compare the second draw with the same mesh drawn alone.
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

// A smaller list could fit after the first list fails. It must still be
// refused because it would inherit the preceding mesh's matrix.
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

// Refusing a mesh also drops its linked successors. They could otherwise
// refer to points that were never projected.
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

// A draw without room for clipping stops the body if any point so far is
// too near. Later linked draws stay hidden even with room for clipping.
// A new body can draw normally.
static void test_unexpected_near(void)
{
    make_meshes();
    const Affine view = view_from(0, 0, 0, 0, 0);
    const Affine near = random_place(0, 0, 0);
    const shz_mat4x4_t far_camera = rounded(&meshes[0].world[1]), near_camera = rounded(&near);
    for (unsigned n = 0; n < 6; ++n) {
        const bool is_own_point = n % 3 == 0, is_other_list = n % 3 == 1;
        // Separate lists distinguish the first draw, the skipped draws and the next body.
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

// The child borrows a point behind the near plane. The tick reserves 13
// packets for a header and three corners. Clipping this triangle needs at
// most five, so an earlier writer can use the first eight slots.
static void test_borrowed_point(void)
{
    const Affine view = view_from(0, 0, 0, 0, 0);
    const shz_mat4x4_t camera = rounded(&view);
    const float parent[] = {0, 0.05f, 0}, child[] = {-0.2f, 0, 1, 0.2f, 0, 1};
    const ShinePointsCorner strip[] = {
        point_corner(0, -2, false), point_corner(1, 0, false), point_corner(2, 1, true),
    };
    static _Alignas(32) const uint32_t header[8] = {0x82840000};
    const ShineStreamRun runs[] = {
        shine_stream_header(header), shine_points_corners(strip, 3), shine_stream_end(),
    };
    const uint32_t budget[SHINE_HW_LIST_COUNT] = {[SHINE_HW_LIST_TRANS_POLY] = 13 * PACKET};
    assert(shine_tick_init(&tick, memory, MEMORY, 0, budget));
    begin(&view, false);
    ShineTickDraw draw = {.camera = &camera, .runs = &nothing};
    ShineTickPoints points = {.points = parent, .shades = shades, .places = places,
                              .stride = sizeof parent, .count = 1, .may_be_near = true};
    assert(shine_tick_points(&tick, &draw, &points));
    draw.runs = runs;
    draw.list = SHINE_HW_LIST_TRANS_POLY;
    points.points = child;
    points.places = places + 2;
    points.count = 2;
    points.is_linked = true;
    assert(shine_tick_points(&tick, &draw, &points));

    for (unsigned picture = 0; picture < 2; ++picture) {
        _Alignas(32) uint32_t buffer[13 * 8] = {0};
        uint32_t *cursors[SHINE_HW_LIST_COUNT] = {[SHINE_HW_LIST_TRANS_POLY] = buffer + 8 * 8};
        shine_tick_send(&tick, (ShineTickPicture)picture, cursors);
        assert(!cursors[SHINE_HW_LIST_OPAQUE_POLY]);
        assert(cursors[SHINE_HW_LIST_TRANS_POLY] == buffer + 13 * 8);
        assert(buffer[7 * 8] == 0 && !memcmp(buffer + 8 * 8, header, sizeof header));
        assert(buffer[12 * 8] == SHINE_PVR_EOL);
    }
}

// An empty list preserves the transform needed to interpolate a mesh
// when it comes back into view.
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
    assert(shine_tick_runs(&tick, 1) == empty); // The empty list left the run storage free.
    assert(send(SHINE_TICK_FINAL, 0).of[0] == 0);
    begin(&view, false);
    assert(record(mesh, 1, &view, NULL));
    send(SHINE_TICK_BETWEEN, 0);
    for (unsigned i = 1; i <= CORNERS; ++i)
        assert(midpoint_error(sent[0][mesh->list] + 8 * i, &mesh->world[0], &mesh->world[1]) < 0.05);
}

typedef enum { PLAIN, COLORED, IN_PLACE, CUT, COLORED_CUT, NEAR_POINTS, PACKETS, KINDS } Kind;

// A record has six pointers and eight more bytes. The table counts arena
// bytes beyond that record and the packet budget per draw. A full list
// has a header, a corner run and an end marker. An empty list keeps only
// the end marker.
enum { RECORD = 6 * sizeof(void *) + 8, MATRIX = 64, HEADER = 32 };
enum { RUNS = 3 * sizeof(ShineStreamRun) };
#define PADDED(bytes) (((bytes) + 31) / 32 * 32)

static const struct {
    size_t bytes, packets;
} sizes[KINDS] = {
    [PLAIN] = {MATRIX, 1 + CORNERS},
    [COLORED] = {MATRIX + PADDED(RUNS) + HEADER, 1 + CORNERS},
    [IN_PLACE] = {MATRIX + PADDED(RUNS), 1 + CORNERS},
    [CUT] = {MATRIX + PADDED(RUNS), 1 + 4 * CORNERS},
    [COLORED_CUT] = {MATRIX + PADDED(1) + PADDED(RUNS) + HEADER, 1 + 4 * CORNERS},
    [NEAR_POINTS] = {MATRIX, 1 + 4 * CORNERS},
    [PACKETS] = {PACKET * TEXT, TEXT},
};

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

// Record draws until one fails. Check the packet count and, for meshes,
// the headers and corner IDs. Return the number of accepted draws.
static size_t fill(Kind kind)
{
    const Affine view = view_from(0, 0, 0, 0, 0);
    begin(&view, false);
    size_t count = 0;
    while (record_kind(kind))
        ++count;
    size_t packets = kind == PACKETS ? TEXT : 1 + CORNERS; // No triangle actually needs clipping.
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

// Fill the arena and the TA list separately. A refused draw must leave
// all accepted draws intact.
static void test_full(void)
{
    enum { GUARD = 64 };
    make_meshes();
    size_t least = shine_tick_size(4, 0);
    for (Kind kind = 0; kind < KINDS; ++kind) {
        for (size_t bytes = least; bytes < least + 3000; bytes += 20) {
            assert(shine_tick_init(&tick, memory, bytes, 4, list_bytes));
            memset(memory + bytes, 0x55, GUARD);
            // Only whole cache lines count toward the arena size.
            assert(fill(kind) == (bytes / 32 * 32 - least) / (RECORD + sizes[kind].bytes));
            if (kind == IN_PLACE) {
                size_t left = (bytes / 32 * 32 - least) % (RECORD + sizes[kind].bytes);
                assert((shine_tick_runs(&tick, 3) != NULL) == (left >= RECORD + PADDED(RUNS)));
            }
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

// A full table must still accept existing keys and keyless draws. Vary
// only one half of each key to catch incomplete comparisons.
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
            uint64_t number = (unsigned)rand() % 100000 * KEYS + n + 1; // distinct modulo KEYS
            mesh->key = size % 2 ? number << 32 | 7 : (uint64_t)7 << 32 | number;
            assert(record(mesh, 1, &view, NULL) == (n < most));
            assert(record(mesh, 1, &view, NULL) == (n < most));
        }
        assert(record(&meshes[2], 1, &view, NULL));
    }
}

// For each key count tested, shine_tick_size(keys, 0) must fit exactly.
// One byte less must fail. Check the header's size bound on 32-bit targets.
static void test_limits(void)
{
    enum { MOST_KEYS = 65534, MOST_PACKETS = 65535 };
    static _Alignas(32) char large[160 * MOST_KEYS + 1024];
    const uint32_t bytes[SHINE_HW_LIST_COUNT] = {sizeof large};
    for (unsigned keys = 0;; keys += keys < 100 ? 1 : 317) {
        if (keys > MOST_KEYS)
            keys = MOST_KEYS;
        size_t fixed = shine_tick_size(keys, 0);
        assert(fixed && fixed <= sizeof large);
        if (sizeof(void *) == 4)
            assert(fixed <= 160 * (size_t)keys + 640);
        assert(!shine_tick_init(&tick, large, fixed - 1, keys, bytes));
        assert(shine_tick_init(&tick, large, fixed, keys, bytes));
        assert(shine_tick_size(keys, 3) == fixed + PADDED(3 * RECORD));
        if (keys == MOST_KEYS)
            break;
    }
    assert(!shine_tick_size(MOST_KEYS + 1, 0));
    assert(!shine_tick_size(0, SIZE_MAX));
    assert(!shine_tick_init(&tick, large, sizeof large, MOST_KEYS + 1, bytes));

    const Affine view = view_from(0, 0, 0, 0, 0);
    assert(shine_tick_init(&tick, large, sizeof large, 0, bytes));
    begin(&view, false);
    assert(!shine_tick_packets(&tick, SHINE_HW_LIST_COUNT, 1));
    assert(!shine_tick_packets(&tick, (ShineHwList)-1, 1));
    assert(!shine_tick_runs(&tick, 0));
    assert(!shine_tick_runs(&tick, SIZE_MAX));
    assert(!shine_tick_runs(&tick, SIZE_MAX / sizeof(ShineStreamRun) + 1));
    assert(!shine_tick_packets(&tick, SHINE_HW_LIST_OPAQUE_POLY, MOST_PACKETS + 1));
    assert(shine_tick_packets(&tick, SHINE_HW_LIST_OPAQUE_POLY, MOST_PACKETS));
}

// The first appearance of a key has its own matrix in the table. The rest
// of this arena holds just the runs and their record.
static void test_exact_runs(void)
{
    const Affine view = view_from(0, 0, 0, 0, 0);
    const shz_mat4x4_t camera = rounded(&view);
    size_t bytes = shine_tick_size(1, 1) + PADDED(RUNS);
    assert(shine_tick_init(&tick, memory, bytes, 1, list_bytes));
    begin(&view, false);
    ShineStreamRun *runs = shine_tick_runs(&tick, 3);
    assert(runs);
    memcpy(runs, wheel_runs, sizeof wheel_runs);
    const ShineTickDraw draw = {.camera = &camera, .key = WHEEL, .runs = runs};
    assert(shine_tick_stream(&tick, &draw, NULL, shades + 1));
    assert(!shine_tick_runs(&tick, 1));
}

// The SH-4 loops read two stream corners or one point corner up front.
// An empty list is valid. Empty runs and partial corners must be refused
// even if the combined spans would contain a whole number of corners.
static void test_short_runs(void)
{
    const Affine view = view_from(0, 0, 0, 0, 0);
    const shz_mat4x4_t camera = rounded(&view);
    const ShineStreamCorner corners[3] = {{0}};
    const ShinePointsCorner points[4] = {{0}};
    ShineStreamRun runs[] = {shine_stream_header(wheel_header), nothing, nothing, nothing};
    ShineTickDraw draw = {.camera = &camera, .key = WHEEL, .runs = runs};
    const ShineTickPoints body = {.count = 1, .places = places};
    const uint32_t budget[SHINE_HW_LIST_COUNT] = {PACKET * (CORNERS + 1)};
    assert(shine_tick_init(&tick, memory, MEMORY, 1, budget));
    begin(&view, false);
    for (size_t n = 0; n < 2; ++n) {
        runs[1] = shine_stream_corners(corners, n);
        assert(!shine_tick_stream(&tick, &draw, NULL, shades));
        draw.runs = &nothing;
        assert(!shine_tick_stream(&tick, &draw, runs, shades));
        draw.runs = runs;
    }
    runs[1] = shine_points_corners(points, 0);
    assert(!shine_tick_points(&tick, &draw, &body));
    runs[1] = runs[2] = shine_stream_corners(corners, 3);
    assert(!shine_tick_points(&tick, &draw, &body));
    runs[1] = shine_points_corners(points, 4);
    runs[2] = shine_points_corners(points, 2);
    assert(!shine_tick_stream(&tick, &draw, NULL, shades));
    draw.runs = wheel_runs;
    assert(shine_tick_stream(&tick, &draw, NULL, shades + 1));
}

// Repeating the same small arrays makes the total span wrap a 32-bit
// byte count at 4 GiB of point corners or 12 GiB of stream corners.
static void test_repeated_ranges(void)
{
    enum { REPEATS = 65536, COUNT = 8192 };
    static ShineStreamRun runs[REPEATS + 1];
    static _Alignas(8) const ShinePointsCorner points[COUNT];
    static _Alignas(8) const ShineStreamCorner corners[2 * COUNT];
    const Affine view = view_from(0, 0, 0, 0, 0);
    const shz_mat4x4_t camera = rounded(&view);
    const ShineTickDraw draw = {.camera = &camera, .runs = runs};
    init();
    begin(&view, false);
    for (size_t i = 0; i < REPEATS; ++i)
        runs[i] = (ShineStreamRun){points, points + COUNT};
    assert(!shine_tick_points(&tick, &draw, &(ShineTickPoints){.count = 1, .places = places}));
    for (size_t i = 0; i < REPEATS; ++i)
        runs[i] = (ShineStreamRun){corners, corners + 2 * COUNT};
    assert(!shine_tick_stream(&tick, &draw, NULL, shades));
    assert(!shine_tick_stream(&tick, &draw, runs, shades));
}

// A direct burst may start anywhere in the first 64 KiB of the TA input.
// Even the largest list must fit in the remaining part of the 8 MiB window.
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

// Raw packets go out unchanged between the two meshes in both pictures.
// An empty block sends nothing.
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

// The second and third meshes borrow points from the first. Draw the third
// mesh in another list as well, reusing its projected points.
static void record_near(const Affine *to_view, bool has_key)
{
    static _Alignas(8) ShinePointsCorner linked[2][CORNERS];
    static ShineStreamRun lists[2][3];
    static _Alignas(32) ShinePointsPlace body[3 * CORNERS];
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

// Rounding can move a cut along an edge nearly parallel to the plane.
// Near the plane, allow each screen coordinate an extra half pixel
// beyond the relative tolerance.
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

// Compare the picture between ticks with a draw through the mean camera.
// Packet counts and command words must match. Rounding can shift positions
// and reciprocal depths.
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
        // The translucent list repeats the last mesh in the opaque list.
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

// Very small grid scale must not underflow limit and produce Inf/NaN in eye_move.
static void test_tiny_scale_view(void)
{
    init();
    Affine v0 = view_from(0, 0, 0, 0, 0);
    Affine v1 = view_from(0.1, 0, 0, 0, 0);
    const float s = 0x1p-44f;
    shz_mat4x4_t c0 = {.elem2D = {{s, 0, 0, 0}, {0, s, 0, 0}, {0, 0, s, 0}, {0, 0, 5.0f, 1}}};
    shz_mat4x4_t c1 = {.elem2D = {{s, 0, 0, 0}, {0, s, 0, 0}, {0, 0, s, 0}, {0.1f, 0, 5.0f, 1}}};
    begin(&v0, false);
    const ShineTickDraw draw = {.camera = &c0, .key = 42, .runs = &nothing};
    assert(shine_tick_stream(&tick, &draw, NULL, NULL));
    begin(&v1, false);
    ShineStreamView sv = shine_tick_view(&tick, &c1, 42);
    assert((shine_f32_bits(sv.max_move) & 0x7f800000u) != 0x7f800000u &&
           (shine_f32_bits(sv.shrink) & 0x7f800000u) != 0x7f800000u &&
           (shine_f32_bits(sv.eye.w) & 0x7f800000u) != 0x7f800000u);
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
    test_reversed_winding();
    test_exactly_flat();
    test_diagonal_turn();
    test_wheel();
    test_turn_cutoffs();
    test_turn_limits();
    test_turn_lifetime();
    test_prepared_wheel();
    test_colors();
    test_shared_matrix();
    test_repeated_key();
    test_refused_runs();
    test_broken_body();
    test_unexpected_near();
    test_borrowed_point();
    test_hidden();
    test_full();
    test_full_keys();
    test_limits();
    test_exact_runs();
    test_short_runs();
    test_repeated_ranges();
    test_longest_list();
    test_packets();
    test_tiny_scale_view();
    return 0;
}
