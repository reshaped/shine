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

// Restrict MOVCA.L to complete, aligned output lines in cacheable P1 memory.
#define SHINE_PROJECT_P1_BASE      0x80000000u
#define SHINE_PROJECT_P1_AREA_MASK 0xe0000000u

// The volume and lighting loops both look ahead 48 bytes. Lit points include normals.
enum {
    SHINE_PROJECT_CACHE_LINE   = 32u,
    SHINE_VOLUME_IN_FLOATS     = 3u,
    SHINE_VOLUME_RECORD_FLOATS = 4u,
    SHINE_VOLUME_PREFETCH_PTS  = 4u,
    SHINE_LIT_IN_FLOATS        = 6u,
    SHINE_LIT_PREFETCH_PTS     = 2u
};

// XMTRX maps model space to view space with +Z forward.
// Screen coordinates are cx + scale_x * X/Z and cy + scale_y * Y/Z.
typedef struct {
    float scale_x, scale_y, cx, cy;
} ShineProjection;

// Clipping uses view Z. The TA takes 1/Z, so nearer points have larger depth values.
typedef struct {
    float x, y, z, inverse_z;
} ShinePoint;

// Projected position scratchpad entry (16 bytes; 128 entries = 2 KiB).
// Lane order (x/y/inv_z/z) differs from ShinePoint (x/y/z/inverse_z).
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

// Project a view-space point with nonzero finite p.z. Matches the caller's
// choice of FMAC or separate multiply-add at shared edges. out->z keeps p.z.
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

// Transform via XMTRX and project when p.z > near_z and p.z != 0.
// Returns false without modifying *out otherwise.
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

// Project one volume vertex with finite positive min_z > 0. Clamps only the
// divisor to min_z; lane 3 stores true view Z. Increments *clipped if p.z <= min_z.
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

// True when p starts on a cache-line boundary inside cacheable P1 memory.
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

// Project count packed XYZ triples into disjoint 32-byte-aligned output.
// Each 4-float output holds (x/y/inv_z/true_z). Requires finite min_z > 0.
// Pairs points so the next FTRV overlaps the active reciprocal latency.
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

// Project points on either side of the eye when p.z != 0.
// Returns false without modifying *out when p.z == 0.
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

// Fold a view-space directional light into model space via XMTRX transpose.
// Returns scaled model-space direction in XYZ and ambient floor in W.
static inline shz_vec4_t shine_model_light(shz_vec3_t light, float scale,
                                          float ambient)
{
    shz_vec3_t direction = shz_xmtrx_transform_vec3_transpose(light);
    return shz_vec3_vec4(shz_vec3_scale(direction, scale), ambient);
}

// Evaluate max(ambient, dot(normal, light.xyz) + ambient) for a model normal.
// Does not normalize normal or clamp the upper intensity bound.
static inline float shine_diffuse(shz_vec4_t light, const float normal[3])
{
    shz_vec3_t n = shine_load3(normal);
    float value = shz_fipr(light.x, light.y, light.z, light.w, n.x, n.y, n.z, 1.0f);
    return value > light.w ? value : light.w;
}

