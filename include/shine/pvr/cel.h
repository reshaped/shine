#ifndef SHINE_PVR_CEL_H
#define SHINE_PVR_CEL_H

#include <shine/project.h>
#include <shine/pvr/sq.h>

typedef struct {
    const ShineCelPoint *point;
    float u, v;
} ShineCelCorner;

typedef struct {
    float x, y, ooz, u, v;
} ShineCelCut;

/* Intersect a visible edge with the zero-light boundary. One endpoint
 * has positive intensity and the other has nonpositive intensity. Preserve
 * edge direction: reversing the lerp can move a shared edge by an ulp.
 * Emit one interior vertex and optionally save it for the adjacent face. */
static inline uint32_t *shine_sq_emit_cel_cut(uint32_t *sq,
    const ShineProjection *view, const ShineCelCorner *a, const ShineCelCorner *b,
    uint32_t color, ShineCelCut *save)
{
    const ShineCelPoint *p = a->point, *q = b->point;
    float t = p->intensity / (p->intensity - q->intensity);
    float z = shz_lerpf(p->z, q->z, t);
    float inv = z > 1.0e-5f ? 1.0f / z : 1.0f;
    float x = shz_lerpf(p->x, q->x, t) * view->scale_x;
    float y = shz_lerpf(p->y, q->y, t) * view->scale_y;
    x = shz_fmaf(inv, x, view->cx);
    y = shz_fmaf(inv, y, view->cy);
    float u = shz_lerpf(a->u, b->u, t), v = shz_lerpf(a->v, b->v, t);
    if (save) {
        save->x = x;
        save->y = y;
        save->ooz = inv;
        save->u = u;
        save->v = v;
    }
    return shine_sq_emit_vtx(sq, SHINE_PVR_VERTEX, x, y, inv, u, v, color);
}

enum { SHINE_CEL_OTHER_LIT = 1, SHINE_CEL_CENTER_BC = 2, SHINE_CEL_OUTER_BC = 4 };

static inline const uint8_t (*shine_cel_order(void))[4]
{
    enum { A = 0, B = sizeof(ShineCelCorner), C = 2 * sizeof(ShineCelCorner) };
    static const uint8_t order[8][4] __attribute__((aligned(32))) = {
        {0}, {C, A, B, SHINE_CEL_CENTER_BC}, {B, C, A, SHINE_CEL_OUTER_BC}, {B, C, A, SHINE_CEL_OTHER_LIT},
        {A, C, B, 0}, {A, C, B, SHINE_CEL_OTHER_LIT | SHINE_CEL_OUTER_BC},
        {B, A, C, SHINE_CEL_OTHER_LIT | SHINE_CEL_CENTER_BC}, {0}
    };
    return order;
}

/* Emit a five-packet flat-shaded strip for a triangle that crosses the light
 * boundary. Vertices must be projected and lit must be 0 or 1. The first
 * and last corners are always light and dark respectively. The middle
 * packet is a cut on AB or BC. A second cut trades places with the third
 * original corner depending on which half contains two originals.
 *
 * Pass the preceding triangle's BC result as prior only for a shared AB
 * edge. Save BC if it crosses. prior and save must be disjoint or null. */
static inline uint32_t *shine_sq_emit_cel_face(uint32_t *sq,
    const ShineProjection *view, const ShineCelCorner tri[3],
    const uint32_t colors[2], const ShineCelCut *prior, ShineCelCut *save)
{
    const uint8_t *src = (const uint8_t *)tri;
    const ShineCelCorner *a = tri, *b = tri + 1, *c = tri + 2;
    unsigned code = (a->point->lit << 2) | (b->point->lit << 1) | c->point->lit;
    const uint8_t *plan = shine_cel_order()[code];
    uint32_t color = colors[1];
    unsigned op = plan[3];
    const ShineCelCorner *first = (const ShineCelCorner *)(src + plan[0]);
    const ShineCelCorner *other = (const ShineCelCorner *)(src + plan[1]);
    const ShineCelCorner *last = (const ShineCelCorner *)(src + plan[2]);
    const ShineCelCorner *x = op & SHINE_CEL_OUTER_BC ? b : c;
    const ShineCelCorner *y = op & SHINE_CEL_OUTER_BC ? c : a;
    ShineCelCut *outer = op & SHINE_CEL_OUTER_BC ? save : NULL;
    sq = shine_sq_emit_vtx_pos(sq, SHINE_PVR_VERTEX, &first->point->sx, &first->u, color);
    if (op & SHINE_CEL_OTHER_LIT)
        sq = shine_sq_emit_vtx_pos(sq, SHINE_PVR_VERTEX, &other->point->sx, &other->u, color);
    else
        sq = shine_sq_emit_cel_cut(sq, view, x, y, color, outer);
    if (op & SHINE_CEL_CENTER_BC)
        sq = shine_sq_emit_cel_cut(sq, view, b, c, color, save);
    else if (prior)
        sq = shine_sq_emit_vtx_pos(sq, SHINE_PVR_VERTEX, &prior->x, &prior->u, color);
    else
        sq = shine_sq_emit_cel_cut(sq, view, a, b, color, NULL);
    if (op & SHINE_CEL_OTHER_LIT)
        sq = shine_sq_emit_cel_cut(sq, view, x, y, color, outer);
    else
        sq = shine_sq_emit_vtx_pos(sq, SHINE_PVR_VERTEX, &other->point->sx, &other->u, colors[0]);
    return shine_sq_emit_vtx_pos(sq, SHINE_PVR_EOL, &last->point->sx, &last->u, colors[0]);
}

