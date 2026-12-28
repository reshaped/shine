// Cell references select blocks in list order. Whole blocks can stream
// straight to the TA. Border blocks share projected points across strips
// so clipping and the packet count use the same coordinates.
#include <shine/world.h>
#include "world_stream.h"
#include "world_cull.h"
#include <shine/pvr/header.h>
#ifdef SHINE_OCRAM
#include "draw.h"
#endif
#include <shine/pvr/uv16.h>
#include <shine/transfer.h>
#include <sh4zam/shz_mem.h>
#include <sh4zam/shz_scalar.h>
#include <sh4zam/shz_xmtrx.h>

// 2 KiB projected-position scratchpad (128 * 16 B).
// Under SHINE_OCRAM, this uses the declared world_pos overlay member.
#ifdef SHINE_OCRAM
ShineWorkspace shine_ocram_work __attribute__((aligned(32), section(".ocram")));
#define world_pos (shine_ocram_work.world_pos)
_Static_assert((unsigned)SHINE_WORLD_MAX_POS == (unsigned)SHINE_BLOCK_VERTICES,
               "OCRAM overlay must match world position capacity");
#else
ShineScreenPos shine_world_pos[SHINE_WORLD_MAX_POS] __attribute__((aligned(32)));
#define world_pos shine_world_pos
#endif

static inline bool isp_depth_greater_or_gequal(uint32_t isp)
{
    uint32_t depth_fn = isp >> SHINE_ISP_DEPTH_SHIFT;
    return depth_fn == SHINE_ISP_DEPTH_GT || depth_fn == SHINE_ISP_DEPTH_GEQ;
}

static inline ShineCornerMode decode_corner_mode(const ShineWorldBlock *b)
{
    ShineCornerMode mode = (ShineCornerMode)(b->corner_mode & SHINE_CORNER_MODE_MASK);
    if (SHZ_UNLIKELY(mode == SHINE_CORNER_UV32) && (b->flags & SHINE_WFLAG_UV16))
        return SHINE_CORNER_UV16;
    return mode;
}

static inline size_t corner_stride_bytes(ShineCornerMode mode)
{
    switch (mode) {
    case SHINE_CORNER_UV32:    return sizeof(ShineWorldCorner32);
    case SHINE_CORNER_UV16:    return sizeof(ShineWorldCorner16);
    case SHINE_CORNER_COMPACT:
    case SHINE_CORNER_INDEXED: return sizeof(ShineWorldCorner8);
    }
    return sizeof(ShineWorldCorner32);
}

static inline bool corner_is_eol(const uint8_t *raw, ShineCornerMode mode)
{
    if (mode >= SHINE_CORNER_COMPACT)
        return (((const ShineWorldCorner8 *)raw)->pos_flags & SHINE_CORNER_EOL) != 0;
    if (mode == SHINE_CORNER_UV16)
        return (((const ShineWorldCorner16 *)raw)->flags & SHINE_CORNER_EOL) != 0;
    return (((const ShineWorldCorner32 *)raw)->flags & SHINE_CORNER_EOL) != 0;
}

static inline const uint32_t *corner_palette(const void *data, unsigned count,
                                             ShineCornerMode mode)
{
    if (mode != SHINE_CORNER_INDEXED)
        return NULL;
    const uint8_t *end = (const uint8_t *)data + (size_t)count * sizeof(ShineWorldCorner8);
    return (const uint32_t *)(end + sizeof(uint32_t));
}

// Retain pre-projection coordinates only for blocks crossing the near
// plane. Reconstructing them from screen coordinates perturbs shared edges.
static float view_xy[SHINE_WORLD_MAX_POS][2] __attribute__((aligned(32)));

static inline float world_inv_z(float z)
{
#ifdef __sh__
    return shz_invf_fsrra(z);
#else
    return 1.0f / z;
#endif
}

// Index the box as [low XYZ, high XYZ]. The sign of each coefficient
// selects the corners with maximum and minimum signed plane distance.
static inline ShineWorldPlane make_plane(float a, float b, float c, float d)
{
    uint8_t px = a >= 0.0f ? 3u : 0u;
    uint8_t py = b >= 0.0f ? 4u : 1u;
    uint8_t pz = c >= 0.0f ? 5u : 2u;
    return (ShineWorldPlane){
        .a = a, .b = b, .c = c, .d = d,
        .px = px, .py = py, .pz = pz, .pad0 = 0,
        .nx = (uint8_t)(3u - px), .ny = (uint8_t)(5u - py), .nz = (uint8_t)(7u - pz), .pad1 = 0
    };
}

static void build_frame(ShineWorldFrame *f, const shz_mat4x4_t *view_mtx,
                        const ShineWorldView *view, shz_mat4x4_t *scaled)
{
    for (int c = 0; c < 4; ++c) {
        scaled->col[c].x = view_mtx->col[c].x * view->scale_x;
        scaled->col[c].y = view_mtx->col[c].y * view->scale_y;
        scaled->col[c].z = view_mtx->col[c].z;
        scaled->col[c].w = view_mtx->col[c].w;
    }

    float r0x = scaled->col[0].x, r0y = scaled->col[1].x,
          r0z = scaled->col[2].x, r0w = scaled->col[3].x;
    float r1x = scaled->col[0].y, r1y = scaled->col[1].y,
          r1z = scaled->col[2].y, r1w = scaled->col[3].y;
    float r2x = scaled->col[0].z, r2y = scaled->col[1].z,
          r2z = scaled->col[2].z, r2w = scaled->col[3].z;

    float cx = view->cx, cy = view->cy;
    float rx = view->width - cx, by = view->height - cy;

    // Near plane: z >= near_z
    f->planes[WORLD_PLANE_NEAR] = make_plane(r2x, r2y, r2z, r2w - view->near_z);
    // Left: u + cx*z >= 0
    f->planes[WORLD_PLANE_LEFT] = make_plane(r0x + cx * r2x, r0y + cx * r2y,
                                             r0z + cx * r2z, r0w + cx * r2w);
    // Right: (width - cx)*z - u >= 0
    f->planes[WORLD_PLANE_RIGHT] = make_plane(rx * r2x - r0x, rx * r2y - r0y,
                                              rx * r2z - r0z, rx * r2w - r0w);
    // Top: v + cy*z >= 0
    f->planes[WORLD_PLANE_TOP] = make_plane(r1x + cy * r2x, r1y + cy * r2y,
                                            r1z + cy * r2z, r1w + cy * r2w);
    // Bottom: (height - cy)*z - v >= 0
    f->planes[WORLD_PLANE_BOTTOM] = make_plane(by * r2x - r1x, by * r2y - r1y,
                                               by * r2z - r1z, by * r2w - r1w);

    for (unsigned i = 0; i < 5; ++i) {
        f->abs_planes[i][0] = shz_fabsf(f->planes[i].a);
        f->abs_planes[i][1] = shz_fabsf(f->planes[i].b);
        f->abs_planes[i][2] = shz_fabsf(f->planes[i].c);
    }
    f->abs_planes[WORLD_PLANE_NEAR][3] = view->near_z;
    f->abs_planes[WORLD_PLANE_LEFT][3] = cx;
    f->abs_planes[WORLD_PLANE_RIGHT][3] = rx;
    f->abs_planes[WORLD_PLANE_TOP][3] = cy;
    f->abs_planes[WORLD_PLANE_BOTTOM][3] = by;
    f->abs_planes[5][0] = cx < rx ? cx : rx;
    f->abs_planes[5][1] = cy < by ? cy : by;
    f->abs_planes[5][2] = 2.0f;
    f->abs_planes[5][3] = 48.0f;

    f->plane_count = 5;
    f->active_planes = WORLD_PLANE_MASK_BASE;
    if (view->max_depth > view->near_z) {
        f->planes[WORLD_PLANE_FAR] = make_plane(-r2x, -r2y, -r2z, view->max_depth - r2w);
        f->plane_count = 6;
        f->active_planes = WORLD_PLANE_MASK_ALL;
    }

    if (view->has_eye) {
        f->eye_x = view->eye_x;
        f->eye_y = view->eye_y;
        f->eye_z = view->eye_z;
    } else {
        float tx = view_mtx->col[3].x;
        float ty = view_mtx->col[3].y;
        float tz = view_mtx->col[3].z;
        f->eye_x = -(view_mtx->col[0].x * tx + view_mtx->col[0].y * ty + view_mtx->col[0].z * tz);
        f->eye_y = -(view_mtx->col[1].x * tx + view_mtx->col[1].y * ty + view_mtx->col[1].z * tz);
        f->eye_z = -(view_mtx->col[2].x * tx + view_mtx->col[2].y * ty + view_mtx->col[2].z * tz);
    }

    f->cx = cx;
    f->cy = cy;
    f->rx = rx;
    f->by = by;
    bool bounded = view->near_z >= 0x1p-32f && view->near_z <= 0x1p32f &&
                   shz_fabsf(cx) <= 1024 && shz_fabsf(cy) <= 1024 &&
                   shz_fabsf(rx) <= 1024 && shz_fabsf(by) <= 1024;
    f->cut_limit = bounded ? 0x1p24f * view->near_z : -1.0f;
    f->cut_depth = 0x1p14f * view->near_z;
    f->cut_threshold = -0x1p8f * view->near_z;
    f->near_z = view->near_z;
    f->inv_near_z = 1.0f / view->near_z;
    f->wall_span_k = 1.0f / (0.5f + (4.0f * shz_fabsf(view->scale_x)) / view->width);
    f->occluders = NULL;
    f->occluder_count = NULL;
    f->occluder_capacity = 0;
    f->occluder_exit_y = 0.0f;
    f->wall = NULL;
}

static inline float plane_eval(const ShineWorldPlane *p,
                               const float low[3], const float high[3],
                               uint8_t ix, uint8_t iy, uint8_t iz)
{
    float x = ix >= 3u ? high[0] : low[0];
    float y = iy >= 3u ? high[1] : low[1];
    float z = iz >= 3u ? high[2] : low[2];
    return shz_fipr(p->a, p->b, p->c, p->d, x, y, z, 1.0f);
}

