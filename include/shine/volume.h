#ifndef SHINE_VOLUME_H
#define SHINE_VOLUME_H

#include <shine/mesh.h>
#include <shine/shadow.h>
#include <shine/view.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ShineCaster ShineCaster;

/* Bytes for the permanent topology. Returns zero for counts outside the
 * 16-bit edge and output point limits. */
size_t shine_caster_size(size_t vertices, size_t triangles);

/* Build adjacency once, using a closed mesh with welded position indices.
 * Each edge must occur twice in opposite directions. Wind faces outward.
 * Storage must be four-byte aligned and separate from the index array.
 * Return value equals storage on success; failure leaves storage indeterminate. */
const ShineCaster *shine_caster_prepare(void *storage, size_t bytes,
                                        size_t vertices, const uint16_t *indices,
                                        size_t triangles);

/* Worst-case workspace for one volume, including its near-plane cap. If
 * both ends always clear the near plane, 24 bytes per vertex plus 25 per
 * triangle suffice. */
size_t shine_volume_size(const ShineCaster *caster);

/* Extrude away from a world-space light direction by distance world units.
 * Supply the original vertex count in bind order, with current positions.
 * Pass NULL for an identity model transform. Clobbers XMTRX. Use one
 * volume per caster. Overlapping shells in one volume combine by parity.
 *
 * Keep storage four-byte aligned and disjoint from all inputs and out.
 * Keep storage and out unchanged through frame end after shine_draw_shadow.
 * A successful empty result needs no draw. Failure leaves out unchanged
 * while storage may be modified. */
bool shine_volume(ShineShadow *out, void *storage, size_t bytes,
                  const ShineCaster *caster, const ShineVertex *vertices,
                  const shz_mat4x4_t *transform, const ShineView *view,
                  shz_vec3_t to_light, float distance);

#ifdef __cplusplus
}
#endif
#endif
