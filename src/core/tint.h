#ifndef SHINE_TINT_H
#define SHINE_TINT_H

#include <stdint.h>
#include <sh4zam/shz_vector.h>

enum {
    ARGB_ALPHA_MASK = 0xff000000u,
    ARGB_CHAN_MASK  = 0xffu
};

// Truncate a channel value in [0, 256). The SH-4 converts floats only to signed
// integers. For a direct cast to uint32_t GCC adds a compare, a branch and a
// second path for values from 2^31 up.
static inline uint32_t channel(float value)
{
    return (uint32_t)(int32_t)value;
}

// Scale red, green and blue by factors in [0, 1] and keep alpha.
static inline uint32_t tint(uint32_t argb, shz_vec3_t rgb)
{
    uint32_t red = channel(rgb.x * ((argb >> 16) & ARGB_CHAN_MASK));
    uint32_t green = channel(rgb.y * ((argb >> 8) & ARGB_CHAN_MASK));
    uint32_t blue = channel(rgb.z * (argb & ARGB_CHAN_MASK));
    return (argb & ARGB_ALPHA_MASK) | (red << 16) | (green << 8) | blue;
}

#endif
