#ifndef SHINE_PVR_SQ_H
#define SHINE_PVR_SQ_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <shine/pvr/packet.h>
#ifdef __sh__
#include <sh4zam/shz_cdefs.h>
#include <sh4zam/shz_mem.h>
#define SHINE_SQ_INLINE SHZ_FORCE_INLINE
#else
#define SHINE_SQ_INLINE static inline
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* 32-byte SH-4 Store Queue writers for TA, texture FIFO, and P2 staging RAM.
 * Cacheable pointers stay in place to keep L1 coherent and preserve QACR0/1.
 * Emitters require 32-byte-aligned slots and return the next slot.
 * Write the returned pointer back to stream->sq before shine_sq_cursor(). */

#define SHINE_SQ_APERTURE        0xe0000000u
#define SHINE_SQ_MASK            0x03ffffe0u
#define SHINE_SQ_TA_BASE         0x10000000u
#define SHINE_SQ_TA_WINDOW_MASK  0x0000ffe0u
#define SHINE_SQ_SEG_MASK        0xe0000000u
#define SHINE_SQ_P2_SEG          0xa0000000u
#define SHINE_SQ_AREA_MASK       0xfc000000u
#define SHINE_SQ_QACR_SHIFT      24u
#define SHINE_SQ_QACR_MASK       0x1cu
#define SHINE_SQ_QACR0_ADDR      0xff000038u
#define SHINE_SQ_QACR1_ADDR      0xff00003cu
#define SHINE_SQ_SLOT_WORDS      8u

typedef struct {
    uint32_t *sq;
    uintptr_t base;
    uint32_t direct_ta; /* Fixed 32-bit Boolean flag (0 or 1) for ABI stability. */
} ShineSqStream;

typedef struct {
    uint32_t flags;
    float x, y, z;
    uint32_t uv16;
    uint32_t pad0;
    uint32_t argb;
    uint32_t oargb;
} ShinePvrVertex16;

#ifdef __cplusplus
static_assert(sizeof(ShinePvrVertex) == 32 && sizeof(ShinePvrVertex16) == 32 &&
              sizeof(float) == 4, "PVR vertex packets must be 32 bytes");
#else
_Static_assert(sizeof(ShinePvrVertex) == 32 && sizeof(ShinePvrVertex16) == 32 &&
               sizeof(float) == 4, "PVR vertex packets must be 32 bytes");
#endif

/* Stall on SH-4 until both Store Queues drain by writing word 0 of SQ0/SQ1.
 * Do not call while another producer has a partial packet in either queue. */
SHINE_SQ_INLINE void shine_sq_wait(void)
{
#ifdef __sh__
    volatile uint32_t *sq = (volatile uint32_t *)SHINE_SQ_APERTURE;
    __asm__ volatile("" : : : "memory");
    sq[0] = 0u;
    sq[SHINE_SQ_SLOT_WORDS] = 0u;
    __asm__ volatile("" : : : "memory");
#endif
}

/* Bind dest (32-byte aligned). Caller owns SQ0/SQ1 and QACR0/1 until done.
 * Rebinding to a different QACR area invalidates earlier SQ bindings.
 * Non-direct SQ bursts must stay within one 64 MiB QACR area. */
