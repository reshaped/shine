// Keep what a tick draws, and send it for two pictures.
//
// Every matrix is kept at half its size, so that one sum makes the matrix of
// either picture. For the picture between, a mesh's matrices of this tick and
// the last add up to their mean. For the final picture, this tick's is added to
// itself.
#include <shine/tick.h>
#include "stream_send.h"
#include <shine/pvr/sq.h>
#include <sh4zam/shz_mem.h>
#include <sh4zam/shz_scalar.h>
#include <sh4zam/shz_xmtrx.h>

enum { LINE = 32, PACKET = 32, MATRIX = sizeof(shz_mat4x4_t) };
enum { STREAM, POINTS, PACKETS };
enum { CUT_PACKETS = 4 }; // the most that a corner can become at the near plane

typedef struct {
    const shz_mat4x4_t *matrix; // of this tick
    const shz_mat4x4_t *past;   // of the last. null if only the camera moves the mesh
    const ShineStreamRun *runs;
    const void *shades;
    union {
        const ShineStreamRun *cut; // null if the near plane cuts nothing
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
    uint16_t *slots; // a hash table. a slot has 1 plus an index into both arrays, or 0
    unsigned count;
} Keys;

// The start of the memory that the program gives a tick.
typedef struct ShineTickState {
    ShineStreamLens lens, half_lens; // half_lens projects to half of what lens does
    shz_mat4x4_t unproject;          // from what half_lens makes of a point back to the view
    shz_mat4x4_t world_to_view;

    // For a mesh that only the camera moves: from its matrix of this tick to
    // that of the picture between.
    shz_mat4x4_t to_between;

    bool has_begun;
    bool same_camera;     // both pictures have this tick's camera
    Keys keys, past_keys; // of this tick and of the last
    unsigned most_keys, slot_shift;

    // Of the draw before. matrix is null if that was refused.
    const shz_mat4x4_t *matrix, *past_matrix;

    // Of the mesh that shine_tick_view had last, if keep_size changed it: its
    // matrix of the last tick, and what its draw takes instead. Else null.
    const shz_mat4x4_t *spun, *stand_in;

    char *start, *free;    // lists and matrices go up from start
    Record *records, *end; // records go down from end
    uint32_t list_bytes[SHINE_HW_LIST_COUNT], list_left[SHINE_HW_LIST_COUNT];
} State;

#ifdef __sh__
_Static_assert(sizeof(Record) == LINE, "a record fills a cache line");
_Static_assert(sizeof(State) <= 512, "shine_tick_init's 640 bytes leave 128 for rounding");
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

bool shine_tick_init(ShineTick *tick, void *memory, size_t bytes, unsigned most_keys,
                     const uint32_t list_bytes[SHINE_HW_LIST_COUNT])
{
    if (most_keys >= UINT16_MAX)
        return false;
    unsigned slot_shift = 31;
    while (slot_count(slot_shift) < 2 * most_keys) // so that at least half are empty
        --slot_shift;
    size_t slots_size = slot_count(slot_shift) * sizeof(uint16_t);
    size_t keys_size = most_keys * sizeof(uint64_t), matrices_size = most_keys * MATRIX;
    size_t tables_size = 2 * (whole_lines(slots_size) + whole_lines(keys_size) + matrices_size);
    size_t state_size = whole_lines(sizeof(State));
    if (state_size + tables_size > bytes)
        return false;

    State *state = memory;
    *state = (State){
        .most_keys = most_keys, .slot_shift = slot_shift, .free = (char *)memory + state_size,
    };
    *tick = (ShineTick){.state = state};
    Keys *both[2] = {&state->keys, &state->past_keys};
    for (unsigned i = 0; i < 2; ++i) {
        both[i]->matrices = take(state, matrices_size);
        both[i]->keys = take(state, keys_size);
        both[i]->slots = take(state, slots_size);
    }
    state->start = state->free;
    state->records = state->end = (Record *)((char *)memory + (bytes & ~(size_t)(LINE - 1)));
    // Records in a row for the TA itself are one burst, and that may be a whole
    // list.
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

// A lens takes a point (x, y, z, 1) of the view to (0, px * z, py * z, z),
// where px and py are its pixel. Put the 1 where the 0 is, so that the way back
// is a matrix too. Then halve it all.
static shz_mat4x4_t half_of(const shz_mat4x4_t *projection)
{
    shz_mat4x4_t half = *projection;
    half.col[3].x = 1.0f;
    for (unsigned i = 0; i < 16; ++i)
        half.elem[i] *= 0.5f;
    return half;
}

// The way back to (x, y, z, 1).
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

// The longest that a matrix makes a vector of length 1, or a little more. It is
// exact if the columns are at right angles.
static float longest(const shz_mat4x4_t *m)
{
    shz_vec3_t x = m->col[0].xyz, y = m->col[1].xyz, z = m->col[2].xyz;
    float xy = shz_fabsf(shz_vec3_dot(x, y)), yz = shz_fabsf(shz_vec3_dot(y, z));
    float zx = shz_fabsf(shz_vec3_dot(z, x));
    return shz_sqrtf(shz_fmaxf(shz_vec3_dot(x, x) + xy + zx,
                               shz_fmaxf(shz_vec3_dot(y, y) + xy + yz,
                                         shz_vec3_dot(z, z) + yz + zx)));
}

// Find to_between, max_move and max_turn, from how the camera changed since the
// last tick. Returns false if it turned too far for a picture between.
static bool find_change(ShineTick *tick, const shz_mat4x4_t *world_to_view)
{
    State *state = tick->state;
    // Take a point of this tick's view to where the last tick had it on the
    // screen.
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

    // Go on to the point of this tick's view that is on the screen there now.
    // If the lens changed too, that counts as a stretch of the view.
    shz_xmtrx_load_apply_4x4(&state->unproject, &change);
    shz_xmtrx_store_4x4(&change);
    for (unsigned i = 0; i < 3; ++i)
        change.elem2D[i][i] -= 1.0f;

    // The picture between has a point p up to move + turn * |p| from its place
    // in this tick. A turn of 60 degrees makes turn 0.5.
    float move = 0.5f * shz_vec3_magnitude(change.col[3].xyz), turn = 0.5f * longest(&change);
    if (turn > 0.5f)
        return false;

    // From its place q in the picture between, a point has farther to go back:
    // up to (move + turn * |q|) / (1 - turn). Take that. The eye of the picture
    // between is such a point, and planes hide clusters from an eye.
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
    state->lens = state->half_lens = lens;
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
    state->matrix = state->spun = NULL;
    for (unsigned i = 0; i < SHINE_HW_LIST_COUNT; ++i)
        state->list_left[i] = state->list_bytes[i];
}

// The slot that has a key, or the empty one where the key goes.
static uint16_t *slot_of(const Keys *keys, unsigned slot_shift, uint64_t key)
{
    // Each half has a factor that spreads numbers in a row, and addresses, over
    // the high bits. Those pick the slot.
    uint32_t hash = (uint32_t)key * 0x9e3779b1u + (uint32_t)(key >> 32) * 0x85ebca77u;
    for (uint32_t i = hash >> slot_shift;; i = (i + 1) & (UINT32_MAX >> slot_shift)) {
        uint16_t *slot = &keys->slots[i];
        if (!*slot || keys->keys[*slot - 1] == key)
            return slot;
    }
}

// A mesh's matrix of the last tick, or null if that has none for the key.
static const shz_mat4x4_t *past_of(const State *state, uint64_t key)
{
    unsigned slot = key ? *slot_of(&state->past_keys, state->slot_shift, key) : 0;
    return slot ? &state->past_keys.matrices[slot - 1] : NULL;
}

// The point that a camera takes to 0, times its w: Cramer's rule without the
// division. A camera that flattens the mesh has a w of 0.
static shz_vec4_t eye_of(const shz_mat4x4_t *camera)
{
    shz_vec3_t x = camera->col[0].xyz, y = camera->col[1].xyz, z = camera->col[2].xyz;
    shz_vec3_t middle = camera->col[3].xyz, yz = shz_vec3_cross(y, z);
    shz_vec3_t xm = shz_vec3_cross(x, middle);
    return shz_vec4_init(-shz_vec3_dot(middle, yz), -shz_vec3_dot(z, xm), shz_vec3_dot(y, xm),
                         shz_vec3_dot(x, yz));
}

// If a mesh turned by over 60 degrees, change last, its camera of the last tick.
// The mean of last and this tick's camera then has the mesh as large as it is
// now. The mean of an axis in two ticks is too short. With its length back, it is
// the axis at half the turn. That is exact if the mesh turned about one of its
// axes, as a wheel does, and close if not. Near 180 degrees the mean is too short
// to have a direction. So over 150 the picture between has this tick's axis.
//
// Returns false, and changes nothing, if the mesh turned less, or if it changed
// its size as well. A shadow on a floor does that, and has to stay the shadow of
// what the mean shows.
//
// The columns of last are for (1, x, y, z), so the axes are its last three.
static bool keep_size(const shz_mat4x4_t *camera, shz_mat4x4_t *last)
{
    shz_vec4_t *axes = &last->col[1];
    float squares[3], cosines[3]; // a cosine is times its square
    bool is_far = false;
    for (unsigned i = 0; i < 3; ++i) {
        shz_vec3_t now = camera->col[i].xyz;
        squares[i] = shz_vec3_dot(now, now);
        cosines[i] = shz_vec3_dot(now, axes[i].xyz);
        is_far |= cosines[i] < 0.5f * squares[i];
    }
    if (!is_far)
        return false;
    for (unsigned i = 0; i < 3; ++i) {
        float square = shz_vec3_dot(axes[i].xyz, axes[i].xyz);
        if (shz_fabsf(square - squares[i]) > 0.125f * squares[i])
            return false;
    }
    for (unsigned i = 0; i < 3; ++i) {
        shz_vec3_t now = camera->col[i].xyz;
        const float cos_150 = -0.866f;
        if (cosines[i] < cos_150 * squares[i]) {
            axes[i].xyz = now;
            continue;
        }
        // The sum is 2 * (1 + cosine) times the square. Make it 4 times.
        float stretch = shz_sqrtf(shz_divf(2.0f * squares[i], squares[i] + cosines[i]));
        shz_vec3_t sum = shz_vec3_scale(shz_vec3_add(now, axes[i].xyz), stretch);
        axes[i].xyz = shz_vec3_sub(sum, now);
    }
    return true;
}

ShineStreamView shine_tick_view(ShineTick *tick, const shz_mat4x4_t *camera, uint64_t key)
{
    State *state = tick->state;
    ShineStreamView view = shine_stream_view(camera, &state->lens, tick->max_move, tick->max_turn);
    const shz_mat4x4_t *past = past_of(state, key);
    state->spun = NULL;
    if (!past)
        return view;

    // Find the camera that shows the mesh through this tick's lens as the
    // picture between has it. It is step from this tick's. A kept matrix takes
    // a point as (1, x, y, z), so its last column comes first.
    shz_mat4x4_t last, step, between;
    shz_xmtrx_load_apply_4x4(&state->unproject, past);
    shz_xmtrx_store_4x4(&last);
    if (room(state) >= MATRIX && keep_size(camera, &last)) {
        const shz_mat4x4_t changed = {
            .col = {last.col[1], last.col[2], last.col[3], last.col[0]},
        };
        shz_mat4x4_t *stand_in = take(state, MATRIX);
        shine_stream_camera(&changed, &state->half_lens);
        shz_xmtrx_store_aligned32_4x4(stand_in);
        state->spun = past;
        state->stand_in = stand_in;
    }
    for (unsigned c = 0; c < 4; ++c) {
        for (unsigned r = 0; r < 3; ++r) {
            step.elem2D[c][r] = 0.5f * (last.elem2D[(c + 1) % 4][r] - camera->elem2D[c][r]);
            between.elem2D[c][r] = camera->elem2D[c][r] + step.elem2D[c][r];
        }
        step.elem2D[c][3] = 0.0f;
    }

    // step moves a point by its last column, and by more the farther the point
    // is from the grid's middle. No corner is farther than the grid's own.
    const float grid_reach = 0x1p15f * 1.7321f;
    view.max_turn = 0.0f;
    view.max_move = shz_vec3_magnitude(step.col[3].xyz) + grid_reach * longest(&step);

    // A turn moves the points of a mesh little, but takes the eye far around
    // it, and planes hide clusters from an eye. The eye of the picture between
    // is at 0 in that picture's view. So in this tick's view it is as far from
    // 0 as step moves it.
    //
    // If that picture's camera flattens the mesh, its eye has no place. Its w
    // is 0 then, or what rounding leaves of that.
    shz_vec4_t eye = eye_of(&between);
    float w = shz_fabsf(eye.w);
    if (w > 0x1p-18f * view.stretch * view.stretch * view.stretch) {
        // Divide by w before any squares. In a small grid, the square of w is
        // below what a float can hold. shz_divf takes that square.
        shz_xmtrx_load_4x4(&step);
        eye = shz_vec4_scale(eye, 1.0f / w);
        float eye_move = shz_vec3_magnitude(shz_xmtrx_transform_vec4(eye).xyz);
        if (eye_move < 0.5f * shz_vec3_magnitude(camera->col[3].xyz)) {
            view.max_move = shz_fmaxf(view.max_move, eye_move);
            return view;
        }
    }

    // If the eye goes farther, planes hide little, and a max_move that long
    // would send the whole mesh to be cut. Hide nothing by planes. The TA's
    // cull mode does.
    view.eye = shz_vec4_init(0.0f, 0.0f, 0.0f, 0.0f);
    view.shrink = 1.0f;
    return view;
}

ShineStreamRun *shine_tick_runs(ShineTick *tick, size_t runs)
{
    State *state = tick->state;
    size_t bytes = whole_lines(runs * sizeof(ShineStreamRun)) + MATRIX + sizeof(Record);
    if (bytes <= room(state))
        return (ShineStreamRun *)state->free;
    state->matrix = NULL;
    return NULL;
}

typedef struct {
    size_t runs; // and the list's end
    size_t headers, corner_bytes;
} Count;

static inline Count count_runs(const ShineStreamRun *runs)
{
    Count count = {.runs = 1};
    for (; runs->first; ++runs, ++count.runs) {
        if (runs->end)
            count.corner_bytes += (size_t)((const char *)runs->end - (const char *)runs->first);
        else
            ++count.headers;
    }
    return count;
}

// Whether the tick keeps a draw's list. With a color it must, for the list has
// to hold the new headers.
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
    return bytes <= room(state) && packets <= state->list_left[list] / PACKET;
}

static void take_packets(State *state, ShineHwList list, size_t packets)
{
    state->list_left[list] -= (uint32_t)(packets * PACKET);
}

// Where a draw puts its key, or null if its matrix has no place in the table of
// keys. A draw without a key has none, and nor has one whose key came before in
// the tick.
static uint16_t *new_slot(const State *state, const ShineTickDraw *draw)
{
    if (!draw->camera || !draw->key)
        return NULL;
    uint16_t *slot = slot_of(&state->keys, state->slot_shift, draw->key);
    return *slot ? NULL : slot;
}

// Take the packets of a draw from its list of the TA, if all of the draw fits.
// slot is its new_slot, and bytes is what it takes of the tick's memory beside a
// matrix. If it doesn't fit, or goes on from a draw that didn't, the draw is
// refused.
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

// Find both matrices of a draw, and keep this tick's. The next tick finds the
// one that slot is for.
static void set_matrix(State *state, const ShineTickDraw *draw, uint16_t *slot)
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
    const shz_mat4x4_t *past = past_of(state, draw->key);
    if (!past && state->same_camera) // then nothing moves the mesh
        past = matrix;
    if (past && past == state->spun)
        past = state->stand_in;
    state->matrix = matrix;
    state->past_matrix = past;
}

