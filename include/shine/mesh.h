#ifndef SHINE_MESH_H
#define SHINE_MESH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    SHINE_BLOCK_VERTICES      = 128,
    SHINE_BLOCK_TRIANGLES     = 256,
    SHINE_PACKED_NORMAL_SCALE = 127,
    SHINE_MESH_LINE_BYTES     = 32
};

typedef struct {
    float x, y, z;
    float nx, ny, nz;
    float u, v;
    uint32_t argb;
} ShineVertex;

// Two vertices per cache line. Position and UV decode as origin + scale * q.
// Normals are signed unit vectors scaled by 127. RGB565 keeps five red and
// blue bits and six green bits. Alpha retains all eight bits.
typedef struct {
    int16_t x, y, z;
    int8_t nx, ny, nz;
    uint8_t alpha;
    int16_t u, v;
    uint16_t rgb565;
} ShinePackedVertex;

static inline uint32_t shine_packed_argb(const ShinePackedVertex *v)
{
    uint32_t rgb = v->rgb565;
    uint32_t rb = ((rgb & 0xf800) << 8) | ((rgb & 0x001f) << 3);
    uint32_t g = (rgb & 0x07e0) << 5;
    return ((uint32_t)v->alpha << 24) | rb | ((rb >> 5) & 0x070007) |
           g | ((g >> 6) & 0x0300);
}

// All blocks in a compact mesh share one grid. Fold its translation and
// scale into the camera before testing bounds and projecting positions.
// Lights still use the original mesh space.
typedef struct {
    float origin[3], scale[3];
    float uv_origin[2], uv_scale[2];
    float reserved[6]; // Zero padding to two SHN1 cache lines.
} ShineGrid;

// A live vertex buffer and immutable strip indices. Skinning can update
// the vertices between frames without rebuilding any topology.
typedef struct {
    const ShineVertex *vertices;
    const uint8_t *strips;
    unsigned vertex_count, strip_bytes;
} ShineDynamicMesh;

// Each strip is one count byte followed by that many byte indices.
// Check the stream once. Both arrays remain owned by the caller.
bool shine_dynamic_mesh_init(ShineDynamicMesh *mesh, const ShineVertex *vertices,
                             size_t count, const uint8_t *strips,
                             size_t strip_bytes);

// Bounds stay together in the directory. Rejecting a block touches neither
// its vertices nor its strips. Offsets are bytes from the file start.
// Optional maps use 32-byte lines relative to vertex_offset.
typedef struct {
    float low[3], high[3];
    uint32_t vertex_offset, strip_offset;
    uint16_t strip_bytes, vertex_count, material;
    uint8_t position_line, normal_line;
    // Geometric face normals lie within spread of axis. Plane distances
    // use the box center as origin. Negative spread_squared disables culling.
    float axis[3], spread_squared, plane_min, plane_max;
} ShineBlock;

typedef struct {
    const uint8_t *data;
    const ShineBlock *blocks;
    uint32_t block_count, material_count;
    bool has_cones;
    const ShineGrid *grid; // NULL for float vertices.
} ShineMesh;

// Open a complete little-endian SHN1 file in place. Keep data aligned to
// four bytes (ideally 32), disjoint from mesh, and unchanged while drawing.
// Failure leaves mesh untouched. Unassigned primitives get a trailing slot.
bool shine_mesh_open(ShineMesh *mesh, const void *data, size_t size);

static inline const ShineVertex *shine_vertices(const ShineMesh *mesh,
                                                const ShineBlock *block)
{
    return mesh->grid ? NULL : (const ShineVertex *)(mesh->data + block->vertex_offset);
}

static inline const ShinePackedVertex *shine_packed_vertices(const ShineMesh *mesh,
                                                             const ShineBlock *block)
{
    return mesh->grid ? (const ShinePackedVertex *)(mesh->data + block->vertex_offset)
                      : NULL;
}

// Each byte names the first vertex with a bit-identical position or normal.
// Compute entries that name themselves and reuse earlier results for the rest.
// NULL means to compute every entry. Reuse lighting only when the normal
// alone determines it.
static inline const uint8_t *shine_position_map(const ShineMesh *mesh,
                                                const ShineBlock *block)
{
    return block->position_line
        ? mesh->data + block->vertex_offset +
          (size_t)SHINE_MESH_LINE_BYTES * block->position_line
        : NULL;
}

static inline const uint8_t *shine_normal_map(const ShineMesh *mesh,
                                              const ShineBlock *block)
{
    return block->normal_line
        ? mesh->data + block->vertex_offset +
          (size_t)SHINE_MESH_LINE_BYTES * block->normal_line
        : NULL;
}

// Each strip starts with a byte count followed by that many local vertex
// indices. Advance by count + 1 until all strip_bytes have been consumed.
static inline const uint8_t *shine_strips(const ShineMesh *mesh,
                                          const ShineBlock *block)
{
    return mesh->data + block->strip_offset;
}

#ifdef __cplusplus
}
#endif
#endif
