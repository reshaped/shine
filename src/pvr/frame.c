// Opaque work runs immediately. One queue entry covers every deferred
// list in a mixed draw. Each list replays those entries in submission order.
#include "frame.h"
#include <limits.h>
#include <stdalign.h>
#include <string.h>

#ifndef SHINE_MAX_DRAWS
#define SHINE_MAX_DRAWS 512
#endif
#ifndef SHINE_MAX_TRANSFORMS
#define SHINE_MAX_TRANSFORMS 256
#endif
#ifndef SHINE_MAX_CELL_REFS
#define SHINE_MAX_CELL_REFS 4096
#endif

typedef enum {
    DRAW_GEOMETRY,
    DRAW_INSTANCES,
    DRAW_STAGE,
    DRAW_ACTOR,
    DRAW_SPRITE,
    DRAW_SPRITES,
    DRAW_PARTICLES,
    DRAW_SHADOW,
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
            const uint16_t *cells;
            unsigned count;
            unsigned wlists;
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
        const ShineShadow *shadow;
        struct {
            ShinePass submit;
            const void *data;
        } pass;
    };
} Draw;

enum {
    RENDERER_ALIGN_BYTES    = 32u,
    CELL_REFS_PER_DRAW_SLOT = 32u
};

// Only DRAWING accepts submissions. A callback must leave the queue
// intact while the renderer walks it or switches lists.
typedef enum { IDLE, DRAWING, CALLBACK, FLUSHING } Phase;

struct ShineFrame {
    ShineRenderer *owner;
    ShinePvr pvr;
    ShineOutput output;
    uint32_t frame_id;
    unsigned queued;
    unsigned copies;
    unsigned cell_used;
    unsigned pending;
    bool solid_open;
    Phase phase;
};

struct ShineRenderer {
    struct ShineFrame frame;
    Draw *queue;
    shz_mat4x4_t *transforms;
    uint16_t *cells;
    unsigned max_draws;
    unsigned max_transforms;
    unsigned max_cells;
};

static Draw default_queue[SHINE_MAX_DRAWS];
static alignas(RENDERER_ALIGN_BYTES) shz_mat4x4_t default_transforms[SHINE_MAX_TRANSFORMS];
static uint16_t default_cells[SHINE_MAX_CELL_REFS];
static struct ShineRenderer default_renderer = {
    .queue = default_queue,
    .transforms = default_transforms,
    .cells = default_cells,
    .max_draws = SHINE_MAX_DRAWS,
    .max_transforms = SHINE_MAX_TRANSFORMS,
    .max_cells = SHINE_MAX_CELL_REFS
};
static ShineFrame *current_frame;
static uint32_t next_frame_id;

typedef struct {
    size_t total;
    size_t transforms_off;
    size_t queue_off;
    size_t cells_off;
    unsigned max_cells;
} RendererLayout;

static bool checked_align_up(size_t off, size_t align, size_t *out)
{
    if (off > SIZE_MAX - (align - 1u))
        return false;
    *out = (off + (align - 1u)) & ~(align - 1u);
    return true;
}

static bool checked_add_array(size_t base, size_t count, size_t elem,
                              size_t next_align, size_t *out)
{
    if (elem && count > (SIZE_MAX - base) / elem)
        return false;
    return checked_align_up(base + count * elem, next_align, out);
}

static bool renderer_layout(unsigned max_draws, unsigned max_transforms,
                            RendererLayout *out)
{
    if (!max_draws || max_draws > UINT_MAX / CELL_REFS_PER_DRAW_SLOT)
        return false;
    unsigned max_cells = max_draws * CELL_REFS_PER_DRAW_SLOT;
    size_t transforms_off, queue_off, cells_off, total;
    if (!checked_align_up(sizeof(struct ShineRenderer), RENDERER_ALIGN_BYTES, &transforms_off) ||
        !checked_add_array(transforms_off, (size_t)max_transforms,
                           sizeof(shz_mat4x4_t), alignof(Draw), &queue_off) ||
        !checked_add_array(queue_off, (size_t)max_draws,
                           sizeof(Draw), alignof(uint16_t), &cells_off) ||
        !checked_add_array(cells_off, (size_t)max_cells,
                           sizeof(uint16_t), RENDERER_ALIGN_BYTES, &total))
        return false;
    *out = (RendererLayout){
        .total = total,
        .transforms_off = transforms_off,
        .queue_off = queue_off,
        .cells_off = cells_off,
        .max_cells = max_cells
    };
    return true;
}

