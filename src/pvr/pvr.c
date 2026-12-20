// Each renderer copies the camera and lights for its current view.
// Model list spans depend on block order and blend, so they survive view changes.
#include "draw.h"

_Static_assert(sizeof(ShinePvrVertex) == SHINE_PACKET_ALIGN, "Packed vertex size");
_Static_assert(sizeof(ShinePvrIntensity) == SHINE_PACKET_ALIGN, "Intensity vertex size");
_Static_assert(sizeof(ShineMaterial) == SHINE_PACKET_ALIGN, "A material fits in one cache line");

static bool begin_view(ShinePvr *pvr, const ShineView *view,
                       uint32_t *cursor, ShineWriter *writer)
{
    ShinePipeline pipeline;
    if (!shine_pipeline_init(&pipeline, view))
        return false;
    pvr->view = *view;
    pvr->pipeline = pipeline;
    // The temporary pipeline still points at the caller's view.
    pvr->pipeline.view = &pvr->view;
    pvr->cursor = cursor;
    pvr->writer = writer;
    pvr->stats = (ShineStats){0};
    shine_pvr_invalidate(pvr);
    return true;
}

static bool valid_sq_cursor(uint32_t value)
{
#ifdef __sh__
    return (value & ~SHINE_SQ_MASK) == SHINE_SQ_APERTURE;
#else
    return (value & SHINE_PACKET_ALIGN_MASK) == 0u;
#endif
}

bool shine_pvr_begin(ShinePvr *pvr, const ShineView *view, uint32_t *cursor)
{
    if (!pvr || !view || !cursor || ((uintptr_t)cursor & 3u) ||
        !valid_sq_cursor(*cursor))
        return false;
    return begin_view(pvr, view, cursor, NULL);
}

bool shine_pvr_begin_writer(ShinePvr *pvr, const ShineView *view, ShineWriter *writer)
{
    if (!pvr || !view || !writer)
        return false;
    if (writer->mode == SHINE_WRITE_SQ) {
        if (!writer->dest || ((uintptr_t)writer->dest & 3u))
            return false;
        uint32_t *cursor = (uint32_t *)writer->dest;
        if (!valid_sq_cursor(*cursor))
            return false;
        return begin_view(pvr, view, cursor, writer);
    }
    if ((writer->mode != SHINE_WRITE_RAM && writer->mode != SHINE_WRITE_TA) ||
        (!writer->dest && (writer->mode == SHINE_WRITE_TA || writer->max_packets)) ||
        ((uintptr_t)writer->dest & SHINE_PACKET_ALIGN_MASK))
        return false;
#ifdef __sh__
    if (writer->mode == SHINE_WRITE_TA &&
        (uintptr_t)writer->dest - SHINE_SQ_TA_BASE >= SHINE_SQ_TA_WINDOW)
        return false;
#endif
    return begin_view(pvr, view, NULL, writer);
}

bool shine_model_init(ShineModel *out, const ShineMesh *mesh,
                      const ShineMaterial *materials, size_t count)
{
    if (!out || !mesh || !mesh->data || (!mesh->blocks && mesh->block_count) ||
        !materials || count < mesh->material_count)
        return false;

    // Each half-open span may include blocks for other lists. The draw loop
    // checks the material again so interleaved blocks keep their order.
    ShineModel model = {.mesh = mesh, .materials = materials};
    for (unsigned i = 0; i < mesh->block_count; ++i) {
        if (mesh->blocks[i].material >= mesh->material_count)
            return false;
        const ShineMaterial *m = materials + mesh->blocks[i].material;
        if (!m->header[0] || (unsigned)m->blend > SHINE_ADD)
            return false;
        ShineList list = list_for(m->blend);
        if (!model.span[list].end)
            model.span[list].first = i;
        model.span[list].end = i + 1;
        model.lists |= 1u << list;
    }
    *out = model;
    return true;
}

bool shine_model_reuse(ShineModel *model, const ShineSeams *seams,
                       void *cache, size_t bytes)
{
    if (!model)
        return false;
    ShinePipeline binding = {.mesh = model->mesh};
    if (!shine_pipeline_reuse(&binding, seams, cache, bytes))
        return false;
    model->seams = binding.seams;
    model->cache = binding.cache;
    return true;
}
