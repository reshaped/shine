// Draw strips that a baker laid out in the order the TA takes them.
// stream.S has the SH-4's loops. The C ones here say what those do, and assert
// what those don't check.
#include "stream_send.h"
#include <sh4zam/shz_scalar.h>
#include <sh4zam/shz_xmtrx.h>

_Static_assert(sizeof(ShineStreamCorner) == 12 && offsetof(ShineStreamCorner, x) == 4 &&
               offsetof(ShineStreamCorner, y) == 6 && offsetof(ShineStreamCorner, z) == 8 &&
               offsetof(ShineStreamCorner, shade) == 10, "a corner's layout");
_Static_assert(sizeof(ShineStreamPlane) == 16 && offsetof(ShineStreamPlane, d) == 12,
               "a plane's layout");

#ifdef __sh__
_Static_assert(sizeof(ShineStreamRun) == 8 && offsetof(ShineStreamRun, end) == 4,
               "a run's layout");
_Static_assert(sizeof(ShineStreamChunk) == 64 && offsetof(ShineStreamChunk, corners) == 32,
               "a chunk's header has a cache line, and all else has the next");

// List the clusters whose plane's product with the eye is above a number, and
// return the end of the list. Neighbors that both show share a run.
ShineStreamRun *shine_stream_clusters(const ShineStreamPlane *planes, unsigned clusters,
                                      const ShineStreamCorner *corners, ShineStreamRun *runs,
                                      float eye_x, float eye_y, float eye_z, float eye_w,
                                      float above);

// Write ambient + a + |a| for each normal, where a is its product with (x, y, z).
// The parts of a normal are read as 32-bit integers. Zero is always 0.
void shine_stream_light_doubled(const uint32_t *normals, float *shades, size_t count,
                                float x, float y, float z, float zero, float ambient);

void shine_stream_light(const uint32_t *normals, float *shades, size_t count,
                        shz_vec3_t light, float ambient)
{
    // A normal of length 1 is 2^31 long as integers. a + |a| is 2 * max(0, a).
    const float unit = 0x1p-31f, half = 0.5f;
    shine_stream_light_doubled(normals, shades, count, half * unit * light.x,
                               half * unit * light.y, half * unit * light.z, 0.0f, ambient);
}
#else
#include <assert.h>

static ShineStreamRun *shine_stream_clusters(const ShineStreamPlane *planes, unsigned clusters,
                                             const ShineStreamCorner *corners, ShineStreamRun *runs,
                                             float eye_x, float eye_y, float eye_z, float eye_w,
                                             float above)
{
    const ShineStreamCorner *open = NULL;
    assert(clusters && (uintptr_t)planes % 8 == 0);
    for (const ShineStreamPlane *p = planes, *end = planes + clusters; p < end; ++p) {
        bool shows = p->x * eye_x + p->y * eye_y + p->z * eye_z + p->d * eye_w > above;
        if (shows && !open)
            open = corners;
        if (!shows && open) {
            *runs++ = (ShineStreamRun){open, corners};
            open = NULL;
        }
        corners += shine_f32_bits(p->d) & 0xff;
    }
    if (open)
        *runs++ = (ShineStreamRun){open, corners};
    return runs;
}

void shine_stream_light(const uint32_t *normals, float *shades, size_t count,
                        shz_vec3_t light, float ambient)
{
    assert(count);
    for (; count; --count) {
        uint32_t n = *normals++;
        float x = (float)(int32_t)n, y = (float)(int32_t)(n << 10), z = (float)(int32_t)(n << 20);
        float lit = 0x1p-31f * (light.x * x + light.y * y + light.z * z);
        *shades++ = ambient + shz_fmaxf(lit, 0.0f);
    }
}

