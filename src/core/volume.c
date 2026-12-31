// The caster keeps its edge pairs across poses. A change of light or pose
// can move the silhouette, so each draw classifies faces before extrusion.
#include "finite.h"
#include <shine/transfer.h>
#include <shine/volume.h>
#include <sh4zam/shz_xmtrx.h>

typedef struct {
    uint16_t vertex[3], adjacent[3];
} Face;

struct ShineCaster {
    uint16_t vertices, triangles;
    Face faces[];
};

// During preparation each lower endpoint owns a chain of edges. The first
// occurrence stores the next link. Its mate stores the first edge's index.
enum {
    PAIRED                  = 0x8000,
    END                     = PAIRED - 1,
    VOLUME_MAX_POINTS       = 65536u,
    VOLUME_VERTS_PER_TRI    = 3,
    VOLUME_CUT_POINTS_MAX   = 2,
    VOLUME_POINTS_PER_FACE  = 5,
    VOLUME_CLIP_TRIS_FACE   = 9,
    VOLUME_UNCLIP_TRIS_FACE = 4
};

size_t shine_caster_size(size_t vertices, size_t triangles)
{
    if (vertices < 4 || triangles < 4 || triangles % 2 ||
        triangles > END / VOLUME_VERTS_PER_TRI ||
        vertices > (VOLUME_MAX_POINTS - VOLUME_POINTS_PER_FACE * triangles) / 2)
        return 0;
    return sizeof(ShineCaster) + triangles * sizeof(Face) +
           vertices * sizeof(uint16_t);
}

const ShineCaster *shine_caster_prepare(void *storage, size_t bytes,
                                        size_t vertices, const uint16_t *indices,
                                        size_t triangles)
{
    size_t size = shine_caster_size(vertices, triangles);
    if (!size || !storage || !indices || ((uintptr_t)storage & 3) || bytes < size)
        return NULL;

    ShineCaster *caster = storage;
    caster->vertices = (uint16_t)vertices;
    caster->triangles = (uint16_t)triangles;
    Face *faces = caster->faces;
    uint16_t *head = (uint16_t *)(faces + triangles);
    for (unsigned v = 0; v < vertices; ++v)
        head[v] = END;

    unsigned pairs = 0;
    for (unsigned i = 0; i < triangles; ++i) {
        Face *face = faces + i;
        for (unsigned j = 0; j < 3; ++j)
            face->vertex[j] = *indices++;
        for (unsigned j = 0; j < 3; ++j) {
            unsigned a = face->vertex[j], b = face->vertex[(j + 1) % 3];
            if (a == b || a >= vertices || b >= vertices)
                return NULL;
            unsigned low = a < b ? a : b;
            unsigned edge = head[low];
            while (edge != END) {
                Face *other = faces + edge / 3;
                unsigned side = edge % 3;
                uint16_t *link = &other->adjacent[side];
                unsigned x = other->vertex[side];
                unsigned y = other->vertex[(side + 1) % 3];
                if (x == a && y == b)
                    return NULL;
                if (x == b && y == a) {
                    if (*link & PAIRED)
                        return NULL;
                    *link |= PAIRED;
                    face->adjacent[j] = (uint16_t)edge;
                    ++pairs;
                    break;
                }
                edge = *link & END;
            }
            if (edge == END) {
                face->adjacent[j] = head[low];
                head[low] = (uint16_t)(3 * i + j);
            }
        }
    }
    if (pairs * 2 != 3 * triangles)
        return NULL;

    // Resolve a pair at its second occurrence, after passing its first.
    for (unsigned i = 0; i < triangles; ++i) {
        for (unsigned j = 0; j < 3; ++j) {
            unsigned edge = faces[i].adjacent[j];
            if (!(edge & PAIRED)) {
                faces[edge / 3].adjacent[edge % 3] = (uint16_t)i;
                faces[i].adjacent[j] = (uint16_t)(edge / 3);
            }
        }
    }
    return caster;
}

size_t shine_volume_size(const ShineCaster *caster)
{
    if (!caster)
        return 0;
    // L lit faces among F give two caps each and at most 3*min(L,F-L)
    // silhouette quads. Each clipped polygon adds at most two points.
    // Including its closing wedge, a cap emits at most three triangles
    // and a quad four. Both bounds peak at L = F/2.
    size_t f = caster->triangles;
    return (2 * caster->vertices + VOLUME_POINTS_PER_FACE * f) * sizeof(ShineShadowPoint) +
           VOLUME_CLIP_TRIS_FACE * f * VOLUME_VERTS_PER_TRI * sizeof(uint16_t) + f;
}

// Points grow from the beginning and indices from the end. The depth slot
// holds view Z until the final projection, including for new cut points.
typedef struct {
    ShineShadowPoint *points;
    uint16_t *indices;
    unsigned count, anchor;
    float near_z;
} Volume;

