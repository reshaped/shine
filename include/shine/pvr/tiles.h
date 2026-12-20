#ifndef SHINE_PVR_TILES_H
#define SHINE_PVR_TILES_H

#include <limits.h>
#include <stdbool.h>
#include <stdint.h>

// Fixed 640x480 32x32-pixel PowerVR2 tile grid helpers.
// Requires 32-bit binary32 floats matching native uint32_t byte order.
#ifdef __cplusplus
static_assert(sizeof(float) == sizeof(uint32_t) && INT_MAX >= 0x40000000,
              "tiles.h requires binary32 floats and >= 32-bit int");
#else
_Static_assert(sizeof(float) == sizeof(uint32_t) && INT_MAX >= 0x40000000,
               "tiles.h requires binary32 floats and >= 32-bit int");
#endif

// A diagonal sweep bounds X+Y and X-Y. Its margin includes the padding
// on both axes plus two pixels for rounding.
enum {
    SHINE_PVR_TILE_SHIFT       = 5,
    SHINE_PVR_TILE_SIZE        = 1 << SHINE_PVR_TILE_SHIFT,
    SHINE_PVR_TARGET_W         = 640,
    SHINE_PVR_TARGET_H         = 480,
    SHINE_PVR_TILES_X          = SHINE_PVR_TARGET_W / SHINE_PVR_TILE_SIZE,
    SHINE_PVR_TILES_Y          = SHINE_PVR_TARGET_H / SHINE_PVR_TILE_SIZE,
    SHINE_PVR_LAST_TILE_X      = SHINE_PVR_TILES_X - 1,
    SHINE_PVR_LAST_TILE_Y      = SHINE_PVR_TILES_Y - 1,
    SHINE_PVR_SWEEP_PAD        = 3,
    SHINE_PVR_SWEEP_DIAG_PAD   = 2 * SHINE_PVR_SWEEP_PAD + 2,
    SHINE_PVR_COVER_PAD        = 2,
    SHINE_PVR_POINT_STRIDE     = 16,
    SHINE_PVR_POINT_ALIGN      = 4,
    SHINE_PVR_SWEEP_COORD_MAX  = 32768,
    SHINE_PVR_SWEEP_DIAG_MAX   = 2 * SHINE_PVR_SWEEP_COORD_MAX
};

#define SHINE_PVR_F32_ABS_MASK     0x7fffffffu
#define SHINE_PVR_F32_SIGN_BIT     0x80000000u
#define SHINE_PVR_SWEEP_LIMIT_BITS 0x47000000u // |x| < 32768.0f
#define SHINE_PVR_COVER_LIMIT_BITS 0x4e800000u // |x| < 2^30

// One bit per 32x32 tile on a 640x480 target; bit 0 of rows[0] is top-left.
typedef struct {
    unsigned rows[SHINE_PVR_TILES_Y];
} ShinePvrTiles;

// Inclusive tile indices on the 20 x 15 grid.
typedef struct {
    int left, top, right, bottom;
} ShinePvrRect;

// Screen-space bounds of a group of extrusions. The two diagonal axes
// separate the empty corners of long sloping shadows from their sides.
typedef struct {
    int left, top, right, bottom;
    int min_sum, max_sum, min_diff, max_diff;
} ShinePvrSweep;

static inline ShinePvrSweep shine_pvr_empty_sweep(void)
{
    ShinePvrSweep s = {
        SHINE_PVR_SWEEP_COORD_MAX, SHINE_PVR_SWEEP_COORD_MAX,
        -SHINE_PVR_SWEEP_COORD_MAX, -SHINE_PVR_SWEEP_COORD_MAX,
        SHINE_PVR_SWEEP_DIAG_MAX, -SHINE_PVR_SWEEP_DIAG_MAX,
        SHINE_PVR_SWEEP_DIAG_MAX, -SHINE_PVR_SWEEP_DIAG_MAX
    };
    return s;
}