/* Textured, flat-shaded, near-plane-clear input. Each signed length is
 * followed by triples of (uint16 point index, int16 u, int16 v). The
 * light boundary takes at most five packets per triangle. */
static inline void shine_sq_cel_corner(uint32_t *sq, const ShineCelPoint *p,
                                     const int16_t *corner, float scale,
                                     uint32_t command, const uint32_t *colors)
{
    (void)shine_sq_emit_vtx(sq, command, p->sx, p->sy, p->ooz,
                            (float)corner[1] * scale, (float)corner[2] * scale,
                            colors[p->lit]);
}

static inline uint32_t *shine_sq_emit_cel_strips_scalar(uint32_t *sq,
    const ShineCelPoint *vertices, const int16_t *p, unsigned strips, float scale,
    const uint32_t colors[2], const ShineProjection *view)
{
    ShineCelCut edge[2];
    while (strips--) {
        int length = *p++;
        float winding = length < 0 ? -1.0F : 1.0F;
        int n = (length < 0 ? -length : length) - 2;
        if (n <= 0) {
            break;
        }
        const ShineCelPoint *a = vertices + (uint16_t)p[0];
        const ShineCelPoint *b = vertices + (uint16_t)p[3];
        float dx = a->sx - b->sx, dy = a->sy - b->sy;
        const ShineCelCut *prior = NULL;
        bool active = false;
        do {
            const ShineCelPoint *c = vertices + (uint16_t)p[6];
            float ex = shz_opaquef(b->sx - c->sx);
            float ey = shz_opaquef(b->sy - c->sy);
            bool front = (dy * -ex + dx * ey) * winding < 0.0F;
            if (front && a->lit == b->lit && b->lit == c->lit) {
                if (!active) {
                    shine_sq_cel_corner(sq, a, p, scale, SHINE_PVR_VERTEX, colors);
                    sq += 8;
                }
                shine_sq_cel_corner(sq, b, p + 3, scale, SHINE_PVR_VERTEX, colors);
                sq += 8;
                active = true;
                prior = NULL;
            } else {
                if (active) {
                    shine_sq_cel_corner(sq, b, p + 3, scale, SHINE_PVR_EOL, colors);
                    sq += 8;
                    active = false;
                }
                if (front) {
                    ShineCelCorner tri[] = {{a, p[1] * scale, p[2] * scale},
                                        {b, p[4] * scale, p[5] * scale},
                                        {c, p[7] * scale, p[8] * scale}};
                    ShineCelCut *save = edge + (prior == edge);
                    sq = shine_sq_emit_cel_face(sq, view, tri, colors, prior, save);
                    prior = save;
                } else {
                    prior = NULL;
                }
            }
            dx = ex;
            dy = ey;
            winding = -winding;
            a = b;
            b = c;
            p += 3;
        } while (--n);
        if (active) {
            shine_sq_cel_corner(sq, b, p + 3, scale, SHINE_PVR_EOL, colors);
            sq += 8;
        }
        p += 6;
    }
    return sq;
}

#if defined(__sh__) && defined(__OPTIMIZE__)
typedef struct {
    uint32_t colors[2], strips;
    const uint8_t (*order)[4];
    const ShineProjection *view;
} ShineCelState;

typedef struct {
    ShineCelState head;
    ShineCelCorner tri[3];
    const int16_t *resume;
    unsigned remaining;
    const ShineCelPoint *base;
    float unit, limit;
    ShineCelCut edges[2];
} ShineCelIndexed;

#ifdef __cplusplus
static_assert(sizeof(ShineCelPoint) == 32 && sizeof(ShineCelIndexed) == 116,
              "SH-4 cel strip layout");
#else
_Static_assert(sizeof(ShineCelPoint) == 32 && sizeof(ShineCelIndexed) == 116,
               "SH-4 cel strip layout");
#endif

