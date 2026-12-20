// Cull a modifier volume as a unit. Dropping an individual face can
// change which pixels count as inside the volume.
#include "draw.h"
#include <string.h>

// A modifier triangle spans two store queues. Its third point straddles
// the boundary, leaving six unused words after the depth.
typedef struct {
    uint32_t flags;
    ShineShadowPoint a, b;
    float cx;
} FaceHead;

enum {
    SHADOW_TILE_SHIFT   = 5,
    SHADOW_TILE_PIXELS  = 1 << SHADOW_TILE_SHIFT,
    SHADOW_SCREEN_W     = 640,
    SHADOW_SCREEN_H     = 480,
    SHADOW_TILES_X      = SHADOW_SCREEN_W / SHADOW_TILE_PIXELS,
    SHADOW_TILES_Y      = SHADOW_SCREEN_H / SHADOW_TILE_PIXELS,
    SHADOW_TILE_PAD_PX  = 2,
    SHADOW_COORD_CLAMP  = 4096,
    SHADOW_INIT_MIN     = SHADOW_COORD_CLAMP + SHADOW_TILE_PAD_PX + 1,
    SHADOW_INIT_MAX     = -SHADOW_INIT_MIN,
    SHADOW_CHUNK_FACES  = 1024u,
    SHADOW_MOD_BODY_PCW = 0x81000000u,
    SHADOW_MOD_LAST_PCW = 0x81000040u,
    SHADOW_MOD_LAST_ISP = 1u << 29
};

_Static_assert(sizeof(FaceHead) == 32, "Modifier head must fill one queue");
_Static_assert(offsetof(ShineShadowPoint, x) == 0 &&
               offsetof(ShineShadowPoint, y) == 4 &&
               offsetof(ShineShadowPoint, inv_z) == 8 &&
               sizeof(ShineShadowPoint) == 12,
               "ShineShadowPoint layout must match TA modifier offsets");
_Static_assert(SHADOW_TILES_Y == sizeof(((ShinePvrTiles *)0)->rows) /
                                sizeof(((ShinePvrTiles *)0)->rows[0]),
               "Shadow tile grid must match ShinePvrTiles rows");

static inline bool finite_float(const float *x)
{
    uint32_t bits;
    memcpy(&bits, x, sizeof bits);
    return (bits & 0x7f800000u) != 0x7f800000u;
}

static inline int clamp_coord(float x)
{
    if (x < (float)-SHADOW_COORD_CLAMP)
        return -SHADOW_COORD_CLAMP;
    if (x > (float)SHADOW_COORD_CLAMP)
        return SHADOW_COORD_CLAMP;
    return (int)x;
}

static bool clamp_tile_rect(int l, int t, int r, int b,
                            unsigned *x0, unsigned *y0,
                            unsigned *x1, unsigned *y1)
{
    if (r < 0 || b < 0 || l >= SHADOW_SCREEN_W || t >= SHADOW_SCREEN_H ||
        l > r || t > b)
        return false;
    *x0 = l < 0 ? 0u : (unsigned)l >> SHADOW_TILE_SHIFT;
    *x1 = r >= SHADOW_SCREEN_W ? (unsigned)(SHADOW_TILES_X - 1)
                               : (unsigned)r >> SHADOW_TILE_SHIFT;
    *y0 = t < 0 ? 0u : (unsigned)t >> SHADOW_TILE_SHIFT;
    *y1 = b >= SHADOW_SCREEN_H ? (unsigned)(SHADOW_TILES_Y - 1)
                               : (unsigned)b >> SHADOW_TILE_SHIFT;
    return true;
}

