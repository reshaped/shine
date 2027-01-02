#ifndef SHINE_PVR_LIT_H
#define SHINE_PVR_LIT_H

#include <shine/project.h>
#include <shine/pvr/sq.h>
#include <shine/pvr/uv16.h>

// A corner names a point from shine_project_lit, so that strips and UV seams
// can share it.
// command is the upper half of SHINE_PVR_VERTEX or SHINE_PVR_EOL.
typedef struct ShineLitCorner {
    uint16_t point, command;
    int16_t u, v;
} ShineLitCorner;

// Send count corners, one packet each, after an intensity header. Points hold
// x, y, 1/z and intensity. Nothing is checked.
static inline uint32_t *shine_sq_emit_lit_corners(uint32_t *sq, const float *points,
                                                  const ShineLitCorner *corners,
                                                  unsigned count, float uv_scale)
{
    for (unsigned i = 0; i < count; ++i) {
        const ShineLitCorner *corner = corners + i;
        const float *p = points + 4u * corner->point;
        sq = shine_sq_emit_vtx_intens(sq, (uint32_t)corner->command << 16,
                                      p[0], p[1], p[2], corner->u * uv_scale,
                                      corner->v * uv_scale, p[3], p[3] - 1.0f);
    }
    return sq;
}

// A ShineLitCorner in 8 bytes with float UVs. The low 12 bits of u hold the
// point's byte offset and those of v the command, so a UV must leave them
// clear. Every k/1024 with |k| < 4096 does.
typedef struct ShineLitSample {
    uint32_t u_point, v_command;
} ShineLitSample;

// A point index above 255 or an unrepresentable UV leaves *sample unchanged.
static inline bool shine_lit_sample(ShineLitSample *sample, unsigned point,
                                    bool end, float u, float v)
{
    uint32_t a = shine_f32_bits(u), b = shine_f32_bits(v);
    if (point >= 256u || ((a | b) & 4095u))
        return false;
    sample->u_point = a | (point << 4);
    sample->v_command = b | ((end ? SHINE_PVR_EOL : SHINE_PVR_VERTEX) >> 20);
    return true;
}

// Each sample consumes one 32-byte slot. Samples and projected XYZI
// records must be word aligned. The caller validates point indices.
static inline uint32_t *shine_sq_emit_lit_samples(uint32_t *sq, const float *points,
                                                  const ShineLitSample *samples,
                                                  unsigned count)
{
#ifdef __sh__
    if (count) {
        unsigned u, v, p, cmd;
        __asm__ volatile(
            "fldi1 fr5\n\t"
            "1: mov.l @%[src]+, %[u]\n\t"
            "mov.l @%[src]+, %[v]\n\t"
            "mov %[u], %[p]\n\t"
            "and %[mask], %[p]\n\t"
            "xor %[p], %[u]\n\t"
            "add %[base], %[p]\n\t"
            "fmov.s @%[p]+, fr0\n\t"
            "mov %[v], %[cmd]\n\t"
            "fmov.s @%[p]+, fr1\n\t"
            "and %[mask], %[cmd]\n\t"
            "fmov.s @%[p]+, fr2\n\t"
            "xor %[cmd], %[v]\n\t"
            "fmov.s @%[p], fr3\n\t"
            "shld %[shift], %[cmd]\n\t"
            "mov.l %[u], @(16, %[dst])\n\t"
            "fmov fr3, fr4\n\t"
            "mov.l %[v], @(20, %[dst])\n\t"
            "fsub fr5, fr4\n\t"
            "add #32, %[dst]\n\t"
            "dt %[n]\n\t"
            "fmov.s fr4, @-%[dst]\n\t"
            "fmov.s fr3, @-%[dst]\n\t"
            "add #-8, %[dst]\n\t"
            "fmov.s fr2, @-%[dst]\n\t"
            "fmov.s fr1, @-%[dst]\n\t"
            "fmov.s fr0, @-%[dst]\n\t"
            "mov.l %[cmd], @-%[dst]\n\t"
            "pref @%[dst]\n\t"
            "bf.s 1b\n\t"
            " add #32, %[dst]"
            : [src] "+&r"(samples), [dst] "+&r"(sq), [n] "+&r"(count),
              [u] "=&r"(u), [v] "=&r"(v), [p] "=&r"(p), [cmd] "=&r"(cmd)
            : [base] "r"(points), [mask] "r"(4095u), [shift] "r"(20)
            : "fr0", "fr1", "fr2", "fr3", "fr4", "fr5", "t", "memory");
    }
#else
    for (; count; --count, ++samples) {
        uint32_t a = samples->u_point, b = samples->v_command;
        const float *p = points + ((a & 4095u) >> 2);
        uint32_t command = b << 20;
        a &= ~4095u;
        b &= ~4095u;
        float u = shine_bits_f32(a), v = shine_bits_f32(b);
        sq = shine_sq_emit_vtx_intens(sq, command, p[0], p[1], p[2], u, v,
                                      p[3], p[3] - 1.0f);
    }
#endif
    return sq;
}