static __attribute__((noinline)) WorldFrustumClass
test_frustum_aabb_masked(const ShineWorldFrame *f,
                         const float low[3], const float high[3])
{
    unsigned mask = f->active_planes;
    WorldFrustumClass status = WORLD_VIS_FRONT;
    const ShineWorldPlane *p0 = &f->planes[WORLD_PLANE_NEAR];
    if (mask & WORLD_PLANE_BIT_NEAR) {
        if (plane_eval(p0, low, high, p0->px, p0->py, p0->pz) < 0.0f)
            return WORLD_VIS_OUTSIDE;
    }
    // Near classification stays mandatory before unchecked reciprocal projection.
    if (plane_eval(p0, low, high, p0->nx, p0->ny, p0->nz) < 1e-3f)
        status = WORLD_VIS_NEAR;

    bool contained = (mask & WORLD_PLANE_MASK_SIDES) == WORLD_PLANE_MASK_SIDES;
    for (unsigned i = WORLD_PLANE_LEFT; i < f->plane_count; ++i) {
        if (!(mask & (1u << i)))
            continue;
        const ShineWorldPlane *p = &f->planes[i];
        if (plane_eval(p, low, high, p->px, p->py, p->pz) < 0.0f)
            return WORLD_VIS_OUTSIDE;
        if (contained && status == WORLD_VIS_FRONT && i < WORLD_PLANE_FAR)
            contained = plane_eval(p, low, high, p->nx, p->ny, p->nz) >= 0.0f;
    }
    return status == WORLD_VIS_FRONT && contained ? WORLD_VIS_INSIDE : status;
}

// Legacy blocks and normal cones leave the endpoint test to the CPU.
static __attribute__((noinline)) shz_vec3_t
block_extents(shz_vec3_t low, shz_vec3_t high, shz_vec3_t center)
{
    float ax = high.x - center.x, bx = center.x - low.x;
    float ay = high.y - center.y, by = center.y - low.y;
    float az = high.z - center.z, bz = center.z - low.z;
    float ex = ax >= bx ? ax : bx;
    float ey = ay >= by ? ay : by;
    float ez = az >= bz ? az : bz;
    return shz_vec3_init(shz_fmaf(ex, 0x1p-21f, ex),
                         shz_fmaf(ey, 0x1p-21f, ey),
                         shz_fmaf(ez, 0x1p-21f, ez));
}

static __attribute__((noinline)) FrustumHit
test_frustum_aabb(const ShineWorldFrame *f, const ShineWorldBlock *b)
{
    shz_vec3_t low = shine_load3(b->low);
    shz_vec3_t high = shine_load3(b->high);
    shz_vec3_t center = shz_vec3_init(0.5f * low.x + 0.5f * high.x,
                                      0.5f * low.y + 0.5f * high.y,
                                      0.5f * low.z + 0.5f * high.z);
    shz_vec3_t p = shz_xmtrx_transform_point3(center);
    if (SHZ_UNLIKELY(f->active_planes != WORLD_PLANE_MASK_BASE))
        return (FrustumHit){test_frustum_aabb_masked(f, b->low, b->high), p.z, f->near_z};

    shz_vec3_t e = SHZ_LIKELY(b->corner_mode & SHINE_BLOCK_EXTENTS)
        ? shine_load3(b->axis) : block_extents(low, high, center);
    return world_cull_bounds(p, e, f->abs_planes);
}

// Conservative world-space normal-cone backface rejection without sqrt.
static __attribute__((noinline)) bool
cone_backfacing(const ShineWorldFrame *f, const ShineWorldBlock *b)
{
    if (b->tan_sq < 0.0f)
        return false;
    float cx = 0.5f * b->low[0] + 0.5f * b->high[0];
    float cy = 0.5f * b->low[1] + 0.5f * b->high[1];
    float cz = 0.5f * b->low[2] + 0.5f * b->high[2];
    float dx = f->eye_x - cx;
    float dy = f->eye_y - cy;
    float dz = f->eye_z - cz;
    float ax = b->axis[0], ay = b->axis[1], az = b->axis[2];
    float s = shz_fipr(dx, dy, dz, 0.0f, ax, ay, az, 0.0f);
    float neg_s = -s - b->r_over_cos;
    if (neg_s <= 0.0f)
        return false;
    // Form the perpendicular vector directly to avoid l_sq - s*s cancellation.
    float px = dx - s * ax;
    float py = dy - s * ay;
    float pz = dz - s * az;
    float perp_sq = shz_mag_sqr3f(px, py, pz);
    float l_sq = shz_mag_sqr3f(dx, dy, dz);
    float bound_sq = shz_fmaf(perp_sq, 0x1p-10f, perp_sq) + l_sq * 0x1p-33f;
    return (neg_s * neg_s) > (b->tan_sq * bound_sq);
}

// Project two unclipped positions (one 32-byte line) per iteration.
// Pairing hides reciprocal latency behind the next point's FTRV and line alloc.
static __attribute__((noinline)) void
project_positions_fast(const ShineWorldPos *src, unsigned count, float cx, float cy)
{
    ShineScreenPos *dst = world_pos;
#ifdef __sh__
    world_project_pairs(src, dst, count, cx, cy);
    src += count & ~1u;
    dst += count & ~1u;
    count &= 1;
#else
    for (; count >= 2; count -= 2, src += 2, dst += 2) {
        if (count > 4)
            SHZ_PREFETCH(src + 4);
        shz_vec3_t p0 = shz_xmtrx_transform_point3(shine_load3(&src[0].x));
        float inv0 = world_inv_z(p0.z);
        shz_vec3_t p1 = shz_xmtrx_transform_point3(shine_load3(&src[1].x));
        float x0 = shz_fmaf(inv0, p0.x, cx);
        float y0 = shz_fmaf(inv0, p0.y, cy);
        float inv1 = world_inv_z(p1.z);
        shine_store4(&dst[0].x, x0, y0, inv0, p0.z);
        float x1 = shz_fmaf(inv1, p1.x, cx);
        float y1 = shz_fmaf(inv1, p1.y, cy);
        shine_store4(&dst[1].x, x1, y1, inv1, p1.z);
    }
#endif
    if (count) {
        shz_vec3_t p = shz_xmtrx_transform_point3(shine_load3(&src[0].x));
        float inv = world_inv_z(p.z);
        shine_store4(&dst[0].x, shz_fmaf(inv, p.x, cx), shz_fmaf(inv, p.y, cy), inv, p.z);
    }
}

// Checked projection for near-crossing blocks. Points behind near_z store
// (u, v, 0, z) for exact near-plane clipping. Pairs front vertices to overlap
// XMTRX FTRV with reciprocal latency.
static __attribute__((noinline)) unsigned
project_positions_checked(const ShineWorldPos *src, unsigned count,
                          float cx, float cy, float near_z)
{
    ShineScreenPos *dst = world_pos;
    unsigned behind = 0;
    unsigned i = 0;
    for (; i + 1 < count; i += 2, src += 2, dst += 2) {
        if (i + 4 < count)
            SHZ_PREFETCH(src + 4);
#if defined(__sh__) && !defined(SHINE_OCRAM)
        shz_dcache_alloc_line(dst);
#endif
        shz_vec3_t p0 = shz_xmtrx_transform_point3(shine_load3(&src[0].x));
        view_xy[i][0] = p0.x;
        view_xy[i][1] = p0.y;
        if (SHZ_LIKELY(p0.z >= near_z)) {
            float inv0 = world_inv_z(p0.z);
            shz_vec3_t p1 = shz_xmtrx_transform_point3(shine_load3(&src[1].x));
            view_xy[i + 1][0] = p1.x;
            view_xy[i + 1][1] = p1.y;
            float x0 = shz_fmaf(inv0, p0.x, cx);
            float y0 = shz_fmaf(inv0, p0.y, cy);
            if (SHZ_LIKELY(p1.z >= near_z)) {
                float inv1 = world_inv_z(p1.z);
                shine_store4(&dst[0].x, x0, y0, inv0, p0.z);
                shine_store4(&dst[1].x, shz_fmaf(inv1, p1.x, cx),
                             shz_fmaf(inv1, p1.y, cy), inv1, p1.z);
            } else {
                shine_store4(&dst[0].x, x0, y0, inv0, p0.z);
                ++behind;
                shine_store4(&dst[1].x, p1.x, p1.y, 0.0f, p1.z);
            }
        } else {
            ++behind;
            shine_store4(&dst[0].x, p0.x, p0.y, 0.0f, p0.z);
            shz_vec3_t p1 = shz_xmtrx_transform_point3(shine_load3(&src[1].x));
            view_xy[i + 1][0] = p1.x;
            view_xy[i + 1][1] = p1.y;
            if (SHZ_LIKELY(p1.z >= near_z)) {
                float inv1 = world_inv_z(p1.z);
                shine_store4(&dst[1].x, shz_fmaf(inv1, p1.x, cx),
                             shz_fmaf(inv1, p1.y, cy), inv1, p1.z);
            } else {
                ++behind;
                shine_store4(&dst[1].x, p1.x, p1.y, 0.0f, p1.z);
            }
        }
    }
    if (i < count) {
        shz_vec3_t p = shz_xmtrx_transform_point3(shine_load3(&src->x));
        view_xy[i][0] = p.x;
        view_xy[i][1] = p.y;
        if (SHZ_LIKELY(p.z >= near_z)) {
            float inv_z = world_inv_z(p.z);
            shine_store4(&dst->x, shz_fmaf(inv_z, p.x, cx),
                         shz_fmaf(inv_z, p.y, cy), inv_z, p.z);
        } else {
            ++behind;
            shine_store4(&dst->x, p.x, p.y, 0.0f, p.z);
        }
    }
    return behind;
}

typedef struct {
    float x, y, inv_z, u, v;
    float vx, vy, z;
    uint32_t argb, offset;
} ClipVert;

static inline uint32_t lerp_argb(uint32_t a, uint32_t b, float t)
{
    uint32_t ti = (uint32_t)(t * 256.0f + 0.5f);
    if (ti > 256u)
        ti = 256u;
    uint32_t it = 256u - ti;
    uint32_t rb = (((a & 0x00ff00ffu) * it + (b & 0x00ff00ffu) * ti) >> 8) & 0x00ff00ffu;
    uint32_t ag = ((((a >> 8) & 0x00ff00ffu) * it + ((b >> 8) & 0x00ff00ffu) * ti)) & 0xff00ff00u;
    return rb | ag;
}

static inline ClipVert make_clip_vert(const ShineScreenPos *sp,
                                      float u, float v, uint32_t argb)
{
    ClipVert cv;
    cv.u = u;
    cv.v = v;
    cv.z = sp->z;
    cv.argb = argb;
    cv.offset = 0;
    cv.x = sp->x;
    cv.y = sp->y;
    cv.inv_z = sp->inv_z;
    cv.vx = view_xy[sp - world_pos][0];
    cv.vy = view_xy[sp - world_pos][1];
    return cv;
}

