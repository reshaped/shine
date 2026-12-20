// A missed tile can erase a shadow. Extra tiles cost work but preserve it.
// Sample the swept area independently of the bounds calculation.
#include <shine/pvr/tiles.h>
#include <assert.h>
#include <string.h>

static void bounds(const void *p, unsigned n, int l, int t, int r, int b)
{
    ShinePvrRect rect;
    assert(shine_pvr_tile_bounds(&rect, p, n));
    assert(rect.left == l && rect.top == t);
    assert(rect.right == r && rect.bottom == b);
}

static void diagonal(int mirror)
{
    ShinePvrSweep s = shine_pvr_empty_sweep();
    ShinePvrTiles hits, corners;
    shine_pvr_sweep_tiles(&s, &hits, &corners);
    for (int y = 0; y < 15; ++y)
        assert(!hits.rows[y] && !corners.rows[y]);

    // Two batches straddle the screen. Include either slope, all edges
    // and the area between the near and far ring of the extrusion.
    float points[4][4] = {
        {-43.125f, -62.875f}, {-39.25f, -87}, {545, 499.75f}, {560, 505},
    };
    if (mirror)
        for (int i = 0; i < 4; ++i)
            points[i][0] = 640 - points[i][0];
    assert(shine_pvr_extend_sweep(&s, points, 2));
    assert(shine_pvr_extend_sweep(&s, points + 2, 2));
    shine_pvr_sweep_tiles(&s, &hits, &corners);
    assert(corners.rows[0] & (1u << (mirror ? 2 : 17)));
    assert(corners.rows[14] & (1u << (mirror ? 19 : 0)));
    for (int y = 0; y < 15; ++y)
        assert(!(hits.rows[y] & corners.rows[y]));
    for (int a = 0; a <= 512; ++a) {
        for (int b = 0; b <= 64; ++b) {
            float u = a / 512.0f, v = b / 64.0f;
            float p[2];
            for (int i = 0; i < 2; ++i) {
                float near = points[0][i] * (1 - v) + points[1][i] * v;
                float far = points[2][i] * (1 - v) + points[3][i] * v;
                p[i] = near * (1 - u) + far * u;
            }
            if (p[0] >= 0 && p[0] < 640 && p[1] >= 0 && p[1] < 480)
                assert(hits.rows[(int)p[1] >> 5] & (1u << ((int)p[0] >> 5)));
        }
    }
}

int main(void)
{
    diagonal(0);
    diagonal(1);
    const float points[][4] = {
        {35, 67, 32768, -32768}, {61, 125, -32768, 32768},
        {34.75f, 66.5f, 0, 0}, {160, 256, 0, 0},
    };
    bounds(points, 1, 1, 2, 1, 2);
    bounds(points, 2, 1, 2, 2, 4);
    bounds(points, 3, 0, 1, 2, 4);
    bounds(points, 4, 0, 1, 5, 8);

    const float offscreen[][4] = {
        {-32767.5f, -640, 0, 0}, {32767.5f, 481, 0, 0},
    };
    bounds(offscreen, 1, 0, 0, 0, 0);
    bounds(offscreen + 1, 1, 19, 14, 19, 14);
    bounds(offscreen, 2, 0, 0, 19, 14);
    ShinePvrSweep s = shine_pvr_empty_sweep();
    assert(!shine_pvr_extend_sweep(NULL, points, 1));
    assert(!shine_pvr_extend_sweep(&s, NULL, 1));
    assert(!shine_pvr_extend_sweep(&s, points, 0));
    assert(!shine_pvr_extend_sweep(&s, (const char *)points + 1, 1));
    assert(shine_pvr_extend_sweep(&s, offscreen, 2));

    ShinePvrRect rect;
    assert(!shine_pvr_tile_bounds(NULL, points, 1));
    assert(!shine_pvr_tile_bounds(&rect, NULL, 1));
    assert(!shine_pvr_tile_bounds(&rect, points, 0));
    assert(!shine_pvr_tile_bounds(&rect, (const char *)points + 1, 1));

    // An earlier negative has already clamped the minima to zero.
    static const uint32_t invalid[] = {
        0x47000000, 0xc7000000, 0x7f800000, 0xff800000, 0x7fc00123, 0xffc00123,
    };
    for (unsigned i = 0; i < sizeof invalid / sizeof invalid[0]; ++i) {
        for (int axis = 0; axis < 2; ++axis) {
            float p[3][4] = {{-1, -1}, {13, 27}, {8, 15}};
            memcpy(&p[1][axis], &invalid[i], 4);
            assert(!shine_pvr_tile_bounds(&rect, p, 3));
            assert(!shine_pvr_extend_sweep(&s, p, 3));
        }
    }
}
