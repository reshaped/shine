#ifndef SHINE_MATERIAL_H
#define SHINE_MATERIAL_H

#include <shine/texture.h>
#include <stdalign.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    void *vram;
    ShineTextureFormat format;
    uint16_t width, height;
    uint8_t levels;
    bool vq;
    bool target;          // Render targets use linear rows. Uploaded images are twiddled.
    uint8_t palette_bank; // 0..63 for SHINE_PAL4, 0..3 for SHINE_PAL8.
} ShineTexture;

typedef enum {
    SHINE_OPAQUE,
    SHINE_CUTOUT, // Punch through at the current alpha reference.
    SHINE_ALPHA,  // Straight alpha.
    SHINE_ADD     // Add the source color scaled by its alpha.
} ShineBlend;

enum {
    SHINE_DOUBLE_SIDED   = 1u << 0,
    SHINE_NEAREST        = 1u << 1,
    SHINE_FOG            = 1u << 2,  // Use the current PowerVR fog table.
    SHINE_UNLIT          = 1u << 3,  // Skip vertex lighting.
    SHINE_CLAMP_U        = 1u << 4,
    SHINE_CLAMP_V        = 1u << 5,
    SHINE_NO_DEPTH_WRITE = 1u << 6,
    SHINE_RECEIVE_SHADOW = 1u << 7,  // Cheap modifier shadows on opaque or blended surfaces.
    SHINE_FLIP_U         = 1u << 8,  // Mirror every odd U tile repeat.
    SHINE_FLIP_V         = 1u << 9,  // Mirror every odd V tile repeat.
    SHINE_SUPERSAMPLE    = 1u << 10, // Hardware anisotropic / supersampled filtering.
    SHINE_OFFSET_COLOR   = 1u << 11  // Enable additive oargb offset / rim / bump word.
};

// Preserve the header's 32-byte alignment when allocating material arrays.
// The header stores a VRAM address. Rebuild it if the texture moves.
typedef struct {
    alignas(32) uint32_t header[4];
    ShineBlend blend;
    unsigned flags;
} ShineMaterial;

// Pass NULL for vertex color alone. Defaults are glTF front faces,
// bilinear filtering, wrapping UVs, and depth writes. Invalid inputs,
// cutout shadows, untextured offsets, or VRAM overflow return header[0] == 0.
ShineMaterial shine_material(const ShineTexture *texture, ShineBlend blend,
                             unsigned flags);

// Optional mipmap D-bias adjustment in quarter-LOD steps (-3..+3, 0 = default 1.0).
ShineMaterial shine_material_ex(const ShineTexture *texture, ShineBlend blend,
                                unsigned flags, int mip_bias);

#ifdef __cplusplus
}
#endif

#endif
