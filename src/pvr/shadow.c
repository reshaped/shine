// Cull a modifier volume as a unit. Dropping an individual face can
// change which pixels count as inside the volume.
#include "draw.h"
#include "../core/finite.h"
#include <limits.h>
#include <string.h>

// A modifier triangle spans two store queues. Its third point straddles
// the boundary, leaving six unused words after the depth.
typedef struct {
    uint32_t flags;
    ShineShadowPoint a, b;
    float cx;
} FaceHead;

enum {
    SHADOW_CHUNK_FACES     = 1024u,
    SHADOW_LOOKS           = 8u,
    SHADOW_MOD_BODY_PCW    = 0x81000000u,
    SHADOW_MOD_LAST_PCW    = 0x81000040u,
    SHADOW_TR_MOD_BODY_PCW = 0x83000000u,
    SHADOW_TR_MOD_LAST_PCW = 0x83000040u,
    SHADOW_MOD_INCL_ISP    = 1u << 29,
    SHADOW_MOD_EXCL_ISP    = 2u << 29
};

_Static_assert(sizeof(FaceHead) == 32, "Modifier head must fill one queue");
_Static_assert(offsetof(ShineShadowPoint, x) == 0 &&
               offsetof(ShineShadowPoint, y) == 4 &&
               offsetof(ShineShadowPoint, inv_z) == 8 &&
               sizeof(ShineShadowPoint) == 12,
               "ShineShadowPoint layout must match TA modifier offsets");

// Tile indices, right and bottom included.
typedef struct {
    int left, top, right, bottom;
} TileRect;

// Find the first and last tile under three coordinates and their padding, on
// an axis of size pixels. Return false if those miss it or one isn't finite.
static inline bool axis_tiles(int *first, int *last, const float *a, const float *b,
                              const float *c, float size)
{
    if (!finite_float(a) || !finite_float(b) || !finite_float(c))
        return false;
    float low = shz_fminf(*a, shz_fminf(*b, *c)) - SHINE_PVR_COVER_PAD;
    float high = shz_fmaxf(*a, shz_fmaxf(*b, *c)) + SHINE_PVR_COVER_PAD;
    if (high < 0 || low >= size)
        return false;
    // Cap pixel bounds below 2^20 so (int) conversion and tile area never overflow.
    float lo = shz_fminf(shz_fmaxf(low, 0.0f), 0x1p20f - 1.0f);
    float hi = shz_fminf(shz_fminf(high, size - 1.0f), 0x1p20f - 1.0f);
    *first = (int)lo >> SHINE_PVR_TILE_SHIFT;
    *last = (int)hi >> SHINE_PVR_TILE_SHIFT;
    return true;
}

// Find the tiles under a face's padded bounds on a picture of width by height
// pixels. Return false if those miss it or an x or y isn't finite.
static inline bool face_tiles(TileRect *tiles, const ShineShadowPoint *points,
                              const uint16_t *face, float width, float height)
{
    const ShineShadowPoint *a = &points[face[0]];
    const ShineShadowPoint *b = &points[face[1]];
    const ShineShadowPoint *c = &points[face[2]];
    return axis_tiles(&tiles->left, &tiles->right, &a->x, &b->x, &c->x, width) &&
           axis_tiles(&tiles->top, &tiles->bottom, &a->y, &b->y, &c->y, height);
}

// Scan every step-th face, starting with the first. Return the union of their
// on-screen tile bounds and choose the last face with the largest tile
// rectangle. Return false if all miss the picture.
static bool scan_faces(const ShineShadow *shadow, const ShineView *view,
                       size_t step, TileRect *bounds, size_t *terminal)
{
    int most = 0;
    *bounds = (TileRect){INT_MAX, INT_MAX, 0, 0};
    for (size_t i = 0; i < shadow->triangle_count; i += step) {
        TileRect t;
        if (!face_tiles(&t, shadow->points, &shadow->indices[3 * i],
                        view->width, view->height))
            continue;
        if (t.left < bounds->left)
            bounds->left = t.left;
        if (t.top < bounds->top)
            bounds->top = t.top;
        if (t.right > bounds->right)
            bounds->right = t.right;
        if (t.bottom > bounds->bottom)
            bounds->bottom = t.bottom;
        int area = (t.right - t.left + 1) * (t.bottom - t.top + 1);
        if (area >= most) {
            most = area;
            *terminal = i;
        }
    }
    return most > 0;
}

