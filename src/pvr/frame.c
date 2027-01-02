// Opaque work runs immediately. One queue entry covers every deferred
// list in a mixed draw. Each list replays those entries in submission order.
#include <shine.h>
#include "draw.h"
#include <stdalign.h>
#include <string.h>

typedef enum {
    DRAW_GEOMETRY,
    DRAW_INSTANCES,
    DRAW_STAGE,
    DRAW_ACTOR,
    DRAW_SPRITE,
    DRAW_SPRITES,
    DRAW_PARTICLES,
    DRAW_SPLATS,
    DRAW_SHADOW,
    DRAW_EXCLUSION_SHADOW,
    DRAW_PASS
} DrawKind;

typedef struct {
    unsigned lists;
    DrawKind kind;
    union {
        Geometry geometry;
        struct {
            const ShineModel *model;
            const shz_mat4x4_t *transforms;
            size_t count;
        } instances;
        struct {
            ShineStage *stage;
            StageSlice slice;
        } stage;
        struct {
            const ShineActor *actor;
            const shz_mat4x4_t *transform;
            const shz_mat4x4_t *pose;
            size_t bone_count;
        } actor;
        struct {
            const ShineMaterial *material;
            ShineSprite rect;
        } sprite;
        const ShineSprites *sprites;
        const ShineParticles *particles;
        const ShineSplatBatch *splats;
        const ShineShadow *shadow;
        struct {
            ShinePass submit;
            const void *data;
        } pass;
    };
} Draw;

// Callbacks run while BUSY. Only DRAWING accepts a draw or shine_end, so a
// callback can't change the queue or end the frame that called it.
typedef enum { IDLE, DRAWING, BUSY } Phase;

static struct {
    ShinePvr pvr; // stats.queued counts the entries of queue in use.
    ShineOutput output;
    uint32_t id;
    unsigned transforms, cells; // Entries of copied_* in use.
    unsigned pending;           // 1 << ShineList for each list with a queued draw.
    Phase phase;
} frame;
static Draw queue[SHINE_MAX_QUEUED_DRAWS];
static alignas(32) shz_mat4x4_t copied_transforms[SHINE_MAX_QUEUED_TRANSFORMS];
static uint16_t copied_cells[SHINE_MAX_QUEUED_CELLS];

static unsigned bit(ShineList list)
{
    return 1u << list;
}

static bool reject(void)
{
    if (frame.phase != IDLE)
        ++frame.pvr.stats.rejected;
    return false;
}

bool shine_begin(const ShineView *view, const ShineOutput *output)
{
    if (frame.phase != IDLE || !output || !output->open || !output->close ||
        !shine_pvr_begin(&frame.pvr, view, output->writer))
        return false;
    frame.output = *output;
    // Stage preparation reserves zero for calls outside the frame API.
    if (!++frame.id)
        frame.id = 1;
    frame.transforms = 0;
    frame.cells = 0;
    frame.pending = 0;
    frame.phase = BUSY;
    bool opened = frame.output.open(SHINE_SOLID);
    frame.phase = opened ? DRAWING : IDLE;
    return opened;
}

const ShineStats *shine_stats(void)
{
    return &frame.pvr.stats;
}

