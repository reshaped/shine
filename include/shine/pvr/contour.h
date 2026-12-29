#ifndef SHINE_PVR_CONTOUR_H
#define SHINE_PVR_CONTOUR_H

#include <limits.h>
#include <shine/project.h>

// Finds the silhouette of a closed mesh of up to 32 faces. Compile the mesh
// once, then draw it under any light.
enum {
    SHINE_CONTOUR_POINTS    = 18,
    SHINE_CONTOUR_FACES     = 32,
    SHINE_CONTOUR_XYZ_BYTES = sizeof(float[3])
};

#ifdef __cplusplus
static_assert(SHINE_CONTOUR_FACES <= 32, "contour masks fit uint32_t");
#else
_Static_assert(SHINE_CONTOUR_FACES <= 32, "contour masks fit uint32_t");
#endif

typedef struct {
    // a, b and c again, as byte offsets into packed XYZ floats, for the facing
    // test
    int16_t offset_a, offset_b, offset_c;
    int16_t a, b, c;
    uint32_t cb, ba, ac; // opposite face bits in back-face winding
} ShineContourFace;

// p holds strips: a count, then that many point indices. A negative count
// reverses the winding. One spare value may follow. Returns the number of
// faces, or 0, with faces undefined, if the mesh isn't closed or is too big.
static inline unsigned shine_contour_compile(ShineContourFace *faces, unsigned points,
    const int16_t *p, unsigned length, unsigned strips)
{
    if (!faces || !p || !points || points > SHINE_CONTOUR_POINTS || !strips || !length)
        return 0;
    uint8_t edge[SHINE_CONTOUR_POINTS][SHINE_CONTOUR_POINTS] = {{0}};
    const int16_t *end = p + length;
    unsigned count = 0;
    for (; strips; --strips) {
        if (p == end)
            return 0;
        int size = *p++;
        unsigned reverse = size < 0;
        if (reverse)
            size = -size;
        if (size < 3 || size > end - p || count + (unsigned)(size - 2) > SHINE_CONTOUR_FACES)
            return 0;
        for (int i = 0; i < size - 2; ++i, reverse ^= 1) {
            unsigned a = (unsigned)p[i];
            unsigned b = (unsigned)p[i + 1 + reverse];
            unsigned c = (unsigned)p[i + 2 - reverse];
            if (a >= points || b >= points || c >= points ||
                a == b || b == c || c == a ||
                edge[a][b] || edge[b][c] || edge[c][a])
                return 0;
            ShineContourFace *f = faces + count++;
            f->offset_a = (int16_t)(SHINE_CONTOUR_XYZ_BYTES * a);
            f->offset_b = (int16_t)(SHINE_CONTOUR_XYZ_BYTES * b);
            f->offset_c = (int16_t)(SHINE_CONTOUR_XYZ_BYTES * c);
            f->a = (int16_t)a;
            f->b = (int16_t)b;
            f->c = (int16_t)c;
            edge[a][b] = edge[b][c] = edge[c][a] = (uint8_t)count;
        }
        p += size;
    }
    if (end - p > 1)
        return 0;
    for (unsigned i = 0; i < count; ++i) {
        ShineContourFace *f = faces + i;
        unsigned cb = edge[f->c][f->b], ba = edge[f->b][f->a], ac = edge[f->a][f->c];
        if (!cb || !ba || !ac)
            return 0;
        f->cb = UINT32_C(1) << (count - cb);
        f->ba = UINT32_C(1) << (count - ba);
        f->ac = UINT32_C(1) << (count - ac);
    }
    return count;
}

static inline shz_vec3_t shine_contour_point(const float *points, int byte_offset)
{
    return shine_load3(points + byte_offset / (int)sizeof(*points));
}

// Front-facing iff cross(b - a, c - b) . light < 0 (strict; zero is back).
// Rounds each product, so that neighbors agree on a shared edge.
static inline int shine_contour_facing(shz_vec3_t a, shz_vec3_t b,
                                       shz_vec3_t c, shz_vec3_t light)
{
    shz_vec3_t u = shz_vec3_sub(b, a), v = shz_vec3_sub(c, b);
    float x = shz_opaquef(u.y * v.z) - shz_opaquef(u.z * v.y);
    float y = shz_opaquef(u.z * v.x) - shz_opaquef(u.x * v.z);
    float z = shz_opaquef(u.x * v.y) - shz_opaquef(u.y * v.x);
    return shz_dot8f(z, y, 0, x, light.z, light.y, 0, light.x) < 0;
}

static inline int shine_contour_front(const ShineContourFace *face,
                                      const float *points, shz_vec3_t light)
{
    return shine_contour_facing(shine_contour_point(points, face->offset_a),
                                shine_contour_point(points, face->offset_b),
                                shine_contour_point(points, face->offset_c), light);
}

