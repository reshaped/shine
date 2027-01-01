// A polygon header has four control words. Blend mode affects the
// destination list as well as the color equation.
#include <shine/material.h>
#include <shine/pvr/header.h>

// Polygon control, depth/cull, texture sampling and texture storage, in
// the order the TA consumes them. All vertices carry packed ARGB.
#define STRIP_6            (3u << 18)
#define GROUP              (1u << 23)
#define TRANSLUCENT        (2u << SHINE_PCW_LIST_SHIFT)
#define PUNCH_THROUGH      (4u << SHINE_PCW_LIST_SHIFT)
#define CULL_CW            (3u << SHINE_ISP_CULL_SHIFT)
#define DEPTH_GREATER      (SHINE_ISP_DEPTH_GT << SHINE_ISP_DEPTH_SHIFT)
#define DEPTH_GEQUAL       (SHINE_ISP_DEPTH_GEQ << SHINE_ISP_DEPTH_SHIFT)
#define MODULATE           (1u << 6)
#define DECAL              (2u << 6)
#define MODULATE_ALPHA     (3u << 6)
#define MIP_BIAS_BASE      4
#define MIP_BIAS_SHIFT     8
#define UV_MIN_SHIFT       3
#define UV_U_SHIFT         3
#define SUPERSAMPLE        (1u << 12)
#define BILINEAR           (1u << 13)
#define CLAMP_V            (1u << 15)
#define CLAMP_U            (1u << 16)
#define FLIP_V             (1u << 17)
#define FLIP_U             (1u << 18)
#define USE_ALPHA          (1u << 20)
#define NO_FOG             (2u << 22)
#define DEST_ACCUM         (1u << 24)
#define SOURCE_ACCUM       (1u << 25)
#define DEST_ZERO          0u
#define DEST_ONE           (1u << 26)
#define DEST_INVERSE_ALPHA (5u << 26)
#define SOURCE_ONE         (1u << 29)
#define SOURCE_DEST_COLOR  (2u << 29)
#define SOURCE_ALPHA       (4u << 29)
#define VRAM_BYTES         0x800000u
#define VRAM_MASK          (VRAM_BYTES - 1u)
#define VRAM64_PHYS_BASE   0x04000000u
#define VRAM_WORD_SHIFT    3
#define PAL4_BANK_MAX      63
#define PAL4_BANK_SHIFT    21
#define PAL8_BANK_MAX      3
#define PAL8_BANK_SHIFT    25
#define LINEAR             (1u << 26)
#define FORMAT_SHIFT       27
#define VQ                 (1u << 30)
#define MIPMAPPED          (1u << 31)

