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

// A record is a vertex or a point, which is a vertex cut short before its UV.
_Static_assert(offsetof(ShineVertex, u) == SHINE_SKIN_POINT_FLOATS * sizeof(float),
               "A point must match the start of a vertex");

// Stride and phase are constants at every call, so their tests fold away.
// Only the last contribution needs to normalize the sum. If the normals
// cancel, keep that bone's normal.
SHZ_FORCE_INLINE void transform(const uint8_t *bind, uint8_t *out, size_t stride,
                                unsigned index, float weight, enum Phase phase)
{
    enum {
        NORMAL = offsetof(ShineVertex, nx),
        UV = offsetof(ShineVertex, u),
        ARGB = offsetof(ShineVertex, argb)
    };
    const uint8_t *src = bind + index * stride;
    uint8_t *dst = out + index * stride;
    shz_vec3_t p = shz_xmtrx_transform_point3(shine_load3(src));
    shz_vec3_t n = shz_xmtrx_transform_vec3(shine_load3(src + NORMAL));
    if (stride == sizeof(ShineVertex) && (phase == RIGID || phase == FIRST)) {
        shz_vec2_t uv = shine_load2(src + UV);
        shine_store2(dst + UV, uv.x, uv.y);
        *(uint32_t *)(dst + ARGB) = *(const uint32_t *)(src + ARGB);
    }
    if (phase != RIGID) {
        shz_vec3_t fallback = n;
        p = shz_vec3_scale(p, weight);
        n = shz_vec3_scale(n, weight);
        if (phase != FIRST) {
            p = shz_vec3_add(p, shine_load3(dst));
            n = shz_vec3_add(n, shine_load3(dst + NORMAL));
        }
        if (phase == LAST)
            n = shz_vec3_normalize_or(n, fallback);
    }
    shine_store3(dst, p.x, p.y, p.z);
    shine_store3(dst + NORMAL, n.x, n.y, n.z);
}

SHZ_FORCE_INLINE bool pose_records(const ShineSkin *skin, const shz_mat4x4_t *pose,
                                   size_t bone_count, const uint8_t *restrict bind,
                                   uint8_t *restrict out, size_t stride)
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
        for (; r < run->end[RIGID]; ++r)
            transform(bind, out, stride, rigid[r], 1.0f, RIGID);
        for (; i < run->end[FIRST]; ++i)
            transform(bind, out, stride, blended[i], factors[i], FIRST);
        for (; i < run->end[ADD]; ++i)
            transform(bind, out, stride, blended[i], factors[i], ADD);
        for (; i < run->end[LAST]; ++i)
            transform(bind, out, stride, blended[i], factors[i], LAST);
    }
    return true;
}

bool shine_skin(const ShineSkin *skin, const shz_mat4x4_t *pose,
                size_t bone_count, const ShineVertex *restrict bind,
                ShineVertex *restrict out)
{
    return pose_records(skin, pose, bone_count, (const uint8_t *)bind,
                        (uint8_t *)out, sizeof(ShineVertex));
}

bool shine_skin_points(const ShineSkin *skin, const shz_mat4x4_t *pose,
                       size_t bone_count, const float *restrict bind,
                       float *restrict out)
{
    return pose_records(skin, pose, bone_count, (const uint8_t *)bind,
                        (uint8_t *)out, SHINE_SKIN_POINT_FLOATS * sizeof(float));
}
