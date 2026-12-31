// Damage the grid of a one-triangle compact mesh. The library is built with
// -ffast-math, but must still refuse a grid that decodes to an infinity or NaN.
#include <shine/mesh.h>
#include <assert.h>
#include <float.h>
#include <string.h>

typedef struct {
    char magic[4];
    uint32_t size, blocks, materials, compact, reserved[3];
    ShineGrid grid;
    ShineBlock block;
    ShinePackedVertex vertices[4];
    uint8_t strips[32];
} File;

static bool opens(ShineGrid grid)
{
    File file = {
        .magic = {'S', 'H', 'N', '1'}, .size = sizeof file, .blocks = 1, .materials = 1, .compact = 1,
        .grid = grid,
        .block = {.high = {1, 1, 0}, .vertex_count = 3, .strip_bytes = 4, .spread_squared = -1,
                  .vertex_offset = offsetof(File, vertices),
                  .strip_offset = offsetof(File, strips)},
        .vertices = {{.x = 0}, {.x = 1}, {.y = 1}},
        .strips = {3, 0, 1, 2},
    };
    ShineMesh mesh;
    return shine_mesh_open(&mesh, &file, sizeof file);
}

int main(void)
{
    const ShineGrid good = {.scale = {1, 1, 1}, .uv_scale = {1, 1}};
    assert(opens(good));

    // Each value is finite alone, but the far ends of the axis overflow.
    ShineGrid grid = good;
    grid.scale[1] = FLT_MAX;
    assert(!opens(grid));
    grid = good;
    grid.origin[2] = FLT_MAX;
    grid.scale[2] = 0x1p104f;
    assert(!opens(grid));

    // The ten floats before the padding are origins and scales. Set each to NaN
    // and to both infinities.
    static const uint32_t bad[] = {0x7fc00000, 0x7f800000, 0xff800000};
    for (unsigned at = 0; at < offsetof(ShineGrid, reserved); at += sizeof *bad) {
        for (unsigned i = 0; i < 3; ++i) {
            grid = good;
            memcpy((char *)&grid + at, &bad[i], sizeof *bad);
            assert(!opens(grid));
        }
    }

    // Compact bounds outside INT16_MAX and float bounds whose span overflows fail.
    File bad_compact = {
        .magic = {'S', 'H', 'N', '1'}, .size = sizeof bad_compact, .blocks = 1,
        .materials = 1, .compact = 1, .grid = good,
        .block = {.high = {40000.0f, 1, 0}, .vertex_count = 3, .strip_bytes = 4,
                  .spread_squared = -1, .vertex_offset = offsetof(File, vertices),
                  .strip_offset = offsetof(File, strips)},
        .vertices = {{.x = 0}, {.x = 1}, {.y = 1}},
        .strips = {3, 0, 1, 2},
    };
    ShineMesh mesh;
    assert(!shine_mesh_open(&mesh, &bad_compact, sizeof bad_compact));

    typedef struct {
        char magic[4];
        uint32_t size, blocks, materials, compact, reserved[3];
        ShineBlock block;
        ShineVertex vertices[3];
        uint8_t strips[32];
    } FloatFile;
    FloatFile bad_float = {
        .magic = {'S', 'H', 'N', '1'}, .size = sizeof bad_float, .blocks = 1,
        .materials = 1, .compact = 0,
        .block = {.low = {-0x1.8p127f, 0, 0}, .high = {0x1.8p127f, 1, 0},
                  .vertex_count = 3, .strip_bytes = 4, .spread_squared = -1,
                  .vertex_offset = offsetof(FloatFile, vertices),
                  .strip_offset = offsetof(FloatFile, strips)},
        .vertices = {{.x = 0}, {.x = 1}, {.y = 1}},
        .strips = {3, 0, 1, 2},
    };
    assert(!shine_mesh_open(&mesh, &bad_float, sizeof bad_float));
}
