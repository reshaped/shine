// Check shine_skin against values worked out by hand, and shine_skin_points
// bit for bit against shine_skin.
#include <shine/skin.h>
#include <assert.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

enum { BONES = 4, MAX_VERTICES = 1000, POINT_BYTES = SHINE_SKIN_POINT_FLOATS * sizeof(float) };

// Quarter turns about Z, each with its own move. Bones two apart turn a normal
// with no Z opposite ways.
static const shz_mat4x4_t pose[BONES] = {
    {.elem2D = {{ 1,  0, 0, 0}, { 0,  1, 0, 0}, {0, 0, 1, 0}, { 8, 0, 0, 1}}},
    {.elem2D = {{ 0,  1, 0, 0}, {-1,  0, 0, 0}, {0, 0, 1, 0}, { 0, 8, 0, 1}}},
    {.elem2D = {{-1,  0, 0, 0}, { 0, -1, 0, 0}, {0, 0, 1, 0}, { 0, 0, 8, 1}}},
    {.elem2D = {{ 0, -1, 0, 0}, { 1,  0, 0, 0}, {0, 0, 1, 0}, {-8, 0, 0, 1}}},
};

// Pose vertices, then their points alone, and expect the same bits from both.
static void skin_both(const ShineWeights *weights, size_t count,
                      const ShineVertex *bind, ShineVertex *out)
{
    static float points[MAX_VERTICES * SHINE_SKIN_POINT_FLOATS];
    static float posed[MAX_VERTICES * SHINE_SKIN_POINT_FLOATS + 1];
    const size_t floats = count * SHINE_SKIN_POINT_FLOATS;
    size_t bytes = shine_skin_size(weights, count);
    void *storage = malloc(bytes);
    const ShineSkin *skin = shine_skin_prepare(storage, bytes, weights, count, BONES);
    assert(skin);
    for (size_t i = 0; i < count; ++i)
        memcpy(points + i * SHINE_SKIN_POINT_FLOATS, &bind[i], POINT_BYTES);
    for (size_t i = 0; i <= floats; ++i)
        posed[i] = 1234;

    // A refused call writes nothing.
    assert(!shine_skin_points(skin, pose, BONES - 1, points, posed));
    assert(!shine_skin_points(skin, pose, BONES, posed, posed));
    for (size_t i = 0; i <= floats; ++i)
        assert(posed[i] == 1234);

    assert(shine_skin(skin, pose, BONES, bind, out));
    assert(shine_skin_points(skin, pose, BONES, points, posed));
    for (size_t i = 0; i < count; ++i) {
        assert(!memcmp(posed + i * SHINE_SKIN_POINT_FLOATS, &out[i], POINT_BYTES));
        assert(out[i].u == bind[i].u && out[i].v == bind[i].v && out[i].argb == bind[i].argb);
    }
    assert(posed[floats] == 1234);
    free(storage);
}

static void by_hand(void)
{
    enum { COUNT = 5 };
    const float diagonal = 0.70710678f; // X or Y of a unit normal between the axes
    static const ShineWeights weights[COUNT] = {
        {{2}, {9}},
        {{0, 1}, {1, 1}},
        {{3, 0, 1}, {1, 1, 2}},
        {{2, 0}, {5, 5}},             // cancels, so bone 2's normal stays
        {{0, 1, 2, 3}, {1, 1, 1, 1}}, // cancels, so bone 3's normal stays
    };
    const float want[COUNT][SHINE_SKIN_POINT_FLOATS] = {
        {-1, -2, 11, 0, -1, 0},
        {3.5f, 5.5f, 3, 0, 0, 1},
        {-0.25f, 4.75f, 3, -diagonal, diagonal, 0},
        {4, 0, 7, 0, -1, 0},
        {0, 2, 5, 1, 0, 0},
    };
    ShineVertex bind[COUNT], out[COUNT];
    for (int i = 0; i < COUNT; ++i)
        bind[i] = (ShineVertex){1, 2, 3, 0, 1, 0, i, -i, 0xffffff00u + i};
    bind[1].ny = 0, bind[1].nz = 1; // no pose turns this normal
    skin_both(weights, COUNT, bind, out);
    for (int i = 0; i < COUNT; ++i) {
        const float got[] = {out[i].x, out[i].y, out[i].z, out[i].nx, out[i].ny, out[i].nz};
        for (int k = 0; k < SHINE_SKIN_POINT_FLOATS; ++k)
            assert(fabsf(got[k] - want[i][k]) < 1e-6f);
    }
}

static float number(void)
{
    return 2 * (float)rand() / (float)RAND_MAX - 1;
}

// One to four weights a vertex. They are small and the normals have no Z, so
// many normals cancel.
static void at_random(void)
{
    static ShineWeights weights[MAX_VERTICES];
    static ShineVertex bind[MAX_VERTICES], out[MAX_VERTICES];
    for (int i = 0; i < MAX_VERTICES; ++i) {
        for (int j = 0; j <= i % SHINE_MAX_WEIGHTS; ++j) {
            weights[i].bone[j] = (uint8_t)(rand() % BONES);
            weights[i].weight[j] = (uint8_t)(1 + rand() % 3);
        }
        float angle = 3.14159265f * number();
        bind[i] = (ShineVertex){number(), number(), number(), cosf(angle), sinf(angle), 0,
                                number(), number(), (uint32_t)rand()};
    }
    skin_both(weights, MAX_VERTICES, bind, out);
}

int main(void)
{
    by_hand();
    at_random();
    return 0;
}
