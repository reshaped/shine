#ifndef SHINE_FINITE_H
#define SHINE_FINITE_H

#include <stdbool.h>
#include <stdint.h>

// Under -ffast-math a compiler may assume that every float it computes or is
// passed is finite, and drop even a test of its bits. finite_float and
// finite_pos test a float in memory, such as an asset's. For a parameter or
// the result of arithmetic, use finite_result and finite_pos_result.

// SH-4 GCC needs both the builtin and the alignment to load the bits without
// calling memcpy.
static inline uint32_t load_float_bits(const float *x)
{
    uint32_t bits;
    __builtin_memcpy(&bits, __builtin_assume_aligned(x, 4), sizeof bits);
    return bits;
}

static inline bool finite_float(const float *x)
{
    return (load_float_bits(x) & 0x7f800000u) != 0x7f800000u;
}

// Finite and above zero. Subtracting one wraps zero past the limit.
static inline bool finite_pos(const float *x)
{
    return load_float_bits(x) - 1u < 0x7f7fffffu;
}

// The empty asm hides from the compiler that these bits came from x.
static inline uint32_t result_bits(float x)
{
    uint32_t bits = load_float_bits(&x);
    __asm__("" : "+r"(bits));
    return bits;
}

static inline bool finite_result(float x)
{
    return (result_bits(x) & 0x7f800000u) != 0x7f800000u;
}

static inline bool finite_pos_result(float x)
{
    return result_bits(x) - 1u < 0x7f7fffffu;
}

#endif