// Write the next record. Every byte of it is written, so its line needn't be
// read.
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
    if (!runs->first && !has_cut) {
        if (!reserve(state, draw, slot, false, 0, 0))
            return false;
        set_matrix(state, draw, slot);
        return true;
    }

    bool keeps = keeps_runs(state, draw);
    Count count = count_runs(runs), cut_count = {0};
    size_t packets = count.headers + count.corner_bytes / sizeof(ShineStreamCorner);
    size_t bytes = sizeof(Record) + (keeps ? kept_size(count, draw->color) : 0);
    if (has_cut) {
        cut_count = count_runs(cut);
        size_t corners = cut_count.corner_bytes / sizeof(ShineStreamCorner);
        packets += cut_count.headers + CUT_PACKETS * corners;
        bytes += kept_size(cut_count, draw->color);
    }
    if (!reserve(state, draw, slot, false, packets, bytes))
        return false;
    if (keeps)
        runs = keep(state, runs, count.runs, draw->color);
    cut = has_cut ? keep(state, cut, cut_count.runs, draw->color) : NULL;
    set_matrix(state, draw, slot);
    *next_record(state) = (Record){
        .matrix = state->matrix,
        .past = state->past_matrix,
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
    const ShineStreamRun *runs = draw->runs;
    uint16_t *slot = new_slot(state, draw);
    bool keeps = keeps_runs(state, draw), is_linked = points->is_linked || !points->count;
    Count count = count_runs(runs);
    size_t corners = count.corner_bytes / sizeof(ShinePointsCorner);
    size_t packets = count.headers + corners * (points->may_be_near ? CUT_PACKETS : 1);
    size_t bytes = sizeof(Record) + (keeps ? kept_size(count, draw->color) : 0);
    if (!reserve(state, draw, slot, is_linked, packets, bytes))
        return false;
    if (keeps)
        runs = keep(state, runs, count.runs, draw->color);
    set_matrix(state, draw, slot);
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
    if (count > UINT16_MAX ||
        !has_room(state, list, count, count * PACKET + sizeof(Record)))
        return NULL;
    take_packets(state, list, count);
    uint32_t *packets = take(state, count * PACKET);
    *next_record(state) = (Record){
        .packets = packets, .count = (uint16_t)count, .kind = PACKETS, .list = (uint8_t)list,
    };
    return packets;
}