// Packed XYZ to screen x/y, reciprocal depth and unit intensity. Keep
// signed depth on both sides of the eye for clipping and count z <= 1.
// The client defines the reciprocal to store at exactly zero. Input and
// output must be disjoint. A pair of points fills exactly one cache line.
static inline unsigned shine_project_unlit(const ShineProjection *screen,
    const float *vertices, float *output, unsigned count, float zero_inverse)
{
    unsigned clipped = 0;
    if (!count)
        return 0;
#ifdef __sh__
    const unsigned allocate = shine_project_p1_aligned(output);
    const float *ahead = vertices + 2;
    SHZ_PREFETCH(ahead);
    register float zero __asm__("fr1") = zero_inverse;
    register float sx __asm__("fr12") = screen->scale_x;
    register float sy __asm__("fr13") = screen->scale_y;
    register float cx __asm__("fr14") = screen->cx;
    register float cy __asm__("fr15") = screen->cy;
    // FV8 and FV4 alternate. The odd tail joins the second projection
    // without a speculative read or an allocation of a partial line.
    __asm__ volatile(
        "fldi1 fr3\n\t"
        "fldi0 fr2\n\t"
        "1: fmov.s @%[src]+, fr8\n\t"
        "fmov.s @%[src]+, fr9\n\t"
        "fmov.s @%[src]+, fr10\n\t"
        "fldi1 fr11\n\t"
        "dt %[n]\n\t"
        "bt.s 7f\n\t"
        " ftrv xmtrx, fv8\n\t"
        "fmov.s @%[src]+, fr4\n\t"
        "fmov.s @%[src]+, fr5\n\t"
        "fmov.s @%[src]+, fr6\n\t"
        "fcmp/gt fr3, fr10\n\t"
        "fldi1 fr7\n\t"
        "subc %[minus_one], %[clip]\n\t"
        "fcmp/eq fr2, fr10\n\t"
        "bt.s 8f\n\t"
        " fmov fr3, fr0\n\t"
        "fdiv fr10, fr0\n\t"
        "2: tst %[alloc], %[alloc]\n\t"
        "bt.s 3f\n\t"
        " ftrv xmtrx, fv4\n\t"
        "movca.l r0, @%[dst]\n\t"
        "3: fmul fr12, fr8\n\t"
        "fmul fr13, fr9\n\t"
        "add #16, %[dst]\n\t"
        "fmov fr14, fr10\n\t"
        "fmov fr15, fr11\n\t"
        "fmac fr0, fr8, fr10\n\t"
        "fmac fr0, fr9, fr11\n\t"
        "fmov.s fr3, @-%[dst]\n\t"
        "fmov.s fr0, @-%[dst]\n\t"
        "dt %[n]\n\t"
        "fmov.s fr11, @-%[dst]\n\t"
        "fmov.s fr10, @-%[dst]\n\t"
        "bt.s 4f\n\t"
        " add #16, %[dst]\n\t"
        "add #24, %[ahead]\n\t"
        "pref @%[ahead]\n\t"
        "4: fcmp/gt fr3, fr6\n\t"
        "add #16, %[dst]\n\t"
        "subc %[minus_one], %[clip]\n\t"
        "fcmp/eq fr2, fr6\n\t"
        "bt.s 9f\n\t"
        " fmov fr3, fr0\n\t"
        "fdiv fr6, fr0\n\t"
        "5: fmul fr12, fr4\n\t"
        "fmul fr13, fr5\n\t"
        "tst %[n], %[n]\n\t"
        "fmov fr14, fr6\n\t"
        "fmov fr15, fr7\n\t"
        "fmac fr0, fr4, fr6\n\t"
        "fmac fr0, fr5, fr7\n\t"
        "fmov.s fr3, @-%[dst]\n\t"
        "fmov.s fr0, @-%[dst]\n\t"
        "fmov.s fr7, @-%[dst]\n\t"
        "fmov.s fr6, @-%[dst]\n\t"
        "bf.s 1b\n\t"
        " add #16, %[dst]\n\t"
        "bra 6f\n\t"
        " nop\n\t"
        "7: fmov fr8, fr4\n\t"
        "fmov fr9, fr5\n\t"
        "bra 4b\n\t"
        " fmov fr10, fr6\n\t"
        "8: bra 2b\n\t"
        " fmov fr1, fr0\n\t"
        "9: bra 5b\n\t"
        " fmov fr1, fr0\n\t"
        "6:"
        : [src] "+&r"(vertices), [dst] "+&r"(output), [n] "+&r"(count),
          [clip] "+&r"(clipped), [ahead] "+&r"(ahead)
        : "f"(zero), "f"(sx), "f"(sy), "f"(cx), "f"(cy),
          [alloc] "r"(allocate), [minus_one] "r"(-1)
        : "fr0", "fr2", "fr3", "fr4", "fr5", "fr6", "fr7", "fr8", "fr9",
          "fr10", "fr11", "memory", "t");
#else
    for (; count; --count, vertices += 3, output += 4) {
        shz_vec3_t p = shz_xmtrx_transform_point3(shine_load3(vertices));
        float inv = p.z != 0.0f ? 1.0f / p.z : zero_inverse;
        clipped += !(p.z > 1.0f);
        float x = shz_fmaf(inv, shz_opaquef(p.x * screen->scale_x), screen->cx);
        float y = shz_fmaf(inv, shz_opaquef(p.y * screen->scale_y), screen->cy);
        shine_store4(output, x, y, inv, 1.0f);
    }
#endif
    return clipped;
}

