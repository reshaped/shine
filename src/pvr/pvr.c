// A ShinePvr copies the camera and lights for its current view.
// Model list spans depend on block order and blend, so they survive view changes.
#include "draw.h"

_Static_assert(sizeof(ShinePvrVertex) == SHINE_PACKET_ALIGN, "Packed vertex size");
_Static_assert(sizeof(ShinePvrIntensity) == SHINE_PACKET_ALIGN, "Intensity vertex size");
_Static_assert(sizeof(ShineMaterial) == SHINE_PACKET_ALIGN, "A material fits in one cache line");

bool shine_pvr_begin(ShinePvr *pvr, const ShineView *view, ShineWriter *writer)
{
    ShinePipeline pipeline;
    if (!pvr || !view || !writer || !shine_valid_writer(writer) ||
        !shine_pipeline_init(&pipeline, view))
        return false;
    pvr->view = *view;
    pvr->pipeline = pipeline;
    // The temporary pipeline still points at the caller's view.
    pvr->pipeline.view = &pvr->view;
    pvr->cursor = writer->mode == SHINE_WRITE_SQ ? writer->dest : NULL;
    pvr->writer = writer;
    pvr->stats = (ShineStats){0};
    shine_pvr_invalidate(pvr);
    return true;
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
        if (!m->header[0] || (unsigned)m->blend > SHINE_PUNCH_MULTIPLY)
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