ShineRenderer *shine_default_renderer(void)
{
    return &default_renderer;
}

ShineRendererSize shine_renderer_size(unsigned max_draws, unsigned max_transforms)
{
    RendererLayout L;
    if (!renderer_layout(max_draws, max_transforms, &L))
        return (ShineRendererSize){0, 0};
    return (ShineRendererSize){L.total, RENDERER_ALIGN_BYTES};
}

ShineRenderer *shine_renderer_open(void *storage, size_t bytes,
                                   unsigned max_draws, unsigned max_transforms)
{
    RendererLayout L;
    if (!renderer_layout(max_draws, max_transforms, &L) ||
        !storage || ((uintptr_t)storage & (RENDERER_ALIGN_BYTES - 1u)) ||
        bytes < L.total)
        return NULL;
    if (current_frame) {
        ShineRenderer *active = current_frame->owner;
        uintptr_t req_lo = (uintptr_t)storage;
        uintptr_t req_hi = req_lo + L.total;
        uintptr_t act_lo = (uintptr_t)active;
        size_t act_size = sizeof(struct ShineRenderer);
        RendererLayout act_L;
        if (active != &default_renderer &&
            renderer_layout(active->max_draws, active->max_transforms, &act_L))
            act_size = act_L.total;
        uintptr_t act_hi = act_lo + act_size;
        if (req_lo < act_hi && act_lo < req_hi)
            return NULL;
    }
    uint8_t *base = (uint8_t *)storage;
    memset(base, 0, sizeof(struct ShineRenderer));
    ShineRenderer *r = (ShineRenderer *)base;
    r->transforms = max_transforms ? (shz_mat4x4_t *)(base + L.transforms_off) : NULL;
    r->queue = (Draw *)(base + L.queue_off);
    r->cells = (uint16_t *)(base + L.cells_off);
    r->max_draws = max_draws;
    r->max_transforms = max_transforms;
    r->max_cells = L.max_cells;
    return r;
}

static unsigned bit(ShineList list)
{
    return 1u << list;
}

static bool fail_frame(ShineFrame *f)
{
    if (f && f->phase != IDLE)
        ++f->pvr.stats.rejected;
    return false;
}

ShineFrame *shine_active_frame(void)
{
    return current_frame;
}

const ShineView *shine_active_view(void)
{
    return (current_frame &&
            (current_frame->phase == DRAWING || current_frame->phase == CALLBACK))
        ? &current_frame->pvr.view
        : NULL;
}

bool shine_frame_idle(void)
{
    return current_frame == NULL && default_renderer.frame.phase == IDLE;
}

bool shine_reject(void)
{
    return fail_frame(current_frame ? current_frame : &default_renderer.frame);
}

const ShineStats *shine_frame_stats(const ShineFrame *frame)
{
    return frame ? &frame->pvr.stats : &default_renderer.frame.pvr.stats;
}

ShinePvr *shine_frame_pvr(ShineFrame *frame)
{
    return frame ? &frame->pvr : NULL;
}

const ShineStats *shine_stats(void)
{
    return &default_renderer.frame.pvr.stats;
}

static ShineFrame *start_frame(ShineRenderer *r, const ShineView *view,
                               const ShineOutput *target, ShineWriter *writer)
{
    if (!r)
        r = &default_renderer;
    ShineFrame *f = &r->frame;
    if (f->phase != IDLE || current_frame != NULL ||
        !target || !target->open || !target->close)
        return NULL;

    bool ok = writer ? shine_pvr_begin_writer(&f->pvr, view, writer)
                     : shine_pvr_begin(&f->pvr, view, target->cursor);
    if (!ok)
        return NULL;

    // Stage preparation reserves zero for calls outside the frame API.
    uint32_t fid = ++next_frame_id;
    if (!fid)
        fid = ++next_frame_id;

    f->owner = r;
    f->output = *target;
    f->frame_id = fid;
    f->solid_open = false;
    f->phase = FLUSHING;
    current_frame = f;
    if (!f->output.open(SHINE_SOLID)) {
        f->phase = IDLE;
        current_frame = NULL;
        return NULL;
    }
    f->solid_open = true;
    f->queued = 0;
    f->copies = 0;
    f->cell_used = 0;
    f->pending = 0;
    f->phase = DRAWING;
    return f;
}