// src holds strips: a count, then that many point indices, each followed by
// two int16_t UVs if textured. The sign of a count is ignored. A strip with
// fewer than three corners ends the call, leaving earlier packets written. One
// packet a corner. Points must be past the near plane.
static inline uint32_t *shine_sq_emit_lit_strips(uint32_t *sq, const float *points,
                                                 const int16_t *src, unsigned strips,
                                                 bool textured, float uv_scale)
{
    while (strips--) {
        int length = *src++;
        unsigned n = (unsigned)(length < 0 ? -length : length);
        if (n < 3)
            break;
#ifdef __sh__
        // Six bytes per textured corner. Alternate the point loads with
        // signed UV conversion. DT supplies both the EOL bit and the
        // loop branch. The instructions in between preserve T.
        if (textured) {
            unsigned p, cmd, t;
            __asm__ volatile(
                "fldi1 fr7\n\t"
                "1: mov.w @%[src]+, %[p]\n\t"
                "mov.w @%[src]+, %[t]\n\t"
                "extu.w %[p], %[p]\n\t"
                "lds %[t], fpul\n\t"
                "shld %[stride], %[p]\n\t"
                "mov.w @%[src]+, %[t]\n\t"
                "float fpul, fr5\n\t"
                "add %[base], %[p]\n\t"
                "lds %[t], fpul\n\t"
                "fmov.s @%[p]+, fr0\n\t"
                "float fpul, fr6\n\t"
                "fmov.s @%[p]+, fr1\n\t"
                "fmul %[scale], fr5\n\t"
                "fmov.s @%[p]+, fr2\n\t"
                "fmul %[scale], fr6\n\t"
                "fmov.s @%[p], fr3\n\t"
                "dt %[n]\n\t"
                "movt %[cmd]\n\t"
                "fmov fr3, fr4\n\t"
                "shld %[shift], %[cmd]\n\t"
                "fsub fr7, fr4\n\t"
                "or %[vertex], %[cmd]\n\t"
                "add #32, %[dst]\n\t"
                "fmov.s fr4, @-%[dst]\n\t"
                "fmov.s fr3, @-%[dst]\n\t"
                "fmov.s fr6, @-%[dst]\n\t"
                "fmov.s fr5, @-%[dst]\n\t"
                "fmov.s fr2, @-%[dst]\n\t"
                "fmov.s fr1, @-%[dst]\n\t"
                "fmov.s fr0, @-%[dst]\n\t"
                "mov.l %[cmd], @-%[dst]\n\t"
                "pref @%[dst]\n\t"
                "bf.s 1b\n\t"
                " add #32, %[dst]"
                : [src] "+&r"(src), [dst] "+&r"(sq), [n] "+&r"(n),
                  [p] "=&r"(p), [cmd] "=&r"(cmd), [t] "=&r"(t)
                : [base] "r"(points), [stride] "r"(4), [shift] "r"(28),
                  [vertex] "r"(SHINE_PVR_VERTEX), [scale] "f"(uv_scale)
                : "fr0", "fr1", "fr2", "fr3", "fr4", "fr5", "fr6", "fr7",
                  "fpul", "t", "memory");
            continue;
        }
#endif
        while (n) {
            const float *p = points + 4u * (uint16_t)*src++;
            float u = 0.0f, v = 0.0f;
            if (textured) {
                u = src[0] * uv_scale;
                v = src[1] * uv_scale;
                src += 2;
            }
            uint32_t cmd = --n ? SHINE_PVR_VERTEX : SHINE_PVR_EOL;
            sq = shine_sq_emit_vtx_intens(sq, cmd, p[0], p[1], p[2], u, v,
                                          p[3], p[3] - 1.0f);
        }
    }
    return sq;
}

static inline uint32_t *shine_sq_gloss_corner(uint32_t *sq, const ShineGlossPoint *p,
    uint32_t command, float ambient)
{
    float i = ambient + p->inten;
    return shine_sq_emit_vtx_intens(sq, command, p->x, p->y, p->ooz, 0.0f, 0.0f,
                                    i < ambient ? ambient : i, p->spec);
}