static void submit(const Draw *draw, ShineList list)
{
    ShinePvr *pvr = &frame.pvr;
    switch (draw->kind) {
    case DRAW_GEOMETRY:
        shine_emit_geometry(pvr, &draw->geometry, list);
        break;
    case DRAW_INSTANCES:
        for (size_t i = 0; i < draw->instances.count; ++i) {
            Geometry g = {.model = draw->instances.model,
                          .transform = &draw->instances.transforms[i]};
            shine_emit_geometry(pvr, &g, list);
        }
        break;
    case DRAW_STAGE:
        shine_emit_stage_slice(pvr, draw->stage.stage, &draw->stage.slice, list);
        break;
    case DRAW_ACTOR:
        shine_emit_actor(pvr, draw->actor.actor, draw->actor.transform,
                         draw->actor.pose, draw->actor.bone_count, NULL);
        break;
    case DRAW_SPRITE:
        shine_emit_sprite(pvr, draw->sprite.material, draw->sprite.rect);
        break;
    case DRAW_SPRITES:
        shine_emit_sprites(pvr, draw->sprites);
        break;
    case DRAW_PARTICLES:
        shine_emit_particles(pvr, draw->particles);
        break;
    case DRAW_SPLATS:
        shine_emit_splats(pvr, draw->splats);
        break;
    case DRAW_SHADOW:
        if (list == SHINE_TRANS_SHADOWS)
            shine_emit_trans_shadow(pvr, draw->shadow);
        else
            shine_emit_shadow(pvr, draw->shadow);
        break;
    case DRAW_EXCLUSION_SHADOW:
        shine_emit_exclusion_shadow(pvr, draw->shadow);
        break;
    case DRAW_PASS: {
        Phase phase = frame.phase;
        frame.phase = BUSY;
        if (!draw->pass.submit(frame.output.writer, draw->pass.data))
            ++pvr->stats.rejected;
        frame.phase = phase;
        // The pass can leave another polygon header active.
        shine_pvr_invalidate(pvr);
        break;
    }
    }
}

static bool copy_transform(const shz_mat4x4_t **transform)
{
    if (!*transform)
        return true;
    if (frame.transforms == SHINE_MAX_QUEUED_TRANSFORMS)
        return false;
    shz_mat4x4_t *copy = &copied_transforms[frame.transforms++];
    shz_mat4x4_copy(copy, *transform);
    *transform = copy;
    return true;
}

static bool copy_cells(StageSlice *slice)
{
    if (slice->count > SHINE_MAX_QUEUED_CELLS - frame.cells)
        return false;
    uint16_t *copy = &copied_cells[frame.cells];
    memcpy(copy, slice->cells, slice->count * sizeof *copy);
    frame.cells += slice->count;
    slice->cells = copy;
    return true;
}

// Point a queued draw at copies of the transform or cells that its caller may
// reuse before shine_end.
static bool copy_for_queue(Draw *draw)
{
    switch (draw->kind) {
    case DRAW_GEOMETRY: return copy_transform(&draw->geometry.transform);
    case DRAW_ACTOR:    return copy_transform(&draw->actor.transform);
    case DRAW_STAGE:    return copy_cells(&draw->stage.slice);
    default:            return true;
    }
}

static bool schedule(Draw *draw)
{
    unsigned later = draw->lists & ~bit(SHINE_SOLID);
    // Reserve the deferred part first. A full queue must reject the whole
    // draw before any opaque packets reach the TA.
    if (later) {
        if (frame.pvr.stats.queued == SHINE_MAX_QUEUED_DRAWS || !copy_for_queue(draw))
            return reject();
        queue[frame.pvr.stats.queued++] = *draw;
        frame.pending |= later;
    }
    if (draw->lists & bit(SHINE_SOLID))
        submit(draw, SHINE_SOLID);
    return true;
}

static bool valid(const ShineMaterial *material)
{
    return material && material->header[0] &&
           (unsigned)material->blend <= SHINE_PUNCH_MULTIPLY;
}

static unsigned map_world_lists(unsigned wlists)
{
    unsigned out = 0;
    if (wlists & (1u << SHINE_WLIST_OPAQUE)) out |= bit(SHINE_SOLID);
    if (wlists & (1u << SHINE_WLIST_PUNCH))  out |= bit(SHINE_PUNCH);
    if (wlists & (1u << SHINE_WLIST_TRANS))  out |= bit(SHINE_BLENDED);
    return out;
}

static bool schedule_stage(ShineStage *stage, const uint16_t *cells,
                           size_t count, bool explicit_cells)
{
    StageSlice slice;
    if (!shine_stage_prepare_frame(stage, &frame.pvr.view, frame.id,
                                   cells, count, explicit_cells, &slice))
        return reject();
    Draw draw = {.kind = DRAW_STAGE, .lists = map_world_lists(slice.lists),
                 .stage = {stage, slice}};
    if (!draw.lists)
        return true;
    return schedule(&draw);
}