static inline ClipVert clip_edge(const ShineWorldFrame *f, const ClipVert *a, const ClipVert *b)
{
    // When a is far enough away, the intersection fraction rounds to 1
    // and loses the contribution from a. Start at b for that range.
    if (SHZ_UNLIKELY(a->z - f->near_z > (f->near_z - b->z) * 0x1p16f)) {
        const ClipVert *tmp = a;
        a = b;
        b = tmp;
    }
    float dz = b->z - a->z;
    float t = dz != 0.0f ? (f->near_z - a->z) / dz : 0.0f;
    if (t < 0.0f) t = 0.0f;
    if (t > 1.0f) t = 1.0f;
    float vx = a->vx + (b->vx - a->vx) * t;
    float vy = a->vy + (b->vy - a->vy) * t;
    ClipVert out;
    out.vx = vx;
    out.vy = vy;
    out.z = f->near_z;
    out.inv_z = f->inv_near_z;
    out.x = shz_fmaf(f->inv_near_z, vx, f->cx);
    out.y = shz_fmaf(f->inv_near_z, vy, f->cy);
    out.u = a->u + (b->u - a->u) * t;
    out.v = a->v + (b->v - a->v) * t;
    out.argb = lerp_argb(a->argb, b->argb, t);
    out.offset = lerp_argb(a->offset, b->offset, t);
    return out;
}

static uint32_t *emit_clip_vert(uint32_t *sq, uint32_t cmd, const ClipVert *v,
                                bool uv16, bool plain)
{
    if (plain)
        return shine_sq_emit_vtx_plain(sq, cmd, v->x, v->y, v->inv_z, v->argb);
    if (uv16)
        return shine_sq_emit_vtx16_offset(sq, cmd, v->x, v->y, v->inv_z,
                                          shine_uv16_pack(v->u, v->v), v->argb, v->offset);
    return shine_sq_emit_vtx_offset(sq, cmd, v->x, v->y, v->inv_z, v->u, v->v,
                                    v->argb, v->offset);
}

// Keep room for later, wider floors. A string of narrow triangles along
// a kerb can otherwise exhaust the candidate list. Only the final three
// slots have successively larger two-, four- and eight-tile preferences.
// A single-slot collector always accepts its first valid surface.
static inline void publish_occluder(const ShineWorldFrame *f)
{
    unsigned n = *f->occluder_count;
    unsigned remain = f->occluder_capacity - n;
    const ShineOccluder *s = &f->occluders[n];
    if (n == 0 || remain > 3 || s->right - s->left >= (float)(512u >> remain))
        *f->occluder_count = n + 1;
}

static inline void record_occluder_tri(const ShineWorldFrame *f, shz_vec3_t a,
                                       shz_vec3_t b, shz_vec3_t c)
{
    float ey = f->occluder_exit_y;
    float w = f->view.width;
    if ((a.y < ey && b.y < ey && c.y < ey) ||
        (a.y >= f->view.height && b.y >= f->view.height && c.y >= f->view.height) ||
        (a.x >= w && b.x >= w && c.x >= w) ||
        (a.x <= 0.0f && b.x <= 0.0f && c.x <= 0.0f))
        return;
    if (*f->occluder_count < f->occluder_capacity &&
        shine_pvr_occluder(&f->occluders[*f->occluder_count], a, b, c, ey, w)) {
        publish_occluder(f);
    }
}

#if defined(__GNUC__) && !defined(__clang__)
#define SHINE_WORLD_NOINLINE_COMPACT __attribute__((noinline, optimize("no-unswitch-loops")))
#else
#define SHINE_WORLD_NOINLINE_COMPACT __attribute__((noinline))
#endif

// Clip a partially crossing triangle (1 or 2 vertices inside) at z = near_z.
static __attribute__((noinline)) uint32_t *
emit_clipped_tri(uint32_t *sq, const ShineWorldFrame *f,
                 const ClipVert *a, const ClipVert *b, const ClipVert *c,
                 bool uv16, bool plain, bool collect_occ,
                 unsigned *emitted)
{
    int ia = a->inv_z > 0.0f;
    int ib = b->inv_z > 0.0f;
    int ic = c->inv_z > 0.0f;
    int inside = ia + ib + ic;

    ClipVert v0, v1, v2, v3;
    if (inside == 1) {
        const ClipVert *in0, *out0, *out1;
        if (ia)      { in0 = a; out0 = b; out1 = c; }
        else if (ib) { in0 = b; out0 = c; out1 = a; }
        else         { in0 = c; out0 = a; out1 = b; }
        v0 = *in0;
        v1 = clip_edge(f, in0, out0);
        v2 = clip_edge(f, in0, out1);
        sq = emit_clip_vert(sq, SHINE_PVR_VERTEX, &v0, uv16, plain);
        sq = emit_clip_vert(sq, SHINE_PVR_VERTEX, &v1, uv16, plain);
        sq = emit_clip_vert(sq, SHINE_PVR_EOL,    &v2, uv16, plain);
        if (collect_occ) {
            record_occluder_tri(f, shz_vec3_init(v0.x, v0.y, v0.inv_z),
                                shz_vec3_init(v1.x, v1.y, v1.inv_z),
                                shz_vec3_init(v2.x, v2.y, v2.inv_z));
        }
        *emitted += 3;
        return sq;
    }

    // inside == 2: quad (strip of 4 vertices preserving winding).
    const ClipVert *in0, *in1, *out0;
    if (!ia)      { out0 = a; in0 = b; in1 = c; }
    else if (!ib) { out0 = b; in0 = c; in1 = a; }
    else          { out0 = c; in0 = a; in1 = b; }
    v0 = *in0;
    v1 = *in1;
    v2 = clip_edge(f, in0, out0);
    v3 = clip_edge(f, in1, out0);
    sq = emit_clip_vert(sq, SHINE_PVR_VERTEX, &v0, uv16, plain);
    sq = emit_clip_vert(sq, SHINE_PVR_VERTEX, &v1, uv16, plain);
    sq = emit_clip_vert(sq, SHINE_PVR_VERTEX, &v2, uv16, plain);
    sq = emit_clip_vert(sq, SHINE_PVR_EOL,    &v3, uv16, plain);
    if (collect_occ) {
        shz_vec3_t p0 = shz_vec3_init(v0.x, v0.y, v0.inv_z);
        shz_vec3_t p1 = shz_vec3_init(v1.x, v1.y, v1.inv_z);
        shz_vec3_t p2 = shz_vec3_init(v2.x, v2.y, v2.inv_z);
        shz_vec3_t p3 = shz_vec3_init(v3.x, v3.y, v3.inv_z);
        float bottom = f->view.height;
        // A quad wholly above the exit line or below the screen hides no
        // sample there.
        if (!(p0.y < f->occluder_exit_y && p1.y < f->occluder_exit_y &&
              p2.y < f->occluder_exit_y && p3.y < f->occluder_exit_y) &&
            !(p0.y >= bottom && p1.y >= bottom && p2.y >= bottom && p3.y >= bottom)) {
            if (*f->occluder_count < f->occluder_capacity &&
                shine_pvr_occluder_strip(&f->occluders[*f->occluder_count],
                                         p0, p1, p2, &p3,
                                         f->occluder_exit_y, f->view.width)) {
                publish_occluder(f);
            } else {
                record_occluder_tri(f, p0, p1, p2);
                record_occluder_tri(f, p2, p1, p3);
            }
        }
    }
    *emitted += 4;
    return sq;
}

// Parallel red+blue RGB565 unpack (~10 ALU ops vs 18).
static inline uint32_t unpack_rgb565(uint16_t c)
{
    uint32_t rb = (((uint32_t)c & 0xf800u) << 8) | (((uint32_t)c & 0x001fu) << 3);
    uint32_t g  = ((uint32_t)c & 0x07e0u) << 5;
    return 0xff000000u | rb | ((rb >> 5) & 0x070007u) | g | ((g >> 6) & 0x000300u);
}

#define EMIT_C8_PLAIN(c, col) do {                                            \
    uint32_t pf = (c)->pos_flags;                                             \
    uint32_t cmd = SHINE_PVR_VERTEX | ((pf & SHINE_CORNER_EOL) << 16);        \
    sq = shine_sq_emit_vtx_plain_pos(sq, cmd,                                 \
                                     pos_base + (pf & SHINE_CORNER_POS_MASK), \
                                     (col));                                  \
} while (0)

#define EMIT_C8_TEX(c, col) do {                                              \
    uint32_t pf = (c)->pos_flags;                                             \
    uint32_t cmd = SHINE_PVR_VERTEX | ((pf & SHINE_CORNER_EOL) << 16);        \
    sq = shine_sq_emit_vtx16_pos(sq, cmd,                                     \
                                 pos_base + (pf & SHINE_CORNER_POS_MASK),     \
                                 (c)->uv16, (col));                           \
} while (0)

// Stream one unclipped 8-byte palette-indexed block (2 corners per SQ pair).
static inline uint32_t *stream_corners_indexed(uint32_t *sq,
                                               const ShineWorldCorner8 *corners,
                                               unsigned count, bool plain,
                                               const uint32_t *palette)
{
    const uint8_t *pos_base = (const uint8_t *)world_pos;
    if (plain) {
        for (; count >= 2; count -= 2, corners += 2) {
            if (count > 8)
                SHZ_PREFETCH(corners + 8);
            EMIT_C8_PLAIN(corners + 0, palette[corners[0].rgb565]);
            EMIT_C8_PLAIN(corners + 1, palette[corners[1].rgb565]);
        }
        if (count)
            EMIT_C8_PLAIN(corners, palette[corners->rgb565]);
    } else {
        for (; count >= 2; count -= 2, corners += 2) {
            if (count > 8)
                SHZ_PREFETCH(corners + 8);
            EMIT_C8_TEX(corners + 0, palette[corners[0].rgb565]);
            EMIT_C8_TEX(corners + 1, palette[corners[1].rgb565]);
        }
        if (count)
            EMIT_C8_TEX(corners, palette[corners->rgb565]);
    }
    return sq;
}

// Stream one unclipped 8-byte compact RGB565+UV16 block (2 corners per SQ pair).
static inline uint32_t *stream_corners_compact(uint32_t *sq,
                                               const ShineWorldCorner8 *corners,
                                               unsigned count, bool plain)
{
    const uint8_t *pos_base = (const uint8_t *)world_pos;
    if (plain) {
        for (; count >= 2; count -= 2, corners += 2) {
            if (count > 8)
                SHZ_PREFETCH(corners + 8);
            EMIT_C8_PLAIN(corners + 0, unpack_rgb565(corners[0].rgb565));
            EMIT_C8_PLAIN(corners + 1, unpack_rgb565(corners[1].rgb565));
        }
        if (count)
            EMIT_C8_PLAIN(corners, unpack_rgb565(corners->rgb565));
    } else {
        for (; count >= 2; count -= 2, corners += 2) {
            if (count > 8)
                SHZ_PREFETCH(corners + 8);
            EMIT_C8_TEX(corners + 0, unpack_rgb565(corners[0].rgb565));
            EMIT_C8_TEX(corners + 1, unpack_rgb565(corners[1].rgb565));
        }
        if (count)
            EMIT_C8_TEX(corners, unpack_rgb565(corners->rgb565));
    }
    return sq;
}