static void load_matrix(const State *state, const Record *r, ShineTickPicture picture)
{
    if (picture == SHINE_TICK_FINAL)
        shz_xmtrx_load_add_4x4(r->matrix, r->matrix);
    else if (r->past)
        shz_xmtrx_load_add_4x4(r->matrix, r->past);
    else
        shz_xmtrx_load_apply_4x4(&state->to_between, r->matrix);
}

static uint32_t *send_stream(const Record *r, uint32_t *sq, float near_z)
{
    sq = shine_stream_send(r->runs, sq, r->shades);
    return r->cut ? shine_stream_send_near(r->cut, sq, r->shades, near_z) : sq;
}

// What the points of a body so far mean for how it is sent. A strip of a later
// mesh can take any of them, so this holds until the body ends.
typedef enum {
    CLEAR,   // none is too near
    CUT,     // some are
    STOPPED, // some are, and a mesh had no room in its list of the TA for a cut
} Body;

static uint32_t *send_points(const Record *r, uint32_t *sq, float near_z, Body *body)
{
    if (!r->is_linked)
        *body = CLEAR;
    if (r->count && shine_points_project(r->points, r->stride, r->shades, r->count, r->places,
                                         near_z)) {
        shine_points_project_near(r->points, r->stride, r->count, r->places, near_z);
        if (*body == CLEAR)
            *body = CUT;
    }
    if (*body == CLEAR)
        return shine_points_send(r->runs, sq, r->places);
    if (!r->may_be_near)
        *body = STOPPED;
    if (*body == STOPPED)
        return sq;
    return shine_points_send_near(r->runs, sq, r->places, near_z);
}

void shine_tick_send(const ShineTick *tick, ShineTickPicture picture,
                     uint32_t *cursors[SHINE_HW_LIST_COUNT])
{
    const State *state = tick->state;
    const float near_z = state->half_lens.near_z;
    const shz_mat4x4_t *loaded = NULL;
    Body body = CLEAR;
    for (const Record *r = state->end - 1; r >= state->records;) {
        // Records in a row for one list share the store queues' address.
        unsigned list = r->list;
        bool is_direct = ((uintptr_t)cursors[list] & SHINE_SQ_AREA_MASK) == SHINE_SQ_TA_BASE;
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
            // A send keeps all of XMTRX that the next one needs, so a matrix
            // that two draws in a row share is loaded once.
            if (r->matrix != loaded) {
                loaded = r->matrix;
                load_matrix(state, r, picture);
            }
            sq = r->kind == STREAM ? send_stream(r, sq, near_z)
                                   : send_points(r, sq, near_z, &body);
        }
        stream.sq = sq;
        cursors[list] = shine_sq_cursor(&stream);
    }
}
