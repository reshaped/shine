// SHNW geometry stays in the input blob. The caller supplies writable
// headers for texture binding and stamps for blocks shared between cells.
#include <shine/world.h>
#include <shine/pvr/header.h>
#include <string.h>

_Static_assert(sizeof(ShineWorldHeader) == 64, "SHNW header");
_Static_assert(sizeof(ShineWorldBlock) == 64, "SHNW block");
_Static_assert(sizeof(ShineWorldMaterialDesc) == 32, "SHNW material");
_Static_assert(sizeof(ShineWorldCell) == 24, "SHNW cell");
_Static_assert(sizeof(ShineWorldPos) == 12, "SHNW position");
_Static_assert(sizeof(ShineWorldCorner8) == 8 && sizeof(ShineWorldCorner16) == 12 &&
               sizeof(ShineWorldCorner32) == 16, "SHNW corners");

enum {
    SHNW_U16_ID_COUNT      = 65536u,
    SHNW_MIN_STRIP_CORNERS = 3u,
    SHNW_LIST_SHIFT        = 24u,
    SHNW_PCW_CHECK_MASK    = 0xe700007fu,
    SHNW_ISP_CHECK_MASK    = 0x03c00000u
};

static bool range_ok(uint32_t offset, uint32_t count, size_t elem, size_t total)
{
    if (offset > total)
        return false;
    size_t avail = total - offset;
    return elem == 0 || count <= avail / elem;
}

// Check the exponent bits because -ffast-math can discard isfinite.
// The memcpy builtin avoids a libc call per float in freestanding builds.
static inline bool finite_word(const float *p)
{
    uint32_t bits;
    __builtin_memcpy(&bits, __builtin_assume_aligned(p, 4), sizeof bits);
    return (bits & 0x7f800000u) != 0x7f800000u;
}

static bool valid_material(const ShineWorldMaterialDesc *m, uint32_t pcw, uint32_t isp)
{
    static const unsigned lists[SHINE_WORLD_LISTS] = {0, 4, 2};
    if (m->list >= SHINE_WORLD_LISTS)
        return false;
    unsigned tex = !!(m->flags & SHINE_WFLAG_TEXTURED);
    unsigned uv = tex && (m->flags & SHINE_WFLAG_UV16);
    unsigned smooth = !(m->flags & SHINE_WFLAG_FLAT);
    uint32_t expect_pcw = SHINE_PCW_POLY | (lists[m->list] << SHNW_LIST_SHIFT) |
                          (tex ? SHINE_PCW_TEXTURE : 0u) |
                          (smooth ? SHINE_PCW_GOURAUD : 0u) |
                          (uv ? SHINE_PCW_UV16_BIT : 0u);
    uint32_t expect_isp = (tex ? SHINE_ISP_TEXTURE : 0u) |
                          (smooth ? SHINE_ISP_GOURAUD : 0u) |
                          (uv ? SHINE_ISP_UV16_BIT : 0u);
    // Only packed-color, single-volume polygon parameters fit these writers.
    return tex != !!(m->flags & SHINE_WFLAG_PLAIN) &&
           (pcw & SHNW_PCW_CHECK_MASK) == expect_pcw &&
           (isp & SHNW_ISP_CHECK_MASK) == expect_isp;
}

bool shine_world_scene_open(ShineWorldScene *scene, const void *blob, size_t size,
                            ShinePvrHeader *headers, uint16_t *stamps)
{
    return shine_world_scene_open_sized(scene, blob, size, headers, SIZE_MAX, stamps, SIZE_MAX);
}

