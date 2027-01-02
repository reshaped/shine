#ifndef SHINE_PVR_SQ_H
#define SHINE_PVR_SQ_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <shine/floats.h>
#include <shine/pvr/header.h>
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

// Bind a stream, then pass stream->sq through the emitters. Each fills one or
// more 32-byte slots and returns the next. Store it back in stream->sq before
// shine_sq_cursor. Writes to cached memory don't use the store queues. On SH-4
// an emitter leaves words that the TA ignores unwritten, and emitters that
// execute floating-point instructions require FPSCR.PR and FPSCR.SZ clear.

#define SHINE_SQ_APERTURE        0xe0000000u
#define SHINE_SQ_MASK            0x03ffffe0u
#define SHINE_SQ_TA_BASE         0x10000000u
#define SHINE_SQ_TA_FIFO_BYTES   0x00800000u
#define SHINE_SQ_TA_WINDOW_MASK  0x0000ffe0u
// Direct bursts start in the first 64 KiB. Even the last start leaves
// this many bytes before the end of the 8 MiB TA window.
#define SHINE_SQ_TA_BURST_BYTES  0x007f0000u
// Keep the full 8 MiB offset so a burst of exactly 64 KiB still moves
// the cursor. Callers use that change to decide which lists to commit.
#define SHINE_SQ_TA_CURSOR_MASK  0x007fffe0u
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
    bool direct_ta;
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

// Wait until both store queues have been sent. Do not call while another
// producer has a partial packet in either queue.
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

// Save and restore QACR0 and QACR1 to lend both queues to another writer.
// Finish the current packet first.
typedef struct {
    uint32_t area0, area1;
} ShineSqBinding;

SHINE_SQ_INLINE ShineSqBinding shine_sq_binding(void)
{
    ShineSqBinding binding = {0u, 0u};
#ifdef __sh__
    binding.area0 = *(volatile uint32_t *)SHINE_SQ_QACR0_ADDR;
    binding.area1 = *(volatile uint32_t *)SHINE_SQ_QACR1_ADDR;
#endif
    return binding;
}

SHINE_SQ_INLINE void shine_sq_set_binding(ShineSqBinding binding)
{
#ifdef __sh__
    volatile uint32_t *qacr0 = (volatile uint32_t *)SHINE_SQ_QACR0_ADDR;
    volatile uint32_t *qacr1 = (volatile uint32_t *)SHINE_SQ_QACR1_ADDR;
    // Drain in-flight bursts even when QACR0/QACR1 are unchanged, because
    // TA polygon input and texture VRAM share Area 4 and returning the queues
    // hands off to MMIO, DMA or another writer.
    shine_sq_wait();
    if (*qacr0 != binding.area0 || *qacr1 != binding.area1) {
        *qacr0 = binding.area0;
        *qacr1 = binding.area1;
    }
#else
    (void)binding;
#endif
}

// Direct TA bursts start in the first 64 KiB of the FIFO. Keep any higher
// cursor bits and any P2 segment prefix in base while the physical SQ address
// advances.
SHINE_SQ_INLINE void shine_sq_wrap_ta(ShineSqStream *stream, uintptr_t addr)
{
    uintptr_t seg = (addr & SHINE_SQ_SEG_MASK) == SHINE_SQ_P2_SEG ? SHINE_SQ_P2_SEG : 0u;
    stream->base = seg | SHINE_SQ_TA_BASE |
                   (addr & (SHINE_SQ_TA_CURSOR_MASK & ~SHINE_SQ_TA_WINDOW_MASK));
    stream->sq = (uint32_t *)(SHINE_SQ_APERTURE | (addr & SHINE_SQ_TA_WINDOW_MASK));
}

SHINE_SQ_INLINE uintptr_t shine_sq_ta_cursor(const ShineSqStream *stream)
{
    uintptr_t seg = stream->base & SHINE_SQ_SEG_MASK;
    uintptr_t addr = (uintptr_t)stream->sq + (stream->base & ~(uintptr_t)SHINE_SQ_SEG_MASK);
    return seg | SHINE_SQ_TA_BASE | (addr & SHINE_SQ_TA_CURSOR_MASK);
}

