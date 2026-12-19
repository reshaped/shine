#ifndef SHINE_SEAMS_H
#define SHINE_SEAMS_H

#include <shine/pipeline.h>

#ifdef __cplusplus
extern "C" {
#endif

/* A shared position saves a projection. A shared normal saves a light
 * evaluation. Directory entries name only self-mapped block representatives,
 * sorted by local vertex index. UVs and colors come from the current vertex. */
struct ShineSeams {
    const ShineMesh *mesh;
    size_t bytes, cache_bytes;
    uint32_t positions, normals;
    const uint32_t *offsets, *entries;
};

/* Peak storage for a mesh opened by shine_mesh_open. A slot index
 * reserves 24 bits, so meshes above 16,777,215 vertices return zero. */
size_t shine_seams_size(const ShineMesh *mesh);

/* Prepare once in separate, four-byte aligned storage. Single-block meshes
 * need no storage and accept NULL, 0. Keep mesh, data, and the first
 * out->bytes of storage unchanged for the directory's lifetime. */
bool shine_seams_prepare(ShineSeams *out, const ShineMesh *mesh,
                         void *storage, size_t bytes);

/* Call after each shine_pipeline_bind. Keep seams and a private, four-byte
 * aligned buffer of seams->cache_bytes alive until the next bind. The first
 * block to need a slot fills it. Empty directories need no buffer.
 * Failure leaves ordinary block projection enabled with reuse detached. */
bool shine_pipeline_reuse(ShinePipeline *pipeline, const ShineSeams *seams,
                          void *cache, size_t bytes);

#ifdef __cplusplus
}
#endif
#endif
