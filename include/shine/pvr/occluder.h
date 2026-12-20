#ifndef SHINE_PVR_OCCLUDER_H
#define SHINE_PVR_OCCLUDER_H

#include <stddef.h>
#include <shine/project.h>

// A triangle or quad needs one plane per edge plus a separate depth plane.
enum { SHINE_OCCLUDER_MAX_EDGES = 4u };

#define SHINE_OCCLUDER_COORD_MAX   32768.0f
#define SHINE_OCCLUDER_INV_Z_MIN   0x1p-20f
#define SHINE_OCCLUDER_INV_Z_MAX   1.0f
#define SHINE_OCCLUDER_INSET_PX    3.0f
#define SHINE_OCCLUDER_DET_FLOOR   4096.0f
#define SHINE_OCCLUDER_DET_REL     0x1p-10f
#define SHINE_OCCLUDER_MARGIN_PX   64.0f
#define SHINE_OCCLUDER_DEPTH_SCALE 0.98f
#define SHINE_OCCLUDER_MAX_TRIM_T  0.90f
#define SHINE_OCCLUDER_MIN_KEEP_T  0.10f
#define SHINE_OCCLUDER_ENTRY_PAD_T 0.005f

// Depth-writing opaque polygon crossing the lower edge of an open extrusion.
// [left, right] bounds candidates at exit_y. plane[0..edges-1] are inset edge
// planes (ax+by+c); plane[edges] is a conservative reciprocal-depth cutoff.
typedef struct {
    float left, right;
    unsigned edges;
    shz_vec3_t plane[SHINE_OCCLUDER_MAX_EDGES + 1];
} ShineOccluder;

static inline bool shine_pvr_occluder_point(shz_vec3_t p)
{
    return SHZ_CONVERT(uint32_t, shz_fabsf(p.x)) < SHZ_CONVERT(uint32_t, SHINE_OCCLUDER_COORD_MAX) &&
           SHZ_CONVERT(uint32_t, shz_fabsf(p.y)) < SHZ_CONVERT(uint32_t, SHINE_OCCLUDER_COORD_MAX) &&
           SHZ_CONVERT(uint32_t, p.z) >= SHZ_CONVERT(uint32_t, SHINE_OCCLUDER_INV_Z_MIN) &&
           SHZ_CONVERT(uint32_t, p.z) <= SHZ_CONVERT(uint32_t, SHINE_OCCLUDER_INV_Z_MAX);
}

// Construction helper: write inset edge plane i and narrow [left, right] at y.
// Requires initialized interval and i < SHINE_OCCLUDER_MAX_EDGES; mutates *out.
static inline bool shine_pvr_occluder_edge(ShineOccluder *out, unsigned i,
    shz_vec3_t p, shz_vec3_t q, float y)
{
    float a = p.y - q.y, b = q.x - p.x;
    float c = -(a * p.x + b * p.y) - SHINE_OCCLUDER_INSET_PX * (shz_fabsf(a) + shz_fabsf(b));
    out->plane[i] = shz_vec3_init(a, b, c);
    float d = b * y + c;
    if (a > 0) {
        if (a * out->left + d < 0)
            out->left = -d / a;
    } else if (a < 0) {
        if (a * out->right + d < 0)
            out->right = -d / a;
    } else if (d <= 0) {
        return false;
    }
    return out->left < out->right;
}

// Build from 3 or 4 post-clip strip points (X/Y/inv_z).
// exit_y and width are in screen pixels. Only true publishes *out;
// discard *out on false.
static inline bool shine_pvr_occluder_strip(ShineOccluder *out, shz_vec3_t p,
    shz_vec3_t q, shz_vec3_t r, const shz_vec3_t *last, float exit_y, float width)
{
    if (!shine_pvr_occluder_point(p) || !shine_pvr_occluder_point(q) ||
        !shine_pvr_occluder_point(r))
        return false;
    shz_vec3_t u = shz_vec3_sub(q, p), v = shz_vec3_sub(r, p);
    float det = u.x * v.y - v.x * u.y;
    float size = shz_fabsf(u.x * v.y) + shz_fabsf(v.x * u.y);
    if (shz_fabsf(det) < SHINE_OCCLUDER_DET_FLOOR + size * SHINE_OCCLUDER_DET_REL)
        return false;
    // Search two tiles past each viewport side before the full plane tests.
    out->left = -SHINE_OCCLUDER_MARGIN_PX;
    out->right = width + SHINE_OCCLUDER_MARGIN_PX;
    shz_vec3_t b = det > 0 ? q : r, c = det > 0 ? r : q;
    if (!shine_pvr_occluder_edge(out, 0, p, b, exit_y) ||
        !shine_pvr_occluder_edge(out, 1, c, p, exit_y))
        return false;
    if (last) {
        // P and the last point must lie on opposite sides of BC. Each
        // half of the inset then lies in its own submitted triangle.
        if (!shine_pvr_occluder_point(*last))
            return false;
        shz_vec3_t s = shz_vec3_sub(*last, b), t = shz_vec3_sub(c, b);
        float area = s.x * t.y - s.y * t.x;
        float terms = shz_fabsf(s.x * t.y) + shz_fabsf(s.y * t.x);
        if (area < SHINE_OCCLUDER_DET_FLOOR + terms * SHINE_OCCLUDER_DET_REL ||
            !shine_pvr_occluder_edge(out, 2, b, *last, exit_y) ||
            !shine_pvr_occluder_edge(out, 3, *last, c, exit_y))
            return false;
        out->edges = 4;
    } else {
        if (!shine_pvr_occluder_edge(out, 2, b, c, exit_y))
            return false;
        out->edges = 3;
    }

    if (out->left >= width || out->right <= 0) return false;
    float inv = 1.0f / det;
    float dx = (u.z * v.y - v.z * u.y) * inv;
    float dy = (u.x * v.z - v.x * u.z) * inv;
    float z = p.z - (dx * p.x + dy * p.y);
    if (last) {
        // A lower bound across all four corners holds over both triangles.
        // That remains true when near clipping rounds their depths apart.
        float other = last->z - (dx * last->x + dy * last->y);
        if (other < z)
            z = other;
    }
    z -= SHINE_OCCLUDER_INSET_PX * (shz_fabsf(dx) + shz_fabsf(dy));
    out->plane[out->edges] = shz_vec3_scale(shz_vec3_init(dx, dy, z),
                                            SHINE_OCCLUDER_DEPTH_SCALE);
    return true;
}

