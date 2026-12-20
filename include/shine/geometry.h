#ifndef SHINE_GEOMETRY_H
#define SHINE_GEOMETRY_H

#include <stdbool.h>
#include <stdint.h>
#include <sh4zam/shz_xmtrx.h>

// Conservative screen-space triangle and view-space box culling helpers.
// Bit-range checks rely on native binary32 floats via SHZ_CONVERT.
#define SHINE_NEAR_FRONT_CLEAR_PX  4.0f
#define SHINE_NEAR_Z_MIN           0x1p-8f
#define SHINE_NEAR_Z_MAX           0x1p14f
#define SHINE_NEAR_DIST_MIN        64.0f
#define SHINE_NEAR_DIST_MAX        0x1p23f
#define SHINE_EDGE_DET_REL_PAD     0x1p-10f
#define SHINE_BOX_EYE_CUTOFF       0.01f
#define SHINE_BOX_GUARD_ABS        0.01f
#define SHINE_BOX_GUARD_REL        0x1p-14f
#define SHINE_BOX_PLANE_REL_PAD    0x1p-20f

// A sign places the entire viewport on one side of a directed edge.
// Opposite signs on two edges rule out overlap under either winding.
enum {
    SHINE_EDGE_INCONCLUSIVE = 0u,
    SHINE_EDGE_POSITIVE     = 1u,
    SHINE_EDGE_NEGATIVE     = 2u,
    SHINE_EDGE_BOTH_SIGNS   = SHINE_EDGE_POSITIVE | SHINE_EDGE_NEGATIVE
};

// Signed separation from a screen edge, before perspective division.
// Leave room for rounding when reconstructing and clipping a long edge
// at Z = 1. Keep original front points at least four pixels outside.
static inline bool shine_near_separated(float excess, float z)
{
    float distance = excess * z;
    uint32_t depth = SHZ_CONVERT(uint32_t, shz_fabsf(z));
    uint32_t bits = SHZ_CONVERT(uint32_t, distance);
    return depth - SHZ_CONVERT(uint32_t, SHINE_NEAR_Z_MIN) <
               SHZ_CONVERT(uint32_t, SHINE_NEAR_Z_MAX) - SHZ_CONVERT(uint32_t, SHINE_NEAR_Z_MIN) &&
           bits - SHZ_CONVERT(uint32_t, SHINE_NEAR_DIST_MIN) <
               SHZ_CONVERT(uint32_t, SHINE_NEAR_DIST_MAX) - SHZ_CONVERT(uint32_t, SHINE_NEAR_DIST_MIN) &&
           distance > SHINE_NEAR_FRONT_CLEAR_PX * z;
}

// Test a near-plane-crossing triangle in [0, 2*half_width] x [0, 2*half_height]
// screen pixels with signed view Z in .z. True certifies separation; false is
// conservative (no separator found).
static inline bool shine_near_triangle_outside(shz_vec3_t a, shz_vec3_t b,
    shz_vec3_t c, float half_width, float half_height)
{
    shz_vec3_t p = a.z > 1 ? a : b.z > 1 ? b : c;
    float x = p.x - half_width, y = p.y - half_height;
    float dx = shz_fabsf(x) - half_width, dy = shz_fabsf(y) - half_height;
    if (dx <= SHINE_NEAR_FRONT_CLEAR_PX && dy <= SHINE_NEAR_FRONT_CLEAR_PX)
        return false;
    bool horizontal = dx > dy;
    float sign = (horizontal ? x : y) < 0 ? -1.0f : 1.0f;
    float edge = sign < 0 ? 0 : 2 * (horizontal ? half_width : half_height);
    return shine_near_separated(sign * ((horizontal ? a.x : a.y) - edge), a.z) &&
           shine_near_separated(sign * ((horizontal ? b.x : b.y) - edge), b.z) &&
           shine_near_separated(sign * ((horizontal ? c.x : c.y) - edge), c.z);
}

