// Projection and clipping share one block of scratch space. Finish every
// strip in the block before the next projection overwrites its points.
#include "draw.h"
#include <sh4zam/shz_mem.h>

#ifdef SHINE_OCRAM
#define work shine_ocram_work
#else
static ShineWorkspace work __attribute__((aligned(32)));
#endif

ShineWorkspace *shine_active_workspace(void)
{
    return &work;
}

static inline const ShineProjected *at(const uint8_t *indices, unsigned i)
{
    return work.points + (indices ? indices[i] : i);
}

static inline bool emit_run(Renderer *r, const ShineMaterial *mat,
                            const uint8_t *indices, unsigned start, unsigned end)
{
    unsigned need_hdr = bind_cost(r, mat);
    unsigned count = end - start + (start & 1);
    PacketBatch b;
    if (!batch_begin(&b, r, need_hdr + count))
        return false;
    if (need_hdr)
        batch_bind(&b, r, mat);
    // A repeated first point restores the winding of an odd restart.
    if (start & 1)
        batch_projected(&b, at(indices, start), SHINE_PVR_VERTEX);
    for (unsigned i = start; i + 1 < end; ++i)
        batch_projected(&b, at(indices, i), SHINE_PVR_VERTEX);
    batch_projected(&b, at(indices, end - 1), SHINE_PVR_EOL);
    batch_end(&b, r);
    ++r->stats.strips;
    r->stats.vertices += count;
    return true;
}

// A flat triangle takes the color of its last corner, and a cut can replace
// that corner. End each clipped triangle on a copy with the corner's color.
static __attribute__((noinline)) void color_flat(ShineClip *clip, unsigned count,
                                                 const ShineProjected *corner,
                                                 ShineProjected last[2])
{
    for (unsigned i = 2; i < count; ++i) {
        ShineProjected *p = &last[i - 2];
        *p = *clip->vertices[i];
        p->argb = corner->argb;
        p->oargb = corner->oargb;
        clip->vertices[i] = p;
    }
}

// Zero inverse depth marks a point behind the near plane. Send intact
// runs as strips and clip only triangles with vertices on both sides.
static bool clip_strip(Renderer *r, const ShineMaterial *mat,
                       const uint8_t *indices, unsigned n)
{
    unsigned i = 2;
    while (i < n) {
        unsigned ia = indices ? indices[i - 2] : i - 2;
        unsigned ib = indices ? indices[i - 1] : i - 1;
        unsigned ic = indices ? indices[i] : i;
        const ShineProjected *a = work.points + ia;
        const ShineProjected *b = work.points + ib;
        const ShineProjected *c = work.points + ic;
        if (a->point.inverse_z && b->point.inverse_z && c->point.inverse_z) {
            unsigned start = i - 2;
            while (++i < n && at(indices, i)->point.inverse_z)
                ;
            if (!emit_run(r, mat, indices, start, i))
                return false;
            continue;
        }
        if (a->point.inverse_z || b->point.inverse_z || c->point.inverse_z) {
            ShineClip clip;
            ShineProjected last[2];
            unsigned count = shine_clip_workspace_triangle(
                &r->view, &work, i & 1 ? ib : ia, i & 1 ? ia : ib, ic, &clip);
            if (mat->flags & SHINE_FLAT)
                color_flat(&clip, count, c, last);
            ++r->stats.clipped_triangles;
            if (count) {
                unsigned need_hdr = bind_cost(r, mat);
                PacketBatch batch;
                if (!batch_begin(&batch, r, need_hdr + count))
                    return false;
                if (need_hdr)
                    batch_bind(&batch, r, mat);
                batch_projected(&batch, clip.vertices[0], SHINE_PVR_VERTEX);
                batch_projected(&batch, clip.vertices[1], SHINE_PVR_VERTEX);
                if (count == 4)
                    batch_projected(&batch, clip.vertices[2], SHINE_PVR_VERTEX);
                batch_projected(&batch, clip.vertices[count - 1], SHINE_PVR_EOL);
                batch_end(&batch, r);
                ++r->stats.strips;
                r->stats.vertices += count;
            }
        }
        ++i;
    }
    return true;
}

static inline bool strip(Renderer *r, const ShineMaterial *mat,
                         const uint8_t *indices, unsigned count)
{
    if (count < 3) {
        ++r->stats.rejected;
        return false;
    }
    if (__builtin_expect(work.behind == 0, 1))
        return emit_run(r, mat, indices, 0, count);
    return clip_strip(r, mat, indices, count);
}

