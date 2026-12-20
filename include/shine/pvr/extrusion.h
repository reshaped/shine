#ifndef SHINE_PVR_EXTRUSION_H
#define SHINE_PVR_EXTRUSION_H

#include <stddef.h>
#include <shine/project.h>

// Projected extrusion ring layout: consecutive rings of count 4-float records.
// Lanes 0..2 hold (screen_x/screen_y/inv_z); lane 3 is unused.
#define SHINE_EXTRUSION_CUT_PAD_PX     8.0f
#define SHINE_EXTRUSION_START_PAD_PX   (SHINE_EXTRUSION_CUT_PAD_PX - 0.5f)
#define SHINE_EXTRUSION_MAX_EXTEND_T   2.0f
#define SHINE_EXTRUSION_MAX_GAP_PX     4.0f
#define SHINE_EXTRUSION_COORD_LIMIT    32768.0f
#define SHINE_EXTRUSION_FAN_INBOARD_PX 64.0f

// Only OPEN lets the caller omit the far cap. CLIP may leave partial rings.
typedef enum {
    SHINE_EXTRUSION_CLIP,   // Fallback to general clipper; discard output.
    SHINE_EXTRUSION_CLOSED, // Both caps project inside the view.
    SHINE_EXTRUSION_OPEN    // Far ring lies on one cut plane 8 px off view.
} ShineExtrusion;

// Internal helper for shine_pvr_extrusion's validated receding-ray case.
// Requires count > 0 and disjoint output[8*count]. Discard output on CLIP.
static inline ShineExtrusion shine_pvr_closed_extrusion(const ShineProjection *view,
    const float *points, unsigned count, shz_vec3_t ray, float *output)
{
    float *far = output + (size_t)SHINE_VOLUME_RECORD_FLOATS * count;
    for (; count; --count, points += SHINE_VOLUME_IN_FLOATS,
         output += SHINE_VOLUME_RECORD_FLOATS, far += SHINE_VOLUME_RECORD_FLOATS) {
        shz_vec3_t p = shine_load3(points);
        uint32_t depth = SHZ_CONVERT(uint32_t, p.z);
        if (depth <= SHZ_CONVERT(uint32_t, 1.0f) || depth >= SHZ_CONVERT(uint32_t, 0x1p16f))
            return SHINE_EXTRUSION_CLIP;
        ShinePoint a, b;
        shine_screen_point(view, p, false, &a);
        shine_screen_point(view, shz_vec3_add(p, ray), false, &b);
        if (SHZ_CONVERT(uint32_t, a.x) > SHZ_CONVERT(uint32_t, 2 * view->cx) ||
            SHZ_CONVERT(uint32_t, a.y) > SHZ_CONVERT(uint32_t, 2 * view->cy) ||
            SHZ_CONVERT(uint32_t, b.x) > SHZ_CONVERT(uint32_t, 2 * view->cx) ||
            SHZ_CONVERT(uint32_t, b.y) > SHZ_CONVERT(uint32_t, 2 * view->cy))
            return SHINE_EXTRUSION_CLIP;
        shine_store3(output, a.x, a.y, a.inverse_z);
        shine_store3(far, b.x, b.y, b.inverse_z);
    }
    return SHINE_EXTRUSION_CLOSED;
}