// Classify a centered 2D edge against [-half_width, +half_width] x
// [-half_height, +half_height], returning SHINE_EDGE_* flags.
static inline unsigned shine_edge_side(float ax, float ay, float bx, float by,
                                       float half_width, float half_height)
{
    float p = ax * by, q = ay * bx;
    float radius = half_width * shz_fabsf(by - ay) +
                   half_height * shz_fabsf(bx - ax);
    float margin = radius + (shz_fabsf(p) + shz_fabsf(q)) * SHINE_EDGE_DET_REL_PAD;
    return p - q > margin ? SHINE_EDGE_POSITIVE
         : q - p > margin ? SHINE_EDGE_NEGATIVE
         : SHINE_EDGE_INCONCLUSIVE;
}

// Test a 2D projected triangle (valid only when all corners have positive view
// Z; do not pass uncorrected eye-crossing corners). Coords are centered at
// (0, 0) with |x|, |y| < 2^60. True certifies the 2D triangle misses the view.
static inline bool shine_screen_triangle_outside(
    float ax, float ay, float bx, float by, float cx, float cy,
    float half_width, float half_height)
{
    unsigned sides = shine_edge_side(ax, ay, bx, by, half_width, half_height) |
                     shine_edge_side(bx, by, cx, cy, half_width, half_height) |
                     shine_edge_side(cx, cy, ax, ay, half_width, half_height);
    return sides == SHINE_EDGE_BOTH_SIGNS;
}

// Shear and uneven camera scales turn a sphere into an ellipsoid.
// Use the larger radius for each pair of opposing frustum planes.
// Taking the absolute dot product covers both signs of the cross term.
// max(|a+b|, |a-b|)^2 = |a|^2 + |b|^2 + 2 |dot(a,b)|.
typedef struct {
    float sx, sy, hw, hh;
    float z_radius, x_radius, y_radius, near_z;
} ShineSphereView;

static inline float shine_plane_pair_radius(shz_vec3_t a, shz_vec3_t b)
{
    float sum = shz_vec3_magnitude_sqr(a) + shz_vec3_magnitude_sqr(b);
    return shz_sqrtf(sum + 2.0f * shz_fabsf(shz_vec3_dot(a, b))) * (1.0f + 0x1p-16f);
}

// Use the larger extent along each axis for an off-center view. The
// supplied sphere must enclose the mesh including quantization error.
static inline ShineSphereView shine_sphere_view(const shz_mat4x4_t *m,
    float scale_x, float scale_y, float half_width, float half_height, float near_z)
{
    shz_vec3_t x = shz_vec3_init(m->col[0].x, m->col[1].x, m->col[2].x);
    shz_vec3_t y = shz_vec3_init(m->col[0].y, m->col[1].y, m->col[2].y);
    shz_vec3_t z = shz_vec3_init(m->col[0].z, m->col[1].z, m->col[2].z);
    float sx = shz_fabsf(scale_x), sy = shz_fabsf(scale_y);
    ShineSphereView v = {
        sx, sy, half_width, half_height,
        shz_sqrtf(shz_vec3_magnitude_sqr(z)) * (1.0f + 0x1p-16f),
        shine_plane_pair_radius(shz_vec3_scale(x, sx), shz_vec3_scale(z, half_width)),
        shine_plane_pair_radius(shz_vec3_scale(y, sy), shz_vec3_scale(z, half_height)),
        near_z
    };
    return v;
}

// Center is already transformed. Radius is in the original world units.
static inline bool shine_sphere_visible(const ShineSphereView *v,
                                         shz_vec3_t p, float radius)
{
    return !(p.z + radius * v->z_radius < v->near_z ||
             shz_fabsf(p.x) * v->sx > p.z * v->hw + radius * v->x_radius ||
             shz_fabsf(p.y) * v->sy > p.z * v->hh + radius * v->y_radius);
}

// Radius of a transformed box along one screen edge's inward normal.
// a, b and c are the three half axes in camera space.
static inline float shine_edge_radius(float ax, float bx, float cx,
                                      float az, float bz, float cz,
                                      float scale, float half)
{
    return shz_fabsf(half * az + scale * ax) +
           shz_fabsf(half * bz + scale * bx) +
           shz_fabsf(half * cz + scale * cx);
}