void *shine_stream_send(const ShineStreamRun *runs, void *sq, const void *shades)
{
    uint32_t *packet = sq;
    for (; runs->first; ++runs) {
        if (!runs->end) {
            const uint32_t *header = runs->first;
            assert((uintptr_t)header % 8 == 0);
            for (unsigned i = 0; i < 8; ++i)
                packet[i] = header[i];
            packet += 8;
            continue;
        }
        const ShineStreamCorner *c = runs->first, *end = runs->end;
        assert(end - c >= 2);
        for (; c < end; ++c, packet += 8) {
            shz_vec4_t p = shz_xmtrx_transform_vec4(shz_vec4_init(1.0f, c->x, c->y, c->z));
            float inverse_z = shz_inv_sqrtf_fsrra(p.w * p.w);
            // A shade below 0 sets bit 28, which ends a strip. This takes the
            // TA to ignore the 28 bits under it, where the shade's number is.
            packet[0] = 0xe0000000u | (uint32_t)(int32_t)c->shade;
            packet[1] = shine_f32_bits(inverse_z * p.y);
            packet[2] = shine_f32_bits(inverse_z * p.z);
            packet[3] = shine_f32_bits(inverse_z);
            // 16-bit UVs take one word of two, and no offset color goes in the last.
            packet[4] = c->uv;
            packet[6] = ((const uint32_t *)shades)[c->shade / 4];
        }
    }
    return packet;
}
#endif

static inline float root(float square)
{
    // FSRRA of 0 is infinite.
    return square * shz_inv_sqrtf_fsrra(square + 0x1p-126f);
}

// The square of the most that a matrix can lengthen a vector, from the products
// of its columns with each other. It is exact for columns at right angles, and
// never too little.
static float longest_square(float xx, float yy, float zz, float xy, float yz, float zx)
{
    xy = shz_fabsf(xy), yz = shz_fabsf(yz), zx = shz_fabsf(zx);
    return shz_fmaxf(xx + xy + zx, shz_fmaxf(yy + xy + yz, zz + yz + zx));
}

// One side lets a point in while scale * x + (offset + half) * z is above 0, and
// the other while scale * x + (offset - half) * z is below 0. Divide them by the
// length of the longer (scale, offset +- half), so that a distance outside is
// never more than the true one.
static ShineStreamSides sides_of(float scale, float center, float size)
{
    float half = 0.5f * size, offset = center - half, widest = half + shz_fabsf(offset);
    float unit = shz_inv_sqrtf_fsrra(scale * scale + widest * widest);
    return (ShineStreamSides){unit * scale, unit * offset, unit * half};
}

ShineStreamLens shine_stream_lens(const ShineWorldView *view)
{
    ShineStreamLens lens = {
        .x = sides_of(view->scale_x, view->cx, view->width),
        .y = sides_of(view->scale_y, view->cy, view->height),
        .near_z = view->near_z,
    };
    lens.projection.col[0] = shz_vec4_init(0.0f, view->scale_x, 0.0f, 0.0f);
    lens.projection.col[1] = shz_vec4_init(0.0f, 0.0f, view->scale_y, 0.0f);
    lens.projection.col[2] = shz_vec4_init(0.0f, view->cx, view->cy, 1.0f);
    lens.projection.col[3] = shz_vec4_init(0.0f, 0.0f, 0.0f, 0.0f);
    return lens;
}

ShineStreamView shine_stream_view(const shz_mat4x4_t *camera, const ShineStreamLens *lens,
                                  float max_move, float max_turn)
{
    // With the transpose in XMTRX, a transform is a vector's products with all
    // four of the camera's columns.
    shz_xmtrx_load_transpose_4x4(camera);
    shz_vec4_t x = shz_xmtrx_transform_vec4(camera->col[0]);
    shz_vec4_t y = shz_xmtrx_transform_vec4(camera->col[1]);
    shz_vec4_t z = shz_xmtrx_transform_vec4(camera->col[2]);
    float stretch = root(longest_square(x.x, y.y, z.z, x.y, y.z, x.z));

    // Rounding can take up to 2^-21 of stretch's fourth power from the differences
    // here. A camera that squeezes the grid almost into a line may leave nothing
    // else of them. So add twice as much, which hardly matters for any other.
    float shrink_square = longest_square(
        y.y * z.z - y.z * y.z, z.z * x.x - x.z * x.z, x.x * y.y - x.y * x.y,
        y.z * x.z - x.y * z.z, x.z * x.y - y.z * x.x, x.y * y.z - x.z * y.y);
    float rounding = 0x1p-10f * stretch * stretch;
    float shrink = root(shrink_square + rounding * rounding);

    // The eye is the point of the grid that the camera takes to 0. Cramer's rule
    // gives it times the determinant, which is its w. A camera that flattens the
    // grid has a determinant of 0. Its eye is infinitely far, along the line that
    // the camera flattens, and x, y and z are the way there. One that mirrors the
    // grid has a determinant below 0.
    shz_vec3_t yz = shz_vec3_cross(camera->col[1].xyz, camera->col[2].xyz);
    shz_vec3_t xw = shz_vec3_cross(camera->col[0].xyz, camera->col[3].xyz);
    shz_vec4_t by_yz = shz_xmtrx_transform_vec4(shz_vec4_init(yz.x, yz.y, yz.z, 0.0f));
    shz_vec4_t by_xw = shz_xmtrx_transform_vec4(shz_vec4_init(xw.x, xw.y, xw.z, 0.0f));

    return (ShineStreamView){
        .camera = camera,
        .lens = lens,
        .eye = shz_vec4_init(-by_yz.w, -by_xw.z, by_xw.y, by_yz.x),
        .stretch = stretch,
        .shrink = shrink,
        .max_move = max_move,
        .max_turn = max_turn,
    };
}

