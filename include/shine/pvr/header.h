#ifndef SHINE_PVR_HEADER_H
#define SHINE_PVR_HEADER_H

#include <stdint.h>
#include <sh4zam/shz_cdefs.h>

#define SHINE_HEADER_PCW_WORD  0u
#define SHINE_HEADER_ISP_WORD  1u
#define SHINE_HEADER_TSP_WORD  2u
#define SHINE_HEADER_TCW_WORD  3u
#define SHINE_PCW_POLY         0x80000000u
#define SHINE_PCW_SPRITE       0xa0000000u
#define SHINE_PCW_TYPE_MASK    0xe0000000u
#define SHINE_PCW_LIST_SHIFT   24u
#define SHINE_PCW_LIST_MASK    (7u << SHINE_PCW_LIST_SHIFT)
#define SHINE_PCW_USER_CLIP    (3u << 16)
#define SHINE_PCW_UV16_BIT     (1u << 0)
#define SHINE_PCW_GOURAUD      (1u << 1)
#define SHINE_PCW_OFFSET       (1u << 2)
#define SHINE_PCW_TEXTURE      (1u << 3)
#define SHINE_PCW_SHADOW       (1u << 7)
#define SHINE_ISP_UV16_BIT     (1u << 22)
#define SHINE_ISP_GOURAUD      (1u << 23)
#define SHINE_ISP_OFFSET       (1u << 24)
#define SHINE_ISP_TEXTURE      (1u << 25)
#define SHINE_ISP_ZWRITE_OFF   (1u << 26)
#define SHINE_ISP_CULL_SHIFT   27u
#define SHINE_ISP_CULL_MASK    (3u << SHINE_ISP_CULL_SHIFT)
#define SHINE_ISP_CULL_DIR_BIT (2u << SHINE_ISP_CULL_SHIFT)
#define SHINE_ISP_DEPTH_SHIFT  29u
#define SHINE_ISP_DEPTH_GT     4u
#define SHINE_ISP_DEPTH_GEQ    6u
#define SHINE_TSP_UV_SIZE_MASK 0x3fu

// Clear hardware winding culling while keeping small-area culling (mode 1)
// intact if set. Required for software-culled emitters in cel.h and lit.h.
static inline uint32_t shine_isp_without_winding_cull(uint32_t isp)
{
    return isp & ~SHINE_ISP_CULL_DIR_BIT;
}

#endif
