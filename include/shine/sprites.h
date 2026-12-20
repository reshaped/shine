#ifndef SHINE_SPRITES_H
#define SHINE_SPRITES_H

#include <shine/material.h>
#include <sh4zam/shz_vector.h>

#ifdef __cplusplus
extern "C" {
#endif

// Pixel rectangle, reciprocal depth and normalized texture coordinates.
// Larger depth values cover smaller ones. Use white for untinted textures.
typedef struct {
    float x, y, width, height, depth;
    float u0, v0, u1, v1;
    uint32_t argb;
} ShineSprite;

// The frame copies the sprite and borrows the material. A nonpositive
// depth rejects a single sprite. Batches skip such items individually.
bool shine_draw_sprite(const ShineMaterial *material, ShineSprite sprite);

typedef struct {
    const ShineMaterial *material;
    const ShineSprite *items;
    size_t count;
} ShineSprites;

// A camera-facing square. Both the center and half-size are in world units.
typedef struct {
    shz_vec3_t position;
    float radius;
    uint32_t argb;
} ShineParticle;

typedef struct {
    const ShineMaterial *material;
    const ShineParticle *items;
    size_t count;
    float u0, v0, u1, v1; // Shared atlas rectangle. All zeros use the full image.
} ShineParticles;

// One submission per batch, in array order. Keep the batch, material and
// items unchanged until frame end. Sprites with nonpositive depth or size
// and particles behind the near plane are skipped. Flip UVs to mirror.
bool shine_draw_sprites(const ShineSprites *batch);
bool shine_draw_particles(const ShineParticles *batch);

#ifdef __cplusplus
}
#endif
#endif
