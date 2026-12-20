// Stage arena layout, preorder cell BVH, LOD selection, and prepared emission.
#include <shine/stage.h>
#include <shine/pvr/header.h>
#include "draw.h"
#include <limits.h>
#include <stdalign.h>
#include <sh4zam/shz_scalar.h>
#include <sh4zam/shz_vector.h>
#include <stdlib.h>
#include <string.h>

enum {
    STAGE_NO_CELL       = 0xffffu,
    STAGE_NODE_CULLED   = 0xffu,
    STAGE_MAX_CELLS     = 32768u,
    // Median split of up to 32,768 leaves reaches depth at most 15 (16 levels).
    STAGE_BVH_MAX_DEPTH = 16u
};

typedef struct {
    float low[3], high[3];
    uint16_t skip;   // Next node index when subtree is culled
    uint16_t cell;   // Leaf cell ID, or STAGE_NO_CELL for interior node
    uint16_t coarse; // Coarse LOD substitute cell ID, or STAGE_NO_CELL
    uint8_t  lists;  // Reserved alignment pad
    uint8_t  depth;  // Tree depth (0..STAGE_BVH_MAX_DEPTH - 1)
} ShineStageNode;

_Static_assert(sizeof(ShineStageNode) == 32, "One BVH node per SH-4 cache line");

struct ShineStage {
    ShineWorldScene scene;
    ShineWorldFrame frame;
    ShineWorldStats stats;
    ShineStageNode *nodes;
    uint16_t *visible_cells;
    uint8_t *cell_lists;
    const uint16_t *active_cells;
    unsigned node_count;
    unsigned active_cell_count;
    unsigned active_lists;
    uint32_t last_frame_id;
    float detail_pixels;
    float focal_max;
    bool prepared;
};

typedef struct {
    size_t total;
    size_t headers_off;
    size_t stamps_off;
    size_t nodes_off;
    size_t vis_off;
    size_t lists_off;
    uint32_t mat_count;
    uint32_t block_count;
    uint32_t cell_count;
    uint32_t max_nodes;
} StageLayout;

static size_t align_up(size_t off, size_t align)
{
    return (off + align - 1) & ~(align - 1);
}

static bool stage_layout(const void *blob, size_t blob_bytes, StageLayout *out)
{
    if (!blob || ((uintptr_t)blob & 3u) || blob_bytes < sizeof(ShineWorldHeader))
        return false;
    const ShineWorldHeader *hdr = (const ShineWorldHeader *)blob;
    if (hdr->magic != SHINE_WORLD_MAGIC || hdr->version != SHINE_WORLD_VERSION ||
        hdr->total_bytes > blob_bytes || hdr->total_bytes < sizeof(ShineWorldHeader) ||
        hdr->block_count > 65536u || hdr->material_count > 65536u ||
        hdr->cell_count > 65536u)
        return false;

    if (hdr->cell_count > STAGE_MAX_CELLS)
        return false;
    uint32_t max_nodes = hdr->cell_count ? (2u * hdr->cell_count - 1u) : 0u;

    size_t off = align_up(sizeof(struct ShineStage), 32);
    size_t headers_off = off;
    off = align_up(off + (size_t)hdr->material_count * sizeof(ShinePvrHeader), 32);
    size_t nodes_off = off;
    off = align_up(off + (size_t)max_nodes * sizeof(ShineStageNode), 4);
    size_t stamps_off = off;
    off = align_up(off + (size_t)hdr->block_count * sizeof(uint16_t), 4);
    size_t vis_off = off;
    off = align_up(off + (size_t)(hdr->cell_count ? hdr->cell_count : 1u) * sizeof(uint16_t), 4);
    size_t lists_off = off;
    off = align_up(off + (size_t)(hdr->cell_count ? hdr->cell_count : 1u), 32);

    *out = (StageLayout){
        .total = off,
        .headers_off = headers_off,
        .stamps_off = stamps_off,
        .nodes_off = nodes_off,
        .vis_off = vis_off,
        .lists_off = lists_off,
        .mat_count = hdr->material_count,
        .block_count = hdr->block_count,
        .cell_count = hdr->cell_count,
        .max_nodes = max_nodes
    };
    return true;
}