// Triangle wrapper for shine_pvr_occluder_strip (same publication contract).
static inline bool shine_pvr_occluder(ShineOccluder *out, shz_vec3_t p,
    shz_vec3_t q, shz_vec3_t r, float exit_y, float width)
{
    return shine_pvr_occluder_strip(out, p, q, r, NULL, exit_y, width);
}

// Test the entire rectangle at the nearest point's depth before hiding a ring.
typedef struct {
    float left, right, top, bottom, max_inv_z;
} ShineRingBounds;

// Scan count >= 1 four-float records (x, y, inv_z, unused). Returns false if
// any record falls outside shine_pvr_occluder_point.
static inline bool shine_pvr_ring_bounds(const float *p, unsigned count,
                                         ShineRingBounds *out)
{
    if (!count)
        return false;
    shz_vec3_t first = shine_load3(p);
    if (!shine_pvr_occluder_point(first))
        return false;
    ShineRingBounds bounds = {first.x, first.x, first.y, first.y, first.z};
    for (unsigned i = 1; i < count; ++i) {
        p += SHINE_VOLUME_RECORD_FLOATS;
        shz_vec3_t v = shine_load3(p);
        if (!shine_pvr_occluder_point(v))
            return false;
        if (v.x < bounds.left) bounds.left = v.x;
        if (v.x > bounds.right) bounds.right = v.x;
        if (v.y < bounds.top) bounds.top = v.y;
        if (v.y > bounds.bottom) bounds.bottom = v.y;
        if (v.z > bounds.max_inv_z) bounds.max_inv_z = v.z;
    }
    *out = bounds;
    return true;
}

// Lower bound of plane ax+by+c over the ring's bounding box.
static inline float shine_pvr_plane_min(shz_vec3_t plane, const ShineRingBounds *box)
{
    float x = plane.x > 0 ? box->left : box->right;
    float y = plane.y > 0 ? box->top : box->bottom;
    return plane.x * x + plane.y * y + plane.z;
}

// Latest conservative entry fraction across all edge planes and depth cutoff.
// Returns 0 if cap clears all planes, or 1 if end fails a plane.
// Otherwise returns a conservative fraction in (0, 1).
static inline float shine_pvr_hidden_tail(const ShineOccluder *surface,
    const ShineRingBounds *cap, const ShineRingBounds *end)
{
    float cap_deficit = 0, end_clearance = 1;
    for (unsigned i = 0; i <= surface->edges; ++i) {
        shz_vec3_t plane = surface->plane[i];
        float clearance = shine_pvr_plane_min(plane, end);
        if (i == surface->edges) clearance -= end->max_inv_z;
        if (!(clearance > 0)) return 1;
        float start_val = shine_pvr_plane_min(plane, cap);
        if (i == surface->edges) start_val -= cap->max_inv_z;
        if (-start_val * end_clearance > clearance * cap_deficit) {
            cap_deficit = -start_val;
            end_clearance = clearance;
        }
    }
    return cap_deficit / (cap_deficit + end_clearance);
}

// Shorten two contiguous rings (cap then end) when one surface hides the tail.
// Each ring has count 4-float records. True updates only end lanes 0..2
// (lane 3 is untouched); false leaves points unchanged.
static inline bool shine_pvr_trim_extrusion(float *points, unsigned count,
    const ShineOccluder *surfaces, unsigned n)
{
    if (!points || !count || !surfaces || !n) return false;
    float *end = points + (size_t)SHINE_VOLUME_RECORD_FLOATS * count;
    unsigned i = 0;
    // Reject early if the first exit ray is not behind any candidate.
    for (;; ++i) {
        if (i == n) return false;
        if (!(end[0] >= surfaces[i].left && end[0] <= surfaces[i].right))
            continue;
        shz_vec3_t d = surfaces[i].plane[surfaces[i].edges];
        if (d.x * end[0] + d.y * end[1] + d.z > end[2]) break;
    }

    ShineRingBounds cap, far;
    if (!shine_pvr_ring_bounds(points, count, &cap) ||
        !shine_pvr_ring_bounds(end, count, &far))
        return false;
    for (; i < n; ++i) {
        if (!(far.left >= surfaces[i].left && far.right <= surfaces[i].right))
            continue;
        float t = shine_pvr_hidden_tail(&surfaces[i], &cap, &far);
        if (!(t >= 0.0f && t <= SHINE_OCCLUDER_MAX_TRIM_T)) continue;
        float keep = t + SHINE_OCCLUDER_ENTRY_PAD_T;
        if (keep < SHINE_OCCLUDER_MIN_KEEP_T)
            keep = SHINE_OCCLUDER_MIN_KEEP_T;
        for (; count; --count, points += SHINE_VOLUME_RECORD_FLOATS,
             end += SHINE_VOLUME_RECORD_FLOATS) {
            shz_vec3_t p = shz_vec3_lerp(shine_load3(points), shine_load3(end), keep);
            shine_store3(end, p.x, p.y, p.z);
        }
        return true;
    }
    return false;
}

#endif