// True when dest lies in the SH-4 Tile Accelerator's 8 MiB polygon FIFO.
SHINE_SQ_INLINE bool shine_sq_is_direct_ta(const void *dest)
{
    uintptr_t addr = (uintptr_t)dest;
    if ((addr & SHINE_SQ_SEG_MASK) == SHINE_SQ_P2_SEG)
        addr &= ~(uintptr_t)SHINE_SQ_SEG_MASK;
    return addr - SHINE_SQ_TA_BASE < SHINE_SQ_TA_FIFO_BYTES;
}

// Point a stream at dest, on a 32-byte boundary. It uses both store queues
// until the last packet, and a bind to another 64 MiB area breaks it. Unless
// direct_ta is set, its packets and the address after them must stay within
// one such area.
SHINE_SQ_INLINE void shine_sq_bind(ShineSqStream *stream, void *dest, bool direct_ta)
{
#ifdef __sh__
    uintptr_t addr = (uintptr_t)dest;
    if (shine_sq_is_direct_ta(dest))
        direct_ta = true;
    stream->direct_ta = direct_ta;
    if (direct_ta || (addr & SHINE_SQ_SEG_MASK) == SHINE_SQ_P2_SEG ||
        (addr & SHINE_SQ_AREA_MASK) == SHINE_SQ_TA_BASE) {
        uint32_t area = direct_ta
            ? ((SHINE_SQ_TA_BASE >> SHINE_SQ_QACR_SHIFT) & SHINE_SQ_QACR_MASK)
            : (uint32_t)((addr >> SHINE_SQ_QACR_SHIFT) & SHINE_SQ_QACR_MASK);
        ShineSqBinding binding = {area, area};
        shine_sq_set_binding(binding);
        if (direct_ta) {
            shine_sq_wrap_ta(stream, addr);
        } else {
            stream->base = addr & ~(uintptr_t)SHINE_SQ_MASK;
            stream->sq = (uint32_t *)(SHINE_SQ_APERTURE | (addr & SHINE_SQ_MASK));
        }
        return;
    }
#else
    stream->direct_ta = direct_ta;
#endif
    stream->base = 0;
    stream->sq = (uint32_t *)dest;
}

// Where the next packet goes, as an address of the kind given to
// shine_sq_bind.
SHINE_SQ_INLINE void *shine_sq_cursor(const ShineSqStream *stream)
{
#ifdef __sh__
    if (stream->direct_ta)
        return (void *)shine_sq_ta_cursor(stream);
    if (stream->base)
        return (void *)(stream->base | ((uintptr_t)stream->sq & SHINE_SQ_MASK));
#endif
    return (void *)stream->sq;
}

// Wait for in-flight bursts to a non-TA store-queue target (P2 RAM or VRAM)
// before reading, patching or launching DMA on the destination buffer.
SHINE_SQ_INLINE void shine_sq_finish(const ShineSqStream *stream)
{
#ifdef __sh__
    if (stream->base && !stream->direct_ta)
        shine_sq_wait();
#else
    (void)stream;
#endif
}

// Start a run of packets and return its first slot. A run to the TA is at most
// SHINE_SQ_TA_BURST_BYTES, to stay clear of the YUV converter.
SHINE_SQ_INLINE uint32_t *shine_sq_prepare(ShineSqStream *stream)
{
#ifdef __sh__
    if (stream->direct_ta)
        shine_sq_wrap_ta(stream, shine_sq_ta_cursor(stream));
#endif
    return (uint32_t *)__builtin_assume_aligned(stream->sq, 32);
}

// Send eight words, aligned to 4 bytes.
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