SHINE_SQ_INLINE void shine_sq_bind(ShineSqStream *stream, void *dest, bool direct_ta)
{
    stream->direct_ta = direct_ta ? 1u : 0u;
#ifdef __sh__
    uintptr_t addr = (uintptr_t)dest;
    if (direct_ta || (addr & SHINE_SQ_SEG_MASK) == SHINE_SQ_P2_SEG ||
        (addr & SHINE_SQ_AREA_MASK) == SHINE_SQ_TA_BASE) {
        uint32_t area = direct_ta
            ? ((SHINE_SQ_TA_BASE >> SHINE_SQ_QACR_SHIFT) & SHINE_SQ_QACR_MASK)
            : (uint32_t)((addr >> SHINE_SQ_QACR_SHIFT) & SHINE_SQ_QACR_MASK);
        volatile uint32_t *qacr0 = (volatile uint32_t *)SHINE_SQ_QACR0_ADDR;
        volatile uint32_t *qacr1 = (volatile uint32_t *)SHINE_SQ_QACR1_ADDR;
        if (*qacr0 != area || *qacr1 != area) {
            shine_sq_wait();
            *qacr0 = area;
            *qacr1 = area;
        }
        stream->base = direct_ta ? SHINE_SQ_TA_BASE
                                 : (addr & ~(uintptr_t)SHINE_SQ_MASK);
        stream->sq = (uint32_t *)(SHINE_SQ_APERTURE |
            (addr & (direct_ta ? SHINE_SQ_TA_WINDOW_MASK : SHINE_SQ_MASK)));
        return;
    }
#endif
    stream->base = 0;
    stream->sq = (uint32_t *)dest;
}

/* Reconstruct destination address from stream->sq. Non-direct bursts and their
 * end cursor must fit within one 64 MiB area; rebind to cross areas. */
SHINE_SQ_INLINE void *shine_sq_cursor(const ShineSqStream *stream)
{
#ifdef __sh__
    if (stream->direct_ta)
        return (void *)(SHINE_SQ_TA_BASE | ((uintptr_t)stream->sq & SHINE_SQ_TA_WINDOW_MASK));
    if (stream->base)
        return (void *)(stream->base | ((uintptr_t)stream->sq & SHINE_SQ_MASK));
#endif
    return (void *)stream->sq;
}

/* Wrap direct TA burst starts into the first 64 KiB of the 8 MiB FIFO window.
 * Contiguous packet bursts may advance past 64 KiB within that 8 MiB aperture.
 * shine_sq_cursor normalizes the returned address back into 64 KiB. */
SHINE_SQ_INLINE uint32_t *shine_sq_prepare(ShineSqStream *stream)
{
#ifdef __sh__
    if (stream->direct_ta)
        stream->sq = (uint32_t *)(SHINE_SQ_APERTURE |
                                  ((uintptr_t)stream->sq & SHINE_SQ_TA_WINDOW_MASK));
#endif
    return (uint32_t *)__builtin_assume_aligned(stream->sq, 32);
}

/* Copy 8 disjoint 4-byte-aligned words into one 32-byte slot (burst on SH-4). */
SHINE_SQ_INLINE uint32_t *shine_sq_emit_words(uint32_t *sq, const uint32_t *words)
{
    uint32_t *out = (uint32_t *)__builtin_assume_aligned(sq, 32);
#ifdef __sh__
    const uint32_t *src = words;
    uint32_t t0, t1, t2, t3;
    __asm__ volatile(
        "mov.l  @%[s]+, %[t0]\n\t"
        "mov.l  @%[s]+, %[t1]\n\t"
        "mov.l  @%[s]+, %[t2]\n\t"
        "mov.l  @%[s]+, %[t3]\n\t"
        "mov.l  %[t0], @(0, %[d])\n\t"
        "mov.l  %[t1], @(4, %[d])\n\t"
        "mov.l  %[t2], @(8, %[d])\n\t"
        "mov.l  %[t3], @(12, %[d])\n\t"
        "mov.l  @%[s]+, %[t0]\n\t"
        "mov.l  @%[s]+, %[t1]\n\t"
        "mov.l  @%[s]+, %[t2]\n\t"
        "mov.l  @%[s]+, %[t3]\n\t"
        "mov.l  %[t0], @(16, %[d])\n\t"
        "mov.l  %[t1], @(20, %[d])\n\t"
        "mov.l  %[t2], @(24, %[d])\n\t"
        "mov.l  %[t3], @(28, %[d])\n\t"
        "pref   @%[d]"
        : [t0] "=&r"(t0), [t1] "=&r"(t1), [t2] "=&r"(t2), [t3] "=&r"(t3),
          [s] "+&r"(src), "=m"(*(uint32_t (*)[8])out)
        : [d] "r"(out), "m"(*(const uint32_t (*)[8])words));
    return out + SHINE_SQ_SLOT_WORDS;
#else
    memcpy(out, words, SHINE_SQ_SLOT_WORDS * sizeof(uint32_t));
    shine_pvr_commit(out);
    return out + SHINE_SQ_SLOT_WORDS;
#endif
}