/* Winding, strip restart and light cuts in one loop. */
static inline __attribute__((always_inline)) uint32_t *
shine_sq_cel_kernel(uint32_t *sq, const int16_t *input,
    const ShineCelPoint *vertices, float scale, ShineCelState *work,
    const uint32_t colors[2], unsigned strips, const ShineProjection *view)
{
    if (!strips)
        return sq;
    work->colors[0] = colors[0];
    work->colors[1] = colors[1];
    work->strips = strips;
    work->order = shine_cel_order();
    work->view = view;
    register const void *src __asm__("r8") = input;
    register uint32_t *dst __asm__("r9") = sq;
    register const ShineCelPoint *base __asm__("r10") = vertices;
    register ShineCelState *state __asm__("r11") = work;
    register float unit __asm__("fr12") = scale;
    __asm__ volatile(
        /* r8 addresses the first corner of the current face. r9 is the SQ
         * cursor. r10 and r11 address the point array and work record.
         * r4/r13/r5 track A/B/C. A nonzero r7 indicates an open strip. */
        "0: mov.w @r8+,r4\n\t"
        "fldi1 fr15\n\t"
        "cmp/pz r4\n\t"
        "bt.s 1f\n\t"
        " mov #5,r5\n\t"
        "neg r4,r4\n\t"
        "fneg fr15\n\t"
        "1: add #-2,r4\n\t"
        "cmp/pl r4\n\t"
        "bt.s 2f\n\t"
        " mov r4,r12\n\t"
        "bra 99f\n\t"
        " nop\n\t"
        "2: mov.w @r8,r4\n\t"
        "mov.w @(6,r8),r0\n\t"
        "extu.w r4,r4\n\t"
        "extu.w r0,r13\n\t"
        "shld r5,r4\n\t"
        "shld r5,r13\n\t"
        "add r10,r4\n\t"
        "add r10,r13\n\t"
        "mov r4,r0\n\t"
        "mov r13,r1\n\t"
        "add #4,r0\n\t"
        "add #4,r1\n\t"
        "fmov.s @r0+,fr13\n\t"
        "fmov.s @r1+,fr4\n\t"
        "fmov.s @r0,fr14\n\t"
        "fmov.s @r1,fr5\n\t"
        "mov #0,r6\n\t"
        "fsub fr4,fr13\n\t"
        "mov #0,r7\n\t"
        "fsub fr5,fr14\n\t"
        /* Keep B.xy and AB.xy across the loop. Round dx*ey before
         * fusing (-dy)*ex exactly as in the scalar winding test. */
        "3: mov.w @(12,r8),r0\n\t"
        "mov #5,r2\n\t"
        "extu.w r0,r5\n\t"
        "fldi0 fr11\n\t"
        "shld r2,r5\n\t"
        "add r10,r5\n\t"
        "mov r5,r3\n\t"
        "add #4,r3\n\t"
        "fmov.s @r3+,fr2\n\t"
        "fneg fr14\n\t"
        "fmov.s @r3,fr3\n\t"
        "fsub fr2,fr4\n\t"
        "fsub fr3,fr5\n\t"
        "fmov fr4,fr0\n\t"
        "mov.l @r4,r1\n\t"
        "fmul fr5,fr13\n\t"
        "mov.l @r13,r2\n\t"
        "mov.l @r5,r3\n\t"
        "fmac fr0,fr14,fr13\n\t"
        "fmov fr5,fr14\n\t"
        "fmul fr15,fr13\n\t"
        "fneg fr15\n\t"
        "fcmp/gt fr13,fr11\n\t"
        "fmov fr4,fr13\n\t"
        "bf.s 10f\n\t"
        " cmp/eq r1,r2\n\t"
        "bf 11f\n\t"
        "cmp/eq r2,r3\n\t"
        "bf 11f\n\t"
        "tst r7,r7\n\t"
        "bf.s 5f\n\t"
        " mov #0,r6\n\t"
        "mov r4,r3\n\t"
        "mov r8,r7\n\t"
        "bsr 40f\n\t"
        " mov #-32,r2\n\t"
        "5: mov r13,r3\n\t"
        "mov r8,r7\n\t"
        "add #6,r7\n\t"
        "bsr 40f\n\t"
        " mov #-32,r2\n\t"
        "bra 21f\n\t"
        " mov r13,r4\n\t"
        /* A back face closes the current interval and drops the cut. */
        "10: tst r7,r7\n\t"
        "bt.s 20f\n\t"
        " mov #0,r6\n\t"
        "bsr 38f\n\t"
        " nop\n\t"
        "bra 20f\n\t"
        " mov #0,r7\n\t"
        "20: mov r13,r4\n\t"
        "21: mov r5,r13\n\t"
        "add #6,r8\n\t"
        "fmov fr2,fr4\n\t"
        "dt r12\n\t"
        "bf.s 3b\n\t"
        " fmov fr3,fr5\n\t"
        "tst r7,r7\n\t"
        "bt 25f\n\t"
        "bsr 38f\n\t"
        " nop\n\t"
        "25: add #12,r8\n\t"
        "mov.l @(8,r11),r0\n\t"
        "dt r0\n\t"
        "bf.s 0b\n\t"
        " mov.l r0,@(8,r11)\n\t"
        "bra 99f\n\t"
        " nop\n\t"
        /* Emit B and close, or enter at 40 with the point, UV
         * address and command supplied by the caller. */
        "38: mov r8,r7\n\t"
        "mov r13,r3\n\t"
        "add #6,r7\n\t"
        "mov #-16,r2\n\t"
        "40: mov.l @r3+,r0\n\t"
        "shll16 r2\n\t"
        "shll2 r0\n\t"
        "shll8 r2\n\t"
        "mov.l @(r0,r11),r1\n\t"
        "mov.l r2,@r9\n\t"
        "mov.w @(2,r7),r0\n\t"
        "mov.l r1,@(24,r9)\n\t"
        "lds r0,fpul\n\t"
        "mov.l @r3+,r1\n\t"
        "float fpul,fr0\n\t"
        "mov.w @(4,r7),r0\n\t"
        "lds r0,fpul\n\t"
        "mov.l r1,@(4,r9)\n\t"
        "float fpul,fr1\n\t"
        "mov.l @r3+,r1\n\t"
        "fmul fr12,fr0\n\t"
        "mov.l @r3,r2\n\t"
        "fmul fr12,fr1\n\t"
        "mov.l r1,@(8,r9)\n\t"
        "mov #16,r0\n\t"
        "mov.l r2,@(12,r9)\n\t"
        "fmov.s fr0,@(r0,r9)\n\t"
        "add #4,r0\n\t"
        "fmov.s fr1,@(r0,r9)\n\t"
        "pref @r9\n\t"
        "rts\n\t"
        " add #32,r9\n\t"
        /* Adjacent splits share the last BC cut. An indexed stream
         * also retains the converted UVs of the shared corners. */
        "11: shll2 r1\n\t"
        "add r2,r2\n\t"
        "or r2,r1\n\t"
        "or r3,r1\n\t"
        "mov.l @(12,r11),r10\n\t"
        "shll2 r1\n\t"
        "add r1,r10\n\t"
        "tst r7,r7\n\t"
        "bt.s 12f\n\t"
        " mov.l r5,@(44,r11)\n\t"
        "bsr 38b\n\t"
        " nop\n\t"
        "12: mov.l r4,@(20,r11)\n\t"
        "mov.l r13,@(32,r11)\n\t"
        "mov r11,r4\n\t"
        "add #20,r4\n\t"
        "mov r4,r5\n\t"
        "tst r6,r6\n\t"
        "bt.s 13f\n\t"
        " add #36,r5\n\t"
        "mov.l @(36,r11),r0\n\t"
        "mov.l @(40,r11),r1\n\t"
        "mov.l r0,@(24,r11)\n\t"
        "mov.l r1,@(28,r11)\n\t"
        "mov.l @(48,r11),r0\n\t"
        "mov.l @(52,r11),r1\n\t"
        "mov.l r0,@(36,r11)\n\t"
        "mov.l r1,@(40,r11)\n\t"
        "bra 15f\n\t"
        " nop\n\t"
        "13: mov.w @(2,r8),r0\n\t"
        "lds r0,fpul\n\t"
        "float fpul,fr1\n\t"
        "mov.w @(4,r8),r0\n\t"
        "lds r0,fpul\n\t"
        "float fpul,fr0\n\t"
        "fmul fr12,fr1\n\t"
        "fmul fr12,fr0\n\t"
        "mov #24,r0\n\t"
        "fmov.s fr1,@(r0,r11)\n\t"
        "mov #28,r0\n\t"
        "fmov.s fr0,@(r0,r11)\n\t"
        "mov.w @(8,r8),r0\n\t"
        "lds r0,fpul\n\t"
        "float fpul,fr1\n\t"
        "mov.w @(10,r8),r0\n\t"
        "lds r0,fpul\n\t"
        "float fpul,fr0\n\t"
        "fmul fr12,fr1\n\t"
        "fmul fr12,fr0\n\t"
        "mov #36,r0\n\t"
        "fmov.s fr1,@(r0,r11)\n\t"
        "mov #40,r0\n\t"
        "fmov.s fr0,@(r0,r11)\n\t"
        "15: mov.w @(16,r8),r0\n\t"
        "lds r0,fpul\n\t"
        "float fpul,fr1\n\t"
        "mov.w @(14,r8),r0\n\t"
        "lds r0,fpul\n\t"
        "float fpul,fr0\n\t"
        "fmul fr12,fr1\n\t"
        "fmul fr12,fr0\n\t"
        "fmov.s fr1,@-r5\n\t"
        "fmov.s fr0,@-r5\n\t"
        "mov.l r8,@(56,r11)\n\t"
        "mov.l r12,@(60,r11)\n\t"
        "mov r4,r8\n\t"
        "mov r11,r7\n\t"
        "add #76,r7\n\t"
        "cmp/eq r6,r7\n\t"
        "bf 14f\n\t"
        "add #20,r7\n\t"
        "14: mov.l @(16,r11),r12\n\t"
        "mov.l @(4,r11),r13\n\t"
        "mov #72,r0\n\t"
        "mov #-32,r5\n\t"
        "fmov.s @(r0,r11),fr12\n\t"
        "shll16 r5\n\t"
        "shll8 r5\n\t"
        /* Keep the live AB slope and winding in fr13..15. Reuse the
         * strip registers for the plan and projection. All calls are local. */
        "bsr 10f\n\t"
        " mov.b @r10, r0\n\t"
        "mov.b @(3,r10), r0\n\t"
        "tst #1, r0\n\t"
        "bt 1f\n\t"
        "bsr 10f\n\t"
        " mov.b @(1,r10), r0\n\t"
        "bra 2f\n\t"
        " nop\n\t"
        "1: bsr 60f\n\t"
        " nop\n\t"
        "2: mov.b @(3,r10), r0\n\t"
        "tst #2, r0\n\t"
        "bt 3f\n\t"
        "bsr 21f\n\t"
        " nop\n\t"
        "bra 5f\n\t"
        " nop\n\t"
        "3: tst r6, r6\n\t"
        "bt.s 4f\n\t"
        " mov r6, r0\n\t"
        "mov r6, r1\n\t"
        "bsr 11f\n\t"
        " add #12, r0\n\t"
        "bra 5f\n\t"
        " nop\n\t"
        "4: mov r8, r0\n\t"
        "mov r8, r1\n\t"
        "mov #0, r4\n\t"
        "bsr 23f\n\t"
        " add #12, r1\n\t"
        "5: mov.b @(3,r10), r0\n\t"
        "tst #1, r0\n\t"
        "bt 6f\n\t"
        "bsr 60f\n\t"
        " nop\n\t"
        "bra 7f\n\t"
        " mov.l @r11, r13\n\t"
        "6: mov.l @r11, r13\n\t"
        "bsr 10f\n\t"
        " mov.b @(1,r10), r0\n\t"
        "7: mov #-16, r5\n\t"
        "shll16 r5\n\t"
        "shll8 r5\n\t"
        "bsr 10f\n\t"
        " mov.b @(2,r10), r0\n\t"
        "bra 30f\n\t"
        " nop\n\t"
        /* Original corner, or a saved cut with contiguous XYZUV. */
        "10: add r8, r0\n\t"
        "mov.l @r0+, r1\n\t"
        "add #4, r1\n\t"
        "11: mov.l @r1+, r2\n\t"
        "mov.l @r1+, r3\n\t"
        "mov.l r5, @r9\n\t"
        "mov.l r2, @(4,r9)\n\t"
        "mov.l @r1, r2\n\t"
        "mov.l r3, @(8,r9)\n\t"
        "mov.l @r0+, r3\n\t"
        "mov.l r2, @(12,r9)\n\t"
        "mov.l @r0, r2\n\t"
        "mov.l r3, @(16,r9)\n\t"
        "mov.l r13, @(24,r9)\n\t"
        "mov.l r2, @(20,r9)\n\t"
        "pref @r9\n\t"
        "rts\n\t"
        " add #32, r9\n\t"
        /* BC is the only cut that can be reused by a neighbour. */
        "60: tst #4, r0\n\t"
        "bt 22f\n\t"
        "21: mov r8, r0\n\t"
        "mov r8, r1\n\t"
        "add #12, r0\n\t"
        "add #24, r1\n\t"
        "bra 23f\n\t"
        " mov r7, r4\n\t"
        "22: mov r8, r0\n\t"
        "mov r8, r1\n\t"
        "add #24, r0\n\t"
        "mov #0, r4\n\t"
        "23: mov.l @r0+, r2\n\t"
        "mov.l @r1+, r3\n\t"
        "add #16, r2\n\t"
        "add #16, r3\n\t"
        "fmov.s @r2+, fr0\n\t"
        "fmov.s @r3+, fr4\n\t"
        "fmov fr0, fr6\n\t"
        "fsub fr4, fr6\n\t"
        "fmov.s @r2+, fr1\n\t"
        "fmov.s @r3+, fr4\n\t"
        "fdiv fr6, fr0\n\t"
        "fmov.s @r2+, fr2\n\t"
        "fmov.s @r3+, fr5\n\t"
        "fmov.s @r2, fr3\n\t"
        "fmov.s @r3, fr6\n\t"
        "fmov.s @r0+, fr7\n\t"
        "fsub fr3, fr6\n\t"
        "fmov.s @r1+, fr9\n\t"
        "fsub fr1, fr4\n\t"
        "fmov.s @r0, fr8\n\t"
        "fmac fr0, fr6, fr3\n\t"
        "fmov.s @r1, fr10\n\t"
        "fsub fr2, fr5\n\t"
        "fsub fr7, fr9\n\t"
        "fcmp/gt fr12, fr3\n\t"
        "bf.s 1f\n\t"
        " fldi1 fr11\n\t"
        "fdiv fr3, fr11\n\t"
        "1: fsub fr8, fr10\n\t"
        "fmov.s @r12+, fr3\n\t"
        "fmac fr0, fr4, fr1\n\t"
        "fmov.s @r12+, fr6\n\t"
        "fmac fr0, fr5, fr2\n\t"
        "fmov.s @r12+, fr4\n\t"
        "fmac fr0, fr9, fr7\n\t"
        "fmov.s @r12, fr5\n\t"
        "fmac fr0, fr10, fr8\n\t"
        "fmul fr3, fr1\n\t"
        "fmul fr6, fr2\n\t"
        "add #24, r9\n\t"
        "fmov fr11, fr0\n\t"
        "mov.l r13, @r9\n\t"
        "tst r4, r4\n\t"
        "fmac fr0, fr1, fr4\n\t"
        "fmac fr0, fr2, fr5\n\t"
        "bt 2f\n\t"
        "add #20, r4\n\t"
        "fmov.s fr8, @-r4\n\t"
        "fmov.s fr7, @-r4\n\t"
        "fmov.s fr0, @-r4\n\t"
        "fmov.s fr5, @-r4\n\t"
        "fmov.s fr4, @-r4\n\t"
        "2: fmov.s fr8, @-r9\n\t"
        "fmov.s fr7, @-r9\n\t"
        "fmov.s fr0, @-r9\n\t"
        "fmov.s fr5, @-r9\n\t"
        "fmov.s fr4, @-r9\n\t"
        "mov.l r5, @-r9\n\t"
        "pref @r9\n\t"
        "add #-12, r12\n\t"
        "rts\n\t"
        " add #32, r9\n\t"
        "30:\n\t"
        "mov #64,r0\n\t"
        "mov.l @(r0,r11),r10\n\t"
        "mov #68,r0\n\t"
        "fmov.s @(r0,r11),fr12\n\t"
        "mov.l @(56,r11),r8\n\t"
        "mov.l @(60,r11),r12\n\t"
        "mov.l @(32,r11),r13\n\t"
        "mov r7,r6\n\t"
        "mov.l @(44,r11),r5\n\t"
        "mov r5,r3\n\t"
        "add #4,r3\n\t"
        "fmov.s @r3+,fr2\n\t"
        "fmov.s @r3,fr3\n\t"
        "bra 20b\n\t"
        " mov #0,r7\n\t"
        "99:\n\t"
        : "+r"(src), "+r"(dst), "+r"(base), "+f"(unit)
        : "r"(state)
        : "r0", "r1", "r2", "r3", "r4", "r5", "r6", "r7", "r12", "r13",
          "pr", "t", "fpul", "memory", "fr0", "fr1", "fr2", "fr3", "fr4",
          "fr5", "fr6", "fr7", "fr8", "fr9", "fr10", "fr11", "fr13", "fr14",
          "fr15");
    return dst;
}
#endif