static inline size_t available(const Volume *v)
{
    return (const uint8_t *)v->indices -
           (const uint8_t *)(v->points + v->count);
}

static inline void triangle(Volume *v, unsigned a, unsigned b, unsigned c)
{
    v->indices -= 3;
    v->indices[0] = (uint16_t)a;
    v->indices[1] = (uint16_t)b;
    v->indices[2] = (uint16_t)c;
}

// Interpolate in a canonical direction on both faces. Reversing the operands
// can round a shared cut edge differently and leave a crack.
static unsigned crossing(Volume *v, unsigned back, unsigned front)
{
    ShineShadowPoint a = v->points[back], b = v->points[front];
    if (b.inv_z == v->near_z)
        return front;
    float back_d = v->near_z - a.inv_z;
    float front_d = b.inv_z - v->near_z;
    float x, y;
    if (back_d > front_d * 0x1p16f) {
        float t = shz_saturatef(front_d / (b.inv_z - a.inv_z));
        x = shz_fmaf(t, a.x - b.x, b.x);
        y = shz_fmaf(t, a.y - b.y, b.y);
    } else {
        float t = shz_saturatef(back_d / (b.inv_z - a.inv_z));
        x = shz_fmaf(t, b.x - a.x, a.x);
        y = shz_fmaf(t, b.y - a.y, a.y);
    }
    v->points[v->count] = (ShineShadowPoint){x, y, v->near_z};
    return v->count++;
}

static bool cut(Volume *v, const unsigned *polygon, unsigned sides)
{
    // Convex polygons cross the near plane at most twice.
    // That adds at most two cut points and sides triangles.
    if (available(v) < VOLUME_CUT_POINTS_MAX * sizeof(ShineShadowPoint) +
                       sides * VOLUME_VERTS_PER_TRI * sizeof(uint16_t))
        return false;

    unsigned visible[5], count = 0, entry = 0, exit = 0;
    unsigned prev = polygon[sides - 1];
    bool inside = v->points[prev].inv_z >= v->near_z;
    for (unsigned i = 0; i < sides; ++i) {
        unsigned curr = polygon[i];
        bool next = v->points[curr].inv_z >= v->near_z;
        if (inside != next) {
            unsigned edge;
            if (next)
                edge = entry = crossing(v, prev, curr);
            else
                edge = exit = crossing(v, curr, prev);
            if (edge != curr && edge != prev)
                visible[count++] = edge;
        }
        if (next)
            visible[count++] = curr;
        prev = curr;
        inside = next;
    }
    for (unsigned i = 2; i < count; ++i)
        triangle(v, visible[0], visible[i - 1], visible[i]);

    // Close each cut segment against one shared near-plane point. Internal
    // spokes cancel in pairs under the modifier's even-odd rule, including
    // around holes. No contour walk or convexity assumption is needed.
    if (entry != exit) {
        if (v->anchor == UINT32_MAX)
            v->anchor = entry;
        if (v->anchor != entry && v->anchor != exit)
            triangle(v, v->anchor, entry, exit);
    }
    return true;
}

// A volume that straddles the plane usually has only a few cut faces.
SHZ_FORCE_INLINE bool clip(Volume *v, const unsigned *polygon, unsigned sides)
{
    unsigned inside = 0;
    for (unsigned i = 0; i < sides; ++i)
        inside += v->points[polygon[i]].inv_z >= v->near_z;
    if (!inside)
        return true;
    if (inside != sides)
        return cut(v, polygon, sides);
    if (available(v) < (sides - 2) * 3 * sizeof(uint16_t))
        return false;
    triangle(v, polygon[0], polygon[1], polygon[2]);
    if (sides == 4)
        triangle(v, polygon[0], polygon[2], polygon[3]);
    return true;
}

static inline shz_vec3_t position(ShineShadowPoint p)
{
    return shz_vec3_init(p.x, p.y, p.inv_z);
}

static bool mirrored(const shz_mat4x4_t *m)
{
    shz_vec3_t n = shz_vec3_cross(m->left.xyz, m->up.xyz);
    return shz_vec3_dot(n, m->forward.xyz) < 0;
}

static void classify(const ShineCaster *caster, const ShineShadowPoint *points,
                     shz_vec3_t light, uint8_t *lit)
{
    // Load skew(light) into XMTRX. One FTRV and dot product then evaluate
    // (B - A) . ((C - A) x light).
    shz_xmtrx_init_symmetric_skew(light.x, light.y, light.z);
    for (unsigned i = 0; i < caster->triangles; ++i) {
        const uint16_t *index = caster->faces[i].vertex;
        shz_vec3_t a = position(points[index[0]]);
        shz_vec3_t b = shz_vec3_sub(position(points[index[1]]), a);
        shz_vec3_t c = shz_vec3_sub(position(points[index[2]]), a);
        lit[i] = shz_vec3_dot(b, shz_xmtrx_transform_vec3(c)) > 0;
    }
}

