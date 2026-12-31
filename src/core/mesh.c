// SHN1 stores the directory before the per-block data. Validate the exact
// layout emitted by tools/mesh.py before exposing pointers into the file.
#include "finite.h"
#include <shine/mesh.h>
#include <sh4zam/shz_scalar.h>
#include <float.h>

typedef struct {
    uint8_t magic[4];
    uint32_t size, blocks, materials, flags;
    uint32_t reserved[3]; // SHN1 requires zero through the end of the first cache line.
} Header;

enum {
    COMPACT          = 1,
    MAX_MATERIALS    = (uint32_t)UINT16_MAX + 1u,
    MIN_STRIP_BYTES  = 4,
    MAX_STRIP_BYTES  = 4 * SHINE_BLOCK_TRIANGLES
};

_Static_assert(sizeof(Header) == SHINE_MESH_LINE_BYTES, "SHN1 header");
_Static_assert(sizeof(ShineBlock) == 2 * SHINE_MESH_LINE_BYTES, "two cache lines per SHN1 block");
_Static_assert(sizeof(ShineVertex) == 36, "SHN1 vertex");
_Static_assert(sizeof(ShineGrid) == 2 * SHINE_MESH_LINE_BYTES, "SHN1 shared grid");
_Static_assert(sizeof(ShinePackedVertex) == 16, "SHN1 compact vertex");

// Sections end on SHINE_MESH_LINE_BYTES boundaries. File size is a multiple
// of that line size, so rounding a checked end cannot overflow.
static size_t align_line(size_t end)
{
    return (end + SHINE_MESH_LINE_BYTES - 1) & ~(size_t)(SHINE_MESH_LINE_BYTES - 1);
}

static bool valid_axis(const float *origin, const float *scale)
{
    if (!finite_float(origin) || !finite_float(scale) || *scale < FLT_MIN)
        return false;
    float reach = (float)INT16_MAX * *scale;
    return finite_result(*origin - reach) && finite_result(*origin + reach);
}

static bool valid_grid(const ShineGrid *grid)
{
    for (unsigned i = 0; i < 3; ++i) {
        if (!valid_axis(&grid->origin[i], &grid->scale[i]))
            return false;
    }
    for (unsigned i = 0; i < 2; ++i) {
        if (!valid_axis(&grid->uv_origin[i], &grid->uv_scale[i]))
            return false;
    }
    for (unsigned i = 0; i < 6; ++i) {
        if (!finite_float(&grid->reserved[i]) || grid->reserved[i] != 0)
            return false;
    }
    return true;
}

static bool valid_bounds(const ShineBlock *block, bool compact)
{
    const float *lo = block->low, *hi = block->high;
    for (unsigned k = 0; k < 3; ++k) {
        if (!finite_float(&lo[k]) || !finite_float(&hi[k]) || lo[k] > hi[k] ||
            !finite_float(&block->axis[k]))
            return false;
        if (compact) {
            if (lo[k] < -(float)INT16_MAX || hi[k] > (float)INT16_MAX)
                return false;
        } else if (!finite_result(shz_fabsf(lo[k]) + shz_fabsf(hi[k]))) {
            return false;
        }
    }
    return finite_float(&block->spread_squared) && block->spread_squared <= 1 &&
           finite_float(&block->plane_min) && finite_float(&block->plane_max) &&
           block->plane_min <= block->plane_max;
}

static bool valid_vertices(const ShineBlock *block, const ShineVertex *v)
{
    const float *lo = block->low, *hi = block->high;
    for (unsigned i = 0; i < block->vertex_count; ++i, ++v) {
        if (!finite_float(&v->x) || !finite_float(&v->y) || !finite_float(&v->z) ||
            !finite_float(&v->nx) || !finite_float(&v->ny) || !finite_float(&v->nz) ||
            !finite_float(&v->u) || !finite_float(&v->v))
            return false;
        if (v->x < lo[0] || v->x > hi[0] || v->y < lo[1] || v->y > hi[1] ||
            v->z < lo[2] || v->z > hi[2])
            return false;
    }
    return true;
}

static bool valid_packed_vertices(const ShineBlock *block, const ShinePackedVertex *v)
{
    const float *lo = block->low, *hi = block->high;
    for (unsigned i = 0; i < block->vertex_count; ++i, ++v) {
        if (v->x == INT16_MIN || v->y == INT16_MIN || v->z == INT16_MIN ||
            v->u == INT16_MIN || v->v == INT16_MIN ||
            v->nx == INT8_MIN || v->ny == INT8_MIN || v->nz == INT8_MIN)
            return false;
        if (v->x < lo[0] || v->x > hi[0] || v->y < lo[1] || v->y > hi[1] ||
            v->z < lo[2] || v->z > hi[2])
            return false;
    }
    return true;
}

