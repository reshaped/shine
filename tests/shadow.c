// A modifier volume reaches the Tile Accelerator whole or not at all.
#include <shine/pvr.h>
#include <assert.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

enum { ROOM = 2048, BODY = 0x81000000u, LAST = 0x81000040u, LAST_ISP = 1u << 29 };

static _Alignas(32) uint32_t packets[8 * ROOM];
static ShineView view;

static size_t emit(const ShineShadow *shadow)
{
    ShineWriter writer = shine_writer_ram(packets, ROOM);
    ShinePvr pvr;
    assert(shine_pvr_begin(&pvr, &view, &writer));
    shine_emit_shadow(&pvr, shadow);
    assert(!pvr.stats.rejected);
    return ROOM - writer.max_packets;
}

static bool is_face(const uint32_t *packet, const ShineShadow *shadow, size_t i)
{
    bool same = packet[0] == SHINE_PVR_EOL;
    for (int j = 0; j < 3; ++j)
        same &= !memcmp(packet + 1 + 3 * j, &shadow->points[shadow->indices[3 * i + j]], 12);
    return same;
}

// Each face takes two packets. The last one follows a header of its own, and
// the others share one.
static void expect_volume(const ShineShadow *shadow, size_t last)
{
    size_t count = shadow->triangle_count;
    assert(emit(shadow) == 2 * count + (count > 1 ? 2 : 1));
    const uint32_t *p = packets;
    if (count > 1) {
        assert(*p == BODY);
        p += 8;
    }
    for (size_t i = 0; i < count; ++i) {
        if (i == last)
            continue;
        assert(is_face(p, shadow, i));
        p += 16;
    }
    assert(p[0] == LAST && p[1] == LAST_ISP);
    assert(is_face(p + 8, shadow, last));
}

// Two closed shells, each 20 pixels wide and high.
static const uint16_t shells[] = {
    0, 2, 1, 0, 1, 3, 1, 2, 3, 2, 0, 3, 4, 6, 5, 4, 5, 7, 5, 6, 7, 6, 4, 7,
};

static void shell(ShineShadowPoint p[4], float x, float y)
{
    p[0] = (ShineShadowPoint){x, y, 0.5f};
    p[1] = (ShineShadowPoint){x + 20, y, 0.5f};
    p[2] = (ShineShadowPoint){x, y + 20, 0.5f};
    p[3] = (ShineShadowPoint){x + 20, y + 20, 0.25f};
}

static void edges(void)
{
    // A face counts as on the picture up to two pixels past an edge.
    const float w = view.width, h = view.height;
    const float inside[][2] = {{-22, 100}, {w + 1.5f, 100}, {100, -22}, {100, h + 1.5f}};
    const float outside[][2] = {{-22.5f, 100}, {w + 2, 100}, {100, -22.5f}, {100, h + 2}};
    ShineShadowPoint p[8];
    ShineShadow one = {p, shells, 4, NULL};
    for (int i = 0; i < 4; ++i) {
        shell(p, inside[i][0], inside[i][1]);
        expect_volume(&one, 3);
        shell(p, outside[i][0], outside[i][1]);
        assert(emit(&one) == 0);

        // The bounds of the pair reach the picture, but neither shell does.
        ShineShadow two = {p, shells, 8, NULL};
        shell(p + 4, outside[(i + 2) % 4][0], outside[(i + 2) % 4][1]);
        assert(emit(&two) == 0);

        // A shell off the picture can't end the volume or find a receiver.
        // Only the tile under the first shell holds none.
        shell(p, 100, 100);
        shell(p + 4, outside[i][0], outside[i][1]);
        expect_volume(&two, 3);
        ShinePvrTiles tiles;
        memset(&tiles, 0xff, sizeof tiles);
        tiles.rows[3] ^= 1u << 3;
        two.receivers = &tiles;
        assert(emit(&two) == 0);
    }
}

static void corners(void)
{
    const int w = (int)view.width, h = (int)view.height;
    for (int i = 0; i < 4; ++i) {
        ShineShadowPoint p[4];
        ShinePvrTiles tiles = {{0}};
        ShineShadow s = {p, shells, 4, &tiles};
        shell(p, i & 1 ? w - 2 : -20, i & 2 ? h - 2 : -20);
        int column = i & 1 ? (w - 1) / 32 : 0, row = i & 2 ? (h - 1) / 32 : 0;
        if (column >= 32 || row >= 18) {
            // The mask has no bit for this corner, so it can't drop the volume.
            expect_volume(&s, 3);
            continue;
        }
        assert(emit(&s) == 0);
        tiles.rows[row] = 1u << column;
        expect_volume(&s, 3);
        memset(&tiles, 0xff, sizeof tiles);
        tiles.rows[row] ^= 1u << column;
        assert(emit(&s) == 0);
    }
}