// Keep the model light and the complete projection in the two untouched
// vectors. FV8 takes XYZ1 through XMTRX and FV0 evaluates the normal. Use
// the same YXWZ lane order for FIPR as SH4ZAM's scalar dot product. Neither
// path changes FPSCR, the matrix bank, or the caller's near-plane policy.
// The final input is never prefetched past the end of its allocation.
#ifdef __sh__
#define SHINE_JOINT_CONSTANTS()                                                \
    const float *ahead = vertices + 5;                                        \
    SHZ_PREFETCH(ahead);                                                       \
    register float ly __asm__("fr4") = light.y;                               \
    register float lx __asm__("fr5") = light.x;                               \
    register float ambient __asm__("fr6") = light.w;                          \
    register float lz __asm__("fr7") = light.z;                               \
    register float sx __asm__("fr12") = screen->scale_x;                      \
    register float sy __asm__("fr13") = screen->scale_y;                      \
    register float cx __asm__("fr14") = screen->cx;                           \
    register float cy __asm__("fr15") = screen->cy

#define SHINE_JOINT_INPUTS                                                     \
    "f"(ly), "f"(lx), "f"(ambient), "f"(lz),                                  \
    "f"(sx), "f"(sy), "f"(cx), "f"(cy), [minus_one] "r"(-1)
#define SHINE_JOINT_CLOBBERS                                                   \
    "fr0", "fr1", "fr2", "fr3", "fr8", "fr9", "fr10", "fr11", "memory", "t"

#define SHINE_JOINT_TRANSFORM                                                  \
    "1: fmov.s @%[src]+, fr8\n\t"                                              \
    "fmov.s @%[src]+, fr9\n\t"                                                 \
    "fmov.s @%[src]+, fr10\n\t"                                                \
    "fldi1 fr11\n\t"                                                           \
    "ftrv xmtrx, fv8\n\t"                                                      \
    "fmov.s @%[src]+, fr1\n\t"                                                 \
    "fmov.s @%[src]+, fr0\n\t"                                                 \
    "fmov.s @%[src]+, fr3\n\t"                                                 \
    "fldi1 fr2\n\t"                                                            \
    "fipr fv4, fv0\n\t"                                                        \
    "fcmp/gt fr2, fr10\n\t"                                                    \
    "fldi1 fr0\n\t"                                                            \
    "subc %[minus_one], %[clip]\n\t"

#define SHINE_JOINT_RECIPROCAL                                                 \
    "fdiv fr10, fr0\n\t"                                                       \
    "dt %[n]\n\t"                                                              \
    "bt 2f\n\t"                                                                \
    "add #24, %[ahead]\n\t"                                                    \
    "pref @%[ahead]\n\t"                                                       \
    "2: "

#define SHINE_JOINT_SCREEN                                                     \
    "fmul fr12, fr8\n\t"                                                       \
    "fmul fr13, fr9\n\t"                                                       \
    "fmov fr14, fr1\n\t"                                                       \
    "fmov fr15, fr2\n\t"                                                       \
    "fmac fr0, fr8, fr1\n\t"                                                   \
    "fmac fr0, fr9, fr2\n\t"

static inline int shine_project_lit_unit(const ShineProjection *screen,
    shz_vec4_t light, const float *vertices, float *output, unsigned count)
{
    int clipped = 0;
    if (!count)
        return 0;
    SHINE_JOINT_CONSTANTS();
    __asm__ volatile(
        SHINE_JOINT_TRANSFORM
        "fldi0 fr11\n\t"
        "fcmp/eq fr11, fr10\n\t"
        "bt 4f\n\t"
        SHINE_JOINT_RECIPROCAL
        "fcmp/gt fr6, fr3\n\t"
        "bt.s 3f\n\t"
        " add #16, %[dst]\n\t"
        "fmov fr6, fr3\n\t"
        "3: fmov.s fr3, @-%[dst]\n\t"
        SHINE_JOINT_SCREEN
        "fmov.s fr0, @-%[dst]\n\t"
        "tst %[n], %[n]\n\t"
        "fmov.s fr2, @-%[dst]\n\t"
        "fmov.s fr1, @-%[dst]\n\t"
        "bf.s 1b\n\t"
        " add #16, %[dst]\n\t"
        "bra 5f\n\t"
        " nop\n\t"
        "4: mov #-1, %[clip]\n\t"
        "5:"
        : [src] "+&r"(vertices), [dst] "+&r"(output),
          [n] "+&r"(count), [clip] "+&r"(clipped), [ahead] "+&r"(ahead)
        : SHINE_JOINT_INPUTS
        : SHINE_JOINT_CLOBBERS);
    return clipped;
}
#endif

// A cel shader splits faces at zero intensity. Retain the unclamped light
// value and view-space point so edge intersections can be projected exactly.
typedef struct {
    int32_t lit;
    float sx, sy, ooz, intensity, x, y, z;
} ShineCelPoint;

