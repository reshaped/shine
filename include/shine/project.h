#ifndef SHINE_PROJECT_H
#define SHINE_PROJECT_H

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sh4zam/shz_scalar.h>
#include <sh4zam/shz_mem.h>
#include <sh4zam/shz_xmtrx.h>
#include <shine/floats.h>
#include <shine/transfer.h>

// Cached memory seen through P1, where MOVCA.L can claim a line that will be
// wholly written.
#define SHINE_PROJECT_P1_BASE      0x80000000u
#define SHINE_PROJECT_P1_AREA_MASK 0xe0000000u

// Floats in a point and in its result, and the points to prefetch ahead: 48
// bytes in both loops.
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

// A ShinePoint with z and 1/z swapped, so that x, y and 1/z copy into a packet
// together.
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

// Project a view-space point with nonzero finite p.z. use_fmac must match the
// loop that projected the neighbors, or shared edges crack.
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

// Match SH-4 fcmp/eq and fcmp/gt on host builds where -ffast-math assumes
// finite floats (e.g. x86 ucomiss+je treats NaN as == 0, or inverts !(z > n)).
#ifndef __sh__
static inline uint32_t shine_project_f32_bits(float v)
{
    uint32_t bits;
#if defined(__GNUC__) || defined(__clang__)
    __builtin_memcpy(&bits, &v, sizeof(bits));
    __asm__("" : "+r"(bits));
#else
    memcpy(&bits, &v, sizeof(bits));
#endif
    return bits;
}

static inline bool shine_project_is_zero(float z)
{
    return (shine_project_f32_bits(z) & 0x7fffffffu) == 0u;
}

static inline bool shine_project_not_gt(float z, float near_z)
{
    if ((shine_project_f32_bits(z) & 0x7fffffffu) > 0x7f800000u ||
        (shine_project_f32_bits(near_z) & 0x7fffffffu) > 0x7f800000u)
        return true;
    return !(z > near_z);
}
#else
static inline bool shine_project_is_zero(float z)
{
    return z == 0.0f;
}

static inline bool shine_project_not_gt(float z, float near_z)
{
    return !(z > near_z);
}
#endif

// Project one point, dividing by at least min_z > 0. output is x, y, 1/divisor
// and the true view Z. Adds one to *clipped if that Z is min_z or less.
SHZ_FORCE_INLINE void shine_volume_point(const ShineProjection *screen,
    const float *vertices, float *output, float min_z, unsigned *clipped)
{
    shz_vec3_t p = shz_xmtrx_transform_point3(shine_load3(vertices));
    float divisor;
    if (SHZ_LIKELY(!shine_project_not_gt(p.z, min_z))) {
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

// shine_volume_point for count packed points. Returns how many it clipped.
// Align output to 32 bytes, apart from vertices. Points go in pairs, so that
// one transforms while the other's division runs.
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
        if (SHZ_UNLIKELY(shine_project_not_gt(d0, min_z))) {
            d0 = min_z;
            ++clipped;
        }
        float inv0 = 1.0f / d0;
        if (SHZ_LIKELY(alloc_lines))
            shz_dcache_alloc_line(output);
        shz_vec3_t p1 = shz_xmtrx_transform_point3(
            shine_load3(vertices + SHINE_VOLUME_IN_FLOATS));
        float d1 = p1.z;
        if (SHZ_UNLIKELY(shine_project_not_gt(d1, min_z))) {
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

// Turn a view-space light into model space with XMTRX's transpose. Returns the
// scaled direction, and ambient in w, for shine_diffuse.
static inline shz_vec4_t shine_model_light(shz_vec3_t light, float scale,
                                          float ambient)
{
    shz_vec3_t direction = shz_xmtrx_transform_vec3_transpose(light);
    return shz_vec3_vec4(shz_vec3_scale(direction, scale), ambient);
}

// ambient + max(0, normal . light). It can exceed 1.
static inline float shine_diffuse(shz_vec4_t light, const float normal[3])
{
    shz_vec3_t n = shine_load3(normal);
    float value = shz_fipr(light.x, light.y, light.z, light.w, n.x, n.y, n.z, 1.0f);
    return value > light.w ? value : light.w;
}

// Project count packed points to x, y, 1/z and an intensity of 1. Returns how
// many have z <= 1. 1/z stays negative behind the eye, and is zero_inverse at
// z == 0. Input and output must be disjoint.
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
    // FV8 and FV4 take turns. An odd last point uses the second one's code.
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
        float inv = !shine_project_is_zero(p.z) ? 1.0f / p.z : zero_inverse;
        clipped += shine_project_not_gt(p.z, 1.0f);
        float x = shz_fmaf(inv, shz_opaquef(p.x * screen->scale_x), screen->cx);
        float y = shz_fmaf(inv, shz_opaquef(p.y * screen->scale_y), screen->cy);
        shine_store4(output, x, y, inv, 1.0f);
    }
#endif
    return clipped;
}

// FV4 holds the light and FV12 the projection. FV8 transforms the point and
// FV0 lights the normal, in the order Y, X, W, Z of SH4ZAM's dot product. The
// last input is never prefetched past the end of its array.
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

// A cel shader splits faces at zero intensity. Keep the unclamped light and
// the view-space point, to find where an edge crosses zero.
typedef struct {
    int32_t lit;
    float sx, sy, ooz, intensity, x, y, z;
} ShineCelPoint;

// Project XYZ/normal pairs into one 32-byte record per vertex. Return the
// number at or behind z=1, whose sx, sy and ooz mean nothing. Input and output
// are disjoint. Only full, aligned P1 records use MOVCA.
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
        clipped += shine_project_not_gt(p.z, 1.0f);
    }
#endif
    return clipped;
}

// One cache line per glossy point. nx and ny are the view-space normal, for a
// reflection map. A packed-color list uses diff_argb and spec_argb.
typedef struct {
    float z, x, y, ooz;
    union { float inten; uint32_t diff_argb; };
    union { float spec; uint32_t spec_argb; };
    float nx, ny;
} ShineGlossPoint;

// Transform XYZ + normal records with the current XMTRX. inten is the
// unclamped view-space normal . direction, and spec its 17th power, sign kept.
// Returns how many vertices have z <= 1. ooz is zero_inverse at z == 0. Input
// and output must be disjoint.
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
        // Reorder the normal to Y, X, 0, Z, as SH4ZAM's dot product has it.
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
        float inv = shine_project_is_zero(p.z) ? zero_inverse : 1.0f / p.z;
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
        clipped += shine_project_not_gt(p.z, 1.0f);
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

// Project count <= INT_MAX XYZ/normal pairs into disjoint output.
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
        if (shine_project_is_zero(p.z))
            return -1;
        float inv = 1.0f / p.z;
        if (shine_project_p1_aligned(output) && count > 1)
            shz_dcache_alloc_line(output);
        clipped += shine_project_not_gt(p.z, near_z);
        float intensity = shine_diffuse(light, vertices + SHINE_VOLUME_IN_FLOATS);
        float x = shz_fmaf(inv, shz_opaquef(p.x * view.scale_x), view.cx);
        float y = shz_fmaf(inv, shz_opaquef(p.y * view.scale_y), view.cy);
        shine_store4(output, x, y, inv, intensity);
    }
    return clipped;
}

#endif
