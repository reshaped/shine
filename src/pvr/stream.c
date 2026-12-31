// Cull and send prearranged triangle strips. The host loops assert
// some preconditions that stream.S assumes.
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

// Supply one or more planes, 8-byte aligned. List the clusters with
// dot(plane, eye) > above. Merge consecutive clusters that pass into
// one run. Return the next free entry.
ShineStreamRun *shine_stream_clusters(const ShineStreamPlane *planes, unsigned clusters,
                                      const ShineStreamCorner *corners, ShineStreamRun *runs,
                                      float eye_x, float eye_y, float eye_z, float eye_w,
                                      float above)
    SHINE_TAKES_FLOATS(shine_stream_clusters);

// Read n, n << 10 and n << 20 as signed 32-bit components of a packed
// normal. For their dot product a with (x, y, z), write ambient + a + |a|.
// Pass 0.0f for zero.
void shine_stream_light_doubled(const uint32_t *normals, float *shades, size_t count,
                                float x, float y, float z, float zero, float ambient)
    SHINE_TAKES_FLOATS(shine_stream_light_doubled);

void shine_stream_light(const uint32_t *normals, float *shades, size_t count,
                        shz_vec3_t light, float ambient)
{
    // The integer components are scaled by 2^31. Halve the light
    // because a + |a| is 2 * max(0, a).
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
    assert((uintptr_t)sq % 32 == 0);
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
            // Sign extension sets bit 28 for the last corner of a strip.
            // The TA ignores the shade offset in the lower bits.
            packet[0] = SHINE_PVR_VERTEX | (uint32_t)(int32_t)c->shade;
            packet[1] = shine_f32_bits(inverse_z * p.y);
            packet[2] = shine_f32_bits(inverse_z * p.z);
            packet[3] = shine_f32_bits(inverse_z);
            // With 16-bit UVs and no offset color, the TA ignores words 5 and 7.
            packet[4] = c->uv;
            packet[6] = shine_stream_shade(shades, c->shade);
        }
    }
    return packet;
}
#endif

static inline float root(float square)
{
    // FSRRA(0) is infinite. Raise the square before both operations so
    // shrink stays positive even when the fourth power of a grid step
    // rounds to zero. A zero shrink could hide a visible cluster.
    square += 0x1p-126f;
    return square * shz_inv_sqrtf_fsrra(square);
}

// The column dot products form the Gram matrix. In exact arithmetic
// its largest absolute row sum bounds the squared stretch from above.
// The bound is exact for orthogonal columns.
static float longest_square(float xx, float yy, float zz, float xy, float yz, float zx)
{
    xy = shz_fabsf(xy), yz = shz_fabsf(yz), zx = shz_fabsf(zx);
    return shz_fmaxf(xx + xy + zx, shz_fmaxf(yy + xy + yz, zz + yz + zx));
}

// Opposite sides have normals (scale, offset +/- half) in (x, z)
// or (y, z). Dividing both by the longer normal's length avoids
// overstating the distance outside, up to rounding.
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
    // With the transpose in XMTRX, one transform computes four dot
    // products with the camera's columns.
    shz_xmtrx_load_transpose_4x4(camera);
    shz_vec4_t x = shz_xmtrx_transform_vec4(camera->col[0]);
    shz_vec4_t y = shz_xmtrx_transform_vec4(camera->col[1]);
    shz_vec4_t z = shz_xmtrx_transform_vec4(camera->col[2]);
    float stretch = root(longest_square(x.x, y.y, z.z, x.y, y.z, x.z));

    // Rounding can wipe out these differences when the camera squeezes
    // the grid almost into a line. Allow for an error of 2^-21 * stretch^4
    // and add twice that much before taking the square root.
    float shrink_square = longest_square(
        y.y * z.z - y.z * y.z, z.z * x.x - x.z * x.z, x.x * y.y - x.y * x.y,
        y.z * x.z - x.y * z.z, x.z * x.y - y.z * x.x, x.y * y.z - x.z * y.y);
    float rounding = 0x1p-10f * stretch * stretch;
    float shrink = root(shrink_square + rounding * rounding);

    // Cramer's rule gives the eye in grid coordinates multiplied by
    // the determinant w. A mirror makes w negative. A flattened grid
    // has w = 0. If nonzero, (x, y, z) points along the collapsed axis.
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
    for (; count; --count, ++chunks) {
        room = shine_stream_add_chunk(room, chunks->clusters);
        if (!room)
            break;
    }
    return room;
}

static inline bool same_header(const uint32_t *a, const uint32_t *b)
{
    for (unsigned i = 0; i < 8; ++i)
        if (a[i] != b[i])
            return false;
    return true;
}

// Negative inside both sides, zero on the boundary and positive outside.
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
    // Transforming the center can round it past the plane even when a corner
    // is at the eye. Allow the same error here as in the strip test.
    const float move = view->max_move + shine_stream_rounding(view);
    const uint32_t *header = NULL; // the last one listed

    shz_xmtrx_load_4x4(view->camera);
    for (const ShineStreamChunk *c = chunks, *end = chunks + count; c < end; ++c) {
        shz_vec3_t center = shz_xmtrx_transform_point3(shz_vec3_init(c->center[0], c->center[1],
                                                                     c->center[2]));
        if (c + 1 != end)
            SHZ_PREFETCH(&c[1].corners); // shares a line with the next bounds
        float distance = root(shz_vec3_magnitude_sqr(center));
        float reach = view->stretch * c->radius + move + view->max_turn * distance;
        if (outside(&lens->x, center.x, center.z) > reach ||
            outside(&lens->y, center.y, center.z) > reach)
            continue;
        float side = shine_stream_side(c->header, mirrors);
        SHZ_PREFETCH(c->planes);
        float past_near = center.z - lens->near_z;
        if (SHZ_UNLIKELY(past_near <= reach)) {
            if (past_near >= -reach)
                *crossing++ = c;
            continue;
        }

        // Keep clusters with dot(plane, side * eye) > -shrink * slack.
        // A move of length m can change the distance to the chunk center
        // by m and the plane test by up to SHINE_STREAM_STEEPEST * m.
        // shrink converts view units to the plane test's units.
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

// A packet starts with control, x, y and 1/z. The projection puts
// x*z, y*z and z in the last three slots. This lets stream.S store
// two pairs after division and overwrite the first word with control.
void shine_stream_camera(const shz_mat4x4_t *camera, const ShineStreamLens *lens)
{
    const shz_vec4_t *c = camera->col;
    shz_xmtrx_load_cols_4x4(&c[3], &c[0], &c[1], &c[2]); // for (1, x, y, z)
    shz_xmtrx_apply_reverse_4x4(&lens->projection);
}