// Copy count slots from words to sq and return the next slot. Each slot
// holds eight words. Align words to 4 bytes and sq to 32. The two ranges
// must be disjoint. A zero count leaves sq unchanged.
//
// On SH-4 a nonempty copy requires FPSCR.PR and FPSCR.SZ clear. Loads
// and prefetches stop at the cache line containing the last source word.
SHINE_SQ_INLINE uint32_t *shine_sq_emit_slots(uint32_t *sq, const uint32_t *words,
                                              uint32_t count)
{
    uint32_t *out = (uint32_t *)__builtin_assume_aligned(sq, 32);
#ifdef __sh__
    if (!count)
        return out;
    // On the last pass p and ahead advance beyond their buffers. Keep them
    // as integers until p is back at the end of the last slot.
    const uintptr_t slot_bytes = SHINE_SQ_SLOT_WORDS * sizeof(*out);
    // The stores predecrement p from a slot's end to its start. PREF sends it.
    uintptr_t p = (uintptr_t)out + slot_bytes;
    // The next slot's words can straddle two cache lines. If they do, this slot's
    // loads bring in the first, so prefetch the line of the next slot's last word.
    uintptr_t ahead = (uintptr_t)words + slot_bytes - sizeof(*words);
    // On the last pass DT sets T. BT skips the source prefetch but
    // still sends the packet. Preserve T through BF/S to end the loop.
    //
    // Both loops store pairs. Only an 8-byte-aligned source can load pairs.
    if (!((uintptr_t)words & 7u)) {
        __asm__ volatile(
            "fschg\n"
            "1:\n\t"
            "fmov.d @%[s]+, dr0\n\t"
            "dt     %[n]\n\t"
            "fmov.d @%[s]+, dr2\n\t"
            "add    #32, %[ahead]\n\t"
            "fmov.d @%[s]+, dr4\n\t"
            "fmov.d @%[s]+, dr6\n\t"
            "fmov.d dr6, @-%[p]\n\t"
            "fmov.d dr4, @-%[p]\n\t"
            "fmov.d dr2, @-%[p]\n\t"
            "fmov.d dr0, @-%[p]\n\t"
            "bt     2f\n\t"
            "pref   @%[ahead]\n"
            "2:\n\t"
            "pref   @%[p]\n\t"
            "bf/s   1b\n\t"
            " add   #64, %[p]\n\t"
            "fschg"
            : [p] "+&r"(p), [s] "+&r"(words), [ahead] "+&r"(ahead), [n] "+&r"(count),
              "=m"(*(unsigned char (*)[])out)
            : "m"(*(const unsigned char (*)[])words)
            : "fr0", "fr1", "fr2", "fr3", "fr4", "fr5", "fr6", "fr7", "t");
    } else {
        __asm__ volatile(
            "1:\n\t"
            "fmov.s @%[s]+, fr0\n\t"
            "dt     %[n]\n\t"
            "fmov.s @%[s]+, fr1\n\t"
            "add    #32, %[ahead]\n\t"
            "fmov.s @%[s]+, fr2\n\t"
            "fmov.s @%[s]+, fr3\n\t"
            "fmov.s @%[s]+, fr4\n\t"
            "fmov.s @%[s]+, fr5\n\t"
            "fmov.s @%[s]+, fr6\n\t"
            "fmov.s @%[s]+, fr7\n\t"
            "fschg\n\t"
            "fmov.d dr6, @-%[p]\n\t"
            "fmov.d dr4, @-%[p]\n\t"
            "fmov.d dr2, @-%[p]\n\t"
            "fmov.d dr0, @-%[p]\n\t"
            "fschg\n\t"
            "bt     2f\n\t"
            "pref   @%[ahead]\n"
            "2:\n\t"
            "pref   @%[p]\n\t"
            "bf/s   1b\n\t"
            " add   #64, %[p]"
            : [p] "+&r"(p), [s] "+&r"(words), [ahead] "+&r"(ahead), [n] "+&r"(count),
              "=m"(*(unsigned char (*)[])out)
            : "m"(*(const unsigned char (*)[])words)
            : "fr0", "fr1", "fr2", "fr3", "fr4", "fr5", "fr6", "fr7", "t");
    }
    return (uint32_t *)(p - slot_bytes);
#else
    for (; count; --count, words += SHINE_SQ_SLOT_WORDS)
        out = shine_sq_emit_words(out, words);
    return out;
#endif
}

