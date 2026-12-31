// Keep each draw's projected matrix at half scale. Add two for the
// midpoint or apply to_between if there is no previous matrix.
// Add this tick's matrix to itself for the final picture.
#include <shine/tick.h>
#include "stream_send.h"
#include <shine/pvr/sq.h>
#include <sh4zam/shz_mem.h>
#include <sh4zam/shz_scalar.h>
#include <sh4zam/shz_xmtrx.h>

enum { LINE = 32, PACKET = 32, MATRIX = sizeof(shz_mat4x4_t) };
enum { STREAM, POINTS, PACKETS };
enum { CUT_PACKETS = 4 }; // maximum per clipped triangle, budgeted per corner

typedef struct {
    const shz_mat4x4_t *matrix; // this tick's projected matrix
    const shz_mat4x4_t *past;   // add to matrix for the midpoint, null for to_between
    const ShineStreamRun *runs;
    const void *shades;
    union {
        const ShineStreamRun *cut; // null for an absent or empty cut list
        const float *points;
        const uint32_t *packets;
    };
    ShinePointsPlace *places;
    uint16_t stride, count;
    uint8_t kind, list;
    bool is_linked, may_be_near;
} Record;

// The meshes with a key in one tick.
typedef struct {
    uint64_t *keys;
    shz_mat4x4_t *matrices;
    uint16_t *slots; // zero if empty, otherwise one plus the index into both arrays
    unsigned count;
} Keys;

// The caller's arena starts with this state.
typedef struct ShineTickState {
    ShineStreamLens half_lens; // full culling planes, half the projection
    shz_mat4x4_t unproject;    // inverse of half_lens.projection
    shz_mat4x4_t world_to_view;

    // Map this tick's matrix to the midpoint when only the camera moves.
    shz_mat4x4_t to_between;

    bool has_begun;
    bool same_camera;     // both pictures have this tick's camera
    Keys keys, past_keys; // of this tick and of the last
    unsigned most_keys, slot_shift;

    // A refusal clears matrix so dependent draws fail too.
    const shz_mat4x4_t *matrix, *past_matrix;
    const shz_mat4x4_t *stream_past; // points sharing this camera keep the plain mean

    // Only the next draw can use the correction, and only for a stream
    // with its own camera and the same key. Zero means none is pending.
    // Allocating a matrix now could overwrite runs the caller is filling.
    uint64_t turn_key;
    shz_mat4x4_t corrected_camera;

    char *start, *free;    // lists and matrices go up from start
    Record *records, *end; // records go down from end
    uint32_t list_bytes[SHINE_HW_LIST_COUNT], list_left[SHINE_HW_LIST_COUNT];
} State;

#ifdef __sh__
_Static_assert(sizeof(Record) == LINE, "a record fills a cache line");
_Static_assert(sizeof(State) <= 16 * LINE, "tick state fits in 16 cache lines");
#endif

static size_t whole_lines(size_t bytes)
{
    return (bytes + LINE - 1) & ~(size_t)(LINE - 1);
}

static void *take(State *state, size_t bytes)
{
    void *at = state->free;
    state->free += whole_lines(bytes);
    return at;
}

static size_t room(const State *state)
{
    return (size_t)((char *)state->records - state->free);
}

static size_t slot_count(unsigned slot_shift)
{
    return (size_t)(UINT32_MAX >> slot_shift) + 1;
}

static unsigned shift_for(unsigned most_keys)
{
    unsigned shift = 31;
    while (slot_count(shift) < 2 * most_keys) // so that at least half are empty
        --shift;
    return shift;
}

static size_t fixed_size(unsigned most_keys, unsigned shift)
{
    size_t slots = whole_lines(slot_count(shift) * sizeof(uint16_t));
    size_t keys = whole_lines(most_keys * sizeof(uint64_t));
    return whole_lines(sizeof(State)) + 2 * (slots + keys + most_keys * MATRIX);
}

size_t shine_tick_size(unsigned most_keys, size_t records)
{
    if (most_keys >= UINT16_MAX)
        return 0;
    size_t fixed = fixed_size(most_keys, shift_for(most_keys));
    if (records > (SIZE_MAX - fixed - (LINE - 1)) / sizeof(Record))
        return 0;
    return fixed + whole_lines(records * sizeof(Record));
}

