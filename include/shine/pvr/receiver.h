#ifndef SHINE_PVR_RECEIVER_H
#define SHINE_PVR_RECEIVER_H

#include <shine/project.h>
#include <shine/pvr/tiles.h>

// Depths that shine_pvr_receiver_cover accepts, and its padding.
#define SHINE_RECEIVER_MIN_Z_EXCL    2.0f
#define SHINE_RECEIVER_MAX_Z_RATIO   2.0f
#define SHINE_RECEIVER_MAX_Z_INCL    1024.0f
#define SHINE_RECEIVER_GUARD_BASE    0.01f
#define SHINE_RECEIVER_GUARD_PER_Z   0x1p-13f
#define SHINE_RECEIVER_JOINT_REL_PAD 0x1p-20f

// A box in view space around something that takes shadows.
typedef struct {
    shz_vec3_t low, high;
} ShineReceiver;

// The receiver around a model-space box, which XMTRX takes to view space.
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

// Grow *bounds to hold another box. Start from the first box, not from zero.
static inline void shine_pvr_receiver_extend(ShineReceiver *bounds,
                                              ShineReceiver joint)
{
    bounds->low = shz_vec3_minv(bounds->low, joint.low);
    bounds->high = shz_vec3_maxv(bounds->high, joint.high);
}

// Project a view-space box and add the tiles under it to *tiles. scale_y is
// negative in a view where Y points up. Return false and leave *tiles
// unchanged if scale_x isn't positive, scale_y is zero, the box is inverted or
// breaks a depth limit above, or shine_pvr_cover refuses its edges. The
// receiver may still be on the picture then, so pass the pixel bounds of its
// drawn vertices to shine_pvr_cover instead.
static inline bool shine_pvr_receiver_cover(ShinePvrTiles *tiles,
    const ShineProjection *view, ShineReceiver bounds)
{
    shz_vec3_t lo = bounds.low, hi = bounds.high;
    if (!(lo.z > SHINE_RECEIVER_MIN_Z_EXCL && lo.z <= hi.z &&
          hi.z <= lo.z * SHINE_RECEIVER_MAX_Z_RATIO &&
          hi.z <= SHINE_RECEIVER_MAX_Z_INCL &&
          lo.x <= hi.x && lo.y <= hi.y &&
          view->scale_x > 0 && view->scale_y != 0))
        return false;
    float guard = SHINE_RECEIVER_GUARD_BASE + hi.z * SHINE_RECEIVER_GUARD_PER_Z;
    float near_z = lo.z - guard;
    float far_z = hi.z + guard;
    float inv_prod = 1.0f / (near_z * far_z);
    float inv_near_z = far_z * inv_prod;
    float inv_far_z = near_z * inv_prod;
    float l = (lo.x - guard) * view->scale_x;
    float r = (hi.x + guard) * view->scale_x;
    bool y_up = view->scale_y < 0;
    float t = (y_up ? hi.y + guard : lo.y - guard) * view->scale_y;
    float b = (y_up ? lo.y - guard : hi.y + guard) * view->scale_y;
    return shine_pvr_cover(tiles, view->cx + l * (l < 0 ? inv_near_z : inv_far_z),
                           view->cy + t * (t < 0 ? inv_near_z : inv_far_z),
                           view->cx + r * (r > 0 ? inv_near_z : inv_far_z),
                           view->cy + b * (b > 0 ? inv_near_z : inv_far_z));
}
#endif
