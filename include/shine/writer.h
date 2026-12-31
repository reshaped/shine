#ifndef SHINE_WRITER_H
#define SHINE_WRITER_H

#include <stddef.h>
#include <stdint.h>
#include <shine/pvr/sq.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    // dest points to a word that holds the address of the last store queue
    // written, 0xE0000000 to 0xE07FFFE0. Each packet flips bit 5. The
    // caller owns both queues and maps them to the TA while a list is open.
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
    ShineWriter writer = {SHINE_WRITE_SQ, last_sq, SIZE_MAX};
    return writer;
}

// To send packets of your own between Shine's, start at the store queue from
// shine_writer_next_sq and move on 32 bytes a packet. Then give
// shine_writer_set_next_sq the queue after your last. Use SQ or unbounded TA
// output. Each run must fit in SHINE_SQ_TA_BURST_BYTES.
static inline uint32_t *shine_writer_next_sq(const ShineWriter *writer)
{
#ifdef __sh__
    __asm__ volatile("" : : : "memory");
#endif
    if (writer->mode == SHINE_WRITE_TA) {
        ShineSqStream stream;
        shine_sq_bind(&stream, writer->dest, true);
        return stream.sq;
    }
    return (uint32_t *)(uintptr_t)(0xe0000000u | ((*(const uint32_t *)writer->dest ^ 32u) & 32u));
}

static inline void shine_writer_set_next_sq(ShineWriter *writer, const void *sq)
{
#ifdef __sh__
    __asm__ volatile("" : : : "memory");
#endif
    if (writer->mode == SHINE_WRITE_TA) {
#ifdef __sh__
        ShineSqStream stream;
        shine_sq_wrap_ta(&stream, (uintptr_t)writer->dest);
        stream.sq = (uint32_t *)sq;
        writer->dest = (void *)shine_sq_ta_cursor(&stream);
#else
        writer->dest = (void *)sq;
#endif
        return;
    }
    uint32_t *last = (uint32_t *)writer->dest;
    *last = (*last & ~32u) | (((uint32_t)(uintptr_t)sq ^ 32u) & 32u);
}

static inline ShineWriter shine_writer_ta(void *next_ta)
{
    ShineWriter writer = {SHINE_WRITE_TA, next_ta, SIZE_MAX};
    return writer;
}

static inline ShineWriter shine_writer_ram(void *base, size_t max_packets)
{
    ShineWriter writer = {SHINE_WRITE_RAM, base, max_packets};
    return writer;
}

#ifdef __cplusplus
}
#endif

#endif