bool shine_tick_init(ShineTick *tick, void *memory, size_t bytes, unsigned most_keys,
                     const uint32_t list_bytes[SHINE_HW_LIST_COUNT])
{
    if (most_keys >= UINT16_MAX)
        return false;
    unsigned slot_shift = shift_for(most_keys);
    if (fixed_size(most_keys, slot_shift) > bytes)
        return false;

    State *state = memory;
    *state = (State){
        .most_keys = most_keys,
        .slot_shift = slot_shift,
        .free = (char *)memory + whole_lines(sizeof(State)),
    };
    *tick = (ShineTick){.state = state};
    Keys *both[2] = {&state->keys, &state->past_keys};
    for (unsigned i = 0; i < 2; ++i) {
        both[i]->matrices = take(state, most_keys * MATRIX);
        both[i]->keys = take(state, most_keys * sizeof(uint64_t));
        both[i]->slots = take(state, slot_count(slot_shift) * sizeof(uint16_t));
    }
    state->start = state->free;
    state->records = state->end = (Record *)((char *)memory + (bytes & ~(size_t)(LINE - 1)));
    // Consecutive records for one list can go straight to the TA
    // in a single burst. That can be the whole list.
    for (unsigned i = 0; i < SHINE_HW_LIST_COUNT; ++i) {
        uint32_t most = SHINE_SQ_TA_BURST_BYTES;
        state->list_bytes[i] = list_bytes[i] < most ? list_bytes[i] : most;
    }
    return true;
}

static void forget(Keys *keys, unsigned slot_shift)
{
    keys->count = 0;
    shz_memset8(keys->slots, 0, whole_lines(slot_count(slot_shift) * sizeof(uint16_t)));
}

static bool is_same(const shz_mat4x4_t *a, const shz_mat4x4_t *b)
{
    for (unsigned i = 0; i < 16; ++i)
        if (a->elem[i] != b->elem[i])
            return false;
    return true;
}

// The lens projects (x, y, z, 1) to (0, px * z, py * z, z). Preserve
// the 1 in the unused first component so the projection is invertible
// before halving the matrix.
static shz_mat4x4_t half_of(const shz_mat4x4_t *projection)
{
    shz_mat4x4_t half = *projection;
    half.col[3].x = 1.0f;
    for (unsigned i = 0; i < 16; ++i)
        half.elem[i] *= 0.5f;
    return half;
}

static shz_mat4x4_t unproject_of(const shz_mat4x4_t *half)
{
    const shz_vec4_t scale_x = half->col[0], scale_y = half->col[1], middle = half->col[2];
    float x = 1.0f / scale_x.y, y = 1.0f / scale_y.z;
    shz_mat4x4_t back;
    back.col[0] = shz_vec4_init(0.0f, 0.0f, 0.0f, 2.0f);
    back.col[1] = shz_vec4_init(x, 0.0f, 0.0f, 0.0f);
    back.col[2] = shz_vec4_init(0.0f, y, 0.0f, 0.0f);
    back.col[3] = shz_vec4_init(-2.0f * x * middle.y, -2.0f * y * middle.z, 2.0f, 0.0f);
    return back;
}

// Upper bound on the length of a transformed unit vector. The bound
// is exact for orthogonal columns.
static float longest(const shz_mat4x4_t *m)
{
    shz_vec3_t x = m->col[0].xyz, y = m->col[1].xyz, z = m->col[2].xyz;
    float xy = shz_fabsf(shz_vec3_dot(x, y)), yz = shz_fabsf(shz_vec3_dot(y, z));
    float zx = shz_fabsf(shz_vec3_dot(z, x));
    return shz_sqrtf(shz_fmaxf(shz_vec3_dot(x, x) + xy + zx,
                               shz_fmaxf(shz_vec3_dot(y, y) + xy + yz,
                                         shz_vec3_dot(z, z) + yz + zx)));
}