ShineMaterial shine_material_ex(const ShineTexture *texture, ShineBlend blend,
                                unsigned flags, int mip_bias)
{
    const unsigned supported = SHINE_DOUBLE_SIDED | SHINE_NEAREST | SHINE_FOG |
                               SHINE_UNLIT | SHINE_CLAMP_U | SHINE_CLAMP_V |
                               SHINE_NO_DEPTH_WRITE | SHINE_RECEIVE_SHADOW |
                               SHINE_FLIP_U | SHINE_FLIP_V |
                               SHINE_SUPERSAMPLE | SHINE_OFFSET_COLOR | SHINE_FLAT |
                               SHINE_DEPTH_GEQUAL | SHINE_DECAL |
                               SHINE_SRC_ACCUM | SHINE_DST_ACCUM;
    const bool punch = blend == SHINE_CUTOUT || blend == SHINE_PUNCH_MULTIPLY;
    const bool multiply = blend == SHINE_MULTIPLY || blend == SHINE_PUNCH_MULTIPLY;
    if ((unsigned)blend > SHINE_PUNCH_MULTIPLY || (flags & ~supported) ||
        mip_bias < -3 || mip_bias > 3 ||
        ((flags & SHINE_RECEIVE_SHADOW) && punch) ||
        ((flags & SHINE_OFFSET_COLOR) && !texture))
        return (ShineMaterial){0};

    uint32_t command = SHINE_PCW_POLY | GROUP | STRIP_6;
    uint32_t depth = (flags & SHINE_DEPTH_GEQUAL) || blend == SHINE_PUNCH_MULTIPLY
                         ? DEPTH_GEQUAL
                         : DEPTH_GREATER;
    uint32_t sampler = SOURCE_ONE;
    uint32_t storage = 0;
    if (blend != SHINE_OPAQUE) {
        command |= punch ? PUNCH_THROUGH : TRANSLUCENT;
        sampler = multiply
                      ? (SOURCE_DEST_COLOR | DEST_ZERO)
                      : (USE_ALPHA | SOURCE_ALPHA |
                         (blend == SHINE_ADD ? DEST_ONE : DEST_INVERSE_ALPHA));
    }
    if (flags & SHINE_SRC_ACCUM)
        sampler |= SOURCE_ACCUM;
    if (flags & SHINE_DST_ACCUM)
        sampler |= DEST_ACCUM;
    if (!(flags & SHINE_FLAT)) {
        command |= SHINE_PCW_GOURAUD;
        depth |= SHINE_ISP_GOURAUD;
    }
    if (flags & SHINE_RECEIVE_SHADOW)
        command |= SHINE_PCW_SHADOW;
    if (flags & SHINE_OFFSET_COLOR) {
        command |= SHINE_PCW_OFFSET;
        depth |= SHINE_ISP_OFFSET;
    }
    if (!(flags & SHINE_DOUBLE_SIDED))
        depth |= CULL_CW;
    if (flags & SHINE_NO_DEPTH_WRITE)
        depth |= SHINE_ISP_ZWRITE_OFF;
    if (!(flags & SHINE_FOG))
        sampler |= NO_FOG;

    if (texture) {
        uintptr_t address = (uintptr_t)texture->vram;
        uint64_t raw = (uint64_t)address;
        bool in_vram = raw < VRAM_BYTES ||
                       (raw <= 0xffffffffu && (raw >> 30) != 3u &&
                        ((uint32_t)raw & 0x1fffffffu) - VRAM64_PHYS_BASE < VRAM_BYTES);
        size_t size = shine_image_format_size(texture->format, texture->width,
                                              texture->height, texture->levels,
                                              texture->vq);
        size_t offset = (size_t)(address & VRAM_MASK);
        if (!address || !in_vram || (address & 31) || !size || size > VRAM_BYTES - offset)
            return (ShineMaterial){0};
        if ((texture->format == SHINE_PAL4 && texture->palette_bank > PAL4_BANK_MAX) ||
            (texture->format == SHINE_PAL8 && texture->palette_bank > PAL8_BANK_MAX))
            return (ShineMaterial){0};
        if (texture->format == SHINE_BUMP) {
            command |= SHINE_PCW_OFFSET;
            depth |= SHINE_ISP_OFFSET;
        }

        unsigned d_adjust = (unsigned)(MIP_BIAS_BASE + mip_bias);
        command |= SHINE_PCW_TEXTURE;
        depth |= SHINE_ISP_TEXTURE;
        sampler |= (d_adjust << MIP_BIAS_SHIFT) |
                   ((flags & SHINE_DECAL)
                        ? (DECAL | USE_ALPHA)
                        : (blend == SHINE_OPAQUE || multiply ? MODULATE
                                                             : MODULATE_ALPHA));
        sampler |= (__builtin_ctz(texture->width) - UV_MIN_SHIFT) << UV_U_SHIFT;
        sampler |= __builtin_ctz(texture->height) - UV_MIN_SHIFT;
        if (!(flags & SHINE_NEAREST))
            sampler |= BILINEAR;
        if (flags & SHINE_SUPERSAMPLE)
            sampler |= SUPERSAMPLE;
        if (flags & SHINE_CLAMP_U)
            sampler |= CLAMP_U;
        if (flags & SHINE_CLAMP_V)
            sampler |= CLAMP_V;
        if (flags & SHINE_FLIP_U)
            sampler |= FLIP_U;
        if (flags & SHINE_FLIP_V)
            sampler |= FLIP_V;

        // Texture addresses count 64-bit words within 8 MiB VRAM.
        storage = ((uint32_t)offset >> VRAM_WORD_SHIFT) |
                  ((uint32_t)texture->format << FORMAT_SHIFT);
        if (texture->target) {
            if ((texture->format != SHINE_RGB565 &&
                 texture->format != SHINE_ARGB1555 &&
                 texture->format != SHINE_ARGB4444) ||
                texture->levels != 1 || texture->vq)
                return (ShineMaterial){0};
            storage |= LINEAR;
        } else if (texture->format == SHINE_PAL4) {
            storage |= (uint32_t)texture->palette_bank << PAL4_BANK_SHIFT;
        } else if (texture->format == SHINE_PAL8) {
            storage |= (uint32_t)texture->palette_bank << PAL8_BANK_SHIFT;
        }
        if (texture->vq)
            storage |= VQ;
        if (texture->levels > 1)
            storage |= MIPMAPPED;
    }
    return (ShineMaterial){.header = {command, depth, sampler, storage},
                           .blend = blend, .flags = flags};
}

ShineMaterial shine_material(const ShineTexture *texture, ShineBlend blend,
                             unsigned flags)
{
    return shine_material_ex(texture, blend, flags, 0);
}
