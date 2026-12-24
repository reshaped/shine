#ifndef SHINE_POINTS_H
#define SHINE_POINTS_H

#include <stddef.h>
#include <stdint.h>
#include <shine/stream.h>

#ifdef __cplusplus
extern "C" {
#endif

// Triangle strips whose corners take their points by number, for a mesh that is
// linked to others or that the program moves. Each point is projected once,
// however many corners it has.
//
// A body is meshes that are linked: a corner of one can take a point of another
// that comes before it. The projected points of a body share an array, mesh
// after mesh. After a mesh with an odd number of points, leave a place empty, so
// that every mesh starts on a 32-byte boundary.
//
// Light a mesh when it or its light changes. It is projected and sent for every
// picture. Nothing here culls. Before a body is projected, test a sphere around
// it against the view. The header's cull mode hides the triangles that face
// away.
//
// The loops prefetch up to 96 bytes past the end of what they read. That pays
// when the next mesh's points, normals or corners lie there. As in stream.h, no
// DMA may be writing there.

// A corner of a strip, 8-byte aligned. The high half of control is 0xf000 if
// the corner ends its strip, and 0xe000 if not, as in the TA's control word. The
// low half is 16 times the number of the corner's point, signed. The number, from
// -2,048 to 2,047, counts from the first point of the corner's own mesh. So it
// is below 0 for a point of a mesh before that one.
//
// A list of runs is as in stream.h, but has these corners. Its headers are of the
// same kinds, with any cull mode. A run has one corner or more. If a point of the
// body may be too near, the run ends where a strip does.
typedef struct {
    uint32_t uv; // shine_uv16_pack
    uint32_t control;
} ShinePointsCorner;

// Where a point is on the screen. A point that isn't past the near plane is too
// near: its inverse_z is below 0, and its x and y mean nothing.
typedef struct {
    uint32_t shade;
    float x, y, inverse_z;
} ShinePointsPlace;

// Light one or more normals of 3 floats. A shade is ambient + max(0, normal .
// light). stride is the bytes from one normal to the next, so they can stay
// among the vertices that the program writes.
//
// shades is 32-byte aligned, and is written by whole blocks of 32 bytes. What
// lies between the last shade and the end of its block is lost.
//
// For packed normals, shine_stream_light does the same.
void shine_points_light_vertices(const float *normals, size_t stride, float *shades, size_t count,
                                 shz_vec3_t light, float ambient);

#ifdef __cplusplus
}
#endif
#endif
