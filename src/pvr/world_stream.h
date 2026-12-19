#ifndef SHINE_WORLD_STREAM_H
#define SHINE_WORLD_STREAM_H

#include <shine/world.h>

#ifdef __sh__
/* Little-endian SHNW. Either the low halfword contains the position and
 * EOL, followed by a palette index, or the high halfword contains EOL.
 * Both forms yield a byte offset into the 16-byte screen point array.
 * For an unprojected stream subtract a quarter to index 12-byte XYZ. */
_Static_assert(sizeof(ShineWorldPos) == 12 && sizeof(ShineScreenPos) == 16,
               "SHNW point stride");
_Static_assert(sizeof(ShineWorldCorner8) == 8 && sizeof(ShineWorldCorner32) == 16,
               "SHNW textured corner stride");

/* Project the even prefix of an all-front block. The scaled matrix is
 * already in XMTRX. Two XYZ records become one aligned 32-byte line with
 * screen XY, inverse Z and the original Z for each point. Interleave both
 * transforms and reciprocals. Store backwards, then advance in the loop delay slot. */
static inline __attribute__((always_inline)) void
world_project_pairs(const ShineWorldPos *src, ShineScreenPos *dst,
                    unsigned count, float cx, float cy)
{
    unsigned pairs = count >> 1;
    if (!pairs)
        return;
    uintptr_t ahead = (uintptr_t)src + 4 * sizeof(*src);
    uintptr_t end = (uintptr_t)(src + count);
    __asm__ volatile(
        "1: fmov.s @%[src]+, fr0\n\t"
        "fmov.s @%[src]+, fr1\n\t"
        "fmov.s @%[src]+, fr2\n\t"
        "fldi1 fr3\n\t"
        "ftrv xmtrx, fv0\n\t"
        "cmp/hs %[end], %[ahead]\n\t"
        "bt.s 2f\n\t"
        " fmov.s @%[src]+, fr4\n\t"
        "pref @%[ahead]\n\t"
        "add #24, %[ahead]\n\t"
        "2: fmov.s @%[src]+, fr5\n\t"
        "fmov.s @%[src]+, fr6\n\t"
        "fldi1 fr7\n\t"
        "ftrv xmtrx, fv4\n\t"
        "fmov fr2, fr8\n\t"
        "fmul fr2, fr8\n\t"
        "fmov %[cx], fr10\n\t"
        "fmov %[cy], fr11\n\t"
        "fsrra fr8\n\t"
#ifndef SHINE_OCRAM
        "movca.l r0, @%[dst]\n\t"
#endif
        "fmov fr6, fr9\n\t"
        "fmul fr6, fr9\n\t"
        "add #32, %[dst]\n\t"
        "fmov %[cx], fr3\n\t"
        "fmov %[cy], fr7\n\t"
        "fsrra fr9\n\t"
        "fmac fr0, fr8, fr10\n\t"
        "fmov fr1, fr0\n\t"
        "fmac fr0, fr8, fr11\n\t"
        "fmov fr4, fr0\n\t"
        "dt %[pairs]\n\t"
        "fmac fr0, fr9, fr3\n\t"
        "fmov fr5, fr0\n\t"
        "fmac fr0, fr9, fr7\n\t"
        "fmov.s fr6, @-%[dst]\n\t"
        "fmov.s fr9, @-%[dst]\n\t"
        "fmov.s fr7, @-%[dst]\n\t"
        "fmov.s fr3, @-%[dst]\n\t"
        "fmov.s fr2, @-%[dst]\n\t"
        "fmov.s fr8, @-%[dst]\n\t"
        "fmov.s fr11, @-%[dst]\n\t"
        "fmov.s fr10, @-%[dst]\n\t"
        "bf.s 1b\n\t"
        " add #32, %[dst]"
        : [src] "+&r"(src), [dst] "+&r"(dst), [ahead] "+&r"(ahead), [pairs] "+&r"(pairs)
        : [cx] "f"(cx), [cy] "f"(cy), [end] "r"(end)
        : "fr0", "fr1", "fr2", "fr3", "fr4", "fr5", "fr6", "fr7",
          "fr8", "fr9", "fr10", "fr11", "memory", "t");
}

