// Draw strips near the eye, where the near plane may cut them. Strips that the
// plane can't reach are sorted out for the fast loops. The others are cut here,
// a triangle at a time.
#include "stream_send.h"
#include <shine/pvr/header.h>
#include <sh4zam/shz_mem.h>
#include <sh4zam/shz_scalar.h>
#include <sh4zam/shz_xmtrx.h>

// Two bits of a header's first word that say what a shade is. They are 0 if it
// is packed ARGB. Anything else makes it an intensity.
enum { COLOR_TYPE = 3 << 4 };

typedef struct {
    ShineStreamRun *clear, *cut;  // the last run in each list, or the list's header
    const ShineStreamCorner *end; // of the corners to sort
} Sorting;

// Sort the strips from a corner up to sorting->end. A strip that shows goes in
// the cut list if any corner of it is too near, and in the clear list if none
// is. If the list's last run ends where the strip starts, the run takes the
// strip in.
//
// XMTRX takes a corner as (x, y, z, 1) to how far it is outside each side of
// the screen: left, right, top and bottom. A strip doesn't show if all of its
// corners are outside one side. A corner's left and right add up to a number
// that depends only on how far ahead it is, and is greater the nearer it is.
// The corner is too near if that number is above nearest.
#ifdef __sh__
_Static_assert(sizeof(ShineStreamCorner) == 12 && offsetof(ShineStreamCorner, x) == 4 &&
               offsetof(ShineStreamCorner, shade) == 10 && sizeof(ShineStreamRun) == 8,
               "the loop's layout");

// The loop has three corners in work: n is loading, p is the one before n, and
// q is the one before p. n takes the registers that q had.
//
// START moves on by a corner, so p becomes q, and n becomes p. It adds q to
// near if T is set, and starts to load the new n. Then it clears T if q ends
// its strip, and branch goes by that.
//
// STEP loads the rest of n and transforms it. Meanwhile it takes p's results.
// Bit 31 of left, right, top or bottom is set once a corner of the strip is
// inside that side. At the end, T is set if p is too near.
#define START(n, shade_n, branch)                                             \
    "mov.w @%[c]+, %[a]\n\t"                                                  \
    "addc %[zero], %[near]\n\t"                                               \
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
    "or %[a], %[left]\n\t"                                                    \
    "float fpul, fr" #n2 "\n\t"                                               \
    "flds fr" #p1 ", fpul\n\t"                                                \
    "sts fpul, %[b]\n\t"                                                      \
    "add #12, %[ahead]\n\t"                                                   \
    "flds fr" #p2 ", fpul\n\t"                                                \
    "fcmp/gt %[nearest], fr" #p "\n\t"                                        \
    "sts fpul, %[a]\n\t"                                                      \
    "or %[b], %[right]\n\t"                                                   \
    "flds fr" #p3 ", fpul\n\t"                                                \
    "ftrv xmtrx, fv" #n "\n\t"                                                \
    "sts fpul, %[b]\n\t"                                                      \
    "or %[a], %[top]\n\t"                                                     \
    "pref @%[ahead]\n\t"                                                      \
    "or %[b], %[bottom]\n\t"

// q ends its strip. List the strip if it shows, and go on at back unless it was
// the last one. The next strip starts at p, 20 bytes before what loads next.
#define END_STRIP(back)                                                       \
    "mov %[c], %[a]\n\t"                                                      \
    "add #-20, %[a]\n\t"                                                      \
    "and %[right], %[left]\n\t"                                               \
    "and %[bottom], %[top]\n\t"                                               \
    "and %[top], %[left]\n\t"                                                 \
    "cmp/pz %[left]\n\t"                                                      \
    "bt/s 7f\n\t"                                                             \
    " tst %[near], %[near]\n\t"                                               \
    "bt/s 5f\n\t"                                                             \
    " mov %[sorting], %[right]\n\t"                                           \
    "add #4, %[right]\n"                                                      \
    "5:\t"                                                                    \
    "mov.l @%[right], %[left]\n\t"                                            \
    "mov.l @(4, %[left]), %[top]\n\t"                                         \
    "cmp/eq %[first], %[top]\n\t"                                             \
    "bt 6f\n\t"                                                               \
    "add #8, %[left]\n\t"                                                     \
    "mov.l %[first], @%[left]\n\t"                                            \
    "mov.l %[left], @%[right]\n"                                              \
    "6:\t"                                                                    \
    "mov.l %[a], @(4, %[left])\n"                                             \
    "7:\t"                                                                    \
    "mov.l @(8, %[sorting]), %[left]\n\t"                                     \
    "mov %[a], %[first]\n\t"                                                  \
    "mov %[zero], %[right]\n\t"                                               \
    "mov %[zero], %[top]\n\t"                                                 \
    "mov %[zero], %[bottom]\n\t"                                              \
    "cmp/eq %[a], %[left]\n\t"                                                \
    "mov %[zero], %[near]\n\t"                                                \
    "bf/s " back "\n\t"                                                       \
    " mov %[zero], %[left]\n\t"

