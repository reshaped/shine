// Group influences by bone to keep one pose matrix in XMTRX across vertices.
// The output stays in bind order so every view can reuse the original strips.
#include <shine/skin.h>
#include <shine/transfer.h>
#include <sh4zam/shz_xmtrx.h>

enum Phase { RIGID, FIRST, ADD, LAST, PHASE_COUNT };
enum { SHINE_SKIN_ALIGNMENT = 4u };

typedef struct {
    uint32_t end[PHASE_COUNT];
} BoneRun;

// After the runs come the blend factors, their vertex indices and the rigid
// indices. RIGID counts into its own stream. FIRST, ADD and LAST share one.
struct ShineSkin {
    uint32_t bones;
    BoneRun runs[];
};

typedef struct {
    uint32_t bones, rigid, blended;
} Layout;

static size_t measure(const ShineWeights *weights, size_t count, Layout *layout)
{
    if (!weights || !count || count > UINT16_MAX)
        return 0;

    *layout = (Layout){0};
    for (size_t i = 0; i < count; ++i) {
        unsigned active = 0;
        for (unsigned j = 0; j < SHINE_MAX_WEIGHTS; ++j) {
            if (!weights[i].weight[j])
                continue;
            unsigned bone = weights[i].bone[j];
            if (bone >= layout->bones)
                layout->bones = bone + 1;
            ++active;
        }
        if (!active)
            return 0;
        if (active == 1)
            ++layout->rigid;
        else
            layout->blended += active;
    }
    return sizeof(ShineSkin) + layout->bones * sizeof(BoneRun) +
           layout->blended * (sizeof(float) + sizeof(uint16_t)) +
           layout->rigid * sizeof(uint16_t);
}

size_t shine_skin_size(const ShineWeights *weights, size_t count)
{
    Layout layout;
    return measure(weights, count, &layout);
}

// The lowest bone starts a sum and the highest finishes it. Break ties by
// slot so repeated indices work even when they all name the same bone.
static void group(BoneRun *runs, const ShineWeights *weights, size_t count,
                  float *factors, uint16_t *blended, uint16_t *rigid)
{
    for (size_t i = 0; i < count; ++i) {
        const ShineWeights *w = &weights[i];
        unsigned first = 0, last = 0, sum = 0;
        for (unsigned j = 0; j < SHINE_MAX_WEIGHTS; ++j) {
            if (!w->weight[j])
                continue;
            if (!sum || w->bone[j] < w->bone[first])
                first = j;
            if (!sum || w->bone[j] >= w->bone[last])
                last = j;
            sum += w->weight[j];
        }

        if (first == last) {
            unsigned slot = runs[w->bone[first]].end[RIGID]++;
            if (rigid)
                rigid[slot] = (uint16_t)i;
            continue;
        }

        float scale = factors ? shz_invf((float)sum) : 0.0f;
        for (unsigned j = 0; j < SHINE_MAX_WEIGHTS; ++j) {
            if (!w->weight[j])
                continue;
            enum Phase phase = j == first ? FIRST : j == last ? LAST : ADD;
            unsigned slot = runs[w->bone[j]].end[phase]++;
            if (factors) {
                blended[slot] = (uint16_t)i;
                factors[slot] = w->weight[j] * scale;
            }
        }
    }
}

const ShineSkin *shine_skin_prepare(void *storage, size_t bytes,
                                    const ShineWeights *weights, size_t count,
                                    size_t bone_count)
{
    Layout layout;
    size_t size = measure(weights, count, &layout);
    if (!size || !storage || ((uintptr_t)storage & (SHINE_SKIN_ALIGNMENT - 1u)) ||
        bytes < size || layout.bones > bone_count)
        return NULL;

    ShineSkin *skin = storage;
    skin->bones = layout.bones;
    for (unsigned b = 0; b < layout.bones; ++b)
        skin->runs[b] = (BoneRun){0};
    group(skin->runs, weights, count, NULL, NULL, NULL);

    // Turn each count into a write cursor. Filling the streams advances
    // the cursors to their final positions.
    unsigned rigid = 0, blended = 0;
    for (unsigned b = 0; b < layout.bones; ++b) {
        for (unsigned phase = RIGID; phase <= LAST; ++phase) {
            unsigned *cursor = phase == RIGID ? &rigid : &blended;
            unsigned n = skin->runs[b].end[phase];
            skin->runs[b].end[phase] = *cursor;
            *cursor += n;
        }
    }
    float *factors = (float *)(skin->runs + layout.bones);
    uint16_t *indices = (uint16_t *)(factors + blended);
    group(skin->runs, weights, count, factors, indices, indices + blended);
    return skin;
}