// Project count view-space XYZ points and ray into disjoint output[8*count].
// Writes near ring then far ring (4 floats/record, lanes 0..2 valid).
// OPEN cuts all rays on one plane 8 px outside a viewport edge with |XY| < 32768.
// Zero count or CLIP leaves output unusable.
static inline ShineExtrusion shine_pvr_extrusion(const ShineProjection *view,
    const float *points, unsigned count, shz_vec3_t ray, float *output)
{
    if (!count)
        return SHINE_EXTRUSION_CLIP;
    float *far = output + (size_t)SHINE_VOLUME_RECORD_FLOATS * count;
    ray = shz_vec3_init(shz_opaquef(ray.x), shz_opaquef(ray.y), shz_opaquef(ray.z));
    float dx = ray.x * view->scale_x;
    float dy = ray.y * view->scale_y;
    float dz = ray.z;
    if (SHZ_CONVERT(uint32_t, shz_fabsf(dx)) > SHZ_CONVERT(uint32_t, 0x1p24f) ||
        SHZ_CONVERT(uint32_t, shz_fabsf(dy)) > SHZ_CONVERT(uint32_t, 0x1p24f) ||
        SHZ_CONVERT(uint32_t, shz_fabsf(dz)) >= SHZ_CONVERT(uint32_t, 0x1p16f))
        return SHINE_EXTRUSION_CLIP;
    if (dz > 0 && shz_fabsf(dx) <= view->cx * dz && shz_fabsf(dy) <= view->cy * dz) {
        return shine_pvr_closed_extrusion(view, points, count, ray, output);
    }

    float limit = 0, span = 0;
    bool cut_y = false;
    for (unsigned i = 0; i < count; ++i, points += SHINE_VOLUME_IN_FLOATS,
         output += SHINE_VOLUME_RECORD_FLOATS, far += SHINE_VOLUME_RECORD_FLOATS) {
        shz_vec3_t p = shine_load3(points);
        uint32_t depth = SHZ_CONVERT(uint32_t, p.z);
        if (depth <= SHZ_CONVERT(uint32_t, 1.0f) || depth >= SHZ_CONVERT(uint32_t, 0x1p16f))
            return SHINE_EXTRUSION_CLIP;
        float iz = 1.0f / p.z;
        float x = shz_opaquef(p.x * view->scale_x);
        float y = shz_opaquef(p.y * view->scale_y);
        float sx = shz_opaquef(x * iz);
        float sy = shz_opaquef(y * iz);
        // Keep every start at least 0.5 px inside the cut so rays go forward.
        if (SHZ_CONVERT(uint32_t, shz_fabsf(sx)) >
                SHZ_CONVERT(uint32_t, view->cx + SHINE_EXTRUSION_START_PAD_PX) ||
            SHZ_CONVERT(uint32_t, shz_fabsf(sy)) >
                SHZ_CONVERT(uint32_t, view->cy + SHINE_EXTRUSION_START_PAD_PX))
            return SHINE_EXTRUSION_CLIP;
        float px = sx + view->cx, py = sy + view->cy;
        shine_store3(output, px, py, iz);

        if (!i) {
            float u = dx - (px - view->cx) * dz;
            float v = dy - (py - view->cy) * dz;
            float right = u > 0 ? view->cx + SHINE_EXTRUSION_CUT_PAD_PX
                                : -view->cx - SHINE_EXTRUSION_CUT_PAD_PX;
            float bottom = v > 0 ? view->cy + SHINE_EXTRUSION_CUT_PAD_PX
                                 : -view->cy - SHINE_EXTRUSION_CUT_PAD_PX;
            cut_y = shz_fabsf((right + view->cx - px) * v) >
                    shz_fabsf((bottom + view->cy - py) * u);
            limit = cut_y ? bottom : right;
            span = (cut_y ? dy : dx) - limit * dz;
            if (limit < 0 ? span >= 0 : span <= 0)
                return SHINE_EXTRUSION_CLIP;
            span = shz_fabsf(span);
            if (span < 0x1p-16f)
                return SHINE_EXTRUSION_CLIP;
        }

        // t = distance / span. Keep both intersection and depth scaled by span.
        float distance = shz_fabsf(limit * p.z - (cut_y ? y : x));
        float depth_at_edge = shz_fmaf(distance, dz, p.z * span);
        if (depth_at_edge < span)
            return SHINE_EXTRUSION_CLIP;
        // Extend a receding ray only when its endpoint gap stays offscreen.
        if (distance > span && (dz <= 0 || distance > SHINE_EXTRUSION_MAX_EXTEND_T * span ||
                                distance - span > SHINE_EXTRUSION_MAX_GAP_PX * (p.z + dz))) {
            if (dz <= 0)
                return SHINE_EXTRUSION_CLIP;
            // The vanishing point can be outside while every finite end is
            // still on screen. Keep both caps in that case. Reproject all
            // rays, including any already cut against the exit plane.
            return shine_pvr_closed_extrusion(view, points - 3 * i, count,
                                                ray, output - 4 * i);
        }
        // Bound the final submitted off-axis coordinate to tile-safe < 32768.
        float other = shz_fmaf(distance, cut_y ? dx : dy, (cut_y ? x : y) * span);
        if (shz_fabsf(other) > depth_at_edge * SHINE_EXTRUSION_COORD_LIMIT)
            return SHINE_EXTRUSION_CLIP;
        float inv = 1.0f / depth_at_edge;
        float fx = view->cx + (cut_y ? other * inv : limit);
        float fy = view->cy + (cut_y ? limit : other * inv);
        if (SHZ_CONVERT(uint32_t, shz_fabsf(fx)) >= SHZ_CONVERT(uint32_t, SHINE_EXTRUSION_COORD_LIMIT) ||
            SHZ_CONVERT(uint32_t, shz_fabsf(fy)) >= SHZ_CONVERT(uint32_t, SHINE_EXTRUSION_COORD_LIMIT))
            return SHINE_EXTRUSION_CLIP;
        shine_store3(far, fx, fy, span * inv);
    }
    return SHINE_EXTRUSION_OPEN;
}