ShineStageSize shine_stage_size(const void *blob, size_t blob_bytes)
{
    StageLayout L;
    if (!stage_layout(blob, blob_bytes, &L))
        return (ShineStageSize){0, 0};
    return (ShineStageSize){L.total, 32};
}

static inline float mid_safe(float a, float b)
{
    return 0.5f * a + 0.5f * b;
}

static bool accumulate_cell_bounds(const ShineWorldScene *sc, uint16_t cid,
                                   float lo[3], float hi[3], bool *seeded)
{
    const ShineWorldCell *cell = &sc->cells[cid];
    bool found = false;
    for (unsigned l = 0; l < SHINE_WORLD_LISTS; ++l) {
        uint16_t cnt = cell->count[l];
        if (!cnt)
            continue;
        const uint16_t *refs = sc->refs + cell->first[l];
        for (unsigned i = 0; i < cnt; ++i) {
            const ShineWorldBlock *b = &sc->blocks[refs[i]];
            if (!*seeded) {
                for (unsigned k = 0; k < 3; ++k) {
                    lo[k] = b->low[k];
                    hi[k] = b->high[k];
                }
                *seeded = true;
            } else {
                for (unsigned k = 0; k < 3; ++k) {
                    if (b->low[k] < lo[k]) lo[k] = b->low[k];
                    if (b->high[k] > hi[k]) hi[k] = b->high[k];
                }
            }
            found = true;
        }
    }
    return found;
}

static bool compute_cell_leaf(const ShineWorldScene *sc, uint16_t cid,
                              ShineStageNode *leaf)
{
    const ShineWorldCell *cell = &sc->cells[cid];
    // Automatic BVH admits only primary cells; alternates stay explicit.
    if (cell->variant != 0)
        return false;

    float lo[3] = {0}, hi[3] = {0};
    bool seeded = false;
    if (!accumulate_cell_bounds(sc, cid, lo, hi, &seeded))
        return false;

    uint16_t coarse = STAGE_NO_CELL;
    if ((cell->reserved & SHINE_STAGE_LOD_TAG) != 0) {
        uint32_t target = cell->reserved & ~SHINE_STAGE_LOD_TAG;
        if (target < sc->cell_count &&
            sc->cells[target].variant == SHINE_STAGE_LOD_VARIANT) {
            coarse = (uint16_t)target;
            // Union coarse bounds conservatively if custom assets protrude.
            (void)accumulate_cell_bounds(sc, coarse, lo, hi, &seeded);
        }
    }

    for (unsigned k = 0; k < 3; ++k) {
        leaf->low[k] = lo[k];
        leaf->high[k] = hi[k];
    }
    leaf->cell = cid;
    leaf->coarse = coarse;
    leaf->lists = 0;
    leaf->skip = 0;
    leaf->depth = 0;
    return true;
}

typedef struct {
    const ShineTexture *slots;
    size_t count;
} TableBindCtx;

static inline bool material_tex_slot(const ShineWorldMaterialDesc *desc,
                                     uint16_t *out_slot)
{
    if (desc->tex_group == SHINE_WORLD_NO_TEX || !(desc->flags & SHINE_WFLAG_TEXTURED))
        return false;
    *out_slot = desc->tex_slot != SHINE_WORLD_NO_TEX ? desc->tex_slot : desc->tex_index;
    return true;
}

static inline void apply_material_texture(const ShineWorldMaterialDesc *desc,
                                          const ShineMaterial *mat,
                                          ShinePvrHeader *out)
{
    out->pcw = desc->pcw;
    out->isp = desc->isp;
    out->tsp = (desc->tsp_base & ~SHINE_TSP_UV_SIZE_MASK) |
               (mat->header[2] & SHINE_TSP_UV_SIZE_MASK);
    out->tcw = mat->header[3];
}