bool shine_world_scene_open_sized(ShineWorldScene *scene, const void *blob, size_t size,
                                  ShinePvrHeader *headers, size_t header_count,
                                  uint16_t *stamps, size_t stamp_count)
{
    if (!scene || !blob || !headers || !stamps || ((uintptr_t)blob & 3u) ||
        size < sizeof(ShineWorldHeader))
        return false;
    const uint8_t *base = (const uint8_t *)blob;
    const ShineWorldHeader *hdr = (const ShineWorldHeader *)base;
    if (hdr->magic != SHINE_WORLD_MAGIC || hdr->version != SHINE_WORLD_VERSION)
        return false;
    if (hdr->total_bytes > size || hdr->total_bytes < sizeof(ShineWorldHeader))
        return false;
    if (hdr->material_count > header_count || hdr->block_count > stamp_count ||
        hdr->block_count > SHNW_U16_ID_COUNT || hdr->material_count > SHNW_U16_ID_COUNT ||
        hdr->cell_count > SHNW_U16_ID_COUNT)
        return false;
    size_t total = hdr->total_bytes;

    if ((hdr->blocks_offset & 3u) || (hdr->materials_offset & 3u) ||
        (hdr->cells_offset & 3u) || (hdr->refs_offset & 1u))
        return false;

    if (!range_ok(hdr->blocks_offset, hdr->block_count, sizeof(ShineWorldBlock), total) ||
        !range_ok(hdr->materials_offset, hdr->material_count, sizeof(ShineWorldMaterialDesc), total) ||
        !range_ok(hdr->cells_offset, hdr->cell_count, sizeof(ShineWorldCell), total) ||
        !range_ok(hdr->refs_offset, hdr->ref_count, sizeof(uint16_t), total))
        return false;

    const ShineWorldBlock *blocks = (const ShineWorldBlock *)(base + hdr->blocks_offset);
    const ShineWorldMaterialDesc *mats =
        (const ShineWorldMaterialDesc *)(base + hdr->materials_offset);
    const ShineWorldCell *cells = (const ShineWorldCell *)(base + hdr->cells_offset);
    const uint16_t *refs = (const uint16_t *)(base + hdr->refs_offset);

    for (uint32_t i = 0; i < hdr->material_count; ++i)
        if (!valid_material(mats + i, mats[i].pcw, mats[i].isp))
            return false;

    for (uint32_t i = 0; i < hdr->block_count; ++i) {
        const ShineWorldBlock *b = &blocks[i];
        uint32_t mode = b->corner_mode &
            ~(SHINE_BLOCK_NO_WALL | SHINE_BLOCK_EXTENTS | SHINE_BLOCK_LINEAR |
              SHINE_BLOCK_NO_GROUND | SHINE_BLOCK_WHOLE | SHINE_BLOCK_WHOLE_FAR);
        uint32_t whole = b->corner_mode >> 16;
        if (whole && (whole > 2u || b->corner_count > 96u ||
                      !(b->corner_mode & SHINE_BLOCK_EXTENTS) ||
                      !(b->corner_mode & SHINE_BLOCK_NO_WALL) ||
                      (whole == 1u && b->corner_count <= 16u &&
                       !(b->corner_mode & SHINE_BLOCK_NO_GROUND))))
            return false;
        bool linear = !!(b->corner_mode & SHINE_BLOCK_LINEAR);
        if (b->pos_count == 0 || b->pos_count > SHINE_WORLD_MAX_POS ||
            (linear && b->corner_count != b->pos_count) ||
            b->corner_count < SHNW_MIN_STRIP_CORNERS || b->material >= hdr->material_count ||
            b->list >= SHINE_WORLD_LISTS || mode > SHINE_CORNER_INDEXED)
            return false;
        const ShineWorldMaterialDesc *m = mats + b->material;
        if (m->list != b->list ||
            ((b->flags ^ m->flags) & (SHINE_WFLAG_TEXTURED | SHINE_WFLAG_PLAIN |
                                     SHINE_WFLAG_FLAT)) ||
            ((m->flags & SHINE_WFLAG_TEXTURED) &&
             ((b->flags ^ m->flags) & SHINE_WFLAG_UV16)) ||
            (mode && !(b->flags & SHINE_WFLAG_UV16)))
            return false;
        size_t corner_size;
        if (mode >= SHINE_CORNER_COMPACT)
            corner_size = sizeof(ShineWorldCorner8);
        else if (mode == SHINE_CORNER_UV16 || (b->flags & SHINE_WFLAG_UV16))
            corner_size = sizeof(ShineWorldCorner16);
        else
            corner_size = sizeof(ShineWorldCorner32);
        if ((b->pos_offset & 3u) || (b->corner_offset & 3u))
            return false;
        if (!range_ok(b->pos_offset, b->pos_count, sizeof(ShineWorldPos), total) ||
            !range_ok(b->corner_offset, b->corner_count, corner_size, total))
            return false;
        const uint8_t *cp = base + b->corner_offset;
        unsigned length = 0;
        for (unsigned j = 0; j < 3; ++j)
            if (!finite_word(&b->low[j]) || !finite_word(&b->high[j]) ||
                b->low[j] > b->high[j])
                return false;
        if (b->corner_mode & SHINE_BLOCK_EXTENTS) {
            if (b->flags & SHINE_WFLAG_HAS_CONE)
                return false;
            for (unsigned j = 0; j < 3; ++j) {
                // The SH-4 adds the two bounds before halving the sum.
                float sum = b->low[j] + b->high[j];
                if (!finite_word(&sum))
                    return false;
                float center = 0.5f * sum;
                float a = b->high[j] - center, c = center - b->low[j];
                float extent = a >= c ? a : c;
                if (!finite_word(&b->axis[j]) ||
                    b->axis[j] < extent * (1.0f + 0x1p-21f))
                    return false;
            }
        } else if (b->flags & SHINE_WFLAG_HAS_CONE) {
            if (!finite_word(&b->tan_sq) || !finite_word(&b->r_over_cos) ||
                b->tan_sq < 0 || b->r_over_cos < 0 ||
                !finite_word(&b->axis[0]) || !finite_word(&b->axis[1]) ||
                !finite_word(&b->axis[2]))
                return false;
        }
        const ShineWorldPos *pos = (const void *)(base + b->pos_offset);
        for (unsigned j = 0; j < b->pos_count; ++j, ++pos)
            if (!finite_word(&pos->x) || !finite_word(&pos->y) || !finite_word(&pos->z) ||
                pos->x < b->low[0] || pos->x > b->high[0] ||
                pos->y < b->low[1] || pos->y > b->high[1] ||
                pos->z < b->low[2] || pos->z > b->high[2])
                return false;
        bool compact = mode >= SHINE_CORNER_COMPACT;
        uint32_t color_count = 0;
        if (mode == SHINE_CORNER_INDEXED) {
            size_t offset = b->corner_offset + (size_t)b->corner_count * corner_size;
            if (total - offset < sizeof(uint32_t))
                return false;
            __builtin_memcpy(&color_count, __builtin_assume_aligned(base + offset, 4),
                             sizeof color_count);
            if (!color_count || color_count > b->corner_count ||
                color_count > (total - offset - sizeof(uint32_t)) / sizeof(uint32_t))
                return false;
        }
        uint32_t pos_limit = (uint32_t)b->pos_count << SHINE_CORNER_POS_SHIFT;
        for (unsigned j = 0; j < b->corner_count; ++j, cp += corner_size) {
            uint16_t words[2];
            __builtin_memcpy(words, __builtin_assume_aligned(cp, 4), sizeof words);
            uint16_t word0 = words[0], word1 = words[1];
            uint16_t pos_off;
            if (compact) {
                if (word0 & ~(SHINE_CORNER_POS_MASK | SHINE_CORNER_EOL | SHINE_CORNER_NO_GROUND))
                    return false;
                pos_off = (uint16_t)(word0 & SHINE_CORNER_POS_MASK);
            } else {
                if ((word0 & ~SHINE_CORNER_POS_MASK) ||
                    (word1 & ~(SHINE_CORNER_EOL | SHINE_CORNER_NO_GROUND)))
                    return false;
                pos_off = word0;
            }
            // The linear emitter advances one position per corner and
            // ignores offsets. Verify that it would read the same points.
            if (pos_off >= pos_limit || (linear && pos_off != j << SHINE_CORNER_POS_SHIFT))
                return false;
            if (color_count && word1 >= color_count)
                return false;
            ++length;
            if ((compact ? word0 : word1) & SHINE_CORNER_EOL) {
                if (length < SHNW_MIN_STRIP_CORNERS)
                    return false;
                length = 0;
            }
        }
        if (length)
            return false;
    }

    for (uint32_t i = 0; i < hdr->cell_count; ++i) {
        const ShineWorldCell *c = &cells[i];
        for (unsigned l = 0; l < SHINE_WORLD_LISTS; ++l) {
            if (c->first[l] > hdr->ref_count ||
                c->count[l] > hdr->ref_count - c->first[l])
                return false;
            for (unsigned j = 0; j < c->count[l]; ++j) {
                if (refs[c->first[l] + j] >= hdr->block_count ||
                    blocks[refs[c->first[l] + j]].list != l)
                    return false;
            }
        }
    }

    scene->blob = base;
    scene->blocks = blocks;
    scene->material_descs = mats;
    scene->cells = cells;
    scene->refs = refs;
    scene->block_count = hdr->block_count;
    scene->material_count = hdr->material_count;
    scene->cell_count = hdr->cell_count;
    scene->ref_count = hdr->ref_count;
    scene->headers = headers;
    scene->stamps = stamps;
    scene->frame_stamp = 0;

    memset(stamps, 0, hdr->block_count * sizeof(uint16_t));
    for (uint32_t i = 0; i < hdr->material_count; ++i) {
        headers[i].pcw = mats[i].pcw;
        headers[i].isp = mats[i].isp;
        headers[i].tsp = mats[i].tsp_base;
        headers[i].tcw = mats[i].tcw_init;
    }
    return true;
}

unsigned shine_world_scene_bind(ShineWorldScene *scene,
                                ShineResolveMaterial resolve, void *ctx)
{
    if (!scene || !resolve)
        return 0;
    unsigned bound = 0;
    for (uint32_t i = 0; i < scene->material_count; ++i) {
        ShinePvrHeader h = {0, 0, 0, 0};
        if (resolve(ctx, &scene->material_descs[i], &h) &&
            valid_material(&scene->material_descs[i], h.pcw, h.isp)) {
            scene->headers[i] = h;
            ++bound;
        } else {
            // Zero pcw marks an unresolved material so draw skips cleanly.
            scene->headers[i].pcw = 0;
        }
    }
    return bound;
}

void shine_world_scene_begin(ShineWorldScene *scene)
{
    if (!scene)
        return;
    uint16_t next = (uint16_t)(scene->frame_stamp + 1u);
    // Zero marks an untouched block. Clear old frame IDs before reusing
    // one, or a block last drawn a full cycle ago could disappear.
    if (next == 0) {
        memset(scene->stamps, 0, scene->block_count * sizeof(uint16_t));
        next = 1;
    }
    scene->frame_stamp = next;
}
