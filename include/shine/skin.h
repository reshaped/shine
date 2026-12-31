#ifndef SHINE_SKIN_H
#define SHINE_SKIN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sh4zam/shz_matrix.h>
#include <shine/floats.h>
#include <shine/mesh.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { SHINE_MAX_WEIGHTS = 4 };

// One entry per bind vertex. Zero weights are ignored. The rest are
// relative, so a rigid vertex needs only weight[0] = 1.
typedef struct {
    uint8_t bone[SHINE_MAX_WEIGHTS];
    uint8_t weight[SHINE_MAX_WEIGHTS];
} ShineWeights;

typedef struct ShineSkin ShineSkin;

// Storage in bytes, or zero for empty input, more than 65535 vertices or
// a vertex with no weight.
size_t shine_skin_size(const ShineWeights *weights, size_t count);

// Build a skin in storage and return it. storage must be four-byte aligned and
// separate from weights, which can go after the call. Returns NULL, with
// storage undefined, if a weight names a bone past bone_count, storage is too
// small or shine_skin_size returns zero.
const ShineSkin *shine_skin_prepare(void *storage, size_t bytes,
                                    const ShineWeights *weights, size_t count,
                                    size_t bone_count);

// Pose each vertex once for all views. Each pose matrix takes a bind position
// into posed space, including the inverse bind transform. Use rigid matrices
// and unit normals. Bind and out each hold the count of vertices given to
// shine_skin_prepare. They must not overlap. Returns false before writing if a
// pointer is NULL, bind equals out or the pose lacks a bone. Clobbers XMTRX.
bool shine_skin(const ShineSkin *skin, const shz_mat4x4_t *pose,
                size_t bone_count, const ShineVertex *bind, ShineVertex *out);

// A point is x, y, z, nx, ny, nz, the input of shine_project_lit,
// shine_project_cel and shine_project_gloss.
enum { SHINE_SKIN_POINT_FLOATS = 6 };

// Pose an array of points as shine_skin does an array of vertices. A point
// takes 24 bytes where a vertex takes 36, so use this when nothing reads the
// posed UVs and colors.
bool shine_skin_points(const ShineSkin *skin, const shz_mat4x4_t *pose,
                       size_t bone_count, const float *bind, float *out);

#ifdef __cplusplus
}
#endif

#endif