static bool resolve_from_table(void *ctx, const ShineWorldMaterialDesc *desc,
                               ShinePvrHeader *out)
{
    const TableBindCtx *t = (const TableBindCtx *)ctx;
    *out = (ShinePvrHeader){desc->pcw, desc->isp, desc->tsp_base, desc->tcw_init};
    uint16_t slot;
    if (!material_tex_slot(desc, &slot))
        return true;
    if (!t->slots || slot >= t->count)
        return false;
    ShineMaterial mat = shine_material(&t->slots[slot], SHINE_OPAQUE, 0);
    if (!mat.header[0])
        return false;
    apply_material_texture(desc, &mat, out);
    return true;
}

ShineStage *shine_stage_open_custom(void *storage, size_t storage_bytes,
                                    const void *blob, size_t blob_bytes,
                                    ShineResolveMaterial resolve, void *ctx)
{
    StageLayout L;
    if (!storage || ((uintptr_t)storage & 31u) || !stage_layout(blob, blob_bytes, &L) ||
        storage_bytes < L.total)
        return NULL;

    uint8_t *base = (uint8_t *)storage;
    memset(base, 0, sizeof(struct ShineStage));
    ShineStage *stage = (ShineStage *)base;
    ShinePvrHeader *headers = (ShinePvrHeader *)(base + L.headers_off);
    ShineStageNode *nodes = (ShineStageNode *)(base + L.nodes_off);
    uint16_t *stamps = (uint16_t *)(base + L.stamps_off);
    uint16_t *vis = (uint16_t *)(base + L.vis_off);
    uint8_t *cell_lists = base + L.lists_off;

    if (!shine_world_scene_open_sized(&stage->scene, blob, blob_bytes,
                                      headers, L.mat_count, stamps, L.block_count))
        return NULL;

    stage->nodes = nodes;
    stage->visible_cells = vis;
    stage->cell_lists = cell_lists;
    stage->detail_pixels = 48.0f;

    unsigned primary = 0;
    for (uint32_t c = 0; c < stage->scene.cell_count; ++c) {
        uint8_t mask = 0;
        for (unsigned l = 0; l < SHINE_WORLD_LISTS; ++l) {
            if (stage->scene.cells[c].count[l])
                mask |= (uint8_t)(1u << l);
        }
        cell_lists[c] = mask;
        if (mask && stage->scene.cells[c].variant == 0)
            ++primary;
    }

    // Seed primary leaves at nodes[primary - 1 .. 2*primary - 2].
    // Each subtree satisfies start - cursor >= count - 1, keeping leaves safe.
    if (primary > 0) {
        unsigned leaf_base = primary - 1u;
        unsigned w = 0;
        for (uint32_t c = 0; c < stage->scene.cell_count; ++c) {
            if (!cell_lists[c] || stage->scene.cells[c].variant != 0)
                continue;
            if (compute_cell_leaf(&stage->scene, (uint16_t)c, &nodes[leaf_base + w]))
                ++w;
        }

        // Iterative in-place top-down BVH over nodes[leaf_base .. 2*primary - 2].
        struct BuildJob {
            unsigned start, count, depth;
        } stack[STAGE_BVH_MAX_DEPTH + 1u];
        unsigned sp = 0;
        unsigned cursor = 0;
        stack[sp++] = (struct BuildJob){leaf_base, w, 0};

        while (sp > 0) {
            struct BuildJob job = stack[--sp];
            unsigned s = job.start, cnt = job.count;
            unsigned depth = job.depth < STAGE_BVH_MAX_DEPTH - 1u
                ? job.depth : STAGE_BVH_MAX_DEPTH - 1u;
            if (cnt == 1) {
                ShineStageNode leaf = nodes[s];
                unsigned idx = cursor++;
                leaf.depth = (uint8_t)depth;
                leaf.skip = (uint16_t)cursor;
                nodes[idx] = leaf;
                continue;
            }

            float lo[3], hi[3], clo[3], chi[3];
            for (unsigned k = 0; k < 3; ++k) {
                lo[k] = nodes[s].low[k];
                hi[k] = nodes[s].high[k];
                float c = mid_safe(lo[k], hi[k]);
                clo[k] = c;
                chi[k] = c;
            }
            for (unsigned i = s + 1u; i < s + cnt; ++i) {
                for (unsigned k = 0; k < 3; ++k) {
                    if (nodes[i].low[k] < lo[k]) lo[k] = nodes[i].low[k];
                    if (nodes[i].high[k] > hi[k]) hi[k] = nodes[i].high[k];
                    float c = mid_safe(nodes[i].low[k], nodes[i].high[k]);
                    if (c < clo[k]) clo[k] = c;
                    if (c > chi[k]) chi[k] = c;
                }
            }
            float sx = chi[0] - clo[0], sy = chi[1] - clo[1], sz = chi[2] - clo[2];
            unsigned axis = (sx >= sy && sx >= sz) ? 0u : (sz >= sy ? 2u : 1u);

            // Median partition nodes[s .. s + cnt - 1] on overflow-safe midpoints.
            unsigned mid = s + cnt / 2;
            unsigned ql = s, qh = s + cnt - 1;
            while (ql < qh) {
                unsigned pm = (ql + qh) >> 1;
                float pivot = mid_safe(nodes[pm].low[axis], nodes[pm].high[axis]);
                unsigned i = ql, j = qh;
                while (i <= j) {
                    while (mid_safe(nodes[i].low[axis], nodes[i].high[axis]) < pivot) ++i;
                    while (mid_safe(nodes[j].low[axis], nodes[j].high[axis]) > pivot) {
                        if (j == 0) break;
                        --j;
                    }
                    if (i <= j) {
                        ShineStageNode tmp = nodes[i];
                        nodes[i] = nodes[j];
                        nodes[j] = tmp;
                        ++i;
                        if (j == 0) break;
                        --j;
                    }
                }
                if (j < mid) ql = i;
                else if (i > mid) qh = j;
                else break;
            }

            unsigned idx = cursor++;
            ShineStageNode *out_node = &nodes[idx];
            for (unsigned k = 0; k < 3; ++k) {
                out_node->low[k] = lo[k];
                out_node->high[k] = hi[k];
            }
            out_node->cell = STAGE_NO_CELL;
            out_node->coarse = STAGE_NO_CELL;
            out_node->lists = 0;
            out_node->depth = (uint8_t)depth;
            // A full binary subtree with cnt leaves occupies 2*cnt - 1 nodes.
            out_node->skip = (uint16_t)(idx + 2u * cnt - 1u);

            unsigned left_cnt = cnt / 2;
            unsigned right_cnt = cnt - left_cnt;
            // Push right then left so left subtree writes immediately after idx.
            stack[sp++] = (struct BuildJob){s + left_cnt, right_cnt, job.depth + 1u};
            stack[sp++] = (struct BuildJob){s, left_cnt, job.depth + 1u};
        }
        stage->node_count = cursor;
    }

    if (resolve)
        shine_world_scene_bind(&stage->scene, resolve, ctx);
    return stage;
}