// Test camera-space center p and half-axes a, b, c against the view frustum.
// Returns false only when a separating plane holds with rounding margin;
// true means retained (not rejected). Nonpositive pixel_limit disables clamping.
SHZ_FORCE_INLINE bool shine_box_intersects(shz_vec3_t p, shz_vec3_t a,
                                          shz_vec3_t b, shz_vec3_t c,
                                          float scale_x, float scale_y,
                                          float half_width, float half_height,
                                          float pixel_limit)
{
    const float x = p.x * scale_x, y = p.y * scale_y;
    const float w = p.z * half_width, h = p.z * half_height;
    const float depth = shz_fabsf(a.z) + shz_fabsf(b.z) +
                        shz_fabsf(c.z);
    if (p.z + depth < -SHINE_BOX_EYE_CUTOFF)
        return false;

    if (pixel_limit > 0) {
        float nearest = p.z - depth;
        float rx = shz_fabsf(a.x) + shz_fabsf(b.x) + shz_fabsf(c.x);
        float ry = shz_fabsf(a.y) + shz_fabsf(b.y) + shz_fabsf(c.y);
        if (nearest <= SHINE_BOX_EYE_CUTOFF) {
            // Modifiers clamp the divisor at the eye. A crossing box can
            // miss an edge even with its smallest lateral displacement
            // divided by the greatest depth. Leave room for FTRV rounding.
            float guard = SHINE_BOX_GUARD_ABS +
                          (shz_fabsf(p.z) + depth) * SHINE_BOX_GUARD_REL;
            float far_z = p.z + depth + guard + SHINE_BOX_EYE_CUTOFF;
            float min_x = (shz_fabsf(p.x) - rx - guard) * shz_fabsf(scale_x);
            float min_y = (shz_fabsf(p.y) - ry - guard) * shz_fabsf(scale_y);
            return !(min_x > (half_width + 1) * far_z ||
                     min_y > (half_height + 1) * far_z);
        }
        float limit = nearest * pixel_limit;
        if (shz_fabsf(x) + rx * shz_fabsf(scale_x) >= limit ||
            shz_fabsf(y) + ry * shz_fabsf(scale_y) >= limit)
            return true;
    }

    // A crossing box can have corners on both sides of the eye.
    // Include a relative pad on each lateral plane for binary32 rounding.
    const float margin = shz_fabsf(p.z) + depth;
    const float pad_x = (shz_fabsf(x) + shz_fabsf(w) + margin) * SHINE_BOX_PLANE_REL_PAD;
    const float pad_y = (shz_fabsf(y) + shz_fabsf(h) + margin) * SHINE_BOX_PLANE_REL_PAD;
    const float right = x - w - margin, left = -x - w - margin;
    const float bottom = y - h - margin, top = -y - h - margin;
    if (right > 0 && right > shine_edge_radius(a.x, b.x, c.x, a.z, b.z, c.z,
                                               -scale_x, half_width) + pad_x)
        return false;
    if (left > 0 && left > shine_edge_radius(a.x, b.x, c.x, a.z, b.z, c.z,
                                             scale_x, half_width) + pad_x)
        return false;
    if (bottom > 0 && bottom > shine_edge_radius(a.y, b.y, c.y, a.z, b.z, c.z,
                                                 -scale_y, half_height) + pad_y)
        return false;
    if (top > 0 && top > shine_edge_radius(a.y, b.y, c.y, a.z, b.z, c.z,
                                           scale_y, half_height) + pad_y)
        return false;
    return true;
}

// Only OUTSIDE permits rejection. A BOUNDED box can still straddle a viewport edge.
typedef enum {
    SHINE_BOX_OUTSIDE, // Certified outside the frustum.
    SHINE_BOX_PARTIAL, // Retained; may intersect or clip.
    SHINE_BOX_INSIDE,  // Certified inside viewport with 1 px inset beyond inside_z.
    SHINE_BOX_BOUNDED  // Retained beyond 2*inside_z with span below half pixel_limit.
} ShineBoxClass;

