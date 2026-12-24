// Stand among random strips, so that the near plane cuts many. Then cast rays
// from the eye through random pixels. Each must meet the same surfaces in what
// the packets draw as in the triangles before any cut, in double precision.
#include <assert.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "../src/pvr/stream_send.h"
#include <shine/pvr/header.h>
#include <shine/pvr/uv16.h>
#include <sh4zam/shz_xmtrx.h>

enum { CHUNKS = 10, CLUSTERS = 5, STRIPS = 5, LONGEST = 9 };
enum { MESHES = 6, POINTS = 11, MESH_STRIPS = 24 }; // linked meshes, and the most in each
enum { CORNERS = CHUNKS * CLUSTERS * STRIPS * LONGEST, SHADES = 64, MOST_HITS = 200 };

static const float NEAR_Z = 0.1f;
static const ShineWorldView screen = {.scale_x = 500, .scale_y = 480, .cx = 300, .cy = 250,
                                      .near_z = NEAR_Z, .width = 640, .height = 480};

typedef struct {
    double x, y, z;
} Point;

typedef struct {
    Point at;         // in the view
    double values[6]; // u, v, and then an intensity or the four channels of a color
} Corner;

// What a header says of its strips' shades.
typedef struct {
    bool colors; // they are packed ARGB
    bool flat;   // the last corner's fills the triangle
} Shading;

typedef struct {
    Corner corners[3]; // the third comes last in the strip
    Shading shading;
} Triangle;

typedef struct {
    double z, values[6];
    bool colors, shows, matched;
} Hit;

enum { INTENSITY = 2 << 4 }; // in a header, with a face color of its own

static ShineStreamCorner corners[CORNERS];
static _Alignas(8) ShineStreamPlane planes[CHUNKS][CLUSTERS];
static _Alignas(32) ShineStreamChunk chunks[CHUNKS];
static uint32_t shades[SHADES]; // intensities, with a color after each
static ShineStreamRun runs[CORNERS], cut[CORNERS];
static _Alignas(32) uint32_t packets[CORNERS * 4 * 8];
static Triangle uncut[CORNERS], drawn[CORNERS * 2];

static double random_in(double low, double high)
{
    return low + (high - low) * rand() / RAND_MAX;
}

static unsigned random_below(unsigned limit)
{
    return (unsigned)rand() % limit;
}

static double dot(Point a, Point b)
{
    return a.x * b.x + a.y * b.y + a.z * b.z;
}

