#ifndef SHINE_MATERIAL_H
#define SHINE_MATERIAL_H

#include <shine/texture.h>
#include <stdalign.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    // Its address in the 64-bit VRAM view, or an offset from
    // shine_hw_vram_alloc. A multiple of 32, and never zero. The texture
    // layout must give a nonzero shine_image_format_size.
    void *vram;
    ShineTextureFormat format;
    uint16_t width, height;
    uint8_t levels;       // Mipmap levels, counting the full-size image.
    bool vq;
    bool target;          // Linear RGB565, ARGB1555 or ARGB4444 render target; levels == 1 and !vq.
    uint8_t palette_bank; // 0..63 for SHINE_PAL4, 0..3 for SHINE_PAL8.
} ShineTexture;

typedef enum {
    SHINE_OPAQUE,
    SHINE_CUTOUT,         // Punch-through list. Pixels below the PowerVR's alpha reference are dropped.
    SHINE_ALPHA,          // Straight alpha.
    SHINE_ADD,            // Add the source color scaled by its alpha.
    SHINE_MULTIPLY,       // Multiply destination RGB by source RGB on the translucent list.
    SHINE_PUNCH_MULTIPLY  // As SHINE_MULTIPLY, on the punch-through list (no autosort) with SHINE_DEPTH_GEQUAL.
} ShineBlend;

enum {
    SHINE_DOUBLE_SIDED   = 1u << 0,
    SHINE_NEAREST        = 1u << 1,
    SHINE_FOG            = 1u << 2,  // Use the current PowerVR fog table.
    SHINE_UNLIT          = 1u << 3,  // Skip vertex lighting.
    SHINE_CLAMP_U        = 1u << 4,
    SHINE_CLAMP_V        = 1u << 5,
    SHINE_NO_DEPTH_WRITE = 1u << 6,
    SHINE_RECEIVE_SHADOW = 1u << 7,  // Darken inside shadow volumes. Not for punch-through blends.
    SHINE_FLIP_U         = 1u << 8,  // Mirror every second repeat of U.
    SHINE_FLIP_V         = 1u << 9,  // Mirror every second repeat of V.
    SHINE_SUPERSAMPLE    = 1u << 10, // Slower, and sharper on slanted surfaces.
    SHINE_OFFSET_COLOR   = 1u << 11, // Add a second color after texturing, for packets of your own.
    SHINE_FLAT           = 1u << 12, // Color each triangle by its last corner in the strip.
    SHINE_DEPTH_GEQUAL   = 1u << 13, // Pass at equal depth as well as nearer, for layered surfaces.
    SHINE_DECAL          = 1u << 14, // Blend texture RGB over vertex RGB by texture alpha, keeping vertex alpha.
    SHINE_SRC_ACCUM      = 1u << 15, // Read source blend input from the secondary tile accumulation buffer.
    SHINE_DST_ACCUM      = 1u << 16  // Use the secondary tile accumulation buffer as the blend destination.
};

// Allocate materials on 32-byte boundaries. A header holds the texture's VRAM
// address, so make a new material if the texture moves.
typedef struct {
    alignas(32) uint32_t header[4];
    ShineBlend blend;
    unsigned flags;
} ShineMaterial;

// Pass NULL for vertex color alone. With no flags: counterclockwise front
// faces, bilinear filtering, repeating UVs and depth writes. header[0] is 0 if
// an argument is invalid, a cutout asks for shadows, an untextured material
// asks for an offset color, or the texture runs past VRAM.
ShineMaterial shine_material(const ShineTexture *texture, ShineBlend blend,
                             unsigned flags);

// As shine_material, with the distance that picks a mipmap scaled by 1 +
// mip_bias / 4. mip_bias runs from -3 (sharper) to 3 (blurrier).
ShineMaterial shine_material_ex(const ShineTexture *texture, ShineBlend blend,
                                unsigned flags, int mip_bias);

#ifdef __cplusplus
}
#endif

#endif
