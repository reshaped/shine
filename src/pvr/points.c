// points.S has the SH-4's loops. The C ones here say what those do, and assert
// what those don't check.
#include "stream_send.h"
#include <sh4zam/shz_scalar.h>
#include <sh4zam/shz_xmtrx.h>

_Static_assert(sizeof(ShinePointsCorner) == 8 && offsetof(ShinePointsCorner, control) == 4,
               "a corner's layout");
_Static_assert(sizeof(ShinePointsPlace) == 16 && offsetof(ShinePointsPlace, x) == 4 &&
               offsetof(ShinePointsPlace, y) == 8 && offsetof(ShinePointsPlace, inverse_z) == 12,
               "a place's layout");

#ifndef __sh__
#include <assert.h>

static const float *step(const float *at, size_t stride)
{
    return (const float *)((const char *)at + stride);
}

void shine_points_light_vertices(const float *normals, size_t stride, float *shades, size_t count,
                                 shz_vec3_t light, float ambient)
{
    assert(count && (uintptr_t)shades % 32 == 0);
    for (const float *n = normals; count; --count, n = step(n, stride)) {
        float lit = light.x * n[0] + light.y * n[1] + light.z * n[2];
        *shades++ = ambient + shz_fmaxf(lit, 0.0f);
    }
}

size_t shine_points_project(const float *points, size_t stride, const void *shades, size_t count,
                            ShinePointsPlace *places, float near_z)
{
    const uint32_t *shade = shades;
    size_t too_near = 0;
    assert(count && (uintptr_t)places % 32 == 0);
    for (const float *at = points; count; --count, at = step(at, stride)) {
        // (1, x * z, y * z, z), where x and y are on the screen
        shz_vec4_t p = shz_xmtrx_transform_vec4(shz_vec4_init(1.0f, at[0], at[1], at[2]));
        float z = p.w, inverse_z = shz_inv_sqrtf_fsrra(z * z); // above 0 for any z
        if (!(z > near_z)) {
            inverse_z = -inverse_z;
            ++too_near;
        }
        *places++ = (ShinePointsPlace){*shade++, inverse_z * p.y, inverse_z * p.z, inverse_z};
    }
    return too_near;
}

void *shine_points_send(const ShineStreamRun *runs, void *sq, const ShinePointsPlace *places)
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
        const ShinePointsCorner *c = runs->first, *end = runs->end;
        assert(c < end && (uintptr_t)c % 8 == 0);
        for (; c < end; ++c, packet += 8) {
            const ShinePointsPlace *p = places + (int16_t)c->control / 16;
            // The low half has 16 times the point's number. The TA ignores it.
            packet[0] = c->control;
            packet[1] = shine_f32_bits(p->x);
            packet[2] = shine_f32_bits(p->y);
            packet[3] = shine_f32_bits(p->inverse_z);
            // With 16-bit UVs and no offset color, the TA ignores words 5 and 7.
            packet[4] = c->uv;
            packet[6] = p->shade;
        }
    }
    return packet;
}
#endif