// Send untextured strips of glossy points, past the near plane, under an
// untextured intensity header without hardware winding culling. Untextured
// polygons ignore the specular word. mirror must be +1 or
// -1. A negative count reverses the winding, and so does mirror = -1. A strip
// with fewer than three corners ends the call, leaving earlier packets written.
// Back faces are dropped in software, which splits strips. Allow three packets
// a triangle.
static inline uint32_t *shine_sq_emit_gloss_strips(uint32_t *sq,
    const ShineGlossPoint *points, const int16_t *src, unsigned strips,
    float ambient, float mirror)
{
    while (strips--) {
        int length = *src++;
        float winding = length < 0 ? -mirror : mirror;
        int n = (length < 0 ? -length : length) - 2;
        if (n <= 0)
            break;
        const ShineGlossPoint *a = points + (uint16_t)*src++;
        const ShineGlossPoint *b = points + (uint16_t)*src++;
        float dx = a->x - b->x, dy = a->y - b->y;
        bool active = false;
        do {
            const ShineGlossPoint *c = points + (uint16_t)*src++;
            float ex = b->x - c->x, ey = b->y - c->y;
            float area = shz_fmaf(-ex, dy, shz_opaquef(dx * ey));
            if (area * winding < 0.0f) {
                if (!active)
                    sq = shine_sq_gloss_corner(sq, a, SHINE_PVR_VERTEX, ambient);
                sq = shine_sq_gloss_corner(sq, b, SHINE_PVR_VERTEX, ambient);
                active = true;
            } else if (active) {
                sq = shine_sq_gloss_corner(sq, b, SHINE_PVR_EOL, ambient);
                active = false;
            }
            a = b;
            b = c;
            dx = ex;
            dy = ey;
            winding = -winding;
        } while (--n);
        if (active)
            sq = shine_sq_gloss_corner(sq, b, SHINE_PVR_EOL, ambient);
    }
    return sq;
}

static inline uint32_t *shine_sq_env_corner(uint32_t *sq, const ShineGlossPoint *p,
    uint32_t command, float ambient)
{
    float i = ambient + p->inten;
    float spec = p->spec > 0.0f ? p->spec : 0.0f;
    float u = 0.5f + 0.5f * p->nx;
    float v = 0.5f - 0.5f * p->ny;
    return shine_sq_emit_vtx_intens(sq, command, p->x, p->y, p->ooz, u, v,
                                    i < ambient ? ambient : i, spec);
}

// As shine_sq_emit_gloss_strips, mapping nx and ny to reflection UVs and
// clamping negative spec to 0. Emit after shine_sq_emit_intensity_offset_header
// with 32-bit UVs and no hardware winding culling (SHINE_DOUBLE_SIDED).
static inline uint32_t *shine_sq_emit_env_strips(uint32_t *sq,
    const ShineGlossPoint *points, const int16_t *src, unsigned strips,
    float ambient, float mirror)
{
    while (strips--) {
        int length = *src++;
        float winding = length < 0 ? -mirror : mirror;
        int n = (length < 0 ? -length : length) - 2;
        if (n <= 0)
            break;
        const ShineGlossPoint *a = points + (uint16_t)*src++;
        const ShineGlossPoint *b = points + (uint16_t)*src++;
        float dx = a->x - b->x, dy = a->y - b->y;
        bool active = false;
        do {
            const ShineGlossPoint *c = points + (uint16_t)*src++;
            float ex = b->x - c->x, ey = b->y - c->y;
            float area = shz_fmaf(-ex, dy, shz_opaquef(dx * ey));
            if (area * winding < 0.0f) {
                if (!active)
                    sq = shine_sq_env_corner(sq, a, SHINE_PVR_VERTEX, ambient);
                sq = shine_sq_env_corner(sq, b, SHINE_PVR_VERTEX, ambient);
                active = true;
            } else if (active) {
                sq = shine_sq_env_corner(sq, b, SHINE_PVR_EOL, ambient);
                active = false;
            }
            a = b;
            b = c;
            dx = ex;
            dy = ey;
            winding = -winding;
        } while (--n);
        if (active)
            sq = shine_sq_env_corner(sq, b, SHINE_PVR_EOL, ambient);
    }
    return sq;
}

// As shine_sq_emit_env_strips, reading bytes of unsigned length-prefixed
// uint8_t index strips. The unsigned length never reverses winding. A strip
// shorter than three corners or truncated by bytes ends the call, leaving
// earlier packets written.
static inline uint32_t *shine_sq_emit_env_u8_strips(uint32_t *sq,
    const ShineGlossPoint *points, const uint8_t *src, unsigned bytes,
    float ambient, float mirror)
{
    const uint8_t *end = src + bytes;
    while (src < end) {
        unsigned len = *src++;
        if (len < 3 || len > (unsigned)(end - src))
            break;
        float winding = mirror;
        unsigned n = len - 2;
        const ShineGlossPoint *a = points + *src++;
        const ShineGlossPoint *b = points + *src++;
        float dx = a->x - b->x, dy = a->y - b->y;
        bool active = false;
        do {
            const ShineGlossPoint *c = points + *src++;
            float ex = b->x - c->x, ey = b->y - c->y;
            float area = shz_fmaf(-ex, dy, shz_opaquef(dx * ey));
            if (area * winding < 0.0f) {
                if (!active)
                    sq = shine_sq_env_corner(sq, a, SHINE_PVR_VERTEX, ambient);
                sq = shine_sq_env_corner(sq, b, SHINE_PVR_VERTEX, ambient);
                active = true;
            } else if (active) {
                sq = shine_sq_env_corner(sq, b, SHINE_PVR_EOL, ambient);
                active = false;
            }
            a = b;
            b = c;
            dx = ex;
            dy = ey;
            winding = -winding;
        } while (--n);
        if (active)
            sq = shine_sq_env_corner(sq, b, SHINE_PVR_EOL, ambient);
    }
    return sq;
}

#endif
