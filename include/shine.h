#ifndef SHINE_H
#define SHINE_H

#include <shine/pvr.h>
#include <shine/shadow_field.h>
#include <shine/skin.h>
#include <shine/volume.h>
#include <shine/world.h>

#ifdef __cplusplus
extern "C" {
#endif

// Where a frame's packets go. shine_begin opens the solid list. shine_end
// closes it, then opens and closes each later list that has queued draws, in
// ShineList order. A list whose open fails gets no close.
//
// The frame borrows the writer until shine_end returns. open must point the
// writer at the new list:
//
//   TA            *writer = shine_writer_ta(address of the list's first packet)
//   RAM           *writer = shine_writer_ram(the list's buffer, packets it holds)
//   store queues  Nothing. The cursor names a queue, not a list.
//
// In close, the dest of a TA or RAM writer is the end of the list. The writer
// must already be valid at shine_begin, as shine_writer_ram(NULL, 0) is. It
// can't switch to or from the store queues within a frame.
typedef struct {
    ShineWriter *writer;
    bool (*open)(ShineList list);
    bool (*close)(void);
} ShineOutput;

// Stream every list straight to the TA. Use between shine_hw_begin_scene and
// shine_hw_end_scene, without list buffers or manual list writes. The caller
// owns both store queues until shine_end returns.
const ShineOutput *shine_hw_output(void);

// Start a frame with copies of view and output. Only one can be open at a time.
// Serialize calls from different threads. Returns false, and opens no frame, if
// one is already open, the view or output is invalid, or the solid list fails
// to open.
bool shine_begin(const ShineView *view, const ShineOutput *output);

// Send the queued draws and end the frame. Every successful shine_begin needs
// this call, even after a failed draw. Returns false if no frame was open, a
// draw failed or a list callback failed. A failed callback also stops the lists
// after it. Packets already sent stay in the output.
bool shine_end(void);

// Statistics of the open frame, or of the last one if none is open.
// shine_begin clears them just before it opens the solid list.
const ShineStats *shine_stats(void);

// Solid packets go out as they are drawn. A draw that uses any later list also
// waits in a queue for shine_end, where each list keeps the order of its draws.
// One frame's queue holds:
enum {
    SHINE_MAX_QUEUED_DRAWS      = 512,  // A draw on several lists counts once.
    SHINE_MAX_QUEUED_TRANSFORMS = 256,  // One per queued draw with a transform. Instances take none.
    SHINE_MAX_QUEUED_CELLS      = 4096  // Cell IDs of its queued stage draws.
};

// Every draw, here and in sprites.h and shadow.h, returns true once the open
// frame accepts it. An invalid argument, a full queue or a call from inside a
// callback rejects the whole draw: it sends nothing, and shine_end returns
// false. An accepted draw can still fail while it is sent, for lack of room or
// a malformed strip. Only shine_end reports that.
//
// The frame copies single transforms, cell IDs and ShineDynamicMesh structs. It
// borrows whatever else a draw points to, directly or through a struct. Keep
// that unchanged until shine_end returns.
//
// A NULL transform means identity. A stage out of view is accepted, but a cell
// ID that the stage lacks is not.
bool shine_draw_stage(ShineStage *stage);
bool shine_draw_cells(ShineStage *stage, const uint16_t *cells, size_t count);
bool shine_draw_model(const ShineModel *model, const shz_mat4x4_t *transform);
bool shine_draw_instances(const ShineModel *model,
                          const shz_mat4x4_t *transforms, size_t count);
bool shine_draw_actor(const ShineActor *actor, const shz_mat4x4_t *transform,
                      const shz_mat4x4_t *pose, size_t bone_count);
bool shine_draw_mesh(const ShineMesh *mesh, const shz_mat4x4_t *transform,
                     const ShineMaterial *material);
bool shine_draw_dynamic_mesh(const ShineDynamicMesh *mesh,
                             const shz_mat4x4_t *transform,
                             const ShineMaterial *material);

// One unindexed triangle strip of 3 to SHINE_BLOCK_VERTICES vertices.
bool shine_draw_strip(const ShineVertex *vertices, size_t count,
                      const shz_mat4x4_t *transform, const ShineMaterial *material);

// Passes run immediately for solids and during shine_end for later lists.
// Send whole primitives and advance the borrowed writer, including any finite
// packet limit. Return false to report a draw failure through shine_end.
typedef bool (*ShinePass)(ShineWriter *writer, const void *data);
bool shine_draw_pass(ShineList list, ShinePass pass, const void *data);

#ifdef __cplusplus
}
#endif

#endif