static bool touches(const ShinePvrTiles *receivers, const TileRect *bounds)
{
    // The mask can't rule out a receiver past its own grid.
    if (bounds->right >= SHINE_PVR_TILES_X || bounds->bottom >= SHINE_PVR_TILES_Y)
        return true;
    uint32_t columns = (2u << bounds->right) - (1u << bounds->left);
    for (int y = bounds->top; y <= bounds->bottom; ++y) {
        if (receivers->rows[y] & columns)
            return true;
    }
    return false;
}

SHZ_FORCE_INLINE void emit_shadow_face(PacketBatch *b,
                                       const ShineShadowPoint *p0,
                                       const ShineShadowPoint *p1,
                                       const ShineShadowPoint *p2)
{
    uint32_t *head = batch_slot(b);
    uint32_t *tail = batch_slot(b);
#ifdef __sh__
    uint32_t t0, t1, t2;
    uint32_t eol = SHINE_PVR_EOL;
    __asm__ volatile(
        "mov.l  @(0, %[p0]), %[t0]\n\t"
        "mov.l  @(4, %[p0]), %[t1]\n\t"
        "mov.l  @(8, %[p0]), %[t2]\n\t"
        "mov.l  %[eol], @(0, %[d])\n\t"
        "mov.l  %[t0], @(4, %[d])\n\t"
        "mov.l  @(0, %[p1]), %[t0]\n\t"
        "mov.l  %[t1], @(8, %[d])\n\t"
        "mov.l  @(4, %[p1]), %[t1]\n\t"
        "mov.l  %[t2], @(12, %[d])\n\t"
        "mov.l  @(8, %[p1]), %[t2]\n\t"
        "mov.l  %[t0], @(16, %[d])\n\t"
        "mov.l  @(0, %[p2]), %[t0]\n\t"
        "mov.l  %[t1], @(20, %[d])\n\t"
        "mov.l  %[t2], @(24, %[d])\n\t"
        "mov.l  %[t0], @(28, %[d])\n\t"
        "pref   @%[d]"
        : [t0] "=&r"(t0), [t1] "=&r"(t1), [t2] "=&r"(t2),
          "=m"(*(uint32_t (*)[8])head)
        : [d] "r"(head), [p0] "r"(p0), [p1] "r"(p1), [p2] "r"(p2),
          [eol] "r"(eol), "m"(*p0), "m"(*p1), "m"(*p2));
    // Words 2..7 of the second modifier queue are unused padding on CLX2.
    __asm__ volatile(
        "mov.l  @(4, %[p2]), %[t0]\n\t"
        "mov.l  @(8, %[p2]), %[t1]\n\t"
        "mov.l  %[t0], @(0, %[d])\n\t"
        "mov.l  %[t1], @(4, %[d])\n\t"
        "pref   @%[d]"
        : [t0] "=&r"(t0), [t1] "=&r"(t1), "=m"(*(uint32_t (*)[8])tail)
        : [d] "r"(tail), [p2] "r"(p2), "m"(*p2));
#else
    FaceHead fh = {SHINE_PVR_EOL, *p0, *p1, p2->x};
    memcpy(head, &fh, sizeof fh);
    shine_pvr_commit(head);
    float ft[8] = {p2->y, p2->inv_z, 0, 0, 0, 0, 0, 0};
    memcpy(tail, ft, sizeof ft);
    shine_pvr_commit(tail);
#endif
}

static void faces(Renderer *r, const ShineShadowPoint *points,
                  const uint16_t *indices, size_t count)
{
    while (count) {
        size_t chunk = count > SHADOW_CHUNK_FACES ? SHADOW_CHUNK_FACES : count;
        PacketBatch b;
        batch_open_reserved(&b, r, 2u * chunk);
        for (size_t i = 0; i < chunk; ++i, indices += 3) {
            emit_shadow_face(&b, &points[indices[0]],
                             &points[indices[1]], &points[indices[2]]);
        }
        batch_end(&b, r);
        count -= chunk;
    }
}

