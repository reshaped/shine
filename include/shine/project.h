#ifndef SHINE_PROJECT_H
#define SHINE_PROJECT_H

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sh4zam/shz_scalar.h>
#include <sh4zam/shz_mem.h>
#include <sh4zam/shz_xmtrx.h>
#include <shine/transfer.h>

/* Active XMTRX maps model space to +Z-forward view space.
 * Projection computes screen x = cx + scale_x * X/Z, y = cy + scale_y * Y/Z. */
#define SHINE_PROJECT_P1_BASE      0x80000000u
#define SHINE_PROJECT_P1_AREA_MASK 0xe0000000u

enum {
    SHINE_PROJECT_CACHE_LINE   = 32u,
    SHINE_VOLUME_IN_FLOATS     = 3u,
    SHINE_VOLUME_RECORD_FLOATS = 4u,
    SHINE_VOLUME_PREFETCH_PTS  = 4u,
    SHINE_LIT_IN_FLOATS        = 6u,
    SHINE_LIT_PREFETCH_PTS     = 2u
};

typedef struct {
    float scale_x, scale_y, cx, cy;
} ShineProjection;

typedef struct {
    float x, y, z, inverse_z;
} ShinePoint;

/* Projected position scratchpad entry (16 bytes; 128 entries = 2 KiB).
 * Lane order (x/y/inv_z/z) differs from ShinePoint (x/y/z/inverse_z). */
typedef struct {
    float x, y, inv_z, z;
} ShineScreenPos;

#ifdef __cplusplus
static_assert(sizeof(ShineScreenPos) == SHINE_VOLUME_RECORD_FLOATS * sizeof(float) &&
              offsetof(ShineScreenPos, inv_z) == 8 && offsetof(ShineScreenPos, z) == 12,
              "ShineScreenPos layout must match volume projection lanes");
#else
_Static_assert(sizeof(ShineScreenPos) == SHINE_VOLUME_RECORD_FLOATS * sizeof(float) &&
               offsetof(ShineScreenPos, inv_z) == 8 && offsetof(ShineScreenPos, z) == 12,
               "ShineScreenPos layout must match volume projection lanes");
#endif

/* Project a view-space point with nonzero finite p.z. Matches the caller's
 * choice of FMAC or separate multiply-add at shared edges. out->z keeps p.z. */
static inline void shine_screen_point(const ShineProjection *screen,
                                      shz_vec3_t p, bool use_fmac, ShinePoint *out)
{
    float inverse_z = 1.0f / p.z;
    float x = shz_opaquef(p.x * screen->scale_x);
    float y = shz_opaquef(p.y * screen->scale_y);
    if (use_fmac) {
        out->x = shz_fmaf(inverse_z, x, screen->cx);
        out->y = shz_fmaf(inverse_z, y, screen->cy);
    } else {
        out->x = shz_opaquef(inverse_z * x) + screen->cx;
        out->y = shz_opaquef(inverse_z * y) + screen->cy;
    }
    out->z = p.z;
    out->inverse_z = inverse_z;
}

/* Transform via XMTRX and project when p.z > near_z and p.z != 0.
 * Returns false without modifying *out otherwise. */
static inline bool shine_project(const ShineProjection *screen,
                                 const float xyz[3], float near_z,
                                 bool use_fmac, ShinePoint *out)
{
    shz_vec3_t p = shz_xmtrx_transform_point3(shine_load3(xyz));
    if (!(p.z > near_z) || p.z == 0)
        return false;
    shine_screen_point(screen, p, use_fmac, out);
    return true;
}

/* Project one volume vertex with finite positive min_z > 0. Clamps only the
 * divisor to min_z; lane 3 stores true view Z. Increments *clipped if p.z <= min_z. */
SHZ_FORCE_INLINE void shine_volume_point(const ShineProjection *screen,
    const float *vertices, float *output, float min_z, unsigned *clipped)
{
    shz_vec3_t p = shz_xmtrx_transform_point3(shine_load3(vertices));
    float divisor;
    if (SHZ_LIKELY(p.z > min_z)) {
        divisor = p.z;
    } else {
        divisor = min_z;
        ++*clipped;
    }
    float inv = 1.0f / divisor;
    float x = shz_opaquef(p.x * screen->scale_x);
    float y = shz_opaquef(p.y * screen->scale_y);
    shine_store4(output, shz_opaquef(inv * x) + screen->cx,
                 shz_opaquef(inv * y) + screen->cy, inv, p.z);
}

/* True when p starts on a cache-line boundary inside cacheable P1 memory. */
static inline bool shine_project_p1_aligned(const float *p)
{
    const uintptr_t line_mask = SHINE_PROJECT_CACHE_LINE - 1u;
#ifdef __sh__
    return ((uintptr_t)p & (SHINE_PROJECT_P1_AREA_MASK | line_mask)) ==
           SHINE_PROJECT_P1_BASE;
#else
    return !((uintptr_t)p & line_mask);
#endif
}

/* Project count packed XYZ triples into disjoint 32-byte-aligned output.
 * Each 4-float output holds (x/y/inv_z/true_z). Requires finite min_z > 0.
 * Pairs points so the next FTRV overlaps the active reciprocal latency. */