// Stream one unclipped 12-byte UV16 block straight to Store Queues.
static inline uint32_t *stream_corners_uv16(uint32_t *sq,
                                            const ShineWorldCorner16 *corners,
                                            unsigned count, bool plain)
{
    const uint8_t *pos_base = (const uint8_t *)world_pos;
    if (plain) {
        for (; count >= 2; count -= 2, corners += 2) {
            if (count > 4)
                SHZ_PREFETCH(corners + 4);
            uint32_t c0 = SHINE_PVR_VERTEX | ((uint32_t)corners[0].flags << 16);
            sq = shine_sq_emit_vtx_plain_pos(sq, c0, pos_base + corners[0].pos_offset,
                                             corners[0].argb);
            uint32_t c1 = SHINE_PVR_VERTEX | ((uint32_t)corners[1].flags << 16);
            sq = shine_sq_emit_vtx_plain_pos(sq, c1, pos_base + corners[1].pos_offset,
                                             corners[1].argb);
        }
        if (count) {
            uint32_t c0 = SHINE_PVR_VERTEX | ((uint32_t)corners[0].flags << 16);
            sq = shine_sq_emit_vtx_plain_pos(sq, c0, pos_base + corners[0].pos_offset,
                                             corners[0].argb);
        }
    } else {
        for (; count >= 2; count -= 2, corners += 2) {
            if (count > 4)
                SHZ_PREFETCH(corners + 4);
            uint32_t c0 = SHINE_PVR_VERTEX | ((uint32_t)corners[0].flags << 16);
            sq = shine_sq_emit_vtx16_pos(sq, c0, pos_base + corners[0].pos_offset,
                                         corners[0].uv16, corners[0].argb);
            uint32_t c1 = SHINE_PVR_VERTEX | ((uint32_t)corners[1].flags << 16);
            sq = shine_sq_emit_vtx16_pos(sq, c1, pos_base + corners[1].pos_offset,
                                         corners[1].uv16, corners[1].argb);
        }
        if (count) {
            uint32_t c0 = SHINE_PVR_VERTEX | ((uint32_t)corners[0].flags << 16);
            sq = shine_sq_emit_vtx16_pos(sq, c0, pos_base + corners[0].pos_offset,
                                         corners[0].uv16, corners[0].argb);
        }
    }
    return sq;
}

// Stream one unclipped 16-byte float-UV block straight to Store Queues.
static inline uint32_t *stream_corners_uv32(uint32_t *sq,
                                            const ShineWorldCorner32 *corners,
                                            unsigned count, bool plain)
{
    const uint8_t *pos_base = (const uint8_t *)world_pos;
    if (plain) {
        for (; count >= 2; count -= 2, corners += 2) {
            if (count > 4)
                SHZ_PREFETCH(corners + 4);
            uint32_t c0 = SHINE_PVR_VERTEX | ((uint32_t)corners[0].flags << 16);
            sq = shine_sq_emit_vtx_plain_pos(sq, c0, pos_base + corners[0].pos_offset,
                                             corners[0].argb);
            uint32_t c1 = SHINE_PVR_VERTEX | ((uint32_t)corners[1].flags << 16);
            sq = shine_sq_emit_vtx_plain_pos(sq, c1, pos_base + corners[1].pos_offset,
                                             corners[1].argb);
        }
        if (count) {
            uint32_t c0 = SHINE_PVR_VERTEX | ((uint32_t)corners[0].flags << 16);
            sq = shine_sq_emit_vtx_plain_pos(sq, c0, pos_base + corners[0].pos_offset,
                                             corners[0].argb);
        }
    } else {
        for (; count >= 2; count -= 2, corners += 2) {
            if (count > 4)
                SHZ_PREFETCH(corners + 4);
            uint32_t c0 = SHINE_PVR_VERTEX | ((uint32_t)corners[0].flags << 16);
            sq = shine_sq_emit_vtx_pos(sq, c0, pos_base + corners[0].pos_offset,
                                       &corners[0].u, corners[0].argb);
            uint32_t c1 = SHINE_PVR_VERTEX | ((uint32_t)corners[1].flags << 16);
            sq = shine_sq_emit_vtx_pos(sq, c1, pos_base + corners[1].pos_offset,
                                       &corners[1].u, corners[1].argb);
        }
        if (count) {
            uint32_t c0 = SHINE_PVR_VERTEX | ((uint32_t)corners[0].flags << 16);
            sq = shine_sq_emit_vtx_pos(sq, c0, pos_base + corners[0].pos_offset,
                                       &corners[0].u, corners[0].argb);
        }
    }
    return sq;
}

static SHINE_WORLD_NOINLINE_COMPACT uint32_t *
whole_strip_cold(uint32_t *sq, ShineCornerMode mode, const void *corners,
                 unsigned n, bool plain, const uint32_t *palette)
{
    if (mode == SHINE_CORNER_INDEXED)
        return stream_corners_indexed(sq, corners, n, true, palette);
    if (mode == SHINE_CORNER_COMPACT)
        return stream_corners_compact(sq, corners, n, plain);
    if (mode == SHINE_CORNER_UV16)
        return stream_corners_uv16(sq, corners, n, true);
    return stream_corners_uv32(sq, corners, n, plain);
}

static __attribute__((noinline)) uint32_t *
whole_strip(uint32_t *sq, ShineCornerMode mode, const void *corners,
            unsigned n, bool plain, const uint32_t *palette)
{
    if (SHZ_UNLIKELY(plain))
        return whole_strip_cold(sq, mode, corners, n, true, palette);
#ifdef __sh__
    if (mode == SHINE_CORNER_INDEXED || mode == SHINE_CORNER_UV32)
        return world_screen_span(sq, world_pos, corners, n, palette);
#endif
    if (mode == SHINE_CORNER_INDEXED)
        return stream_corners_indexed(sq, corners, n, false, palette);
    if (mode == SHINE_CORNER_COMPACT)
        return stream_corners_compact(sq, corners, n, false);
    if (mode == SHINE_CORNER_UV16)
        return stream_corners_uv16(sq, corners, n, false);
    return whole_strip_cold(sq, mode, corners, n, false, palette);
}

static __attribute__((noinline)) uint32_t *
stream_direct_block_cold(uint32_t *sq, const ShineWorldPos *pos,
                         ShineCornerMode mode, const void *data, unsigned n,
                         bool plain, const uint32_t *palette, float cx, float cy)
{
    if (mode == SHINE_CORNER_INDEXED) {
        const ShineWorldCorner8 *c = (const ShineWorldCorner8 *)data;
        for (unsigned i = 0; i < n; ++i, ++c) {
            uint32_t pf = c->pos_flags;
            const ShineWorldPos *wp = pos + ((pf & SHINE_CORNER_POS_MASK) >> SHINE_CORNER_POS_SHIFT);
            shz_vec3_t p = shz_xmtrx_transform_point3(shine_load3(&wp->x));
            float inv = world_inv_z(p.z);
            uint32_t cmd = SHINE_PVR_VERTEX | ((pf & SHINE_CORNER_EOL) << 16);
            sq = shine_sq_emit_vtx_plain(sq, cmd, shz_fmaf(inv, p.x, cx),
                                         shz_fmaf(inv, p.y, cy), inv,
                                         palette[c->rgb565]);
        }
    } else if (mode == SHINE_CORNER_UV16) {
        const ShineWorldCorner16 *c = (const ShineWorldCorner16 *)data;
        for (unsigned i = 0; i < n; ++i, ++c) {
            const ShineWorldPos *wp = pos + (c->pos_offset >> SHINE_CORNER_POS_SHIFT);
            shz_vec3_t p = shz_xmtrx_transform_point3(shine_load3(&wp->x));
            float inv = world_inv_z(p.z);
            uint32_t cmd = SHINE_PVR_VERTEX | ((uint32_t)c->flags << 16);
            sq = shine_sq_emit_vtx_plain(sq, cmd, shz_fmaf(inv, p.x, cx),
                                         shz_fmaf(inv, p.y, cy), inv, c->argb);
        }
    } else if (mode == SHINE_CORNER_COMPACT) {
        const ShineWorldCorner8 *c = (const ShineWorldCorner8 *)data;
        for (unsigned i = 0; i < n; ++i, ++c) {
            uint32_t pf = c->pos_flags;
            const ShineWorldPos *wp = pos + ((pf & SHINE_CORNER_POS_MASK) >> SHINE_CORNER_POS_SHIFT);
            shz_vec3_t p = shz_xmtrx_transform_point3(shine_load3(&wp->x));
            float inv = world_inv_z(p.z);
            uint32_t col = unpack_rgb565(c->rgb565);
            uint32_t cmd = SHINE_PVR_VERTEX | ((pf & SHINE_CORNER_EOL) << 16);
            float sx = shz_fmaf(inv, p.x, cx);
            float sy = shz_fmaf(inv, p.y, cy);
            if (plain)
                sq = shine_sq_emit_vtx_plain(sq, cmd, sx, sy, inv, col);
            else
                sq = shine_sq_emit_vtx16(sq, cmd, sx, sy, inv, c->uv16, col);
        }
    } else {
        const ShineWorldCorner32 *c = (const ShineWorldCorner32 *)data;
        for (unsigned i = 0; i < n; ++i, ++c) {
            const ShineWorldPos *wp = pos + (c->pos_offset >> SHINE_CORNER_POS_SHIFT);
            shz_vec3_t p = shz_xmtrx_transform_point3(shine_load3(&wp->x));
            float inv = world_inv_z(p.z);
            uint32_t cmd = SHINE_PVR_VERTEX | ((uint32_t)c->flags << 16);
            float sx = shz_fmaf(inv, p.x, cx);
            float sy = shz_fmaf(inv, p.y, cy);
            if (plain)
                sq = shine_sq_emit_vtx_plain(sq, cmd, sx, sy, inv, c->argb);
            else
                sq = shine_sq_emit_vtx(sq, cmd, sx, sy, inv, c->u, c->v, c->argb);
        }
    }
    return sq;
}

