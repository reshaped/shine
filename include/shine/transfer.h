#ifndef SHINE_TRANSFER_H
#define SHINE_TRANSFER_H

#include <sh4zam/shz_vector.h>

// Load and store floats one at a time, so that p needs only four-byte
// alignment and FPSCR doesn't change.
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

#endif