/* A corner can straddle two lines. Bring in the last word of the
 * following record before dispatching the current loads. DT owns T
 * through the BF.S. No instruction between the two modifies T. */
#define WORLD_SOURCE(stride)                                                  \
    "1: mov.l @%[src]+, %[cmd]\n\t"                                           \
    "dt %[n]\n\t"                                                             \
    "bt.s 3f\n\t"                                                             \
    " mov %[cmd], %[p]\n\t"                                                   \
    "add #" #stride ", %[ahead]\n\t"                                          \
    "pref @%[ahead]\n\t"                                                      \
    "3: and %[offset], %[p]\n\t"

#define WORLD_INDEXED                                                         \
    "swap.w %[cmd], %[cmd]\n\t"                                               \
    "extu.w %[cmd], r0\n\t"                                                   \
    "shll2 r0\n\t"

#define WORLD_CMD                                                             \
    "and %[end], %[cmd]\n\t"                                                  \
    "or %[vertex], %[cmd]\n\t"

#define WORLD_PARAMS                                                          \
    [base] "r"(base), [offset] "r"(SHINE_CORNER_POS_MASK),                    \
    [end] "r"(SHINE_CORNER_EOL << 16), [vertex] "r"(SHINE_PVR_VERTEX)

#define WORLD_POINTERS                                                        \
    [sq] "+&r"(sq), [src] "+&r"(src), [n] "+&r"(n), [ahead] "+&r"(ahead),     \
    [cmd] "=&r"(cmd), [p] "=&r"(p), [tmp] "=&r"(tmp)

/* Projected spans also occur inside clipped blocks. Read neither the next
 * strip nor the palette after the last corner of the span. SQ word 5 is
 * ignored for UV16. Word 7 is unused in both packet formats.
 *
 * SHLR puts parity in T. Add it back into the half count in the branch
 * delay slot and start on the second vertex for an odd length. After
 * that, one loop test and lookahead cover a pair of adjacent SQ lines. */
#define WORLD_FIRST(stride)                                                   \
    "shlr %[n]\n\t"                                                           \
    "mov #0, %[tmp]\n\t"                                                      \
    "bt.s 2f\n\t"                                                             \
    " addc %[tmp], %[n]\n\t"                                                  \
    "add #" #stride ", %[ahead]\n\t"                                          \
    "pref @%[ahead]\n\t"                                                      \
    "1: mov.l @%[src]+, %[cmd]\n\t"                                           \
    "mov %[cmd], %[p]\n\t"                                                    \
    "and %[offset], %[p]\n\t"                                                 \
    "add %[base], %[p]\n\t"

#define WORLD_SECOND(step)                                                    \
    "add #32, %[sq]\n\t"                                                      \
    "2: mov.l @%[src]+, %[cmd]\n\t"                                           \
    "dt %[n]\n\t"                                                             \
    "bt.s 3f\n\t"                                                             \
    " mov %[cmd], %[p]\n\t"                                                   \
    "add #" #step ", %[ahead]\n\t"                                            \
    "pref @%[ahead]\n\t"                                                      \
    "3: and %[offset], %[p]\n\t"                                              \
    "add %[base], %[p]\n\t"

#define WORLD_NEXT                                                            \
    "bf.s 1b\n\t"                                                             \
    " add #32, %[sq]\n\t"

#define WORLD_STORE_XY                                                        \
    "mov.l @%[p]+, %[tmp]\n\t"                                                \
    "mov.l %[cmd], @%[sq]\n\t"                                                \
    "mov.l %[tmp], @(4,%[sq])\n\t"                                            \
    "mov.l @%[src]+, %[cmd]\n\t"                                              \
    "mov.l @%[p]+, %[tmp]\n\t"                                                \
    "mov.l %[cmd], @(16,%[sq])\n\t"                                           \
    "mov.l %[tmp], @(8,%[sq])\n\t"

#define WORLD_STORE_Z                                                         \
    "mov.l @%[p], %[tmp]\n\t"                                                 \
    "mov.l %[cmd], @(24,%[sq])\n\t"                                           \
    "mov.l %[tmp], @(12,%[sq])\n\t"                                           \
    "pref @%[sq]\n\t"