// Classify a model-space oriented box using the active affine object-to-view
// XMTRX (+Z forward). Nonpositive inside_z or pixel_limit disables that test.
SHZ_FORCE_INLINE ShineBoxClass shine_oriented_box_classify(
    shz_vec3_t center, shz_vec3_t axis_x, shz_vec3_t axis_y, shz_vec3_t axis_z,
    float scale_x, float scale_y,
    float half_width, float half_height, float pixel_limit, float inside_z)
{
    const shz_vec3_t p = shz_xmtrx_transform_point3(center);
    const float x = p.x * scale_x, y = p.y * scale_y;
    const float w = p.z * half_width, h = p.z * half_height;
    const bool centered = shz_fabsf(x) <= w && shz_fabsf(y) <= h;
    if (centered && inside_z <= 0)
        return SHINE_BOX_PARTIAL;

    const shz_vec3_t a = shz_xmtrx_transform_vec3(axis_x);
    const shz_vec3_t b = shz_xmtrx_transform_vec3(axis_y);
    const shz_vec3_t c = shz_xmtrx_transform_vec3(axis_z);
    if (!centered && !shine_box_intersects(p, a, b, c, scale_x, scale_y,
                                          half_width, half_height, pixel_limit))
        return SHINE_BOX_OUTSIDE;
    if (inside_z <= 0)
        return SHINE_BOX_PARTIAL;

    // Bound both projected extents at the nearest depth. Leave room for
    // rounding the center and axes separately in FTRV.
    const float depth = shz_fabsf(a.z) + shz_fabsf(b.z) + shz_fabsf(c.z);
    const float guard = SHINE_BOX_GUARD_ABS + (p.z + depth) * SHINE_BOX_GUARD_REL;
    const float near_z = p.z - depth - guard;
    if (near_z <= inside_z)
        return SHINE_BOX_PARTIAL;
    const float rx = shz_fabsf(a.x) + shz_fabsf(b.x) + shz_fabsf(c.x);
    const float ry = shz_fabsf(a.y) + shz_fabsf(b.y) + shz_fabsf(c.y);
    float right = (shz_fabsf(p.x) + rx + guard) * shz_fabsf(scale_x);
    float bottom = (shz_fabsf(p.y) + ry + guard) * shz_fabsf(scale_y);
    if (centered && right < (half_width - 1) * near_z &&
        bottom < (half_height - 1) * near_z)
        return SHINE_BOX_INSIDE;
    if (pixel_limit > 0 && near_z > inside_z * 2 &&
        right < pixel_limit * 0.5f * near_z &&
        bottom < pixel_limit * 0.5f * near_z)
        return SHINE_BOX_BOUNDED;
    return SHINE_BOX_PARTIAL;
}

// Compute an enclosing midpoint and half-extent for finite ordered [lo, hi].
SHZ_FORCE_INLINE void shine_axis_enclose(float lo, float hi,
                                         float *mid, float *half)
{
    float m = lo * 0.5f + hi * 0.5f;
    float r = shz_fmaxf(hi - m, m - lo);
    *mid = m;
    *half = r + (shz_fabsf(lo) + shz_fabsf(hi)) * 0x1p-23f;
}

// Classify finite ordered model-space AABB [low, high] using active XMTRX.
SHZ_FORCE_INLINE ShineBoxClass shine_box_classify(
    const float low[3], const float high[3], float scale_x, float scale_y,
    float half_width, float half_height, float pixel_limit, float inside_z)
{
    float mx, my, mz, dx, dy, dz;
    shine_axis_enclose(low[0], high[0], &mx, &dx);
    shine_axis_enclose(low[1], high[1], &my, &dy);
    shine_axis_enclose(low[2], high[2], &mz, &dz);
    return shine_oriented_box_classify(
        shz_vec3_init(mx, my, mz),
        shz_vec3_init(dx, 0, 0), shz_vec3_init(0, dy, 0),
        shz_vec3_init(0, 0, dz), scale_x, scale_y, half_width, half_height,
        pixel_limit, inside_z);
}

// Return true when the box is not certified outside the frustum.
SHZ_FORCE_INLINE bool shine_box_test(const float low[3], const float high[3],
                                    float scale_x, float scale_y,
                                    float half_width, float half_height,
                                    float pixel_limit)
{
    return shine_box_classify(low, high, scale_x, scale_y, half_width,
                              half_height, pixel_limit, 0) != SHINE_BOX_OUTSIDE;
}

// XMTRX holds the affine object-to-camera transform, with positive Z in
// front. Scale converts x/z and y/z to pixels from the viewport center.
// Returns true when not rejected, leaving XMTRX intact.
static inline bool shine_box_visible(const float low[3], const float high[3],
                                     float scale_x, float scale_y,
                                     float half_width, float half_height)
{
    return shine_box_test(low, high, scale_x, scale_y, half_width, half_height, 0);
}

#endif
