#ifndef SHINE_PVR_HEADER_H
#define SHINE_PVR_HEADER_H

#include <shine/pvr/packet.h>
#include <sh4zam/shz_cdefs.h>

/* Shared PowerVR2 CLX2 polygon header control bits (PCW, ISP, TSP). */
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

/* Both header layouts store four contiguous ARGB words. */
SHZ_FORCE_INLINE void shine_pvr_face_color(uint32_t *out, const float *argb)
{
    const shz_alias_uint32_t *src = (const shz_alias_uint32_t *)argb;
    out[0] = src[0];
    out[1] = src[1];
    out[2] = src[2];
    out[3] = src[3];
}

/* Write to an open, 32-byte aligned list and return its first vertex slot.
 * Packed color needs just the four control words. A diffuse intensity uses
 * the other half of that packet. With specular, both ARGB vectors move to
 * a second packet. The input vectors need only float alignment. */
static inline __attribute__((always_inline)) void *
shine_pvr_texture_header(void *queue, uint32_t pcw, uint32_t isp, uint32_t tsp,
                         uint32_t texture, const float *color,
                         const float *specular)
{
    uint32_t *words = (uint32_t *)__builtin_assume_aligned(queue, 32);
    words[0] = pcw;
    words[1] = isp;
    words[2] = tsp;
    words[3] = texture;
    if (color) {
        if (specular) {
            shine_pvr_commit(words);
            words += 8;
            shine_pvr_face_color(words, color);
            color = specular;
        }
        shine_pvr_face_color(words + 4, color);
    }
    shine_pvr_commit(words);
    return words + 8;
}

/* Switch textures on consecutive intensity strips in the same list.
 * Color type 3 reuses both face colors from the last intensity header.
 * Keep the offset mode unchanged and send just one queue. */
SHZ_FORCE_INLINE void *
shine_pvr_retexture(void *queue, uint32_t pcw, uint32_t isp, uint32_t tsp,
                    uint32_t texture)
{
    enum { PREVIOUS_FACE = 3u << 4 };
    return shine_pvr_texture_header(queue, pcw | PREVIOUS_FACE, isp, tsp,
                                    texture, 0, 0);
}

#endif
