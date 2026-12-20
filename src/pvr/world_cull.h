#ifndef SHINE_WORLD_CULL_H
#define SHINE_WORLD_CULL_H

#include <shine/world.h>

// Plane indices also select bits in the active mask. The five-plane
// assembly path expects near first, followed by the two opposing pairs.
enum {
    WORLD_PLANE_NEAR       = 0u,
    WORLD_PLANE_LEFT       = 1u,
    WORLD_PLANE_RIGHT      = 2u,
    WORLD_PLANE_TOP        = 3u,
    WORLD_PLANE_BOTTOM     = 4u,
    WORLD_PLANE_FAR        = 5u,
    WORLD_PLANE_BIT_NEAR   = 1u << WORLD_PLANE_NEAR,
    WORLD_PLANE_MASK_SIDES = (1u << WORLD_PLANE_LEFT) | (1u << WORLD_PLANE_RIGHT) |
                             (1u << WORLD_PLANE_TOP)  | (1u << WORLD_PLANE_BOTTOM),
    WORLD_PLANE_MASK_BASE  = WORLD_PLANE_BIT_NEAR | WORLD_PLANE_MASK_SIDES,
    WORLD_PLANE_MASK_ALL   = WORLD_PLANE_MASK_BASE | (1u << WORLD_PLANE_FAR)
};

// The low four bits identify outside edges. Separate depth bits let
// a strip-wide AND distinguish all-front, all-behind and mixed strips.
enum {
    WORLD_BEHIND = 16,
    WORLD_FRONT = 1 << 9
};

// Rotate the four comparison results into the low bits, preserving FRONT.
static inline unsigned world_front_code(float x, float y, float w, float h)
{
#ifdef __sh__
    unsigned bits = WORLD_FRONT >> 4;
    __asm__(
        "fcmp/gt %[h], %[y]\n\t"
        "rotcl %[bits]\n\t"
        "fcmp/gt %[y], %[zero]\n\t"
        "rotcl %[bits]\n\t"
        "fcmp/gt %[w], %[x]\n\t"
        "rotcl %[bits]\n\t"
        "fcmp/gt %[x], %[zero]\n\t"
        "rotcl %[bits]"
        : [bits] "+r"(bits)
        : [x] "f"(x), [y] "f"(y), [w] "f"(w), [h] "f"(h), [zero] "f"(0.0f)
        : "t");
    return bits;
#else
    return WORLD_FRONT | (x < 0) | ((x > w) << 1) | ((y < 0) << 2) | ((y > h) << 3);
#endif
}

static inline unsigned world_cut_code(float l, float r, float t, float b, float k)
{
#ifdef __sh__
    unsigned bits;
    __asm__(
        "fcmp/gt %[b], %[k]\n\t"
        "movt %[bits]\n\t"
        "fcmp/gt %[t], %[k]\n\t"
        "rotcl %[bits]\n\t"
        "fcmp/gt %[r], %[k]\n\t"
        "rotcl %[bits]\n\t"
        "fcmp/gt %[l], %[k]\n\t"
        "rotcl %[bits]"
        : [bits] "=r"(bits)
        : [l] "f"(l), [r] "f"(r), [t] "f"(t), [b] "f"(b), [k] "f"(k)
        : "t");
    return bits;
#else
    return (l < k) | ((r < k) << 1) | ((t < k) << 2) | ((b < k) << 3);
#endif
}

// The loader checks four-byte alignment of the base, corner offset
// and stride in all layouts. Give the compiler the same guarantee here
// so a flag read maps to one load, including under -ffreestanding.
static inline unsigned world_position_offset(const uint8_t *raw)
{
    uint16_t flags;
    __builtin_memcpy(&flags, __builtin_assume_aligned(raw, 4), sizeof flags);
    return flags & SHINE_CORNER_POS_MASK;
}

static inline uint32_t world_corner_word(const uint8_t *raw)
{
    uint32_t word;
    __builtin_memcpy(&word, __builtin_assume_aligned(raw, 4), sizeof word);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    word = (word << 16) | (word >> 16);
#endif
    return word;
}

static inline unsigned world_strip_code(const uint32_t *codes, const uint8_t *data)
{
    return codes[world_position_offset(data) >> SHINE_CORNER_POS_SHIFT];
}

