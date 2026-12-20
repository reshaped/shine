// Local maps already cover duplicates within a block. Only representatives
// shared by different blocks need space in the per-instance cache.
#include "seams_priv.h"

enum {
    SEAM_LOCAL_BITS    = 7u,
    SEAM_LOCAL_MASK    = SHINE_BLOCK_VERTICES - 1u,
    SEAM_HIST_BUCKETS  = 256u,
    SEAM_SORT_BUFFERS  = 2u
};

_Static_assert(SHINE_BLOCK_VERTICES == (1u << SEAM_LOCAL_BITS),
               "seven bits per local index");
_Static_assert(alignof(uint32_t) <= 4 && alignof(ShinePoint) <= 4 &&
               alignof(shz_vec2_t) <= 4 && alignof(shz_vec3_t) <= 4,
               "directory and cache alignment");

size_t shine_seams_size(const ShineMesh *mesh)
{
    if (!mesh || !mesh->blocks || !mesh->data || !mesh->block_count ||
        mesh->block_count > SHINE_SEAM_SLOT_MASK)
        return 0;
    size_t count = 0;
    for (unsigned b = 0; b < mesh->block_count; ++b) {
        unsigned n = mesh->blocks[b].vertex_count;
        count += n;
        if (!n || n > SHINE_BLOCK_VERTICES || count > SHINE_SEAM_SLOT_MASK)
            return 0;
    }
    // Two directory offsets per block, two potential entries per vertex,
    // two sort buffers and a byte histogram.
    return (SHINE_SEAM_OFFSET_STRIDE * mesh->block_count + 1 +
            (SHINE_SEAM_OFFSET_STRIDE + SEAM_SORT_BUFFERS) * count +
            SEAM_HIST_BUCKETS) * sizeof(uint32_t);
}

static inline const uint8_t *triple(const ShineMesh *mesh, uint32_t ref,
                                    size_t stride, size_t field)
{
    const ShineBlock *block = mesh->blocks + (ref >> SEAM_LOCAL_BITS);
    return mesh->data + block->vertex_offset + (ref & SEAM_LOCAL_MASK) * stride + field;
}

// Stable byte passes keep equal triples ordered by block. The first and
// last references then tell us whether a group crosses a block boundary.
// Packed vertices share one grid across the whole file.
static uint32_t collect(const ShineMesh *mesh, const uint32_t *offsets,
                        uint32_t *entries, uint32_t *refs, uint32_t *temp,
                        uint32_t *histogram, bool normals)
{
    size_t stride = mesh->grid ? sizeof(ShinePackedVertex) : sizeof(ShineVertex);
    size_t key_offset = normals
        ? (mesh->grid ? offsetof(ShinePackedVertex, nx) : offsetof(ShineVertex, nx))
        : (mesh->grid ? offsetof(ShinePackedVertex, x) : offsetof(ShineVertex, x));
    size_t key_bytes = normals
        ? (mesh->grid ? 3 * sizeof(int8_t) : 3 * sizeof(float))
        : (mesh->grid ? 3 * sizeof(int16_t) : 3 * sizeof(float));
    unsigned count = 0;
    for (unsigned b = 0; b < mesh->block_count; ++b) {
        const ShineBlock *block = mesh->blocks + b;
        const uint8_t *map = normals ? shine_normal_map(mesh, block)
                                     : shine_position_map(mesh, block);
        for (unsigned i = 0; i < block->vertex_count; ++i) {
            if (!map || map[i] == i)
                refs[count++] = (b << SEAM_LOCAL_BITS) | i;
        }
    }

    for (size_t byte = 0; byte < key_bytes; ++byte) {
        for (unsigned i = 0; i < SEAM_HIST_BUCKETS; ++i)
            histogram[i] = 0;
        for (unsigned i = 0; i < count; ++i)
            ++histogram[triple(mesh, refs[i], stride, key_offset)[byte]];

        unsigned start = 0;
        for (unsigned i = 0; i < SEAM_HIST_BUCKETS; ++i) {
            unsigned n = histogram[i];
            if (n == count)
                break;
            histogram[i] = start;
            start += n;
        }
        if (!start)
            continue;
        for (unsigned i = 0; i < count; ++i) {
            uint8_t key = triple(mesh, refs[i], stride, key_offset)[byte];
            temp[histogram[key]++] = refs[i];
        }
        uint32_t *swap = refs;
        refs = temp;
        temp = swap;
    }

    uint32_t slots = 0;
    for (unsigned i = 0, end; i < count; i = end) {
        const uint8_t *key = triple(mesh, refs[i], stride, key_offset);
        end = i + 1;
        while (end < count) {
            const uint8_t *other = triple(mesh, refs[end], stride, key_offset);
            size_t byte = 0;
            while (byte < key_bytes && other[byte] == key[byte])
                ++byte;
            if (byte != key_bytes)
                break;
            ++end;
        }
        if ((refs[i] >> SEAM_LOCAL_BITS) == (refs[end - 1] >> SEAM_LOCAL_BITS))
            continue;
        for (unsigned j = i; j < end; ++j) {
            unsigned b = refs[j] >> SEAM_LOCAL_BITS, v = refs[j] & SEAM_LOCAL_MASK;
            entries[offsets[SHINE_SEAM_OFFSET_STRIDE * b + normals] + v] = slots;
        }
        ++slots;
    }
    return slots;
}