// Project XYZ/normal pairs into one 32-byte record per vertex. Return the
// number at or behind z=1. Reject these vertices before consuming sx/sy/ooz.
// Input and output are disjoint. Only full, aligned P1 records use MOVCA.
static inline unsigned shine_project_cel(const ShineProjection *screen,
    shz_vec4_t light, const float *vertices, ShineCelPoint *output, unsigned count)
{
    unsigned clipped = 0;
    if (!count)
        return 0;
#ifdef __sh__
    unsigned allocate = shine_project_p1_aligned((const float *)output);
    SHINE_JOINT_CONSTANTS();
    __asm__ volatile(
        SHINE_JOINT_TRANSFORM
        SHINE_JOINT_RECIPROCAL
        "tst %[alloc], %[alloc]\n\t"
        "bt 3f\n\t"
        "movca.l r0, @%[dst]\n\t"
        "3: add #32, %[dst]\n\t"
        "fmov.s fr10, @-%[dst]\n\t"
        "fldi0 fr11\n\t"
        "fmov.s fr9, @-%[dst]\n\t"
        "fmov.s fr8, @-%[dst]\n\t"
        "fcmp/gt fr11, fr3\n\t"
        "fmov.s fr3, @-%[dst]\n\t"
        "movt r0\n\t"
        SHINE_JOINT_SCREEN
        "fmov.s fr0, @-%[dst]\n\t"
        "tst %[n], %[n]\n\t"
        "fmov.s fr2, @-%[dst]\n\t"
        "fmov.s fr1, @-%[dst]\n\t"
        "mov.l r0, @-%[dst]\n\t"
        "bf.s 1b\n\t"
        " add #32, %[dst]"
        : [src] "+&r"(vertices), [dst] "+&r"(output),
          [n] "+&r"(count), [clip] "+&r"(clipped), [ahead] "+&r"(ahead)
        : SHINE_JOINT_INPUTS, [alloc] "r"(allocate)
        : SHINE_JOINT_CLOBBERS, "r0");
#else
    for (; count; --count, ++output, vertices += SHINE_LIT_IN_FLOATS) {
        shz_vec3_t p = shz_xmtrx_transform_point3(shine_load3(vertices));
        float f = shz_fipr(light.x, light.y, light.z, light.w,
                           vertices[3], vertices[4], vertices[5], 1.0f);
        ShinePoint projected;
        shine_screen_point(screen, p, true, &projected);
        output->lit = f > 0;
        output->sx = projected.x;
        output->sy = projected.y;
        output->ooz = projected.inverse_z;
        output->intensity = f;
        output->x = p.x;
        output->y = p.y;
        output->z = p.z;
        clipped += !(p.z > 1.0f);
    }
#endif
    return clipped;
}

// One cache line per glossy point. The last pair keeps the transformed
// normal for reflection mapping. Packed color streams alias the two
// intensity words, never the screen coordinates.
typedef struct {
    float z, x, y, ooz;
    union { float inten; uint32_t diff_argb; };
    union { float spec; uint32_t spec_argb; };
    float nx, ny;
} ShineGlossPoint;