static inline uint32_t *shine_sq_emit_cel_strips(uint32_t *sq,
    const ShineCelPoint *vertices, const int16_t *p, unsigned strips, float scale,
    const uint32_t colors[2], const ShineProjection *view)
{
#if defined(__sh__) && defined(__OPTIMIZE__)
    ShineCelIndexed work;
    work.base = vertices;
    work.unit = scale;
    work.limit = 1.0e-5f;
    return shine_sq_cel_kernel(sq, p, vertices, scale, &work.head, colors, strips, view);
#else
    return shine_sq_emit_cel_strips_scalar(sq, vertices, p, strips, scale, colors, view);
#endif
}

/* Uniform-color strips, with either bare indices or index/U/V triples.
 * Signed lengths give the initial winding. Emit each front-facing interval
 * as one strip and retain the shared edge at a restart. Input must be
 * clear of the near plane. Reserve three packets per triangle. */
static inline uint32_t *shine_sq_unlit_corner(uint32_t *sq, uint32_t cmd,
    const ShineCelPoint *pt, uint32_t color, const int16_t *idx, float unit)
{
    return unit ? shine_sq_emit_vtx(sq, cmd, pt->sx, pt->sy, pt->ooz,
                                   idx[1] * unit, idx[2] * unit, color)
                : shine_sq_emit_vtx_plain_pos(sq, cmd, &pt->sx, color);
}

