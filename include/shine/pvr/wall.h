#ifndef SHINE_PVR_WALL_H
#define SHINE_PVR_WALL_H

#include <shine/geometry.h>
#include <shine/project.h>

// A closed side reaches the viewport edge. Objects extending past that
// side stay hidden because the viewport clips the excess.
enum {
    SHINE_PVR_WALL_EDGE_LEFT   = 1u << 0,
    SHINE_PVR_WALL_EDGE_RIGHT  = 1u << 1,
    SHINE_PVR_WALL_EDGE_TOP    = 1u << 2,
    SHINE_PVR_WALL_EDGE_BOTTOM = 1u << 3
};

#define SHINE_PVR_WALL_COORD_MAX     8192.0f // Max screen |X|, |Y| in pixels
#define SHINE_PVR_WALL_INV_Z_MIN     0x1p-14f
#define SHINE_PVR_WALL_INV_Z_MAX     1.0f
#define SHINE_PVR_WALL_INSET_PX      4.0f
#define SHINE_PVR_WALL_MIN_AREA_FRAC 0.25f
#define SHINE_PVR_WALL_DEPTH_FACTOR  1.04f
#define SHINE_PVR_WALL_DEPTH_MARGIN  1.0f

// Largest opaque screen rectangle offered in this view. Clear area = 0 on
// view or target change. depth is conservative view-space Z (not 1/Z).
typedef struct {
    float area, depth;
    float left, right, top, bottom;
    uint32_t closed_edges;
} ShinePvrWall;

// True for binary32 screen X, Y in (-8192, 8192) and 1/Z in [2^-14, 1).
static inline bool shine_pvr_wall_vertex_in_range(shz_vec3_t p)
{
    return SHZ_CONVERT(uint32_t, shz_fabsf(p.x)) < SHZ_CONVERT(uint32_t, SHINE_PVR_WALL_COORD_MAX) &&
           SHZ_CONVERT(uint32_t, shz_fabsf(p.y)) < SHZ_CONVERT(uint32_t, SHINE_PVR_WALL_COORD_MAX) &&
           SHZ_CONVERT(uint32_t, p.z) >= SHZ_CONVERT(uint32_t, SHINE_PVR_WALL_INV_Z_MIN) &&
           SHZ_CONVERT(uint32_t, p.z) < SHZ_CONVERT(uint32_t, SHINE_PVR_WALL_INV_Z_MAX);
}

// Offer a guaranteed opaque quad strip (X/Y/inv_z) for a positive viewport.
// Rejection leaves *wall unchanged.
static inline void shine_pvr_wall_offer(ShinePvrWall *wall,
    shz_vec3_t a, shz_vec3_t b, shz_vec3_t c, shz_vec3_t d,
    float width, float height)
{
    if (!shine_pvr_wall_vertex_in_range(a) || !shine_pvr_wall_vertex_in_range(b) ||
        !shine_pvr_wall_vertex_in_range(c) || !shine_pvr_wall_vertex_in_range(d))
        return;

    if (a.x > d.x) {
        shz_vec3_t tmp = a;
        a = d;
        d = tmp;
    }
    if (b.x < c.x) {
        shz_vec3_t tmp = b;
        b = c;
        c = tmp;
    }
    float l = (a.x > c.x ? a.x : c.x) + SHINE_PVR_WALL_INSET_PX;
    float r = (b.x < d.x ? b.x : d.x) - SHINE_PVR_WALL_INSET_PX;
    if (l < 0) l = 0;
    if (r > width) r = width;
    if (r <= l) return;
    float t = a.y > b.y ? a.y : b.y;
    float u = c.y < d.y ? c.y : d.y;
    if (t > u) {
        t = c.y > d.y ? c.y : d.y;
        u = a.y < b.y ? a.y : b.y;
    }
    t += SHINE_PVR_WALL_INSET_PX;
    u -= SHINE_PVR_WALL_INSET_PX;
    if (t < 0) t = 0;
    if (u > height) u = height;
    float area = (u - t) * (r - l);
    if (area < width * height * SHINE_PVR_WALL_MIN_AREA_FRAC || area <= wall->area)
        return;

    float dx = b.x - c.x, dy = b.y - c.y;
    float first = dx * (a.y - c.y) - dy * (a.x - c.x);
    float last = dx * (d.y - c.y) - dy * (d.x - c.x);
    float guard = SHINE_PVR_WALL_INSET_PX * (shz_fabsf(dx) + shz_fabsf(dy));
    if (!((first > guard && last < -guard) || (first < -guard && last > guard)))
        return;

    float far_ab = a.z < b.z ? a.z : b.z;
    float far_cd = c.z < d.z ? c.z : d.z;
    wall->area = area;
    wall->depth = SHINE_PVR_WALL_DEPTH_FACTOR / (far_ab < far_cd ? far_ab : far_cd);
    wall->left = l;
    wall->right = r;
    wall->top = t;
    wall->bottom = u;
    wall->closed_edges = (l <= 0.0f ? SHINE_PVR_WALL_EDGE_LEFT : 0u) |
                         (r >= width ? SHINE_PVR_WALL_EDGE_RIGHT : 0u) |
                         (t <= 0.0f ? SHINE_PVR_WALL_EDGE_TOP : 0u) |
                         (u >= height ? SHINE_PVR_WALL_EDGE_BOTTOM : 0u);
}

