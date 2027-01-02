#ifndef SHINE_SHADOW_H
#define SHINE_SHADOW_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <shine/floats.h>
#include <shine/pvr/tiles.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    float x, y, inv_z;
} ShineShadowPoint;

// One closed volume, back faces included, with three indices to a triangle.
// Points are in pixels with inv_z > 0, so clip and cap the volume at the near
// plane first, as shine_volume does. Keep the struct, both arrays and
// receivers unchanged until shine_end returns.
typedef struct {
    const ShineShadowPoint *points;
    const uint16_t *indices;
    size_t triangle_count;
    const ShinePvrTiles *receivers; // tiles of the surfaces to darken, or NULL
} ShineShadow;

// Darken opaque surfaces marked SHINE_RECEIVE_SHADOW. This needs the PowerVR's
// intensity mode, which starts off. Turn it on once with
// shine_hw_set_shadow_scale(true, scale).
//
// The frame skips a volume if every face's padded bounds miss the picture. A
// receiver mask can also rule out a volume whose combined tile bounds fit the
// mask. A volume without triangles is accepted and draws nothing.
bool shine_draw_shadow(const ShineShadow *shadow);

// Remove the interior of this volume from opaque modifier coverage accumulated
// so far in every tile whose object list receives the terminal triangle. Submit
// the inclusion volume it cuts out before it. An empty receiver mask skips the
// volume; a nonempty mask need not intersect its bounds.
bool shine_draw_exclusion_shadow(const ShineShadow *shadow);

// As shine_draw_shadow, for blended surfaces. Pair with
// shine_hw_set_trans_mod_tiles to skip tiles without translucent receivers.
bool shine_draw_trans_shadow(const ShineShadow *shadow);

#ifdef __cplusplus
}
#endif

#endif