// For a receding ray, (x/z, y/z, 1/z) moves along a line to a common
// vanishing point. Beyond the shared exit plane of an untrimmed OPEN ring
// every continuation stays outside the view. Each silhouette edge may
// therefore use one triangle to that point. Use a small positive reciprocal
// depth at infinity and limit the relative perturbation there to 2^-22.
// Never use a ground-trimmed ring or an extrusion that needs a far cap.
static inline bool shine_pvr_extrusion_fan(const float *rings, unsigned count,
    shz_vec3_t delta, float cx, float cy, shz_vec3_t *tip)
{
    if (!rings || !count || !tip || !(delta.z >= 0x1p-16f))
        return false;
    float inv = 1.0f / delta.z;
    float x = cx + delta.x * inv, y = cy + delta.y * inv;
    if (SHZ_CONVERT(uint32_t, shz_fabsf(x)) >= SHZ_CONVERT(uint32_t, 4096.0f) ||
        SHZ_CONVERT(uint32_t, shz_fabsf(y)) >= SHZ_CONVERT(uint32_t, 4096.0f))
        return false;

    const float *end = rings + (size_t)SHINE_VOLUME_RECORD_FLOATS * count;
    bool left = x < -16, right = x > 2 * cx + 16;
    bool top = y < -16, bottom = y > 2 * cy + 16;
    for (; count; --count, end += SHINE_VOLUME_RECORD_FLOATS) {
        left = left && end[0] <= -SHINE_EXTRUSION_START_PAD_PX;
        right = right && end[0] >= 2 * cx + SHINE_EXTRUSION_START_PAD_PX;
        top = top && end[1] <= -SHINE_EXTRUSION_START_PAD_PX;
        bottom = bottom && end[1] >= 2 * cy + SHINE_EXTRUSION_START_PAD_PX;
        if (!(left || right || top || bottom) ||
            SHZ_CONVERT(uint32_t, end[2]) < SHZ_CONVERT(uint32_t, 0x1p-10f) ||
            SHZ_CONVERT(uint32_t, end[2]) > SHZ_CONVERT(uint32_t, 1.0f))
            return false;
    }
    *tip = shz_vec3_init(x, y, 0x1p-32f);
    return true;
}

