// Sort strips that can use the uncut senders from those that need
// triangle clipping at the near plane.
#include "stream_send.h"
#include <shine/pvr/header.h>
#include <shine/pvr/sq.h>
#include <sh4zam/shz_mem.h>
#include <sh4zam/shz_scalar.h>
#include <sh4zam/shz_xmtrx.h>

// The PCW color type is zero for packed ARGB. Other supported headers
// use intensities.
enum { COLOR_TYPE = 3 << 4 };

typedef struct {
    ShineStreamRun *clear, *cut;  // the last run in each list, or the list's header
    const ShineStreamCorner *end; // of the corners to sort
} Sorting;

// Sort whole strips up to sorting->end. XMTRX maps (x, y, z, 1) to four
// side tests, the horizontal pair first. Keep the strip if each test is
// negative for at least one corner. The corners can differ.
//
// The first two results sum to -2 * (half_x * z + side_reach), where
// z is view depth. If any sum exceeds nearest, append the strip to cut.
// Otherwise append it to clear. Merge consecutive strips in the same list.
#ifdef __sh__
_Static_assert(sizeof(ShineStreamCorner) == 12 && offsetof(ShineStreamCorner, x) == 4 &&
               offsetof(ShineStreamCorner, shade) == 10 && sizeof(ShineStreamRun) == 8,
               "the loop's layout");

// Load n while testing p, the previous corner. Reuse the registers
// of q, the corner before p.
//
// START advances one corner. If T is set, count q as too near. Begin
// loading n. The branch sees T clear if q ends the strip, set otherwise.
//
// STEP finishes loading n and transforms it. Accumulate p's results
// with OR. Bit 31 of each side is set once a corner is inside it.
// STEP leaves T set if p is too near.
#define START(n, shade_n, branch)                                             \
    "movt %[b]\n\t"                                                           \
    "mov.w @%[c]+, %[a]\n\t"                                                  \
    "add %[b], %[near]\n\t"                                                   \
    "mov.w @%[c]+, %[b]\n\t"                                                  \
    "cmp/pz %[" #shade_n "]\n\t"                                              \
    "lds %[a], fpul\n\t"                                                      \
    branch "\n\t"                                                             \
    " float fpul, fr" #n "\n"
#define STEP(n, n1, n2, n3, shade_n, p, p1, p2, p3)                           \
    "lds %[b], fpul\n\t"                                                      \
    "float fpul, fr" #n1 "\n\t"                                               \
    "mov.l @%[c]+, %[" #shade_n "]\n\t"                                       \
    "fldi1 fr" #n3 "\n\t"                                                     \
    "add #4, %[c]\n\t"                                                        \
    "flds fr" #p ", fpul\n\t"                                                 \
    "exts.w %[" #shade_n "], %[b]\n\t"                                        \
    "sts fpul, %[a]\n\t"                                                      \
    "fadd fr" #p1 ", fr" #p "\n\t"                                            \
    "lds %[b], fpul\n\t"                                                      \
    "or %[a], %[right]\n\t"                                                   \
    "float fpul, fr" #n2 "\n\t"                                               \
    "flds fr" #p1 ", fpul\n\t"                                                \
    "sts fpul, %[b]\n\t"                                                      \
    "add #12, %[ahead]\n\t"                                                   \
    "flds fr" #p2 ", fpul\n\t"                                                \
    "fcmp/gt %[nearest], fr" #p "\n\t"                                        \
    "sts fpul, %[a]\n\t"                                                      \
    "or %[b], %[left]\n\t"                                                    \
    "flds fr" #p3 ", fpul\n\t"                                                \
    "ftrv xmtrx, fv" #n "\n\t"                                                \
    "sts fpul, %[b]\n\t"                                                      \
    "or %[a], %[bottom]\n\t"                                                  \
    "pref @%[ahead]\n\t"                                                      \
    "or %[b], %[top]\n\t"

