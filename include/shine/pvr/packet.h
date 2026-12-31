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

// A polygon vertex as the TA takes it, with float UVs.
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

SHINE_PACKET_INLINE void *shine_pvr_commit(void *packet)
{
#ifdef __sh__
    // Clobber memory and tie the returned pointer so GCC cannot hoist raw
    // stores to an aliasing SQ bank ahead of this PREF.
    __asm__ volatile("pref @%[p]"
                     : [p] "+r"(packet)
                     :
                     : "memory");
#endif
    return packet;
}

#endif