#define WORLD_EMIT_INDEXED                                                    \
    WORLD_INDEXED WORLD_CMD WORLD_STORE_XY                                    \
    "mov.l @(r0,%[lut]), %[cmd]\n\t"                                          \
    WORLD_STORE_Z

#define WORLD_EMIT_UV32                                                       \
    WORLD_CMD WORLD_STORE_XY                                                  \
    "mov.l @%[src]+, %[tmp]\n\t"                                              \
    "mov.l @%[src]+, %[cmd]\n\t"                                              \
    "mov.l %[tmp], @(20,%[sq])\n\t"                                           \
    WORLD_STORE_Z

SHZ_FORCE_INLINE uint32_t *world_screen_span(uint32_t *sq, const ShineScreenPos *base,
                                             const void *src, unsigned n,
                                             const uint32_t *palette)
{
    uintptr_t p;
    uint32_t cmd, tmp;
    if (!n)
        return sq;
    const uint8_t *ahead = (const uint8_t *)src + (palette ? 4 : 12);
    SHZ_PREFETCH(ahead);
    if (palette) {
        __asm__ volatile(
            WORLD_FIRST(8) WORLD_EMIT_INDEXED
            WORLD_SECOND(16) WORLD_EMIT_INDEXED WORLD_NEXT
            : WORLD_POINTERS
            : WORLD_PARAMS, [lut] "r"(palette)
            : "r0", "t", "memory");
    } else {
        __asm__ volatile(
            WORLD_FIRST(16) WORLD_EMIT_UV32
            WORLD_SECOND(32) WORLD_EMIT_UV32 WORLD_NEXT
            : WORLD_POINTERS
            : WORLD_PARAMS
            : "t", "memory");
    }
    return sq;
}

/* XMTRX already includes the screen scales. This is the same positive-Z
 * reciprocal (FSRRA(z*z)) and final FMAC as project_positions_fast. Keep
 * the SQ cursor at word 4 until UV/color are written, then walk it back
 * to the 32-byte slot start for PREF. */
#define WORLD_POINT(stride)                                                   \
    WORLD_SOURCE(stride)                                                      \
    "mov %[p], %[tmp]\n\t"                                                    \
    "shlr2 %[tmp]\n\t"                                                        \
    "add %[base], %[p]\n\t"                                                   \
    "sub %[tmp], %[p]\n\t"                                                    \
    "fmov.s @%[p]+, fr8\n\t"                                                  \
    "fmov.s @%[p]+, fr9\n\t"                                                  \
    "fmov.s @%[p], fr10\n\t"                                                  \
    "fldi1 fr11\n\t"                                                          \
    "ftrv xmtrx, fv8\n\t"

/* Sequential blocks can load the next XYZ without waiting for the
 * corner index. PREF addresses stay inside the two streams. */
#define WORLD_LINEAR(stride)                                                  \
    "1: fmov.s @%[base]+, fr8\n\t"                                            \
    "fmov.s @%[base]+, fr9\n\t"                                               \
    "fmov.s @%[base]+, fr10\n\t"                                              \
    "fldi1 fr11\n\t"                                                          \
    "ftrv xmtrx, fv8\n\t"                                                     \
    "dt %[n]\n\t"                                                             \
    "bt.s 3f\n\t"                                                             \
    " mov.l @%[src]+, %[cmd]\n\t"                                             \
    "mov %[base], %[p]\n\t"                                                   \
    "add #8, %[p]\n\t"                                                        \
    "add #" #stride ", %[ahead]\n\t"                                          \
    "pref @%[p]\n\t"                                                          \
    "pref @%[ahead]\n\t"                                                      \
    "3: \n\t"

#define WORLD_UV                                                              \
    "mov.l @%[src]+, %[tmp]\n\t"                                              \
    "fmov %[cx], fr1\n\t"                                                     \
    "mov.l %[tmp], @%[sq]\n\t"                                                \
    "fmov %[cy], fr2\n\t"

#define WORLD_DIVIDE                                                          \
    "fmov fr10, fr0\n\t"                                                      \
    "fmul fr10, fr0\n\t"

