// These host loops assert some preconditions that points.S assumes.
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
#include <string.h>

size_t shine_points_project(const float *points, size_t stride, const void *shades, size_t count,
                            ShinePointsPlace *places, float near_z)
{
    const unsigned char *shade = shades;
    size_t too_near = 0;
#ifndef NDEBUG
    uint32_t near_bits;
    memcpy(&near_bits, &near_z, sizeof(near_bits));
    assert(count && (uintptr_t)places % 32 == 0 && (uintptr_t)points % 4 == 0 &&
           (uintptr_t)shades % 4 == 0 && stride % 4 == 0 &&
           near_z > 0.0f && (near_bits & 0x7f800000u) != 0x7f800000u);
#endif
    for (size_t i = 0; i < count; ++i) {
        const float *at = (const float *)((const char *)points + i * stride);
        // Only the last three rows matter here, giving (px * z, py * z, z).
        shz_vec4_t p = shz_xmtrx_transform_vec4(shz_vec4_init(1.0f, at[0], at[1], at[2]));
        float inverse_z;
        if (p.w > near_z) {
            inverse_z = shz_inv_sqrtf_fsrra(p.w * p.w);
        } else {
            inverse_z = -1.0f;
            ++too_near;
        }
        uint32_t bits;
        memcpy(&bits, shade + i * sizeof(bits), sizeof(bits));
        places[i] = (ShinePointsPlace){bits, inverse_z * p.y, inverse_z * p.z, inverse_z};
    }
    return too_near;
}

void *shine_points_send(const ShineStreamRun *runs, void *sq, const ShinePointsPlace *places)
{
    uint32_t *packet = sq;
    assert((uintptr_t)sq % 32 == 0 && (uintptr_t)places % 16 == 0);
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
            // The TA ignores the signed byte offset from places in the low half.
            assert(((int16_t)c->control & 15) == 0);
            const ShinePointsPlace *p = places + (int16_t)c->control / 16;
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
