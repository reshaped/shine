#ifndef SHINE_POINTS_H
#define SHINE_POINTS_H

#include <stdint.h>
#include <shine/stream.h>

// Triangle strips with indexed points. Corners that use the same point
// share its projection.
//
// A body is a sequence of linked meshes. A corner can use a point from
// its own mesh or an earlier one in the body. Store the projected points
// in mesh order in one 32-byte-aligned array. Leave one place unused
// after an odd count to keep the next mesh aligned.
//
// Recompute a mesh's shades when the mesh or its lighting changes.
// Project and send the mesh once per picture. Cull the body's bounding
// sphere before projection. Use the header's cull mode to hide back faces.
//
// The loops may prefetch up to 96 bytes past the data. Keep DMA writes
// out of that range, as in stream.h.

// Align corners to 8 bytes. In the high 16 bits of control, 0xf000 ends
// a strip and 0xe000 continues it. The low 16 bits hold a signed byte
// offset from this mesh's first ShinePointsPlace. Divide by 16 for the
// relative index (-2048 to 2047). Negative indices reach earlier meshes.
// Count the padding between meshes.
//
// Runs use the headers from stream.h with any cull mode. A corner run
// contains at least one ShinePointsCorner. If a point in the body may be
// too near, each run must contain whole strips.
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
    uint32_t shade;
    float x, y, inverse_z;
} ShinePointsPlace;

#endif