bool shine_seams_prepare(ShineSeams *out, const ShineMesh *mesh,
                         void *storage, size_t bytes)
{
    size_t size = shine_seams_size(mesh);
    if (!out || !size)
        return false;
    if (mesh->block_count == 1) {
        *out = (ShineSeams){.mesh = mesh};
        return true;
    }
    if (!storage || ((uintptr_t)storage & 3) || bytes < size)
        return false;

    uint32_t *offsets = storage;
    unsigned streams = SHINE_SEAM_OFFSET_STRIDE * mesh->block_count;
    offsets[0] = 0;
    for (unsigned i = 0; i < streams; ++i)
        offsets[i + 1] = offsets[i] + mesh->blocks[i / SHINE_SEAM_OFFSET_STRIDE].vertex_count;

    uint32_t *entries = offsets + streams + 1;
    uint32_t *refs = entries + offsets[streams];
    size_t count = offsets[streams] / SHINE_SEAM_OFFSET_STRIDE;
    uint32_t *temp = refs + count, *histogram = temp + count;
    for (unsigned i = 0; i < offsets[streams]; ++i)
        entries[i] = SHINE_SEAM_NO_SLOT;
    uint32_t positions = collect(mesh, offsets, entries, refs, temp, histogram, false);
    uint32_t normals = collect(mesh, offsets, entries, refs, temp, histogram, true);

    // Compact entries in place (kept <= j) and renumber slots in block order.
    // The high byte of each kept entry stores its local vertex index.
    for (unsigned i = 0; i < positions; ++i)
        refs[i] = SHINE_SEAM_NO_SLOT;
    for (unsigned i = 0; i < normals; ++i)
        temp[i] = SHINE_SEAM_NO_SLOT;
    unsigned next[2] = {0, 0};
    unsigned kept = 0;
    for (unsigned i = 0; i < streams; ++i) {
        uint32_t *remap = i & 1 ? temp : refs;
        unsigned start = offsets[i];
        offsets[i] = kept;
        for (unsigned j = start; j < offsets[i + 1]; ++j) {
            if (entries[j] == SHINE_SEAM_NO_SLOT)
                continue;
            uint32_t *slot = remap + entries[j];
            if (*slot == SHINE_SEAM_NO_SLOT)
                *slot = next[i & 1]++;
            entries[kept++] = ((j - start) << SHINE_SEAM_VERTEX_SHIFT) | *slot;
        }
    }
    offsets[streams] = kept;
    *out = (ShineSeams){
        .mesh = mesh,
        .bytes = kept ? (streams + 1 + kept) * sizeof(uint32_t) : 0,
        .cache_bytes = shine_seam_cache_bytes(positions, normals),
        .positions = positions,
        .normals = normals,
        .offsets = kept ? offsets : NULL,
        .entries = kept ? entries : NULL
    };
    return true;
}

bool shine_pipeline_reuse(ShinePipeline *p, const ShineSeams *seams,
                          void *cache, size_t bytes)
{
    if (!p)
        return false;
    p->seams = NULL;
    p->cache = NULL;
    if (!seams || !p->mesh || seams->mesh != p->mesh)
        return false;
    if (!seams->cache_bytes)
        return true;
    if (!cache || ((uintptr_t)cache & 3) || bytes < seams->cache_bytes)
        return false;

    // A caller can reuse the sort workspace after preparation. Only the
    // compact directory at the start of the buffer must stay intact.
    uintptr_t base = (uintptr_t)seams->offsets, start = (uintptr_t)cache;
    if (start < base ? base - start < seams->cache_bytes : start - base < seams->bytes)
        return false;

    unsigned char *raw = (unsigned char *)cache;
    // The next instance may have a different transform or lighting.
    // Clear just the validity bytes to avoid touching unused results.
    uint8_t *valid = raw + shine_seam_valid_offset(seams->positions, seams->normals);
    for (unsigned i = 0; i < seams->positions + seams->normals; ++i)
        valid[i] = 0;
    p->seams = seams;
    p->cache = raw;
    return true;
}
