#ifndef SHINE_PVR_STRIP_H
#define SHINE_PVR_STRIP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sh4zam/shz_cdefs.h>
#include <sh4zam/shz_mem.h>
#include <sh4zam/shz_scalar.h>
#include <shine/pvr/packet.h>
#include <shine/transfer.h>

// Records start with screen X, Y, and 1/Z. Trailing words hold packed ARGB,
// scalar intensity (with highlights above 1), or signed two-sided light.
typedef enum {
    SHINE_PVR_PACKED_COLORS,
    SHINE_PVR_INTENSITY,
    SHINE_PVR_SIGNED_LIGHT
} ShinePvrShading;

// Interleaved records can start before screen X. A signed index selects
// the record relative to vertices, then x_offset locates the projected point.
typedef struct {
    const void *vertices;
    size_t stride, x_offset; // byte stride and offset of screen x
    float uv_scale;
    float ambient;
    ShinePvrShading shading;
} ShinePvrStrip;

static inline const float *shine_pvr_strip_point(const ShinePvrStrip *strip,
                                                  int16_t index)
{
    const unsigned char *base = (const unsigned char *)strip->vertices;
    const unsigned char *record = base + index * (ptrdiff_t)strip->stride;
    return (const float *)(record + strip->x_offset);
}

// A corner with a valid tile address also rules out a shared outside
// edge. Unsigned order excludes negative coordinates and nonfinite
// values before converting pixels to tile indices.
SHZ_FORCE_INLINE bool shine_pvr_tile_point(const float *p, float width, float height)
{
    const shz_alias_uint32_t *words = (const shz_alias_uint32_t *)p;
    return words[0] < SHZ_CONVERT(uint32_t, width) &&
           words[1] < SHZ_CONVERT(uint32_t, height);
}

// A strip crossing the eye can project onto opposite sides of the screen.
// Compare each vertex to the four side planes before clipping at Z = 1.
// Multiplying a screen inequality by negative Z reverses its direction.
// If one plane excludes every vertex it excludes the cut points too.
//
// Allow sixteen pixels for reconstruction and interpolation at the near
// plane. Leave long edges and extreme projections to the full clipper.
static inline bool shine_pvr_crossing_outside(const ShinePvrStrip *strip,
    const int16_t *corners, size_t count, float width, float height)
{
    unsigned common = 15;
    for (size_t i = 0; i < count; ++i) {
        const float *p = shine_pvr_strip_point(strip, corners[3 * i]);
        const shz_alias_uint32_t *words = (const shz_alias_uint32_t *)p;
        uint32_t depth = words[2] & 0x7fffffff;
        if (depth < SHZ_CONVERT(uint32_t, 1.0f / 256) ||
            depth >= SHZ_CONVERT(uint32_t, 256.0f) ||
            (words[0] & 0x7fffffff) >= SHZ_CONVERT(uint32_t, 16384.0f) ||
            (words[1] & 0x7fffffff) >= SHZ_CONVERT(uint32_t, 16384.0f))
            return false;
        float x = p[0], y = p[1];
        if (p[2] > 0) {
            common &= (x < -16) | ((x > width + 16) << 1) |
                      ((y < -16) << 2) | ((y > height + 16) << 3);
        } else {
            common &= (x > 16) | ((x < width - 16) << 1) |
                      ((y > 16) << 2) | ((y < height - 16) << 3);
        }
        if (!common)
            return false;
    }
    return count != 0;
}

// Test projected strips only after near clipping. A single screen edge
// must exclude every corner by more than two pixels. Keep extreme
// projections and stop at the first corner inside the viewport.
static inline __attribute__((always_inline)) bool
shine_pvr_strip_outside(const ShinePvrStrip *strip, const int16_t *corners,
                        size_t count, float width, float height)
{
    if (!count)
        return false;
    const float *first = shine_pvr_strip_point(strip, corners[0]);
    if (shine_pvr_tile_point(first, width, height))
        return false;
    for (unsigned axis = 0; axis < 2; ++axis) {
        float edge = (axis ? height : width) + 2.0f;
        float low, high;
        if (first[axis] < -2.0f) {
            low = -32000.0f;
            high = -2.0f;
        } else if (first[axis] > edge) {
            low = edge;
            high = 32000.0f;
        } else {
            continue;
        }
        size_t i;
        for (i = 0; i < count; ++i) {
            const float *p = shine_pvr_strip_point(strip, corners[3 * i]);
            if (!(p[axis] > low && p[axis] < high &&
                  __builtin_fabsf(p[axis ^ 1]) < 32000.0f))
                break;
        }
        if (i == count)
            return true;
    }
    return false;
}

// Use the same four point addresses for the viewport test, winding and
// submission. Check the projection range only on a shared outside edge.
static inline __attribute__((always_inline)) bool
shine_pvr_quad_outside(const float *a, const float *b, const float *c,
                       const float *d, float width, float height)
{
    float right = width + 2.0f, bottom = height + 2.0f;
    if (!((a[0] < -2 && b[0] < -2 && c[0] < -2 && d[0] < -2) ||
          (a[0] > right && b[0] > right && c[0] > right && d[0] > right) ||
          (a[1] < -2 && b[1] < -2 && c[1] < -2 && d[1] < -2) ||
          (a[1] > bottom && b[1] > bottom && c[1] > bottom && d[1] > bottom)))
        return false;
    return shz_fabsf(a[0]) < 32000.0f && shz_fabsf(a[1]) < 32000.0f &&
           shz_fabsf(b[0]) < 32000.0f && shz_fabsf(b[1]) < 32000.0f &&
           shz_fabsf(c[0]) < 32000.0f && shz_fabsf(c[1]) < 32000.0f &&
           shz_fabsf(d[0]) < 32000.0f && shz_fabsf(d[1]) < 32000.0f;
}

