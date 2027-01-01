// Project and emit one skinned actor through the shared PVR workspace.
#include <shine/actor.h>
#include <shine/pvr/header.h>
#include "draw.h"

static uint32_t add_rgb_saturated(uint32_t base, uint32_t offset)
{
    uint32_t r8 = ((base >> 16) & 255u) + ((offset >> 16) & 255u);
    uint32_t g8 = ((base >> 8) & 255u) + ((offset >> 8) & 255u);
    uint32_t b8 = (base & 255u) + (offset & 255u);
    if (r8 > 255u) r8 = 255u;
    if (g8 > 255u) g8 = 255u;
    if (b8 > 255u) b8 = 255u;
    return (base & 0xff000000u) | (r8 << 16) | (g8 << 8) | b8;
}

void shine_emit_actor(ShinePvr *r, const ShineActor *actor,
                      const shz_mat4x4_t *transform,
                      const shz_mat4x4_t *pose, size_t bone_count,
                      const ShineMaterial *override_material)
{
    if (!r)
        return;
    if (!actor || !pose) {
        ++r->stats.rejected;
        return;
    }
    const ShineMaterial *mat = override_material ? override_material : shine_actor_material(actor);
    if (!mat || !mat->header[SHINE_HEADER_PCW_WORD] || (unsigned)mat->blend > SHINE_PUNCH_MULTIPLY) {
        ++r->stats.rejected;
        return;
    }

    ShineWorkspace *w = shine_active_workspace();
    ShineBlockResult res = shine_project_actor(
        &r->view, actor, transform, pose, bone_count,
        (mat->flags & SHINE_UNLIT) != 0, w);
    ++r->stats.blocks;
    if (res == SHINE_BLOCK_INVALID) {
        ++r->stats.rejected;
        return;
    }
    r->stats.transformed += w->transformed;
    if (res != SHINE_BLOCK_VISIBLE) {
        ++r->stats.culled;
        return;
    }

    // Textured materials use the hardware offset-color word directly.
    // Untextured CLX2 polygons ignore word 7, so fold highlights into base RGB.
    ShineMaterial adjusted;
    const ShineMaterial *active = mat;
    const ShineDynamicMesh *mesh = shine_actor_mesh(actor);
    if (shine_actor_highlight(actor)) {
        if (mat->header[SHINE_HEADER_PCW_WORD] & SHINE_PCW_TEXTURE) {
            adjusted = *mat;
            adjusted.header[SHINE_HEADER_PCW_WORD] |= SHINE_PCW_OFFSET;
            adjusted.header[SHINE_HEADER_ISP_WORD] |= SHINE_ISP_OFFSET;
            active = &adjusted;
        } else {
            for (unsigned i = 0; i < mesh->vertex_count; ++i) {
                uint32_t o = w->points[i].oargb;
                if (!o)
                    continue;
                w->points[i].argb = add_rgb_saturated(w->points[i].argb, o);
                w->points[i].oargb = 0;
            }
        }
    }

    shine_emit_workspace_strips(r, active, mesh->strips, mesh->strip_bytes);
}