static __attribute__((noinline)) void sort_strips(const ShineStreamCorner *first, float nearest,
                                                  Sorting *sorting)
{
    uint32_t left = 0, right = 0, top = 0, bottom = 0, near = 0, a, b, shade_0, shade_8;
    const void *c = &first->x, *ahead = first + 3;
    // Up to 20 bytes past the end load too, as stream.h says. That does no harm,
    // and a test for the end would take longer.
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
            : [c] "+&r"(c), [ahead] "+&r"(ahead), [first] "+&r"(first), [left] "+&r"(left),
              [right] "+&r"(right), [top] "+&r"(top), [bottom] "+&r"(bottom), [near] "+&r"(near),
              [a] "=&r"(a), [b] "=&r"(b), [shade_0] "=&r"(shade_0), [shade_8] "=&r"(shade_8)
            : [sorting] "r"(sorting), [zero] "r"(0), [nearest] "f"(nearest)
            : "fr0", "fr1", "fr2", "fr3", "fr8", "fr9", "fr10", "fr11", "fpul", "t", "memory");
}
#else
static void sort_strips(const ShineStreamCorner *c, float nearest, Sorting *sorting)
{
    while (c < sorting->end) {
        const ShineStreamCorner *first = c;
        bool left = false, right = false, top = false, bottom = false, near = false;
        do {
            shz_vec4_t outside = shz_xmtrx_transform_vec4(shz_vec4_init(c->x, c->y, c->z, 1.0f));
            left |= outside.x < 0.0f, right |= outside.y < 0.0f;
            top |= outside.z < 0.0f, bottom |= outside.w < 0.0f;
            near |= outside.x + outside.y > nearest;
        } while (c++->shade >= 0);
        if (!(left && right && top && bottom))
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
        unsigned corners = 0;
        for (unsigned i = 0; i < (*crossing)->clusters; ++i)
            corners += corners_of(&(*crossing)->planes[i]);
        // A strip has 3 corners or more. Neighbors share a run, so no more than
        // every second strip starts one.
        room += 1 + (corners / 3 + 1) / 2;
    }
    return room;
}