static inline unsigned shine_project_volume(const ShineProjection *screen,
    const float *vertices, float *output, unsigned count, float min_z)
{
    unsigned clipped = 0;
    const bool alloc_lines = shine_project_p1_aligned(output);
    const float sx = screen->scale_x, sy = screen->scale_y;
    const float cx = screen->cx, cy = screen->cy;
    for (; count >= 2;
         count -= 2, vertices += 2 * SHINE_VOLUME_IN_FLOATS,
         output += 2 * SHINE_VOLUME_RECORD_FLOATS) {
        if (count > SHINE_VOLUME_PREFETCH_PTS)
            SHZ_PREFETCH(vertices + SHINE_VOLUME_PREFETCH_PTS * SHINE_VOLUME_IN_FLOATS);
        shz_vec3_t p0 = shz_xmtrx_transform_point3(shine_load3(vertices));
        float d0 = p0.z;
        if (SHZ_UNLIKELY(!(d0 > min_z))) {
            d0 = min_z;
            ++clipped;
        }
        float inv0 = 1.0f / d0;
        if (SHZ_LIKELY(alloc_lines))
            shz_dcache_alloc_line(output);
        shz_vec3_t p1 = shz_xmtrx_transform_point3(
            shine_load3(vertices + SHINE_VOLUME_IN_FLOATS));
        float d1 = p1.z;
        if (SHZ_UNLIKELY(!(d1 > min_z))) {
            d1 = min_z;
            ++clipped;
        }
        float x0 = shz_opaquef(p0.x * sx);
        float y0 = shz_opaquef(p0.y * sy);
        float inv1 = 1.0f / d1;
        shine_store4(output, shz_opaquef(inv0 * x0) + cx,
                     shz_opaquef(inv0 * y0) + cy, inv0, p0.z);
        float x1 = shz_opaquef(p1.x * sx);
        float y1 = shz_opaquef(p1.y * sy);
        shine_store4(output + SHINE_VOLUME_RECORD_FLOATS,
                     shz_opaquef(inv1 * x1) + cx,
                     shz_opaquef(inv1 * y1) + cy, inv1, p1.z);
    }
    if (count)
        shine_volume_point(screen, vertices, output, min_z, &clipped);
    return clipped;
}

/* Project points on either side of the eye when p.z != 0.
 * Returns false without modifying *out when p.z == 0. */
static inline bool shine_project_depth(const ShineProjection *screen,
                                       const float xyz[3], bool use_fmac,
                                       ShinePoint *out)
{
    shz_vec3_t p = shz_xmtrx_transform_point3(shine_load3(xyz));
    if (p.z == 0)
        return false;
    shine_screen_point(screen, p, use_fmac, out);
    return true;
}

/* Fold a view-space directional light into model space via XMTRX transpose.
 * Returns scaled model-space direction in XYZ and ambient floor in W. */
static inline shz_vec4_t shine_model_light(shz_vec3_t light, float scale,
                                          float ambient)
{
    shz_vec3_t direction = shz_xmtrx_transform_vec3_transpose(light);
    return shz_vec3_vec4(shz_vec3_scale(direction, scale), ambient);
}

/* Evaluate max(ambient, dot(normal, light.xyz) + ambient) for a model normal.
 * Does not normalize normal or clamp the upper intensity bound. */
static inline float shine_diffuse(shz_vec4_t light, const float normal[3])
{
    shz_vec3_t n = shine_load3(normal);
    float value = shz_fipr(light.x, light.y, light.z, light.w, n.x, n.y, n.z, 1.0f);
    return value > light.w ? value : light.w;
}

/* Project count <= INT_MAX XYZ/normal pairs into disjoint 32-byte output.
 * Each 4-float output holds (x/y/inv_z/intensity). Returns count with p.z <= near_z.
 * Returns -1 on p.z == 0 (discard output). */
static inline int shine_project_lit(const ShineProjection *screen,
    shz_vec4_t light, const float *vertices, float *output,
    unsigned count, float near_z)
{
    if (count > (unsigned)INT_MAX)
        return -1;
    const ShineProjection view = *screen;
    int clipped = 0;
    for (; count; --count, vertices += SHINE_LIT_IN_FLOATS,
         output += SHINE_VOLUME_RECORD_FLOATS) {
        if (count > SHINE_LIT_PREFETCH_PTS)
            SHZ_PREFETCH(vertices + SHINE_LIT_PREFETCH_PTS * SHINE_LIT_IN_FLOATS);
        shz_vec3_t p = shz_xmtrx_transform_point3(shine_load3(vertices));
        if (p.z == 0)
            return -1;
        float inv = 1.0f / p.z;
        if (shine_project_p1_aligned(output) && count > 1)
            shz_dcache_alloc_line(output);
        clipped += p.z <= near_z;
        float intensity = shine_diffuse(light, vertices + SHINE_VOLUME_IN_FLOATS);
        float x = shz_fmaf(inv, shz_opaquef(p.x * view.scale_x), view.cx);
        float y = shz_fmaf(inv, shz_opaquef(p.y * view.scale_y), view.cy);
        shine_store4(output, x, y, inv, intensity);
    }
    return clipped;
}

#endif