// q ends the strip. c points to n's z. Back up 20 bytes to p, the
// corner just past q. List the strip if it passes the side tests.
// Branch to back unless p is sorting->end.
#define END_STRIP(back)                                                       \
    "mov %[c], %[a]\n\t"                                                      \
    "add #-20, %[a]\n\t"                                                      \
    "and %[left], %[right]\n\t"                                               \
    "and %[top], %[bottom]\n\t"                                               \
    "and %[bottom], %[right]\n\t"                                             \
    "cmp/pz %[right]\n\t"                                                     \
    "bt/s 7f\n\t"                                                             \
    " tst %[near], %[near]\n\t"                                               \
    "bt/s 5f\n\t"                                                             \
    " mov %[sorting], %[left]\n\t"                                            \
    "add #4, %[left]\n"                                                       \
    "5:\t"                                                                    \
    "mov.l @%[left], %[right]\n\t"                                            \
    "mov.l @(4, %[right]), %[bottom]\n\t"                                     \
    "cmp/eq %[first], %[bottom]\n\t"                                          \
    "bt 6f\n\t"                                                               \
    "add #8, %[right]\n\t"                                                    \
    "mov.l %[first], @%[right]\n\t"                                           \
    "mov.l %[right], @%[left]\n"                                              \
    "6:\t"                                                                    \
    "mov.l %[a], @(4, %[right])\n"                                            \
    "7:\t"                                                                    \
    "mov.l @(8, %[sorting]), %[right]\n\t"                                    \
    "mov %[a], %[first]\n\t"                                                  \
    "mov #0, %[left]\n\t"                                                     \
    "mov #0, %[bottom]\n\t"                                                   \
    "mov #0, %[top]\n\t"                                                      \
    "cmp/eq %[a], %[right]\n\t"                                               \
    "mov #0, %[near]\n\t"                                                     \
    "bf/s " back "\n\t"                                                       \
    " mov #0, %[right]\n\t"

static __attribute__((noinline)) void sort_strips(const ShineStreamCorner *first, float nearest,
                                                  Sorting *sorting)
{
    uint32_t right = 0, left = 0, bottom = 0, top = 0, near = 0, a, b, shade_0, shade_8;
    const void *c = &first->x, *ahead = first + 3;
    // The pipeline reads up to 20 bytes past the end. The caller
    // provides readable memory there, as required in stream.h.
    __asm__ volatile("mov.w @%[c]+, %[a]\n\t"
            "fldi1 fr11\n\t"
            "mov.w @%[c]+, %[b]\n\t"
            "lds %[a], fpul\n\t"
            "float fpul, fr8\n\t"
            "mov.l @%[c]+, %[shade_8]\n\t"
            "lds %[b], fpul\n\t"
            "add #4, %[c]\n\t"
            "exts.w %[shade_8], %[b]\n\t"
            "float fpul, fr9\n\t"
            "lds %[b], fpul\n\t"
            "mov.w @%[c]+, %[a]\n\t"
            "float fpul, fr10\n\t"
            "mov.w @%[c]+, %[b]\n\t"
            "lds %[a], fpul\n\t"
            "ftrv xmtrx, fv8\n\t"
            "float fpul, fr0\n"
            "1:\t"
            STEP(0, 1, 2, 3, shade_0, 8, 9, 10, 11)
            START(8, shade_8, "bf/s 3f")
            "2:\t"
            STEP(8, 9, 10, 11, shade_8, 0, 1, 2, 3)
            START(0, shade_0, "bt/s 1b")
            END_STRIP("1b")
            "bra 4f\n\t"
            " nop\n"
            "3:\t"
            END_STRIP("2b")
            "4:"
            : [c] "+&r"(c), [ahead] "+&r"(ahead), [first] "+&r"(first), [right] "+&r"(right),
              [left] "+&r"(left), [bottom] "+&r"(bottom), [top] "+&r"(top), [near] "+&r"(near),
              [a] "=&r"(a), [b] "=&r"(b), [shade_0] "=&r"(shade_0), [shade_8] "=&r"(shade_8)
            : [sorting] "r"(sorting), [nearest] "f"(nearest)
            : "fr0", "fr1", "fr2", "fr3", "fr8", "fr9", "fr10", "fr11", "fpul", "t", "memory");
}
#else
static void sort_strips(const ShineStreamCorner *c, float nearest, Sorting *sorting)
{
    while (c < sorting->end) {
        const ShineStreamCorner *first = c;
        bool right = false, left = false, bottom = false, top = false, near = false;
        do {
            shz_vec4_t outside = shz_xmtrx_transform_vec4(shz_vec4_init(c->x, c->y, c->z, 1.0f));
            right |= outside.x < 0.0f, left |= outside.y < 0.0f;
            bottom |= outside.z < 0.0f, top |= outside.w < 0.0f;
            near |= outside.x + outside.y > nearest;
        } while (c++->shade >= 0);
        if (!(right && left && bottom && top))
            continue;
        ShineStreamRun **last = near ? &sorting->cut : &sorting->clear;
        if ((*last)->end != first)
            *++*last = (ShineStreamRun){first, NULL};
        (*last)->end = c;
    }
}
#endif