ShineStreamRun *shine_stream_cull_near(const ShineStreamChunk *const *crossing,
                                       const ShineStreamView *view, ShineStreamRun *runs,
                                       ShineStreamRun *cut)
{
    const ShineStreamSides *x = &view->lens->x, *y = &view->lens->y;
    const bool mirrors = shine_stream_mirrors(view->lens);
    // These take a chunk's center to the view, for XMTRX is the loop's.
    const shz_vec4_t *m = view->camera->col;
    const shz_vec4_t rows[3] = {shz_vec4_init(m[0].x, m[1].x, m[2].x, m[3].x),
                                shz_vec4_init(m[0].y, m[1].y, m[2].y, m[3].y),
                                shz_vec4_init(m[0].z, m[1].z, m[2].z, m[3].z)};

    // A turn moves a point by up to max_turn times its distance from the eye. A
    // point on the screen is ahead of the eye by at least least_ahead times its
    // distance. So before the turn, it was ahead by at least their difference
    // times its distance. Each side goes out by widen for each unit ahead, and
    // that lets in all that the turn can show. If the turn is too far for that,
    // overturn is what is missing for each unit of distance.
    const float turn = view->max_turn;
    const float across = shz_divf(x->half + shz_fabsf(x->offset), x->scale);
    const float up = shz_divf(y->half + shz_fabsf(y->offset), y->scale);
    const float least_ahead = shz_inv_sqrtf_fsrra(1.0f + across * across + up * up);
    const float widen = shz_divf(turn, shz_fmaxf(least_ahead - turn, turn));
    const float overturn = shz_fmaxf(2.0f * turn - least_ahead, 0.0f);
    const float half_x = x->half + widen, half_y = y->half + widen;

    // This takes a point of the view to how far it is outside each side.
    const shz_mat4x4_t outside = {.col = {
        shz_vec4_init(x->scale, -x->scale, 0.0f, 0.0f),
        shz_vec4_init(0.0f, 0.0f, y->scale, -y->scale),
        shz_vec4_init(x->offset - half_x, -x->offset - half_x,
                      y->offset - half_y, -y->offset - half_y),
    }};
    shz_xmtrx_load_4x4(view->camera);
    shz_xmtrx_apply_reverse_4x4(&outside);
    const shz_vec4_t origin = shz_xmtrx_read_col(3); // where the grid's middle goes
    // A transform rounds by more if the grid is large, or its middle far away.
    const float rounding = 0x1p-18f * (0x1p16f * view->stretch + shz_fabsf(m[3].x) +
                                       shz_fabsf(m[3].y) + shz_fabsf(m[3].z));

    for (; *crossing; ++crossing) {
        const ShineStreamChunk *chunk = *crossing;
        shz_vec4_t center = shz_vec4_init(chunk->center[0], chunk->center[1], chunk->center[2],
                                          1.0f);
        shz_vec3_t from_eye = shz_vec3_init(shz_vec4_dot(center, rows[0]),
                                            shz_vec4_dot(center, rows[1]),
                                            shz_vec4_dot(center, rows[2]));
        float distance = shz_sqrtf(shz_vec3_dot(from_eye, from_eye));
        float farthest = distance + view->stretch * chunk->radius; // that a corner can be

        // The sides go out by side_reach, and the near plane goes ahead by
        // near_reach, so that the lists hold for any camera that view allows.
        float side_reach = view->max_move * (1.0f + widen) +
                           overturn * (farthest + view->max_move) + rounding;
        float near_reach = view->max_move + turn * farthest + rounding;
        shz_xmtrx_write_col(3, shz_vec4_init(origin.x - side_reach, origin.y - side_reach,
                                             origin.z - side_reach, origin.w - side_reach));
        float nearest = -2.0f * (half_x * (view->lens->near_z + near_reach) + side_reach);

        // This is shine_stream_cull's test, but the eye can be at the chunk's
        // center here, and then the limit is 0. That is also the product of a
        // cluster that is never hidden, so a product at the limit doesn't hide
        // one.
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

        // The next chunk writes over a header that has no strips.
        if (sorting.clear > runs)
            runs = sorting.clear + 1;
        if (sorting.cut > cut)
            cut = sorting.cut + 1;
    }
    *cut = (ShineStreamRun){NULL, NULL};
    *runs++ = (ShineStreamRun){NULL, NULL};
    return runs;
}

// A corner with its place on the screen, if it is past the near plane. If it is
// too near, x and y are still times z, and past_by is there instead of
// inverse_z. That is z less near_z, and always below 0, which tells the two
// apart.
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
    bool colors; // the header asks for shades of packed ARGB
    bool flat;   // and for no Gouraud shading
} Output;

static inline Output start_output(void *sq, float near_z)
{
    return (Output){.packet = sq, .near_z = near_z,
                    .inverse_near = shz_inv_sqrtf_fsrra(near_z * near_z)};
}

static inline void put_header(Output *out, const uint32_t *header)
{
    for (unsigned i = 0; i < 8; ++i)
        out->packet[i] = header[i];
    shine_pvr_commit(out->packet);
    out->packet += 8;
    out->colors = !(header[0] & COLOR_TYPE);
    out->flat = !(header[0] & SHINE_PCW_GOURAUD);
}

static inline void put(Output *out, uint32_t control, const Vertex *v)
{
    // Read all of v first, for a load just before its store stalls the SH-4.
    uint32_t x = shine_f32_bits(v->x), y = shine_f32_bits(v->y);
    uint32_t inverse_z = shine_f32_bits(v->inverse_z), uv = v->uv, shade = v->shade;
    uint32_t *packet = out->packet;
    packet[0] = control;
    packet[1] = x;
    packet[2] = y;
    packet[3] = inverse_z;
    packet[4] = uv;
    packet[6] = shade;
    shine_pvr_commit(packet);
    out->packet = packet + 8;
}

static inline bool is_past(const Vertex *v)
{
    return v->inverse_z >= 0.0f;
}

static inline float mix(float a, float b, float t)
{
    return a + t * (b - a);
}

