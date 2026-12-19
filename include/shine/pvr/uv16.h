#ifndef SHINE_PVR_UV16_H
#define SHINE_PVR_UV16_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* PowerVR2 CLX2 16-bit UV encoding (top 16 bits of IEEE binary32).
 * Requires float and uint32_t to share standard 32-bit binary32 layout. */
#ifdef __cplusplus
static_assert(sizeof(float) == sizeof(uint32_t), "UV16 requires 32-bit float");
#else
_Static_assert(sizeof(float) == sizeof(uint32_t), "UV16 requires 32-bit float");
#endif

/* Both PCW and ISP must set their UV16 flag for hardware decoding. */
#define SHINE_PCW_UV16 (UINT32_C(1) << 0)
#define SHINE_ISP_UV16 (UINT32_C(1) << 22)

enum {
    SHINE_UV16_EXP_MASK      = 0x7f800000u,
    SHINE_UV16_MANT_MASK     = 0x007fffffu,
    SHINE_UV16_LOW_MASK      = 0x0000ffffu,
    SHINE_UV16_HIGH_MASK     = 0xffff0000u,
    SHINE_UV16_ROUND_BIAS    = SHINE_UV16_LOW_MASK >> 1,
    SHINE_UV16_RETAINED_MANT = 0x007fu,
    SHINE_UV16_QNAN_BIT      = 0x0040u
};

/* The freestanding target disables ordinary memcpy recognition. These
 * bit copies must not call a library for each clipped texture coordinate. */
#if defined(__GNUC__) || defined(__clang__)
#define SHINE_UV_COPY __builtin_memcpy
#else
#define SHINE_UV_COPY memcpy
#endif

static inline uint32_t shine_f32_bits(float v)
{
    uint32_t bits;
    SHINE_UV_COPY(&bits, &v, sizeof(bits));
    return bits;
}

static inline float shine_bits_f32(uint32_t bits)
{
    float v;
    SHINE_UV_COPY(&v, &bits, sizeof(v));
    return v;
}

#undef SHINE_UV_COPY

/* Encode one binary32 coordinate to its top 16 bits (nearest, ties to even).
 * Preserves infinities and ensures NaNs keep a nonzero mantissa bit. */
static inline uint16_t shine_uv16_half(float v)
{
    uint32_t b = shine_f32_bits(v);
    if ((b & SHINE_UV16_EXP_MASK) == SHINE_UV16_EXP_MASK) {
        uint32_t hi = b >> 16;
        if ((b & SHINE_UV16_MANT_MASK) != 0u && (hi & SHINE_UV16_RETAINED_MANT) == 0u)
            hi |= SHINE_UV16_QNAN_BIT;
        return (uint16_t)hi;
    }
    uint32_t rounded = b + SHINE_UV16_ROUND_BIAS + ((b >> 16) & 1u);
    return (uint16_t)(rounded >> 16);
}

/* Pack U in bits 31..16 and V in bits 15..0 for TA UV16 vertex words. */
static inline uint32_t shine_uv16_pack(float u, float v)
{
    return ((uint32_t)shine_uv16_half(u) << 16) | (uint32_t)shine_uv16_half(v);
}

/* Unpack U and V with zero-filled low bits into distinct non-null outputs. */
static inline void shine_uv16_unpack(uint32_t packed, float *u, float *v)
{
    *u = shine_bits_f32(packed & SHINE_UV16_HIGH_MASK);
    *v = shine_bits_f32(packed << 16);
}

/* True when truncating both coordinates to the upper 16 bits is exact. */
static inline bool shine_uv16_lossless(float u, float v)
{
    return ((shine_f32_bits(u) | shine_f32_bits(v)) & SHINE_UV16_LOW_MASK) == 0u;
}

#ifdef __cplusplus
}
#endif
#endif
