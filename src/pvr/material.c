// A polygon header has four control words. Blend mode affects the
// destination list as well as the color equation.
#include <shine/material.h>
#include <shine/pvr/header.h>

// Polygon control, depth/cull, texture sampling and texture storage, in
// the order the TA consumes them. All vertices carry packed ARGB.
enum {
    STRIP_6 = 3u << 18, GROUP = 1u << 23,
    TRANSLUCENT = 2u << SHINE_PCW_LIST_SHIFT,
    PUNCH_THROUGH = 4u << SHINE_PCW_LIST_SHIFT,
    CULL_CW = 3u << SHINE_ISP_CULL_SHIFT,
    DEPTH_GREATER = SHINE_ISP_DEPTH_GT << SHINE_ISP_DEPTH_SHIFT,
    MODULATE = 1u << 6, MODULATE_ALPHA = 3u << 6,
    MIP_BIAS_BASE = 4, MIP_BIAS_SHIFT = 8,
    UV_MIN_SHIFT = 3, UV_U_SHIFT = 3,
    SUPERSAMPLE = 1u << 12, BILINEAR = 1u << 13,
    CLAMP_V = 1u << 15, CLAMP_U = 1u << 16, FLIP_V = 1u << 17, FLIP_U = 1u << 18,
    USE_ALPHA = 1u << 20, NO_FOG = 2u << 22,
    DEST_ONE = 1u << 26, DEST_INVERSE_ALPHA = 5u << 26,
    SOURCE_ONE = 1u << 29, SOURCE_ALPHA = 4u << 29,
    VRAM_BYTES = 0x800000u, VRAM_MASK = VRAM_BYTES - 1u, VRAM_WORD_SHIFT = 3,
    PAL4_BANK_MAX = 63, PAL4_BANK_SHIFT = 21,
    PAL8_BANK_MAX = 3, PAL8_BANK_SHIFT = 25,
    LINEAR = 1u << 26, FORMAT_SHIFT = 27, VQ = 1u << 30, MIPMAPPED = 1u << 31
};

ShineMaterial shine_material_ex(const ShineTexture *texture, ShineBlend blend,
                                unsigned flags, int mip_bias)
{
    const unsigned supported = SHINE_DOUBLE_SIDED | SHINE_NEAREST | SHINE_FOG |
                               SHINE_UNLIT | SHINE_CLAMP_U | SHINE_CLAMP_V |
                               SHINE_NO_DEPTH_WRITE | SHINE_RECEIVE_SHADOW |
                               SHINE_FLIP_U | SHINE_FLIP_V |
                               SHINE_SUPERSAMPLE | SHINE_OFFSET_COLOR | SHINE_FLAT;
    if ((unsigned)blend > SHINE_ADD || (flags & ~supported) ||
        mip_bias < -3 || mip_bias > 3 ||
        ((flags & SHINE_RECEIVE_SHADOW) && blend == SHINE_CUTOUT) ||
        ((flags & SHINE_OFFSET_COLOR) && !texture))
        return (ShineMaterial){0};

    uint32_t command = SHINE_PCW_POLY | GROUP | STRIP_6;
    uint32_t depth = DEPTH_GREATER;
    uint32_t sampler = SOURCE_ONE;
    uint32_t storage = 0;
    if (blend != SHINE_OPAQUE) {
        command |= blend == SHINE_CUTOUT ? PUNCH_THROUGH : TRANSLUCENT;
        sampler = USE_ALPHA | SOURCE_ALPHA |
                  (blend == SHINE_ADD ? DEST_ONE : DEST_INVERSE_ALPHA);
    }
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
        size_t size = shine_image_format_size(texture->format, texture->width,
                                              texture->height, texture->levels,
                                              texture->vq);
        size_t offset = (size_t)(address & VRAM_MASK);
        if (!address || (address & 31) || !size || size > VRAM_BYTES - offset)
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
                   (blend == SHINE_OPAQUE ? MODULATE : MODULATE_ALPHA);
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