ShineStage *shine_stage_open(void *storage, size_t storage_bytes,
                             const void *blob, size_t blob_bytes,
                             const ShineTexture *textures, size_t texture_count)
{
    TableBindCtx ctx = {textures, texture_count};
    ShineStage *stage = shine_stage_open_custom(storage, storage_bytes, blob, blob_bytes,
                                                resolve_from_table, &ctx);
    if (!stage)
        return NULL;
    for (uint32_t i = 0; i < stage->scene.material_count; ++i) {
        if (!stage->scene.headers[i].pcw)
            return NULL;
    }
    return stage;
}

unsigned shine_stage_rebind(ShineStage *stage, const ShineTexture *textures,
                            size_t texture_count)
{
    if (!stage)
        return 0;
    stage->prepared = false;
    stage->last_frame_id = 0;
    TableBindCtx ctx = {textures, texture_count};
    return shine_world_scene_bind(&stage->scene, resolve_from_table, &ctx);
}

unsigned shine_stage_rebind_slot(ShineStage *stage, uint16_t tex_slot,
                                 const ShineTexture *texture)
{
    if (!stage || !texture)
        return 0;
    ShineMaterial mat = shine_material(texture, SHINE_OPAQUE, 0);
    if (!mat.header[0])
        return 0;
    unsigned patched = 0;
    for (uint32_t i = 0; i < stage->scene.material_count; ++i) {
        const ShineWorldMaterialDesc *desc = &stage->scene.material_descs[i];
        uint16_t slot;
        if (!material_tex_slot(desc, &slot))
            continue;
        if (slot == tex_slot) {
            apply_material_texture(desc, &mat, &stage->scene.headers[i]);
            ++patched;
        }
    }
    if (patched) {
        stage->prepared = false;
        stage->last_frame_id = 0;
    }
    return patched;
}

