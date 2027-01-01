// SHT1 separates its 32-byte file header from the upload payload.
// Count the codebook and transfer padding in VRAM, but exclude the header.
#include <shine/texture.h>

enum {
    SHT1_HEADER_SIZE     = 32,
    SHT1_TRANSFER_SIZE   = 32,
    SHT1_WIDTH_OFFSET    = 4,
    SHT1_HEIGHT_OFFSET   = 6,
    SHT1_FORMAT_OFFSET   = 8,
    SHT1_LEVELS_OFFSET   = 9,
    SHT1_VQ_OFFSET       = 10,
    SHT1_RESERVED_OFFSET = 11,
    TEX_DIM_MIN          = 8,
    TEX_DIM_MAX          = 1024,
    PVR_MIP_PAD_16BIT    = 3,
    PVR_MIP_PAD_PAL8     = 11,
    PVR_MIP_PAD_2_4BIT   = 43,
    VQ_CODEBOOK_BYTES    = 256 * 8,
    VQ_TEXELS_PER_INDEX  = 4,
    PAL4_TEXELS_PER_BYTE = 2,
    TEXEL16_BYTES        = 2
};

static uint16_t read_le16(const uint8_t *p)
{
    return (uint16_t)((unsigned)p[0] | ((unsigned)p[1] << 8));
}

static bool valid_dimension(unsigned n)
{
    return n >= TEX_DIM_MIN && n <= TEX_DIM_MAX && (n & (n - 1)) == 0;
}

size_t shine_image_format_size(ShineTextureFormat format, unsigned width,
                               unsigned height, unsigned levels, bool vq)
{
    if ((unsigned)format > SHINE_PAL8 || !valid_dimension(width) || !valid_dimension(height))
        return 0;
    if (vq && (format == SHINE_PAL4 || format == SHINE_PAL8))
        return 0;

    size_t texels = (size_t)width * height;
    if (levels != 1) {
        if (width != height)
            return 0;

        // CLX2 pads before the 1x1 mip so 8x8 starts at byte 0x806 (VQ, 0x06 past the codebook), 0x20 (PAL4/PAL8), or 0x30 (16-bit).
        if (format == SHINE_PAL4)
            texels += PVR_MIP_PAD_2_4BIT;
        else if (format == SHINE_PAL8)
            texels += PVR_MIP_PAD_PAL8;
        else
            texels += PVR_MIP_PAD_16BIT;
        unsigned count = 1;
        for (unsigned side = width / 2; side; side /= 2) {
            texels += (size_t)side * side;
            ++count;
        }
        if (levels != count)
            return 0;
    }

    size_t bytes;
    if (vq)
        bytes = VQ_CODEBOOK_BYTES + texels / VQ_TEXELS_PER_INDEX;
    else if (format == SHINE_PAL4)
        bytes = (texels + PAL4_TEXELS_PER_BYTE - 1) / PAL4_TEXELS_PER_BYTE;
    else if (format == SHINE_PAL8)
        bytes = texels;
    else
        bytes = texels * TEXEL16_BYTES;
    return (bytes + SHT1_TRANSFER_SIZE - 1) / SHT1_TRANSFER_SIZE * SHT1_TRANSFER_SIZE;
}

bool shine_texture_open(ShineImage *image, const void *data, size_t size)
{
    const uint8_t *header = data;
    if (!image || !header || size < SHT1_HEADER_SIZE)
        return false;
    if (header[0] != 'S' || header[1] != 'H' || header[2] != 'T' || header[3] != '1')
        return false;

    uint16_t width = read_le16(header + SHT1_WIDTH_OFFSET);
    uint16_t height = read_le16(header + SHT1_HEIGHT_OFFSET);
    uint8_t format = header[SHT1_FORMAT_OFFSET];
    uint8_t levels = header[SHT1_LEVELS_OFFSET];
    uint8_t vq = header[SHT1_VQ_OFFSET];
    if (format > SHINE_PAL8 || vq > 1)
        return false;
    size_t bytes = shine_image_format_size((ShineTextureFormat)format, width, height,
                                           levels, vq != 0);
    if (!bytes || bytes != size - SHT1_HEADER_SIZE)
        return false;
    for (unsigned i = SHT1_RESERVED_OFFSET; i < SHT1_HEADER_SIZE; ++i) {
        if (header[i] != 0)
            return false;
    }

    *image = (ShineImage){
        .data = header + SHT1_HEADER_SIZE,
        .data_size = bytes,
        .format = (ShineTextureFormat)format,
        .width = width,
        .height = height,
        .levels = levels,
        .vq = vq != 0
    };
    return true;
}