static bool any_receiver_tile(const ShinePvrTiles *tiles, const ShineView *view)
{
    if (!(view->width > 0.0f) || !(view->height > 0.0f))
        return false;
    const float max_w = (float)(SHINE_PVR_TILES_X << SHINE_PVR_TILE_SHIFT);
    const float max_h = (float)(SHINE_PVR_TILES_Y << SHINE_PVR_TILE_SHIFT);
    if (view->width > max_w || view->height > max_h)
        return true;
    int max_x = ((int)ceilf(view->width) - 1) >> SHINE_PVR_TILE_SHIFT;
    int max_y = ((int)ceilf(view->height) - 1) >> SHINE_PVR_TILE_SHIFT;
    uint32_t columns = max_x >= 31 ? ~0u : ((2u << max_x) - 1u);
    for (int y = 0; y <= max_y; ++y)
        if (tiles->rows[y] & columns)
            return true;
    return false;
}

static void emit_modifier_volume(ShinePvr *r, const ShineShadow *shadow,
                                 uint32_t body_pcw, uint32_t last_pcw,
                                 uint32_t last_isp, bool exclusion)
{
    const uint32_t body[4] = {body_pcw, 0, 0, 0};
    const uint32_t last[4] = {last_pcw, last_isp, 0, 0};
    if (!shadow) {
        ++r->stats.rejected;
        return;
    }
    if (!shadow->triangle_count)
        return;
    size_t count = shadow->triangle_count;
    if (!shadow->points || !shadow->indices || count > SHINE_SHADOW_MAX_FACES) {
        ++r->stats.rejected;
        return;
    }
    size_t terminal = count - 1;
    TileRect bounds;
    if (exclusion) {
        if (shadow->receivers && !any_receiver_tile(shadow->receivers, &r->view))
            return;
        if (!scan_faces(shadow, &r->view, count / SHADOW_LOOKS | 1, &bounds, &terminal) &&
            !scan_faces(shadow, &r->view, 1, &bounds, &terminal))
            terminal = count - 1;
    } else {
        // Receivers are tested against the bounds of every face. Without them,
        // about SHADOW_LOOKS faces are enough to find a good terminal face. A look
        // takes about 120 instructions. Sending a face takes 52, and flushes two
        // store queues. An odd step reaches every kind of face in a list that
        // repeats in twos or fours.
        size_t step = shadow->receivers ? 1 : count / SHADOW_LOOKS | 1;
        while (!scan_faces(shadow, &r->view, step, &bounds, &terminal)) {
            if (step == 1)
                return;
            step = 1; // the faces in between may be on the picture
        }
        if (shadow->receivers && !touches(shadow->receivers, &bounds))
            return;
    }

    // Reserve through the terminal triangle before emitting any chunk.
    // A partial volume would leave its last modifier header missing.
    size_t need = 2u * count + (count > 1 ? 2u : 1u);
    if (!renderer_reserve(r, need))
        return;
    PacketBatch b;
    if (count > 1) {
        batch_open_reserved(&b, r, 1u);
        batch_header(&b, body, 0u);
        batch_end(&b, r);
        faces(r, shadow->points, shadow->indices, terminal);
        faces(r, shadow->points, shadow->indices + 3 * (terminal + 1), count - 1 - terminal);
        ++r->stats.headers;
    }
    const uint16_t *tri = shadow->indices + 3 * terminal;
    batch_open_reserved(&b, r, 3u);
    batch_header(&b, last, 0u);
    emit_shadow_face(&b, &shadow->points[tri[0]],
                     &shadow->points[tri[1]], &shadow->points[tri[2]]);
    batch_end(&b, r);
    ++r->stats.headers;
    r->stats.strips += (unsigned)count;
    r->stats.vertices += (unsigned)(3u * count);
    shine_pvr_invalidate(r);
}

void shine_emit_shadow(ShinePvr *r, const ShineShadow *shadow)
{
    emit_modifier_volume(r, shadow, SHADOW_MOD_BODY_PCW, SHADOW_MOD_LAST_PCW,
                         SHADOW_MOD_INCL_ISP, false);
}

void shine_emit_exclusion_shadow(ShinePvr *r, const ShineShadow *shadow)
{
    emit_modifier_volume(r, shadow, SHADOW_MOD_BODY_PCW, SHADOW_MOD_LAST_PCW,
                         SHADOW_MOD_EXCL_ISP, true);
}

void shine_emit_trans_shadow(ShinePvr *r, const ShineShadow *shadow)
{
    emit_modifier_volume(r, shadow, SHADOW_TR_MOD_BODY_PCW,
                         SHADOW_TR_MOD_LAST_PCW, SHADOW_MOD_INCL_ISP, false);
}