void shine_stage_set_detail(ShineStage *stage, float detail_pixels)
{
    if (stage)
        stage->detail_pixels = detail_pixels >= 0.0f ? detail_pixels : 0.0f;
}

ShineWorldScene *shine_stage_scene(ShineStage *stage)
{
    return stage ? &stage->scene : NULL;
}

const ShineWorldScene *shine_stage_scene_const(const ShineStage *stage)
{
    return stage ? &stage->scene : NULL;
}

const ShineWorldStats *shine_stage_stats(const ShineStage *stage)
{
    return stage ? &stage->stats : NULL;
}

static bool prepare_stage_camera(ShineStage *stage, const ShineView *view,
                                 uint32_t frame_id)
{
    if (!stage || !view || !(view->near_z > 0) ||
        !(view->width > 0 && view->height > 0) ||
        !(view->focal_x > 0 && view->focal_y > 0))
        return false;

    // Several cell selections can share a frame. Start a new stamp only
    // for a new view so overlapping selections draw shared blocks once.
    if (frame_id != 0 && stage->prepared && stage->last_frame_id == frame_id)
        return true;

    ShineWorldView wv = {
        .scale_x = view->focal_x,
        .scale_y = -view->focal_y,
        .cx = 0.5f * view->width,
        .cy = 0.5f * view->height,
        .near_z = view->near_z,
        .width = view->width,
        .height = view->height,
        .has_eye = false,
        .max_depth = 0.0f
    };

    shz_vec3_t x = view->camera.left.xyz;
    shz_vec3_t y = view->camera.up.xyz;
    shz_vec3_t z = view->camera.forward.xyz;
    // Recover the eye from the inverse affine transform. A transpose
    // alone would give cone culling the wrong eye for a scaled camera.
    shz_vec3_t a = shz_vec3_cross(y, z);
    float det = shz_vec3_dot(x, a);
    if (shz_fabsf(det) > 1e-6f) {
        shz_vec3_t b = shz_vec3_cross(z, x);
        shz_vec3_t c = shz_vec3_cross(x, y);
        shz_vec3_t num = shz_vec3_dot3(view->camera.pos.xyz, a, b, c);
        float inv_det = -1.0f / det;
        wv.eye_x = num.x * inv_det;
        wv.eye_y = num.y * inv_det;
        wv.eye_z = num.z * inv_det;
        wv.has_eye = true;
    }

    if (!shine_world_frame_prepare(&stage->frame, &view->camera, &wv))
        return false;

    stage->focal_max = view->focal_x >= view->focal_y ? view->focal_x : view->focal_y;
    stage->stats = (ShineWorldStats){0};
    stage->last_frame_id = frame_id;
    shine_world_scene_begin(&stage->scene);
    return true;
}

// Test a BVH node AABB against active frustum planes.
// Returns STAGE_NODE_CULLED when culled, else narrowed child plane mask.
static inline uint8_t test_bvh_node(const ShineWorldFrame *f, const float low[3],
                                    const float high[3], uint8_t active)
{
    uint8_t child_mask = active;
    for (unsigned i = 0; i < f->plane_count; ++i) {
        uint8_t bit = (uint8_t)(1u << i);
        if (!(active & bit))
            continue;
        const ShineWorldPlane *pl = &f->planes[i];
        shz_vec4_t pv = shz_vec4_init(pl->a, pl->b, pl->c, pl->d);
        float px = pl->px >= 3u ? high[0] : low[0];
        float py = pl->py >= 3u ? high[1] : low[1];
        float pz = pl->pz >= 3u ? high[2] : low[2];
        if (shz_vec4_dot(pv, shz_vec4_init(px, py, pz, 1.0f)) < 0.0f)
            return STAGE_NODE_CULLED;
        float nx = pl->nx >= 3u ? high[0] : low[0];
        float ny = pl->ny >= 3u ? high[1] : low[1];
        float nz = pl->nz >= 3u ? high[2] : low[2];
        if (shz_vec4_dot(pv, shz_vec4_init(nx, ny, nz, 1.0f)) >= 0.0f)
            child_mask &= (uint8_t)~bit;
    }
    return child_mask;
}

