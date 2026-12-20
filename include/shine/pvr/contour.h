#ifndef SHINE_PVR_CONTOUR_H
#define SHINE_PVR_CONTOUR_H

#include <limits.h>
#include <shine/project.h>

// Compile-once connectivity for a closed manifold where every edge has one
// opposite edge. Light direction may change on every draw.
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

// Facing tests use byte offsets. Cap and side emission still need point indices.
typedef struct {
    // Byte offsets into packed view-space XYZ float triples.
    int16_t offset_a, offset_b, offset_c;
    int16_t a, b, c;
    uint32_t cb, ba, ac; // opposite face bits in back-face winding
} ShineContourFace;

// Compile length int16_t strip elements (allowing one trailing pad halfword)
// into up to SHINE_CONTOUR_FACES records. Negative strip lengths reverse the
// first triangle. Returns face count on success; on 0 discard all records.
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
// Keeps products rounded before subtraction, even with FMA enabled.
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

// Offline format from tools/contour.py. Opposite-face indices allow larger
// meshes than the single-word masks of the runtime compiler. All six
// indices are nonnegative and validated by the baker.
enum { SHINE_LINK_POINTS = 32, SHINE_LINK_FACES = 64 };

// Each reversed edge (cb, ba, ac) names the face across that edge.
typedef struct {
    int8_t a, b, c;
    int8_t cb, ba, ac;
} ShineContourLink;

// Pass a complete baked array, disjoint XYZ triples and 6*count writable
// shorts. A zero far_offset omits the far cap. Otherwise it is the number
// of points in the near ring. Return triangle count and side halfwords in
// exactly the same order as shine_contour_indices.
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

// Pass the complete compiled face array (face_count == compile return).
// Supply packed XYZ positions and light direction in the same space.
// far_offset is in vertex slots (far_offset + max_vertex <= INT16_MAX).
// Reserve 6*face_count int16_t indices. Sets *side_index_count to side halfwords
// (2 per edge = side triangle count). Returns total triangles, or 0 on failure
// or empty silhouette (ignore indices on 0).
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