// The loader checks a minimum length of three and a final EOL. On SH-4
// use the baked offset divided by four as the byte offset of a code.
// TST owns T across AND, SHLR2 and the load. AND the previous corner
// while testing the current one, then consume the last after the loop.
static inline __attribute__((always_inline)) const uint8_t *
world_scan_strip(const uint8_t *data, unsigned stride, uint32_t eol,
                 const uint32_t *codes, unsigned *count, unsigned *result)
{
#ifdef __sh__
    unsigned n, common, next;
    __asm__(
        "mov.l @%[src], r0\n\t"
        "add %[step], %[src]\n\t"
        "and %[mask], r0\n\t"
        "shlr2 r0\n\t"
        "mov.l @(r0,%[codes]), %[all]\n\t"
        "mov.l @%[src], r0\n\t"
        "add %[step], %[src]\n\t"
        "and %[mask], r0\n\t"
        "shlr2 r0\n\t"
        "mov.l @(r0,%[codes]), %[next]\n\t"
        "mov #2, %[n]\n\t"
        "1: mov.l @%[src], r0\n\t"
        "add %[step], %[src]\n\t"
        "tst %[eol], r0\n\t"
        "and %[next], %[all]\n\t"
        "and %[mask], r0\n\t"
        "shlr2 r0\n\t"
        "mov.l @(r0,%[codes]), %[next]\n\t"
        "bt.s 1b\n\t"
        " add #1, %[n]\n\t"
        "and %[next], %[all]"
        : [src] "+&r"(data), [all] "=&r"(common), [next] "=&r"(next), [n] "=&r"(n)
        : [codes] "r"(codes), [step] "r"(stride), [eol] "r"(eol),
          [mask] "r"(SHINE_CORNER_POS_MASK)
        : "r0", "t", "memory");
#else
    unsigned common = world_strip_code(codes, data) &
                      world_strip_code(codes, data + stride);
    data += 2 * stride;
    unsigned n = 2;
    uint32_t word;
    do {
        // All three little-endian layouts carry both position and EOL
        // in the first aligned word. A common BEHIND bit also rejects
        // a strip with no corners in front of the near plane.
        word = world_corner_word(data);
        common &= codes[(word & SHINE_CORNER_POS_MASK) >>
                        SHINE_CORNER_POS_SHIFT];
        ++n;
        data += stride;
    } while (!(word & eol));
#endif
    *count = n;
    *result = common;
    return data;
}

// The assembly returns these numeric values directly. INSIDE and WHOLE
// both permit whole strips. Only INSIDE certifies every side plane.
typedef enum {
    WORLD_VIS_OUTSIDE = 0,
    WORLD_VIS_NEAR    = 1,
    WORLD_VIS_FRONT   = 2,
    WORLD_VIS_INSIDE  = 3,
    WORLD_VIS_WHOLE   = 4 // front with center in view, no edge work required
} WorldFrustumClass;

// pz is the box center's view depth. min_z bounds the front of a retained
// box for path selection. Near crossings use the clip depth instead.
typedef struct {
    WorldFrustumClass vis;
    float pz;
    float min_z;
} FrustumHit;

