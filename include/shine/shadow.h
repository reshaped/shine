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

// One closed volume. Supply three point indices per triangle, including
// back faces. Clip and cap at the near plane before projecting to pixels
// with positive reciprocal depth. Optional receivers culls disjoint volumes.
typedef struct {
    const ShineShadowPoint *points;
    const uint16_t *indices;
    size_t triangle_count;
    const ShinePvrTiles *receivers;
} ShineShadow;

// Return the index of the face whose padded bounds cover the most 640x480 screen tiles.
// The last face wins ties. Missing arrays and counts below two return zero.
size_t shine_shadow_terminal_face(const ShineShadowPoint *points,
                                  const uint16_t *indices, size_t triangle_count);

// Test whether the 640x480 volume bounds overlap screen, or any receiver tile
// when receivers is non-NULL (ignoring shadow->receivers).
bool shine_shadow_visible(const ShineShadow *shadow, const ShinePvrTiles *receivers);

// Darken opaque surfaces marked SHINE_RECEIVE_SHADOW. Keep the descriptor
// and both arrays unchanged through the end of the frame.
bool shine_draw_shadow(const ShineShadow *shadow);

#ifdef __cplusplus
}
#endif

#endif
