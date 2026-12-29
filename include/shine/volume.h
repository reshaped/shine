#ifndef SHINE_VOLUME_H
#define SHINE_VOLUME_H

#include <shine/shadow.h>
#include <shine/view.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ShineCaster ShineCaster;

// Bytes for a caster, or zero if it has too many vertices or triangles for
// 16-bit indices.
size_t shine_caster_size(size_t vertices, size_t triangles);

// Build a caster from a closed mesh whose triangles share vertices. Two faces
// meet at every edge and face outward. storage must be four-byte aligned and
// separate from indices. Returns the caster, in storage, or NULL with storage
// undefined.
const ShineCaster *shine_caster_prepare(void *storage, size_t bytes,
                                        size_t vertices, const uint16_t *indices,
                                        size_t triangles);

// Storage that always suffices for one volume. A volume that never reaches the
// near plane needs only 24 bytes a vertex and 25 a triangle.
size_t shine_volume_size(const ShineCaster *caster);

// Extrude the caster by distance world units, away from the light. to_light
// points from the surface toward the light, in world space, as
// ShineLight.direction does.
//
// positions holds x, y and z floats for each vertex of the caster, stride
// bytes apart. Align both to four bytes. For an array of ShineVertex, pass
// sizeof(ShineVertex) as stride.
//
// Pass NULL for an identity model transform. Clobbers XMTRX. Don't merge two
// casters into one volume. Where they overlap, the shadow cancels.
//
// Keep storage four-byte aligned and disjoint from all inputs and out. After
// shine_draw_shadow, keep storage and out unchanged until shine_end returns. A
// caster wholly behind the near plane succeeds with no triangles. Failure
// leaves out unchanged while storage may be modified.
bool shine_volume(ShineShadow *out, void *storage, size_t bytes,
                  const ShineCaster *caster, const void *positions,
                  size_t stride, const shz_mat4x4_t *transform,
                  const ShineView *view, shz_vec3_t to_light, float distance)
    SHINE_TAKES_FLOATS(shine_volume);

#ifdef __cplusplus
}
#endif
#endif