// Prepare the midpoint transform and motion bounds. If the change of
// camera or lens requires a cut, return false. Discard to_between in
// that case. The motion bounds stay at zero.
static bool find_change(ShineTick *tick, const shz_mat4x4_t *world_to_view)
{
    State *state = tick->state;
    // Project this tick's view through the previous camera and lens.
    shz_mat4x4_t change;
    shz_mat4x4_inverse_rigid(world_to_view, &change);
    shz_xmtrx_load_4x4(&state->half_lens.projection);
    shz_xmtrx_apply_4x4(&state->world_to_view);
    shz_xmtrx_apply_4x4(&change);
    shz_xmtrx_store_4x4(&change);

    shz_xmtrx_load_apply_4x4(&change, &state->unproject);
    shz_xmtrx_store_4x4(&state->to_between);
    for (unsigned i = 0; i < 4; ++i)
        state->to_between.elem2D[i][i] += 1.0f;

    // Undo the last tick's projection with this tick's unproject.
    // A change of lens acts as a stretch in view space.
    shz_xmtrx_load_apply_4x4(&state->unproject, &change);
    shz_xmtrx_store_4x4(&change);
    for (unsigned i = 0; i < 3; ++i)
        change.elem2D[i][i] -= 1.0f;

    // A point p moves by at most move + turn * |p| in the midpoint
    // picture. With a fixed lens a 60-degree turn about a coordinate
    // axis gives turn = 0.5. Other axes can give a larger bound.
    float move = 0.5f * shz_vec3_magnitude(change.col[3].xyz), turn = 0.5f * longest(&change);
    if (turn > 0.5f)
        return false;

    // For a midpoint position q, let d = |p - q|. Since |p| <= |q| + d,
    // d <= (move + turn * |q|) / (1 - turn). This bound also covers
    // the midpoint eye (q = 0) used in the plane tests.
    float back = shz_invf(1.0f - turn);
    tick->max_move = back * move;
    tick->max_turn = back * turn;
    return true;
}

void shine_tick_begin(ShineTick *tick, const ShineWorldView *view,
                      const shz_mat4x4_t *world_to_view, bool is_cut)
{
    State *state = tick->state;
    const ShineStreamLens lens = shine_stream_lens(view);
    shz_mat4x4_t half = half_of(&lens.projection);
    state->unproject = unproject_of(&half);
    tick->max_move = tick->max_turn = 0.0f;
    is_cut = is_cut || !state->has_begun;
    state->same_camera = is_cut || (is_same(&half, &state->half_lens.projection) &&
                                   is_same(world_to_view, &state->world_to_view));
    if (!state->same_camera && !find_change(tick, world_to_view))
        is_cut = state->same_camera = true;
    state->half_lens = lens;
    state->half_lens.projection = half;
    state->world_to_view = *world_to_view;
    state->has_begun = true;

    Keys oldest = state->past_keys;
    state->past_keys = state->keys;
    state->keys = oldest;
    forget(&state->keys, state->slot_shift);
    if (is_cut)
        forget(&state->past_keys, state->slot_shift);

    state->free = state->start;
    state->records = state->end;
    state->matrix = NULL;
    state->turn_key = 0;
    for (unsigned i = 0; i < SHINE_HW_LIST_COUNT; ++i)
        state->list_left[i] = state->list_bytes[i];
}

// The slot that has a key, or the empty one where the key goes.
static uint16_t *slot_of(const Keys *keys, unsigned slot_shift, uint64_t key)
{
    // Mix both halves into the high bits so consecutive keys and aligned
    // addresses spread across the table.
    uint32_t hash = (uint32_t)key * 0x9e3779b1u + (uint32_t)(key >> 32) * 0x85ebca77u;
    for (uint32_t i = hash >> slot_shift;; i = (i + 1) & (UINT32_MAX >> slot_shift)) {
        uint16_t *slot = &keys->slots[i];
        if (!*slot || keys->keys[*slot - 1] == key)
            return slot;
    }
}

// Return the previous tick's matrix for key, or null if it has none.
static const shz_mat4x4_t *past_of(const State *state, uint64_t key)
{
    unsigned slot = key ? *slot_of(&state->past_keys, state->slot_shift, key) : 0;
    return slot ? &state->past_keys.matrices[slot - 1] : NULL;
}