// Direct XYZ -> XMTRX -> Store Queue writer for low-reuse unclipped blocks.
// Skips the world_pos scratchpad completely.
static __attribute__((noinline)) uint32_t *
stream_direct_block(uint32_t *sq, const ShineWorldPos *pos, ShineCornerMode mode,
                    const void *data, unsigned n, bool plain,
                    const uint32_t *palette, float cx, float cy, bool linear)
{
    (void)linear;
    if (SHZ_UNLIKELY(plain))
        return stream_direct_block_cold(sq, pos, mode, data, n, true, palette, cx, cy);
#ifdef __sh__
    if (mode == SHINE_CORNER_INDEXED || mode == SHINE_CORNER_UV32)
        return world_direct_span(sq, pos, data, n, palette, cx, cy, linear);
#endif
    if (mode == SHINE_CORNER_INDEXED) {
        const ShineWorldCorner8 *c = (const ShineWorldCorner8 *)data;
        for (; n >= 2; n -= 2, c += 2) {
            if (n > 4) {
                SHZ_PREFETCH(c + 4);
                SHZ_PREFETCH(pos + ((c[4].pos_flags & SHINE_CORNER_POS_MASK) >> SHINE_CORNER_POS_SHIFT));
            }
            uint32_t pf0 = c[0].pos_flags, pf1 = c[1].pos_flags;
            const ShineWorldPos *wp0 = pos + ((pf0 & SHINE_CORNER_POS_MASK) >> SHINE_CORNER_POS_SHIFT);
            const ShineWorldPos *wp1 = pos + ((pf1 & SHINE_CORNER_POS_MASK) >> SHINE_CORNER_POS_SHIFT);
            shz_vec3_t p0 = shz_xmtrx_transform_point3(shine_load3(&wp0->x));
            float inv0 = world_inv_z(p0.z);
            shz_vec3_t p1 = shz_xmtrx_transform_point3(shine_load3(&wp1->x));
            uint32_t cmd0 = SHINE_PVR_VERTEX | ((pf0 & SHINE_CORNER_EOL) << 16);
            float sx0 = shz_fmaf(inv0, p0.x, cx);
            float sy0 = shz_fmaf(inv0, p0.y, cy);
            float inv1 = world_inv_z(p1.z);
            sq = shine_sq_emit_vtx16(sq, cmd0, sx0, sy0, inv0,
                                     c[0].uv16, palette[c[0].rgb565]);
            uint32_t cmd1 = SHINE_PVR_VERTEX | ((pf1 & SHINE_CORNER_EOL) << 16);
            sq = shine_sq_emit_vtx16(sq, cmd1, shz_fmaf(inv1, p1.x, cx),
                                     shz_fmaf(inv1, p1.y, cy), inv1,
                                     c[1].uv16, palette[c[1].rgb565]);
        }
        if (n) {
            uint32_t pf0 = c[0].pos_flags;
            const ShineWorldPos *wp0 = pos + ((pf0 & SHINE_CORNER_POS_MASK) >> SHINE_CORNER_POS_SHIFT);
            shz_vec3_t p0 = shz_xmtrx_transform_point3(shine_load3(&wp0->x));
            float inv0 = world_inv_z(p0.z);
            uint32_t cmd0 = SHINE_PVR_VERTEX | ((pf0 & SHINE_CORNER_EOL) << 16);
            sq = shine_sq_emit_vtx16(sq, cmd0, shz_fmaf(inv0, p0.x, cx),
                                     shz_fmaf(inv0, p0.y, cy), inv0,
                                     c[0].uv16, palette[c[0].rgb565]);
        }
        return sq;
    }
    if (mode == SHINE_CORNER_COMPACT) {
        const ShineWorldCorner8 *c = (const ShineWorldCorner8 *)data;
        for (; n >= 2; n -= 2, c += 2) {
            if (n > 4) {
                SHZ_PREFETCH(c + 4);
                SHZ_PREFETCH(pos + ((c[4].pos_flags & SHINE_CORNER_POS_MASK) >> SHINE_CORNER_POS_SHIFT));
            }
            uint32_t pf0 = c[0].pos_flags, pf1 = c[1].pos_flags;
            const ShineWorldPos *wp0 = pos + ((pf0 & SHINE_CORNER_POS_MASK) >> SHINE_CORNER_POS_SHIFT);
            const ShineWorldPos *wp1 = pos + ((pf1 & SHINE_CORNER_POS_MASK) >> SHINE_CORNER_POS_SHIFT);
            shz_vec3_t p0 = shz_xmtrx_transform_point3(shine_load3(&wp0->x));
            float inv0 = world_inv_z(p0.z);
            shz_vec3_t p1 = shz_xmtrx_transform_point3(shine_load3(&wp1->x));
            uint32_t cmd0 = SHINE_PVR_VERTEX | ((pf0 & SHINE_CORNER_EOL) << 16);
            uint32_t col0 = unpack_rgb565(c[0].rgb565);
            float sx0 = shz_fmaf(inv0, p0.x, cx);
            float sy0 = shz_fmaf(inv0, p0.y, cy);
            float inv1 = world_inv_z(p1.z);
            sq = shine_sq_emit_vtx16(sq, cmd0, sx0, sy0, inv0, c[0].uv16, col0);
            uint32_t cmd1 = SHINE_PVR_VERTEX | ((pf1 & SHINE_CORNER_EOL) << 16);
            uint32_t col1 = unpack_rgb565(c[1].rgb565);
            sq = shine_sq_emit_vtx16(sq, cmd1, shz_fmaf(inv1, p1.x, cx),
                                     shz_fmaf(inv1, p1.y, cy), inv1,
                                     c[1].uv16, col1);
        }
        if (n) {
            uint32_t pf0 = c[0].pos_flags;
            const ShineWorldPos *wp0 = pos + ((pf0 & SHINE_CORNER_POS_MASK) >> SHINE_CORNER_POS_SHIFT);
            shz_vec3_t p0 = shz_xmtrx_transform_point3(shine_load3(&wp0->x));
            float inv0 = world_inv_z(p0.z);
            uint32_t cmd0 = SHINE_PVR_VERTEX | ((pf0 & SHINE_CORNER_EOL) << 16);
            sq = shine_sq_emit_vtx16(sq, cmd0, shz_fmaf(inv0, p0.x, cx),
                                     shz_fmaf(inv0, p0.y, cy), inv0,
                                     c[0].uv16, unpack_rgb565(c[0].rgb565));
        }
        return sq;
    }
    if (mode == SHINE_CORNER_UV16) {
        const ShineWorldCorner16 *c = (const ShineWorldCorner16 *)data;
        for (; n >= 2; n -= 2, c += 2) {
            if (n > 4) {
                SHZ_PREFETCH(c + 4);
                SHZ_PREFETCH(pos + (c[4].pos_offset >> SHINE_CORNER_POS_SHIFT));
            }
            const ShineWorldPos *wp0 = pos + (c[0].pos_offset >> SHINE_CORNER_POS_SHIFT);
            const ShineWorldPos *wp1 = pos + (c[1].pos_offset >> SHINE_CORNER_POS_SHIFT);
            shz_vec3_t p0 = shz_xmtrx_transform_point3(shine_load3(&wp0->x));
            float inv0 = world_inv_z(p0.z);
            shz_vec3_t p1 = shz_xmtrx_transform_point3(shine_load3(&wp1->x));
            uint32_t cmd0 = SHINE_PVR_VERTEX | ((uint32_t)c[0].flags << 16);
            float sx0 = shz_fmaf(inv0, p0.x, cx);
            float sy0 = shz_fmaf(inv0, p0.y, cy);
            float inv1 = world_inv_z(p1.z);
            sq = shine_sq_emit_vtx16(sq, cmd0, sx0, sy0, inv0, c[0].uv16, c[0].argb);
            uint32_t cmd1 = SHINE_PVR_VERTEX | ((uint32_t)c[1].flags << 16);
            sq = shine_sq_emit_vtx16(sq, cmd1, shz_fmaf(inv1, p1.x, cx),
                                     shz_fmaf(inv1, p1.y, cy), inv1,
                                     c[1].uv16, c[1].argb);
        }
        if (n) {
            const ShineWorldPos *wp0 = pos + (c[0].pos_offset >> SHINE_CORNER_POS_SHIFT);
            shz_vec3_t p0 = shz_xmtrx_transform_point3(shine_load3(&wp0->x));
            float inv0 = world_inv_z(p0.z);
            uint32_t cmd0 = SHINE_PVR_VERTEX | ((uint32_t)c[0].flags << 16);
            sq = shine_sq_emit_vtx16(sq, cmd0, shz_fmaf(inv0, p0.x, cx),
                                     shz_fmaf(inv0, p0.y, cy), inv0,
                                     c[0].uv16, c[0].argb);
        }
        return sq;
    }
    return stream_direct_block_cold(sq, pos, mode, data, n, false, palette, cx, cy);
}

static inline const ShineScreenPos *point_at(const uint8_t *raw)
{
    return (const ShineScreenPos *)((const uint8_t *)world_pos + world_position_offset(raw));
}

static inline ShineWorldShade shade_at(const ShineWorldFrame *frame, uint32_t corner_argb)
{
    unsigned index = corner_argb & 0xfffu;
    ShineWorldShade shade = frame->shades[index < frame->shade_count ? index : 0u];
    shade.rgb = (corner_argb & 0xff000000u) | (shade.rgb & 0xffffffu);
    return shade;
}

static inline uint32_t *emit_shaded_corner(uint32_t *sq, uint32_t cmd,
                                           const ShineWorldFrame *frame,
                                           const uint8_t *raw, ShineCornerMode mode, bool plain)
{
    const ShineScreenPos *p = point_at(raw);
    const ShineWorldCorner16 *uv16 = (const void *)raw;
    const ShineWorldCorner32 *uv32 = (const void *)raw;
    bool packed = mode == SHINE_CORNER_UV16;
    ShineWorldShade shade = shade_at(frame, packed ? uv16->argb : uv32->argb);
    if (plain)
        return shine_sq_emit_vtx_plain_pos(sq, cmd, p, shade.rgb);
    if (packed)
        return shine_sq_emit_vtx16_offset(sq, cmd, p->x, p->y, p->inv_z,
                                          uv16->uv16, shade.rgb, shade.offset);
    return shine_sq_emit_vtx_offset(sq, cmd, p->x, p->y, p->inv_z,
                                    uv32->u, uv32->v, shade.rgb, shade.offset);
}