static void last_face(void)
{
    // Face 0 is the larger, but face 1 covers more tiles of the picture.
    static const uint16_t indices[] = {0, 1, 2, 3, 4, 5};
    ShineShadowPoint p[6] = {
        {60, -900, 1}, {60, 60, 1}, {-900, 60, 1}, {10, 10, 1}, {20, 10, 1}, {10, 400, 1},
    };
    ShineShadow s = {p, indices, 2, NULL};
    expect_volume(&s, 1);
    for (int i = 0; i < 6; ++i)
        p[i] = (ShineShadowPoint){view.width - p[i].x, view.height - p[i].y, 1};
    expect_volume(&s, 1);

    // A face that isn't finite goes with the rest, but can't end the volume.
    static const uint32_t invalid[] = {0x7fc00000u, 0x7f800000u, 0xff800000u};
    for (int i = 0; i < 3; ++i) {
        for (int point = 3; point < 6; ++point) {
            for (int axis = 0; axis < 2; ++axis) {
                ShineShadowPoint q[6];
                memcpy(q, p, sizeof q);
                memcpy(axis ? &q[point].y : &q[point].x, &invalid[i], 4);
                s = (ShineShadow){q, indices, 2, NULL};
                expect_volume(&s, 0);
                s = (ShineShadow){q, indices + 3, 1, NULL};
                assert(emit(&s) == 0);
            }
        }
    }

    // A face's points may lie far away.
    const ShineShadowPoint distant[] = {{-1e10f, -10, 1}, {1e10f, -10, 1}, {320, 1e10f, 1}};
    s = (ShineShadow){distant, indices, 1, NULL};
    expect_volume(&s, 0);
}

// This count's packets number 2^32 or 2^64, which wraps to none.
static void count_too_large(void)
{
    ShineShadowPoint p[4];
    shell(p, 100, 100);
    ShineShadow s = {p, shells, SIZE_MAX / 2, NULL};
    ShineWriter writer = shine_writer_ram(packets, 0);
    ShinePvr pvr;
    assert(shine_pvr_begin(&pvr, &view, &writer));
    shine_emit_shadow(&pvr, &s);
    assert(pvr.stats.rejected == 1 && writer.max_packets == 0);
}

static void place(ShineShadowPoint p[3], float x, float y)
{
    p[0] = (ShineShadowPoint){x, y, 1};
    p[1] = (ShineShadowPoint){x + 10, y, 1};
    p[2] = (ShineShadowPoint){x, y + 10, 1};
}

static void lone_face(void)
{
    enum { MOST = 1000 };
    static const short counts[] = {1, 2, 7, 8, 9, 16, MOST};
    static ShineShadowPoint p[3 * MOST];
    static uint16_t indices[3 * MOST];
    for (int i = 0; i < 3 * MOST; ++i)
        indices[i] = (uint16_t)i;
    for (int i = 0; i < MOST; ++i)
        place(p + 3 * i, -100 - i, 100);
    ShinePvrTiles tiles = {{0}};
    tiles.rows[3] = 1u << 3;
    for (int c = 0; c < 7; ++c) {
        for (int i = 0; i < counts[c]; ++i) {
            // The only face on the picture ends the volume, wherever it is listed.
            ShineShadow s = {p, indices, (size_t)counts[c], NULL};
            place(p + 3 * i, 100, 100);
            expect_volume(&s, i);

            // A receiver under any one face keeps the volume.
            if (i) {
                place(p, 200, 200);
                s.receivers = &tiles;
                expect_volume(&s, i);
                place(p, -100, 100);
            }
            place(p + 3 * i, -100 - i, 100);
        }
    }
}

