#ifndef SHINE_TEXTURE_H
#define SHINE_TEXTURE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Pixel format values match bits 27 through 29 of the PowerVR texture control word.
typedef enum {
    SHINE_ARGB1555 = 0,
    SHINE_RGB565 = 1,
    SHINE_ARGB4444 = 2,
    SHINE_YUV422 = 3,
    SHINE_BUMP = 4,
    SHINE_PAL4 = 5,
    SHINE_PAL8 = 6
} ShineTextureFormat;

typedef struct {
    const uint8_t *data;
    size_t data_size; // Bytes to upload, including padding to a multiple of 32.
    ShineTextureFormat format;
    uint16_t width, height;
    uint8_t levels; // Includes the full-size image.
    bool vq;        // A 256-entry codebook precedes the 2x2 indices.
} ShineImage;

// Upload size in bytes, a multiple of 32, or zero for an invalid layout.
// Valid dimensions are powers of two in 8..1024. Mipmapped images must be
// square and include every level down to 1x1. SHINE_PAL4 and SHINE_PAL8
// can't be VQ.
size_t shine_image_format_size(ShineTextureFormat format, unsigned width,
                               unsigned height, unsigned levels, bool vq);

// Open a complete SHT1 file in place. Keep the file unchanged until upload
// finishes. data starts 32 bytes into the file, so a file on a 32-byte
// boundary can go by DMA. A failed call leaves *image unchanged.
//
// Copy data_size bytes from data to VRAM, then copy format, width, height,
// levels and vq to a ShineTexture.
//
// A .shp palette is a 32-byte header, then its colors. The header starts with
// "SHP1", a uint16_t count and a uint16_t format, which is 3 for ARGB8888.
bool shine_texture_open(ShineImage *image, const void *data, size_t size);

#ifdef __cplusplus
}
#endif

#endif
