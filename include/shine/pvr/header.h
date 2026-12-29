#ifndef SHINE_PVR_HEADER_H
#define SHINE_PVR_HEADER_H

#include <stdint.h>
#include <sh4zam/shz_cdefs.h>

enum {
    SHINE_HEADER_PCW_WORD  = 0u,
    SHINE_HEADER_ISP_WORD  = 1u,
    SHINE_HEADER_TSP_WORD  = 2u,
    SHINE_HEADER_TCW_WORD  = 3u,
    SHINE_PCW_POLY         = 0x80000000u,
    SHINE_PCW_SPRITE       = 0xa0000000u,
    SHINE_PCW_TYPE_MASK    = 0xe0000000u,
    SHINE_PCW_LIST_SHIFT   = 24u,
    SHINE_PCW_LIST_MASK    = 7u << SHINE_PCW_LIST_SHIFT,
    SHINE_PCW_USER_CLIP    = 3u << 16,
    SHINE_PCW_UV16_BIT     = 1u << 0,
    SHINE_PCW_GOURAUD      = 1u << 1,
    SHINE_PCW_OFFSET       = 1u << 2,
    SHINE_PCW_TEXTURE      = 1u << 3,
    SHINE_PCW_SHADOW       = 1u << 7,
    SHINE_ISP_UV16_BIT     = 1u << 22,
    SHINE_ISP_GOURAUD      = 1u << 23,
    SHINE_ISP_OFFSET       = 1u << 24,
    SHINE_ISP_TEXTURE      = 1u << 25,
    SHINE_ISP_ZWRITE_OFF   = 1u << 26,
    SHINE_ISP_CULL_SHIFT   = 27u,
    SHINE_ISP_CULL_MASK    = 3u << SHINE_ISP_CULL_SHIFT,
    SHINE_ISP_CULL_DIR_BIT = 2u << SHINE_ISP_CULL_SHIFT,
    SHINE_ISP_DEPTH_SHIFT  = 29u,
    SHINE_ISP_DEPTH_GT     = 4u,
    SHINE_ISP_DEPTH_GEQ    = 6u,
    SHINE_TSP_UV_SIZE_MASK = 0x3fu
};

#endif
