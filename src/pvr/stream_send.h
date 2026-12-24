#ifndef SHINE_STREAM_SEND_H
#define SHINE_STREAM_SEND_H

#include <shine/points.h>
#include <shine/stream.h>
#include <shine/world.h>
#include <shine/pvr/header.h>

// Two opposite sides of the screen. A point of the view is between them while
// |scale * at + offset * z| < half * z, where at is its x or its y.
typedef struct {
    float scale, offset, half;
} ShineStreamSides;

// What streams need of a ShineWorldView. Every mesh of a picture can share one.
struct ShineStreamLens {
    shz_mat4x4_t projection; // takes a view's (x, y, z, any) to (0, px * z, py * z, z)
    ShineStreamSides x, y;
    float near_z;
};

// The longest that a ShineStreamPlane's (x, y, z) can be. A higher limit would
// hide flat clusters from more places, but every cluster from fewer once
// max_move is above 0.
#define SHINE_STREAM_STEEPEST 64.0f

// Whether a lens mirrors the picture. Two negative scales only turn it around.
static inline bool shine_stream_mirrors(const ShineStreamLens *lens)
{
    return lens->x.scale * lens->y.scale < 0.0f;
}

// Return what to multiply a view's eye by, before it is tested against the planes
// of a chunk with this header.
//
// The product of a triangle's plane with the eye is above 0 if the triangle is
// clockwise in the view, and below 0 if it is counterclockwise. That holds for
// any camera, for one that mirrors the grid has an eye.w below 0. The header's
// cull mode says which of them the TA draws, so return 1 for the first and -1 for
// the second. The sign of eye.w can't say it: if the camera nearly flattens the
// grid, that comes from rounding.
static inline float shine_stream_side(const uint32_t *header, bool mirrors)
{
    bool is_mode_3 = (header[SHINE_HEADER_ISP_WORD] & SHINE_ISP_CULL_MASK) == SHINE_ISP_CULL_MASK;
    return is_mode_3 != mirrors ? -1.0f : 1.0f;
}

// Take the lens of a picture. It ignores the view's eye and its max_depth:
// streams have no far limit.
ShineStreamLens shine_stream_lens(const ShineWorldView *view);

// Prepare to cull a mesh. The camera may stretch or shear the grid, or flatten
// it into a shadow. The result keeps the addresses of camera and lens. Clobbers
// XMTRX.
ShineStreamView shine_stream_view(const shz_mat4x4_t *camera, const ShineStreamLens *lens,
                                  float max_move, float max_turn);

// Set XMTRX for shine_stream_send. It takes a corner as (1, x, y, z) to
// (any, px * z, py * z, z), where px and py are its pixel and z is how far
// ahead it is.
void shine_stream_camera(const shz_mat4x4_t *camera, const ShineStreamLens *lens);

// Write a list to an open store queue, and return where the next packet goes.
// Every corner must be ahead of the eye, as shine_stream_cull leaves them.
// shades is the address of shade 0. Changes only the first row of XMTRX.
void *shine_stream_send(const ShineStreamRun *runs, void *sq, const void *shades);

// Project one or more points of 3 floats, and return how many are too near.
// stride is the bytes from one point to the next. near_z, the near plane, is
// above 0.
//
// shades has one shade for each point, in the points' order. A shade is an
// intensity, or packed ARGB if the TA header asks for that.
//
// Takes XMTRX as shine_stream_camera leaves it, and changes only the first row.
// places is 32-byte aligned. If count is odd, the place after the last is lost.
size_t shine_points_project(const float *points, size_t stride, const void *shades, size_t count,
                            ShinePointsPlace *places, float near_z);

// Write the list of one mesh of points.h to an open store queue, and return
// where the next packet goes. places points at the place of the mesh's first
// point. Every point that a corner takes must be projected already, and not too
// near.
void *shine_points_send(const ShineStreamRun *runs, void *sq, const ShinePointsPlace *places);

// Write a list as shine_stream_send does, but cut its triangles at the near
// plane. The list starts with a header, and its runs are of whole strips. A
// triangle sends up to 4 packets, so a strip of n corners sends up to 4 * (n - 2).
//
// near_z is the lens's, and above 0. XMTRX can also be the sum of the two that
// shine_stream_camera sets for two cameras, to draw the picture halfway between
// them. Every z is then doubled, so pass twice the lens's near_z.
void *shine_stream_send_near(const ShineStreamRun *runs, void *sq, const void *shades,
                             float near_z);

// Cut a mesh of points.h at the near plane. Here too the list starts with a
// header, its runs are of whole strips, and a strip sends as many packets.
//
// shine_points_project returns how many points are too near. If there are any,
// pass the same points, places and near_z to shine_points_project_near before
// XMTRX changes. It writes what a cut needs of each such point to the point's
// place. Then send that mesh with shine_points_send_near, and also every later
// mesh that may take one of those points. For any other, shine_points_send is
// quicker.
void shine_points_project_near(const float *points, size_t stride, size_t count,
                               ShinePointsPlace *places, float near_z);
void *shine_points_send_near(const ShineStreamRun *runs, void *sq, const ShinePointsPlace *places,
                             float near_z);

#endif