bool shine_draw_stage(ShineStage *stage)
{
    if (frame.phase != DRAWING || !stage)
        return reject();
    return schedule_stage(stage, NULL, 0, false);
}

bool shine_draw_cells(ShineStage *stage, const uint16_t *cells, size_t count)
{
    if (frame.phase != DRAWING || !stage || (!cells && count))
        return reject();
    if (!count)
        return true;
    return schedule_stage(stage, cells, count, true);
}

bool shine_draw_model(const ShineModel *model, const shz_mat4x4_t *transform)
{
    if (frame.phase != DRAWING || !model || !model->mesh || !model->lists)
        return reject();
    Draw draw = {.kind = DRAW_GEOMETRY, .lists = model->lists,
                 .geometry = {.model = model, .transform = transform}};
    return schedule(&draw);
}

bool shine_draw_instances(const ShineModel *model,
                          const shz_mat4x4_t *transforms, size_t count)
{
    if (frame.phase != DRAWING || !model || !model->mesh || !model->lists ||
        (!transforms && count))
        return reject();
    if (!count)
        return true;
    Draw draw = {.kind = DRAW_INSTANCES, .lists = model->lists,
                 .instances = {model, transforms, count}};
    return schedule(&draw);
}

bool shine_draw_mesh(const ShineMesh *mesh, const shz_mat4x4_t *transform,
                     const ShineMaterial *material)
{
    if (frame.phase != DRAWING || !mesh || !mesh->data ||
        (mesh->block_count && !mesh->blocks) || !valid(material))
        return reject();
    Draw draw = {.kind = DRAW_GEOMETRY, .lists = bit(list_for(material->blend)),
                 .geometry = {.mesh = mesh, .transform = transform,
                              .material = material}};
    return schedule(&draw);
}

bool shine_draw_actor(const ShineActor *actor, const shz_mat4x4_t *transform,
                      const shz_mat4x4_t *pose, size_t bone_count)
{
    if (frame.phase != DRAWING || !actor || !pose || !bone_count)
        return reject();
    const ShineMaterial *mat = shine_actor_material(actor);
    if (!valid(mat))
        return reject();
    Draw draw = {.kind = DRAW_ACTOR, .lists = bit(list_for(mat->blend)),
                 .actor = {actor, transform, pose, bone_count}};
    return schedule(&draw);
}

bool shine_draw_dynamic_mesh(const ShineDynamicMesh *mesh,
                             const shz_mat4x4_t *transform,
                             const ShineMaterial *material)
{
    if (frame.phase != DRAWING || !mesh || !mesh->vertices || !mesh->strips ||
        !valid(material) || mesh->vertex_count < 3 ||
        mesh->vertex_count > SHINE_BLOCK_VERTICES)
        return reject();
    Draw draw = {.kind = DRAW_GEOMETRY, .lists = bit(list_for(material->blend)),
                 .geometry = {.dynamic = *mesh, .transform = transform,
                              .material = material}};
    return schedule(&draw);
}

bool shine_draw_strip(const ShineVertex *vertices, size_t count,
                      const shz_mat4x4_t *transform, const ShineMaterial *material)
{
    if (frame.phase != DRAWING || !vertices || count < 3 ||
        count > SHINE_BLOCK_VERTICES || !valid(material))
        return reject();
    Draw draw = {.kind = DRAW_GEOMETRY, .lists = bit(list_for(material->blend)),
                 .geometry = {.dynamic = {.vertices = vertices,
                                          .vertex_count = (unsigned)count},
                              .transform = transform, .material = material}};
    return schedule(&draw);
}

bool shine_draw_sprite(const ShineMaterial *material, ShineSprite sprite)
{
    if (frame.phase != DRAWING || !valid(material) || !(sprite.depth > 0))
        return reject();
    Draw draw = {.kind = DRAW_SPRITE, .lists = bit(list_for(material->blend)),
                 .sprite = {material, sprite}};
    return schedule(&draw);
}