/* Emit polygon/sprite header words 0..4; words 5..7 are unspecified on SH-4. */
SHINE_SQ_INLINE uint32_t *shine_sq_emit_header_color(uint32_t *sq, uint32_t pcw,
                                                     uint32_t isp, uint32_t tsp,
                                                     uint32_t tcw, uint32_t color)
{
    uint32_t *out = (uint32_t *)__builtin_assume_aligned(sq, 32);
#ifdef __sh__
    __asm__ volatile(
        "mov.l  %[pcw], @(0, %[d])\n\t"
        "mov.l  %[isp], @(4, %[d])\n\t"
        "mov.l  %[tsp], @(8, %[d])\n\t"
        "mov.l  %[tcw], @(12, %[d])\n\t"
        "mov.l  %[col], @(16, %[d])\n\t"
        "pref   @%[d]"
        : "=m"(*(uint32_t (*)[8])out)
        : [d] "r"(out), [pcw] "r"(pcw), [isp] "r"(isp),
          [tsp] "r"(tsp), [tcw] "r"(tcw), [col] "r"(color));
    return out + SHINE_SQ_SLOT_WORDS;
#else
    uint32_t hdr[SHINE_SQ_SLOT_WORDS] = {pcw, isp, tsp, tcw, color, 0, 0, 0};
    memcpy(out, hdr, sizeof hdr);
    shine_pvr_commit(out);
    return out + SHINE_SQ_SLOT_WORDS;
#endif
}

/* Emit header words 0..3; words 4..7 are unspecified on SH-4. */
SHINE_SQ_INLINE uint32_t *shine_sq_emit_header(uint32_t *sq, uint32_t pcw,
                                               uint32_t isp, uint32_t tsp,
                                               uint32_t tcw)
{
    uint32_t *out = (uint32_t *)__builtin_assume_aligned(sq, 32);
#ifdef __sh__
    __asm__ volatile(
        "mov.l  %[pcw], @(0, %[d])\n\t"
        "mov.l  %[isp], @(4, %[d])\n\t"
        "mov.l  %[tsp], @(8, %[d])\n\t"
        "mov.l  %[tcw], @(12, %[d])\n\t"
        "pref   @%[d]"
        : "=m"(*(uint32_t (*)[8])out)
        : [d] "r"(out), [pcw] "r"(pcw), [isp] "r"(isp),
          [tsp] "r"(tsp), [tcw] "r"(tcw));
    return out + SHINE_SQ_SLOT_WORDS;
#else
    return shine_sq_emit_header_color(out, pcw, isp, tsp, tcw, 0u);
#endif
}

/* Float-UV vertex writers interleave integer and FP pre-decrement SQ stores
 * without toggling FPSCR.SZ or pinning fixed FP registers. */
SHINE_SQ_INLINE uint32_t *shine_sq_emit_vtx_offset(uint32_t *sq, uint32_t cmd,
                                                   float x, float y, float inv_z,
                                                   float u, float v,
                                                   uint32_t argb, uint32_t oargb)
{
    uint32_t *out = (uint32_t *)__builtin_assume_aligned(sq, 32);
#ifdef __sh__
    uint32_t *p = out + 6;
    __asm__ volatile(
        "mov.l  %[argb], @(24, %[d])\n\t"
        "fmov.s %[v], @-%[p]\n\t"
        "mov.l  %[oargb], @(28, %[d])\n\t"
        "fmov.s %[u], @-%[p]\n\t"
        "fmov.s %[inv], @-%[p]\n\t"
        "fmov.s %[y], @-%[p]\n\t"
        "fmov.s %[x], @-%[p]\n\t"
        "mov.l  %[cmd], @-%[p]\n\t"
        "pref   @%[p]"
        : [p] "+&r"(p), "=m"(*(uint32_t (*)[8])out)
        : [d] "r"(out), [x] "f"(x), [y] "f"(y), [inv] "f"(inv_z),
          [u] "f"(u), [v] "f"(v),
          [argb] "r"(argb), [oargb] "r"(oargb), [cmd] "r"(cmd));
    return out + SHINE_SQ_SLOT_WORDS;
#else
    ShinePvrVertex vtx = {cmd, x, y, inv_z, u, v, argb, oargb};
    memcpy(out, &vtx, sizeof vtx);
    shine_pvr_commit(out);
    return out + SHINE_SQ_SLOT_WORDS;
#endif
}