static inline uint16_t pick_cell_lod(const ShineStage *stage, const ShineStageNode *n)
{
    if (n->coarse == STAGE_NO_CELL || !(stage->detail_pixels > 0.0f))
        return n->cell;

    float cx = mid_safe(n->low[0], n->high[0]);
    float cy = mid_safe(n->low[1], n->high[1]);
    float cz = mid_safe(n->low[2], n->high[2]);
    float dx = n->high[0] - n->low[0];
    float dy = n->high[1] - n->low[1];
    float dz = n->high[2] - n->low[2];
    float diameter = shz_sqrtf_fsrra(dx * dx + dy * dy + dz * dz);

    const ShineWorldPlane *near_p = &stage->frame.planes[0];
    float depth = shz_fipr(near_p->a, near_p->b, near_p->c, near_p->d,
                           cx, cy, cz, 1.0f) + stage->frame.near_z;
    // Close to the cell, center depth can understate its apparent size.
    // Keep full detail until the center is more than one box diagonal away.
    if (depth > stage->frame.near_z && depth > diameter &&
        diameter * stage->focal_max < stage->detail_pixels * depth)
        return n->coarse;
    return n->cell;
}

unsigned shine_stage_prepare_frame(ShineStage *stage, const ShineView *view,
                                   uint32_t frame_id, const uint16_t *cells,
                                   size_t cell_count, bool explicit_cells,
                                   const uint16_t **out_cells, unsigned *out_count)
{
    bool bad_explicit = false;
    unsigned explicit_lists = 0;
    if (explicit_cells) {
        if (cell_count > UINT_MAX || (cell_count && !cells)) {
            bad_explicit = true;
        } else if (stage) {
            for (size_t i = 0; i < cell_count; ++i) {
                uint16_t cid = cells[i];
                if (cid >= stage->scene.cell_count) {
                    bad_explicit = true;
                    break;
                }
                explicit_lists |= stage->cell_lists[cid];
            }
        }
    }

    if (bad_explicit || !prepare_stage_camera(stage, view, frame_id)) {
        if (stage && (!frame_id || !stage->prepared || stage->last_frame_id != frame_id))
            stage->prepared = false;
        if (out_cells) *out_cells = NULL;
        if (out_count) *out_count = 0;
        return 0;
    }

    unsigned lists = 0;
    const uint16_t *chosen_ptr = NULL;
    unsigned chosen_cnt = 0;

    if (explicit_cells) {
        lists = explicit_lists;
        if (cell_count <= stage->scene.cell_count) {
            if (cell_count)
                memcpy(stage->visible_cells, cells, cell_count * sizeof(uint16_t));
            chosen_ptr = stage->visible_cells;
            chosen_cnt = (unsigned)cell_count;
        } else {
            chosen_ptr = cells;
            chosen_cnt = (unsigned)cell_count;
        }
    } else {
        // A parent wholly inside a plane clears that test for both children.
        // Preorder keeps the parent mask available when a skip reaches a sibling.
        uint8_t masks[STAGE_BVH_MAX_DEPTH];
        masks[0] = (uint8_t)stage->frame.active_planes;
        unsigned vis_count = 0;
        unsigned idx = 0;

        while (idx < stage->node_count) {
            const ShineStageNode *n = &stage->nodes[idx];
            uint8_t active = masks[n->depth];
            if (active) {
                uint8_t next = test_bvh_node(&stage->frame, n->low, n->high, active);
                if (next == STAGE_NODE_CULLED) {
                    idx = n->skip;
                    continue;
                }
                active = next;
            }
            if (n->cell != STAGE_NO_CELL) {
                uint16_t chosen = pick_cell_lod(stage, n);
                stage->visible_cells[vis_count++] = chosen;
                lists |= stage->cell_lists[chosen];
                ++idx;
            } else {
                if (n->depth + 1u < STAGE_BVH_MAX_DEPTH)
                    masks[n->depth + 1u] = active;
                ++idx;
            }
        }
        chosen_ptr = stage->visible_cells;
        chosen_cnt = vis_count;
    }

    stage->active_cells = chosen_ptr;
    stage->active_cell_count = chosen_cnt;
    stage->active_lists = lists;
    stage->prepared = true;
    if (out_cells) *out_cells = chosen_ptr;
    if (out_count) *out_count = chosen_cnt;
    return lists;
}