// Copy projected coordinates and packed colors with word moves. SH-4 can
// address these fields by displacement. Computed lighting stays in the FPU.
// The output packet must be separate from the point and UV streams.
static inline __attribute__((always_inline)) void
shine_pvr_uv_corner(ShinePvrVertex *SHZ_RESTRICT out, const ShinePvrStrip *strip,
                    const float *vertex, const int16_t *uv, bool back,
                    uint32_t flags)
{
    const shz_alias_uint32_t *words = (const shz_alias_uint32_t *)vertex;
    float u = uv[0] * strip->uv_scale;
    float v = uv[1] * strip->uv_scale;
#if SHZ_BACKEND == SHZ_SH4
    out = (ShinePvrVertex *)__builtin_assume_aligned(out, 32);
    if (strip->shading == SHINE_PVR_PACKED_COLORS) {
        shz_vec3_t p = shine_load3(vertex);
        uint32_t argb = words[3];
        uint32_t oargb = words[4];
        uint32_t *dst = (uint32_t *)out;
        uint32_t *cur = dst + 6;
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
            : [p] "+&r"(cur), "=m"(*out)
            : [d] "r"(dst), [x] "f"(p.x), [y] "f"(p.y), [inv] "f"(p.z),
              [u] "f"(u), [v] "f"(v),
              [argb] "r"(argb), [oargb] "r"(oargb), [cmd] "r"(flags));
        return;
    }
    shz_vec4_t p = shine_load4(vertex);
    float base, off;
    if (strip->shading == SHINE_PVR_SIGNED_LIGHT) {
        base = (back ? -p.w : p.w) + strip->ambient;
        if (base < strip->ambient)
            base = strip->ambient;
        off = back ? -vertex[4] : vertex[4];
    } else {
        base = p.w;
        off = p.w - 1.0f;
    }
    uint32_t *end = (uint32_t *)(out + 1);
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
        : [p] "+&r"(end), "=m"(*out)
        : [x] "f"(p.x), [y] "f"(p.y), [inv] "f"(p.z),
          [u] "f"(u), [v] "f"(v),
          [base] "f"(base), [off] "f"(off), [cmd] "r"(flags));
    return;
#endif
    out->flags = flags;
    *(shz_alias_uint32_t *)&out->x = words[0];
    *(shz_alias_uint32_t *)&out->y = words[1];
    *(shz_alias_uint32_t *)&out->z = words[2];
    out->u = u;
    out->v = v;
    if (strip->shading == SHINE_PVR_SIGNED_LIGHT) {
        float base = (back ? -vertex[3] : vertex[3]) + strip->ambient;
        if (base < strip->ambient)
            base = strip->ambient;
        *(shz_alias_float_t *)&out->argb = base;
        *(shz_alias_float_t *)&out->oargb = back ? -vertex[4] : vertex[4];
    } else if (strip->shading == SHINE_PVR_INTENSITY) {
        out->argb = words[3];
        *(shz_alias_float_t *)&out->oargb = vertex[3] - 1.0f;
    } else {
        out->argb = words[3];
        out->oargb = words[4];
    }
    shine_pvr_commit(out);
}

// Three or four resolved points. Pass null for d to send a triangle.
static inline __attribute__((always_inline)) void
shine_pvr_uv_short(ShinePvrVertex *out, const ShinePvrStrip *strip,
                   const int16_t *corners, const float *a, const float *b,
                   const float *c, const float *d, bool back)
{
    shine_pvr_uv_corner(out, strip, a, corners + 1, back, SHINE_PVR_VERTEX);
    shine_pvr_uv_corner(out + 1, strip, b, corners + 4, back, SHINE_PVR_VERTEX);
    shine_pvr_uv_corner(out + 2, strip, c, corners + 7, back,
                        d ? SHINE_PVR_VERTEX : SHINE_PVR_EOL);
    if (d)
        shine_pvr_uv_corner(out + 3, strip, d, corners + 10, back, SHINE_PVR_EOL);
}

// Four resolved points in strip order. UVs come from the live corner
// stream, even on animated strips.
static inline __attribute__((always_inline)) void
shine_pvr_uv_quad(ShinePvrVertex *out, const ShinePvrStrip *strip,
                  const int16_t *corners, const float *a, const float *b,
                  const float *c, const float *d, bool back)
{
    shine_pvr_uv_short(out, strip, corners, a, b, c, d, back);
}

// Send one visible run, in order, to an open 32-byte vertex stream.
// Each corner is a vertex index followed by signed fixed-point U and V.
// Supply at least three corners. The caller owns both store queues and
// selects the list and material before this call.
static inline __attribute__((always_inline)) ShinePvrVertex *
shine_pvr_uv_strip(ShinePvrVertex *out, const ShinePvrStrip *strip,
                   const int16_t *corners, size_t count, bool back)
{
    if (count < 3)
        return out;
    const float *point = shine_pvr_strip_point(strip, corners[0]);
    for (; count > 1; --count, corners += 3) {
        const float *next = shine_pvr_strip_point(strip, corners[3]);
        SHZ_PREFETCH(next);
        shine_pvr_uv_corner(out++, strip, point, corners + 1, back,
                            SHINE_PVR_VERTEX);
        point = next;
    }
    shine_pvr_uv_corner(out, strip, point, corners + 1, back, SHINE_PVR_EOL);
    return out + 1;
}

#endif