/* Emit float-UV vertex words 0..6; word 7 (oargb) is unspecified on SH-4. */
SHINE_SQ_INLINE uint32_t *shine_sq_emit_vtx(uint32_t *sq, uint32_t cmd,
                                            float x, float y, float inv_z,
                                            float u, float v, uint32_t argb)
{
    uint32_t *out = (uint32_t *)__builtin_assume_aligned(sq, 32);
#ifdef __sh__
    uint32_t *p = out + 6;
    __asm__ volatile(
        "mov.l  %[argb], @%[p]\n\t"
        "fmov.s %[v], @-%[p]\n\t"
        "fmov.s %[u], @-%[p]\n\t"
        "fmov.s %[inv], @-%[p]\n\t"
        "fmov.s %[y], @-%[p]\n\t"
        "fmov.s %[x], @-%[p]\n\t"
        "mov.l  %[cmd], @-%[p]\n\t"
        "pref   @%[p]"
        : [p] "+&r"(p), "=m"(*(uint32_t (*)[8])out)
        : [x] "f"(x), [y] "f"(y), [inv] "f"(inv_z),
          [u] "f"(u), [v] "f"(v),
          [argb] "r"(argb), [cmd] "r"(cmd));
    return p + SHINE_SQ_SLOT_WORDS;
#else
    return shine_sq_emit_vtx_offset(out, cmd, x, y, inv_z, u, v, argb, 0u);
#endif
}

/* Emit intensity-UV vertex words 0..7 directly from FP registers. */
SHINE_SQ_INLINE uint32_t *shine_sq_emit_vtx_intens(uint32_t *sq, uint32_t cmd,
                                                   float x, float y, float inv_z,
                                                   float u, float v,
                                                   float base_i, float off_i)
{
    uint32_t *out = (uint32_t *)__builtin_assume_aligned(sq, 32);
#ifdef __sh__
    uint32_t *p = out + SHINE_SQ_SLOT_WORDS;
    __asm__ volatile(
        "fmov.s %[off], @-%[p]\n\t"
        "fmov.s %[base], @-%[p]\n\t"
        "fmov.s %[v], @-%[p]\n\t"
        "fmov.s %[u], @-%[p]\n\t"
        "fmov.s %[inv], @-%[p]\n\t"
        "fmov.s %[y], @-%[p]\n\t"
        "fmov.s %[x], @-%[p]\n\t"
        "mov.l  %[cmd], @-%[p]\n\t"
        "pref   @%[p]"
        : [p] "+&r"(p), "=m"(*(uint32_t (*)[8])out)
        : [x] "f"(x), [y] "f"(y), [inv] "f"(inv_z),
          [u] "f"(u), [v] "f"(v),
          [base] "f"(base_i), [off] "f"(off_i), [cmd] "r"(cmd));
    return p + SHINE_SQ_SLOT_WORDS;
#else
    ShinePvrIntensity vtx = {cmd, x, y, inv_z, u, v, base_i, off_i};
    memcpy(out, &vtx, sizeof vtx);
    shine_pvr_commit(out);
    return out + SHINE_SQ_SLOT_WORDS;
#endif
}