bool shine_draw_sprites(const ShineSprites *batch)
{
    if (frame.phase != DRAWING || !batch || !valid(batch->material) ||
        (!batch->items && batch->count))
        return reject();
    if (!batch->count)
        return true;
    Draw draw = {.kind = DRAW_SPRITES,
                 .lists = bit(list_for(batch->material->blend)),
                 .sprites = batch};
    return schedule(&draw);
}

bool shine_draw_particles(const ShineParticles *batch)
{
    if (frame.phase != DRAWING || !batch || !valid(batch->material) ||
        (!batch->items && batch->count))
        return reject();
    if (!batch->count)
        return true;
    Draw draw = {.kind = DRAW_PARTICLES,
                 .lists = bit(list_for(batch->material->blend)),
                 .particles = batch};
    return schedule(&draw);
}

bool shine_draw_splats(const ShineSplatBatch *batch)
{
    if (frame.phase != DRAWING || !batch || !valid(batch->material) ||
        (!batch->items && batch->count) ||
        (!batch->disable_presort && batch->count &&
         (!batch->scratch || !batch->scratch_capacity)))
        return reject();
    if (!batch->count)
        return true;
    Draw draw = {.kind = DRAW_SPLATS,
                 .lists = bit(list_for(batch->material->blend)),
                 .splats = batch};
    return schedule(&draw);
}

bool shine_draw_shadow(const ShineShadow *shadow)
{
    if (frame.phase != DRAWING || !shadow ||
        ((!shadow->points || !shadow->indices) && shadow->triangle_count) ||
        shadow->triangle_count > SHINE_SHADOW_MAX_FACES)
        return reject();
    if (!shadow->triangle_count)
        return true;
    Draw draw = {.kind = DRAW_SHADOW, .lists = bit(SHINE_SHADOWS),
                 .shadow = shadow};
    return schedule(&draw);
}

bool shine_draw_exclusion_shadow(const ShineShadow *shadow)
{
    if (frame.phase != DRAWING || !shadow ||
        ((!shadow->points || !shadow->indices) && shadow->triangle_count) ||
        shadow->triangle_count > SHINE_SHADOW_MAX_FACES)
        return reject();
    if (!shadow->triangle_count)
        return true;
    Draw draw = {.kind = DRAW_EXCLUSION_SHADOW, .lists = bit(SHINE_SHADOWS),
                 .shadow = shadow};
    return schedule(&draw);
}

bool shine_draw_trans_shadow(const ShineShadow *shadow)
{
    if (frame.phase != DRAWING || !shadow ||
        ((!shadow->points || !shadow->indices) && shadow->triangle_count) ||
        shadow->triangle_count > SHINE_SHADOW_MAX_FACES)
        return reject();
    if (!shadow->triangle_count)
        return true;
    Draw draw = {.kind = DRAW_SHADOW, .lists = bit(SHINE_TRANS_SHADOWS),
                 .shadow = shadow};
    return schedule(&draw);
}

bool shine_draw_pass(ShineList list, ShinePass pass, const void *data)
{
    if (frame.phase != DRAWING || !pass || (unsigned)list > SHINE_TRANS_SHADOWS)
        return reject();
    Draw draw = {.kind = DRAW_PASS, .lists = bit(list), .pass = {pass, data}};
    return schedule(&draw);
}

bool shine_end(void)
{
    if (frame.phase != DRAWING)
        return false;

    frame.phase = BUSY;
    bool ok = frame.output.close();
    for (unsigned list = SHINE_SHADOWS; ok && list <= SHINE_TRANS_SHADOWS; ++list) {
        if (!(frame.pending & bit((ShineList)list)))
            continue;
        if (!frame.output.open((ShineList)list)) {
            ok = false;
            break;
        }
        shine_pvr_invalidate(&frame.pvr);
        for (unsigned i = 0; i < frame.pvr.stats.queued; ++i) {
            if (queue[i].lists & bit((ShineList)list))
                submit(&queue[i], (ShineList)list);
        }
        ok = frame.output.close();
    }
    frame.phase = IDLE;
    return ok && !frame.pvr.stats.rejected;
}