#define WORLD_PROJECT                                                         \
    "fsrra fr0\n\t"                                                           \
    WORLD_CMD                                                                 \
    "mov.l %[tmp], @(8,%[sq])\n\t"                                            \
    "fmac fr0, fr8, fr1\n\t"                                                  \
    "fmac fr0, fr9, fr2\n\t"                                                  \
    "fmov.s fr0, @-%[sq]\n\t"                                                 \
    "fmov.s fr2, @-%[sq]\n\t"                                                 \
    "fmov.s fr1, @-%[sq]\n\t"                                                 \
    "mov.l %[cmd], @-%[sq]\n\t"                                               \
    "pref @%[sq]\n\t"                                                         \
    "bf.s 1b\n\t"                                                             \
    " add #48, %[sq]\n\t"

#define WORLD_CENTER [cx] "f"(cx), [cy] "f"(cy)
#define WORLD_CLOBBERS "fr0", "fr1", "fr2", "fr8", "fr9", "fr10", "fr11", "memory", "t"

#define WORLD_PALETTE                                                         \
    WORLD_UV WORLD_DIVIDE WORLD_INDEXED                                       \
    "mov.l @(r0,%[lut]), %[tmp]\n\t"                                          \
    WORLD_PROJECT
#define WORLD_FLOAT_UV                                                        \
    WORLD_UV                                                                  \
    "mov.l @%[src]+, %[p]\n\t"                                                \
    WORLD_DIVIDE                                                              \
    "mov.l @%[src]+, %[tmp]\n\t"                                              \
    "mov.l %[p], @(4,%[sq])\n\t"                                              \
    WORLD_PROJECT
#define WORLD_COMMANDS                                                        \
    [end] "r"(SHINE_CORNER_EOL << 16), [vertex] "r"(SHINE_PVR_VERTEX)

SHZ_FORCE_INLINE uint32_t *world_direct_span(uint32_t *sq, const ShineWorldPos *base,
                                             const void *src, unsigned n,
                                             const uint32_t *palette, float cx, float cy,
                                             bool linear)
{
    uintptr_t p;
    uint32_t cmd, tmp;
    if (!n)
        return sq;
    sq += 4;
    const uint8_t *ahead = (const uint8_t *)src + (palette ? 4 : 12);
    SHZ_PREFETCH(ahead);
    if (linear) {
        SHZ_PREFETCH(&base->z);
        if (palette) {
            __asm__ volatile(
                WORLD_LINEAR(8) WORLD_PALETTE
                : WORLD_POINTERS, [base] "+&r"(base)
                : WORLD_COMMANDS, WORLD_CENTER, [lut] "r"(palette)
                : "r0", WORLD_CLOBBERS);
        } else {
            __asm__ volatile(
                WORLD_LINEAR(16) WORLD_FLOAT_UV
                : WORLD_POINTERS, [base] "+&r"(base)
                : WORLD_COMMANDS, WORLD_CENTER
                : WORLD_CLOBBERS);
        }
    } else if (palette) {
        __asm__ volatile(
            WORLD_POINT(8) WORLD_PALETTE
            : WORLD_POINTERS
            : WORLD_PARAMS, WORLD_CENTER, [lut] "r"(palette)
            : "r0", WORLD_CLOBBERS);
    } else {
        __asm__ volatile(
            WORLD_POINT(16) WORLD_FLOAT_UV
            : WORLD_POINTERS
            : WORLD_PARAMS, WORLD_CENTER
            : WORLD_CLOBBERS);
    }
    return sq - 4;
}

#undef WORLD_LINEAR
#undef WORLD_UV
#undef WORLD_FLOAT_UV
#undef WORLD_PALETTE
#undef WORLD_COMMANDS
#undef WORLD_SOURCE
#undef WORLD_INDEXED
#undef WORLD_CMD
#undef WORLD_PARAMS
#undef WORLD_POINTERS
#undef WORLD_FIRST
#undef WORLD_SECOND
#undef WORLD_NEXT
#undef WORLD_EMIT_INDEXED
#undef WORLD_EMIT_UV32
#undef WORLD_STORE_XY
#undef WORLD_STORE_Z
#undef WORLD_POINT
#undef WORLD_DIVIDE
#undef WORLD_PROJECT
#undef WORLD_CENTER
#undef WORLD_CLOBBERS
#endif
#endif