static inline unsigned corners_of(const ShineStreamPlane *plane)
{
    return shine_f32_bits(plane->d) & 0xff;
}

size_t shine_stream_near_room(const ShineStreamChunk *const *crossing)
{
    size_t room = 1;
    for (; *crossing; ++crossing) {
        size_t corners = 0;
        for (unsigned i = 0; i < (*crossing)->clusters; ++i)
            corners += corners_of(&(*crossing)->planes[i]);
        room = shine_stream_add_chunk(room, corners / 3);
        if (!room)
            break;
    }
    return room;
}

ShineStreamRun *shine_stream_cull_near(const ShineStreamChunk *const *crossing,
                                       const ShineStreamView *view, ShineStreamRun *runs,
                                       ShineStreamRun *cut)
{
    const ShineStreamSides *x = &view->lens->x, *y = &view->lens->y;
    const bool mirrors = shine_stream_mirrors(view->lens);
    // Keep the camera rows to transform chunk centers while sort_strips
    // uses XMTRX for the side tests.
    const shz_vec4_t *m = view->camera->col;
    const shz_vec4_t rows[3] = {shz_vec4_init(m[0].x, m[1].x, m[2].x, m[3].x),
                                shz_vec4_init(m[0].y, m[1].y, m[2].y, m[3].y),
                                shz_vec4_init(m[0].z, m[1].z, m[2].z, m[3].z)};

    // A turn moves a point at distance d by up to turn * d. To show
    // after the turn, its depth must then reach least_ahead * d. Before
    // the turn the depth must reach (least_ahead - turn) * d.
    //
    // Expand each side by widen per unit of depth. Cap widen at 1 and
    // allow another overturn per unit of distance for the remainder.
    const float turn = view->max_turn;
    const float across = shz_divf(x->half + shz_fabsf(x->offset), x->scale);
    const float up = shz_divf(y->half + shz_fabsf(y->offset), y->scale);
    const float least_ahead = shz_inv_sqrtf_fsrra(1.0f + across * across + up * up);
    const float widen = shz_divf(turn, shz_fmaxf(least_ahead - turn, turn));
    const float overturn = shz_fmaxf(2.0f * turn - least_ahead, 0.0f);
    const float half_x = x->half + widen, half_y = y->half + widen;

    // Each row tests one widened side. Its dot product with a point
    // in view space is zero on the side and negative inside.
    const shz_mat4x4_t outside = {.col = {
        shz_vec4_init(x->scale, -x->scale, 0.0f, 0.0f),
        shz_vec4_init(0.0f, 0.0f, y->scale, -y->scale),
        shz_vec4_init(x->offset - half_x, -x->offset - half_x,
                      y->offset - half_y, -y->offset - half_y),
    }};
    shz_xmtrx_load_4x4(view->camera);
    shz_xmtrx_apply_reverse_4x4(&outside);
    const shz_vec4_t origin = shz_xmtrx_read_col(3); // where the grid's middle goes
    const float rounding = shine_stream_rounding(view);

    for (; *crossing; ++crossing) {
        const ShineStreamChunk *chunk = *crossing;
        shz_vec4_t center = shz_vec4_init(chunk->center[0], chunk->center[1], chunk->center[2],
                                          1.0f);
        shz_vec3_t from_eye = shz_vec3_init(shz_vec4_dot(center, rows[0]),
                                            shz_vec4_dot(center, rows[1]),
                                            shz_vec4_dot(center, rows[2]));
        float distance = shz_sqrtf(shz_vec3_dot(from_eye, from_eye));
        float farthest = distance + view->stretch * chunk->radius;

        // Expand the sides and advance the near plane to cover the
        // allowed camera motion and transform rounding. The extra unscaled
        // rounding guards narrow half_x lenses against ftrv drift in x+y.
        float side_reach = view->max_move * (1.0f + widen) +
                           overturn * (farthest + view->max_move) + rounding;
        float near_reach = view->max_move + turn * farthest + rounding;
        shz_xmtrx_write_col(3, shz_vec4_init(origin.x - side_reach, origin.y - side_reach,
                                             origin.z - side_reach, origin.w - side_reach));
        float nearest = -2.0f * (half_x * (view->lens->near_z + near_reach) +
                                 side_reach + rounding);

        // Keep equality here. If the eye is at the chunk center and
        // max_move is zero, a disabled plane can give the same zero
        // as the threshold.
        float slack = distance + (1.0f + SHINE_STREAM_STEEPEST) * view->max_move;
        float hidden_below = -view->shrink * slack;
        const shz_vec4_t eye = shz_vec4_scale(view->eye, shine_stream_side(chunk->header, mirrors));

        *runs = *cut = (ShineStreamRun){chunk->header, NULL};
        Sorting sorting = {.clear = runs, .cut = cut, .end = chunk->corners};
        const ShineStreamCorner *shown = chunk->corners; // clusters from here to sorting.end show
        for (const ShineStreamPlane *p = chunk->planes, *end = p + chunk->clusters; p < end; ++p) {
            const ShineStreamCorner *next = sorting.end + corners_of(p);
            if (shz_vec4_dot(shz_vec4_init(p->x, p->y, p->z, p->d), eye) < hidden_below) {
                if (shown < sorting.end)
                    sort_strips(shown, nearest, &sorting);
                shown = next;
            }
            sorting.end = next;
        }
        if (shown < sorting.end)
            sort_strips(shown, nearest, &sorting);

        // The next chunk or the end marker overwrites a header with no strips.
        if (sorting.clear > runs)
            runs = sorting.clear + 1;
        if (sorting.cut > cut)
            cut = sorting.cut + 1;
    }
    *cut = (ShineStreamRun){NULL, NULL};
    *runs++ = (ShineStreamRun){NULL, NULL};
    return runs;
}

