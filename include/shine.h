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

// cursor points to a word holding the last 32-byte store queue address.
// Keep the word writable through frame end. Each successful open gets one close.
typedef struct {
    uint32_t *cursor;
    bool (*open)(ShineList list);
    bool (*close)(void);
} ShineOutput;

typedef struct ShineRenderer ShineRenderer;
typedef struct ShineFrame ShineFrame;

typedef struct {
    size_t bytes;
    size_t align;
} ShineRendererSize;

// Pass NULL for renderer at frame begin to select this instance.
// The default build reserves 512 deferred draws, 256 transforms and 4096 cell IDs.
ShineRenderer *shine_default_renderer(void);

// Budget one draw per deferred submission, even when it spans several lists.
// Each slot also contributes 32 cell IDs to a pool shared by all stage draws.
// max_transforms counts individual matrix copies. Instance arrays use no transform slots.
// Returns {0, 0} for zero draws or a layout that would overflow.
ShineRendererSize shine_renderer_size(unsigned max_draws, unsigned max_transforms);

// Give each renderer separate storage suitable for typed access. Keep its address fixed.
// Use the size and alignment returned for these counts. Invalid storage or
// counts return NULL, as does overlap with the active renderer.
ShineRenderer *shine_renderer_open(void *storage, size_t bytes,
                                   unsigned max_draws, unsigned max_transforms);

// Only one frame may be active across all renderers. Serialize access.
// Begin copies the view and output callbacks, then opens the solid list.
// Begin returns NULL on failure. The writer variant requires a non-NULL writer
// and borrows it until end.
ShineFrame *shine_frame_begin(ShineRenderer *renderer, const ShineView *view,
                              const ShineOutput *output);
ShineFrame *shine_frame_begin_writer(ShineRenderer *renderer, const ShineView *view,
                                     ShineWriter *writer,
                                     bool (*open)(ShineList list),
                                     bool (*close)(void));

// End every successful begin, even after a draw fails. Each deferred list
// preserves submission order. A rejected draw makes end return false.
// A failed list callback also stops later lists. Submitted packets remain in the output.
bool shine_frame_end(ShineFrame *frame);

// Stats belong to the renderer and reset when it starts a new view.
// A NULL frame selects the default renderer's stats.
const ShineStats *shine_frame_stats(const ShineFrame *frame);
ShinePvr *shine_frame_pvr(ShineFrame *frame);

// A true result means the frame accepted the draw. Check end for emission errors.
// NULL means identity for a single transform. Deferred draws copy that matrix,
// cell IDs, individual sprites and dynamic mesh descriptors.
// Keep borrowed assets, materials and buffers unchanged until end.
// Instance arrays, poses, batch descriptors and shadow descriptors are all borrowed.
bool shine_frame_draw_stage(ShineFrame *frame, ShineStage *stage);
bool shine_frame_draw_cells(ShineFrame *frame, ShineStage *stage,
                            const uint16_t *cells, size_t count);
bool shine_frame_draw_model(ShineFrame *frame, const ShineModel *model,
                            const shz_mat4x4_t *transform);
bool shine_frame_draw_instances(ShineFrame *frame, const ShineModel *model,
                                const shz_mat4x4_t *transforms, size_t count);
bool shine_frame_draw_mesh(ShineFrame *frame, const ShineMesh *mesh,
                           const shz_mat4x4_t *transform,
                           const ShineMaterial *material);
bool shine_frame_draw_actor(ShineFrame *frame, const ShineActor *actor,
                            const shz_mat4x4_t *transform,
                            const shz_mat4x4_t *pose, size_t bone_count);
bool shine_frame_draw_dynamic_mesh(ShineFrame *frame, const ShineDynamicMesh *mesh,
                                   const shz_mat4x4_t *transform,
                                   const ShineMaterial *material);
bool shine_frame_draw_strip(ShineFrame *frame, const ShineVertex *vertices,
                            size_t count, const shz_mat4x4_t *transform,
                            const ShineMaterial *material);
bool shine_frame_draw_sprite(ShineFrame *frame, const ShineMaterial *material,
                             ShineSprite sprite);
bool shine_frame_draw_sprites(ShineFrame *frame, const ShineSprites *batch);
bool shine_frame_draw_particles(ShineFrame *frame, const ShineParticles *batch);
bool shine_frame_draw_shadow(ShineFrame *frame, const ShineShadow *shadow);

// The callback runs with its list open. Solid passes run immediately, others at frame end.
// Keep data alive until then. Submit complete primitives and preserve the store queues.
// Leave the list open and the frame active when the callback returns.
typedef void (*ShinePass)(const void *data);
bool shine_frame_draw_pass(ShineFrame *frame, ShineList list,
                           ShinePass pass, const void *data);

// Default-renderer frame API. Submit one view into a ready scene.
// Always call shine_end after a successful begin, even on a draw error.
bool shine_begin(const ShineView *view, const ShineOutput *output);
bool shine_end(void);
const ShineStats *shine_stats(void);

// Default-renderer draw wrappers; follow the same borrow rules as frame draws.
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

// The same callback and data lifetime rules apply as for shine_frame_draw_pass.
bool shine_draw_pass(ShineList list, ShinePass pass, const void *data);

#ifdef __cplusplus
}
#endif

#endif
