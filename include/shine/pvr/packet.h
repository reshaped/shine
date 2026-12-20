#ifndef SHINE_PVR_PACKET_H
#define SHINE_PVR_PACKET_H

#include <stdint.h>
#ifdef __sh__
#include <sh4zam/shz_cdefs.h>
#include <sh4zam/shz_mem.h>
#define SHINE_PACKET_INLINE SHZ_FORCE_INLINE
#else
#define SHINE_PACKET_INLINE static inline
#endif

#define SHINE_PVR_VERTEX 0xe0000000u
#define SHINE_PVR_EOL    0xf0000000u

// One TA parameter fills one store queue. The header selects the interpretation
// of the final two words. UVs retain both full precision floats.
typedef struct {
    uint32_t flags;
    float x, y, z, u, v;
    uint32_t argb, oargb;
} ShinePvrVertex;

// An intensity header makes the TA read the color words as two float factors.
typedef struct {
    uint32_t flags;
    float x, y, z, u, v, intensity, offset;
} ShinePvrIntensity;

// The caller owns the store queues and maps them to the TA. Share the
// cursor with any other producer writing the same list.
SHINE_PACKET_INLINE void *shine_pvr_target(uint32_t *cursor)
{
    *cursor ^= 32;
    return __builtin_assume_aligned((void *)(uintptr_t)*cursor, 32);
}

SHINE_PACKET_INLINE void shine_pvr_commit(void *packet)
{
#ifdef __sh__
    // Fence only the 32-byte queue slot so caller loops keep registers live.
    __asm__ volatile("pref @%[p]"
                     : "+m"(*(uint8_t (*)[32])packet)
                     : [p] "r"(packet));
#else
    (void)packet;
#endif
}

// The first four header words are shared by packed polygons and sprites.
// A sprite also uses the face color in word 4.
SHINE_PACKET_INLINE void shine_pvr_header(uint32_t *cursor, const uint32_t words[4],
                                          uint32_t color)
{
    uint32_t *dst = (uint32_t *)shine_pvr_target(cursor);
#ifdef __sh__
    __asm__ volatile(
        "mov.l  %[w0], @(0, %[d])\n\t"
        "mov.l  %[w1], @(4, %[d])\n\t"
        "mov.l  %[w2], @(8, %[d])\n\t"
        "mov.l  %[w3], @(12, %[d])\n\t"
        "mov.l  %[col], @(16, %[d])\n\t"
        "pref   @%[d]"
        : "=m"(*(uint32_t (*)[8])dst)
        : [d] "r"(dst), [w0] "r"(words[0]), [w1] "r"(words[1]),
          [w2] "r"(words[2]), [w3] "r"(words[3]), [col] "r"(color));
#else
    for (unsigned i = 0; i < 4; ++i)
        dst[i] = words[i];
    dst[4] = color;
    dst[5] = dst[6] = dst[7] = 0;
    shine_pvr_commit(dst);
#endif
}
#endif