// Base transfers on whole-struct offsets to avoid stepping past scalar members.
static inline const void *vertex_field(const ShineVertex *v, size_t offset)
{
    return (const uint8_t *)v + offset;
}

static inline void *vertex_field_mut(ShineVertex *v, size_t offset)
{
    return (uint8_t *)v + offset;
}

// Each loop supplies a constant phase. Only the last contribution needs
// to normalize the sum. If the normals cancel, keep that bone's normal.
SHZ_FORCE_INLINE void transform(const ShineVertex *src, ShineVertex *dst,
                                float weight, enum Phase phase)
{
    shz_vec3_t p = shz_xmtrx_transform_point3(shine_load3(vertex_field(src, offsetof(ShineVertex, x))));
    shz_vec3_t n = shz_xmtrx_transform_vec3(shine_load3(vertex_field(src, offsetof(ShineVertex, nx))));
    if (phase == RIGID || phase == FIRST) {
        shz_vec2_t uv = shine_load2(vertex_field(src, offsetof(ShineVertex, u)));
        shine_store2(vertex_field_mut(dst, offsetof(ShineVertex, u)), uv.x, uv.y);
        dst->argb = src->argb;
    }
    if (phase != RIGID) {
        shz_vec3_t fallback = n;
        p = shz_vec3_scale(p, weight);
        n = shz_vec3_scale(n, weight);
        if (phase != FIRST) {
            p = shz_vec3_add(p, shine_load3(vertex_field(dst, offsetof(ShineVertex, x))));
            n = shz_vec3_add(n, shine_load3(vertex_field(dst, offsetof(ShineVertex, nx))));
        }
        if (phase == LAST)
            n = shz_vec3_normalize_or(n, fallback);
    }
    shine_store3(vertex_field_mut(dst, offsetof(ShineVertex, x)), p.x, p.y, p.z);
    shine_store3(vertex_field_mut(dst, offsetof(ShineVertex, nx)), n.x, n.y, n.z);
}

bool shine_skin(const ShineSkin *skin, const shz_mat4x4_t *pose,
                size_t bone_count, const ShineVertex *restrict bind,
                ShineVertex *restrict out)
{
    if (!skin || !pose || !bind || !out || bind == out ||
        skin->bones > bone_count)
        return false;

    const float *factors = (const float *)(skin->runs + skin->bones);
    const unsigned blend_entries = skin->runs[skin->bones - 1].end[LAST];
    const uint16_t *blended = (const uint16_t *)(factors + blend_entries);
    const uint16_t *rigid = blended + blend_entries;
    unsigned r = 0, i = 0;
    for (unsigned b = 0; b < skin->bones; ++b) {
        const BoneRun *run = &skin->runs[b];
        if (r == run->end[RIGID] && i == run->end[LAST])
            continue;

        shz_xmtrx_load_4x4(&pose[b]);
        for (; r < run->end[RIGID]; ++r) {
            unsigned v = rigid[r];
            transform(bind + v, out + v, 1.0f, RIGID);
        }
        for (; i < run->end[FIRST]; ++i) {
            unsigned v = blended[i];
            transform(bind + v, out + v, factors[i], FIRST);
        }
        for (; i < run->end[ADD]; ++i) {
            unsigned v = blended[i];
            transform(bind + v, out + v, factors[i], ADD);
        }
        for (; i < run->end[LAST]; ++i) {
            unsigned v = blended[i];
            transform(bind + v, out + v, factors[i], LAST);
        }
    }
    return true;
}
