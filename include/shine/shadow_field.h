#ifndef SHINE_SHADOW_FIELD_H
#define SHINE_SHADOW_FIELD_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Static shadow query field for dynamic objects entering baked world shadows.
 * Each hull stores a world AABB and outward planes (ax+by+cz+d <= 0). */

typedef struct {
    float nx, ny, nz, d;
} ShineShadowPlane;

typedef struct {
    float low[3], high[3];
    uint16_t first_plane;
    uint16_t plane_count;
} ShineShadowHull;

/* Borrowed arrays: hulls holds hull_count entries. Each nonempty hull range
 * [first_plane, first_plane + plane_count) must lie within live planes. */
typedef struct {
    const ShineShadowHull *hulls;
    const ShineShadowPlane *planes;
    uint32_t hull_count;
} ShineShadowField;

/* Returns true if (x, y, z) lies inside any hull (AABB alone if plane_count
 * is 0). Null field, null hulls, zero hulls, or NaN coordinates return false. */
static inline bool shine_shadow_field_test(const ShineShadowField *field,
                                           float x, float y, float z)
{
    if (!field || !field->hulls)
        return false;
    const ShineShadowHull *h = field->hulls;
    for (uint32_t i = 0; i < field->hull_count; ++i, ++h) {
        if (!(x >= h->low[0] && x <= h->high[0] &&
              z >= h->low[2] && z <= h->high[2] &&
              y >= h->low[1] && y <= h->high[1]))
            continue;
        if (!h->plane_count)
            return true;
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