unsigned shine_stage_prepare_view(ShineStage *stage, const ShineView *view)
{
    return shine_stage_prepare_frame(stage, view, 0, NULL, 0, false, NULL, NULL);
}

unsigned shine_stage_prepare_cells(ShineStage *stage, const ShineView *view,
                                   const uint16_t *cells, size_t cell_count)
{
    return shine_stage_prepare_frame(stage, view, 0, cells, cell_count, true, NULL, NULL);
}

static bool emit_stage_cells_list(ShineStage *stage, const uint16_t *cells,
                                  unsigned cell_count, unsigned active_lists,
                                  ShineWorldList list, ShineWriter *writer,
                                  ShinePvrHeader *active_header)
{
    if (!stage || !stage->prepared || !writer || (unsigned)list >= SHINE_WORLD_LISTS)
        return false;
    if (!(active_lists & (1u << list)) || !cell_count)
        return true;

    ShineWorldStats local = {0};
    unsigned cap = writer->max_packets > UINT_MAX
        ? UINT_MAX
        : (unsigned)writer->max_packets;
    if (writer->mode == SHINE_WRITE_SQ) {
        uint32_t *last_sq = (uint32_t *)writer->dest;
        if (!last_sq)
            return false;
        // The SQ cursor names the last queue used. The world writer takes
        // the next address. Only bit 5 selects between the two queues.
        void *next_ta = (void *)(uintptr_t)(SHINE_SQ_TA_BASE | ((*last_sq ^ 32u) & 32u));
        void *end = shine_world_scene_draw_ex(
            &stage->scene, &stage->frame,
            cells, cell_count,
            list, next_ta, true, cap, active_header, &local);
        *last_sq = (*last_sq & ~32u) | (((uint32_t)(uintptr_t)end ^ 32u) & 32u);
        if (writer->max_packets != SIZE_MAX)
            writer->max_packets -= (size_t)local.headers_emitted + local.corners_emitted;
    } else if (writer->mode == SHINE_WRITE_TA) {
        if (!writer->dest || ((uintptr_t)writer->dest & 31u))
            return false;
        writer->dest = shine_world_scene_draw_ex(
            &stage->scene, &stage->frame,
            cells, cell_count,
            list, writer->dest, true, cap, active_header, &local);
        if (writer->max_packets != SIZE_MAX)
            writer->max_packets -= (size_t)local.headers_emitted + local.corners_emitted;
    } else if (writer->mode == SHINE_WRITE_RAM) {
        if ((!writer->dest && writer->max_packets) || ((uintptr_t)writer->dest & 31u))
            return false;
        uint8_t *start = (uint8_t *)writer->dest;
        if (!start) {
            alignas(32) uint32_t dummy[8];
            (void)shine_world_scene_draw_ex(
                &stage->scene, &stage->frame,
                cells, cell_count,
                list, dummy, false, 0u, active_header, &local);
        } else {
            uint8_t *end = (uint8_t *)shine_world_scene_draw_ex(
                &stage->scene, &stage->frame,
                cells, cell_count,
                list, start, false, cap, active_header, &local);
            size_t sent = (size_t)(end - start) / 32u;
            writer->dest = end;
            writer->max_packets -= sent;
        }
    } else {
        return false;
    }

    stage->stats.blocks_tested += local.blocks_tested;
    stage->stats.blocks_deduped += local.blocks_deduped;
    stage->stats.blocks_frustum_culled += local.blocks_frustum_culled;
    stage->stats.blocks_cone_culled += local.blocks_cone_culled;
    stage->stats.blocks_drawn += local.blocks_drawn;
    stage->stats.positions_transformed += local.positions_transformed;
    stage->stats.headers_emitted += local.headers_emitted;
    stage->stats.corners_emitted += local.corners_emitted;
    stage->stats.triangles_clipped += local.triangles_clipped;
    stage->stats.lists_full += local.lists_full;
    return !local.lists_full;
}