// Transform XYZ + normal records with the current XMTRX. Preserve the
// view-space dot product and its signed seventeenth power for two-sided
// shading. Return the number of vertices at or behind z = 1. The caller
// selects the inverse depth for z = 0. Input and output must be disjoint.
static inline unsigned shine_project_gloss(const ShineProjection *screen,
    shz_vec3_t direction, const float *vertices, ShineGlossPoint *output,
    unsigned count, float zero_inverse)
{
    unsigned clipped = 0;
    if (!count)
        return 0;
#ifdef __sh__
    shz_vec4_t light = shz_vec4_init(direction.x, direction.y, direction.z, 0.0f);
    unsigned allocate = shine_project_p1_aligned((const float *)output);
    SHINE_JOINT_CONSTANTS();
    __asm__ volatile(
        // FV8 = XMTRX * position, FV0 = XMTRX * normal.
        "1: fmov.s @%[src]+, fr8\n\t"
        "fmov.s @%[src]+, fr9\n\t"
        "fmov.s @%[src]+, fr10\n\t"
        "fldi1 fr11\n\t"
        "ftrv xmtrx, fv8\n\t"
        "fmov.s @%[src]+, fr0\n\t"
        "fmov.s @%[src]+, fr1\n\t"
        "fmov.s @%[src]+, fr2\n\t"
        "fldi0 fr3\n\t"
        "ftrv xmtrx, fv0\n\t"
        "tst %[alloc], %[alloc]\n\t"
        "bt 2f\n\t"
        "movca.l r0, @%[dst]\n\t"
        "2: add #32, %[dst]\n\t"
        "fmov.s fr1, @-%[dst]\n\t"
        "fmov.s fr0, @-%[dst]\n\t"
        // SH4ZAM dot product order Y, X, zero, Z.
        "fmov fr2, fr3\n\t"
        "fmov fr0, fr2\n\t"
        "fmov fr1, fr0\n\t"
        "fmov fr2, fr1\n\t"
        "fldi0 fr2\n\t"
        "fcmp/eq fr2, fr10\n\t"
        "fipr fv4, fv0\n\t"
        "bt.s 5f\n\t"
        " fldi1 fr0\n\t"
        "fdiv fr10, fr0\n\t"
        "3: dt %[n]\n\t"
        "bt 4f\n\t"
        "add #24, %[ahead]\n\t"
        "pref @%[ahead]\n\t"
        // Interleave the x^17 dependency chain with projection.
        "4: fmov fr3, fr11\n\t"
        "fmul fr11, fr11\n\t"
        "fmul fr12, fr8\n\t"
        "fmul fr13, fr9\n\t"
        "fmov fr14, fr1\n\t"
        "fmul fr11, fr11\n\t"
        "fldi1 fr2\n\t"
        "fcmp/gt fr2, fr10\n\t"
        "subc %[minus_one], %[clip]\n\t"
        "fmul fr11, fr11\n\t"
        "fmov fr15, fr2\n\t"
        "fmac fr0, fr8, fr1\n\t"
        "tst %[n], %[n]\n\t"
        "fmul fr11, fr11\n\t"
        "fmac fr0, fr9, fr2\n\t"
        "fmul fr3, fr11\n\t"
        "fmov.s fr11, @-%[dst]\n\t"
        "fmov.s fr3, @-%[dst]\n\t"
        "fmov.s fr0, @-%[dst]\n\t"
        "fmov.s fr2, @-%[dst]\n\t"
        "fmov.s fr1, @-%[dst]\n\t"
        "fmov.s fr10, @-%[dst]\n\t"
        "bf.s 1b\n\t"
        " add #32, %[dst]\n\t"
        "bra 6f\n\t"
        " nop\n\t"
        "5: lds %[zero], fpul\n\t"
        "bra 3b\n\t"
        " fsts fpul, fr0\n\t"
        "6:"
        : [src] "+&r"(vertices), [dst] "+&r"(output),
          [n] "+&r"(count), [clip] "+&r"(clipped), [ahead] "+&r"(ahead)
        : SHINE_JOINT_INPUTS, [alloc] "r"(allocate),
          [zero] "r"(SHZ_CONVERT(uint32_t, zero_inverse))
        : SHINE_JOINT_CLOBBERS, "r0", "fpul");
#else
    for (; count; --count, vertices += SHINE_LIT_IN_FLOATS, ++output) {
        shz_vec3_t p = shz_xmtrx_transform_point3(shine_load3(vertices));
        shz_vec3_t n = shz_xmtrx_transform_vec3(shine_load3(vertices + 3));
        float inv = p.z == 0.0f ? zero_inverse : 1.0f / p.z;
        output->z = p.z;
        output->x = shz_fmaf(inv, shz_opaquef(p.x * screen->scale_x), screen->cx);
        output->y = shz_fmaf(inv, shz_opaquef(p.y * screen->scale_y), screen->cy);
        output->ooz = inv;
        float intensity = shz_vec3_dot(n, direction);
        float spec = intensity * intensity;
        spec *= spec;
        spec *= spec;
        spec *= spec;
        output->inten = intensity;
        output->spec = spec * intensity;
        output->nx = n.x;
        output->ny = n.y;
        clipped += !(p.z > 1.0f);
    }
#endif
    return clipped;
}

#ifdef __sh__
#undef SHINE_JOINT_CONSTANTS
#undef SHINE_JOINT_INPUTS
#undef SHINE_JOINT_CLOBBERS
#undef SHINE_JOINT_TRANSFORM
#undef SHINE_JOINT_RECIPROCAL
#undef SHINE_JOINT_SCREEN
#endif

// Project count <= INT_MAX XYZ/normal pairs into disjoint 32-byte output.
// Each 4-float output holds (x/y/inv_z/intensity). Returns count with p.z <= near_z.
// Returns -1 on p.z == 0 (discard output).
static inline int shine_project_lit(const ShineProjection *screen,
    shz_vec4_t light, const float *vertices, float *output,
    unsigned count, float near_z)
{
    if (count > (unsigned)INT_MAX)
        return -1;
#ifdef __sh__
    if (near_z == 1.0f)
        return shine_project_lit_unit(screen, light, vertices, output, count);
#endif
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
