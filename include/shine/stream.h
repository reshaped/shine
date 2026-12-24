#ifndef SHINE_STREAM_H
#define SHINE_STREAM_H

#include <stddef.h>
#include <stdint.h>
#include <shine/pvr/uv16.h>
#include <sh4zam/shz_matrix.h>
#include <sh4zam/shz_vector.h>

// The SH-4's loops are in assembly. Under any other calling convention, a caller
// has some floats in the wrong registers, and the linker says nothing.
#if defined(__sh__) && (!defined(__SH4_SINGLE_ONLY__) || !defined(__LITTLE_ENDIAN__))
#error "Build Shine and all that calls it with -ml -m4-single-only"
#endif

#ifdef __cplusplus
extern "C" {
#endif

// Triangle strips laid out ahead of time in the order the TA takes them.
//
// A baker cuts a mesh into chunks of one material, and each chunk into
// clusters: whole strips that face about the same way. It rounds every corner
// to a grid of 65,536 steps a side. The camera matrix holds the grid's scale
// and middle, so corners, planes and bounds are all in steps of the grid.
// Meshes that touch need the same grid, or a seam shows between them.
//
// Cull once a tick and send once a picture. A list of runs holds addresses,
// not projected points, so the camera may move between the two. The headers and
// corners must stay as they are until the last send.
//
// The loops prefetch up to 96 bytes past the end of what they read, and
// shine_stream_cull_near loads up to 20 bytes past a chunk's last corner. That
// has to be memory, but it doesn't matter what it holds. No DMA may be writing
// to it, for the cache would keep the old bytes.

// shade is 4 times the number of the corner's shade, which is its byte offset
// from shade 0 of a table. A number below 0 ends the strip, so a table has
// shades on both sides of shade 0. A shade is an intensity, or packed ARGB if
// the header asks for that.
typedef struct {
    uint32_t uv; // shine_uv16_pack
    int16_t x, y, z, shade;
} ShineStreamCorner;

// Hides a cluster from an eye that is behind all of its triangles. A baker makes
// it of three things:
//
//   axis   a unit vector near the normals of the cluster's triangles, which
//          point to the side that shows
//   steep  the cotangent of the widest angle between axis and a normal, or 64
//          if that is less
//   rise   the greatest (n . c) / (n . axis) of any triangle, where n is its
//          normal and c goes from one of its corners to the chunk's center
//
// (x, y, z) is steep * axis, and d is steep * rise - (x, y, z) . center. No plane
// works if the angle is 90 degrees or more. All four are 0 then, and the cluster
// is never hidden.
//
// The number of corners goes over the low 8 bits of d last. Raise d by
// |d| / 16384 before that. The number can lower d by up to half as much, and a
// plane whose d is too low hides too much.
typedef struct {
    float x, y, z;
    float d; // its low 8 bits are the cluster's number of corners, 3 to 255
} ShineStreamPlane;

// The first triangle of a strip is clockwise from the side that shows. A
// cluster is sent whole, with any triangles that face away, so the header must
// ask for cull mode 2. Mode 1 culls only the tiniest triangles.
//
// A mirrored picture needs mode 3 instead. A camera that mirrors the grid makes
// one, and so does a negative scale_x or scale_y. Two mirrors cancel. Clusters
// are hidden by the header's mode as well, so the wrong one hides what shows. A
// camera that flattens the grid can have either.
//
// The header is one of 32 bytes, for one volume, with 16-bit UVs and no offset
// color. Its color type is 0 if the shades are packed ARGB. If they are
// intensities, it is 2, and the header has their face color. Type 3 won't do. It
// takes the face color of the header before, which may be hidden or in another
// list.
typedef struct {
    uint32_t header[8];               // 32-byte aligned
    const ShineStreamCorner *corners; // of every cluster, in order
    const ShineStreamPlane *planes;   // one a cluster, 8-byte aligned
    uint32_t clusters;                // 1 or more
    float center[3], radius;          // a sphere around the corners, a little too big
    uint32_t unused;                  // by the library. The program may use it
} ShineStreamChunk;

// The corners from first up to end, in whole strips. If end is null, first is a
// header of 32 bytes instead, 8-byte aligned. If both are null, the list ends.
typedef struct {
    const void *first, *end;
} ShineStreamRun;

typedef struct ShineStreamLens ShineStreamLens; // the library's own

// What shine_stream_cull needs of a mesh's camera, which is an affine matrix from
// the grid to a view with +Z ahead. shine_tick_view makes one. Stretch and shrink
// are never too small. Both are exact for a camera that keeps right angles, but
// shrink is too big for one that squeezes the grid almost into a line.
//
// The camera may change before the list is sent. The list still holds all that
// shows if the camera has turned about its eye by no more than max_turn
// radians, and then moved by no more than max_move, in units of the view.
typedef struct {
    const shz_mat4x4_t *camera;
    const ShineStreamLens *lens;
    shz_vec4_t eye; // its place in the grid, with x, y and z times w. A mirror's w is below 0
    float stretch;  // the longest that a step of the grid can be in the view
    float shrink;   // the most steps in one unit of the view, times |eye.w|
    float max_move, max_turn;
} ShineStreamView;

// The most runs that a list of these chunks can take, its end included.
size_t shine_stream_room(const ShineStreamChunk *chunks, size_t count);

// List the clusters that may show, and return the address past the list's end.
// Chunks in a row with equal headers share one. Every corner in the list is
// past near_z, for any camera that view allows.
//
// A chunk that the near plane may cut goes in crossing instead, whole, for
// shine_stream_cull_near. crossing has room for count + 1 addresses, and a null
// ends it. Clobbers XMTRX.
ShineStreamRun *shine_stream_cull(const ShineStreamChunk *chunks, size_t count,
                                  const ShineStreamView *view, ShineStreamRun *runs,
                                  const ShineStreamChunk **crossing);

// The most runs that shine_stream_cull_near can put in one of its lists, the
// list's end included.
size_t shine_stream_near_room(const ShineStreamChunk *const *crossing);

// Sort the strips of the chunks that shine_stream_cull put in crossing, for the
// same view. A strip that the near plane can't reach goes in runs, a list like
// that of shine_stream_cull. One that the plane may cut goes in cut. One that is
// off the screen goes in neither. A strip that is all too near may be in cut,
// and sends nothing.
//
// Returns the address past the end of runs. Runs can go on with the list that
// shine_stream_cull made. For that, pass the address that it returned less 1:
// the first new run goes over the old list's end. cut is always a list of its
// own. Clobbers XMTRX.
ShineStreamRun *shine_stream_cull_near(const ShineStreamChunk *const *crossing,
                                       const ShineStreamView *view, ShineStreamRun *runs,
                                       ShineStreamRun *cut);

// Light one or more normals: ambient + max(0, normal . light). Each is packed.
// From the top, x, y and z take 10 bits each, as whole steps of 1/512 from -512
// to 511. Round them down, for the bits below a part are read with it and add up
// to a step.
//
// shades[0] gets the first normal's shade. If a table has shades below 0, pass
// its start and not its shade 0.
void shine_stream_light(const uint32_t *normals, float *shades, size_t count,
                        shz_vec3_t light, float ambient);

#ifdef __cplusplus
}
#endif
#endif
