#ifndef SHINE_SKIN_H
#define SHINE_SKIN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sh4zam/shz_matrix.h>
#include <shine/mesh.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { SHINE_MAX_WEIGHTS = 4 };

/* One entry per bind vertex. Zero weights are ignored. The rest are
 * relative, so a rigid vertex needs only weight[0] = 1. */
typedef struct {
    uint8_t bone[SHINE_MAX_WEIGHTS];
    uint8_t weight[SHINE_MAX_WEIGHTS];
} ShineWeights;

typedef struct ShineSkin ShineSkin;

/* Storage in bytes, or zero for empty input, more than 65535 vertices or
 * a vertex with no weight. */
size_t shine_skin_size(const ShineWeights *weights, size_t count);

/* Group the work by bone once in separate, four-byte aligned storage.
 * Return value equals storage on success; failure leaves storage indeterminate.
 * The skin no longer needs weights. Fails on bad input, bone, or size. */
const ShineSkin *shine_skin_prepare(void *storage, size_t bytes,
                                    const ShineWeights *weights, size_t count,
                                    size_t bone_count);

/* Pose each vertex once for all views. Each pose matrix takes a bind point
 * into posed space, including the inverse bind transform. Use rigid matrices
 * and unit normals. Bind and out are separate arrays of the original count.
 * Returns false before writing if the pose lacks a bone. Clobbers XMTRX. */
bool shine_skin(const ShineSkin *skin, const shz_mat4x4_t *pose,
                size_t bone_count, const ShineVertex *bind, ShineVertex *out);

#ifdef __cplusplus
}
#endif

#endif
