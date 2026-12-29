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

// A world updated 30 times a second can show 60 pictures a second.
// Cull, light and record the meshes once per tick. Send the records
// twice, first for the picture halfway between ticks and then for this
// tick's final picture.
//
// The tick borrows each mesh's headers, corners, points and shades.
// Keep them unchanged until the last send.
//
// The halfway picture blends matrices linearly, so a turning mesh shrinks a
// little: to 87% for a turn of 60 degrees. For a stream mesh with a key, a
// turn of more than about 60 degrees is halved as a rotation instead. Past
// about 150 degrees the halfway picture takes this tick's orientation.
//
// Flattened meshes and meshes that change winding keep the linear blend.
// Indexed points also keep it so linked meshes meet at their joints.
//
// Only matrices change between pictures. Both pictures use this tick's
// points and shades, even for a mesh deformed point by point, such as skin.

typedef enum {
    SHINE_TICK_BETWEEN, // halfway from the last tick to this one
    SHINE_TICK_FINAL,
} ShineTickPicture;

// Draw parameters shared by streams and indexed points.
typedef struct {
    // Affine transform from the mesh to this tick's view, with +Z ahead.
    // NULL draws the last mesh again, in another list, and ignores key. It is
    // refused if that mesh was.
    const shz_mat4x4_t *camera;

    // Use zero for a mesh fixed in the world. Give each moving mesh a
    // stable nonzero key so it keeps its history when draw order changes.
    // A mesh absent from the last tick moves only with the camera. Give
    // a mesh a new key when it jumps.
    //
    // Draws that repeat a key can supply different cameras. The next tick
    // starts from the first one accepted.
    uint64_t key;

    // A list from shine_tick_runs is the tick's. Keep any other unchanged
    // until the last send.
    const ShineStreamRun *runs;

    // Alpha, red, green and blue, to multiply the face color of every header.
    // Null leaves the headers as they are. A header that asks for packed colors
    // has no face color, so tint the shades of such a mesh instead.
    const float *color;

    ShineHwList list; // the TA's list, which the headers name too
} ShineTickDraw;

// Additional draw parameters for a mesh of indexed points. See points.h.
typedef struct {
    // Align each point and shade to 4 bytes.
    const float *points; // 3 floats each
    const void *shades;  // one intensity or packed ARGB color per point

    // Start this mesh's projected points on a 32-byte boundary. For
    // an odd count, reserve one extra place. The SH-4 loop can overwrite
    // it. Bodies can share the array because each one is sent before
    // the next is projected.
    ShinePointsPlace *places;

    uint16_t stride; // bytes between successive points
    uint16_t count;  // points, or zero to reuse the previous mesh's points

    bool is_linked; // continues the previous mesh's body

    // Set this if any point in the body may be on or behind the near
    // plane in either picture. Then each nonempty list must start with
    // a header that specifies the shade format. An empty list still
    // projects the mesh's points for later meshes.
    //
    // If false and any point projected so far in this body is too near,
    // this picture skips this draw and the rest of the body.
    bool may_be_near;
} ShineTickPoints;

typedef struct {
    // For a stationary world point at distance d from the eye, the
    // midpoint picture moves it by at most max_move + max_turn * d
    // in view units. Expand the body's bounding sphere by this much
    // when culling. For a moving body add half its travel since last tick.
    float max_move, max_turn;

    struct ShineTickState *state; // the library's own, in the tick's memory
} ShineTick;

// Bytes for the tick, its key tables and records, a multiple of 32. Zero for
// too many keys or a byte count that overflows size_t.
//
// Add room for what draws store: 64 bytes for a camera whose key is zero or
// repeated, 64 for a corrected turn, sizeof(ShineStreamRun) for each run and
// end marker, with each list rounded up to 32 bytes, and 32 for each colored
// header or packet from shine_tick_packets.
size_t shine_tick_size(unsigned most_keys, size_t records);

// Supply cached, 32-byte-aligned memory. most_keys limits the distinct
// nonzero keys per tick. Initialization fails for most_keys >= 65535 or
// too little room for the tick and key tables. In either case it returns
// false without changing tick or memory.
//
// list_bytes is the room for one picture in each TA list, the opaque one
// included. Allow 32 bytes for a header or corner, and 128 for a corner in a
// cut list or in a mesh with may_be_near set. Each budget stops at
// SHINE_SQ_TA_BURST_BYTES.
bool shine_tick_init(ShineTick *tick, void *memory, size_t bytes, unsigned most_keys,
                     const uint32_t list_bytes[SHINE_HW_LIST_COUNT]);

// Discard the previous records and start a tick. Use the lens in view
// and ignore the eye and max_depth. Keep near_z positive. Choose units
// so every projected depth, including near_z, squares to a normal float.
// world_to_view may rotate, mirror and translate the world while
// preserving lengths.
//
// Set is_cut to discard the previous tick's motion history. Both pictures then
// show the current tick. A camera turn of more than 50 to 60 degrees counts as
// a cut anyway. So can a change of lens.
//
// Clobbers XMTRX, as all functions below do except shine_tick_runs and
// shine_tick_packets.
void shine_tick_begin(ShineTick *tick, const ShineWorldView *view,
                      const shz_mat4x4_t *world_to_view, bool is_cut);

