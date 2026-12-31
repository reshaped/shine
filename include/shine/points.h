#ifndef SHINE_POINTS_H
#define SHINE_POINTS_H

#include <stdint.h>
#include <shine/stream.h>

// Triangle strips with indexed points. Corners that use the same point
// share its projection.
//
// A body is a sequence of linked meshes. A corner can use a point from its own
// mesh or an earlier one in the body. Store the projected points in mesh order
// in one 32-byte-aligned array. Skip one place after a mesh with an odd count,
// so that the next starts on 32 bytes.
//
// Recompute a mesh's shades when the mesh or its lighting changes.
// shine_tick_points in tick.h records a mesh, and shine_tick_send projects and
// sends it once per picture. The shine_draw_ calls don't take these. Cull the
// body's bounding sphere before projection. Use the header's cull mode to hide
// back faces.
//
// The loops may prefetch up to 96 bytes past the data. Keep DMA writes
// out of that range, as in stream.h.

// Align corners to 8 bytes. control is 0xf0000000 for the last corner of a
// strip and 0xe0000000 for the others, with the point's index times 16 in its
// low 16 bits. The index counts places from this mesh's first, skipped ones
// included, and runs from -2048 to 2047. A negative one is a point of an
// earlier mesh.
//
// Runs use the headers from stream.h with any cull mode. A corner run contains
// at least one ShinePointsCorner. With may_be_near set, each run must hold
// whole strips.
typedef struct {
    alignas(8) uint32_t uv; // shine_uv16_pack
    uint32_t control;
} ShinePointsCorner;

static inline ShineStreamRun shine_points_corners(const ShinePointsCorner *first, size_t count)
{
    ShineStreamRun run = {first, first + count};
    return run;
}

// For a point past the near plane, x and y are screen coordinates.
// Choose units so the squared view depth is a normal float. On or behind
// the plane, inverse_z is negative and x and y have no screen position.
typedef struct {
    alignas(16) uint32_t shade;
    float x, y, inverse_z;
} ShinePointsPlace;

#endif
