// A missed tile can erase a shadow. An extra one costs work but preserves it.
#include <shine/pvr/tiles.h>
#include <shine/pvr/receiver.h>
#include <assert.h>
#include <stdlib.h>
#include <string.h>

// Test each tile of the grid on its own against the padded box.
static void expect_cover(float left, float top, float right, float bottom)
{
    ShinePvrTiles tiles, expected;
    for (int y = 0; y < 18; ++y) {
        expected.rows[y] = tiles.rows[y] = 1u << y;
        for (int x = 0; x < 32; ++x) {
            if (32 * x <= (int)right + 2 && 32 * x + 31 >= (int)left - 2 &&
                32 * y <= (int)bottom + 2 && 32 * y + 31 >= (int)top - 2)
                expected.rows[y] |= 1u << x;
        }
    }
    assert(shine_pvr_cover(&tiles, left, top, right, bottom));
    assert(!memcmp(&tiles, &expected, sizeof tiles));
}

static float between(float low, float high)
{
    return low + (high - low) * ((float)rand() / (float)RAND_MAX);
}

static void one_receiver(void)
{
    // The box is 16 pixels wide and high. It lies above the center of the
    // picture if Y points up, and as far below it if not.
    const ShineReceiver box = {shz_vec3_init(1.25f, 1.75f, 4), shz_vec3_init(1.75f, 2.25f, 4)};
    ShineProjection view = {128, -128, 320, 240};
    ShinePvrTiles tiles = {{0}}, expected = {{0}};
    assert(shine_pvr_receiver_cover(&tiles, &view, box));
    expected.rows[5] = 1u << 11;
    assert(!memcmp(&tiles, &expected, sizeof tiles));
    view.scale_y = 128;
    assert(shine_pvr_receiver_cover(&tiles, &view, box));
    expected.rows[9] = 1u << 11;
    assert(!memcmp(&tiles, &expected, sizeof tiles));

    // A box or a view that can't be used leaves the mask alone. These boxes are
    // too near, too deep, too far, inverted in x, y and z, and too tall.
    const ShineReceiver refused[] = {
        {shz_vec3_init(-1, -1, 2), shz_vec3_init(1, 1, 3)},
        {shz_vec3_init(-1, -1, 4), shz_vec3_init(1, 1, 8.01f)},
        {shz_vec3_init(-1, -1, 600), shz_vec3_init(1, 1, 1025)},
        {shz_vec3_init(0.01f, -1, 4), shz_vec3_init(0, 1, 4)},
        {shz_vec3_init(-1, 0.01f, 4), shz_vec3_init(1, 0, 4)},
        {shz_vec3_init(-1, -1, 5), shz_vec3_init(1, 1, 4)},
        {shz_vec3_init(-1, -1, 4), shz_vec3_init(1, 1e10f, 4)},
    };
    for (int i = 0; i < 14; ++i) {
        view.scale_y = i & 1 ? 128 : -128;
        assert(!shine_pvr_receiver_cover(&tiles, &view, refused[i / 2]));
    }
    view.scale_y = 0;
    assert(!shine_pvr_receiver_cover(&tiles, &view, box));
    view = (ShineProjection){0, 128, 320, 240};
    assert(!shine_pvr_receiver_cover(&tiles, &view, box));
    assert(!memcmp(&tiles, &expected, sizeof tiles));
}

static void random_receivers(void)
{
    for (int n = 0; n < 20000; ++n) {
        const float z = between(2.01f, 500);
        const shz_vec3_t low = shz_vec3_init(between(-z, z), between(-z, z), z);
        const shz_vec3_t high = shz_vec3_init(low.x + between(0, z), low.y + between(0, z),
                                              between(z, 2 * z));
        ShineProjection view = {500, 450, 320, 240};
        ShinePvrTiles down = {{0}}, up = {{0}};
        assert(shine_pvr_receiver_cover(&down, &view, (ShineReceiver){low, high}));
        for (int i = 0; i < 8; ++i) {
            const float inv_z = 1 / (i & 4 ? high.z : low.z);
            const float x = view.cx + view.scale_x * inv_z * (i & 1 ? high.x : low.x);
            const float y = view.cy + view.scale_y * inv_z * (i & 2 ? high.y : low.y);
            if (x >= 0 && x < 1024 && y >= 0 && y < 576)
                assert(down.rows[(int)y / 32] >> ((int)x / 32) & 1);
        }

        // With Y up, the box's mirror image covers the same tiles.
        view.scale_y = -view.scale_y;
        assert(shine_pvr_receiver_cover(&up, &view, (ShineReceiver){
            shz_vec3_init(low.x, -high.y, low.z), shz_vec3_init(high.x, -low.y, high.z)}));
        assert(!memcmp(&up, &down, sizeof up));
    }
}

int main(void)
{
    one_receiver();
    random_receivers();

    ShinePvrTiles tiles = {{0}};
    assert(shine_pvr_cover(&tiles, 1022, 574, 1022, 574));
    assert(tiles.rows[17] == 0x80000000u && !tiles.rows[16]);
    assert(shine_pvr_cover(&tiles, 0, 40, 1023, 50));
    assert(tiles.rows[1] == 0xffffffffu && !tiles.rows[0] && !tiles.rows[2]);

    for (int i = 0; i < 200000; ++i) {
        float left = between(-100, 1100), top = between(-100, 650);
        float size = i & 1 ? 40 : 1200;
        expect_cover(left, top, left + between(0, size), top + between(0, size));
    }
    expect_cover(-0x1.fffffep29f, -0x1.fffffep29f, 0x1.fffffep29f, 0x1.fffffep29f);

    // A box that can't be used leaves the mask alone.
    static const uint32_t invalid[] = {
        0x4e800000u, 0xce800000u, 0x7f800000u, 0xff800000u, 0x7fc00000u,
    };
    const ShinePvrTiles before = tiles;
    for (int i = 0; i < 5; ++i) {
        for (int edge = 0; edge < 4; ++edge) {
            float box[4] = {10, 10, 20, 20};
            memcpy(&box[edge], &invalid[i], 4);
            assert(!shine_pvr_cover(&tiles, box[0], box[1], box[2], box[3]));
        }
    }
    assert(!shine_pvr_cover(&tiles, 20, 10, 19, 20));
    assert(!shine_pvr_cover(&tiles, 10, 20, 20, 19));
    assert(!shine_pvr_cover(NULL, 10, 10, 20, 20));
    assert(!memcmp(&tiles, &before, sizeof tiles));
}
