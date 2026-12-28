#ifndef SHINE_PVR_SPRITE_H
#define SHINE_PVR_SPRITE_H

#include <shine/pvr/packet.h>
#include <sh4zam/shz_cdefs.h>

// A native sprite emits 64 bytes of vertex data. It needs a 32-byte header
// unless the active control words and tint match. PowerVR infers the fourth
// corner's depth and UVs from the first three.
typedef struct {
    uint32_t flags;
    float ax, ay, az, bx, by, bz, cx;
} ShinePvrSpriteHead;

typedef struct {
    float cy, cz, dx, dy;
    uint32_t reserved, auv, buv, cuv; // The TA skips one word before the three UV pairs.
} ShinePvrSpriteTail;

#ifdef __cplusplus
static_assert(sizeof(ShinePvrSpriteHead) == 32 && sizeof(ShinePvrSpriteTail) == 32,
              "Each sprite packet fills a store queue");
#else
_Static_assert(sizeof(ShinePvrSpriteHead) == 32 && sizeof(ShinePvrSpriteTail) == 32,
               "Each sprite packet fills a store queue");
#endif

// Write the head and tail to consecutive 32-byte slots, in that order.
// Align out to 32 bytes for each call. On SH-4, clear FPSCR.PR and FPSCR.SZ
// before either call. The reserved word in the tail is unspecified.
//
// A, B and C are (x0, y1), (x0, y0) and (x1, y0). Pack auv, buv and cuv
// with the high 16 bits of U above the high 16 bits of V. Use a polygon
// strip to retain full UV precision.
SHZ_FORCE_INLINE void shine_pvr_sprite_head(uint32_t *out, float x0, float y0,
                                            float x1, float y1, float depth)
{
    out = (uint32_t *)__builtin_assume_aligned(out, 32);
#ifdef __sh__
    register float rdz2 __asm__("fr2") = depth;
    register float rx1  __asm__("fr3") = x1;
    register float ry1  __asm__("fr4") = y1;
    register float rdz1 __asm__("fr5") = depth;
    register float rx0  __asm__("fr6") = x0;
    register float ry0  __asm__("fr7") = y0;
    uint32_t *p = out + 8;
    uint32_t eol = SHINE_PVR_EOL;
    __asm__ volatile(
        "fschg\n\t"
        "fmov.d dr2, @-%[p]\n\t"
        "fmov.d dr6, @-%[p]\n\t"
        "fmov.d dr4, @-%[p]\n\t"
        "fschg\n\t"
        "fmov.s %[x0], @-%[p]\n\t"
        "mov.l  %[eol], @-%[p]\n\t"
        "pref   @%[p]"
        : [p] "+&r"(p), "=m"(*(uint32_t (*)[8])out)
        : [x0] "f"(rx0), "f"(ry0), "f"(ry1), "f"(rdz1),
          "f"(rx1), "f"(rdz2), [eol] "r"(eol));
#else
    const ShinePvrSpriteHead head = {SHINE_PVR_EOL, x0, y1, depth, x0, y0, depth, x1};
    __builtin_memcpy(out, &head, sizeof head);
    shine_pvr_commit(out);
#endif
}

SHZ_FORCE_INLINE void shine_pvr_sprite_tail(uint32_t *out, float y0, float x1,
                                            float y1, float depth, uint32_t auv,
                                            uint32_t buv, uint32_t cuv)
{
    out = (uint32_t *)__builtin_assume_aligned(out, 32);
#ifdef __sh__
    uint32_t *p = out + 4;
    __asm__ volatile(
        "mov.l  %[auv], @(4, %[p])\n\t"
        "fmov.s %[y1], @-%[p]\n\t"
        "mov.l  %[buv], @(12, %[p])\n\t"
        "fmov.s %[x1], @-%[p]\n\t"
        "mov.l  %[cuv], @(20, %[p])\n\t"
        "fmov.s %[dz], @-%[p]\n\t"
        "fmov.s %[y0], @-%[p]\n\t"
        "pref   @%[p]"
        : [p] "+&r"(p), "=m"(*(uint32_t (*)[8])out)
        : [y0] "f"(y0), [dz] "f"(depth), [x1] "f"(x1), [y1] "f"(y1),
          [auv] "r"(auv), [buv] "r"(buv), [cuv] "r"(cuv));
#else
    const ShinePvrSpriteTail tail = {y0, depth, x1, y1, 0, auv, buv, cuv};
    __builtin_memcpy(out, &tail, sizeof tail);
    shine_pvr_commit(out);
#endif
}

#endif