static uint32_t *emit_projected_strip(uint32_t *sq, const ShineWorldFrame *frame,
                                      ShineCornerMode mode, const uint8_t *data,
                                      unsigned n, bool plain, const uint32_t *palette)
{
    if (!frame->shades || mode >= SHINE_CORNER_COMPACT)
        return whole_strip(sq, mode, data, n, plain, palette);
    for (unsigned i = 0; i < n; ++i, data += corner_stride_bytes(mode)) {
        uint32_t cmd = corner_is_eol(data, mode) ? SHINE_PVR_EOL : SHINE_PVR_VERTEX;
        sq = emit_shaded_corner(sq, cmd, frame, data, mode, plain);
    }
    return sq;
}

static ClipVert corner(const ShineWorldFrame *frame, const uint32_t *palette, const uint8_t *raw,
                       ShineCornerMode mode)
{
    float u, v;
    uint32_t color;
    if (mode >= SHINE_CORNER_COMPACT) {
        const ShineWorldCorner8 *vtx = (const ShineWorldCorner8 *)raw;
        shine_uv16_unpack(vtx->uv16, &u, &v);
        color = palette ? palette[vtx->rgb565] : unpack_rgb565(vtx->rgb565);
    } else if (mode == SHINE_CORNER_UV16) {
        const ShineWorldCorner16 *vtx = (const ShineWorldCorner16 *)raw;
        shine_uv16_unpack(vtx->uv16, &u, &v);
        color = vtx->argb;
    } else {
        const ShineWorldCorner32 *vtx = (const ShineWorldCorner32 *)raw;
        u = vtx->u;
        v = vtx->v;
        color = vtx->argb;
    }
    ClipVert cv = make_clip_vert(point_at(raw), u, v, color);
    if (frame->shades && mode < SHINE_CORNER_COMPACT) {
        ShineWorldShade shade = shade_at(frame, color);
        cv.argb = shade.rgb;
        cv.offset = shade.offset;
    }
    return cv;
}

static inline bool same_pvr_header(const ShinePvrHeader *a, const ShinePvrHeader *b)
{
    return a->pcw == b->pcw && a->isp == b->isp && a->tsp == b->tsp && a->tcw == b->tcw;
}

// A ground occluder must write opaque depth with GREATER or GEQUAL.
// Face culling or a user clip could leave holes inside its projected outline.
static inline bool is_ground_occluder_hdr(const ShineWorldFrame *f,
                                          const ShinePvrHeader *hdr)
{
    return f->occluders && f->occluder_count &&
           *f->occluder_count < f->occluder_capacity &&
           (hdr->pcw & (SHINE_PCW_LIST_MASK | SHINE_PCW_USER_CLIP)) == 0 &&
           !(hdr->isp & SHINE_ISP_ZWRITE_OFF) &&
           !(hdr->isp & SHINE_ISP_CULL_DIR_BIT) &&
           isp_depth_greater_or_gequal(hdr->isp);
}

// One AND across a strip classifies it. FRONT alone passes unchanged, zero
// crosses the near plane, and any other result shares a rejecting plane.
// A word per position maps the baked byte offset with one SHLR2.
static uint32_t edge_codes[SHINE_WORLD_MAX_POS] __attribute__((aligned(32)));

// A strip crossing the eye can still lie entirely outside one side plane.
// Test scaled view coordinates before division, including negative Z.
// Only evaluate these planes for strips with corners on both sides of
// the near plane. Ordinary front strips retain their exact screen test,
// and entirely rear strips need no arithmetic. A front corner must fail the
// actual projected test before it can reject a mixed strip.
//
// Bound the magnitudes of X, Y and each side slope times Z by 2^24 near.
// At that bound, the 2^8 near margin covers 128 binary32 epsilons.
// This allows for plane evaluation, interpolation and reprojection.
// Outside this range use ordinary clipping with the original view coordinates.
static __attribute__((noinline)) bool
classify_crossings(const uint8_t *data, unsigned count, unsigned stride,
                   const ShineWorldFrame *f)
{
    unsigned common = 15;
    for (; count; --count, data += stride) {
        unsigned i = world_position_offset(data) >> SHINE_CORNER_POS_SHIFT;
        unsigned code = edge_codes[i];
        if (code != WORLD_BEHIND && !(common &= code))
            return false;
        float x = view_xy[i][0], y = view_xy[i][1], z = world_pos[i].z;
        if (shz_fabsf(x) > f->cut_limit || shz_fabsf(y) > f->cut_limit ||
            shz_fabsf(z) > f->cut_depth)
            return false;
        unsigned sides = world_cut_code(shz_fmaf(f->cx, z, x),
                                        shz_fmaf(f->rx, z, -x),
                                        shz_fmaf(f->cy, z, y),
                                        shz_fmaf(f->by, z, -y), f->cut_threshold);
        if (!(common &= sides))
            return false;
    }
    return true;
}

static __attribute__((noinline)) bool
classify_edges(unsigned count, const ShineWorldView *view)
{
    float width = view->width, height = view->height;
    unsigned any = 0;
    for (unsigned i = 0; i < count; ++i) {
        const ShineScreenPos *p = &world_pos[i];
        unsigned code = !p->inv_z ? WORLD_BEHIND :
            world_front_code(p->x, p->y, width, height);
        edge_codes[i] = code;
        any |= code;
    }
    return any == WORLD_FRONT;
}

static inline unsigned edge_code(const uint8_t *raw)
{
    return world_strip_code(edge_codes, raw);
}

// Emit one unclipped front-run corner straight from world_pos without UV16 round-trip.
static inline uint32_t *emit_front_corner(uint32_t *sq, uint32_t cmd,
                                          const uint32_t *palette,
                                          const uint8_t *raw,
                                          ShineCornerMode mode, bool plain)
{
    const uint8_t *pos_base = (const uint8_t *)world_pos;
    if (mode >= SHINE_CORNER_COMPACT) {
        const ShineWorldCorner8 *vtx = (const ShineWorldCorner8 *)raw;
        const void *xyz = pos_base + (vtx->pos_flags & SHINE_CORNER_POS_MASK);
        uint32_t col = palette ? palette[vtx->rgb565] : unpack_rgb565(vtx->rgb565);
        return plain ? shine_sq_emit_vtx_plain_pos(sq, cmd, xyz, col)
                     : shine_sq_emit_vtx16_pos(sq, cmd, xyz, vtx->uv16, col);
    }
    if (mode == SHINE_CORNER_UV16) {
        const ShineWorldCorner16 *vtx = (const ShineWorldCorner16 *)raw;
        const void *xyz = pos_base + vtx->pos_offset;
        return plain ? shine_sq_emit_vtx_plain_pos(sq, cmd, xyz, vtx->argb)
                     : shine_sq_emit_vtx16_pos(sq, cmd, xyz, vtx->uv16, vtx->argb);
    }
    const ShineWorldCorner32 *vtx = (const ShineWorldCorner32 *)raw;
    const void *xyz = pos_base + vtx->pos_offset;
    return plain ? shine_sq_emit_vtx_plain_pos(sq, cmd, xyz, vtx->argb)
                 : shine_sq_emit_vtx_pos(sq, cmd, xyz, &vtx->u, vtx->argb);
}

// Consume exactly the projected vertices already emitted, across one
// or more complete strips. No surface may bridge an EOL.
static SHINE_WORLD_NOINLINE_COMPACT void
collect_ground(const ShineWorldFrame *frame, const uint8_t *data, unsigned count,
               ShineCornerMode mode)
{
    size_t stride = corner_stride_bytes(mode);
    unsigned skip = mode >= SHINE_CORNER_COMPACT ?
        SHINE_CORNER_NO_GROUND : SHINE_CORNER_NO_GROUND << 16;
    if (count < 3)
        return;
    const uint8_t *end = data + count * stride;
    for (data += 2 * stride; data < end; data += stride) {
        uint32_t word = world_corner_word(data);
        if (word & skip)
            continue;
        const uint8_t *a = data - 2 * stride, *b = data - stride;
        if (corner_is_eol(a, mode) || corner_is_eol(b, mode))
            continue;
        const ShineScreenPos *p = point_at(a), *q = point_at(b), *r = point_at(data);
        if (p->y < frame->occluder_exit_y && q->y < frame->occluder_exit_y &&
            r->y < frame->occluder_exit_y)
            continue;
        record_occluder_tri(frame, shz_vec3_init(p->x, p->y, p->inv_z),
                            shz_vec3_init(q->x, q->y, q->inv_z),
                            shz_vec3_init(r->x, r->y, r->inv_z));
        if (*frame->occluder_count >= frame->occluder_capacity)
            break;
    }
}

typedef struct {
    const uint8_t *next, *end, *start;
    unsigned stride, eol;
} EdgeCursor;

// Count corners. Positive spans keep the original strip endings.
// A negative span names one strip to clip. Zero ends the scan.
// The scan needs only corner flags and outcodes, leaving material state to the emitter.
static SHINE_WORLD_NOINLINE_COMPACT int
edge_span(EdgeCursor *cursor, const ShineWorldFrame *frame)
{
    const uint8_t *data = cursor->next;
    const uint8_t *end = cursor->end;
    unsigned stride = cursor->stride, eol = cursor->eol;
    int span = 0;
    while (data < end) {
        const uint8_t *start = data;
        if ((size_t)(end - data) > 64)
            SHZ_PREFETCH(data + 64);
        unsigned n, common;
        data = world_scan_strip(data, stride, eol, edge_codes, &n, &common);
        if (common == WORLD_FRONT) {
            if (!span)
                cursor->start = start;
            span += (int)n;
        } else if (!common && !classify_crossings(start, n, stride, frame)) {
            if (span) {
                data = start;
            } else {
                cursor->start = start;
                span = -(int)n;
            }
            break;
        } else if (span) {
            break;
        }
    }
    cursor->next = data;
    return span;
}

