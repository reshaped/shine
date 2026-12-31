#ifndef SHINE_PVR_TILES_H
#define SHINE_PVR_TILES_H

#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <shine/floats.h>

#ifdef __cplusplus
static_assert(sizeof(float) == sizeof(uint32_t) && INT_MAX >= 0x40000000,
              "tiles.h requires binary32 floats and >= 32-bit int");
#else
_Static_assert(sizeof(float) == sizeof(uint32_t) && INT_MAX >= 0x40000000,
               "tiles.h requires binary32 floats and >= 32-bit int");
#endif

// PowerVR2 draws a picture in tiles of 32x32 pixels.
enum {
    SHINE_PVR_TILE_SHIFT = 5,
    SHINE_PVR_TILES_X    = 32,
    SHINE_PVR_TILES_Y    = 18,
    SHINE_PVR_COVER_PAD  = 2 // pixels on every side of a box
};

// One bit for each tile of a picture up to 1024x576 pixels. Bit 0 of rows[0]
// is the top left tile. Bits past the edge of a smaller picture are ignored.
typedef struct {
    uint32_t rows[SHINE_PVR_TILES_Y];
} ShinePvrTiles;

// True if |x| < 2^30, so that x and its padding fit an int. False for
// infinities and NaN.
static inline bool shine_pvr_tile_coordinate(float x)
{
    uint32_t bits;
    __builtin_memcpy(&bits, &x, sizeof bits);
    return (bits & 0x7fffffffu) < 0x4e800000u;
}

// Add the tiles under a padded box of pixels to *tiles. Clear *tiles before
// the first box. A box off the grid adds none and returns true. Return false
// and leave *tiles unchanged if the box is inverted or an edge fails
// shine_pvr_tile_coordinate.
static inline bool shine_pvr_cover(ShinePvrTiles *tiles,
                                   float left, float top, float right, float bottom)
{
    if (!tiles || !shine_pvr_tile_coordinate(left) || !shine_pvr_tile_coordinate(top) ||
        !shine_pvr_tile_coordinate(right) || !shine_pvr_tile_coordinate(bottom) ||
        left > right || top > bottom)
        return false;

    int x0 = ((int)left - SHINE_PVR_COVER_PAD) >> SHINE_PVR_TILE_SHIFT;
    int y0 = ((int)top - SHINE_PVR_COVER_PAD) >> SHINE_PVR_TILE_SHIFT;
    int x1 = ((int)right + SHINE_PVR_COVER_PAD) >> SHINE_PVR_TILE_SHIFT;
    int y1 = ((int)bottom + SHINE_PVR_COVER_PAD) >> SHINE_PVR_TILE_SHIFT;
    if (x1 < 0 || y1 < 0 || x0 >= SHINE_PVR_TILES_X || y0 >= SHINE_PVR_TILES_Y)
        return true;
    if (x0 < 0)
        x0 = 0;
    if (y0 < 0)
        y0 = 0;
    if (x1 >= SHINE_PVR_TILES_X)
        x1 = SHINE_PVR_TILES_X - 1;
    if (y1 >= SHINE_PVR_TILES_Y)
        y1 = SHINE_PVR_TILES_Y - 1;
    uint32_t columns = (2u << x1) - (1u << x0);
    for (int y = y0; y <= y1; ++y)
        tiles->rows[y] |= columns;
    return true;
}

#endif