ShineFrame *shine_frame_begin(ShineRenderer *renderer, const ShineView *view,
                              const ShineOutput *target)
{
    return start_frame(renderer, view, target, NULL);
}

ShineFrame *shine_frame_begin_writer(ShineRenderer *renderer, const ShineView *view,
                                     ShineWriter *writer,
                                     bool (*open)(ShineList list),
                                     bool (*close)(void))
{
    if (!writer)
        return NULL;
    ShineOutput out = {NULL, open, close};
    return start_frame(renderer, view, &out, writer);
}

bool shine_begin(const ShineView *view, const ShineOutput *target)
{
    return shine_frame_begin(&default_renderer, view, target) != NULL;
}

static void submit(ShineFrame *f, const Draw *draw, ShineList list)
{
    switch (draw->kind) {
    case DRAW_GEOMETRY:
        shine_emit_geometry(&f->pvr, &draw->geometry, list);
        break;
    case DRAW_INSTANCES:
        for (size_t i = 0; i < draw->instances.count; ++i) {
            Geometry g = {.model = draw->instances.model,
                          .transform = &draw->instances.transforms[i]};
            shine_emit_geometry(&f->pvr, &g, list);
        }
        break;
    case DRAW_STAGE:
        shine_emit_stage_slice(&f->pvr, draw->stage.stage, draw->stage.cells,
                               draw->stage.count, draw->stage.wlists, list);
        break;
    case DRAW_ACTOR:
        shine_emit_actor(&f->pvr, draw->actor.actor, draw->actor.transform,
                         draw->actor.pose, draw->actor.bone_count, NULL);
        break;
    case DRAW_SPRITE:
        shine_emit_sprite(&f->pvr, draw->sprite.material, draw->sprite.rect);
        break;
    case DRAW_SPRITES:
        shine_emit_sprites(&f->pvr, draw->sprites);
        break;
    case DRAW_PARTICLES:
        shine_emit_particles(&f->pvr, draw->particles);
        break;
    case DRAW_SHADOW:
        shine_emit_shadow(&f->pvr, draw->shadow);
        break;
    case DRAW_PASS:
        // Neither side can assume the other left a matching polygon header active.
        shine_pvr_invalidate(&f->pvr);
        f->phase = CALLBACK;
        draw->pass.submit(draw->pass.data);
        f->phase = list == SHINE_SOLID ? DRAWING : FLUSHING;
        shine_pvr_invalidate(&f->pvr);
        break;
    }
}

static const shz_mat4x4_t *copy_transform(ShineFrame *f, const shz_mat4x4_t *m)
{
    if (!m)
        return NULL;
    ShineRenderer *r = f->owner;
    if (f->copies == r->max_transforms)
        return NULL;
    shz_mat4x4_copy(&r->transforms[f->copies], m);
    return &r->transforms[f->copies++];
}

