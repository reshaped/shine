#ifndef SHINE_WRITER_H
#define SHINE_WRITER_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    // Store-queue toggle cursor (e.g. KOS &pvr_dr_addr): *dest holds the
    // 32-bit address of the last store queue written and toggles bit 5.
    SHINE_WRITE_SQ,
    // Direct TA/SQ streaming cursor: dest holds the next 32-byte TA address.
    SHINE_WRITE_TA,
    // Linear RAM packet buffer: dest points to the next 32-byte packet slot
    // with max_packets remaining capacity.
    SHINE_WRITE_RAM
} ShineWriterMode;

// SQ mode updates the word at dest. TA and RAM advance dest itself.
// A finite max_packets counts remaining 32-byte slots for TA or RAM.
// The SQ and TA constructors start with SIZE_MAX.
typedef struct {
    ShineWriterMode mode;
    void *dest;
    size_t max_packets;
} ShineWriter;

static inline ShineWriter shine_writer_sq(uint32_t *last_sq)
{
    return (ShineWriter){SHINE_WRITE_SQ, last_sq, SIZE_MAX};
}

static inline ShineWriter shine_writer_kos(uint32_t *last_sq)
{
    return shine_writer_sq(last_sq);
}

static inline ShineWriter shine_writer_ta(void *next_ta)
{
    return (ShineWriter){SHINE_WRITE_TA, next_ta, SIZE_MAX};
}

static inline ShineWriter shine_writer_ram(void *base, size_t max_packets)
{
    return (ShineWriter){SHINE_WRITE_RAM, base, max_packets};
}

#ifdef __cplusplus
}
#endif

#endif
