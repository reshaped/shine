#ifndef SHINE_TEXTURE_H
#define SHINE_TEXTURE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Pixel format values match bits 27 through 29 of the PowerVR texture control word. */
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
    size_t data_size; /* Bytes to upload, including padding to a multiple of 32. */
    ShineTextureFormat format;
    uint16_t width, height;
    uint8_t levels; /* Includes the full-size image. */
    bool vq;        /* A 256-entry codebook precedes the 2x2 indices. */
} ShineImage;

/* Upload size in bytes for a 16-bit format, or zero for an invalid layout.
 * Valid dimensions are powers of two in 8..1024. Results are multiples of 32.
 * Mipmapped images must be square and include every level down to 1x1. */
size_t shine_image_size(unsigned width, unsigned height, unsigned levels, bool vq);

/* Format-aware upload size in bytes (always a multiple of 32 when nonzero).
 * Rejects VQ with SHINE_PAL4 or SHINE_PAL8 and dimensions outside 8..1024. */
size_t shine_image_format_size(ShineTextureFormat format, unsigned width,
                               unsigned height, unsigned levels, bool vq);

/* Open a complete SHT1 file in place. Keep the file unchanged until upload
 * finishes. The 32-byte header preserves the file's alignment for transfers.
 * On failure the old view survives. */
bool shine_texture_open(ShineImage *image, const void *data, size_t size);

#ifdef __cplusplus
}
#endif

#endif