static bool schedule(ShineFrame *f, Draw *draw)
{
    ShineRenderer *r = f->owner;
    unsigned later = draw->lists & ~bit(SHINE_SOLID);
    // Reserve the deferred part first. A full queue must reject the whole
    // draw before any opaque packets reach the TA.
    if (later) {
        if (f->queued == r->max_draws)
            return fail_frame(f);
        if (draw->kind == DRAW_GEOMETRY && draw->geometry.transform) {
            const shz_mat4x4_t *copied = copy_transform(f, draw->geometry.transform);
            if (!copied)
                return fail_frame(f);
            draw->geometry.transform = copied;
        } else if (draw->kind == DRAW_ACTOR && draw->actor.transform) {
            const shz_mat4x4_t *copied = copy_transform(f, draw->actor.transform);
            if (!copied)
                return fail_frame(f);
            draw->actor.transform = copied;
        } else if (draw->kind == DRAW_STAGE && draw->stage.count) {
            if (draw->stage.count > r->max_cells - f->cell_used)
                return fail_frame(f);
            uint16_t *dst = r->cells + f->cell_used;
            memcpy(dst, draw->stage.cells, draw->stage.count * sizeof(uint16_t));
            f->cell_used += draw->stage.count;
            draw->stage.cells = dst;
        }

        Draw *entry = &r->queue[f->queued++];
        f->pvr.stats.queued = f->queued;
        entry->lists = later;
        entry->kind = draw->kind;
        switch (draw->kind) {
        case DRAW_GEOMETRY:  entry->geometry = draw->geometry; break;
        case DRAW_INSTANCES: entry->instances = draw->instances; break;
        case DRAW_STAGE:     entry->stage = draw->stage; break;
        case DRAW_ACTOR:     entry->actor = draw->actor; break;
        case DRAW_SPRITE:    entry->sprite = draw->sprite; break;
        case DRAW_SPRITES:   entry->sprites = draw->sprites; break;
        case DRAW_PARTICLES: entry->particles = draw->particles; break;
        case DRAW_SHADOW:    entry->shadow = draw->shadow; break;
        case DRAW_PASS:      entry->pass = draw->pass; break;
        }
        f->pending |= later;
    }
    if (draw->lists & bit(SHINE_SOLID))
        submit(f, draw, SHINE_SOLID);
    return true;
}

static bool valid(const ShineMaterial *material)
{
    return material && material->header[0] && (unsigned)material->blend <= SHINE_ADD;
}

static unsigned map_world_lists(unsigned wlists)
{
    unsigned out = 0;
    if (wlists & (1u << SHINE_WLIST_OPAQUE)) out |= bit(SHINE_SOLID);
    if (wlists & (1u << SHINE_WLIST_PUNCH))  out |= bit(SHINE_PUNCH);
    if (wlists & (1u << SHINE_WLIST_TRANS))  out |= bit(SHINE_BLENDED);
    return out;
}

bool shine_frame_draw_stage(ShineFrame *f, ShineStage *stage)
{
    if (!f || f->phase != DRAWING || !stage)
        return fail_frame(f);
    const uint16_t *cells = NULL;
    unsigned count = 0;
    unsigned wlists = shine_stage_prepare_frame(stage, &f->pvr.view, f->frame_id,
                                                NULL, 0, false, &cells, &count);
    unsigned lists = map_world_lists(wlists);
    if (!lists || !count)
        return true;
    Draw draw = {.kind = DRAW_STAGE, .lists = lists,
                 .stage = {stage, cells, count, wlists}};
    return schedule(f, &draw);
}

bool shine_frame_draw_cells(ShineFrame *f, ShineStage *stage,
                            const uint16_t *cells, size_t count)
{
    if (!f || f->phase != DRAWING || !stage || (!cells && count))
        return fail_frame(f);
    if (!count)
        return true;
    const uint16_t *sel = NULL;
    unsigned sel_count = 0;
    unsigned wlists = shine_stage_prepare_frame(stage, &f->pvr.view, f->frame_id,
                                                cells, count, true, &sel, &sel_count);
    unsigned lists = map_world_lists(wlists);
    if (!lists || !sel_count)
        return true;
    Draw draw = {.kind = DRAW_STAGE, .lists = lists,
                 .stage = {stage, sel, sel_count, wlists}};
    return schedule(f, &draw);
}

bool shine_frame_draw_model(ShineFrame *f, const ShineModel *model,
                            const shz_mat4x4_t *transform)
{
    if (!f || f->phase != DRAWING || !model || !model->mesh || !model->lists)
        return fail_frame(f);
    Draw draw = {.kind = DRAW_GEOMETRY, .lists = model->lists,
                 .geometry = {.model = model, .transform = transform}};
    return schedule(f, &draw);
}

bool shine_frame_draw_instances(ShineFrame *f, const ShineModel *model,
                                const shz_mat4x4_t *transforms, size_t count)
{
    if (!f || f->phase != DRAWING || !model || !model->mesh || !model->lists ||
        (!transforms && count))
        return fail_frame(f);
    if (!count)
        return true;
    Draw draw = {.kind = DRAW_INSTANCES, .lists = model->lists,
                 .instances = {model, transforms, count}};
    return schedule(f, &draw);
}

