#ifndef SHINE_STREAM_H
#define SHINE_STREAM_H

#include <stdalign.h>
#include <stddef.h>
#include <stdint.h>
#include <shine/pvr/uv16.h>
#include <sh4zam/shz_matrix.h>
#include <sh4zam/shz_vector.h>

// The SH-4 assembly expects the float arguments in the registers selected
// by -ml -m4-single-only. The linker cannot detect a mismatch.
#if defined(__sh__) && (!defined(__SH4_SINGLE_ONLY__) || !defined(__LITTLE_ENDIAN__))
#error "Build Shine and all that calls it with -ml -m4-single-only"
#endif

#ifdef __cplusplus
extern "C" {
#endif

// Triangle strips laid out ahead of time in the order the TA takes them.
//
// A baker divides a mesh into single-material chunks, then groups whole
// strips that face roughly the same way into clusters. It rounds each
// corner to a grid of 65,536 steps per side. The camera matrix gives the
// grid's scale and center. Corners, planes and bounds use grid units.
// Use the same grid for meshes that touch to avoid seams.
//
// Cull once per tick and send once per picture. Runs store addresses.
// The camera can move within the limits of ShineStreamView. Keep the
// headers and corners unchanged until the last send.
//
// The loops may prefetch up to 96 bytes past the data. On SH-4,
// shine_stream_cull_near also loads up to 20 bytes past the last corner
// of a chunk. Keep this memory readable. A concurrent DMA write could
// leave stale bytes in the cache.

// shade is a signed byte offset from shade 0 in a 4-byte-aligned table.
// Use multiples of four. A negative offset also ends the strip, so the
// table needs entries before shade 0. The header selects intensity or
// packed ARGB.
typedef struct {
    uint32_t uv; // shine_uv16_pack
    int16_t x, y, z, shade;
} ShineStreamCorner;

// A cluster plane can reject the cluster when all its triangles face
// away from the eye. The baker computes three quantities.
//
//   axis   a unit vector near the normals of the cluster's triangles, which
//          point to the side that shows
//   steep  the cotangent of the widest angle between axis and a normal,
//          capped at 64
//   rise   the greatest (n . c) / (n . axis) of any triangle, where n is its
//          normal and c goes from one of its corners to the chunk's center
//
// Set (x, y, z) to steep * axis and d to steep * rise - (x, y, z) . center.
// If the widest angle reaches 90 degrees, set all four coefficients to
// zero to disable the plane test for this cluster.
//
// In either case, add |d| / 16384 to d before replacing its low 8 bits
// with the corner count. Packing the count can lower d by up to half
// that allowance. A plane whose d is too low can hide visible triangles.
typedef struct {
    alignas(8) float x;
    float y, z;
    float d; // its low 8 bits are the cluster's number of corners, 3 to 255
} ShineStreamPlane;

// The first triangle of each strip winds clockwise when seen from the
// front. A visible cluster can still contain back faces. Use cull mode 2
// to reject them. Mode 1 only rejects tiny triangles.
//
// Use mode 3 for a mirrored picture. Mirroring the grid with the camera
// or negating either lens scale reverses winding. Two reversals cancel.
// The cluster test also uses the header's cull mode. The wrong mode
// can hide a visible cluster. A flattened grid accepts either mode.
//
// Use a 32-byte header for one volume, with 16-bit UVs and no offset
// color. Use color type 0 for packed ARGB, or type 2 with a face color
// for intensities. Avoid type 3. It inherits the face color of a
// preceding header that may have been culled or sent to another list.
typedef struct {
    alignas(32) uint32_t header[8];
    const ShineStreamCorner *corners; // in cluster order
    const ShineStreamPlane *planes;   // one per cluster, 8-byte aligned
    uint32_t clusters;                // 1 or more
    float center[3], radius;          // bound all corners, rounding the radius up
    uint32_t unused;                  // available to the caller
} ShineStreamChunk;

// A corner run covers [first, end). Stream runs contain whole strips.
// If only end is null, first points to an 8-byte-aligned, 32-byte header.
// Two null pointers end the list.
typedef struct {
    const void *first, *end;
} ShineStreamRun;

// Use shine_points_corners for indexed points. The separate constructors
// let the compiler check the corner type before conversion to void *.
static inline ShineStreamRun shine_stream_header(const uint32_t header[8])
{
    ShineStreamRun run = {header, NULL};
    return run;
}

// Count the corners in one or more whole strips. An empty list has
// just shine_stream_end().
static inline ShineStreamRun shine_stream_corners(const ShineStreamCorner *first, size_t count)
{
    ShineStreamRun run = {first, first + count};
    return run;
}

static inline ShineStreamRun shine_stream_end(void)
{
    ShineStreamRun run = {NULL, NULL};
    return run;
}

typedef struct ShineStreamLens ShineStreamLens; // the library's own

// Use shine_tick_view in tick.h to prepare a mesh for shine_stream_cull.
// The affine camera maps grid coordinates to view space with +Z ahead.
// Stretch and shrink include an allowance for rounding. Shrink can be
// much too large when the camera squeezes the grid almost into a line.
//
// The lists from shine_stream_cull and shine_stream_cull_near cover a
// camera rotation of up to max_turn radians about the eye followed by
// a translation of up to max_move in view units.
typedef struct {
    const shz_mat4x4_t *camera;
    const ShineStreamLens *lens;
    // Homogeneous grid coordinates. A mirror gives w < 0. An all-zero
    // eye disables the cluster plane tests.
    shz_vec4_t eye;
    float stretch;  // upper bound on the view length of a unit grid step
    float shrink;   // upper bound on grid steps per view unit, times |eye.w|
    float max_move, max_turn;
} ShineStreamView;

// Return an upper bound on the run count, including the end marker.
// Return zero if the corresponding byte count would overflow size_t.
size_t shine_stream_room(const ShineStreamChunk *chunks, size_t count);

// List clusters that may be visible. Give runs room for the count from
// shine_stream_room. Adjacent chunks with identical headers share one
// header. Every listed corner stays past near_z for the allowed motion.
//
// Chunks that may cross the near plane go whole into crossing for
// shine_stream_cull_near. Allow count + 1 pointers including the final null.
// Return the pointer just past the end marker in runs. Clobbers XMTRX.
ShineStreamRun *shine_stream_cull(const ShineStreamChunk *chunks, size_t count,
                                  const ShineStreamView *view, ShineStreamRun *runs,
                                  const ShineStreamChunk **crossing);

// Return an upper bound on the size of each output list for
// shine_stream_cull_near, in runs including the end marker. Return zero
// on the same overflow as shine_stream_room.
size_t shine_stream_near_room(const ShineStreamChunk *const *crossing);

// Use the same view to sort the strips in crossing. Strips that stay
// past the near plane go into runs. Strips that may need clipping go
// into cut. Both lists can include off-screen strips. A strip entirely
// on or behind the near plane emits no corners.
//
// Return the pointer just past the end marker in runs. To append to
// shine_stream_cull's list, pass its return value minus one as runs.
// Allow shine_stream_near_room(crossing) runs from there and as many in
// the separate cut list. Clobbers XMTRX.
ShineStreamRun *shine_stream_cull_near(const ShineStreamChunk *const *crossing,
                                       const ShineStreamView *view, ShineStreamRun *runs,
                                       ShineStreamRun *cut);

// Light count normals (at least one) with ambient + max(0, normal . light).
// Pack x, y and z into the top 30 bits, in that order. Each component is
// a signed 10-bit integer in units of 1/512. Round down because the loop
// reads the lower bits with each component, adding up to one step.
//
// shades[0] receives the first result. For a table with negative indices,
// pass the start of the table here and the address of shade 0 at draw time.
void shine_stream_light(const uint32_t *normals, float *shades, size_t count,
                        shz_vec3_t light, float ambient);

#ifdef __cplusplus
}
#endif
#endif
