#ifndef SHINE_TRANSFER_H
#define SHINE_TRANSFER_H

#include <stdint.h>
#include <sh4zam/shz_vector.h>

/* An index consumes one signed halfword. The output cursor is also the
 * next input, so the SH-4 can advance it in the same instruction. */
SHZ_FORCE_INLINE int shine_next_index(int16_t **cursor)
{
#if SHZ_BACKEND == SHZ_SH4
    int index;
    int16_t *p = *cursor;
    __asm__("mov.w @%1+,%0"
            : "=&r"(index), "+r"(p)
            : "m"(**cursor));
    *cursor = p;
    return index;
#else
    return *(*cursor)++;
#endif
}

/* Consecutive floats, four-byte aligned. The SH-4 has post-increment
 * loads and pre-decrement stores for individual FPU registers. Use those
 * directly so packed vertices need no alignment padding or FPSCR changes. */
SHZ_FORCE_INLINE shz_vec2_t shine_load2(const void *p)
{
    shz_vec2_t v;
#if SHZ_BACKEND == SHZ_SH4
    __asm__("fmov.s @%2+,%0\n\t"
            "fmov.s @%2,%1"
            : "=f"(v.x), "=f"(v.y), "+r"(p)
            : "m"(*(const unsigned char (*)[8])p));
#else
    __builtin_memcpy(&v, p, 8);
#endif
    return v;
}

SHZ_FORCE_INLINE shz_vec3_t shine_load3(const void *p)
{
    shz_vec3_t v;
#if SHZ_BACKEND == SHZ_SH4
    __asm__("fmov.s @%3+,%0\n\t"
            "fmov.s @%3+,%1\n\t"
            "fmov.s @%3,%2"
            : "=f"(v.x), "=f"(v.y), "=f"(v.z), "+r"(p)
            : "m"(*(const unsigned char (*)[12])p));
#else
    __builtin_memcpy(&v, p, 12);
#endif
    return v;
}

SHZ_FORCE_INLINE shz_vec4_t shine_load4(const void *p)
{
    shz_vec4_t v;
#if SHZ_BACKEND == SHZ_SH4
    __asm__("fmov.s @%4+,%0\n\t"
            "fmov.s @%4+,%1\n\t"
            "fmov.s @%4+,%2\n\t"
            "fmov.s @%4,%3"
            : "=f"(v.x), "=f"(v.y), "=f"(v.z), "=f"(v.w), "+r"(p)
            : "m"(*(const unsigned char (*)[16])p));
#else
    __builtin_memcpy(&v, p, 16);
#endif
    return v;
}

SHZ_FORCE_INLINE void shine_store2(void *p, float x, float y)
{
#if SHZ_BACKEND == SHZ_SH4
    unsigned char *end = (unsigned char *)p + 8;
    __asm__("fmov.s %3,@-%0\n\t"
            "fmov.s %2,@-%0"
            : "+r"(end), "=m"(*(unsigned char (*)[8])p)
            : "f"(x), "f"(y));
#else
    float v[2] = {x, y};
    __builtin_memcpy(p, v, sizeof v);
#endif
}

SHZ_FORCE_INLINE void shine_store3(void *p, float x, float y, float z)
{
#if SHZ_BACKEND == SHZ_SH4
    unsigned char *end = (unsigned char *)p + 12;
    __asm__("fmov.s %4,@-%0\n\t"
            "fmov.s %3,@-%0\n\t"
            "fmov.s %2,@-%0"
            : "+r"(end), "=m"(*(unsigned char (*)[12])p)
            : "f"(x), "f"(y), "f"(z));
#else
    float v[3] = {x, y, z};
    __builtin_memcpy(p, v, sizeof v);
#endif
}

SHZ_FORCE_INLINE void shine_store4(void *p, float x, float y, float z, float w)
{
#if SHZ_BACKEND == SHZ_SH4
    unsigned char *end = (unsigned char *)p + 16;
    __asm__("fmov.s %5,@-%0\n\t"
            "fmov.s %4,@-%0\n\t"
            "fmov.s %3,@-%0\n\t"
            "fmov.s %2,@-%0"
            : "+r"(end), "=m"(*(unsigned char (*)[16])p)
            : "f"(x), "f"(y), "f"(z), "f"(w));
#else
    float v[4] = {x, y, z, w};
    __builtin_memcpy(p, v, sizeof v);
#endif
}

/* Screen X, Y, reciprocal depth and two texture coordinates. */
SHZ_FORCE_INLINE void shine_store5(void *p, float x, float y, float z, float u, float v)
{
#if SHZ_BACKEND == SHZ_SH4
    unsigned char *end = (unsigned char *)p + 20;
    __asm__("fmov.s %6,@-%0\n\t"
            "fmov.s %5,@-%0\n\t"
            "fmov.s %4,@-%0\n\t"
            "fmov.s %3,@-%0\n\t"
            "fmov.s %2,@-%0"
            : "+r"(end), "=m"(*(unsigned char (*)[20])p)
            : "f"(x), "f"(y), "f"(z), "f"(u), "f"(v));
#else
    float point[5] = {x, y, z, u, v};
    __builtin_memcpy(p, point, sizeof point);
#endif
}

#endif