// A one-slot intensity header with its face color as floats. Set pcw bits 5..4
// to 10 binary and disable offset color in both pcw and isp. The four control
// words are sent unchanged.
SHINE_SQ_INLINE uint32_t *shine_sq_emit_intensity_header(uint32_t *sq,
    uint32_t pcw, uint32_t isp, uint32_t tsp, uint32_t tcw,
    float a, float r, float g, float b)
{
    uint32_t *out = (uint32_t *)__builtin_assume_aligned(sq, 32);
#ifdef __sh__
    uint32_t *p = out + SHINE_SQ_SLOT_WORDS;
    __asm__ volatile(
        "fmov.s %[b], @-%[p]\n\t"
        "fmov.s %[g], @-%[p]\n\t"
        "fmov.s %[r], @-%[p]\n\t"
        "fmov.s %[a], @-%[p]\n\t"
        "mov.l %[tcw], @-%[p]\n\t"
        "mov.l %[tsp], @-%[p]\n\t"
        "mov.l %[isp], @-%[p]\n\t"
        "mov.l %[pcw], @-%[p]\n\t"
        "pref @%[p]"
        : [p] "+&r"(p), "=m"(*(uint32_t (*)[8])out)
        : [pcw] "r"(pcw), [isp] "r"(isp), [tsp] "r"(tsp), [tcw] "r"(tcw),
          [a] "f"(a), [r] "f"(r), [g] "f"(g), [b] "f"(b));
    return p + SHINE_SQ_SLOT_WORDS;
#else
    uint32_t words[8] = {pcw, isp, tsp, tcw};
    const float face[] = {a, r, g, b};
    memcpy(words + 4, face, sizeof face);
    return shine_sq_emit_words(out, words);
#endif
}

// A two-slot textured intensity header with face and offset colors as floats.
// Sets intensity mode and offset color; pcw and isp must enable texturing, with
// pcw bits 5..4 clear.
SHINE_SQ_INLINE uint32_t *shine_sq_emit_intensity_offset_header(uint32_t *sq,
    uint32_t pcw, uint32_t isp, uint32_t tsp, uint32_t tcw,
    float da, float dr, float dg, float db,
    float sa, float sr, float sg, float sb)
{
    uint32_t *out = (uint32_t *)__builtin_assume_aligned(sq, 32);
    const uint32_t pcw2 = pcw | SHINE_PCW_OFFSET | (2u << 4);
    const uint32_t isp2 = isp | SHINE_ISP_OFFSET;
#ifdef __sh__
    __asm__ volatile(
        "mov.l  %[pcw], @(0, %[d])\n\t"
        "mov.l  %[isp], @(4, %[d])\n\t"
        "mov.l  %[tsp], @(8, %[d])\n\t"
        "mov.l  %[tcw], @(12, %[d])\n\t"
        "mov.l  %[z], @(16, %[d])\n\t"
        "mov.l  %[z], @(20, %[d])\n\t"
        "mov.l  %[z], @(24, %[d])\n\t"
        "mov.l  %[z], @(28, %[d])\n\t"
        "pref   @%[d]"
        : "=m"(*(uint32_t (*)[8])out)
        : [d] "r"(out), [pcw] "r"(pcw2), [isp] "r"(isp2),
          [tsp] "r"(tsp), [tcw] "r"(tcw), [z] "r"(0u));
    out += SHINE_SQ_SLOT_WORDS;
    uint32_t *p = out + SHINE_SQ_SLOT_WORDS;
    __asm__ volatile(
        "fmov.s %[sb], @-%[p]\n\t"
        "fmov.s %[sg], @-%[p]\n\t"
        "fmov.s %[sr], @-%[p]\n\t"
        "fmov.s %[sa], @-%[p]\n\t"
        "fmov.s %[db], @-%[p]\n\t"
        "fmov.s %[dg], @-%[p]\n\t"
        "fmov.s %[dr], @-%[p]\n\t"
        "fmov.s %[da], @-%[p]\n\t"
        "pref   @%[p]"
        : [p] "+&r"(p), "=m"(*(uint32_t (*)[8])out)
        : [da] "f"(da), [dr] "f"(dr), [dg] "f"(dg), [db] "f"(db),
          [sa] "f"(sa), [sr] "f"(sr), [sg] "f"(sg), [sb] "f"(sb));
    return out + SHINE_SQ_SLOT_WORDS;
#else
    uint32_t ctrl[8] = {pcw2, isp2, tsp, tcw, 0u, 0u, 0u, 0u};
    out = shine_sq_emit_words(out, ctrl);
    uint32_t colors[8];
    const float rgba[8] = {da, dr, dg, db, sa, sr, sg, sb};
    memcpy(colors, rgba, sizeof colors);
    return shine_sq_emit_words(out, colors);
#endif
}