static inline uint32_t *shine_sq_emit_unlit_scalar(uint32_t *sq,
    const ShineCelPoint *points, const int16_t *indices, unsigned strips,
    uint32_t color, float unit)
{
    const unsigned step = unit ? 3 : 1;
    while (strips--) {
        int length = *indices++;
        float winding = length < 0 ? -1.0f : 1.0f;
        int n = (length < 0 ? -length : length) - 2;
        if (n <= 0)
            break;
        const ShineCelPoint *a = points + (uint16_t)indices[0];
        const ShineCelPoint *b = points + (uint16_t)indices[step];
        float dx = a->sx - b->sx, dy = a->sy - b->sy;
        bool active = false;
        do {
            const ShineCelPoint *c = points + (uint16_t)indices[2 * step];
            float ex = shz_opaquef(b->sx - c->sx);
            float ey = shz_opaquef(b->sy - c->sy);
            if ((dy * -ex + dx * ey) * winding < 0.0f) {
                if (!active)
                    sq = shine_sq_unlit_corner(sq, SHINE_PVR_VERTEX, a, color, indices, unit);
                sq = shine_sq_unlit_corner(sq, SHINE_PVR_VERTEX, b, color, indices + step, unit);
                active = true;
            } else if (active) {
                sq = shine_sq_unlit_corner(sq, SHINE_PVR_EOL, b, color, indices + step, unit);
                active = false;
            }
            dx = ex;
            dy = ey;
            winding = -winding;
            a = b;
            b = c;
            indices += step;
        } while (--n);
        if (active)
            sq = shine_sq_unlit_corner(sq, SHINE_PVR_EOL, b, color, indices + step, unit);
        indices += 2 * step;
    }
    return sq;
}

