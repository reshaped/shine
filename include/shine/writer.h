#ifndef SHINE_WRITER_H
#define SHINE_WRITER_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    // dest points to a word that holds the address of the last store queue
    // written, 0xE0000000 to 0xE07FFFE0. KallistiOS's is pvr_dr_addr. Each
    // packet flips bit 5. While Shine writes, the caller must own both queues
    // and map them to the TA, as KallistiOS does while a list is open. A pass
    // that maps them elsewhere must map them back.
    SHINE_WRITE_SQ,
    // dest is the TA address of the next packet, 0x10000000 to 0x107FFFE0.
    SHINE_WRITE_TA,
    // dest points to the next 32-byte packet in RAM, on a 32-byte boundary. A
    // buffer in the uncached P2 segment must end before its 64 MiB area does.
    SHINE_WRITE_RAM
} ShineWriterMode;

// max_packets is the room left in TA and RAM modes. SIZE_MAX means no limit.
typedef struct {
    ShineWriterMode mode;
    void *dest;
    size_t max_packets;
} ShineWriter;

// At file scope, where C needs a constant, write
// {SHINE_WRITE_SQ, &cursor, SIZE_MAX} instead.
static inline ShineWriter shine_writer_sq(uint32_t *last_sq)
{
    return (ShineWriter){SHINE_WRITE_SQ, last_sq, SIZE_MAX};
}

// To send packets of your own between Shine's, start at the store queue from
// shine_writer_next_sq and move on 32 bytes a packet. Then give
// shine_writer_set_next_sq the queue after your last. Both calls need a writer
// in SQ mode.
static inline uint32_t *shine_writer_next_sq(const ShineWriter *writer)
{
    return (uint32_t *)(uintptr_t)(0xe0000000u | ((*(const uint32_t *)writer->dest ^ 32u) & 32u));
}

static inline void shine_writer_set_next_sq(ShineWriter *writer, const void *sq)
{
    uint32_t *last = (uint32_t *)writer->dest;
    *last = (*last & ~32u) | (((uint32_t)(uintptr_t)sq ^ 32u) & 32u);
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