// A polygon or sprite header with a packed color.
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

// A polygon header.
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

// A vertex with float UVs and both colors.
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

// A vertex with float UVs and one color.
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

// A vertex with float UVs, an intensity and an offset intensity.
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

// A vertex with 16-bit UVs and one color.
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

// A vertex with 16-bit UVs and both colors.
SHINE_SQ_INLINE uint32_t *shine_sq_emit_vtx16_offset(uint32_t *sq, uint32_t cmd,
                                                     float x, float y, float inv_z,
                                                     uint32_t uv16, uint32_t argb,
                                                     uint32_t oargb)
{
    uint32_t *out = (uint32_t *)__builtin_assume_aligned(sq, 32);
#ifdef __sh__
    uint32_t *p = out + 4;
    __asm__ volatile(
        "mov.l  %[argb], @(8, %[p])\n\t"
        "mov.l  %[oargb], @(12, %[p])\n\t"
        "mov.l  %[uv16], @%[p]\n\t"
        "fmov.s %[inv], @-%[p]\n\t"
        "fmov.s %[y], @-%[p]\n\t"
        "fmov.s %[x], @-%[p]\n\t"
        "mov.l  %[cmd], @-%[p]\n\t"
        "pref   @%[p]"
        : [p] "+&r"(p), "=m"(*(uint32_t (*)[8])out)
        : [x] "f"(x), [y] "f"(y), [inv] "f"(inv_z),
          [uv16] "r"(uv16), [argb] "r"(argb), [oargb] "r"(oargb), [cmd] "r"(cmd));
    return p + SHINE_SQ_SLOT_WORDS;
#else
    ShinePvrVertex16 vtx = {cmd, x, y, inv_z, uv16, 0u, argb, oargb};
    memcpy(out, &vtx, sizeof vtx);
    shine_pvr_commit(out);
    return out + SHINE_SQ_SLOT_WORDS;
#endif
}

// A vertex without UVs.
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

// On SH-4, align all source positions and UVs passed by address to four bytes.
// Positions hold consecutive floats x, y and 1/z; UVs hold u and v.
//
// As shine_sq_emit_vtx16, with x, y and 1/z read from memory.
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
        : [d] "r"(out), [s] "r"(xyz), "m"(*(const unsigned char (*)[12])xyz),
          [cmd] "r"(cmd), [uv16] "r"(uv16), [argb] "r"(argb));
    return out + SHINE_SQ_SLOT_WORDS;
#else
    float p[3];
    memcpy(p, xyz, sizeof p);
    return shine_sq_emit_vtx16(out, cmd, p[0], p[1], p[2], uv16, argb);
#endif
}

// As shine_sq_emit_vtx_plain, with x, y and 1/z read from memory.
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
        : [d] "r"(out), [s] "r"(xyz), "m"(*(const unsigned char (*)[12])xyz),
          [cmd] "r"(cmd), [argb] "r"(argb));
    return out + SHINE_SQ_SLOT_WORDS;
#else
    float p[3];
    memcpy(p, xyz, sizeof p);
    return shine_sq_emit_vtx_plain(out, cmd, p[0], p[1], p[2], argb);
#endif
}