bool shine_frame_draw_mesh(ShineFrame *f, const ShineMesh *mesh,
                           const shz_mat4x4_t *transform,
                           const ShineMaterial *material)
{
    if (!f || f->phase != DRAWING || !mesh || !mesh->data || !valid(material))
        return fail_frame(f);
    Draw draw = {.kind = DRAW_GEOMETRY, .lists = bit(list_for(material->blend)),
                 .geometry = {.mesh = mesh, .transform = transform,
                              .material = material}};
    return schedule(f, &draw);
}

bool shine_frame_draw_actor(ShineFrame *f, const ShineActor *actor,
                            const shz_mat4x4_t *transform,
                            const shz_mat4x4_t *pose, size_t bone_count)
{
    if (!f || f->phase != DRAWING || !actor || !pose || !bone_count)
        return fail_frame(f);
    const ShineMaterial *mat = shine_actor_material(actor);
    if (!valid(mat))
        return fail_frame(f);
    Draw draw = {.kind = DRAW_ACTOR, .lists = bit(list_for(mat->blend)),
                 .actor = {actor, transform, pose, bone_count}};
    return schedule(f, &draw);
}

bool shine_frame_draw_dynamic_mesh(ShineFrame *f, const ShineDynamicMesh *mesh,
                                   const shz_mat4x4_t *transform,
                                   const ShineMaterial *material)
{
    if (!f || f->phase != DRAWING || !mesh || !mesh->vertices || !mesh->strips ||
        !valid(material) || mesh->vertex_count < 3 ||
        mesh->vertex_count > SHINE_BLOCK_VERTICES)
        return fail_frame(f);
    Draw draw = {.kind = DRAW_GEOMETRY, .lists = bit(list_for(material->blend)),
                 .geometry = {.dynamic = *mesh, .transform = transform,
                              .material = material}};
    return schedule(f, &draw);
}

bool shine_frame_draw_strip(ShineFrame *f, const ShineVertex *vertices,
                            size_t count, const shz_mat4x4_t *transform,
                            const ShineMaterial *material)
{
    if (!f || f->phase != DRAWING || !vertices || count < 3 ||
        count > SHINE_BLOCK_VERTICES || !valid(material))
        return fail_frame(f);
    Draw draw = {.kind = DRAW_GEOMETRY, .lists = bit(list_for(material->blend)),
                 .geometry = {.dynamic = {.vertices = vertices,
                                          .vertex_count = (unsigned)count},
                              .transform = transform, .material = material}};
    return schedule(f, &draw);
}

bool shine_frame_draw_sprite(ShineFrame *f, const ShineMaterial *material,
                             ShineSprite sprite)
{
    if (!f || f->phase != DRAWING || !valid(material) || !(sprite.depth > 0))
        return fail_frame(f);
    Draw draw = {.kind = DRAW_SPRITE, .lists = bit(list_for(material->blend)),
                 .sprite = {material, sprite}};
    return schedule(f, &draw);
}

bool shine_frame_draw_sprites(ShineFrame *f, const ShineSprites *batch)
{
    if (!f || f->phase != DRAWING || !batch || !valid(batch->material) ||
        (!batch->items && batch->count))
        return fail_frame(f);
    if (!batch->count)
        return true;
    Draw draw = {.kind = DRAW_SPRITES,
                 .lists = bit(list_for(batch->material->blend)),
                 .sprites = batch};
    return schedule(f, &draw);
}

bool shine_frame_draw_particles(ShineFrame *f, const ShineParticles *batch)
{
    if (!f || f->phase != DRAWING || !batch || !valid(batch->material) ||
        (!batch->items && batch->count))
        return fail_frame(f);
    if (!batch->count)
        return true;
    Draw draw = {.kind = DRAW_PARTICLES,
                 .lists = bit(list_for(batch->material->blend)),
                 .particles = batch};
    return schedule(f, &draw);
}

bool shine_frame_draw_shadow(ShineFrame *f, const ShineShadow *shadow)
{
    if (!f || f->phase != DRAWING || !shadow || !shadow->points ||
        !shadow->indices || !shadow->triangle_count ||
        shadow->triangle_count > SIZE_MAX / (3 * sizeof(uint16_t)))
        return fail_frame(f);
    Draw draw = {.kind = DRAW_SHADOW, .lists = bit(SHINE_SHADOWS),
                 .shadow = shadow};
    return schedule(f, &draw);
}

