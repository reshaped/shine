#ifndef SHINE_SPLAT_H
#define SHINE_SPLAT_H

#include <shine/material.h>
#include <shine/pvr/tiles.h>
#include <sh4zam/shz_matrix.h>
#include <stdalign.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// A 256x256 ARGB4444 atlas of 256 pre-tinted 16x16 Gaussian cells lets a batch
// share one hardware sprite header. Cell edges are multiples of 1/16, which fit
// 16-bit sprite UVs without rounding.
enum {
    SHINE_SPLAT_ATLAS_SIDE = 256,
    SHINE_SPLAT_GRID       = 16,
    SHINE_SPLAT_CELL_SIDE  = 16,
    SHINE_SPLAT_CELLS      = SHINE_SPLAT_GRID * SHINE_SPLAT_GRID
};

// One 3D Gaussian ellipsoid. Each m[k][0..2] is a scaled principal axis, giving
// covariance sum_k m[k] * m[k]^T; flags and m[k][3] are unused. Put the most
// important splats first: max_per_tile drops later ones.
typedef struct {
    alignas(32) float x;
    float y, z;
    uint16_t cell; // 0..255 cell index in the 16x16 Gaussian atlas
    uint16_t flags;
    float m[3][4];
} ShineSplat;

#ifdef __cplusplus
static_assert(sizeof(ShineSplat) == 64, "Two SH-4 cache lines per splat");
#else
_Static_assert(sizeof(ShineSplat) == 64, "Two SH-4 cache lines per splat");
#endif

// Scratch record for one projected splat during depth presort.
typedef struct {
    alignas(32) float sx;
    float sy, inv_z;
    float ax, ay, bx, by;
    uint16_t cell;
    uint16_t next;
} ShineSplatRecord;

#ifdef __cplusplus
static_assert(sizeof(ShineSplatRecord) == 32, "One SH-4 cache line per record");
#else
_Static_assert(sizeof(ShineSplatRecord) == 32, "One SH-4 cache line per record");
#endif

typedef struct {
    const ShineMaterial *material;
    const ShineSplat *items;
    size_t count;
    const shz_mat4x4_t *transform; // NULL for world-space splats
    ShineSplatRecord *scratch;     // required when !disable_presort and count > 0
    size_t scratch_capacity;       // presort examines at most min(scratch_capacity, 65534) items
    float sigma_scale;             // quad radius in standard deviations; <= 0 uses 2.0f
    float max_radius_px;           // <= 0 defaults to 180.0f
    uint8_t max_per_tile;          // skip a splat if any covered tile has reached this load in this batch (0 disables; nonzero requires a view <= 1024x576)
    uint8_t presort_threshold;     // mark tiles reaching this load in this batch (0 uses 4)
    bool disable_presort;          // emit unsorted for hardware autosort; leaves presort_tiles unchanged
    ShinePvrTiles *presort_tiles;  // ORed with dense tiles after sorted emission, or NULL
} ShineSplatBatch;

// Build a Morton-twiddled 256x256 ARGB4444 atlas of 256 pre-tinted 16x16
// Gaussian falloff kernels with zeroed 1-texel borders. The 256 input colors
// must not overlap the destination atlas. sigma_extent <= 0 defaults to 2.0f.
void shine_splat_make_atlas(uint16_t *twiddled_256x256,
                            const uint16_t colors_argb4444[SHINE_SPLAT_CELLS],
                            float sigma_extent);

// Submit a splat batch to the open frame. Centers closer than max(view.near_z,
// 0.05) in view space are skipped. For a deferred draw, keep the batch,
// material, items and transform unchanged until shine_end returns. Keep scratch
// and any tile mask writable through that call. Presort updates the mask; it
// does not program the hardware. For a deferred hardware frame, call
// shine_hw_set_presort_tiles after shine_end returns and before
// shine_hw_end_scene. Pass only tiles where all translucent draws, including
// other batches, are in blend order; on CORE5, selecting any tile requires all
// translucent draws in the render to be in blend order.
bool shine_draw_splats(const ShineSplatBatch *batch);

#ifdef __cplusplus
}
#endif

#endif