// Cramer's rule gives the eye times the determinant w without a
// division. For a flattened mesh w is zero apart from rounding.
static shz_vec4_t eye_of(const shz_mat4x4_t *camera)
{
    shz_vec3_t x = camera->col[0].xyz, y = camera->col[1].xyz, z = camera->col[2].xyz;
    shz_vec3_t middle = camera->col[3].xyz, yz = shz_vec3_cross(y, z);
    shz_vec3_t xm = shz_vec3_cross(x, middle);
    return shz_vec4_init(-shz_vec3_dot(middle, yz), -shz_vec3_dot(z, xm), shz_vec3_dot(y, xm),
                         shz_vec3_dot(x, yz));
}

// For a fast turn, replace the old axes so their mean with this tick's
// axes gives half the rotation at this tick's scale. Above about 150
// degrees use this tick's axes for both. Leave the translation alone.
// The columns of last are for (1, x, y, z), so its axes start at 1.
// Return false without changing last if the checks fail.
static bool keep_size(const shz_mat4x4_t *camera, float determinant, shz_mat4x4_t *last)
{
    shz_vec4_t *axes = &last->col[1];
    float squares[3], dots[3];
    bool may_turn_far = false;
    for (unsigned i = 0; i < 3; ++i) {
        shz_vec3_t now = camera->col[i].xyz;
        squares[i] = shz_vec3_dot(now, now);
        dots[i] = shz_vec3_dot(now, axes[i].xyz);
        // Over 60 degrees the three axis cosines sum to less than 2.
        // At least one is below 2/3. Even at the largest allowed scale
        // ratio, (2/3) * sqrt(1.125) < 0.71.
        may_turn_far |= dots[i] < 0.71f * squares[i];
    }
    if (!may_turn_far)
        return false;

    // Keep the linear blend if the axes change length too much or
    // stray too far from right angles, as in a flattened shadow.
    // The size bounds also keep products of squared lengths in range.
    float trace = 0.0f;
    shz_vec3_t sums[3];
    for (unsigned i = 0; i < 3; ++i) {
        float square = shz_vec3_dot(axes[i].xyz, axes[i].xyz);
        if (squares[i] < 0x1p-56f || squares[i] > 0x1p56f ||
            shz_fabsf(square - squares[i]) > 0.125f * squares[i])
            return false;
        unsigned j = (i + 1) % 3;
        float limit = 0.01f * shz_fminf(squares[i], squares[j]);
        if (shz_fabsf(shz_vec3_dot(axes[i].xyz, axes[j].xyz)) > limit ||
            shz_fabsf(shz_vec3_dot(camera->col[i].xyz, camera->col[j].xyz)) > limit)
            return false;
        float inverse = shz_inv_sqrtf_fsrra(square * squares[i]);
        trace += dots[i] * inverse;
        shz_vec3_t old = shz_vec3_scale(axes[i].xyz, squares[i] * inverse);
        sums[i] = shz_vec3_add(camera->col[i].xyz, old);
    }
    // The trace of a rotation is 1 + 2 cos(angle). Allow for rounding at
    // 60 and 150 degrees so a wheel turning by either angle every tick
    // doesn't switch back and forth as its axes come around.
    const float rounding = 0x1p-18f;
    if (trace >= 2.0f - rounding)
        return false;
    // A change of winding is no rotation.
    float old_det = shz_vec3_dot(axes[0].xyz, shz_vec3_cross(axes[1].xyz, axes[2].xyz));
    if ((old_det < 0.0f) != (determinant < 0.0f))
        return false;
    if (trace < -0.7320508f - rounding) { // 1 - sqrt(3) at 150 degrees
        for (unsigned i = 0; i < 3; ++i)
            axes[i].xyz = camera->col[i].xyz;
        return true;
    }

    // The mean M of two rotations turns halfway but shrinks both directions
    // across the axle by c, the cosine of half the angle. Its cofactor matrix
    // turns just as far and scales by (c, c, c*c) in that frame. So
    // (c M + cofactor(M)) / (c (1 + c)) keeps all three lengths.
    //
    // Subtract this tick's axis from twice the corrected mean to get
    // the old axis to use. The signed determinant and squared length
    // give the cross product the scale and sign of axis i.
    float c = shz_sqrtf(0.25f * (1.0f + trace));
    float scale = shz_invf(c * (1.0f + c));
    float cross_scale = 0.5f * scale / determinant;
    for (unsigned i = 0; i < 3; ++i) {
        shz_vec3_t cross = shz_vec3_cross(sums[(i + 1) % 3], sums[(i + 2) % 3]);
        shz_vec3_t twice = shz_vec3_add(shz_vec3_scale(sums[i], c * scale),
                                        shz_vec3_scale(cross, cross_scale * squares[i]));
        axes[i].xyz = shz_vec3_sub(twice, camera->col[i].xyz);
    }
    return true;
}