/* Emit UV16 vertex words 0..4 and 6; words 5 and 7 are unspecified on SH-4. */
SHINE_SQ_INLINE uint32_t *shine_sq_emit_vtx16(uint32_t *sq, uint32_t cmd,
                                              float x, float y, float inv_z,
                                              uint32_t uv16, uint32_t argb)
{
    uint32_t *out = (uint32_t *)__builtin_assume_aligned(sq, 32);
#ifdef __sh__
    uint32_t *p = out + 4;
    __asm__ volatile(
        "mov.l  %[argb], @(8, %[p])\n\t"
        "mov.l  %[uv16], @%[p]\n\t"
        "fmov.s %[inv], @-%[p]\n\t"
        "fmov.s %[y], @-%[p]\n\t"
        "fmov.s %[x], @-%[p]\n\t"
        "mov.l  %[cmd], @-%[p]\n\t"
        "pref   @%[p]"
        : [p] "+&r"(p), "=m"(*(uint32_t (*)[8])out)
        : [x] "f"(x), [y] "f"(y), [inv] "f"(inv_z),
          [uv16] "r"(uv16), [argb] "r"(argb), [cmd] "r"(cmd));
    return p + SHINE_SQ_SLOT_WORDS;
#else
    ShinePvrVertex16 vtx = {cmd, x, y, inv_z, uv16, 0u, argb, 0u};
    memcpy(out, &vtx, sizeof vtx);
    shine_pvr_commit(out);
    return out + SHINE_SQ_SLOT_WORDS;
#endif
}

/* Emit plain vertex words 0..3 and 6; words 4, 5, and 7 are unspecified on SH-4. */
SHINE_SQ_INLINE uint32_t *shine_sq_emit_vtx_plain(uint32_t *sq, uint32_t cmd,
                                                  float x, float y, float inv_z,
                                                  uint32_t argb)
{
    uint32_t *out = (uint32_t *)__builtin_assume_aligned(sq, 32);
#ifdef __sh__
    uint32_t *p = out + 4;
    __asm__ volatile(
        "mov.l  %[argb], @(8, %[p])\n\t"
        "fmov.s %[inv], @-%[p]\n\t"
        "fmov.s %[y], @-%[p]\n\t"
        "fmov.s %[x], @-%[p]\n\t"
        "mov.l  %[cmd], @-%[p]\n\t"
        "pref   @%[p]"
        : [p] "+&r"(p), "=m"(*(uint32_t (*)[8])out)
        : [x] "f"(x), [y] "f"(y), [inv] "f"(inv_z),
          [argb] "r"(argb), [cmd] "r"(cmd));
    return p + SHINE_SQ_SLOT_WORDS;
#else
    ShinePvrVertex16 vtx = {cmd, x, y, inv_z, 0u, 0u, argb, 0u};
    memcpy(out, &vtx, sizeof vtx);
    shine_pvr_commit(out);
    return out + SHINE_SQ_SLOT_WORDS;
#endif
}

/* Copy pre-projected (x, y, inv_z) words straight into SQ without FP registers. */
SHINE_SQ_INLINE uint32_t *shine_sq_emit_vtx16_pos(uint32_t *sq, uint32_t cmd,
                                                  const void *xyz, uint32_t uv16,
                                                  uint32_t argb)
{
    uint32_t *out = (uint32_t *)__builtin_assume_aligned(sq, 32);
#ifdef __sh__
    uint32_t t0;
    __asm__ volatile(
        "mov.l  @(0, %[s]), %[t0]\n\t"
        "mov.l  %[cmd], @(0, %[d])\n\t"
        "mov.l  %[t0], @(4, %[d])\n\t"
        "mov.l  @(4, %[s]), %[t0]\n\t"
        "mov.l  %[uv16], @(16, %[d])\n\t"
        "mov.l  %[t0], @(8, %[d])\n\t"
        "mov.l  @(8, %[s]), %[t0]\n\t"
        "mov.l  %[argb], @(24, %[d])\n\t"
        "mov.l  %[t0], @(12, %[d])\n\t"
        "pref   @%[d]"
        : [t0] "=&r"(t0), "=m"(*(uint32_t (*)[8])out)
        : [d] "r"(out), [s] "r"(xyz), "m"(*(const uint32_t (*)[3])xyz),
          [cmd] "r"(cmd), [uv16] "r"(uv16), [argb] "r"(argb));
    return out + SHINE_SQ_SLOT_WORDS;
#else
    float p[3];
    memcpy(p, xyz, sizeof p);
    return shine_sq_emit_vtx16(out, cmd, p[0], p[1], p[2], uv16, argb);
#endif
}