// Dotting the half-extents with the absolute plane normal gives the
// box radius along that normal. Keep the rounding margins in sync with
// world_cull_extents so grazing boxes take the checked projection path.
static inline FrustumHit world_cull_bounds(shz_vec3_t p, shz_vec3_t e,
                                            const float planes[5][4])
{
    shz_vec3_t a0 = shine_load3(planes[WORLD_PLANE_NEAR]);
    float s0 = p.z - planes[WORLD_PLANE_NEAR][3];
    float r0 = shz_vec3_dot(e, a0);
    if (s0 + r0 < -(1e-3f + r0 * 0x1p-16f))
        return (FrustumHit){WORLD_VIS_OUTSIDE, p.z, 0.0f};

    shz_vec2_t r12 = shz_vec3_dot2(e,
                                   shine_load3(planes[WORLD_PLANE_LEFT]),
                                   shine_load3(planes[WORLD_PLANE_RIGHT]));
    float s1 = shz_fmaf(planes[WORLD_PLANE_LEFT][3], p.z, p.x);
    float s2 = shz_fmaf(planes[WORLD_PLANE_RIGHT][3], p.z, -p.x);
    if (s1 + r12.x < -(1e-3f + r12.x * 0x1p-16f) ||
        s2 + r12.y < -(1e-3f + r12.y * 0x1p-16f))
        return (FrustumHit){WORLD_VIS_OUTSIDE, p.z, 0.0f};

    shz_vec2_t r34 = shz_vec3_dot2(e,
                                   shine_load3(planes[WORLD_PLANE_TOP]),
                                   shine_load3(planes[WORLD_PLANE_BOTTOM]));
    float s3 = shz_fmaf(planes[WORLD_PLANE_TOP][3], p.z, p.y);
    float s4 = shz_fmaf(planes[WORLD_PLANE_BOTTOM][3], p.z, -p.y);
    if (s3 + r34.x < -(1e-3f + r34.x * 0x1p-16f) ||
        s4 + r34.y < -(1e-3f + r34.y * 0x1p-16f))
        return (FrustumHit){WORLD_VIS_OUTSIDE, p.z, 0.0f};

    // Check boxes grazing near_z so FTRV rounding cannot exceed 1 / near_z.
    float clear_z = s0 - r0;
    if (clear_z < 4e-3f + r0 * 0x1p-16f)
        return (FrustumHit){WORLD_VIS_NEAR, p.z, planes[WORLD_PLANE_NEAR][3]};

    WorldFrustumClass vis = (s1 >= r12.x && s2 >= r12.y &&
                             s3 >= r34.x && s4 >= r34.y)
        ? WORLD_VIS_INSIDE
        : WORLD_VIS_FRONT;
    return (FrustumHit){vis, p.z, planes[WORLD_PLANE_NEAR][3] + clear_z};
}

#ifdef __sh__
// Keep the scaled center in FR3/FR1/FR0. FV4 holds half-extents in
// SH4ZAM's Y/X/0/Z order. Load each normal in that order for FIPR.
// The spare input lane lets the side slope travel with the normal.
// A crossing sets partial. The reject margin includes 16 ppm of the projected radius.
#define WORLD_SIDE(coord, negate)                                              \
    "fmov.s @%[p]+, fr9\n\t"                                                   \
    "fmov.s @%[p]+, fr8\n\t"                                                   \
    "fmov.s @%[p]+, fr11\n\t"                                                  \
    "fmov.s @%[p]+, fr15\n\t"                                                  \
    "fipr fv4, fv8\n\t"                                                         \
    "fmov " #coord ", fr2\n\t"                                                  \
    negate                                                                    \
    "fmac fr0, fr15, fr2\n\t"                                                  \
    "fmov fr11, fr9\n\t"                                                       \
    "fmul fr13, fr9\n\t"                                                       \
    "fcmp/gt fr2, fr11\n\t"                                                    \
    "movt %[side]\n\t"                                                         \
    "fadd fr11, fr2\n\t"                                                       \
    "fadd fr12, fr9\n\t"                                                       \
    "or %[side], %[partial]\n\t"                                               \
    "fneg fr9\n\t"                                                             \
    "fcmp/gt fr2, fr9\n\t"                                                     \
    "bt 9f\n\t"