// Test finite ordered model-space [low, high] using active affine XMTRX and
// matching projection. True certifies occlusion; false means not proven.
static inline bool shine_pvr_wall_hides(const ShinePvrWall *wall,
    const float low[3], const float high[3], const ShineProjection *screen)
{
    if (!(wall->area > 0)) return false;
    float mx, my, mz, dx, dy, dz;
    shine_axis_enclose(low[0], high[0], &mx, &dx);
    shine_axis_enclose(low[1], high[1], &my, &dy);
    shine_axis_enclose(low[2], high[2], &mz, &dz);
    shz_vec3_t p = shz_xmtrx_transform_point3(shz_vec3_init(mx, my, mz));
    if (!(p.z > wall->depth + SHINE_PVR_WALL_DEPTH_MARGIN)) return false;
    float x = screen->scale_x * p.x, y = screen->scale_y * p.y;
    float l = screen->cx - wall->left, r = wall->right - screen->cx;
    float t = screen->cy - wall->top, u = wall->bottom - screen->cy;
    unsigned closed = wall->closed_edges;
    if ((!(closed & SHINE_PVR_WALL_EDGE_LEFT) && x + l * p.z <= p.z) ||
        (!(closed & SHINE_PVR_WALL_EDGE_RIGHT) && r * p.z - x <= p.z) ||
        (!(closed & SHINE_PVR_WALL_EDGE_TOP) && y + t * p.z <= p.z) ||
        (!(closed & SHINE_PVR_WALL_EDGE_BOTTOM) && u * p.z - y <= p.z))
        return false;

    shz_vec3_t a = shz_xmtrx_transform_vec3(shz_vec3_init(dx, 0, 0));
    shz_vec3_t b = shz_xmtrx_transform_vec3(shz_vec3_init(0, dy, 0));
    shz_vec3_t c = shz_xmtrx_transform_vec3(shz_vec3_init(0, 0, dz));
    float depth = shz_fabsf(a.z) + shz_fabsf(b.z) + shz_fabsf(c.z);
    float z_guard = (shz_fabsf(p.z) + depth) * SHINE_BOX_GUARD_REL;
    if (!(p.z - depth - z_guard > wall->depth + SHINE_PVR_WALL_DEPTH_MARGIN))
        return false;
    float margin = p.z + depth;
    return ((closed & SHINE_PVR_WALL_EDGE_LEFT) || x + l * p.z > margin +
        shine_edge_radius(a.x, b.x, c.x, a.z, b.z, c.z, screen->scale_x, l)) &&
        ((closed & SHINE_PVR_WALL_EDGE_RIGHT) || r * p.z - x > margin +
        shine_edge_radius(a.x, b.x, c.x, a.z, b.z, c.z, -screen->scale_x, r)) &&
        ((closed & SHINE_PVR_WALL_EDGE_TOP) || y + t * p.z > margin +
        shine_edge_radius(a.y, b.y, c.y, a.z, b.z, c.z, screen->scale_y, t)) &&
        ((closed & SHINE_PVR_WALL_EDGE_BOTTOM) || u * p.z - y > margin +
        shine_edge_radius(a.y, b.y, c.y, a.z, b.z, c.z, -screen->scale_y, u));
}
#endif