// One triangle of a shadow volume, in two slots. a, b and c each point to x, y
// and 1/z.
SHINE_SQ_INLINE uint32_t *shine_sq_emit_modifier(uint32_t *sq,
    const void *a, const void *b, const void *c)
{
    uint32_t *out = (uint32_t *)__builtin_assume_aligned(sq, 32);
#ifdef __sh__
    uint32_t x, y;
    __asm__ volatile(
        "mov.l  @%[a], %[x]\n\t"
        "mov.l  @(4,%[a]), %[y]\n\t"
        "mov.l  %[cmd], @%[dst]\n\t"
        "mov.l  %[x], @(4,%[dst])\n\t"
        "mov.l  @(8,%[a]), %[x]\n\t"
        "mov.l  %[y], @(8,%[dst])\n\t"
        "mov.l  @%[b], %[y]\n\t"
        "mov.l  %[x], @(12,%[dst])\n\t"
        "mov.l  @(4,%[b]), %[x]\n\t"
        "mov.l  %[y], @(16,%[dst])\n\t"
        "mov.l  @(8,%[b]), %[y]\n\t"
        "mov.l  %[x], @(20,%[dst])\n\t"
        "mov.l  @%[c], %[x]\n\t"
        "mov.l  %[y], @(24,%[dst])\n\t"
        "mov.l  @(4,%[c]), %[y]\n\t"
        "mov.l  %[x], @(28,%[dst])\n\t"
        "pref   @%[dst]\n\t"
        "mov.l  @(8,%[c]), %[x]\n\t"
        "add    #32, %[dst]\n\t"
        "mov.l  %[y], @%[dst]\n\t"
        "mov.l  %[x], @(4,%[dst])\n\t"
        "pref   @%[dst]"
        : [dst] "+&r"(out), [x] "=&r"(x), [y] "=&r"(y),
          "=m"(*(uint32_t (*)[16])sq)
        : [a] "r"(a), [b] "r"(b), [c] "r"(c), [cmd] "r"(SHINE_PVR_EOL),
          "m"(*(const unsigned char (*)[12])a), "m"(*(const unsigned char (*)[12])b),
          "m"(*(const unsigned char (*)[12])c));
    return out + SHINE_SQ_SLOT_WORDS;
#else
    out[0] = SHINE_PVR_EOL;
    memcpy(out + 1, a, 12);
    memcpy(out + 4, b, 12);
    memcpy(out + 7, c, 12);
    memset(out + 10, 0, 24);
    return out + 2 * SHINE_SQ_SLOT_WORDS;
#endif
}