static inline bool record_block_and_test_visibility(Renderer *r,
                                                    ShineBlockResult result)
{
    ++r->stats.blocks;
    if (result == SHINE_BLOCK_INVALID) {
        ++r->stats.rejected;
        return false;
    }
    r->stats.transformed += work.transformed;
    if (result == SHINE_BLOCK_VISIBLE)
        return true;
    ++r->stats.culled;
    r->stats.backfacing += result == SHINE_BLOCK_BACKFACING;
    return false;
}

// A dynamic mesh can arrive without going through the file loader.
// Check every live index before writing the first packet.
static bool valid_live_strips(const uint8_t *p, unsigned bytes, unsigned limit)
{
    if (!p || !bytes)
        return false;
    const uint8_t *end = p + bytes;
    while (p < end) {
        unsigned n = *p++;
        if (n < 3 || n > (unsigned)(end - p))
            return false;
        for (unsigned i = 0; i < n; ++i) {
            if (*p++ >= limit)
                return false;
        }
    }
    return true;
}

static inline bool emit_strips(Renderer *r, const ShineMaterial *mat,
                               const uint8_t *p, unsigned bytes)
{
    if (!p || !bytes) {
        ++r->stats.rejected;
        return false;
    }
    const uint8_t *end = p + bytes;
    while (p < end) {
        unsigned n = *p++;
        if (n < 3 || n > (unsigned)(end - p)) {
            ++r->stats.rejected;
            return false;
        }
        if (!strip(r, mat, p, n))
            return false;
        p += n;
    }
    return true;
}

void shine_emit_workspace_strips(Renderer *r, const ShineMaterial *mat,
                                 const uint8_t *p, unsigned bytes)
{
    (void)emit_strips(r, mat, p, bytes);
}

void shine_emit_geometry(Renderer *r, const Geometry *g, ShineList list)
{
    const ShineModel *model = g->model;
    const ShineMesh *mesh = model ? model->mesh : g->mesh;
    const ShineMaterial *material = model ? NULL : g->material;
    if ((unsigned)list > SHINE_BLENDED)
        return;
    if (!model) {
        if (!material || !material->header[0] || (unsigned)material->blend > SHINE_PUNCH_MULTIPLY) {
            ++r->stats.rejected;
            return;
        }
        if (list_for(material->blend) != list)
            return;
    } else if (!model->span[list].end) {
        return;
    }

    shine_pipeline_bind(&r->pipeline, mesh, g->transform);
    if (!mesh) {
        const ShineDynamicMesh *dyn = &g->dynamic;
        if (dyn->strips && !valid_live_strips(dyn->strips, dyn->strip_bytes,
                                              dyn->vertex_count)) {
            ++r->stats.blocks;
            ++r->stats.rejected;
            return;
        }
        ShineBlockResult result = shine_project_dynamic_mesh(
            &r->pipeline, dyn, material->flags & SHINE_UNLIT, &work);
        if (!record_block_and_test_visibility(r, result))
            return;
        if (dyn->strips)
            (void)emit_strips(r, material, dyn->strips, dyn->strip_bytes);
        else
            (void)strip(r, material, NULL, dyn->vertex_count);
        return;
    }

    unsigned first = model ? model->span[list].first : 0;
    unsigned end = model ? model->span[list].end : mesh->block_count;
    if ((mesh->block_count && !mesh->blocks) || end > mesh->block_count) {
        ++r->stats.rejected;
        return;
    }
    for (unsigned i = first; i < end; ++i) {
        const ShineBlock *block = mesh->blocks + i;
        if (i + 1 < end)
            SHZ_PREFETCH(block + 1);
        if (model) {
            if (block->material >= mesh->material_count) {
                ++r->stats.rejected;
                return;
            }
            material = model->materials + block->material;
            if (!material->header[0] || (unsigned)material->blend > SHINE_PUNCH_MULTIPLY) {
                ++r->stats.rejected;
                return;
            }
            if (list_for(material->blend) != list)
                continue;
        }
        ShineBlockResult result = shine_project_block(
            &r->pipeline, i, material->flags & SHINE_DOUBLE_SIDED,
            material->flags & SHINE_UNLIT, &work);
        if (!record_block_and_test_visibility(r, result))
            continue;

        if (!emit_strips(r, material, shine_strips(mesh, block), block->strip_bytes))
            return;
    }
}