size_t shine_stream_room(const ShineStreamChunk *chunks, size_t count)
{
    size_t room = 1;
    // Neighbors that show share a run, so no more than every second cluster
    // starts one.
    for (; count; --count, ++chunks)
        room += 1 + (chunks->clusters + 1) / 2;
    return room;
}

static inline bool same_header(const uint32_t *a, const uint32_t *b)
{
    for (unsigned i = 0; i < 8; ++i)
        if (a[i] != b[i])
            return false;
    return true;
}

// How far a point lies outside a pair of sides.
static inline float outside(const ShineStreamSides *sides, float at, float ahead)
{
    return shz_fabsf(sides->scale * at + sides->offset * ahead) - sides->half * ahead;
}

ShineStreamRun *shine_stream_cull(const ShineStreamChunk *chunks, size_t count,
                                  const ShineStreamView *view, ShineStreamRun *runs,
                                  const ShineStreamChunk **crossing)
{
    const ShineStreamLens *lens = view->lens;
    const bool mirrors = shine_stream_mirrors(lens);
    const uint32_t *header = NULL; // the last one listed

    shz_xmtrx_load_4x4(view->camera);
    for (const ShineStreamChunk *c = chunks, *end = chunks + count; c < end; ++c) {
        shz_vec3_t center = shz_xmtrx_transform_point3(shz_vec3_init(c->center[0], c->center[1],
                                                                     c->center[2]));
        SHZ_PREFETCH(&c[1].corners); // this line has the next chunk's bounds too
        float distance = root(shz_vec3_magnitude_sqr(center));
        float reach = view->stretch * c->radius + view->max_move + view->max_turn * distance;
        if (outside(&lens->x, center.x, center.z) > reach ||
            outside(&lens->y, center.y, center.z) > reach)
            continue;
        float side = shine_stream_side(c->header, mirrors);
        SHZ_PREFETCH(c->planes);
        float past_near = center.z - lens->near_z;
        if (SHZ_UNLIKELY(past_near < reach)) {
            if (past_near >= -reach)
                *crossing++ = c;
            continue;
        }

        // A plane hides its cluster from an eye at some distance from the chunk's
        // center if their product is below minus that distance. A move changes
        // the distance by up to its own length, and the product by up to the
        // plane's length times as much. Shrink takes the view's units to the
        // product's.
        float slack = distance + (1.0f + SHINE_STREAM_STEEPEST) * view->max_move;
        bool same = header && same_header(header, c->header);
        ShineStreamRun *first = same ? runs : runs + 1;
        ShineStreamRun *stop = shine_stream_clusters(c->planes, c->clusters, c->corners, first,
                                                     side * view->eye.x, side * view->eye.y,
                                                     side * view->eye.z, side * view->eye.w,
                                                     -view->shrink * slack);
        if (stop == first)
            continue;
        if (!same)
            *runs = (ShineStreamRun){c->header, NULL};
        header = c->header;
        runs = stop;
    }
    *crossing = NULL;
    *runs++ = (ShineStreamRun){NULL, NULL};
    return runs;
}

// A packet has its control word, x, y and 1 / z in that order. The projection
// leaves x, y and z in the same places, so stream.S stores whole pairs. What it
// stores in the first place, the control word then covers.
void shine_stream_camera(const shz_mat4x4_t *camera, const ShineStreamLens *lens)
{
    const shz_vec4_t *c = camera->col;
    shz_xmtrx_load_cols_4x4(&c[3], &c[0], &c[1], &c[2]); // for (1, x, y, z)
    shz_xmtrx_apply_reverse_4x4(&lens->projection);
}