// Past the near plane, store screen coordinates and 1/z. On or behind
// it, keep x and y undivided and store z - near_z in the same slot as
// 1/z. Clamp the difference below zero so its sign marks the second case.
typedef struct {
    float x, y;
    union {
        float inverse_z, past_by;
    };
    uint32_t shade, uv;
    bool ends_strip;
} Vertex;

typedef struct {
    uint32_t *packet; // where the next packet goes
    float near_z, inverse_near;
    bool colors; // packed ARGB instead of intensities
    bool flat;   // Gouraud shading is off
} Output;

static inline Output start_output(void *sq, float near_z)
{
    return (Output){.packet = sq, .near_z = near_z,
                    .inverse_near = shz_inv_sqrtf_fsrra(near_z * near_z)};
}

static inline void put_header(Output *out, const uint32_t *header)
{
    out->packet = shine_sq_emit_words(out->packet, header);
    out->colors = !(header[0] & COLOR_TYPE);
    out->flat = !(header[0] & SHINE_PCW_GOURAUD);
}

static inline void put(Output *out, uint32_t control, const Vertex *v)
{
    out->packet = shine_sq_emit_vtx16(out->packet, control, v->x, v->y,
                                      v->inverse_z, v->uv, v->shade);
}

static inline bool is_past(const Vertex *v)
{
    return v->inverse_z >= 0.0f;
}

static inline float mix(float a, float b, float t)
{
    return a + t * (b - a);
}

// Mix two channels at once. The eight spare bits above each channel
// hold the high bits of the weighted sum.
static inline uint32_t mix_colors(uint32_t a, uint32_t b, float t)
{
    const uint32_t channels = 0x00ff00ff;
    uint32_t to = (uint32_t)(int32_t)(256.0f * t), from = 256 - to;
    uint32_t red_blue = (a & channels) * from + (b & channels) * to;
    uint32_t alpha_green = (a >> 8 & channels) * from + (b >> 8 & channels) * to;
    return (red_blue >> 8 & channels) | (alpha_green & ~channels);
}

// Interpolate the two high halves as UV16 values and round the result
// to the nearest UV16. The caller discards the low half.
static inline uint32_t mix_halves(uint32_t a, uint32_t b, float t)
{
    float mixed = mix(shine_bits_f32(a & 0xffff0000), shine_bits_f32(b & 0xffff0000), t);
    return shine_f32_bits(mixed) + 0x8000;
}