// One side of a shadow volume, as two triangles. ab lies on the near ring and
// cd on the far. Split along the diagonal with the smaller abs(dx) + abs(dy)
// in screen pixels; ties use A-D. If last_pcw isn't 0, the header that ends
// the volume goes before the second triangle. Takes four slots, or five. Each
// point is x, y and 1/z.
SHINE_SQ_INLINE uint32_t *shine_sq_emit_modifier_side(uint32_t *sq,
    const void *a, const void *b, const void *c, const void *d,
    uint32_t last_pcw, uint32_t last_isp)
{
#ifdef __sh__
    // Load each corner just once. FR0..2 A, FR3..5 B, FR6..8 C, FR9..11 D.
    // Use predecrement stores inside each slot. PREF still walks the queue
    // in increasing order, including when starting at SQ1.
    __asm__ volatile(
        "fmov.s @%[a]+, fr0\n\t"
        "fmov.s @%[d]+, fr9\n\t"
        "fmov.s @%[a]+, fr1\n\t"
        "fmov   fr0, fr12\n\t"
        "fmov.s @%[d]+, fr10\n\t"
        "fsub   fr9, fr12\n\t"
        "fmov   fr1, fr13\n\t"
        "fmov.s @%[b]+, fr3\n\t"
        "fsub   fr10, fr13\n\t"
        "fmov.s @%[c]+, fr6\n\t"
        "fabs   fr12\n\t"
        "fmov   fr3, fr14\n\t"
        "fmov.s @%[b]+, fr4\n\t"
        "fsub   fr6, fr14\n\t"
        "fmov.s @%[c]+, fr7\n\t"
        "fabs   fr13\n\t"
        "fmov   fr4, fr15\n\t"
        "fmov.s @%[a], fr2\n\t"
        "fsub   fr7, fr15\n\t"
        "fadd   fr13, fr12\n\t"
        "fabs   fr14\n\t"
        "fmov.s @%[b], fr5\n\t"
        "fabs   fr15\n\t"
        "fmov.s @%[c], fr8\n\t"
        "fadd   fr15, fr14\n\t"
        "fmov.s @%[d], fr11\n\t"
        "add    #32, %[sq]\n\t"
        "fcmp/gt fr14, fr12\n\t"
        "bt/s   1f\n\t"
        " fmov.s fr3, @-%[sq]\n\t"
        // A-D-B, then A-C-D.
        "fmov.s fr11, @-%[sq]\n\t"
        "fmov.s fr10, @-%[sq]\n\t"
        "bra    2f\n\t"
        " fmov.s fr9, @-%[sq]\n\t"
        // A-C-B, then B-C-D. Preserve T from FCMP/GT across the first
        // PREF. BF/S uses it to select the second face's first vertex.
        "1: fmov.s fr8, @-%[sq]\n\t"
        "fmov.s fr7, @-%[sq]\n\t"
        "fmov.s fr6, @-%[sq]\n\t"
        "2: fmov.s fr2, @-%[sq]\n\t"
        "fmov.s fr1, @-%[sq]\n\t"
        "fmov.s fr0, @-%[sq]\n\t"
        "mov.l  %[cmd], @-%[sq]\n\t"
        "pref   @%[sq]\n\t"
        "bf/s   3f\n\t"
        " add   #40, %[sq]\n\t"
        "fmov   fr3, fr0\n\t"
        "fmov   fr4, fr1\n\t"
        "fmov   fr5, fr2\n\t"
        "3: fmov.s fr5, @-%[sq]\n\t"
        "fmov.s fr4, @-%[sq]\n\t"
        "pref   @%[sq]\n\t"
        "tst    %[pcw], %[pcw]\n\t"
        "bt/s   4f\n\t"
        " add   #32, %[sq]\n\t"
        "mov.l  %[pcw], @%[sq]\n\t"
        "mov.l  %[isp], @(4,%[sq])\n\t"
        "pref   @%[sq]\n\t"
        "add    #32, %[sq]\n\t"
        "4: add #32, %[sq]\n\t"
        "fmov.s fr9, @-%[sq]\n\t"
        "fmov.s fr8, @-%[sq]\n\t"
        "fmov.s fr7, @-%[sq]\n\t"
        "fmov.s fr6, @-%[sq]\n\t"
        "fmov.s fr2, @-%[sq]\n\t"
        "fmov.s fr1, @-%[sq]\n\t"
        "fmov.s fr0, @-%[sq]\n\t"
        "mov.l  %[cmd], @-%[sq]\n\t"
        "pref   @%[sq]\n\t"
        "add    #40, %[sq]\n\t"
        "fmov.s fr11, @-%[sq]\n\t"
        "fmov.s fr10, @-%[sq]\n\t"
        "pref   @%[sq]"
        : [sq] "+&r"(sq), [a] "+&r"(a), [b] "+&r"(b), [c] "+&r"(c), [d] "+&r"(d)
        : [cmd] "r"(SHINE_PVR_EOL), [pcw] "r"(last_pcw), [isp] "r"(last_isp)
        : "fr0", "fr1", "fr2", "fr3", "fr4", "fr5", "fr6", "fr7",
          "fr8", "fr9", "fr10", "fr11", "fr12", "fr13", "fr14", "fr15",
          "memory", "t");
    return sq + SHINE_SQ_SLOT_WORDS;
#else
    float pa[2], pb[2], pc[2], pd[2];
    memcpy(pa, a, sizeof(pa));
    memcpy(pb, b, sizeof(pb));
    memcpy(pc, c, sizeof(pc));
    memcpy(pd, d, sizeof(pd));
    float ad = __builtin_fabsf(pa[0] - pd[0]) + __builtin_fabsf(pa[1] - pd[1]);
    float bc = __builtin_fabsf(pb[0] - pc[0]) + __builtin_fabsf(pb[1] - pc[1]);
    sq = shine_sq_emit_modifier(sq, a, bc < ad ? c : d, b);
    if (last_pcw) {
        sq[0] = last_pcw;
        sq[1] = last_isp;
        memset(sq + 2, 0, 24);
        sq += SHINE_SQ_SLOT_WORDS;
    }
    return shine_sq_emit_modifier(sq, bc < ad ? b : a, c, d);
#endif
}

// As shine_sq_emit_vtx, with x, y, 1/z and the UVs read from memory.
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
          "m"(*(const unsigned char (*)[12])xyz), "m"(*(const unsigned char (*)[8])uv),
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