ShineStreamView shine_tick_view(ShineTick *tick, const shz_mat4x4_t *camera, uint64_t key)
{
    State *state = tick->state;
    ShineStreamView view =
        shine_stream_view(camera, &state->half_lens, tick->max_move, tick->max_turn);
    const shz_mat4x4_t *past = past_of(state, key);
    state->turn_key = 0;
    if (!past)
        return view;

    // Adding step to this tick's camera gives the midpoint camera
    // through this tick's lens. The saved matrix acts on (1, x, y, z),
    // so its translation is in the first column.
    shz_mat4x4_t last, step, between;
    shz_xmtrx_load_apply_4x4(&state->unproject, past);
    shz_xmtrx_store_4x4(&last);
    if (keep_size(camera, view.eye.w, &last)) {
        state->turn_key = key;
        state->corrected_camera = (shz_mat4x4_t){
            .col = {last.col[1], last.col[2], last.col[3], last.col[0]},
        };
    }
    for (unsigned c = 0; c < 4; ++c) {
        for (unsigned r = 0; r < 3; ++r) {
            step.elem2D[c][r] = 0.5f * (last.elem2D[(c + 1) % 4][r] - camera->elem2D[c][r]);
            between.elem2D[c][r] = camera->elem2D[c][r] + step.elem2D[c][r];
        }
        step.elem2D[c][3] = 0.0f;
    }

    // Bound displacement by the translation plus the largest stretch
    // of step times the distance from the grid center to a grid corner.
    const float grid_reach = 0x1p15f * 1.7321f;
    float turn = longest(&step);
    view.max_turn = 0.0f;
    view.max_move = shz_vec3_magnitude(step.col[3].xyz) + grid_reach * turn;

    // A small motion of the mesh can move the eye far enough to expose
    // a back face. The midpoint camera maps its eye to the origin, so
    // applying step to that eye gives its displacement up to sign.
    //
    // Even with a still eye, reversing winding swaps which side shows. Both
    // determinants must have the same sign, clear of what rounding can leave
    // when a camera flattens the mesh. stretch + turn bounds the length
    // of a unit vector transformed by either camera.
    shz_vec4_t eye = eye_of(&between);
    float span = view.stretch + turn;
    float limit = shz_fmaxf(0x1p-18f * span * span * span, 0x1p-126f);
    if ((view.eye.w > limit && eye.w > limit) || (view.eye.w < -limit && eye.w < -limit)) {
        // Use division directly. shz_divf squares its denominator, which
        // can underflow for a small grid.
        shz_xmtrx_load_4x4(&step);
        eye = shz_vec4_scale(eye, 1.0f / shz_fabsf(eye.w));
        float eye_move = shz_vec3_magnitude(shz_xmtrx_transform_vec4(eye).xyz);
        if (eye_move < 0.5f * shz_vec3_magnitude(camera->col[3].xyz)) {
            view.max_move = shz_fmaxf(view.max_move, eye_move);
            return view;
        }
    }

    // Leave back-face culling to the TA. Enlarging max_move to cover
    // a distant eye could send the entire mesh through the clipper.
    view.eye = shz_vec4_init(0.0f, 0.0f, 0.0f, 0.0f);
    view.shrink = 1.0f;
    return view;
}

ShineStreamRun *shine_tick_runs(ShineTick *tick, size_t runs)
{
    State *state = tick->state;
    size_t left = room(state), fixed = sizeof(Record);
    if (runs && left >= fixed && runs <= ((left - fixed) / LINE * LINE) / sizeof(ShineStreamRun))
        return (ShineStreamRun *)state->free;
    state->matrix = NULL;
    state->turn_key = 0;
    return NULL;
}