bool shine_stage_emit_list(ShineStage *stage, ShineWorldList list,
                           ShineWriter *writer, ShinePvrHeader *active_header)
{
    if (!stage)
        return false;
    return emit_stage_cells_list(stage, stage->active_cells, stage->active_cell_count,
                                 stage->active_lists, list, writer, active_header);
}

static bool map_pvr_list(ShineList list, ShineWorldList *out)
{
    if (list == SHINE_SOLID) { *out = SHINE_WLIST_OPAQUE; return true; }
    if (list == SHINE_PUNCH) { *out = SHINE_WLIST_PUNCH;  return true; }
    if (list == SHINE_BLENDED) { *out = SHINE_WLIST_TRANS; return true; }
    return false;
}

void shine_emit_stage_slice(ShinePvr *pvr, ShineStage *stage,
                            const uint16_t *cells, unsigned count,
                            unsigned active_lists, ShineList list)
{
    ShineWorldList wlist;
    if (!pvr || !stage || !stage->prepared || !map_pvr_list(list, &wlist))
        return;
    if (!(active_lists & (1u << wlist)) || !count)
        return;

    ShinePvrHeader active = {0};
    if ((pvr->header[0] & SHINE_PCW_TYPE_MASK) == SHINE_PCW_POLY) {
        active = (ShinePvrHeader){
            pvr->header[0], pvr->header[1], pvr->header[2], pvr->header[3]
        };
    }
    ShineWorldStats before = stage->stats;
    bool ok;
    if (pvr->writer) {
        ok = emit_stage_cells_list(stage, cells, count, active_lists,
                                   wlist, pvr->writer, &active);
    } else if (pvr->cursor) {
        ShineWriter w = shine_writer_sq(pvr->cursor);
        ok = emit_stage_cells_list(stage, cells, count, active_lists,
                                   wlist, &w, &active);
    } else {
        ++pvr->stats.rejected;
        return;
    }

    if (active.pcw) {
        pvr->header[0] = active.pcw;
        pvr->header[1] = active.isp;
        pvr->header[2] = active.tsp;
        pvr->header[3] = active.tcw;
        pvr->header_color = 0;
    }

    pvr->stats.blocks += stage->stats.blocks_tested - before.blocks_tested;
    pvr->stats.culled += (stage->stats.blocks_frustum_culled - before.blocks_frustum_culled) +
                         (stage->stats.blocks_cone_culled - before.blocks_cone_culled);
    pvr->stats.backfacing += stage->stats.blocks_cone_culled - before.blocks_cone_culled;
    pvr->stats.transformed += stage->stats.positions_transformed - before.positions_transformed;
    pvr->stats.headers += stage->stats.headers_emitted - before.headers_emitted;
    pvr->stats.vertices += stage->stats.corners_emitted - before.corners_emitted;
    pvr->stats.strips += stage->stats.blocks_drawn - before.blocks_drawn;
    pvr->stats.clipped_triangles += stage->stats.triangles_clipped - before.triangles_clipped;
    if (!ok)
        ++pvr->stats.rejected;
}

void shine_emit_stage_prepared(ShinePvr *pvr, ShineStage *stage, ShineList list)
{
    if (!stage)
        return;
    shine_emit_stage_slice(pvr, stage, stage->active_cells, stage->active_cell_count,
                           stage->active_lists, list);
}

void shine_emit_stage(ShinePvr *pvr, ShineStage *stage, ShineList list)
{
    if (!pvr || !stage)
        return;
    shine_stage_prepare_view(stage, &pvr->view);
    shine_emit_stage_prepared(pvr, stage, list);
}

void shine_emit_stage_cells(ShinePvr *pvr, ShineStage *stage,
                            const uint16_t *cells, size_t count, ShineList list)
{
    if (!pvr || !stage)
        return;
    shine_stage_prepare_cells(stage, &pvr->view, cells, count);
    shine_emit_stage_prepared(pvr, stage, list);
}
