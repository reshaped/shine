#ifndef SHINE_STREAM_SEND_H
#define SHINE_STREAM_SEND_H

#include <shine/points.h>
#include <shine/stream.h>
#include <shine/world.h>
#include <shine/pvr/header.h>
#include <sh4zam/shz_scalar.h>
#ifndef __sh__
#include <assert.h>
#endif

// A point lies between these screen edges when
// |scale * at + offset * z| < half * z, with at equal to x or y.
typedef struct {
    float scale, offset, half;
} ShineStreamSides;

// At full scale the projection maps (x, y, z, 1) to (0, px*z, py*z, z).
// The tick halves it for interpolation and leaves the culling planes at
// full scale. Meshes in one picture can share a lens.
struct ShineStreamLens {
    shz_mat4x4_t projection;
    ShineStreamSides x, y;
    float near_z;
};

// Maximum length of a cluster plane's normal. A higher limit can
// reject more flat clusters from a fixed eye. When max_move is positive,
// it also increases the motion allowance for every cluster.
#define SHINE_STREAM_STEEPEST 64.0f

// Add one chunk's runs to one list. Adjacent groups in that list share
// a run, so at most every other cluster or strip starts one. Allow one
// header too. Return zero if the byte count would overflow size_t.
static inline size_t shine_stream_add_chunk(size_t room, size_t groups)
{
    size_t extra = 1 + groups / 2 + groups % 2;
    return extra > SIZE_MAX / sizeof(ShineStreamRun) - room ? 0 : room + extra;
}

// Read an intensity or packed ARGB without changing its bits. Add the
// signed byte offset to shades to get a 4-byte-aligned address.
static inline uint32_t shine_stream_shade(const void *shades, int offset)
{
#ifndef __sh__
    assert(((uintptr_t)shades + (uintptr_t)(intptr_t)offset) % 4 == 0);
#endif
    const unsigned char *bytes = __builtin_assume_aligned((const unsigned char *)shades + offset, 4);
    uint32_t word;
    __builtin_memcpy(&word, bytes, sizeof word);
    return word;
}

// Rounding error can grow with the size of the grid and the distance
// to its center. Allow for the full grid even when the chunk's sphere
// is only one step across.
static inline float shine_stream_rounding(const ShineStreamView *view)
{
    const shz_vec4_t origin = view->camera->col[3];
    return 0x1p-18f * (0x1p16f * view->stretch + shz_fabsf(origin.x) +
                       shz_fabsf(origin.y) + shz_fabsf(origin.z));
}

// Whether a lens mirrors the picture. Two negative scales only turn it around.
static inline bool shine_stream_mirrors(const ShineStreamLens *lens)
{
    return lens->x.scale * lens->y.scale < 0.0f;
}

// Multiply the eye by this sign before testing it against a cluster
// plane. A triangle's own plane has a positive dot product with the eye
// for clockwise winding in view space, negative for counterclockwise.
//
// The eye already accounts for a camera that mirrors the grid. Use
// the header's cull mode to choose the visible winding. Rounding alone
// can set the sign of eye.w for a nearly flat grid. A mirrored lens
// reverses the sign returned here.
static inline float shine_stream_side(const uint32_t *header, bool mirrors)
{
    bool is_mode_3 = (header[SHINE_HEADER_ISP_WORD] & SHINE_ISP_CULL_MASK) == SHINE_ISP_CULL_MASK;
    return is_mode_3 != mirrors ? -1.0f : 1.0f;
}

// Ignore the world eye and max_depth. Streams have no far plane.
ShineStreamLens shine_stream_lens(const ShineWorldView *view);

// The camera may stretch or shear the grid or flatten it into a shadow.
// max_move bounds translation in view units. A turn can move a point
// by up to max_turn times its distance from the eye.
// The result borrows camera and lens. Clobbers XMTRX.
ShineStreamView shine_stream_view(const shz_mat4x4_t *camera, const ShineStreamLens *lens,
                                  float max_move, float max_turn)
    SHINE_TAKES_FLOATS(shine_stream_view);

// Set XMTRX for the senders. It maps (1, x, y, z) in grid coordinates
// to (unused, px * depth, py * depth, depth) for screen pixel (px, py).
void shine_stream_camera(const shz_mat4x4_t *camera, const ShineStreamLens *lens);

// Both uncut senders need one 32-byte slot per header and per corner, none
// for the terminator. Align sq to 32 bytes. The burst must fit in the
// destination window, the 8 MiB FIFO aperture for direct TA writes.
//
// All projected depths, including near_z for clipping, must square to
// normal floats. The SH-4 gets 1/z from FSRRA(z*z).
//
// Write an uncut list and return the next free packet. All corners must
// be in front of the eye. Pass the address of shade 0 as shades.
// Only the first row of XMTRX may change.
void *shine_stream_send(const ShineStreamRun *runs, void *sq, const void *shades);

// Project count points (at least one). Each point has three floats and
// stride is the byte distance between points. Return the number with
// depth at or below near_z, which must be positive.
//
// Supply one shade per point in order, either intensities or packed ARGB
// as specified by the header. Align each point and shade to 4 bytes.
// Align places to 32 bytes. If count is odd, reserve one extra place.
// The SH-4 loop claims the entire last cache line.
//
// Set XMTRX with shine_stream_camera. Only its first row may change.
size_t shine_points_project(const float *points, size_t stride, const void *shades, size_t count,
                            ShinePointsPlace *places, float near_z)
    SHINE_TAKES_FLOATS(shine_points_project);

// Write one indexed mesh to an open store queue and return the next
// free packet. Pass this mesh's first projected point as places. All
// referenced points must already be projected and past the near plane.
void *shine_points_send(const ShineStreamRun *runs, void *sq, const ShinePointsPlace *places);

// Clip whole strips against the near plane. A nonempty list starts with
// a header. Each triangle emits at most four corners, so allow 4 * (n - 2)
// packets per strip of n corners, plus one packet per header.
//
// Pass a positive near_z in the units of projected depth. Adding two
// full projection matrices doubles the depth, so double near_z too.
// A tick sums two half projections and uses the lens's original near_z.
void *shine_stream_send_near(const ShineStreamRun *runs, void *sq, const void *shades,
                             float near_z)
    SHINE_TAKES_FLOATS(shine_stream_send_near);

// If shine_points_project found any points too near, call this before
// changing XMTRX. Pass the same points, stride, count, places and near_z.
// It writes undivided coordinates and a negative depth difference into
// those points' places for clipping.
void shine_points_project_near(const float *points, size_t stride, size_t count,
                               ShinePointsPlace *places, float near_z)
    SHINE_TAKES_FLOATS(shine_points_project_near);

// Use this for that mesh and every later mesh that may reference a point
// too near. Each nonempty list starts with a header. Supply whole strips
// with the same packet bound as shine_stream_send_near.
void *shine_points_send_near(const ShineStreamRun *runs, void *sq, const ShinePointsPlace *places,
                             float near_z)
    SHINE_TAKES_FLOATS(shine_points_send_near);

#endif
