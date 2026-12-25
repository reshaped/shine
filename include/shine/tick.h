#ifndef SHINE_TICK_H
#define SHINE_TICK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <shine/dc_hw.h>
#include <shine/points.h>
#include <shine/stream.h>
#include <shine/world.h>

#ifdef __cplusplus
extern "C" {
#endif

// A tick's drawing, kept as records and sent once for each picture.
//
// A program that moves its world 30 times a second can show 60 pictures. Once a
// tick it culls, lights and records what it draws. Then it sends the records
// twice: for the picture between the last tick and this one, and for the final
// picture, which is this tick's own.
//
// The tick keeps the addresses of what a mesh is made of. Its headers, corners,
// points and shades must stay as they are until the tick is sent for the last
// time.
//
// In the picture between, a point is at the middle of the straight line from
// its place in the last tick to its place in this one. A turn takes it along an
// arc instead, so what turns is drawn a little too small. If the camera turns
// by 10 degrees, that puts the points of a 640x480 picture up to 1.7 pixels off.
// A mesh that turns shrinks to the cosine of half its angle: to 0.87 at 60
// degrees a tick. A mesh of stream.h that turns farther, such as a wheel, keeps
// its size. A body of points.h goes on shrinking, to nothing at 180, for its
// meshes have to meet at their joints.
//
// Only the matrices of a mesh are blended. Its points and shades are the same in
// both pictures. So a mesh that the program changes point by point, such as
// skin, is already in this tick's shape in the picture between.

typedef enum {
    SHINE_TICK_BETWEEN, // halfway from the last tick to this one
    SHINE_TICK_FINAL,
} ShineTickPicture;

// What a mesh of stream.h and one of points.h have in common.
typedef struct {
    // An affine matrix from the mesh to this tick's view, with +Z ahead. If it
    // is null, this is the mesh of the draw before, for another list.
    const shz_mat4x4_t *camera;

    // Says which mesh this is, so that the tick finds the matrix that it had in
    // the last tick. Pass 0 for a mesh that stands still in the world. Any
    // other mesh has a number of its own, the same in every tick. The order of
    // drawing can't give that number, for a mesh that comes or goes changes the
    // order.
    //
    // A mesh whose number wasn't in the last tick moves only as the camera
    // does. So give a new number to a mesh that jumps. If a number comes twice in
    // a tick, each draw has its own camera. In the next tick, that number goes on
    // from the first draw's.
    uint64_t key;

    // A list of runs, as stream.h or points.h has it. One that was written where
    // shine_tick_runs said is the tick's own. Any other must stay as it is until
    // the last send, like the corners.
    const ShineStreamRun *runs;

    // Alpha, red, green and blue, to multiply the face color of every header.
    // Null leaves the headers as they are. A header that asks for packed colors
    // has no face color, so tint the shades of such a mesh instead.
    const float *color;

    ShineHwList list; // the TA's list, which the headers name too
} ShineTickDraw;

// The rest of a mesh of points.h. A body is meshes that are linked, as there.
typedef struct {
    const float *points; // 3 floats each
    const void *shades;  // one for each point, as in stream.h

    // Where the projected points of a picture go. This is 32-byte aligned. If
    // count is odd, the place after the last is lost. All bodies can share one
    // array, for each is sent before the next is projected.
    ShinePointsPlace *places;

    uint16_t stride; // the bytes from one point to the next
    uint16_t count;  // or 0 if this is the mesh of the draw before, for another list

    bool is_linked; // to the draw before, as the next mesh of its body

    // Whether a point of the body may be too near in either picture. If this is
    // true, runs starts with a header, which tells a cut what the shades are. If
    // it is false and a point of the body so far is too near, the body ends
    // there: that picture gets neither this mesh nor any that is linked to it.
    bool may_be_near;
} ShineTickPoints;

typedef struct {
    // In the picture between, a point that stands still in the world is up to
    // max_move + max_turn * distance from its place in this tick's view, where
    // distance is from the eye. When you test a sphere around a body against
    // the view, let it reach that much farther. If the body moves, add half of
    // how far it went since the last tick.
    float max_move, max_turn;

    struct ShineTickState *state; // the library's own, in the tick's memory
} ShineTick;

// Give a tick its memory, which is cached and 32-byte aligned. Returns false if
// it is too small for the keys.
//
// most_keys is how many meshes with a key a tick can have. It is below 65,535.
// Each takes up to 160 bytes, and the tick itself up to 640. The rest of the
// memory is for records. One takes 32 bytes, and 64 for its matrix if the mesh
// has no key, or one that came before in the tick. A list takes 8 for each run
// and 8 for its end, rounded up to 32. A header with a color takes 32.
//
// list_bytes is how much each of the TA's lists can take in a picture, as for
// shine_hw_set_list_buffers. That function ignores the opaque list's size, and
// this one doesn't. No list takes more than SHINE_SQ_TA_BURST_BYTES, so a size
// above that counts as that.
bool shine_tick_init(ShineTick *tick, void *memory, size_t bytes, unsigned most_keys,
                     const uint32_t list_bytes[SHINE_HW_LIST_COUNT]);

// Start a tick, and drop the records of the last. This takes the lens of view,
// whose near_z is above 0, and ignores its eye and max_depth. world_to_view may
// turn, mirror and move the world, but not stretch it.
//
// is_cut says that this tick doesn't go on from the last one. Both pictures are
// then the same. Under one lens, a camera that turns by over 60 degrees always
// makes a cut, and one that turns about a slanted axis can make it from 50
// degrees on. A change of lens counts as a stretch of the view, and can move
// both limits.
//
// Clobbers XMTRX, as all functions below do except shine_tick_runs and
// shine_tick_packets.
void shine_tick_begin(ShineTick *tick, const ShineWorldView *view,
                      const shz_mat4x4_t *world_to_view, bool is_cut);

// Prepare to cull a mesh of stream.h for both pictures. Pass the camera and the
// key that the mesh's draw will have. The camera may stretch or shear the grid,
// or flatten it into a shadow. The result keeps the address of the camera, and
// one in the tick's memory.
//
// Record the mesh before you call this for another. The tick finds here whether
// the mesh turned by over 60 degrees, and its draw has to know that.
//
// Planes hide nothing of a mesh that turns far in a tick, nor of a shadow whose
// key was in the last one. The list then has the clusters that face away too,
// and the TA's cull mode hides them.
ShineStreamView shine_tick_view(ShineTick *tick, const shz_mat4x4_t *camera, uint64_t key);

// Where to write the list of the next draw, if it has up to so many runs, its
// end included. The tick takes only what the list turns out to need, once the
// draw is recorded. Returns null if there is no room, which refuses the draw.
ShineStreamRun *shine_tick_runs(ShineTick *tick, size_t runs);

// The next three record a draw. If it doesn't fit in the tick's memory, its keys
// or the TA's list, they take nothing, and return false or null. That refuses
// the draw, and also every draw that goes on from it: one without a camera, or
// the next mesh of its body.

// Record a mesh of stream.h. cut is the list of that name from
// shine_stream_cull_near, or null. The tick copies it, so it can't be in the
// tick's memory. shades is the address of shade 0.
//
// If both lists are empty, this keeps only the mesh's matrix. Do that for a
// mesh or a body with a key while it is off the screen. When it comes into
// view, the picture between then has it halfway.
bool shine_tick_stream(ShineTick *tick, const ShineTickDraw *draw, const ShineStreamRun *cut,
                       const void *shades);

// Record a mesh of points.h. The meshes of a body must come one after another.
bool shine_tick_points(ShineTick *tick, const ShineTickDraw *draw, const ShineTickPoints *points);

// Record up to 65,535 packets that have their places on the screen already,
// such as those of text. They are the same in both pictures. Returns where to
// write them.
uint32_t *shine_tick_packets(ShineTick *tick, ShineHwList list, size_t count);

// Send every record for one picture, in the order of recording. cursors has the
// place in each list where its next packet goes, from shine_hw_list_cursor.
// This moves it past the packets that it writes, for shine_hw_list_commit. A
// list without records needs no cursor. The caller owns both store queues.
//
// Commit only a cursor that moved. The driver gives an empty opaque list the
// header that the TA needs, but not once that list has been committed.
void shine_tick_send(const ShineTick *tick, ShineTickPicture picture,
                     uint32_t *cursors[SHINE_HW_LIST_COUNT]);

// A whole tick, with a mesh of stream.h, and a mesh of points.h in two lists:
//
//     shine_tick_begin(&tick, &view, &world_to_view, is_cut);
//
//     // If nothing of the mesh shows, both lists are empty. Record it all the
//     // same, so that the next tick knows where it was.
//     ShineStreamView seen = shine_tick_view(&tick, &camera, key);
//     ShineStreamRun *runs = shine_tick_runs(&tick, shine_stream_room(chunks, count));
//     if (runs) {
//         ShineStreamRun *stop = shine_stream_cull(chunks, count, &seen, runs, crossing);
//         size_t near = shine_stream_near_room(crossing); // cut has room for as many
//         if (shine_tick_runs(&tick, (size_t)(stop - runs) + near)) { // still at runs
//             shine_stream_cull_near(crossing, &seen, stop - 1, cut);
//             ShineTickDraw mesh = {.camera = &camera, .key = key, .runs = runs};
//             shine_tick_stream(&tick, &mesh, cut, shades);
//         }
//     }
//
//     ShineTickDraw body = {.camera = &body_camera, .key = body_key, .runs = solid};
//     ShineTickPoints points = {.points = body_points, .shades = body_shades, .places = places,
//                               .stride = 12, .count = body_count};
//     shine_tick_points(&tick, &body, &points);
//     body = (ShineTickDraw){.runs = glass, .list = SHINE_HW_LIST_TRANS_POLY};
//     points.count = 0;
//     shine_tick_points(&tick, &body, &points);
//
//     for (int picture = SHINE_TICK_BETWEEN; picture <= SHINE_TICK_FINAL; ++picture) {
//         shine_hw_begin_scene();
//         uint32_t *starts[SHINE_HW_LIST_COUNT], *cursors[SHINE_HW_LIST_COUNT];
//         for (int i = 0; i < SHINE_HW_LIST_COUNT; ++i)
//             starts[i] = cursors[i] = shine_hw_list_cursor(i);
//         shine_tick_send(&tick, picture, cursors);
//         for (int i = 0; i < SHINE_HW_LIST_COUNT; ++i)
//             if (cursors[i] != starts[i])
//                 shine_hw_list_commit(i, cursors[i]);
//         shine_hw_end_scene();
//         shine_hw_flip(NULL, NULL, NULL);
//     }

#ifdef __cplusplus
}
#endif
#endif