static unsigned face_tiles(const ShineShadowPoint *points, const uint16_t *tri,
                           int *vl, int *vt, int *vr, int *vb)
{
    const ShineShadowPoint *a = &points[tri[0]];
    const ShineShadowPoint *b = &points[tri[1]];
    const ShineShadowPoint *c = &points[tri[2]];
    if (!finite_float(&a->x) || !finite_float(&a->y) ||
        !finite_float(&b->x) || !finite_float(&b->y) ||
        !finite_float(&c->x) || !finite_float(&c->y))
        return 0;

    float lx = a->x < b->x ? (a->x < c->x ? a->x : c->x) : (b->x < c->x ? b->x : c->x);
    float rx = a->x > b->x ? (a->x > c->x ? a->x : c->x) : (b->x > c->x ? b->x : c->x);
    float ty = a->y < b->y ? (a->y < c->y ? a->y : c->y) : (b->y < c->y ? b->y : c->y);
    float by = a->y > b->y ? (a->y > c->y ? a->y : c->y) : (b->y > c->y ? b->y : c->y);

    int l = clamp_coord(lx) - SHADOW_TILE_PAD_PX;
    int r = clamp_coord(rx) + SHADOW_TILE_PAD_PX;
    int t = clamp_coord(ty) - SHADOW_TILE_PAD_PX;
    int bot = clamp_coord(by) + SHADOW_TILE_PAD_PX;
    if (vl) {
        if (l < *vl) *vl = l;
        if (r > *vr) *vr = r;
        if (t < *vt) *vt = t;
        if (bot > *vb) *vb = bot;
    }
    unsigned x0, y0, x1, y1;
    if (!clamp_tile_rect(l, t, r, bot, &x0, &y0, &x1, &y1))
        return 0;
    return (x1 - x0 + 1u) * (y1 - y0 + 1u);
}

static bool analyze_shadow(const ShineShadow *shadow, size_t *out_terminal)
{
    if (!shadow || !shadow->points || !shadow->indices || !shadow->triangle_count)
        return false;
    size_t count = shadow->triangle_count;
    size_t best = count - 1;
    unsigned best_area = 0;
    int vl = SHADOW_INIT_MIN, vt = SHADOW_INIT_MIN;
    int vr = SHADOW_INIT_MAX, vb = SHADOW_INIT_MAX;
    int *pvl = shadow->receivers ? &vl : NULL;
    for (size_t i = 0; i < count; ++i) {
        unsigned area = face_tiles(shadow->points, shadow->indices + 3 * i,
                                   pvl, &vt, &vr, &vb);
        if (area >= best_area) {
            best_area = area;
            best = i;
        }
    }
    if (out_terminal)
        *out_terminal = count > 1 ? best : 0;
    if (!shadow->receivers)
        return true;
    unsigned x0, y0, x1, y1;
    if (!clamp_tile_rect(vl, vt, vr, vb, &x0, &y0, &x1, &y1))
        return false;
    unsigned mask = (2u << x1) - (1u << x0);
    for (unsigned y = y0; y <= y1; ++y) {
        if (shadow->receivers->rows[y] & mask)
            return true;
    }
    return false;
}

size_t shine_shadow_terminal_face(const ShineShadowPoint *points,
                                  const uint16_t *indices, size_t count)
{
    if (!points || !indices || count <= 1)
        return 0;
    ShineShadow s = {points, indices, count, NULL};
    size_t terminal = 0;
    analyze_shadow(&s, &terminal);
    return terminal;
}

bool shine_shadow_visible(const ShineShadow *shadow, const ShinePvrTiles *receivers)
{
    if (!shadow || !shadow->points || !shadow->indices || !shadow->triangle_count)
        return false;
    if (!receivers) {
        int vl = SHADOW_INIT_MIN, vt = SHADOW_INIT_MIN;
        int vr = SHADOW_INIT_MAX, vb = SHADOW_INIT_MAX;
        for (size_t i = 0; i < shadow->triangle_count; ++i)
            face_tiles(shadow->points, shadow->indices + 3 * i, &vl, &vt, &vr, &vb);
        unsigned x0, y0, x1, y1;
        return clamp_tile_rect(vl, vt, vr, vb, &x0, &y0, &x1, &y1);
    }
    ShineShadow s = {shadow->points, shadow->indices, shadow->triangle_count, receivers};
    return analyze_shadow(&s, NULL);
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

void shine_emit_shadow(ShinePvr *r, const ShineShadow *shadow)
{
    // PowerVR2 registers the terminal triangle across every tile of the volume.
    // Promoting the widest face to terminal saves per-tile modifier visits.
    static const uint32_t body[4] = {SHADOW_MOD_BODY_PCW, 0, 0, 0};
    static const uint32_t last[4] = {SHADOW_MOD_LAST_PCW, SHADOW_MOD_LAST_ISP, 0, 0};
    size_t terminal = 0;
    if (!analyze_shadow(shadow, &terminal))
        return;

    size_t count = shadow->triangle_count;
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