static bool valid_maps(const ShineMesh *mesh, const ShineBlock *block,
                       size_t size, size_t *cursor, size_t stride)
{
    const uint8_t lines[] = {block->position_line, block->normal_line};
    const size_t offsets[] = {
        mesh->grid ? offsetof(ShinePackedVertex, x) : offsetof(ShineVertex, x),
        mesh->grid ? offsetof(ShinePackedVertex, nx) : offsetof(ShineVertex, nx)
    };
    const size_t widths[] = {
        mesh->grid ? 3 * sizeof(int16_t) : 3 * sizeof(float),
        mesh->grid ? 3 * sizeof(int8_t) : 3 * sizeof(float)
    };
    for (unsigned k = 0; k < 2; ++k) {
        if (!lines[k])
            continue;
        if (*cursor - block->vertex_offset != (size_t)SHINE_MESH_LINE_BYTES * lines[k] ||
            block->vertex_count > size - *cursor)
            return false;

        const uint8_t *map = mesh->data + *cursor;
        const uint8_t *field = mesh->data + block->vertex_offset + offsets[k];
        for (unsigned i = 0; i < block->vertex_count; ++i) {
            unsigned source = map[i];
            if (source == i)
                continue;
            // The projection loop makes one forward pass. A reference must
            // lead directly to a result that already exists.
            if (source > i || map[source] != source)
                return false;
            for (size_t byte = 0; byte < widths[k]; ++byte) {
                if (field[i * stride + byte] != field[source * stride + byte])
                    return false;
            }
        }
        *cursor = align_line(*cursor + block->vertex_count);
    }
    return true;
}

static bool valid_strips(unsigned vertices, const uint8_t *stream, size_t bytes)
{
    if (bytes < MIN_STRIP_BYTES || bytes > MAX_STRIP_BYTES)
        return false;
    const uint8_t *end = stream + bytes;
    unsigned triangles = 0;
    while (stream != end) {
        unsigned count = *stream++;
        if (count < 3 || count > SHINE_BLOCK_VERTICES ||
            count > (size_t)(end - stream))
            return false;
        triangles += count - 2;
        if (triangles > SHINE_BLOCK_TRIANGLES)
            return false;
        for (unsigned i = 0; i < count; ++i) {
            if (*stream++ >= vertices)
                return false;
        }
    }
    return true;
}

bool shine_dynamic_mesh_init(ShineDynamicMesh *mesh, const ShineVertex *vertices,
                             size_t count, const uint8_t *strips,
                             size_t strip_bytes)
{
    if (!mesh || !vertices || count < 3 || count > SHINE_BLOCK_VERTICES ||
        !strips || !valid_strips((unsigned)count, strips, strip_bytes))
        return false;
    *mesh = (ShineDynamicMesh){vertices, strips, (unsigned)count, (unsigned)strip_bytes};
    return true;
}

bool shine_mesh_open(ShineMesh *mesh, const void *data, size_t size)
{
    if (!mesh || !data || ((uintptr_t)data & 3) ||
        (size & (SHINE_MESH_LINE_BYTES - 1)) || size < sizeof(Header))
        return false;

    const Header *h = data;
    if (h->magic[0] != 'S' || h->magic[1] != 'H' || h->magic[2] != 'N' ||
        h->magic[3] != '1' || h->size != size || h->materials == 0 ||
        h->materials > MAX_MATERIALS || h->blocks == 0 || h->flags > COMPACT)
        return false;
    for (unsigned i = 0; i < 3; ++i) {
        if (h->reserved[i] != 0)
            return false;
    }

    ShineMesh view = {.data = data, .block_count = h->blocks, .material_count = h->materials};
    size_t cursor = sizeof(*h);
    if (h->flags & COMPACT) {
        if (size - cursor < sizeof(ShineGrid))
            return false;
        view.grid = (const ShineGrid *)(view.data + cursor);
        if (!valid_grid(view.grid))
            return false;
        cursor += sizeof(ShineGrid);
    }
    if (h->blocks > (size - cursor) / sizeof(ShineBlock))
        return false;
    view.blocks = (const ShineBlock *)(view.data + cursor);
    cursor += h->blocks * sizeof(ShineBlock);
    size_t stride = view.grid ? sizeof(ShinePackedVertex) : sizeof(ShineVertex);
    for (uint32_t i = 0; i < h->blocks; ++i) {
        const ShineBlock *b = view.blocks + i;
        if (b->material >= h->materials || b->vertex_count == 0 ||
            b->vertex_count > SHINE_BLOCK_VERTICES ||
            !valid_bounds(b, view.grid != NULL))
            return false;
        view.has_cones |= b->spread_squared >= 0;

        size_t bytes = b->vertex_count * stride;
        if (b->vertex_offset != cursor || bytes > size - cursor)
            return false;
        if (view.grid ? !valid_packed_vertices(b, shine_packed_vertices(&view, b))
                      : !valid_vertices(b, shine_vertices(&view, b)))
            return false;
        cursor = align_line(cursor + bytes);
        if (!valid_maps(&view, b, size, &cursor, stride))
            return false;
        if (b->strip_offset != cursor || b->strip_bytes > size - cursor ||
            !valid_strips(b->vertex_count, shine_strips(&view, b), b->strip_bytes))
            return false;
        cursor = align_line(cursor + b->strip_bytes);
    }
    if (cursor != size)
        return false;

    *mesh = view;
    return true;
}