// On an edge block, keep complete authored strips intact. With stream == NULL
// run exactly the same visibility and clipping decisions without writing.
static SHINE_WORLD_NOINLINE_COMPACT unsigned
edge_strips(ShineSqStream *stream, const ShineWorldFrame *frame,
            const ShineWorldBlock *b,
            WorldFrustumClass vis, const void *raw_data, ShineCornerMode mode,
            bool plain, const uint32_t *palette, const ShinePvrHeader *hdr,
            ShinePvrHeader *active_hdr, ShineWorldStats *stats)
{
    size_t stride = corner_stride_bytes(mode);
    const uint8_t *data = (const uint8_t *)raw_data;
    unsigned emitted = 0;
    const uint32_t eol = mode >= SHINE_CORNER_COMPACT ?
        SHINE_CORNER_EOL : (SHINE_CORNER_EOL << 16);
    const uint32_t no_ground = mode >= SHINE_CORNER_COMPACT ?
        SHINE_CORNER_NO_GROUND : (SHINE_CORNER_NO_GROUND << 16);
    EdgeCursor cursor = {data, data + stride * b->corner_count, NULL, stride, eol};
    bool need_hdr = stream && !same_pvr_header(active_hdr, hdr);
    bool collect_occ = stream && vis == WORLD_VIS_NEAR &&
                       !(b->corner_mode & SHINE_BLOCK_NO_GROUND) &&
                       is_ground_occluder_hdr(frame, hdr);

    while (cursor.next < cursor.end) {
        int span = edge_span(&cursor, frame);
        if (!span)
            break;
        const uint8_t *start = cursor.start;
        unsigned n = (unsigned)(span < 0 ? -span : span);
        if (SHZ_UNLIKELY(need_hdr)) {
            stream->sq = shine_sq_emit_header(shine_sq_prepare(stream),
                                              hdr->pcw, hdr->isp, hdr->tsp, hdr->tcw);
            *active_hdr = *hdr;
            ++stats->headers_emitted;
            need_hdr = false;
        }
        if (span > 0) {
            if (stream) {
                stream->sq = emit_projected_strip(shine_sq_prepare(stream), frame, mode,
                                                  start, n, plain, palette);
                if (collect_occ && *frame->occluder_count < frame->occluder_capacity)
                    collect_ground(frame, start, n, mode);
            }
            emitted += n;
            continue;
        }
        for (unsigned i = 2; i < n; ++i) {
            const uint8_t *c = start + i * stride;
            const uint8_t *a = c - 2 * stride, *d = c - stride;
            unsigned outside = (edge_code(a) & WORLD_BEHIND) +
                               (edge_code(d) & WORLD_BEHIND) +
                               (edge_code(c) & WORLD_BEHIND);
            unsigned inside = 3 - outside / WORLD_BEHIND;
            if (!inside)
                continue;
            // Emit each uninterrupted front run as one strip. Repeat its
            // first corner on an odd restart to preserve winding parity.
            if (inside == 3) {
                unsigned stop = i + 1;
                while (stop < n && !(edge_code(start + stop * stride) & WORLD_BEHIND))
                    ++stop;
                unsigned first = i - 2;
                emitted += stop - first + (i & 1u);
                if (stream) {
                    uint32_t *sq = shine_sq_prepare(stream);
                    for (unsigned j = first - (i & 1u); j < stop; ++j) {
                        const uint8_t *p = start + (j < first ? first : j) * stride;
                        uint32_t cmd = j + 1 == stop ? SHINE_PVR_EOL : SHINE_PVR_VERTEX;
                        sq = frame->shades && mode < SHINE_CORNER_COMPACT
                                 ? emit_shaded_corner(sq, cmd, frame, p, mode, plain)
                                 : emit_front_corner(sq, cmd, palette, p, mode, plain);
                    }
                    stream->sq = sq;
                    if (collect_occ && *frame->occluder_count < frame->occluder_capacity)
                        collect_ground(frame, start + first * stride, stop - first, mode);
                }
                i = stop - 1;
                continue;
            }
            if (!stream) {
                emitted += inside == 2 ? 4 : 3;
                continue;
            }
            ClipVert v0 = corner(frame, palette, i & 1 ? d : a, mode);
            ClipVert v1 = corner(frame, palette, i & 1 ? a : d, mode);
            ClipVert v2 = corner(frame, palette, c, mode);
            // A cut may replace the final corner. Give every new triangle
            // the flat color of the original strip's provoking vertex.
            if (b->flags & SHINE_WFLAG_FLAT) {
                v0.argb = v1.argb = v2.argb;
                v0.offset = v1.offset = v2.offset;
            }
            ++stats->triangles_clipped;
            uint32_t flags = world_corner_word(c);
            bool occ_now = collect_occ && !(flags & no_ground) &&
                           *frame->occluder_count < frame->occluder_capacity;
            stream->sq = emit_clipped_tri(shine_sq_prepare(stream), frame, &v0, &v1, &v2,
                                          mode != SHINE_CORNER_UV32, plain, occ_now, &emitted);
        }
    }
    return emitted;
}

void *shine_world_scene_draw(ShineWorldScene *scene,
                             const shz_mat4x4_t *view_mtx,
                             const ShineWorldView *view,
                             const uint16_t *cell_ids, unsigned cell_count,
                             ShineWorldList list,
                             void *dest, bool direct_ta,
                             unsigned max_packets,
                             ShineWorldStats *stats)
{
    ShineWorldFrame frame;
    if (!shine_world_frame_prepare(&frame, view_mtx, view))
        return dest;
    return shine_world_scene_draw_prepared(scene, &frame, cell_ids, cell_count, list,
                                           dest, direct_ta, max_packets, stats);
}

bool shine_world_frame_prepare(ShineWorldFrame *frame, const shz_mat4x4_t *view_mtx,
                               const ShineWorldView *view)
{
    if (!frame || !view_mtx || !view || !(view->near_z > 0) ||
        !(view->width > 0 && view->height > 0))
        return false;
    frame->view = *view;
    frame->shades = NULL;
    frame->shade_count = 0;
    build_frame(frame, view_mtx, view, &frame->scaled_mtx);
    shz_xmtrx_load_4x4(&frame->scaled_mtx);
    return true;
}

void shine_world_frame_set_shades(ShineWorldFrame *frame,
                                  const ShineWorldShade *shades, unsigned count)
{
    if (frame) {
        frame->shades = count ? shades : NULL;
        frame->shade_count = shades ? count : 0;
    }
}

void shine_world_frame_collect_occluders(ShineWorldFrame *frame,
                                         ShineOccluder *occluders,
                                         unsigned *count, unsigned capacity,
                                         float exit_y)
{
    if (!frame)
        return;
    frame->occluders = occluders;
    frame->occluder_count = count;
    frame->occluder_capacity = (occluders && count) ? capacity : 0;
    frame->occluder_exit_y = exit_y;
}

void shine_world_frame_set_wall(ShineWorldFrame *frame, ShinePvrWall *wall)
{
    if (!frame)
        return;
    frame->wall = wall;
}

static __attribute__((noinline)) bool
wall_hides_block(const ShinePvrWall *wall, const ShineWorldBlock *b,
                 const ShinePvrHeader *hdr, const ShineWorldView *view)
{
    if (!wall || !isp_depth_greater_or_gequal(hdr->isp))
        return false;
    const ShineProjection unit = {1.0f, 1.0f, view->cx, view->cy};
    return shine_pvr_wall_hides(wall, b->low, b->high, &unit);
}

// Offer two-sided opaque depth-writing 4-corner quads from world_pos[] to expand
// the active screen-space occluder wall.
static SHINE_WORLD_NOINLINE_COMPACT float
offer_block_walls(ShinePvrWall *wall, const ShineWorldView *view,
                  const ShinePvrHeader *hdr, const void *raw_data,
                  unsigned count, ShineCornerMode mode, float wall_z)
{
    if ((hdr->pcw & (SHINE_PCW_LIST_MASK | SHINE_PCW_USER_CLIP)) != 0 ||
        (hdr->isp & SHINE_ISP_ZWRITE_OFF) ||
        !isp_depth_greater_or_gequal(hdr->isp) ||
        (hdr->isp & SHINE_ISP_CULL_DIR_BIT))
        return wall_z;
    size_t stride = corner_stride_bytes(mode);
    const uint8_t *data = (const uint8_t *)raw_data;
    float min_span = view->width * 0.25f + 8.0f;
    unsigned run = 0;
    const ShineScreenPos *p0 = NULL, *p1 = NULL, *p2 = NULL;
    for (unsigned i = 0; i < count; ++i, data += stride) {
        const ShineScreenPos *p3 = point_at(data);
        ++run;
        if (run >= 4 &&
            shz_fabsf(p0->x - p3->x) >= min_span &&
            shz_fabsf(p1->x - p2->x) >= min_span) {
            shine_pvr_wall_offer(wall,
                                 shz_vec3_init(p0->x, p0->y, p0->inv_z),
                                 shz_vec3_init(p1->x, p1->y, p1->inv_z),
                                 shz_vec3_init(p2->x, p2->y, p2->inv_z),
                                 shz_vec3_init(p3->x, p3->y, p3->inv_z),
                                 view->width, view->height);
        }
        if (corner_is_eol(data, mode)) {
            run = 0;
        } else {
            p0 = p1;
            p1 = p2;
            p2 = p3;
        }
    }
    return wall->area > 0.0f ? wall->depth + 1.0f : wall_z;
}

typedef struct {
    ShineSqStream stream;
    const uint8_t *blob;
    const ShinePvrHeader *header;
    const ShineWorldFrame *frame;
    ShinePvrHeader *cur_hdr;
    ShineWorldStats *st;
    unsigned packets_left;
    float wall_z;
    float wall_span_k;
    ShinePvrHeader local_hdr;
} WorldDrawCtx;

// Out-of-line border and wall-occluder path (4 register args).
// Keeps hot-loop pointers in SH-4 GPRs without spilling to the stack.
static __attribute__((noinline)) bool
draw_border_block(WorldDrawCtx *ctx, const ShineWorldBlock *b,
                  WorldFrustumClass vis, bool can_offer)
{
    const ShineWorldFrame *frame = ctx->frame;
    const uint8_t *blob = ctx->blob;
    const ShineWorldPos *pos = (const ShineWorldPos *)(blob + b->pos_offset);
    const void *data = blob + b->corner_offset;
    bool plain = (b->flags & SHINE_WFLAG_PLAIN) != 0;
    ShineCornerMode mode = decode_corner_mode(b);
    const uint32_t *palette = corner_palette(data, b->corner_count, mode);
    const ShinePvrHeader *hdr = ctx->header;
    ShinePvrHeader *cur_hdr = ctx->cur_hdr;
    ShineWorldStats *st = ctx->st;

    unsigned behind = 0;
    st->positions_transformed += b->pos_count;
    if (SHZ_LIKELY(vis != WORLD_VIS_NEAR)) {
        project_positions_fast(pos, b->pos_count, frame->cx, frame->cy);
    } else {
        behind = project_positions_checked(pos, b->pos_count,
                                           frame->cx, frame->cy, frame->near_z);
        if (behind == b->pos_count) {
            ++st->blocks_frustum_culled;
            return true;
        }
    }

    if (vis != WORLD_VIS_INSIDE) {
        bool inside = classify_edges(b->pos_count, &frame->view);
        if (inside && (vis != WORLD_VIS_NEAR || !is_ground_occluder_hdr(frame, hdr)))
            vis = WORLD_VIS_INSIDE;
    }
    unsigned header = !same_pvr_header(cur_hdr, hdr);
    // A triangle crossing the near plane can expand to four vertices.
    // Count the surviving packets only when that bound would reject the block.
    // The block must fit in full so a retry cannot duplicate a partial strip.
    unsigned need = (behind ? 4u : 1u) * b->corner_count + header;
    if (SHZ_UNLIKELY(ctx->packets_left < need)) {
        unsigned exact = vis == WORLD_VIS_INSIDE ? b->corner_count :
            edge_strips(NULL, frame, b, vis, data, mode, plain,
                        palette, hdr, NULL, NULL);
        if (exact && ctx->packets_left < exact + header)
            return false;
    }

    unsigned emitted;
    if (vis == WORLD_VIS_INSIDE) {
        uint32_t *sq = shine_sq_prepare(&ctx->stream);
        if (header) {
            sq = shine_sq_emit_header(sq, hdr->pcw, hdr->isp, hdr->tsp, hdr->tcw);
            *cur_hdr = *hdr;
            ++st->headers_emitted;
        }
        emitted = b->corner_count;
        ctx->stream.sq = emit_projected_strip(sq, frame, mode, data, emitted,
                                              plain, palette);
    } else {
        emitted = edge_strips(&ctx->stream, frame, b, vis, data, mode,
                              plain, palette, hdr, cur_hdr, st);
    }
    if (emitted) {
        ctx->packets_left -= emitted + header;
        st->corners_emitted += emitted;
        ++st->blocks_drawn;
        // A point left behind the near plane keeps inv_z = 0 and fails
        // the wall's range check.
        if (SHZ_UNLIKELY(can_offer && emitted >= 4))
            ctx->wall_z = offer_block_walls(frame->wall, &frame->view, hdr, data,
                                            b->corner_count, mode, ctx->wall_z);
    }
    return true;
}

