#ifndef SHINE_SEAMS_PRIV_H
#define SHINE_SEAMS_PRIV_H

#include <shine/seams.h>

// Each block supplies two indices into the sparse entry array.
// Positions occupy [offset[0], offset[1]) and normals occupy [offset[1], offset[2]).
// The next block's first index doubles as this block's end.
// One final index closes the last block.
enum {
    SHINE_SEAM_VERTEX_SHIFT  = 24u,
    SHINE_SEAM_SLOT_MASK     = 0x00ffffffu,
    SHINE_SEAM_OFFSET_STRIDE = 2u
};

#define SHINE_SEAM_NO_SLOT UINT32_MAX

_Static_assert(SHINE_BLOCK_VERTICES <= UINT8_MAX,
               "Local seam vertex index must not collide with sentinel");
_Static_assert(sizeof(ShinePoint) % alignof(shz_vec2_t) == 0 &&
               sizeof(shz_vec2_t) % alignof(shz_vec3_t) == 0,
               "Seam cache regions must preserve element alignment");

static inline size_t shine_seam_points_offset(void)
{
    return 0;
}

static inline size_t shine_seam_viewxy_offset(uint32_t positions)
{
    return (size_t)positions * sizeof(ShinePoint);
}

static inline size_t shine_seam_light_offset(uint32_t positions)
{
    return shine_seam_viewxy_offset(positions) +
           (size_t)positions * sizeof(shz_vec2_t);
}

static inline size_t shine_seam_valid_offset(uint32_t positions, uint32_t normals)
{
    return shine_seam_light_offset(positions) +
           (size_t)normals * sizeof(shz_vec3_t);
}

static inline size_t shine_seam_cache_bytes(uint32_t positions, uint32_t normals)
{
    return shine_seam_valid_offset(positions, normals) +
           (((size_t)positions + normals + 3u) & ~(size_t)3u);
}

#endif