// Prepare one stream mesh for culling in both pictures. Pass the camera
// and key of the next draw. The camera may stretch or shear the grid or
// flatten it into a shadow. The result borrows camera and the tick's lens.
//
// The next draw must be this mesh's. shine_tick_runs can come before it.
ShineStreamView shine_tick_view(ShineTick *tick, const shz_mat4x4_t *camera, uint64_t key);

// Return space for up to runs entries, including the end marker. The
// tick keeps only the entries used when it records the draw. A zero
// request or insufficient room refuses the draw and returns null.
//
// This checks room for the runs and one record. The draw may still need
// more space for a matrix or colored headers.
ShineStreamRun *shine_tick_runs(ShineTick *tick, size_t runs);

// The next three functions record draws. A refusal takes no tick memory,
// keys or TA list space. shine_tick_stream and shine_tick_points return
// false on refusal and shine_tick_packets returns null.
//
// The tick refuses a draw that would exceed any of these limits, and
// every draw that depends on a refused draw, including a draw with a
// null camera or the next linked mesh.
//
// A run needs two stream corners or one indexed corner at least. The tick
// checks sizes only, not corner types or strips.

// Record a stream mesh. Pass the cut list from shine_stream_cull_near
// or null. The tick copies cut from outside its own memory. Pass the
// 4-byte-aligned address of shade 0 as shades.
//
// Two empty lists record the camera without sending packets. Keep
// recording a hidden mesh's key so the next tick can interpolate when
// the mesh comes back into view.
bool shine_tick_stream(ShineTick *tick, const ShineTickDraw *draw, const ShineStreamRun *cut,
                       const void *shades);

// Record a mesh of indexed points. Record a body's meshes consecutively.
bool shine_tick_points(ShineTick *tick, const ShineTickDraw *draw, const ShineTickPoints *points);

// Reserve up to 65,535 packets already in screen coordinates, such as
// text. Returns where to write them. Both pictures use the same packets.
uint32_t *shine_tick_packets(ShineTick *tick, ShineHwList list, size_t count);

// Send one picture in recording order. The caller owns both store queues.
// Get the next free packet for each list from shine_hw_list_cursor.
// shine_tick_send advances each cursor past the packets it writes.
// A list that sends nothing can have a null cursor.
//
// Each staged list needs room at its cursor for every packet this picture can
// send. This function doesn't check. The budget given to shine_tick_init
// suffices.
//
// Call shine_hw_list_commit only for a cursor that moved. The driver gives
// an empty opaque list the header that the TA needs, but only if the caller
// left that list uncommitted.
void shine_tick_send(const ShineTick *tick, ShineTickPicture picture,
                     uint32_t *cursors[SHINE_HW_LIST_COUNT]);

// One tick, with a stream mesh and an indexed mesh in two lists. The indexed
// points stay past the near plane.
//
//     shine_tick_begin(&tick, &view, &world_to_view, is_cut);
//
//     // Record the camera even when culling leaves both lists empty.
//     ShineStreamView seen = shine_tick_view(&tick, &camera, key);
//     ShineStreamRun *runs = shine_tick_runs(&tick, shine_stream_room(chunks, count));
//     if (runs) {
//         ShineStreamRun *stop = shine_stream_cull(chunks, count, &seen, runs, crossing);
//         size_t listed = (size_t)(stop - runs - 1); // omit the end marker
//         size_t near_runs = shine_stream_near_room(crossing);
//         // Give cut room for near_runs too.
//         if (near_runs && shine_tick_runs(&tick, listed + near_runs)) {
//             shine_stream_cull_near(crossing, &seen, stop - 1, cut);
//             ShineTickDraw mesh = {.camera = &camera, .key = key, .runs = runs};
//             shine_tick_stream(&tick, &mesh, cut, shades);
//         }
//     }
//
//     ShineTickDraw body = {.camera = &body_camera, .key = body_key, .runs = solid};
//     ShineTickPoints points = {.points = body_points, .shades = body_shades, .places = places,
//                               .stride = sizeof(float[3]), .count = body_count};
//     shine_tick_points(&tick, &body, &points);
//     body = (ShineTickDraw){.runs = glass, .list = SHINE_HW_LIST_TRANS_POLY};
//     points.count = 0;
//     shine_tick_points(&tick, &body, &points);
//
//     // The driver only accepts new list buffers between scenes.
//     if (!shine_hw_list_cursor(SHINE_HW_LIST_TRANS_POLY))
//         return false;
//
//     for (int picture = SHINE_TICK_BETWEEN; picture <= SHINE_TICK_FINAL; ++picture) {
//         shine_hw_begin_scene();
//         uint32_t *starts[SHINE_HW_LIST_COUNT], *cursors[SHINE_HW_LIST_COUNT];
//         for (int i = 0; i < SHINE_HW_LIST_COUNT; ++i)
//             starts[i] = cursors[i] = shine_hw_list_cursor(i);
//         if (!shine_hw_scene_open() || !cursors[SHINE_HW_LIST_OPAQUE_POLY])
//             return false; // retry when channel 2 is idle
//         shine_tick_send(&tick, picture, cursors);
//         for (int i = 0; i < SHINE_HW_LIST_COUNT; ++i)
//             if (cursors[i] != starts[i])
//                 shine_hw_list_commit(i, cursors[i]);
//         shine_hw_end_scene();
//         shine_hw_flip(NULL, NULL, NULL);
//         if (shine_hw_dma_faulted())
//             return false; // keep the buffers alive until the driver recovers
//     }

#ifdef __cplusplus
}
#endif
#endif