void *shine_world_scene_draw_prepared(ShineWorldScene *scene, const ShineWorldFrame *frame,
                                      const uint16_t *cell_ids, unsigned cell_count,
                                      ShineWorldList list, void *dest, bool direct_ta,
                                      unsigned max_packets, ShineWorldStats *stats)
{
    return shine_world_scene_draw_ex(scene, frame, cell_ids, cell_count, list,
                                     dest, direct_ta, max_packets, NULL, stats);
}

#if defined(__GNUC__) && !defined(__clang__)
__attribute__((noinline, optimize("no-unswitch-loops")))
#else
__attribute__((noinline))
#endif
void *shine_world_scene_draw_ex(ShineWorldScene *scene, const ShineWorldFrame *frame,
                                const uint16_t *cell_ids, unsigned cell_count,
                                ShineWorldList list, void *dest, bool direct_ta,
                                unsigned max_packets, ShinePvrHeader *active_header,
                                ShineWorldStats *stats)
{
    if (!scene || !frame || !cell_ids || !dest || !scene->frame_stamp ||
        ((uintptr_t)dest & 31u) || (unsigned)list >= SHINE_WORLD_LISTS) {
        if (stats && dest && ((uintptr_t)dest & 31u))
            ++stats->lists_full;
        return dest;
    }

#ifdef __sh__
    if (direct_ta && (uintptr_t)dest - SHINE_SQ_TA_BASE >= 0x800000u) {
        if (stats) ++stats->lists_full;
        return dest;
    }
#endif
    shz_xmtrx_load_4x4(&frame->scaled_mtx);
    static ShineWorldStats stats_sink;
    ShinePvrWall *wall = frame->wall;

    WorldDrawCtx ctx;
    shine_sq_bind(&ctx.stream, dest, direct_ta);
    ctx.blob = scene->blob;
    ctx.frame = frame;
    ctx.local_hdr = (ShinePvrHeader){0};
    ctx.cur_hdr = active_header ? active_header : &ctx.local_hdr;
    ctx.st = stats ? stats : &stats_sink;
    ctx.packets_left = max_packets;
    ctx.wall_z = (wall && wall->area > 0.0f) ? wall->depth + 1.0f : 1e30f;
    ctx.wall_span_k = (wall != NULL && list == SHINE_WLIST_OPAQUE && wall->area >= 0.0f)
        ? frame->wall_span_k
        : -1.0f;

    // Keep the immutable pointers local. Reloading the descriptor after
    // each store can evict the draw context from the direct-mapped operand cache.
    const uint8_t *blob = ctx.blob;
    const ShinePvrHeader *headers = scene->headers;
    const ShineWorldBlock *blocks = scene->blocks;
    const ShineWorldCell *cells = scene->cells;
    const uint16_t *refs = scene->refs;
    unsigned cells_total = scene->cell_count;
    uint16_t *stamps = scene->stamps;
    uint16_t stamp = scene->frame_stamp;
#ifdef __sh__
    bool base_planes = frame->active_planes == WORLD_PLANE_MASK_BASE;
#endif
    for (unsigned ci = 0; ci < cell_count; ++ci) {
        uint16_t cell_id = cell_ids[ci];
        if (cell_id >= cells_total)
            continue;
        const ShineWorldCell *cell = &cells[cell_id];
        unsigned count = cell->count[list];
        if (!count)
            continue;
        const uint16_t *ref = refs + cell->first[list];
        SHZ_PREFETCH(&blocks[ref[0]]);

        for (unsigned ri = 0; ri < count; ++ri) {
            uint16_t bid = ref[ri];
            if (ri + 1 < count)
                SHZ_PREFETCH(&blocks[ref[ri + 1]]);
            if (stamps[bid] == stamp) {
                ++ctx.st->blocks_deduped;
                continue;
            }
            stamps[bid] = stamp;
            ++ctx.st->blocks_tested;

            const ShineWorldBlock *b = &blocks[bid];
            const ShinePvrHeader *hdr = &headers[b->material];
            if (SHZ_UNLIKELY(hdr->pcw == 0))
                continue;

            SHZ_PREFETCH((const uint8_t *)b + 32);
            FrustumHit hit;
#ifdef __sh__
            if (SHZ_LIKELY(base_planes && (b->corner_mode & SHINE_BLOCK_EXTENTS)))
                hit = world_cull_extents(b, frame->abs_planes);
            else
#endif
                hit = test_frustum_aabb(frame, b);
            if (hit.vis == WORLD_VIS_OUTSIDE) {
                ++ctx.st->blocks_frustum_culled;
                continue;
            }
            if (SHZ_UNLIKELY(hit.pz > ctx.wall_z) &&
                wall_hides_block(wall, b, hdr, &frame->view)) {
                ++ctx.st->blocks_frustum_culled;
                continue;
            }

            if (SHZ_UNLIKELY(b->flags & SHINE_WFLAG_HAS_CONE) && cone_backfacing(frame, b)) {
                ++ctx.st->blocks_cone_culled;
                continue;
            }

            const ShineWorldPos *pos = (const ShineWorldPos *)(blob + b->pos_offset);
            SHZ_PREFETCH(pos);
            const void *data = blob + b->corner_offset;
            SHZ_PREFETCH(data);
            ShineCornerMode mode = decode_corner_mode(b);
            bool shaded = frame->shades && mode < SHINE_CORNER_COMPACT;
            ShinePvrHeader lit;
            if (shaded && (b->flags & SHINE_WFLAG_TEXTURED)) {
                lit = *hdr;
                lit.pcw |= SHINE_PCW_OFFSET;
                lit.isp |= SHINE_ISP_OFFSET;
                hdr = &lit;
            }
            const uint32_t *palette = corner_palette(data, b->corner_count, mode);
            if (palette)
                SHZ_PREFETCH(palette);
            bool can_offer = SHZ_UNLIKELY(!(b->corner_mode & SHINE_BLOCK_NO_WALL) &&
                                          ctx.wall_span_k >= 0.0f && b->corner_count >= 4) &&
                ((b->high[0] - b->low[0]) + (b->high[1] - b->low[1]) +
                 (b->high[2] - b->low[2]) >= hit.pz * ctx.wall_span_k);

            // CLX2 clips screen X/Y at tile bounds. Skip per-strip outcode scans
            // on modest front blocks already clear of the near plane.
            bool fast_whole = !can_offer &&
                (hit.vis >= WORLD_VIS_INSIDE ||
                 (hit.vis == WORLD_VIS_FRONT && b->corner_count <= 96u &&
                  hit.min_z >= 2.0f));
            if (SHZ_LIKELY(fast_whole)) {
                ShinePvrHeader *cur_hdr = ctx.cur_hdr;
                unsigned header = !same_pvr_header(cur_hdr, hdr);
                unsigned exact = b->corner_count;
                if (SHZ_UNLIKELY(ctx.packets_left < exact + header)) {
                    stamps[bid] = 0;
                    ++ctx.st->lists_full;
                    return shine_sq_cursor(&ctx.stream);
                }
                bool gather = !(b->corner_mode & SHINE_BLOCK_NO_GROUND) &&
                              hit.vis == WORLD_VIS_FRONT && exact <= 16 && hit.min_z < 48.0f &&
                              is_ground_occluder_hdr(frame, hdr);
                // Direct emission projects once per corner. As position reuse
                // rises, projecting once per point repays the scratch traffic.
                // Ground collection also needs the projected positions.
                bool use_direct = !shaded && !gather && (4u * exact <= 5u * b->pos_count + 4u);
                ctx.packets_left -= exact + header;
                ctx.st->positions_transformed += use_direct ? exact : b->pos_count;
                ctx.st->corners_emitted += exact;
                ++ctx.st->blocks_drawn;
                uint32_t *sq = shine_sq_prepare(&ctx.stream);
                if (header) {
                    sq = shine_sq_emit_header(sq, hdr->pcw, hdr->isp, hdr->tsp, hdr->tcw);
                    *cur_hdr = *hdr;
                    ++ctx.st->headers_emitted;
                }
                bool plain = (b->flags & SHINE_WFLAG_PLAIN) != 0;
                if (use_direct) {
                    ctx.stream.sq = stream_direct_block(sq, pos, mode, data, exact,
                                                        plain, palette, frame->cx, frame->cy,
                                                        b->corner_mode & SHINE_BLOCK_LINEAR);
                } else {
                    project_positions_fast(pos, b->pos_count, frame->cx, frame->cy);
                    ctx.stream.sq = emit_projected_strip(sq, frame, mode, data, exact,
                                                         plain, palette);
                    if (SHZ_UNLIKELY(gather))
                        collect_ground(frame, data, exact, mode);
                }
                continue;
            }

            ctx.header = hdr;
            if (!draw_border_block(&ctx, b, hit.vis, can_offer)) {
                stamps[bid] = 0;
                ++ctx.st->lists_full;
                return shine_sq_cursor(&ctx.stream);
            }
        }
    }

    return shine_sq_cursor(&ctx.stream);
}