/* Copy pre-projected (x, y, inv_z) words into a plain SQ vertex without FP regs. */
SHINE_SQ_INLINE uint32_t *shine_sq_emit_vtx_plain_pos(uint32_t *sq, uint32_t cmd,
                                                      const void *xyz, uint32_t argb)
{
    uint32_t *out = (uint32_t *)__builtin_assume_aligned(sq, 32);
#ifdef __sh__
    uint32_t t0, t1;
    __asm__ volatile(
        "mov.l  @(0, %[s]), %[t0]\n\t"
        "mov.l  @(4, %[s]), %[t1]\n\t"
        "mov.l  %[cmd], @(0, %[d])\n\t"
        "mov.l  %[t0], @(4, %[d])\n\t"
        "mov.l  @(8, %[s]), %[t0]\n\t"
        "mov.l  %[t1], @(8, %[d])\n\t"
        "mov.l  %[argb], @(24, %[d])\n\t"
        "mov.l  %[t0], @(12, %[d])\n\t"
        "pref   @%[d]"
        : [t0] "=&r"(t0), [t1] "=&r"(t1), "=m"(*(uint32_t (*)[8])out)
        : [d] "r"(out), [s] "r"(xyz), "m"(*(const uint32_t (*)[3])xyz),
          [cmd] "r"(cmd), [argb] "r"(argb));
    return out + SHINE_SQ_SLOT_WORDS;
#else
    float p[3];
    memcpy(p, xyz, sizeof p);
    return shine_sq_emit_vtx_plain(out, cmd, p[0], p[1], p[2], argb);
#endif
}

/* Copy pre-projected (x, y, inv_z) and float (u, v) words into SQ without FP regs. */
SHINE_SQ_INLINE uint32_t *shine_sq_emit_vtx_pos(uint32_t *sq, uint32_t cmd,
                                                const void *xyz, const void *uv,
                                                uint32_t argb)
{
    uint32_t *out = (uint32_t *)__builtin_assume_aligned(sq, 32);
#ifdef __sh__
    uint32_t t0, t1;
    __asm__ volatile(
        "mov.l  @(0, %[s]), %[t0]\n\t"
        "mov.l  @(4, %[s]), %[t1]\n\t"
        "mov.l  %[cmd], @(0, %[d])\n\t"
        "mov.l  %[t0], @(4, %[d])\n\t"
        "mov.l  @(8, %[s]), %[t0]\n\t"
        "mov.l  %[t1], @(8, %[d])\n\t"
        "mov.l  @(0, %[u]), %[t1]\n\t"
        "mov.l  %[t0], @(12, %[d])\n\t"
        "mov.l  @(4, %[u]), %[t0]\n\t"
        "mov.l  %[t1], @(16, %[d])\n\t"
        "mov.l  %[argb], @(24, %[d])\n\t"
        "mov.l  %[t0], @(20, %[d])\n\t"
        "pref   @%[d]"
        : [t0] "=&r"(t0), [t1] "=&r"(t1), "=m"(*(uint32_t (*)[8])out)
        : [d] "r"(out), [s] "r"(xyz), [u] "r"(uv),
          "m"(*(const uint32_t (*)[3])xyz), "m"(*(const uint32_t (*)[2])uv),
          [cmd] "r"(cmd), [argb] "r"(argb));
    return out + SHINE_SQ_SLOT_WORDS;
#else
    float p[3], t[2];
    memcpy(p, xyz, sizeof p);
    memcpy(t, uv, sizeof t);
    return shine_sq_emit_vtx(out, cmd, p[0], p[1], p[2], t[0], t[1], argb);
#endif
}

#ifdef __cplusplus
}
#endif
#endif