typedef struct {
    size_t runs; // includes the end marker
    size_t headers, corners;
} Count;

// The SH-4 loops load their first corners before testing for the end of
// the run. They reach it only in whole steps. Check each span separately
// while counting, since the public run type holds either kind of corner.
static inline Count count_runs(const ShineStreamRun *runs, size_t stride, size_t minimum)
{
    const size_t most = SHINE_SQ_TA_BURST_BYTES / PACKET;
    // One header beyond any list's budget makes reserve reject the draw.
    const Count refused = {.headers = most + 1};
    Count count = {.runs = 1};
    for (; runs->first; ++runs, ++count.runs) {
        if (SHZ_UNLIKELY(count.runs > most))
            return refused;
        if (!runs->end) {
            ++count.headers;
            continue;
        }
        size_t bytes = (size_t)((const char *)runs->end - (const char *)runs->first);
        size_t corners = bytes / stride;
        if (SHZ_UNLIKELY(corners < minimum || corners * stride != bytes ||
                         corners > most - count.corners))
            return refused;
        count.corners += corners;
    }
    return count;
}

// A tint needs a writable list to point the runs at the new headers.
static bool keeps_runs(const State *state, const ShineTickDraw *draw)
{
    return draw->color || (const char *)draw->runs == state->free;
}

static inline size_t kept_size(Count count, const float *color)
{
    return whole_lines(count.runs * sizeof(ShineStreamRun)) + (color ? count.headers * LINE : 0);
}

static const ShineStreamRun *keep(State *state, const ShineStreamRun *runs, size_t count,
                                  const float *color)
{
    ShineStreamRun *kept = take(state, count * sizeof(ShineStreamRun));
    if (kept != runs)
        for (size_t i = 0; i < count; ++i)
            kept[i] = runs[i];
    if (color)
        for (ShineStreamRun *run = kept; run->first; ++run) {
            if (run->end)
                continue;
            const uint32_t *header = run->first;
            uint32_t *colored = take(state, LINE);
            shz_dcache_alloc_line(colored);
            for (unsigned i = 0; i < 4; ++i) {
                colored[i] = header[i];
                colored[4 + i] = shine_f32_bits(color[i] * shine_bits_f32(header[4 + i]));
            }
            run->first = colored;
        }
    return kept;
}

static bool has_room(const State *state, ShineHwList list, size_t packets, size_t bytes)
{
    return (unsigned)list < SHINE_HW_LIST_COUNT && bytes <= room(state) &&
           packets <= state->list_left[list] / PACKET;
}

static void take_packets(State *state, ShineHwList list, size_t packets)
{
    state->list_left[list] -= (uint32_t)(packets * PACKET);
}

// Only the first accepted camera for a nonzero key goes into the table.
static uint16_t *new_slot(const State *state, const ShineTickDraw *draw)
{
    if (!draw->camera || !draw->key)
        return NULL;
    uint16_t *slot = slot_of(&state->keys, state->slot_shift, draw->key);
    return *slot ? NULL : slot;
}

// Charge the list only if the entire draw fits. bytes includes any
// correction but excludes this tick's matrix, which may have a slot
// in the key table. A refusal breaks the chain of dependent draws.
static bool reserve(State *state, const ShineTickDraw *draw, const uint16_t *slot, bool is_linked,
                    size_t packets, size_t bytes)
{
    bool fits = state->matrix || (draw->camera && !is_linked);
    if (slot)
        fits = fits && state->keys.count < state->most_keys;
    else if (draw->camera)
        bytes += MATRIX;
    if (!fits || !has_room(state, draw->list, packets, bytes)) {
        state->matrix = NULL;
        return false;
    }
    take_packets(state, draw->list, packets);
    return true;
}

