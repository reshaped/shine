#ifndef SHINE_PVR_RECEIVER_H
#define SHINE_PVR_RECEIVER_H

#include <shine/project.h>
#include <shine/pvr/tiles.h>

/* Fast-path depth bounds and rounding allowances for view-space receiver boxes. */
#define SHINE_RECEIVER_MIN_Z_EXCL    2.0f
#define SHINE_RECEIVER_MAX_Z_RATIO   2.0f
#define SHINE_RECEIVER_MAX_Z_INCL    1024.0f
#define SHINE_RECEIVER_GUARD_BASE    0.01f
#define SHINE_RECEIVER_GUARD_PER_Z   0x1p-13f
#define SHINE_RECEIVER_JOINT_REL_PAD 0x1p-20f

/* View-space axis-aligned bounding box for one or more shadow-receiving joints. */
typedef struct {
    shz_vec3_t low, high;
} ShineReceiver;

/* Transform a model-space box (center, half-extents) via active XMTRX into a
 * view-space ShineReceiver, padded for binary32 sum rounding. */
static inline ShineReceiver shine_pvr_receiver_joint(shz_vec3_t center,
                                                     shz_vec3_t half)
{
    shz_vec3_t p = shz_xmtrx_transform_point3(center);
    shz_vec3_t x = shz_xmtrx_transform_vec3(shz_vec3_init(half.x, 0, 0));
    shz_vec3_t y = shz_xmtrx_transform_vec3(shz_vec3_init(0, half.y, 0));
    shz_vec3_t z = shz_xmtrx_transform_vec3(shz_vec3_init(0, 0, half.z));
    shz_vec3_t radius = shz_vec3_add(shz_vec3_abs(x),
        shz_vec3_add(shz_vec3_abs(y), shz_vec3_abs(z)));
    shz_vec3_t pad = shz_vec3_scale(shz_vec3_add(shz_vec3_abs(p), radius),
                                    SHINE_RECEIVER_JOINT_REL_PAD);
    radius = shz_vec3_add(radius, pad);
    return (ShineReceiver){shz_vec3_sub(p, radius), shz_vec3_add(p, radius)};
}

/* Union another joint into an initialized view-space ShineReceiver.
 * Seed *bounds from the first joint rather than zero-initializing. */
static inline void shine_pvr_receiver_extend(ShineReceiver *bounds,
                                              ShineReceiver joint)
{
    bounds->low = shz_vec3_minv(bounds->low, joint.low);
    bounds->high = shz_vec3_maxv(bounds->high, joint.high);
}

/* Project a view-space receiver box and OR its tiles via shine_pvr_cover.
 * Returns false without modifying *tiles on out-of-range or invalid bounds,
 * asking the caller to cover emitted vertices instead. */
static inline bool shine_pvr_receiver_cover(ShinePvrTiles *tiles,
    const ShineProjection *view, ShineReceiver bounds)
{
    shz_vec3_t lo = bounds.low, hi = bounds.high;
    if (!(lo.z > SHINE_RECEIVER_MIN_Z_EXCL && lo.z <= hi.z &&
          hi.z <= lo.z * SHINE_RECEIVER_MAX_Z_RATIO &&
          hi.z <= SHINE_RECEIVER_MAX_Z_INCL &&
          lo.x <= hi.x && lo.y <= hi.y &&
          view->scale_x > 0 && view->scale_y > 0))
        return false;
    float guard = SHINE_RECEIVER_GUARD_BASE + hi.z * SHINE_RECEIVER_GUARD_PER_Z;
    float near_z = lo.z - guard;
    float far_z = hi.z + guard;
    float inv_prod = 1.0f / (near_z * far_z);
    float inv_near_z = far_z * inv_prod;
    float inv_far_z = near_z * inv_prod;
    float l = (lo.x - guard) * view->scale_x;
    float r = (hi.x + guard) * view->scale_x;
    float t = (lo.y - guard) * view->scale_y;
    float b = (hi.y + guard) * view->scale_y;
    return shine_pvr_cover(tiles, view->cx + l * (l < 0 ? inv_near_z : inv_far_z),
                           view->cy + t * (t < 0 ? inv_near_z : inv_far_z),
                           view->cx + r * (r > 0 ? inv_near_z : inv_far_z),
                           view->cy + b * (b > 0 ? inv_near_z : inv_far_z));
}
#endif