// Test whether open rings can fan to vanishing point (cx + dx/dz, cy + dy/dz).
// Supply untrimmed open rings and delta = (ray.x*scale_x, ray.y*scale_y, ray.z).
// Requires every exit at most 64 px inboard of the selected corner edges;
// sets tip.z = 2^-32 (positive offset from ideal 0 inv_z). False leaves *tip untouched.
static inline bool shine_pvr_corner_fan(const float *rings, unsigned count,
    shz_vec3_t delta, float cx, float cy, shz_vec3_t *tip)
{
    if (!count || delta.z < 0x1p-16f) return false;
    float inv = 1.0f / delta.z;
    float x = cx + delta.x * inv, y = cy + delta.y * inv;
    if (SHZ_CONVERT(uint32_t, shz_fabsf(x)) >= SHZ_CONVERT(uint32_t, 4096.0f) ||
        SHZ_CONVERT(uint32_t, shz_fabsf(y)) >= SHZ_CONVERT(uint32_t, 4096.0f) ||
        shz_fabsf(x - cx) < cx + 16 || shz_fabsf(y - cy) < cy + 16)
        return false;

    const float *end = rings + (size_t)SHINE_VOLUME_RECORD_FLOATS * count;
    for (; count; --count, end += SHINE_VOLUME_RECORD_FLOATS) {
        if (end[2] < 0x1p-6f ||
            (x < 0 ? end[0] > SHINE_EXTRUSION_FAN_INBOARD_PX
                   : end[0] < 2 * cx - SHINE_EXTRUSION_FAN_INBOARD_PX) ||
            (y < 0 ? end[1] > SHINE_EXTRUSION_FAN_INBOARD_PX
                   : end[1] < 2 * cy - SHINE_EXTRUSION_FAN_INBOARD_PX))
            return false;
    }
    *tip = shz_vec3_init(x, y, 0x1p-32f);
    return true;
}

// Replace far ring (lanes 0..2) in place so two rings sit at fractions [0, 1/4].
static inline void shine_pvr_quarter_extrusion(float *points, unsigned count)
{
    float *end = points + (size_t)SHINE_VOLUME_RECORD_FLOATS * count;
    for (; count; --count, points += SHINE_VOLUME_RECORD_FLOATS,
         end += SHINE_VOLUME_RECORD_FLOATS) {
        shz_vec3_t p = shz_vec3_lerp(shine_load3(points), shine_load3(end), 0.25f);
        shine_store3(end, p.x, p.y, p.z);
    }
}

// Expand 2 input rings into 3 rings (lanes 0..2) at fractions [0, 1/2, 1].
// Caller supplies storage for 3*count records (12*count floats).
static inline void shine_pvr_bisect_extrusion(float *points, unsigned count)
{
    size_t stride = (size_t)SHINE_VOLUME_RECORD_FLOATS * count;
    float *middle = points + stride;
    float *far = middle + stride;
    for (; count; --count, points += SHINE_VOLUME_RECORD_FLOATS,
         middle += SHINE_VOLUME_RECORD_FLOATS, far += SHINE_VOLUME_RECORD_FLOATS) {
        shz_vec3_t a = shine_load3(points);
        shz_vec3_t b = shine_load3(middle);
        shz_vec3_t half = shz_vec3_scale(shz_vec3_add(a, b), 0.5f);
        shine_store3(far, b.x, b.y, b.z);
        shine_store3(middle, half.x, half.y, half.z);
    }
}

// Expand 2 input rings into 4 rings (lanes 0..2).
// Cuts sit at 0..1/4..5/8..1, or 0..3/8..3/4..1 when late.
// Caller supplies storage for 4*count records.
static inline void shine_pvr_trisect_extrusion(float *points, unsigned count, bool late)
{
    float first = late ? 0.375f : 0.25f;
    float second = first + 0.375f;
    size_t stride = (size_t)SHINE_VOLUME_RECORD_FLOATS * count;
    for (; count; --count, points += SHINE_VOLUME_RECORD_FLOATS) {
        shz_vec3_t a = shine_load3(points);
        shz_vec3_t b = shine_load3(points + stride);
        shz_vec3_t p = shz_vec3_lerp(a, b, first);
        shz_vec3_t q = shz_vec3_lerp(a, b, second);
        shine_store3(points + 3 * stride, b.x, b.y, b.z);
        shine_store3(points + stride, p.x, p.y, p.z);
        shine_store3(points + 2 * stride, q.x, q.y, q.z);
    }
}

#endif