// Mix two colors, two channels at a time. Each channel has 8 bits above it for
// its product.
static inline uint32_t mix_colors(uint32_t a, uint32_t b, float t)
{
    const uint32_t channels = 0x00ff00ff;
    uint32_t to = (uint32_t)(int32_t)(256.0f * t), from = 256 - to;
    uint32_t red_blue = (a & channels) * from + (b & channels) * to;
    uint32_t alpha_green = (a >> 8 & channels) * from + (b >> 8 & channels) * to;
    return (red_blue >> 8 & channels) | (alpha_green & ~channels);
}

// Mix the 16-bit floats in the high halves of a and b. The high half of the
// result is the 16-bit float nearest to the mix, and its low half means
// nothing.
static inline uint32_t mix_halves(uint32_t a, uint32_t b, float t)
{
    float mixed = mix(shine_bits_f32(a & 0xffff0000), shine_bits_f32(b & 0xffff0000), t);
    return shine_f32_bits(mixed) + 0x8000;
}

// Send the point where an edge meets the plane. past is the end of the edge
// that is past the plane, and near is the end that is too near. Two triangles
// that share the edge pass its ends the same way round, so they get the same
// point, to the bit, and leave no crack.
static void put_cut(Output *out, uint32_t control, const Vertex *past, const Vertex *near)
{
    // Measure how far each end is from the plane in units of past's z. Rounding
    // can put past just short of the plane, so drop the sign. If near is as close
    // as that too, so is the whole edge, and any point of it will do for the cut.
    float past_part = shz_fabsf(1.0f - out->near_z * past->inverse_z);
    float near_part = -near->past_by * past->inverse_z;
    float inverse_whole = shz_invf_fsrra(past_part + near_part);
    float t = past_part * inverse_whole;

    // past->x and past->y are already divided by z, so they weigh near_part
    // times z.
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

// Send what the plane leaves of a triangle that it cuts, as a strip of its own.
// c is the triangle's last corner.
static __attribute__((noinline)) void cut_triangle(Output *out, Vertex *a, Vertex *b, Vertex *c)
{
    // Without Gouraud shading, the shade of a triangle's last corner fills it.
    // What is left of it can end at any corner, so give them all that shade. The
    // strip's next triangle ends at a corner after these, and needs none of
    // theirs.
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

// Return a corner of a strip as a vertex. table is what the strips take by
// number: a stream's shades, or the places of a mesh of points.
typedef Vertex Reader(const void *corner, const void *table, float near_z);

// Send what the plane leaves of a strip, and return the strip's end. size is
// the bytes from a corner to the next.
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
            // Three in a row start a strip of whole triangles. The last corner
            // of a strip has a mark, so each is sent once the next is known.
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

// Return past_by for a corner that is too near. A corner on the plane is too
// near as well, so its past_by is below 0 too.
static inline float near_past_by(float z, float near_z)
{
    return shz_fminf(z - near_z, -0x1p-40f);
}

static inline Vertex stream_corner(const void *corner, const void *shades, float near_z)
{
    const ShineStreamCorner *c = corner;
    // p is (any, x * z, y * z, z).
    shz_vec4_t p = shz_xmtrx_transform_vec4(shz_vec4_init(1.0f, c->x, c->y, c->z));
    float z = p.w, scale = shz_inv_sqrtf_fsrra(z * z), inverse_z = scale;
    if (!(z > near_z))
        scale = 1.0f, inverse_z = near_past_by(z, near_z);
    uint32_t shade = *(const uint32_t *)((const char *)shades + c->shade);
    return (Vertex){scale * p.y, scale * p.z, {inverse_z}, shade, c->uv, c->shade < 0};
}

void *shine_stream_send_near(const ShineStreamRun *runs, void *sq, const void *shades,
                             float near_z)
{
    Output out = start_output(sq, near_z);
    for (; runs->first; ++runs) {
        if (!runs->end) {
            put_header(&out, runs->first);
            continue;
        }
        for (const ShineStreamCorner *c = runs->first, *end = runs->end; c < end;)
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
        at = (const float *)((const char *)at + stride);
    }
}

static inline bool ends_strip(const ShinePointsCorner *c)
{
    // The high half is 0xf000 or 0xe000, so the place below it decides nothing.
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

// Return the first strip from c on that has a corner too near, or end if none
// has.
static __attribute__((noinline)) const ShinePointsCorner *
find_near(const ShinePointsCorner *c, const ShinePointsCorner *end, const ShinePointsPlace *places)
{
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
    Output out = start_output(sq, near_z);
    for (; runs->first; ++runs) {
        if (!runs->end) {
            put_header(&out, runs->first);
            continue;
        }
        const ShinePointsCorner *c = runs->first, *end = runs->end;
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