// Put the endpoint past the plane first on every edge. Both triangles
// sharing an edge then compute the same intersection bit for bit, so
// rounding can't open a crack.
static void put_cut(Output *out, uint32_t control, const Vertex *past, const Vertex *near)
{
    // Measure both distances in units of past's depth. Rounding in 1/z
    // can put past just short of the plane. Take the absolute distance
    // so the interpolation stays on the edge.
    float past_part = shz_fabsf(1.0f - out->near_z * past->inverse_z);
    float near_part = -near->past_by * past->inverse_z;
    float inverse_whole = shz_invf_fsrra(past_part + near_part);
    float t = past_part * inverse_whole;

    // past's x and y are already divided by its depth. Multiply their
    // weight near_part by that depth to recover -near->past_by.
    float scale = out->inverse_near * inverse_whole;
    Vertex cut = {
        .x = scale * (past_part * near->x - near->past_by * past->x),
        .y = scale * (past_part * near->y - near->past_by * past->y),
        .inverse_z = out->inverse_near,
        .uv = (mix_halves(past->uv, near->uv, t) & 0xffff0000) |
              mix_halves(past->uv << 16, near->uv << 16, t) >> 16,
    };
    cut.shade = out->colors ? mix_colors(past->shade, near->shade, t)
                            : shine_f32_bits(mix(shine_bits_f32(past->shade),
                                                 shine_bits_f32(near->shade), t));
    put(out, control, &cut);
}

// Emit the clipped triangle as a separate strip. c is its last corner.
static __attribute__((noinline)) void cut_triangle(Output *out, Vertex *a, Vertex *b, Vertex *c)
{
    // Flat shading uses the last corner's shade. Give it to every
    // output corner because clipping may change which one comes last.
    // The next triangle takes its shade from a new corner.
    if (out->flat)
        a->shade = b->shade = c->shade;

    // Turn the triangle until a is alone on its side of the plane.
    while (is_past(b) != is_past(c)) {
        Vertex *first = a;
        a = b, b = c, c = first;
    }
    if (is_past(a)) {
        put(out, SHINE_PVR_VERTEX, a);
        put_cut(out, SHINE_PVR_VERTEX, a, b);
        put_cut(out, SHINE_PVR_EOL, a, c);
    } else {
        put_cut(out, SHINE_PVR_VERTEX, b, a);
        put(out, SHINE_PVR_VERTEX, b);
        put_cut(out, SHINE_PVR_VERTEX, c, a);
        put(out, SHINE_PVR_EOL, c);
    }
}

// For a stream, table points to shade 0. For indexed points, it
// points to the mesh's first ShinePointsPlace.
typedef Vertex Reader(const void *corner, const void *table, float near_z);

// Emit the visible part of one strip. Return the address after its
// last corner. size is the corner stride in bytes.
static inline __attribute__((always_inline)) const void *
cut_strip(Output *out, const void *strip, size_t size, const void *table, Reader *read)
{
    const char *corner = strip;
    Vertex ring[3], *a = ring, *b = ring + 1, *c = ring + 2; // the last three corners
    // How many corners in a row are past the plane or too near, up to c.
    unsigned past = 0, near = 0;
    for (unsigned i = 0;; ++i) {
        Vertex *oldest = a;
        a = b, b = c, c = oldest;
        *c = read(corner, table, out->near_z);
        corner += size;
        if (is_past(c)) {
            // Three consecutive corners past the plane start an uncut
            // strip. Hold back c so it can end the strip if it is the
            // last corner or the next one is too near.
            near = 0;
            if (++past == 3) {
                if (i & 1)
                    put(out, SHINE_PVR_VERTEX, a); // twice, to wind the right way
                put(out, SHINE_PVR_VERTEX, a);
            }
            if (past >= 3)
                put(out, SHINE_PVR_VERTEX, b);
        } else {
            if (past >= 3)
                put(out, SHINE_PVR_EOL, b);
            past = 0;
            ++near;
        }
        if (i >= 2 && past < 3 && near < 3)
            cut_triangle(out, i & 1 ? b : a, i & 1 ? a : b, c);
        if (c->ends_strip)
            break;
    }
    if (past >= 3)
        put(out, SHINE_PVR_EOL, c);
    return corner;
}

// Treat points on the plane as too near. Scale the negative sentinel
// with near_z so changing units preserves the cut.
static inline float near_past_by(float z, float near_z)
{
    return shz_fminf(z - near_z, -0x1p-40f * near_z);
}

