#ifndef SHINE_STREAM_SEND_H
#define SHINE_STREAM_SEND_H

#include <shine/stream.h>
#include <shine/world.h>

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

#endif
