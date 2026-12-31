#ifndef SHINE_MESH_H
#define SHINE_MESH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <shine/floats.h>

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

// Two vertices per cache line. A position or UV is origin + scale * its value,
// from ShineGrid. A normal is a unit vector times 127.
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

// Borrowed vertices and strips. The vertices may change between frames, but
// not the strips.
typedef struct {
    const ShineVertex *vertices;
    const uint8_t *strips;
    unsigned vertex_count, strip_bytes;
} ShineDynamicMesh;

// Each strip is a count byte, then that many index bytes. This checks them
// once. mesh borrows both arrays.
bool shine_dynamic_mesh_init(ShineDynamicMesh *mesh, const ShineVertex *vertices,
                             size_t count, const uint8_t *strips,
                             size_t strip_bytes);

// Offsets are bytes from the start of the file. position_line and normal_line
// count 32-byte lines from vertex_offset, and 0 means no map.
typedef struct {
    float low[3], high[3];
    uint32_t vertex_offset, strip_offset;
    uint16_t strip_bytes, vertex_count, material;
    uint8_t position_line, normal_line;
    // The normal cone: every face normal lies within spread of axis. plane_min
    // and plane_max are measured from the box center. A negative
    // spread_squared means no cone.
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
// four bytes (ideally 32), disjoint from mesh, and unchanged while mesh is in
// use. Drawing doesn't check it again.
// Failure leaves mesh untouched. Primitives without a material use one extra
// material, the last.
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

// map[i] is i, or an earlier vertex j with the same position (or normal) for
// which map[j] is j. Where map[i] is i, compute the result. Elsewhere reuse
// that of map[i]. NULL means to compute every vertex. Reuse lighting only
// where the normal alone decides it.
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

// block->strip_bytes of strips, as in shine_dynamic_mesh_init.
static inline const uint8_t *shine_strips(const ShineMesh *mesh,
                                          const ShineBlock *block)
{
    return mesh->data + block->strip_offset;
}

#ifdef __cplusplus
}
#endif
#endif