SHZ_FORCE_INLINE bool extrude(const ShineCaster *caster, const uint8_t *lit,
                             Volume *v, bool clipping)
{
    unsigned n = caster->vertices;
    for (unsigned i = 0; i < caster->triangles; ++i) {
        if (!lit[i])
            continue;
        const Face *face = &caster->faces[i];
        unsigned a = face->vertex[0], b = face->vertex[1], c = face->vertex[2];
        if (clipping) {
            if (!clip(v, (unsigned[]){a, b, c}, 3) ||
                !clip(v, (unsigned[]){c + n, b + n, a + n}, 3))
                return false;
        } else {
            triangle(v, a, b, c);
            triangle(v, c + n, b + n, a + n);
        }

        for (unsigned j = 0; j < 3; ++j) {
            if (lit[face->adjacent[j]])
                continue;
            unsigned x = face->vertex[j], y = face->vertex[(j + 1) % 3];
            if (clipping) {
                if (!clip(v, (unsigned[]){y, x, x + n, y + n}, 4))
                    return false;
            } else {
                triangle(v, y, x, x + n);
                triangle(v, y, x + n, y + n);
            }
        }
    }
    return true;
}

bool shine_volume(ShineShadow *out, void *storage, size_t bytes,
                  const ShineCaster *caster, const void *positions,
                  size_t stride, const shz_mat4x4_t *transform,
                  const ShineView *view, shz_vec3_t to_light, float distance)
{
    float mag_sq = shz_vec3_magnitude_sqr(to_light);
    if (!out || !caster || !storage || !positions || !view ||
        (((uintptr_t)storage | (uintptr_t)positions | stride) & 3) ||
        !finite_pos(&view->near_z) || !finite_pos(&view->width) ||
        !finite_pos(&view->height) || !finite_pos(&view->focal_x) ||
        !finite_pos(&view->focal_y) || !finite_pos_result(distance) ||
        !finite_pos_result(mag_sq))
        return false;

    unsigned n = caster->vertices, f = caster->triangles;
    bytes &= ~(size_t)1;
    if (bytes < 2 * n * sizeof(ShineShadowPoint) + f)
        return false;
    uint8_t *lit = (uint8_t *)storage + bytes - f;
    Volume volume = {storage, (uint16_t *)lit, 2 * n, UINT32_MAX, view->near_z};
    uint16_t *end = volume.indices;

    shz_xmtrx_load_4x4(&view->camera);
    shz_vec3_t light = shz_xmtrx_transform_vec3(shz_vec3_normalize(to_light));
    shz_vec3_t offset = shz_vec3_scale(light, -distance);
    if (transform)
        shz_xmtrx_apply_4x4(transform);

    bool clipping = false, visible = false;
    for (unsigned i = 0; i < n; ++i) {
        const uint8_t *src = (const uint8_t *)positions + i * stride;
        shz_vec3_t p = shz_xmtrx_transform_point3(shine_load3(src));
        shz_vec3_t q = shz_vec3_add(p, offset);
        volume.points[i] = (ShineShadowPoint){p.x, p.y, p.z};
        volume.points[i + n] = (ShineShadowPoint){q.x, q.y, q.z};
        clipping |= p.z < volume.near_z || q.z < volume.near_z;
        visible |= p.z >= volume.near_z || q.z >= volume.near_z;
    }
    if (!visible) {
        *out = (ShineShadow){0};
        return true;
    }
    if (mirrored(&view->camera) != (transform && mirrored(transform)))
        light = shz_vec3_scale(light, -1);
    classify(caster, volume.points, light, lit);
    if (clipping) {
        if (!extrude(caster, lit, &volume, true))
            return false;
    } else {
        // Two caps per lit face and two triangles per silhouette edge.
        if (available(&volume) < VOLUME_UNCLIP_TRIS_FACE * f * VOLUME_VERTS_PER_TRI * sizeof(uint16_t))
            return false;
        extrude(caster, lit, &volume, false);
    }

    float cx = view->width * 0.5f, cy = view->height * 0.5f;
    for (unsigned i = 0; i < volume.count; ++i) {
        ShineShadowPoint *p = &volume.points[i];
        if (clipping && p->inv_z < view->near_z)
            continue;
        float inv = shz_invf(p->inv_z);
        p->x = shz_fmaf(p->x * view->focal_x, inv, cx);
        p->y = shz_fmaf(p->y * -view->focal_y, inv, cy);
        p->inv_z = inv;
    }
    *out = (ShineShadow){.points = volume.points,
                         .indices = volume.indices,
                         .triangle_count = (size_t)(end - volume.indices) / 3};
    return true;
}