// The same for up to 64 faces, compiled ahead by tools/contour.py, which
// checks the indices.
enum { SHINE_LINK_POINTS = 32, SHINE_LINK_FACES = 64 };

// cb, ba and ac are the faces across those edges.
typedef struct {
    int8_t a, b, c;
    int8_t cb, ba, ac;
} ShineContourLink;

// As shine_contour_indices below, with the same output.
static inline unsigned shine_contour_links(const ShineContourLink *links,
    unsigned count, unsigned far_offset, const float *points, const float *direction,
    int16_t *indices, unsigned *side_count)
{
    if (!side_count)
        return 0;
    *side_count = 0;
    if (!links || !points || !direction || !indices || !count ||
        count > SHINE_LINK_FACES || far_offset > SHINE_LINK_POINTS)
        return 0;
    uint8_t front[SHINE_LINK_FACES];
    shz_vec3_t light = shine_load3(direction);
    int16_t *out = indices;
    for (unsigned i = 0; i < count; ++i) {
        const ShineContourLink *f = links + i;
        int a = f->a, b = f->b, c = f->c;
        int facing = shine_contour_facing(shine_load3(points + 3 * a),
                                           shine_load3(points + 3 * b),
                                           shine_load3(points + 3 * c), light);
        front[i] = (uint8_t)facing;
        if (facing) {
            *out++ = (int16_t)a;
            *out++ = (int16_t)b;
            *out++ = (int16_t)c;
            if (far_offset) {
                *out++ = (int16_t)(c + (int)far_offset);
                *out++ = (int16_t)(b + (int)far_offset);
                *out++ = (int16_t)(a + (int)far_offset);
            }
        }
    }
    // Visit each silhouette edge once from its back face. A face contributes
    // up to three side pairs or two cap triangles, hence six shorts.
    int16_t *first_side = out;
    for (unsigned i = 0; i < count; ++i) {
        if (front[i])
            continue;
        const ShineContourLink *f = links + i;
        if (front[f->cb]) {
            *out++ = f->c;
            *out++ = f->b;
        }
        if (front[f->ba]) {
            *out++ = f->b;
            *out++ = f->a;
        }
        if (front[f->ac]) {
            *out++ = f->a;
            *out++ = f->c;
        }
    }
    *side_count = (unsigned)(out - first_side);
    return *side_count ? (unsigned)(first_side - indices) / 3 + *side_count : 0;
}

// Write the shadow volume's triangles for a light, whose direction is in the
// space of points. First come the caps, three indices to a triangle, then the
// sides, two points to a silhouette edge. far_offset is the number of points
// in the near ring, or 0 for no far cap. The highest index plus far_offset
// must fit an int16_t. indices needs 6 * face_count entries. *side_index_count
// counts the side entries. Returns the number of triangles, or 0 if there is
// no silhouette.
static inline unsigned shine_contour_indices(const ShineContourFace *face,
    unsigned face_count, unsigned far_offset, const float *points,
    const float *direction, int16_t *indices, unsigned *side_index_count)
{
    const ShineContourFace *back[SHINE_CONTOUR_FACES];
    const ShineContourFace **next = back;
    if (side_index_count)
        *side_index_count = 0;
    if (!face || !points || !direction || !indices || !side_index_count ||
        !face_count || face_count > SHINE_CONTOUR_FACES ||
        far_offset > (unsigned)INT16_MAX)
        return 0;
    uint32_t mask = 0;
    int16_t *out = indices;
    shz_vec3_t light = shine_load3(direction);
    unsigned remaining = face_count;
    do {
        mask <<= 1;
        if (shine_contour_front(face, points, light)) {
            out[0] = face->a;
            out[1] = face->b;
            out[2] = face->c;
            out += 3;
            if (far_offset) {
                if ((unsigned)face->a + far_offset > (unsigned)INT16_MAX ||
                    (unsigned)face->b + far_offset > (unsigned)INT16_MAX ||
                    (unsigned)face->c + far_offset > (unsigned)INT16_MAX)
                    return 0;
                out[0] = (int16_t)((unsigned)face->c + far_offset);
                out[1] = (int16_t)((unsigned)face->b + far_offset);
                out[2] = (int16_t)((unsigned)face->a + far_offset);
                out += 3;
            }
            ++mask;
        } else {
            *next++ = face;
        }
        ++face;
    } while (--remaining);
    int16_t *first_side = out;
    for (const ShineContourFace **i = back; i < next; ++i) {
        face = *i;
        if (mask & face->cb) {
            *out++ = face->c;
            *out++ = face->b;
        }
        if (mask & face->ba) {
            *out++ = face->b;
            *out++ = face->a;
        }
        if (mask & face->ac) {
            *out++ = face->a;
            *out++ = face->c;
        }
    }
    *side_index_count = (unsigned)(out - first_side);
    return *side_index_count
        ? (unsigned)(first_side - indices) / 3 + *side_index_count
        : 0;
}
#endif