static inline __attribute__((always_inline)) FrustumHit
world_cull_extents(const ShineWorldBlock *b, const float planes[6][4])
{
    _Static_assert(offsetof(ShineWorldBlock, axis) == 40 &&
                   offsetof(ShineWorldBlock, high) == 12, "SHNW bounds");
    static const float constants[4] = {0.5f, 1e-3f, 0x1p-16f, 4e-3f};
    const float *k = constants;
    const float *p = &planes[0][0];
    const void *src = b;
    unsigned vis, side, near_hit;
    // For a modest front block we send every corner even on a side
    // crossing. A center inside all four sides proves no side can reject
    // it. Keep exact classification for wall and close ground candidates.
    unsigned partial = b->corner_mode >> 16;
    register float z __asm__("fr0");
    register float min_z __asm__("fr14");
    __asm__ volatile(
        "fmov.s @%[src]+, fr0\n\t"
        "fmov.s @%[src]+, fr1\n\t"
        "fmov.s @%[src]+, fr2\n\t"
        "fmov.s @%[src]+, fr8\n\t"
        "fmov.s @%[src]+, fr9\n\t"
        "fmov.s @%[src]+, fr11\n\t"
        "fmov.s @%[k]+, fr15\n\t"
        "fadd fr8, fr0\n\t"
        "fadd fr9, fr1\n\t"
        "fadd fr11, fr2\n\t"
        "add #16, %[src]\n\t"
        "fmul fr15, fr0\n\t"
        "fmul fr15, fr1\n\t"
        "fmul fr15, fr2\n\t"
        "fldi1 fr3\n\t"
        "ftrv xmtrx, fv0\n\t"
        "fmov.s @%[src]+, fr5\n\t"
        "fmov.s @%[src]+, fr4\n\t"
        "fmov.s @%[src], fr7\n\t"
        "fldi0 fr6\n\t"
        "fmov.s @%[p]+, fr9\n\t"
        "fmov.s @%[p]+, fr8\n\t"
        "fmov.s @%[p]+, fr11\n\t"
        "fldi0 fr10\n\t"
        "fipr fv4, fv8\n\t"
        "fmov.s @%[p]+, fr15\n\t" // Near Z.
        "fmov fr0, fr3\n\t"
        "fmov fr2, fr0\n\t"
        "fmov.s @%[k]+, fr12\n\t"
        "fmov.s @%[k]+, fr13\n\t"
        "fsub fr15, fr2\n\t"
        "fmov fr11, fr9\n\t"
        "fmul fr13, fr9\n\t"
        "fmov fr2, fr14\n\t"
        "fadd fr11, fr2\n\t"
        "fsub fr11, fr14\n\t"
        "fmov.s @%[k], fr8\n\t"
        "fadd fr9, fr8\n\t"
        "fadd fr12, fr9\n\t"
        "mov #0, %[vis]\n\t"
        "fneg fr9\n\t"
        "fcmp/gt fr2, fr9\n\t"
        "bt 9f\n\t"
        "fcmp/gt fr14, fr8\n\t"
        "movt %[near]\n\t"
        "bt.s 1f\n\t"
        " fadd fr15, fr14\n\t"
        "tst %[partial], %[partial]\n\t"
        "bt.s 2f\n\t"
        " mov %[p], %[side]\n\t"
        "add #64, %[side]\n\t"
        "fmov.s @%[side]+, fr8\n\t"
        "dt %[partial]\n\t"
        "fmov.s @%[side]+, fr9\n\t"
        "bt 3f\n\t"
        "add #4, %[side]\n\t"
        "3: fmov.s @%[side], fr15\n\t"
        "fmul fr0, fr8\n\t"
        "fmul fr0, fr9\n\t"
        "fcmp/gt fr15, fr14\n\t"
        "bf.s 2f\n\t"
        " fmov fr3, fr2\n\t"
        "fabs fr2\n\t"
        "fcmp/gt fr2, fr8\n\t"
        "bf.s 2f\n\t"
        " fmov fr1, fr2\n\t"
        "fabs fr2\n\t"
        "fcmp/gt fr2, fr9\n\t"
        "bf 2f\n\t"
        "bra 9f\n\t"
        " mov #4, %[vis]\n\t"
        "1: fmov fr15, fr14\n\t"
        "2: mov #0, %[partial]\n\t"
        WORLD_SIDE(fr3, "")
        WORLD_SIDE(fr3, "fneg fr2\n\t")
        WORLD_SIDE(fr1, "")
        WORLD_SIDE(fr1, "fneg fr2\n\t")
        "tst %[near], %[near]\n\t"
        "bf.s 9f\n\t"
        " mov #1, %[vis]\n\t"
        "mov #3, %[vis]\n\t"
        "sub %[partial], %[vis]\n\t"
        "9:"
        : [src] "+&r"(src), [p] "+&r"(p), [k] "+&r"(k), [vis] "=&r"(vis),
          [side] "=&r"(side), [partial] "+&r"(partial), [near] "=&r"(near_hit),
          "=f"(z), "=f"(min_z)
        :
        : "fr1", "fr2", "fr3", "fr4", "fr5", "fr6", "fr7", "fr8", "fr9",
          "fr10", "fr11", "fr12", "fr13", "fr15", "memory", "t");
    return (FrustumHit){(WorldFrustumClass)vis, z, vis ? min_z : 0.0f};
}
#undef WORLD_SIDE
#endif
#endif