// Without a camera, reuse the previous draw's matrices. Otherwise
// keep this tick's matrix and look up the previous one by key.
// Only a matrix with a slot can be found by key next tick.
static void set_matrix(State *state, const ShineTickDraw *draw, uint16_t *slot, bool turned)
{
    if (!draw->camera)
        return;
    shz_mat4x4_t *matrix;
    if (slot) {
        Keys *keys = &state->keys;
        keys->keys[keys->count] = draw->key;
        matrix = &keys->matrices[keys->count];
        *slot = (uint16_t)++keys->count;
    } else {
        matrix = take(state, MATRIX);
    }
    shine_stream_camera(draw->camera, &state->half_lens);
    shz_xmtrx_store_aligned32_4x4(matrix);
    state->matrix = matrix;
    state->past_matrix = past_of(state, draw->key);
    if (!state->past_matrix && state->same_camera) // treat the mesh as still
        state->past_matrix = matrix;
    state->stream_past = state->past_matrix;
    if (turned) {
        shz_mat4x4_t *past = take(state, MATRIX);
        shine_stream_camera(&state->corrected_camera, &state->half_lens);
        shz_xmtrx_store_aligned32_4x4(past);
        state->stream_past = past;
    }
}

// A record fills a cache line on SH-4. The caller overwrites the whole
// line, so allocating it needn't read memory.
static Record *next_record(State *state)
{
    Record *record = --state->records;
    shz_dcache_alloc_line(record);
    return record;
}

bool shine_tick_stream(ShineTick *tick, const ShineTickDraw *draw, const ShineStreamRun *cut,
                       const void *shades)
{
    State *state = tick->state;
    const ShineStreamRun *runs = draw->runs;
    uint16_t *slot = new_slot(state, draw);
    bool has_cut = cut && cut->first;
    bool turned = draw->camera && state->turn_key && state->turn_key == draw->key;
    state->turn_key = 0;
    size_t bytes = turned ? MATRIX : 0;
    if (!runs->first && !has_cut) {
        if (!reserve(state, draw, slot, false, 0, bytes))
            return false;
        set_matrix(state, draw, slot, turned);
        return true;
    }

    bool keeps = keeps_runs(state, draw);
    Count count = count_runs(runs, sizeof(ShineStreamCorner), 2), cut_count = {0};
    size_t packets = count.headers + count.corners;
    bytes += sizeof(Record) + (keeps ? kept_size(count, draw->color) : 0);
    if (has_cut) {
        cut_count = count_runs(cut, sizeof(ShineStreamCorner), 2);
        packets += cut_count.headers + CUT_PACKETS * cut_count.corners;
        bytes += kept_size(cut_count, draw->color);
    }
    if (!reserve(state, draw, slot, false, packets, bytes))
        return false;
    if (keeps)
        runs = keep(state, runs, count.runs, draw->color);
    cut = has_cut ? keep(state, cut, cut_count.runs, draw->color) : NULL;
    set_matrix(state, draw, slot, turned);
    *next_record(state) = (Record){
        .matrix = state->matrix,
        .past = state->stream_past,
        .runs = runs,
        .cut = cut,
        .shades = shades,
        .kind = STREAM,
        .list = (uint8_t)draw->list,
    };
    return true;
}

bool shine_tick_points(ShineTick *tick, const ShineTickDraw *draw, const ShineTickPoints *points)
{
    State *state = tick->state;
    state->turn_key = 0;
    const ShineStreamRun *runs = draw->runs;
    uint16_t *slot = new_slot(state, draw);
    bool keeps = keeps_runs(state, draw), is_linked = points->is_linked || !points->count;
    Count count = count_runs(runs, sizeof(ShinePointsCorner), 1);
    size_t packets = count.headers + count.corners * (points->may_be_near ? CUT_PACKETS : 1);
    size_t bytes = sizeof(Record) + (keeps ? kept_size(count, draw->color) : 0);
    if (!reserve(state, draw, slot, is_linked, packets, bytes))
        return false;
    if (keeps)
        runs = keep(state, runs, count.runs, draw->color);
    set_matrix(state, draw, slot, false);
    *next_record(state) = (Record){
        .matrix = state->matrix,
        .past = state->past_matrix,
        .runs = runs,
        .shades = points->shades,
        .points = points->points,
        .places = points->places,
        .stride = points->stride,
        .count = points->count,
        .kind = POINTS,
        .list = (uint8_t)draw->list,
        .is_linked = is_linked,
        .may_be_near = points->may_be_near,
    };
    return true;
}

