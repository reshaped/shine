#ifndef SHINE_SPRITES_H
#define SHINE_SPRITES_H

#include <shine/material.h>
#include <sh4zam/shz_vector.h>

#ifdef __cplusplus
extern "C" {
#endif

// x and y are the top left corner in pixels, and the UVs are normalized. depth
// is 1/z, so larger is nearer. argb multiplies the texture.
typedef struct {
    float x, y, width, height, depth;
    float u0, v0, u1, v1;
    uint32_t argb;
} ShineSprite;

// The frame copies the sprite and borrows the material. A sprite with depth <=
// 0 is rejected, and shine_end then returns false.
bool shine_draw_sprite(const ShineMaterial *material, ShineSprite sprite);

typedef struct {
    const ShineMaterial *material;
    const ShineSprite *items;
    size_t count;
} ShineSprites;

// A square in world space that faces the camera. radius is half its side.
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

// Draw a batch in array order. It takes one place in the queue. Keep the
// batch, material and items unchanged until shine_end returns. Sprites with
// nonpositive depth or size and particles behind the near plane are skipped.
// Flip UVs to mirror.
bool shine_draw_sprites(const ShineSprites *batch);
bool shine_draw_particles(const ShineParticles *batch);

#ifdef __cplusplus
}
#endif
#endif
