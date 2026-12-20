#ifndef SHINE_PVR_SCENE_H
#define SHINE_PVR_SCENE_H

#include <stdint.h>

// Invalid mappings retain the caller's base with zero usable bytes.
// Check packet room before writing the first header.
typedef struct {
    uintptr_t base;
    unsigned bytes;
} ShinePvrList;

// Capacity excludes the terminator, includes the starter and must fit
// in one store queue mapping.
static inline ShinePvrList shine_pvr_list(uintptr_t base, unsigned bytes)
{
    const unsigned mask = 0x03ffffff;
    ShinePvrList list = {base, bytes};
    if (!base || (base & 31) || bytes > mask - (base & mask))
        list.bytes = 0;
    return list;
}

// The cursor addresses the next write. Unsigned subtraction rejects
// a cursor below the base as well as one past the end.
static inline unsigned shine_pvr_packet_room(ShinePvrList list, uintptr_t next)
{
    uintptr_t used = next - list.base;
    if ((next & 31) || used > list.bytes)
        return 0;
    return (list.bytes - (unsigned)used) >> 5;
}

#endif