bool shine_frame_draw_pass(ShineFrame *f, ShineList list,
                           ShinePass pass, const void *data)
{
    if (!f || f->phase != DRAWING || !pass || (unsigned)list > SHINE_BLENDED)
        return fail_frame(f);
    Draw draw = {.kind = DRAW_PASS, .lists = bit(list), .pass = {pass, data}};
    return schedule(f, &draw);
}

bool shine_frame_end(ShineFrame *f)
{
    if (!f || f->phase != DRAWING)
        return false;

    ShineRenderer *r = f->owner;
    f->phase = FLUSHING;
    bool ok = f->solid_open ? f->output.close() : true;
    f->solid_open = false;
    for (unsigned list = SHINE_SHADOWS; ok && list <= SHINE_BLENDED; ++list) {
        if (!(f->pending & bit((ShineList)list)))
            continue;
        if (!f->output.open((ShineList)list)) {
            ok = false;
            break;
        }
        shine_pvr_invalidate(&f->pvr);
        for (unsigned i = 0; i < f->queued; ++i) {
            if (r->queue[i].lists & bit((ShineList)list))
                submit(f, &r->queue[i], (ShineList)list);
        }
        ok = f->output.close();
    }
    f->phase = IDLE;
    if (current_frame == f)
        current_frame = NULL;
    return ok && !f->pvr.stats.rejected;
}

bool shine_end(void)
{
    return shine_frame_end(&default_renderer.frame);
}

bool shine_draw_stage(ShineStage *stage)
{
    return shine_frame_draw_stage(&default_renderer.frame, stage);
}

bool shine_draw_cells(ShineStage *stage, const uint16_t *cells, size_t count)
{
    return shine_frame_draw_cells(&default_renderer.frame, stage, cells, count);
}

bool shine_draw_model(const ShineModel *model, const shz_mat4x4_t *transform)
{
    return shine_frame_draw_model(&default_renderer.frame, model, transform);
}

bool shine_draw_instances(const ShineModel *model,
                          const shz_mat4x4_t *transforms, size_t count)
{
    return shine_frame_draw_instances(&default_renderer.frame, model, transforms, count);
}

bool shine_draw_actor(const ShineActor *actor, const shz_mat4x4_t *transform,
                      const shz_mat4x4_t *pose, size_t bone_count)
{
    return shine_frame_draw_actor(&default_renderer.frame, actor, transform, pose, bone_count);
}

bool shine_draw_mesh(const ShineMesh *mesh, const shz_mat4x4_t *transform,
                     const ShineMaterial *material)
{
    return shine_frame_draw_mesh(&default_renderer.frame, mesh, transform, material);
}

bool shine_draw_dynamic_mesh(const ShineDynamicMesh *mesh,
                             const shz_mat4x4_t *transform,
                             const ShineMaterial *material)
{
    return shine_frame_draw_dynamic_mesh(&default_renderer.frame, mesh, transform, material);
}

bool shine_draw_strip(const ShineVertex *vertices, size_t count,
                      const shz_mat4x4_t *transform, const ShineMaterial *material)
{
    return shine_frame_draw_strip(&default_renderer.frame, vertices, count, transform, material);
}

bool shine_draw_sprite(const ShineMaterial *material, ShineSprite sprite)
{
    return shine_frame_draw_sprite(&default_renderer.frame, material, sprite);
}

bool shine_draw_sprites(const ShineSprites *batch)
{
    return shine_frame_draw_sprites(&default_renderer.frame, batch);
}

bool shine_draw_particles(const ShineParticles *batch)
{
    return shine_frame_draw_particles(&default_renderer.frame, batch);
}

bool shine_draw_shadow(const ShineShadow *shadow)
{
    return shine_frame_draw_shadow(&default_renderer.frame, shadow);
}

bool shine_draw_pass(ShineList list, ShinePass pass, const void *data)
{
    return shine_frame_draw_pass(&default_renderer.frame, list, pass, data);
}