uint32_t *shine_tick_packets(ShineTick *tick, ShineHwList list, size_t count)
{
    State *state = tick->state;
    state->turn_key = 0;
    if (count > UINT16_MAX ||
        !has_room(state, list, count, count * PACKET + sizeof(Record))) {
        state->matrix = NULL;
        return NULL;
    }
    take_packets(state, list, count);
    uint32_t *packets = take(state, count * PACKET);
    *next_record(state) = (Record){
        .packets = packets, .count = (uint16_t)count, .kind = PACKETS, .list = (uint8_t)list,
    };
    return packets;
}

static void load_matrix(const State *state, const Record *r, ShineTickPicture picture)
{
    const shz_mat4x4_t *other = picture == SHINE_TICK_FINAL ? r->matrix : r->past;
    if (!other) {
        shz_xmtrx_load_apply_4x4(&state->to_between, r->matrix);
        return;
    }
#ifdef SHINE_SPLIT_MATRIX_LOAD
    shz_xmtrx_load_4x4(r->matrix);
    shz_xmtrx_add_4x4(other);
#else
    shz_xmtrx_load_add_4x4(r->matrix, other);
#endif
}

static uint32_t *send_stream(const Record *r, uint32_t *sq, float near_z)
{
    sq = shine_stream_send(r->runs, sq, r->shades);
    return r->cut ? shine_stream_send_near(r->cut, sq, r->shades, near_z) : sq;
}

// A later mesh can use earlier points, so one point too near affects
// the rest of the body in this picture.
typedef enum {
    CLEAR,   // all points so far are past the near plane
    CUT,     // at least one point needs clipping
    STOPPED, // a draw needed clipping but reserved no extra packets
} Body;

static uint32_t *send_points(const Record *r, uint32_t *sq, float near_z, Body *body)
{
    if (!r->is_linked)
        *body = CLEAR;
    if (*body == STOPPED || (*body == CUT && !r->may_be_near)) {
        *body = STOPPED;
        return sq;
    }
    if (r->count && shine_points_project(r->points, r->stride, r->shades, r->count, r->places,
                                         near_z)) {
        if (!r->may_be_near) {
            *body = STOPPED;
            return sq;
        }
        shine_points_project_near(r->points, r->stride, r->count, r->places, near_z);
        *body = CUT;
    }
    if (*body == CLEAR)
        return shine_points_send(r->runs, sq, r->places);
    return shine_points_send_near(r->runs, sq, r->places, near_z);
}

void shine_tick_send(const ShineTick *tick, ShineTickPicture picture,
                     uint32_t *cursors[SHINE_HW_LIST_COUNT])
{
    const State *state = tick->state;
    const float near_z = state->half_lens.near_z;
    const shz_mat4x4_t *loaded = NULL, *loaded_past = NULL;
    Body body = CLEAR;
    for (const Record *r = state->end - 1; r >= state->records;) {
        // Bind the store queues once for consecutive records in the same list.
        unsigned list = r->list;
        bool is_direct = ((uintptr_t)cursors[list] - SHINE_SQ_TA_BASE) < SHINE_SQ_TA_FIFO_BYTES;
        ShineSqStream stream;
        shine_sq_bind(&stream, cursors[list], is_direct);
        uint32_t *sq = stream.sq;
        for (; r >= state->records && r->list == list; --r) {
            SHZ_PREFETCH(r - 1);
            if (r->kind == PACKETS) {
                const uint32_t *packets = __builtin_assume_aligned(r->packets, LINE);
                sq = shine_sq_emit_slots(sq, packets, r->count);
                continue;
            }
            // Senders preserve the rows needed by the next draw. Two
            // draws can share a camera but use different midpoint corrections.
            if (r->matrix != loaded ||
                (picture == SHINE_TICK_BETWEEN && r->past != loaded_past)) {
                loaded = r->matrix;
                loaded_past = r->past;
                load_matrix(state, r, picture);
            }
            sq = r->kind == STREAM ? send_stream(r, sq, near_z)
                                   : send_points(r, sq, near_z, &body);
        }
        stream.sq = sq;
        shine_sq_finish(&stream);
        cursors[list] = shine_sq_cursor(&stream);
    }
}
