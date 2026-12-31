#ifndef SHINE_SHADOW_FIELD_H
#define SHINE_SHADOW_FIELD_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <shine/floats.h>

#ifdef __cplusplus
extern "C" {
#endif

// Tells whether a moving object stands in a baked shadow. A shadow is a convex
// hull: a world-space box, and planes whose inside is nx*x + ny*y + nz*z + d
// <= 0.
typedef struct {
    float nx, ny, nz, d;
} ShineShadowPlane;

typedef struct {
    float low[3], high[3];
    uint16_t first_plane;
    uint16_t plane_count;
} ShineShadowHull;

// Borrows both arrays. Every hull's planes must lie within planes, which isn't
// checked.
typedef struct {
    const ShineShadowHull *hulls;
    const ShineShadowPlane *planes;
    uint32_t hull_count;
} ShineShadowField;

static inline bool shine_shadow_field_is_nan(float v)
{
    uint32_t bits;
#if defined(__GNUC__) || defined(__clang__)
    __builtin_memcpy(&bits, &v, sizeof(bits));
    __asm__("" : "+r"(bits));
#else
    memcpy(&bits, &v, sizeof(bits));
#endif
    return (bits & 0x7fffffffu) > 0x7f800000u;
}

// True if the point is inside a hull. A hull without planes is its box. False
// for a NULL or empty field, or a NaN.
static inline bool shine_shadow_field_test(const ShineShadowField *field,
                                           float x, float y, float z)
{
    if (!field || !field->hulls ||
        shine_shadow_field_is_nan(x) ||
        shine_shadow_field_is_nan(y) ||
        shine_shadow_field_is_nan(z))
        return false;
    const ShineShadowHull *h = field->hulls;
    for (uint32_t i = 0; i < field->hull_count; ++i, ++h) {
        if (!(x >= h->low[0] && x <= h->high[0] &&
              z >= h->low[2] && z <= h->high[2] &&
              y >= h->low[1] && y <= h->high[1]))
            continue;
        if (!h->plane_count)
            return true;
        if (!field->planes)
            return false;
        const ShineShadowPlane *p = field->planes + h->first_plane;
        bool inside = true;
        for (uint16_t j = 0; j < h->plane_count; ++j, ++p) {
            if (!(p->nx * x + p->ny * y + p->nz * z + p->d <= 0.0f)) {
                inside = false;
                break;
            }
        }
        if (inside)
            return true;
    }
    return false;
}

#ifdef __cplusplus
}
#endif
#endif