// Count the picture's tiles under the padded bounds of a run of faces.
static int count_tiles(const ShineShadow *shadow, size_t face, size_t count)
{
    float left = 1e9f, top = 1e9f, right = -1e9f, bottom = -1e9f;
    for (size_t i = 3 * face; i < 3 * (face + count); ++i) {
        const ShineShadowPoint *p = &shadow->points[shadow->indices[i]];
        left = fminf(left, p->x - 2);
        top = fminf(top, p->y - 2);
        right = fmaxf(right, p->x + 2);
        bottom = fmaxf(bottom, p->y + 2);
    }
    if (right < 0 || bottom < 0 || left >= view.width || top >= view.height)
        return 0;
    int columns = (int)fminf(right, view.width - 1) / 32 - (int)fmaxf(left, 0) / 32 + 1;
    int rows = (int)fminf(bottom, view.height - 1) / 32 - (int)fmaxf(top, 0) / 32 + 1;
    return columns * rows;
}

static float between(float low, float high)
{
    return low + (high - low) * ((float)rand() / (float)RAND_MAX);
}

static void drums(void)
{
    enum { SIDES = 8, FACES = 4 * SIDES, BASE = 2 * SIDES, TOP };
    double visits = 0, fewest = 0;
    for (int n = 0; n < 4000; ++n) {
        ShineShadowPoint p[TOP + 1];
        uint16_t indices[3 * FACES];
        const float x = between(-200, view.width + 200), y = between(-100, view.height + 100);
        const float size = between(5, 65);
        const float lean_x = size * between(-6, 6), lean_y = size * between(-3, 3);
        for (int i = 0; i < SIDES; ++i) {
            const float angle = (float)i * 6.2831853f / SIDES;
            const float rim_x = x + size * sinf(angle), rim_y = y + 0.4f * size * cosf(angle);
            p[i] = (ShineShadowPoint){rim_x, rim_y, 1};
            p[SIDES + i] = (ShineShadowPoint){rim_x + lean_x, rim_y + lean_y, 1};

            const uint16_t a = (uint16_t)i, b = (uint16_t)((i + 1) % SIDES);
            const uint16_t wedge[4][3] = {
                {BASE, b, a}, {TOP, SIDES + a, SIDES + b},
                {a, b, SIDES + b}, {a, SIDES + b, SIDES + a},
            };
            // Every other drum lists the sides of a wedge before its caps.
            for (int j = 0; j < 4; ++j)
                memcpy(indices + 12 * i + 3 * (n & 1 ? j ^ 2 : j), wedge[j], sizeof wedge[j]);
        }
        p[BASE] = (ShineShadowPoint){x, y, 1};
        p[TOP] = (ShineShadowPoint){x + lean_x, y + lean_y, 1};

        const ShineShadow s = {p, indices, FACES, NULL};
        int most = 0, sum = 0;
        for (size_t i = 0; i < FACES; ++i) {
            int tiles = count_tiles(&s, i, 1);
            most = tiles > most ? tiles : most;
            sum += tiles;
        }
        if (!most) {
            assert(emit(&s) == 0);
            continue;
        }
        size_t last = 0;
        emit(&s);
        while (last < FACES - 1 && is_face(packets + 8 + 16 * last, &s, last))
            ++last;
        expect_volume(&s, last);

        // Estimate the visits. The last face takes every tile of the volume, and
        // each other face only its own.
        int whole = count_tiles(&s, 0, FACES), tiles = count_tiles(&s, last, 1);
        assert(tiles);
        visits += whole + sum - tiles;
        fewest += whole + sum - most;
    }
    assert(visits < 1.015 * fewest);
}

static void huge_viewport_no_overflow(void)
{
    ShineView saved = view;
    view = shine_view(shz_vec3_init(0, 0, 0), shz_vec3_init(0, 0, -1), 60, 1e10f, 1e10f);
    ShineShadowPoint pts[3] = {{10.0f, 10.0f, 1.0f}, {3e9f, 10.0f, 1.0f}, {10.0f, 3e9f, 1.0f}};
    uint16_t idx[3] = {0, 1, 2};
    ShinePvrTiles rec = {.rows = {1u}};
    ShineShadow s = {pts, idx, 1, &rec};
    expect_volume(&s, 0);
    view = saved;
}

int main(void)
{
    // The last picture is larger than the grid of ShinePvrTiles.
    static const short sizes[][2] = {
        {320, 240}, {640, 480}, {832, 480}, {640, 560}, {1024, 576}, {1280, 608},
    };
    for (int i = 0; i < 6; ++i) {
        view = shine_view(shz_vec3_init(0, 0, 0), shz_vec3_init(0, 0, -1), 60,
                          sizes[i][0], sizes[i][1]);
        edges();
        corners();
        last_face();
        count_too_large();
        lone_face();
        drums();
    }
    huge_viewport_no_overflow();
}