static Point cross(Point a, Point b)
{
    return (Point){a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}

static Point add_scaled(Point a, double t, Point b)
{
    return (Point){a.x + t * b.x, a.y + t * b.y, a.z + t * b.z};
}

static Point scaled(double t, Point a)
{
    return (Point){t * a.x, t * a.y, t * a.z};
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

// The first word of a header. Every four numbers in a row give the four kinds of
// shading.
static uint32_t control_of(unsigned number)
{
    return SHINE_PCW_POLY | SHINE_PCW_UV16_BIT | (number & 1 ? 0 : INTENSITY) |
           (number & 2 ? 0 : SHINE_PCW_GOURAUD);
}

static Shading shading_of(uint32_t control)
{
    return (Shading){.colors = !(control & 3 << 4), .flat = !(control & SHINE_PCW_GOURAUD)};
}

static uint32_t random_shade(bool color)
{
    return color ? (uint32_t)rand() << 1 ^ (uint32_t)rand() : shine_f32_bits((float)random_in(0, 1));
}

static uint32_t random_uv(void)
{
    return shine_uv16_pack((float)random_in(-2, 2), (float)random_in(-2, 2));
}

static Point transform(const shz_mat4x4_t *m, double x, double y, double z)
{
    const float (*e)[4] = m->elem2D;
    double at[3];
    for (unsigned r = 0; r < 3; ++r)
        at[r] = e[0][r] * x + e[1][r] * y + e[2][r] * z + e[3][r];
    return (Point){at[0], at[1], at[2]};
}

static Corner corner_at(Point at, uint32_t uv, uint32_t shade, bool color)
{
    float u, v;
    shine_uv16_unpack(uv, &u, &v);
    Corner c = {at, {u, v}};
    if (color)
        for (unsigned i = 0; i < 4; ++i)
            c.values[2 + i] = shade >> 8 * i & 0xff;
    else
        c.values[2] = shine_bits_f32(shade);
    return c;
}

// Add a strip's next corner, the one at index i, and the triangle that it ends.
static unsigned add_corner(Triangle *triangles, unsigned count, Corner last[2], unsigned i, Corner c,
                           Shading shading)
{
    if (i >= 2) {
        // Every second triangle winds the other way.
        const Corner *a = &last[i & 1], *b = &last[~i & 1];
        triangles[count++] = (Triangle){{*a, *b, c}, shading};
    }
    last[0] = last[1];
    last[1] = c;
    return count;
}

// List the triangles that the packets up to end draw, taken back from the
// screen to the view. z_scale is how many times too great every z was when it
// was sent.
static unsigned read_packets(const uint32_t *end, double z_scale)
{
    unsigned count = 0, i = 0;
    Shading shading = {false, false};
    Corner last[2];
    for (const uint32_t *p = packets; p < end; p += 8) {
        if (p[0] >> 29 == 4) {
            assert(i == 0);
            shading = shading_of(p[0]);
            continue;
        }
        assert(p[0] >> 29 == 7);
        double z = 1 / (z_scale * shine_bits_f32(p[3]));
        assert(z > 0.9999 * NEAR_Z);
        Point at = {(shine_bits_f32(p[1]) - screen.cx) / screen.scale_x * z,
                    (shine_bits_f32(p[2]) - screen.cy) / screen.scale_y * z, z};
        count = add_corner(drawn, count, last, i++, corner_at(at, p[4], p[6], shading.colors), shading);
        if (p[0] & 0x10000000) {
            assert(i >= 3);
            i = 0;
        }
    }
    assert(i == 0);
    return count;
}

static bool same_point(Point a, Point b)
{
    return a.x == b.x && a.y == b.y && a.z == b.z;
}

// List where the ray through a pixel meets triangles past the near plane, and
// return how many it meets. Return -1 if rounding could change that number. The
// ray then passes within half a pixel of an edge, or meets a triangle at the
// plane. A triangle shows if it is clockwise on the screen, or if it isn't and
// mirrored is true.
static int cast(double x, double y, const Triangle *triangles, unsigned count, bool mirrored,
                Hit *hits)
{
    const Point ray = {(x - screen.cx) / screen.scale_x, (y - screen.cy) / screen.scale_y, 1};
    int found = 0;
    for (const Triangle *t = triangles; t < triangles + count; ++t) {
        const Corner *c = t->corners;
        double volume = dot(c[0].at, cross(c[1].at, c[2].at)), sum = 0, weights[3];
        double inside = 1e9; // pixels from the nearest edge, below 0 outside the triangle
        if (same_point(c[0].at, c[1].at) || same_point(c[1].at, c[2].at) || same_point(c[2].at, c[0].at))
            continue; // rounding could give it an area, and it has none
        for (unsigned i = 0; i < 3; ++i) {
            // The edge that faces corner i, as a line on the screen.
            Point edge = cross(c[(i + 1) % 3].at, c[(i + 2) % 3].at);
            weights[i] = dot(ray, edge);
            sum += weights[i];
            double slope = hypot(edge.x / screen.scale_x, edge.y / screen.scale_y);
            double pixels = slope > 0 ? weights[i] / slope : 0;
            inside = fmin(inside, volume > 0 ? pixels : -pixels);
        }
        if (inside < -0.5)
            continue;
        double z = volume / sum;
        if (inside > 0.5 && z < 0.999 * NEAR_Z)
            continue;
        if (inside < 0.5 || z < 1.001 * NEAR_Z)
            return -1;
        assert(found < MOST_HITS);
        Hit hit = {.z = z, .colors = t->shading.colors, .shows = (volume > 0) != mirrored};
        for (unsigned k = 0; k < 6; ++k)
            for (unsigned i = 0; i < 3; ++i)
                hit.values[k] += weights[i] / sum * c[t->shading.flat && k >= 2 ? 2 : i].values[k];
        hits[found++] = hit;
    }
    return found;
}

// The UVs here are below 2, and one of 16 bits is up to 1/256 off there.
static bool same(const Hit *a, const Hit *b)
{
    bool same = a->shows == b->shows && a->colors == b->colors && fabs(a->z / b->z - 1) < 1e-3;
    for (unsigned k = 0; k < 6; ++k)
        same &= fabs(a->values[k] - b->values[k]) < (k < 2 ? 0.0045 : a->colors ? 3 : 1e-3);
    return same;
}

// Cast rays at both lists of triangles. Each surface that a ray meets in drawn
// must be in uncut as well. One in uncut that faces the eye must be in drawn.
// Return how many rays were compared.
static unsigned compare(unsigned uncut_count, unsigned drawn_count, bool mirrored)
{
    unsigned compared = 0;
    for (unsigned n = 0; n < 60; ++n) {
        double x = random_in(0, screen.width), y = random_in(0, screen.height);
        Hit expected[MOST_HITS], got[MOST_HITS];
        int expected_count = cast(x, y, uncut, uncut_count, mirrored, expected);
        int got_count = cast(x, y, drawn, drawn_count, mirrored, got);
        if (expected_count < 0 || got_count < 0)
            continue;
        for (int i = 0; i < got_count; ++i) {
            int k = 0;
            while (k < expected_count && (expected[k].matched || !same(&got[i], &expected[k])))
                ++k;
            assert(k < expected_count);
            expected[k].matched = true;
        }
        for (int k = 0; k < expected_count; ++k)
            assert(expected[k].matched || !expected[k].shows);
        ++compared;
    }
    return compared;
}

// Lay strips side by side in a patch that faces along axis. rough is how far a
// corner can stand out of the patch, in steps of the strip. Return the end of
// the corners.
static ShineStreamCorner *lay_strips(ShineStreamCorner *c, Point middle, Point axis, double rough,
                                     bool color)
{
    const double step = 200 * pow(20, random_in(0, 1));
    Point across = unit(cross(axis, random_unit())), down = cross(axis, across);
    for (unsigned s = 0, strips = 1 + random_below(STRIPS); s < strips; ++s) {
        for (unsigned i = 0, count = 3 + random_below(LONGEST - 2); i < count; ++i, ++c) {
            Point p = add_scaled(middle, step * (i >> 1), across);
            p = add_scaled(p, step * (s + (i & 1)), down);
            p = add_scaled(p, rough * random_in(-step, step), axis);
            int shade = (int)(2 * random_below(SHADES / 4) + color) - (i + 1 == count ? SHADES / 2 : 0);
            *c = (ShineStreamCorner){
                random_uv(), (int16_t)lrint(p.x), (int16_t)lrint(p.y), (int16_t)lrint(p.z),
                (int16_t)(4 * shade),
            };
        }
    }
    return c;
}

static Point corner_of_grid(const ShineStreamCorner *c)
{
    return (Point){c->x, c->y, c->z};
}

// Make the plane that hides a cluster from behind. axis is near its normals.
static ShineStreamPlane plane_of(const ShineStreamCorner *first, const ShineStreamCorner *end,
                                 Point axis, Point center)
{
    double least = 1, rise = -1e9; // least is the cosine of the widest angle to a normal
    for (const ShineStreamCorner *strip = first, *c = first; c < end; ++c) {
        if (c - strip >= 2) {
            Point at = corner_of_grid(c), a = add_scaled(corner_of_grid(c - 2), -1, at);
            Point b = add_scaled(corner_of_grid(c - 1), -1, at);
            Point normal = unit((c - strip) & 1 ? cross(a, b) : cross(b, a));
            least = fmin(least, dot(axis, normal));
            rise = fmax(rise, dot(normal, add_scaled(center, -1, at)) / dot(axis, normal));
        }
        if (c->shade < 0)
            strip = c + 1;
    }
    const double cotangent = least / sqrt(fmax(1 - least * least, 1e-9));
    const double steep = least > 0.05 ? fmin(cotangent, SHINE_STREAM_STEEPEST) : 0;
    const Point slope = scaled(steep, axis);
    float d = (float)(steep * rise - dot(slope, center));
    d += fabsf(d) / 16384;
    const uint32_t count = (uint32_t)(end - first);
    return (ShineStreamPlane){(float)slope.x, (float)slope.y, (float)slope.z,
                              shine_bits_f32((shine_f32_bits(d) & ~UINT32_C(0xff)) | count)};
}

// The plane of a cluster that is never hidden.
static ShineStreamPlane open_plane(uint32_t count)
{
    return (ShineStreamPlane){.d = shine_bits_f32(count)};
}

static void bake(void)
{
    ShineStreamCorner *c = corners;
    for (unsigned n = 0; n < CHUNKS; ++n) {
        ShineStreamChunk *chunk = &chunks[n];
        const bool color = n & 1;
        const Point center = scaled(random_in(0, 3000), random_unit());
        *chunk = (ShineStreamChunk){
            .header = {control_of(n), 2u << SHINE_ISP_CULL_SHIFT | n}, .corners = c, .planes = planes[n],
            .clusters = CLUSTERS, .center = {(float)center.x, (float)center.y, (float)center.z},
        };
        Point axes[CLUSTERS];
        const ShineStreamCorner *ends[CLUSTERS + 1] = {c};
        for (unsigned i = 0; i < CLUSTERS; ++i) {
            axes[i] = random_unit();
            c = lay_strips(c, add_scaled(center, random_in(0, 3000), random_unit()), axes[i],
                           i % 3 * 0.2, color);
            ends[i + 1] = c;
        }
        for (const ShineStreamCorner *p = chunk->corners; p < c; ++p) {
            Point from = {p->x - center.x, p->y - center.y, p->z - center.z};
            chunk->radius = fmaxf(chunk->radius, 1.0001f * (float)sqrt(dot(from, from)));
        }
        for (unsigned i = 0; i < CLUSTERS; ++i)
            planes[n][i] = plane_of(ends[i], ends[i + 1], axes[i], center);
    }
}

// A camera at eye that looks any way. shear is how much it skews the grid.
static shz_mat4x4_t random_camera(Point eye, double shear)
{
    Point z = random_unit(), x = unit(cross(z, random_unit())), y = cross(z, x);
    Point steps[3] = {{1e-3, 0, 0}, {0, 1e-3, 0}, {0, 0, 1e-3}};
    shz_mat4x4_t m;
    for (unsigned i = 0; i < 3; ++i) {
        Point step = add_scaled(steps[i], shear * 1e-3, random_unit());
        m.col[i] = shz_vec4_init((float)dot(x, step), (float)dot(y, step), (float)dot(z, step), 0);
    }
    m.col[3] = shz_vec4_init((float)-dot(x, eye), (float)-dot(y, eye), (float)-dot(z, eye), 1);
    return m;
}

// Turn a camera about its eye by an angle, and then move it.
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

static double ahead_of(const shz_mat4x4_t *camera, const ShineStreamCorner *c)
{
    return transform(camera, c->x, c->y, c->z).z;
}

static unsigned list_uncut(const shz_mat4x4_t *camera)
{
    unsigned count = 0;
    for (const ShineStreamChunk *chunk = chunks; chunk < chunks + CHUNKS; ++chunk) {
        const ShineStreamCorner *c = chunk->corners;
        const Shading shading = shading_of(chunk->header[0]);
        for (unsigned k = 0; k < CLUSTERS; ++k) {
            Corner last[2];
            const ShineStreamCorner *end = c + (shine_f32_bits(chunk->planes[k].d) & 0xff);
            for (unsigned i = 0; c < end; ++c) {
                uint32_t shade = shades[SHADES / 2 + c->shade / 4];
                Corner at = corner_at(transform(camera, c->x, c->y, c->z), c->uv, shade, shading.colors);
                count = add_corner(uncut, count, last, i, at, shading);
                i = c->shade < 0 ? 0 : i + 1;
            }
        }
    }
    return count;
}

static bool same_place(const ShineStreamCorner *a, const ShineStreamCorner *b)
{
    return a->x == b->x && a->y == b->y && a->z == b->z;
}

// Return whether both packets are of one corner. The two loops that sent them
// round alike on the SH-4, but may not on another machine. A flat strip's first
// two shades can differ, for the TA doesn't read them.
static bool same_packet(const uint32_t *a, const uint32_t *b, bool flat)
{
    bool same = a[4] == b[4] && (flat || a[6] == b[6]);
    for (unsigned i = 1; i < 4; ++i) {
        float p = shine_bits_f32(a[i]), q = shine_bits_f32(b[i]);
        same &= fabsf(p - q) <= (i < 3 ? 0.001f : 0.0f) + 1e-5f * fabsf(q);
    }
    return same;
}

// Check what shine_stream_send_near sent for the cut list. A corner past the
// plane must have the packet that shine_stream_send makes of it. An edge must
// be cut at one place, to the bit, even if two triangles share it. Return how
// many edges were cut.
static unsigned check_cuts(const uint32_t *from, const uint32_t *end, const shz_mat4x4_t *camera)
{
    static uint32_t sent[CORNERS * 8], cut_at[CORNERS][2];
    static const ShineStreamCorner *edges[CORNERS][2];
    unsigned edge_count = 0, cut_count = 0;
    uint32_t *sent_end = sent;
    for (const ShineStreamRun *run = cut; run->first; ++run) {
        if (!run->end)
            continue;
        const ShineStreamRun list[2] = {*run, {NULL, NULL}};
        sent_end = shine_stream_send(list, sent_end, shades + SHADES / 2);
        for (const ShineStreamCorner *a = run->first; a < (const ShineStreamCorner *)run->end; ++a) {
            if (fabs(ahead_of(camera, a) - NEAR_Z) < 1e-6)
                return 0; // its packet would look like that of a cut
            for (const ShineStreamCorner *b = a + 1; b <= a + 2 && b[-1].shade >= 0; ++b) {
                if ((ahead_of(camera, a) > NEAR_Z) == (ahead_of(camera, b) > NEAR_Z))
                    continue;
                unsigned i = 0;
                while (i < edge_count && !(same_place(edges[i][0], a) && same_place(edges[i][1], b)) &&
                       !(same_place(edges[i][0], b) && same_place(edges[i][1], a)))
                    ++i;
                edges[i][0] = a, edges[i][1] = b;
                edge_count += i == edge_count;
            }
        }
    }
    bool flat = false;
    for (const uint32_t *p = from; p < end; p += 8) {
        if (p[0] >> 29 == 4) {
            flat = shading_of(p[0]).flat;
            continue;
        }
        if (fabsf(NEAR_Z * shine_bits_f32(p[3]) - 1) < 1e-6f) {
            unsigned i = 0;
            while (i < cut_count && memcmp(cut_at[i], &p[1], 8))
                ++i;
            memcpy(cut_at[i], &p[1], 8);
            cut_count += i == cut_count;
        } else {
            const uint32_t *q = sent;
            while (q < sent_end && !same_packet(p, q, flat))
                q += 8;
            assert(q < sent_end);
        }
    }
    assert(cut_count == edge_count);
    return cut_count;
}

// Check that a list for a still camera has no strip that it could do without.
// Such a strip is outside one side of the screen. In cut, one that doesn't
// reach the near plane is another. A small margin allows for rounding.
static void check_no_extra(const ShineStreamRun *list, const shz_mat4x4_t *camera)
{
    for (const ShineStreamRun *run = list; run->first; ++run) {
        double outside[4] = {1e9, 1e9, 1e9, 1e9}, nearest = 1e9;
        for (const ShineStreamCorner *c = run->first; run->end && c < (const ShineStreamCorner *)run->end; ++c) {
            const Point p = transform(camera, c->x, c->y, c->z);
            const double x = screen.scale_x * p.x + screen.cx * p.z, y = screen.scale_y * p.y + screen.cy * p.z;
            outside[0] = fmin(outside[0], -x);
            outside[1] = fmin(outside[1], x - screen.width * p.z);
            outside[2] = fmin(outside[2], -y);
            outside[3] = fmin(outside[3], y - screen.height * p.z);
            nearest = fmin(nearest, p.z);
            if (c->shade < 0) {
                for (unsigned i = 0; i < 4; ++i) {
                    assert(outside[i] < 0.01 * screen.scale_x);
                    outside[i] = 1e9;
                }
                assert(list != cut || nearest < NEAR_Z + 0.01);
                nearest = 1e9;
            }
        }
    }
}

static void check_lists(const ShineStreamRun *list_end, const shz_mat4x4_t *first,
                        const shz_mat4x4_t *second)
{
    assert(!list_end[-1].first && !list_end[-1].end);
    for (const ShineStreamRun *run = runs; run->first; ++run)
        for (const ShineStreamCorner *c = run->first; run->end && c < (const ShineStreamCorner *)run->end; ++c)
            assert(ahead_of(first, c) > NEAR_Z && ahead_of(second, c) > NEAR_Z);
    for (const ShineStreamRun *run = cut; run->first; ++run)
        assert(run->end || run[1].end); // every header has strips
}

// Set XMTRX to the sum of what shine_stream_camera sets for two cameras. It
// draws the picture halfway between them, with every z doubled.
static void set_sum(const shz_mat4x4_t *first, const shz_mat4x4_t *second,
                    const ShineStreamLens *lens)
{
    shz_mat4x4_t a, b;
    shine_stream_camera(first, lens);
    shz_xmtrx_store_4x4(&a);
    shine_stream_camera(second, lens);
    shz_xmtrx_store_4x4(&b);
    for (unsigned i = 0; i < 16; ++i)
        a.elem[i] += b.elem[i];
    shz_xmtrx_load_4x4(&a);
}

// Turn a camera into one that mirrors the grid, and flattens it if by is small.
// The TA then has to draw what is counterclockwise.
static void mirror(shz_mat4x4_t *camera, double by)
{
    camera->col[1] = shz_vec4_scale(camera->col[1], (float)-by);
    for (unsigned n = 0; n < CHUNKS; ++n)
        chunks[n].header[SHINE_HEADER_ISP_WORD] |= SHINE_ISP_CULL_MASK;
}

// Make a pair of lists for one camera. They must also serve a second one, which
// has turned and moved, and the picture halfway between the two.
static void test_streams(void)
{
    enum { STAYS, MOVES, TURNS, DOES_BOTH, TURNS_FAR, KINDS };
    unsigned compared = 0, cuts = 0;
    for (unsigned n = 0; n < 250; ++n) {
        if (n % 10 == 0)
            bake();
        const unsigned kind = n % KINDS;
        const bool mirrored = n % 10 >= 5;
        const double move = kind == STAYS || kind == TURNS ? 0 : random_in(0, 0.3);
        const double turn = kind == STAYS || kind == MOVES ? 0
                            : kind == TURNS_FAR            ? random_in(0.4, 1.4)
                                                           : random_in(0, 0.2);
        Point eye = scaled(random_in(0, 3), random_unit());
        shz_mat4x4_t first = random_camera(eye, n % 3 * 0.2);
        if (mirrored)
            mirror(&first, n % 4 ? 1 : pow(10, random_in(-9, -1)));
        const shz_mat4x4_t second = turn_and_move(&first, 0.99 * turn, 0.99 * move);

        const ShineStreamLens lens = shine_stream_lens(&screen);
        const ShineStreamView view = shine_stream_view(&first, &lens, (float)move, (float)turn);
        const ShineStreamChunk *crossing[CHUNKS + 1];
        ShineStreamRun *end = shine_stream_cull(chunks, CHUNKS, &view, runs, crossing);
        const size_t room = shine_stream_near_room(crossing);
        cut[room].first = runs; // a mark, to see that nothing is written past the room
        ShineStreamRun *near_end = shine_stream_cull_near(crossing, &view, end - 1, cut);
        assert(near_end <= end - 1 + room && cut[room].first == runs);
        check_lists(near_end, &first, &second);
        if (kind == STAYS) {
            check_no_extra(end - 1, &first);
            check_no_extra(cut, &first);
        }

        const uint32_t *shade_0 = shades + SHADES / 2;
        for (unsigned picture = 0; picture < (kind == TURNS_FAR ? 2 : 3); ++picture) {
            shz_mat4x4_t camera = picture == 1 ? second : first;
            shine_stream_camera(&camera, &lens);
            if (picture == 2) {
                for (unsigned i = 0; i < 16; ++i)
                    camera.elem[i] = (first.elem[i] + second.elem[i]) / 2;
                set_sum(&first, &second, &lens);
            }
            const float z_scale = picture == 2 ? 2 : 1;
            uint32_t *from = shine_stream_send(runs, packets, shade_0);
            uint32_t *stop = shine_stream_send_near(cut, from, shade_0, z_scale * NEAR_Z);
            assert(stop <= packets + sizeof(packets) / sizeof(*packets));
            compared += compare(list_uncut(&camera), read_packets(stop, z_scale), mirrored);
            if (picture < 2)
                cuts += check_cuts(from, stop, &camera);
        }
    }
    assert(compared > 10000 && cuts > 5000);
}

// Each mesh is about as deep as it is far from the eye, so its strips cross the
// plane many times. A corner may take a point of any mesh before its own, and
// every mesh has its own camera.
static void test_points(void)
{
    enum { ROOM = POINTS + 1, MESH_CORNERS = MESH_STRIPS * LONGEST };
    static float points[MESHES][POINTS][3];
    static uint32_t table[MESHES][POINTS];
    static _Alignas(32) ShinePointsPlace places[MESHES][ROOM];
    static _Alignas(8) ShinePointsCorner list[MESHES][MESH_CORNERS];
    const ShineStreamLens lens = shine_stream_lens(&screen);
    unsigned compared = 0, cut_meshes = 0;
    for (unsigned n = 0; n < 150; ++n) {
        const _Alignas(32) uint32_t header[8] = {control_of(n)};
        const Shading shading = shading_of(header[0]);
        Point views[MESHES][POINTS];
        uint32_t *packet = packets;
        unsigned count = 0;
        bool any_near = false;
        for (unsigned m = 0; m < MESHES; ++m) {
            shz_mat4x4_t camera = random_camera((Point){0, 0, 0}, 0);
            for (unsigned i = 0; i < 12; ++i)
                camera.elem[i] *= 1000;
            camera.col[3] = shz_vec4_init(0, 0, (float)random_in(-0.5, 1.5), 1);
            for (unsigned i = 0; i < POINTS; ++i) {
                for (unsigned k = 0; k < 3; ++k)
                    points[m][i][k] = (float)random_in(-0.6, 0.6);
                views[m][i] = transform(&camera, points[m][i][0], points[m][i][1], points[m][i][2]);
                table[m][i] = random_shade(shading.colors);
            }

            ShinePointsCorner *c = list[m];
            for (unsigned strips = 1 + random_below(MESH_STRIPS); strips; --strips) {
                Corner last[2];
                for (unsigned i = 0, end = 2 + random_below(LONGEST - 2); i <= end; ++i, ++c) {
                    unsigned owner = random_below(3) ? m : random_below(m + 1), point = random_below(POINTS);
                    const int number = (int)(owner * ROOM + point) - (int)(m * ROOM);
                    *c = (ShinePointsCorner){random_uv(), (i == end ? SHINE_PVR_EOL : SHINE_PVR_VERTEX) |
                                                              ((uint32_t)(16 * number) & 0xffff)};
                    Corner at = corner_at(views[owner][point], c->uv, table[owner][point], shading.colors);
                    count = add_corner(uncut, count, last, i, at, shading);
                }
            }
            const ShineStreamRun mesh[3] = {{header, NULL}, {list[m], c}, {NULL, NULL}};

            shine_stream_camera(&camera, &lens);
            if (shine_points_project(points[m][0], sizeof(points[m][0]), table[m], POINTS, places[m], NEAR_Z)) {
                shine_points_project_near(points[m][0], sizeof(points[m][0]), POINTS, places[m], NEAR_Z);
                any_near = true;
            }
            packet = any_near ? shine_points_send_near(mesh, packet, places[m], NEAR_Z)
                              : shine_points_send(mesh, packet, places[m]);
            cut_meshes += any_near;
        }
        assert(packet <= packets + sizeof(packets) / sizeof(*packets));
        compared += compare(count, read_packets(packet, 1), false);
    }
    assert(compared > 2000 && cut_meshes > 300);
}

// A camera can squeeze the grid almost into a line that is still many pixels
// wide. Two triangles meet at a right angle here, along a ridge across the line.
// Whichever way the camera skews the grid, one of them is clockwise on the
// screen, so their cluster has to be listed.
static void test_squeezed(void)
{
    static const ShineStreamCorner c[4] = {{0, 141, 141, 346, 0}, {0, -30000, 30000, 0, 0},
                                           {0, 30000, -30000, 0, 0}, {0, 245, 245, -200, -4}};
    static _Alignas(8) ShineStreamPlane plane;
    static _Alignas(32) ShineStreamChunk chunk = {.corners = c, .planes = &plane, .clusters = 1, .radius = 42500};
    const ShineStreamChunk *const crossing[2] = {&chunk, NULL};
    const ShineStreamLens lens = shine_stream_lens(&screen);
    chunk.header[SHINE_HEADER_ISP_WORD] = 2u << SHINE_ISP_CULL_SHIFT;
    plane = plane_of(c, c + 4, unit((Point){0.683, 0.683, 0.259}), (Point){0, 0, 0});
    assert(plane.x > 0.6f); // it can hide them
    for (unsigned n = 0; n < 1000; ++n) {
        const double roll = random_in(0, 6.283), skew = (n & 1 ? 1 : -1) * pow(10, random_in(-6, -3));
        const shz_mat4x4_t camera = {.elem2D = {
            {(float)(0.01 * cos(roll)), (float)(0.01 * sin(roll)), 0, 0},
            {(float)(0.01 * cos(roll + skew)), (float)(0.01 * sin(roll + skew)), 0, 0},
            {0, 0, 0, 0}, {0, 0, 3, 1}}};
        const ShineStreamView view = shine_stream_view(&camera, &lens, 0, 0);
        shine_stream_cull_near(crossing, &view, runs, cut);
        assert(runs[0].first && !cut[0].first);
    }
}

// A triangle is listed if the header's cull mode shows it, and hidden if not. It
// lies in the middle of the grid's depth. So it looks the same however thin the
// camera makes that depth, and also if the camera mirrors it.
static void test_mirrors(void)
{
    static const ShineStreamCorner c[3] = {{0, 0, 0, 0, 0}, {0, 900, 0, 0, 0}, {0, 0, 900, 0, -4}};
    static _Alignas(8) ShineStreamPlane plane = {.z = -SHINE_STREAM_STEEPEST};
    static _Alignas(32) ShineStreamChunk chunk = {.corners = c, .planes = &plane, .clusters = 1, .radius = 900};
    static const float depths[] = {1e-3f, 1e-5f, 1e-7f, 1e-9f, 0, -1e-9f, -1e-7f, -1e-5f, -1e-3f};
    const ShineStreamChunk *const crossing[2] = {&chunk, NULL};
    plane.d = open_plane(3).d;
    for (unsigned n = 0; n < 4 * sizeof(depths) / sizeof(*depths); ++n) {
        const bool lens_mirrors = n & 1, is_mode_3 = n & 2;
        const shz_mat4x4_t camera = {.elem2D = {{1e-3f, 0, 0, 0}, {0, 1e-3f, 0, 0}, {0, 0, depths[n / 4], 0}, {0, 0, 3, 1}}};
        ShineWorldView view_of_lens = screen;
        if (lens_mirrors)
            view_of_lens.scale_x *= -1;
        chunk.header[SHINE_HEADER_ISP_WORD] = (is_mode_3 ? 3u : 2u) << SHINE_ISP_CULL_SHIFT;
        const ShineStreamLens lens = shine_stream_lens(&view_of_lens);
        const ShineStreamView view = shine_stream_view(&camera, &lens, 0, 0);
        shine_stream_cull_near(crossing, &view, runs, cut);
        assert(!cut[0].first && !runs[0].first == (lens_mirrors != is_mode_3));
    }
}

// Every second strip is off the screen here, so each of the others needs a run
// of its own, and the list takes all of the room.
static void test_room(void)
{
    enum { COUNT = 39 };
    static ShineStreamCorner c[COUNT];
    static _Alignas(32) ShineStreamChunk chunk = {.corners = c, .clusters = 1, .radius = 4000};
    static _Alignas(8) ShineStreamPlane plane;
    chunk.planes = &plane;
    plane = open_plane(COUNT);
    const ShineStreamChunk *const crossing[2] = {&chunk, NULL};
    const shz_mat4x4_t camera = {.elem2D = {{1e-3f, 0, 0, 0}, {0, 1e-3f, 0, 0}, {0, 0, 1e-3f, 0}, {0, 0, 0, 1}}};
    const ShineStreamLens lens = shine_stream_lens(&screen);
    const ShineStreamView view = shine_stream_view(&camera, &lens, 0, 0);
    for (unsigned reaches = 0; reaches < 2; ++reaches) {
        for (unsigned i = 0; i < COUNT; ++i)
            c[i] = (ShineStreamCorner){0, i / 3 % 2 ? -30000 : 0, 0, reaches && i % 3 ? 50 : 3000,
                                       i % 3 == 2 ? -4 : 0};
        ShineStreamRun *end = shine_stream_cull_near(crossing, &view, runs, cut);
        const size_t room = shine_stream_near_room(crossing);
        assert((size_t)(end - runs) == (reaches ? 1 : room));
        assert(reaches ? cut[room - 2].first && !cut[room - 1].first : !cut[0].first);
    }
}

// A corner exactly on the plane counts as too near. What is left of a triangle
// must not depend on how the cut at such a corner rounds.
static void test_on_plane(void)
{
    const shz_mat4x4_t camera = {.elem2D = {{0x1p-10f, 0, 0, 0}, {0, 0x1p-10f, 0, 0}, {0, 0, 0x1p-10f, 0}, {0, 0, 0, 1}}};
    const ShineStreamLens lens = shine_stream_lens(&screen);
    const _Alignas(32) uint32_t header[8] = {0x80000020u};
    static const struct {
        int16_t z[3];
        unsigned corners; // of what is left of the triangle
    } cases[] = {{{1024, 2048, 2048}, 4}, {{1024, 2048, 512}, 3}, {{1024, 1024, 2048}, 3}, {{1024, 512, 1024}, 0}};
    shine_stream_camera(&camera, &lens);
    for (unsigned n = 0; n < sizeof(cases) / sizeof(*cases); ++n) {
        const int16_t *z = cases[n].z;
        const ShineStreamCorner strip[3] = {{0, 0, 0, z[0], 0}, {0, 900, 0, z[1], 0}, {0, 0, 900, z[2], -4}};
        const ShineStreamRun list[3] = {{header, NULL}, {strip, strip + 3}, {NULL, NULL}};
        uint32_t *end = shine_stream_send_near(list, packets, shades + 1, 1);
        assert(end == packets + 8 * (1 + cases[n].corners));
        for (uint32_t *p = packets + 8; p < end; p += 8)
            assert(shine_bits_f32(p[3]) > 0.499f && shine_bits_f32(p[3]) <= 1);
    }
}

// A transform rounds by more if the grid's middle is far from the eye. A corner
// just short of the plane must not go in runs even then.
static void test_rounding_when_sorted(void)
{
    enum { TRIES = 2000 };
    static ShineStreamCorner c[3];
    static _Alignas(32) ShineStreamChunk chunk = {.corners = c, .clusters = 1};
    static _Alignas(8) ShineStreamPlane plane;
    chunk.planes = &plane;
    plane = open_plane(3);
    const ShineStreamChunk *const crossing[2] = {&chunk, NULL};
    const ShineStreamLens lens = shine_stream_lens(&screen);
    unsigned listed[2] = {0, 0}; // in runs, and in cut
    for (unsigned n = 0; n < TRIES; ++n) {
        // These are the view's axes in the grid, at right angles.
        const Point z = random_unit(), x = unit(cross(z, random_unit())), y = cross(z, x);
        const Point near = {random_in(-2e4, 2e4), random_in(-2e4, 2e4), random_in(-2e4, 2e4)};
        c[0] = (ShineStreamCorner){0, (int16_t)near.x, (int16_t)near.y, (int16_t)near.z, 0};
        for (unsigned i = 1; i < 3; ++i) {
            Point p = add_scaled(corner_of_grid(&c[0]), 3000, z);
            p = add_scaled(add_scaled(p, i == 1 ? -3000 : 3000, x), 1000, y);
            c[i] = (ShineStreamCorner){0, (int16_t)p.x, (int16_t)p.y, (int16_t)p.z, i == 2 ? -4 : 0};
        }
        shz_mat4x4_t camera = {.elem2D = {{(float)(1e-3 * x.x), (float)(1e-3 * y.x), (float)(1e-3 * z.x), 0},
                                          {(float)(1e-3 * x.y), (float)(1e-3 * y.y), (float)(1e-3 * z.y), 0},
                                          {(float)(1e-3 * x.z), (float)(1e-3 * y.z), (float)(1e-3 * z.z), 0},
                                          {0, 0, 0, 1}}};
        const Point at = transform(&camera, c[0].x, c[0].y, c[0].z);
        const double past_by = pow(10, random_in(-7, -2)) * (random_below(2) ? 1 : -1);
        camera.col[3] = shz_vec4_init((float)-at.x, (float)-at.y,
                                      (float)(NEAR_Z + past_by - at.z), 1);
        const ShineStreamView view = shine_stream_view(&camera, &lens, 0, 0);
        shine_stream_cull_near(crossing, &view, runs, cut);
        assert(!runs[0].first != !cut[0].first);
        assert(!runs[0].first || ahead_of(&camera, &c[0]) > NEAR_Z);
        ++listed[!runs[0].first];
    }
    assert(listed[0] > 100 && listed[1] > 100);
}

// A cut knows an end past the plane by 1 / z, which rounding can put short of
// the plane. If the edge's other end is as close to the plane, the cut must
// still be between the two ends.
static void test_rounding_when_cut(void)
{
    static const _Alignas(32) uint32_t header[8] = {0x80000020u};
    static const _Alignas(8) ShinePointsCorner strip[3] = {{0, 0xe0000000u}, {0, 0xe0000010u}, {0, 0xf0000020u}};
    const ShineStreamRun list[3] = {{header, NULL}, {strip, strip + 3}, {NULL, NULL}};
    const float near_z = 0.5f, step = 0x1p-24f;
    for (int n = 0; n < 64; ++n) {
        const float inverse_z = 1 / (near_z + step * (float)(n % 8 - 6)), past_by = -step * (float)(1 + n / 8);
        const _Alignas(32) ShinePointsPlace places[4] = {
            {0, 100, 100, inverse_z}, {0, 300 * near_z, 100 * near_z, past_by}, {0, 100 * near_z, 300 * near_z, past_by},
        };
        const uint32_t *end = shine_points_send_near(list, packets, places, near_z);
        assert(end == packets + 8 * 4);
        for (const uint32_t *p = packets + 8; p < end; p += 8)
            for (unsigned i = 1; i < 3; ++i)
                assert(shine_bits_f32(p[i]) > 99.99f && shine_bits_f32(p[i]) < 300.01f);
    }
}

// An edge can run so close along the plane that 1 / z can't tell where the two
// meet. The cut can then be many pixels from there, but it must still be a point
// of the edge. Its place and UV must fit its shade, and the edge must be as good
// as on the plane there.
static void test_edge_along_plane(void)
{
    static const _Alignas(32) uint32_t header[8] = {SHINE_PCW_POLY | INTENSITY | SHINE_PCW_GOURAUD};
    static const _Alignas(8) ShinePointsCorner strip[3] = {
        {0, 0xe0000000u}, {0x3f800000u, 0xe0000010u}, {0x3f800000u, 0xf0000020u}, // u is 0, 1 and 1
    };
    static const float shade[3] = {0, 1, 1};
    const ShineStreamRun list[3] = {{header, NULL}, {strip, strip + 3}, {NULL, NULL}};
    const shz_mat4x4_t camera = {.elem2D = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}, {0, 0, 0, 1}}};
    const ShineStreamLens lens = shine_stream_lens(&screen);
    double farthest = 0;
    for (unsigned n = 0; n < 5000; ++n) {
        static _Alignas(32) ShinePointsPlace places[4];
        float at[3][3];
        for (unsigned i = 0; i < 3; ++i) {
            const double past_by = NEAR_Z * pow(2, random_in(-23, -1));
            at[i][0] = (float)random_in(-0.06, 0.06), at[i][1] = (float)random_in(-0.04, 0.04);
            at[i][2] = (float)(i == 0 ? NEAR_Z + past_by : NEAR_Z - past_by);
        }
        shine_stream_camera(&camera, &lens);
        assert(shine_points_project(at[0], sizeof(at[0]), shade, 3, places, NEAR_Z) == 2);
        shine_points_project_near(at[0], sizeof(at[0]), 3, places, NEAR_Z);
        assert(shine_points_send_near(list, packets, places, NEAR_Z) == packets + 8 * 4);
        for (unsigned i = 1; i < 3; ++i) {
            const uint32_t *p = packets + 8 * (1 + i);
            const double t = shine_bits_f32(p[6]);
            double on[3];
            for (unsigned k = 0; k < 3; ++k)
                on[k] = at[0][k] + t * ((double)at[i][k] - at[0][k]);
            const double x = screen.cx + screen.scale_x * on[0] / on[2], y = screen.cy + screen.scale_y * on[1] / on[2];
            assert(fabs(on[2] / NEAR_Z - 1) < 1e-6);
            assert(hypot(shine_bits_f32(p[1]) - x, shine_bits_f32(p[2]) - y) < 0.01);
            assert(fabs(shine_bits_f32(p[4] & 0xffff0000u) - t) < 1.0 / 256);

            const double exact = ((double)at[0][2] - NEAR_Z) / ((double)at[0][2] - at[i][2]);
            const double off = (exact - t) * ((double)at[i][0] - at[0][0]);
            farthest = fmax(farthest, fabs(off) / NEAR_Z * screen.scale_x);
        }
    }
    assert(farthest > 1);
}

static void test_empty_lists(void)
{
    const ShineStreamChunk *const crossing[1] = {NULL};
    const ShineStreamLens lens = shine_stream_lens(&screen);
    const shz_mat4x4_t camera = random_camera((Point){0, 0, 0}, 0);
    const ShineStreamView view = shine_stream_view(&camera, &lens, 0, 0);
    assert(shine_stream_near_room(crossing) == 1);
    assert(shine_stream_cull_near(crossing, &view, runs, cut) == runs + 1);
    assert(!runs[0].first && !runs[0].end && !cut[0].first && !cut[0].end);
    assert(shine_stream_send_near(cut, packets, shades, NEAR_Z) == packets);
    assert(shine_points_send_near(cut, packets, NULL, NEAR_Z) == packets);
}

int main(void)
{
    for (unsigned i = 0; i < SHADES; ++i)
        shades[i] = random_shade(i & 1);
    test_streams();
    test_points();
    test_squeezed();
    test_mirrors();
    test_room();
    test_on_plane();
    test_rounding_when_sorted();
    test_rounding_when_cut();
    test_edge_along_plane();
    test_empty_lists();
    return 0;
}