// Accumulate count 16-byte aligned records (float X/Y at offsets 0/4).
// Seed *out from shine_pvr_empty_sweep() or a prior sweep.
// Rejects null, zero, misaligned input, or |XY| >= 32768 without mutating *out.
static inline bool shine_pvr_extend_sweep(ShinePvrSweep *out, const void *points,
                                          unsigned count)
{
    if (!out || !points || !count || ((uintptr_t)points & (SHINE_PVR_POINT_ALIGN - 1)))
        return false;
    ShinePvrSweep s = *out;
    const uint8_t *p = (const uint8_t *)__builtin_assume_aligned(points, SHINE_PVR_POINT_ALIGN);
    do {
        uint32_t bits[2];
        float xy[2];
        __builtin_memcpy(bits, p, sizeof bits);
        if ((bits[0] & SHINE_PVR_F32_ABS_MASK) >= SHINE_PVR_SWEEP_LIMIT_BITS ||
            (bits[1] & SHINE_PVR_F32_ABS_MASK) >= SHINE_PVR_SWEEP_LIMIT_BITS)
            return false;
        __builtin_memcpy(xy, bits, sizeof xy);
        int x = (int)xy[0], y = (int)xy[1];
        if (x < s.left)
            s.left = x;
        if (x > s.right)
            s.right = x;
        if (y < s.top)
            s.top = y;
        if (y > s.bottom)
            s.bottom = y;
        if (x + y < s.min_sum)
            s.min_sum = x + y;
        if (x + y > s.max_sum)
            s.max_sum = x + y;
        if (x - y < s.min_diff)
            s.min_diff = x - y;
        if (x - y > s.max_diff)
            s.max_diff = x - y;
        p += SHINE_PVR_POINT_STRIDE;
    } while (--count);
    *out = s;
    return true;
}

// Overwrite two distinct non-null masks with the clipped padded tile rectangle,
// split into hits and empty corners. Wholly clipped sweeps write empty masks.
static inline void shine_pvr_sweep_tiles(const ShinePvrSweep *s,
                                         ShinePvrTiles *hits, ShinePvrTiles *corners)
{
    int l = s->left - SHINE_PVR_SWEEP_PAD, r = s->right + SHINE_PVR_SWEEP_PAD;
    if (l < 0)
        l = 0;
    if (r > SHINE_PVR_TARGET_W - 1)
        r = SHINE_PVR_TARGET_W - 1;
    unsigned span = l <= r
        ? (2u << (r >> SHINE_PVR_TILE_SHIFT)) - (1u << (l >> SHINE_PVR_TILE_SHIFT))
        : 0u;
    for (int y = 0; y < SHINE_PVR_TILES_Y; ++y) {
        int top = y * SHINE_PVR_TILE_SIZE, bottom = top + SHINE_PVR_TILE_SIZE;
        unsigned row = top <= s->bottom + SHINE_PVR_SWEEP_PAD &&
                       bottom > s->top - SHINE_PVR_SWEEP_PAD ? span : 0u;
        unsigned bits = 0u;
        if (row) {
            int a = s->min_sum - SHINE_PVR_SWEEP_DIAG_PAD - bottom;
            int b = s->max_sum + SHINE_PVR_SWEEP_DIAG_PAD - top;
            if (a < s->min_diff - SHINE_PVR_SWEEP_DIAG_PAD + top)
                a = s->min_diff - SHINE_PVR_SWEEP_DIAG_PAD + top;
            if (b > s->max_diff + SHINE_PVR_SWEEP_DIAG_PAD + bottom)
                b = s->max_diff + SHINE_PVR_SWEEP_DIAG_PAD + bottom;
            if (a < l)
                a = l;
            if (b > r)
                b = r;
            if (a <= b)
                bits = (2u << (b >> SHINE_PVR_TILE_SHIFT)) -
                       (1u << (a >> SHINE_PVR_TILE_SHIFT));
        }
        hits->rows[y] = bits;
        corners->rows[y] = row ^ bits;
    }
}

