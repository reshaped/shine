#ifndef SHINE_SHADOW_H
#define SHINE_SHADOW_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <shine/pvr/tiles.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    float x, y, inv_z;
} ShineShadowPoint;

// One closed volume, back faces included, with three indices to a triangle.
// Points are in pixels with inv_z > 0, so clip and cap the volume at the near
// plane first, as shine_volume does.
typedef struct {
    const ShineShadowPoint *points;
    const uint16_t *indices;
    size_t triangle_count;
    const ShinePvrTiles *receivers; // tiles of the surfaces to darken, or NULL
} ShineShadow;

// Darken opaque surfaces marked SHINE_RECEIVE_SHADOW. This needs the PowerVR's
// intensity mode, which starts off. Turn it on once with
// shine_hw_set_shadow_scale(true, scale), or with KallistiOS's
// pvr_set_shadow_scale.
//
// The frame skips a volume that is off the picture. With receivers, it also
// skips one whose rectangle of tiles holds none of them. A volume without
// triangles is accepted and draws nothing. Keep the struct, both arrays and
// receivers unchanged until shine_end returns.
bool shine_draw_shadow(const ShineShadow *shadow);

#ifdef __cplusplus
}
#endif

#endif