static inline Vertex stream_corner(const void *corner, const void *shades, float near_z)
{
    const ShineStreamCorner *c = corner;
    // p is (unused, px * z, py * z, z) for screen pixel (px, py).
    shz_vec4_t p = shz_xmtrx_transform_vec4(shz_vec4_init(1.0f, c->x, c->y, c->z));
    float z = p.w, scale = shz_inv_sqrtf_fsrra(z * z), inverse_z = scale;
    if (!(z > near_z))
        scale = 1.0f, inverse_z = near_past_by(z, near_z);
    uint32_t shade = shine_stream_shade(shades, c->shade);
    return (Vertex){scale * p.y, scale * p.z, {inverse_z}, shade, c->uv, c->shade < 0};
}

void *shine_stream_send_near(const ShineStreamRun *runs, void *sq, const void *shades,
                             float near_z)
{
#ifndef __sh__
    assert((uintptr_t)sq % 32 == 0);
#endif
    Output out = start_output(sq, near_z);
    for (; runs->first; ++runs) {
        if (!runs->end) {
            put_header(&out, runs->first);
            continue;
        }
        const ShineStreamCorner *c = runs->first, *end = runs->end;
#ifndef __sh__
        assert(c < end && end[-1].shade < 0);
#endif
        while (c < end)
            c = cut_strip(&out, c, sizeof(*c), shades, stream_corner);
    }
    return out.packet;
}

void shine_points_project_near(const float *points, size_t stride, size_t count,
                               ShinePointsPlace *places, float near_z)
{
    ShinePointsPlace *place = places;
    for (const float *at = points; count; --count, ++place) {
        if (place->inverse_z < 0.0f) {
            shz_vec4_t p = shz_xmtrx_transform_vec4(shz_vec4_init(1.0f, at[0], at[1], at[2]));
            *place = (ShinePointsPlace){place->shade, p.y, p.z, near_past_by(p.w, near_z)};
        }
        if (count > 1)
            at = (const float *)((const char *)at + stride);
    }
}

static inline bool ends_strip(const ShinePointsCorner *c)
{
    // The high half is 0xf000 at the end of a strip, 0xe000 otherwise.
    // The byte offset in the low half cannot affect the comparison.
    return c->control >= SHINE_PVR_EOL;
}

static inline const ShinePointsPlace *place_of(const ShinePointsCorner *c, const void *places)
{
    _Static_assert(sizeof(ShinePointsPlace) == 16, "a corner's control has its place in bytes");
    return (const ShinePointsPlace *)((const char *)places + (int16_t)c->control);
}

static inline Vertex points_corner(const void *corner, const void *places, float near_z)
{
    (void)near_z;
    const ShinePointsCorner *c = corner;
    const ShinePointsPlace *p = place_of(c, places);
    return (Vertex){p->x, p->y, {p->inverse_z}, p->shade, c->uv, ends_strip(c)};
}

// Return the start of the first strip with a corner too near, or end.
static __attribute__((noinline)) const ShinePointsCorner *
find_near(const ShinePointsCorner *c, const ShinePointsCorner *end, const ShinePointsPlace *places)
{
#ifndef __sh__
    assert(c < end && ends_strip(end - 1));
#endif
    const ShinePointsCorner *strip = c;
    uint32_t signs = 0;
    while (c < end) {
        signs |= shine_f32_bits(place_of(c, places)->inverse_z);
        if (ends_strip(c++)) {
            if ((int32_t)signs < 0)
                return strip;
            strip = c;
        }
    }
    return end;
}

void *shine_points_send_near(const ShineStreamRun *runs, void *sq, const ShinePointsPlace *places,
                             float near_z)
{
#ifndef __sh__
    assert((uintptr_t)sq % 32 == 0 && (uintptr_t)places % 16 == 0);
#endif
    Output out = start_output(sq, near_z);
    for (; runs->first; ++runs) {
        if (!runs->end) {
            put_header(&out, runs->first);
            continue;
        }
        const ShinePointsCorner *c = runs->first, *end = runs->end;
#ifndef __sh__
        assert(c < end && ends_strip(end - 1));
#endif
        while (c < end) {
            const ShinePointsCorner *near = find_near(c, end, places);
            const ShineStreamRun past[2] = {{c, near}, {NULL, NULL}};
            if (c < near)
                out.packet = shine_points_send(past, out.packet, places);
            c = near < end ? cut_strip(&out, near, sizeof(*c), places, points_corner) : end;
        }
    }
    return out.packet;
}