/* The front-face loop is identical for outlines and textured unlit
 * surfaces. Only fetch UVs for corners which survive winding tests. */
SHINE_SQ_INLINE uint32_t *shine_sq_unlit_kernel(uint32_t *sq,
    const ShineCelPoint *points, const int16_t *indices, unsigned strips,
    uint32_t color, float unit, int textured)
{
#if defined(__sh__) && defined(__OPTIMIZE__)
    if (!strips)
        return sq;
    /* On entry to a write src addresses C.u. A and B trail by two
     * and one triples. The last EOL writes C before advancing. */
#define SHINE_UNLIT_WRITE(xyz, cmd, delta)                                   \
    ".if %O[tex]\n\t"                                                        \
    "mov %[src],r5\n\t"                                                      \
    "add #" delta ",r5\n\t"                                                  \
    "mov.w @r5+,r6\n\t"                                                      \
    "lds r6,fpul\n\t"                                                        \
    "mov.w @r5,r6\n\t"                                                       \
    "float fpul,fr8\n\t"                                                     \
    "lds r6,fpul\n\t"                                                        \
    "mov %[dst],r5\n\t"                                                      \
    "float fpul,fr9\n\t"                                                     \
    "add #24,r5\n\t"                                                         \
    "fmul %[unit],fr8\n\t"                                                   \
    "mov.l %[paint],@r5\n\t"                                                 \
    "fmul %[unit],fr9\n\t"                                                   \
    "mov.l " cmd ",@%[dst]\n\t"                                              \
    "mov.l @(0," xyz "),r6\n\t"                                              \
    "fmov.s fr9,@-r5\n\t"                                                    \
    "fmov.s fr8,@-r5\n\t"                                                    \
    "mov.l @(4," xyz "),r5\n\t"                                              \
    "mov.l r6,@(4,%[dst])\n\t"                                               \
    "mov.l @(8," xyz "),r6\n\t"                                              \
    "mov.l r5,@(8,%[dst])\n\t"                                               \
    "mov.l r6,@(12,%[dst])\n\t"                                              \
    ".else\n\t"                                                              \
    "mov.l @(0," xyz "),r5\n\t"                                              \
    "mov.l @(4," xyz "),r6\n\t"                                              \
    "mov.l " cmd ",@%[dst]\n\t"                                              \
    "mov.l r5,@(4,%[dst])\n\t"                                               \
    "mov.l @(8," xyz "),r5\n\t"                                              \
    "mov.l r6,@(8,%[dst])\n\t"                                               \
    "mov.l %[paint],@(24,%[dst])\n\t"                                        \
    "mov.l r5,@(12,%[dst])\n\t"                                              \
    ".endif\n\t"                                                             \
    "pref @%[dst]\n\t"                                                       \
    "add #32,%[dst]\n\t"
    __asm__ volatile(
        "fldi0 fr11\n\t"
        "mov #5,r4\n\t"
        "0: mov.w @%[src]+,r0\n\t"
        "fldi1 fr10\n\t"
        "cmp/pz r0\n\t"
        "bt 1f\n\t"
        "neg r0,r0\n\t"
        "fneg fr10\n\t"
        "1: add #-2,r0\n\t"
        "cmp/pl r0\n\t"
        "bt 10f\n\t"
        "bra 9f\n\t"
        " nop\n\t"
        "10: mov.w @%[src]+,r1\n\t"
        ".if %O[tex]\n\t"
        "add #4,%[src]\n\t"
        ".endif\n\t"
        "mov.w @%[src]+,r2\n\t"
        "extu.w r1,r1\n\t"
        "extu.w r2,r2\n\t"
        "shld r4,r1\n\t"
        "shld r4,r2\n\t"
        "add %[base],r1\n\t"
        "add %[base],r2\n\t"
        "mov r1,r5\n\t"
        "mov r2,r6\n\t"
        "fmov.s @r5+,fr2\n\t"
        "fmov.s @r6+,fr4\n\t"
        "fmov.s @r5,fr3\n\t"
        "fmov.s @r6,fr5\n\t"
        "fsub fr4,fr2\n\t"
        "fsub fr5,fr3\n\t"
        /* A/B in r1/r2 point at sx. A zero r1 means an open strip.
         * Keep AB and B.xy in fr2..5, C.xy in fr6..7. */
        "2:\n\t"
        ".if %O[tex]\n\t"
        "add #4,%[src]\n\t"
        ".endif\n\t"
        "mov.w @%[src]+,r3\n\t"
        "extu.w r3,r3\n\t"
        "shld r4,r3\n\t"
        "add %[base],r3\n\t"
        "mov r3,r5\n\t"
        "fmov.s @r5+,fr6\n\t"
        "fneg fr3\n\t"
        "fmov.s @r5,fr7\n\t"
        "fsub fr6,fr4\n\t"
        "fsub fr7,fr5\n\t"
        "fmov fr4,fr0\n\t"
        "fmul fr5,fr2\n\t"
        "fmac fr0,fr3,fr2\n\t"
        "fmov fr5,fr3\n\t"
        "fmul fr10,fr2\n\t"
        "fneg fr10\n\t"
        "fcmp/gt fr2,fr11\n\t"
        "bf.s 4f\n\t"
        " tst r1,r1\n\t"
        "bt 3f\n\t"
        SHINE_UNLIT_WRITE("r1", "%[vertex]", "-12")
        "mov #0,r1\n\t"
        "3:\n\t"
        SHINE_UNLIT_WRITE("r2", "%[vertex]", "-6")
        "bra 6f\n\t"
        " mov r3,r2\n\t"
        "4: bf 5f\n\t"
        SHINE_UNLIT_WRITE("r2", "%[end]", "-6")
        "5: mov r2,r1\n\t"
        "mov r3,r2\n\t"
        "6: fmov fr4,fr2\n\t"
        "fmov fr6,fr4\n\t"
        "dt r0\n\t"
        "bf.s 2b\n\t"
        " fmov fr7,fr5\n\t"
        "tst r1,r1\n\t"
        "bf 8f\n\t"
        SHINE_UNLIT_WRITE("r2", "%[end]", "0")
        "8: dt %[strips]\n\t"
        ".if %O[tex]\n\t"
        "add #4,%[src]\n\t"
        "bt 9f\n\t"
        "bra 0b\n\t"
        " nop\n\t"
        ".else\n\t"
        "bf 0b\n\t"
        ".endif\n\t"
        "9:\n\t"
        : [dst] "+&r"(sq), [src] "+&r"(indices), [strips] "+&r"(strips)
        : [base] "r"(&points->sx), [paint] "r"(color),
          [vertex] "r"(SHINE_PVR_VERTEX), [end] "r"(SHINE_PVR_EOL),
          [tex] "i"(textured), [unit] "f"(unit)
        : "r0", "r1", "r2", "r3", "r4", "r5", "r6", "t", "fpul", "memory",
          "fr0", "fr2", "fr3", "fr4", "fr5", "fr6", "fr7", "fr8", "fr9", "fr10", "fr11");
#undef SHINE_UNLIT_WRITE
    return sq;
#else
    return shine_sq_emit_unlit_scalar(sq, points, indices, strips, color, textured ? unit : 0.f);
#endif
}

static inline uint32_t *shine_sq_emit_outline(uint32_t *sq,
    const ShineCelPoint *points, const int16_t *indices, unsigned strips, uint32_t color)
{
    return shine_sq_unlit_kernel(sq, points, indices, strips, color, 0.f, 0);
}

/* Textured triples require a nonzero UV scale. */
static inline uint32_t *shine_sq_emit_unlit_uv(uint32_t *sq,
    const ShineCelPoint *points, const int16_t *indices, unsigned strips,
    uint32_t color, float unit)
{
    return shine_sq_unlit_kernel(sq, points, indices, strips, color, unit, 1);
}

#endif