// Overwrite *out with the padded tile rect for count 16-byte aligned records
// (|X|, |Y| < 32768). Off-screen bounds saturate to the nearest edge.
// Returns false without modifying *out on invalid input.
static inline bool shine_pvr_tile_bounds(ShinePvrRect *out, const void *points,
                                         unsigned count)
{
    if (!out || !points || !count || ((uintptr_t)points & (SHINE_PVR_POINT_ALIGN - 1)))
        return false;

    // Nonnegative floats sort by their bits. Keeping the minima at or
    // above zero sends every negative through the -32768 check. A positive
    // outlier will be a maximum. These tests also catch both signs of NaN.
    const uint32_t neg_limit = SHINE_PVR_F32_SIGN_BIT | SHINE_PVR_SWEEP_LIMIT_BITS;
    int32_t left = INT32_MAX, top = INT32_MAX, right = 0, bottom = 0;
    const uint8_t *p = (const uint8_t *)__builtin_assume_aligned(points, SHINE_PVR_POINT_ALIGN);
    do {
        int32_t xy[2];
        __builtin_memcpy(xy, p, sizeof xy);
        int32_t x = xy[0], y = xy[1];
        if (__builtin_expect(x < left, 0)) {
            if ((uint32_t)x >= neg_limit)
                return false;
            left = x < 0 ? 0 : x;
        }
        if (__builtin_expect(y < top, 0)) {
            if ((uint32_t)y >= neg_limit)
                return false;
            top = y < 0 ? 0 : y;
        }
        if (x > right)
            right = x;
        if (y > bottom)
            bottom = y;
        p += SHINE_PVR_POINT_STRIDE;
    } while (--count);
    if (right >= (int32_t)SHINE_PVR_SWEEP_LIMIT_BITS ||
        bottom >= (int32_t)SHINE_PVR_SWEEP_LIMIT_BITS)
        return false;

    int32_t bits[4] = {left, top, right, bottom};
    float v[4];
    __builtin_memcpy(v, bits, sizeof v);
    int l = (int)v[0] - SHINE_PVR_SWEEP_PAD, t = (int)v[1] - SHINE_PVR_SWEEP_PAD;
    int r = (int)v[2] + SHINE_PVR_SWEEP_PAD, b = (int)v[3] + SHINE_PVR_SWEEP_PAD;
    out->left = l < 0 ? 0 : l >= SHINE_PVR_TARGET_W ? SHINE_PVR_LAST_TILE_X
                                                    : l >> SHINE_PVR_TILE_SHIFT;
    out->top = t < 0 ? 0 : t >= SHINE_PVR_TARGET_H ? SHINE_PVR_LAST_TILE_Y
                                                   : t >> SHINE_PVR_TILE_SHIFT;
    out->right = r >= SHINE_PVR_TARGET_W ? SHINE_PVR_LAST_TILE_X
                                         : r >> SHINE_PVR_TILE_SHIFT;
    out->bottom = b >= SHINE_PVR_TARGET_H ? SHINE_PVR_LAST_TILE_Y
                                          : b >> SHINE_PVR_TILE_SHIFT;
    return true;
}

// True for finite coordinates with |x| < 2^30 (safe for cover int casts).
static inline bool shine_pvr_tile_coordinate(float x)
{
    uint32_t bits;
    __builtin_memcpy(&bits, &x, sizeof bits);
    return (bits & SHINE_PVR_F32_ABS_MASK) < SHINE_PVR_COVER_LIMIT_BITS;
}

// OR clipped covered tiles into initialized non-null *tiles. Truncates coords
// toward zero before expanding by 2 px. Returns false without mutation on
// invalid or inverted bounds; true even if clipped off screen.
static inline bool shine_pvr_cover(ShinePvrTiles *tiles,
                                   float left, float top, float right, float bottom)
{
    if (!tiles || !shine_pvr_tile_coordinate(left) || !shine_pvr_tile_coordinate(top) ||
        !shine_pvr_tile_coordinate(right) || !shine_pvr_tile_coordinate(bottom) ||
        left > right || top > bottom)
        return false;

    int l = (int)left - SHINE_PVR_COVER_PAD, r = (int)right + SHINE_PVR_COVER_PAD;
    int t = (int)top - SHINE_PVR_COVER_PAD, b = (int)bottom + SHINE_PVR_COVER_PAD;
    if (r < 0 || b < 0 || l >= SHINE_PVR_TARGET_W || t >= SHINE_PVR_TARGET_H)
        return true;
    unsigned x0 = l < 0 ? 0u : (unsigned)l >> SHINE_PVR_TILE_SHIFT;
    unsigned x1 = r >= SHINE_PVR_TARGET_W ? (unsigned)SHINE_PVR_LAST_TILE_X
                                          : (unsigned)r >> SHINE_PVR_TILE_SHIFT;
    unsigned y0 = t < 0 ? 0u : (unsigned)t >> SHINE_PVR_TILE_SHIFT;
    unsigned y1 = b >= SHINE_PVR_TARGET_H ? (unsigned)SHINE_PVR_LAST_TILE_Y
                                          : (unsigned)b >> SHINE_PVR_TILE_SHIFT;
    unsigned bits = (2u << x1) - (1u << x0);
    for (unsigned y = y0; y <= y1; ++y)
        tiles->rows[y] |= bits;
    return true;
}

#endif
