// A hardware sprite saves two vertex packets. Fall back to a polygon
// strip when the material or UVs would lose information in sprite mode.
#include <shine/sprites.h>
#include "draw.h"
#include <shine/pvr/header.h>
#include <shine/pvr/sprite.h>
#include <sh4zam/shz_mem.h>
#include <sh4zam/shz_scalar.h>
#include <sh4zam/shz_xmtrx.h>

// The TA takes just the high half of each UV float in sprite mode.
static inline bool fits_uv(float value)
{
    uint32_t bits;
    __builtin_memcpy(&bits, &value, sizeof(bits));
    return (bits & 0xffffu) == 0;
}

static inline uint32_t pack_uv(float u, float v)
{
    uint32_t x, y;
    __builtin_memcpy(&x, &u, sizeof(x));
    __builtin_memcpy(&y, &v, sizeof(y));
    return (x & 0xffff0000u) | (y >> 16);
}

static inline bool native_eligible(const ShineMaterial *material)
{
    uint32_t pcw = material->header[0];
    return (pcw & SHINE_PCW_TYPE_MASK) == SHINE_PCW_POLY &&
           !(pcw & (SHINE_PCW_SHADOW | SHINE_PCW_OFFSET | SHINE_PCW_USER_CLIP)) &&
           !(material->flags & (SHINE_RECEIVE_SHADOW | SHINE_OFFSET_COLOR)) &&
           material->blend != SHINE_CUTOUT;
}

static inline void make_sprite_header(const ShineMaterial *material, uint32_t out[4])
{
    const uint32_t *h = material->header;
    uint32_t tex = h[0] & SHINE_PCW_TEXTURE;
    out[0] = SHINE_PCW_SPRITE | SHINE_PCW_UV16_BIT |
             (h[0] & SHINE_PCW_LIST_MASK) | tex;
    // Hardware sprites are two-sided, flat-tinted, and use UV16 when textured.
    out[1] = (h[1] & ~(SHINE_ISP_CULL_MASK | SHINE_ISP_GOURAUD |
                       SHINE_ISP_OFFSET | SHINE_ISP_UV16_BIT)) |
             (tex ? SHINE_ISP_UV16_BIT : 0u);
    out[2] = h[2];
    out[3] = h[3];
}

static inline void make_quad_header(const ShineMaterial *material, uint32_t out[4])
{
    // Quad fallback keeps sprites two-sided and emits float UVs (UV32).
    const uint32_t *h = material->header;
    out[0] = h[0] & ~SHINE_PCW_UV16_BIT;
    out[1] = h[1] & ~(SHINE_ISP_CULL_MASK | SHINE_ISP_UV16_BIT);
    out[2] = h[2];
    out[3] = h[3];
}

static inline bool emit_hardware_sprite(Renderer *r, const uint32_t hdr[4],
                                        float x0, float y0, float x1, float y1,
                                        float depth, uint32_t auv, uint32_t buv,
                                        uint32_t cuv, uint32_t argb)
{
    unsigned need_hdr = !header_matches(r, hdr, argb);
    PacketBatch b;
    if (!batch_begin(&b, r, need_hdr + 2u))
        return false;
    if (need_hdr)
        batch_header_state(&b, r, hdr, argb);
    shine_pvr_sprite_head(batch_slot(&b), x0, y0, x1, y1, depth);
    shine_pvr_sprite_tail(batch_slot(&b), y0, x1, y1, depth, auv, buv, cuv);
    batch_end(&b, r);
    ++r->stats.hardware_sprites;
    return true;
}

static inline bool emit_quad_sprite(Renderer *r, const uint32_t quad_hdr[4],
                                    float x0, float y0, float x1, float y1, float depth,
                                    float u0, float v0, float u1, float v1, uint32_t argb)
{
    unsigned need_hdr = !header_matches(r, quad_hdr, 0u);
    PacketBatch b;
    if (!batch_begin(&b, r, need_hdr + 4u))
        return false;
    if (need_hdr)
        batch_header_state(&b, r, quad_hdr, 0u);
    if (quad_hdr[0] & SHINE_PCW_OFFSET) {
        batch_vtx_offset(&b, SHINE_PVR_VERTEX, x0, y0, depth, u0, v0, argb, 0u);
        batch_vtx_offset(&b, SHINE_PVR_VERTEX, x0, y1, depth, u0, v1, argb, 0u);
        batch_vtx_offset(&b, SHINE_PVR_VERTEX, x1, y0, depth, u1, v0, argb, 0u);
        batch_vtx_offset(&b, SHINE_PVR_EOL,    x1, y1, depth, u1, v1, argb, 0u);
    } else {
        batch_vtx(&b, SHINE_PVR_VERTEX, x0, y0, depth, u0, v0, argb);
        batch_vtx(&b, SHINE_PVR_VERTEX, x0, y1, depth, u0, v1, argb);
        batch_vtx(&b, SHINE_PVR_VERTEX, x1, y0, depth, u1, v0, argb);
        batch_vtx(&b, SHINE_PVR_EOL,    x1, y1, depth, u1, v1, argb);
    }
    batch_end(&b, r);
    return true;
}

static void sprites(Renderer *r, const ShineMaterial *material,
                    const ShineSprite *items, size_t count)
{
    if ((material->header[0] & SHINE_PCW_TYPE_MASK) != SHINE_PCW_POLY) {
        ++r->stats.rejected;
        return;
    }
    bool can_native = native_eligible(material);
    bool textured = (material->header[0] & SHINE_PCW_TEXTURE) != 0;
    uint32_t sprite_hdr[4], quad_hdr[4];
    if (can_native)
        make_sprite_header(material, sprite_hdr);
    make_quad_header(material, quad_hdr);

    unsigned drawn = 0;
    for (size_t i = 0; i < count; ++i) {
        const ShineSprite *s = items + i;
        if (i + 2 < count)
            SHZ_PREFETCH(s + 2);
        float x1 = s->x + s->width, y1 = s->y + s->height;
        if (!(s->depth > 0.0f) || !(x1 > s->x) || !(y1 > s->y) ||
            x1 <= 0.0f || y1 <= 0.0f || s->x >= r->view.width || s->y >= r->view.height)
            continue;

        bool use_native = can_native &&
                          (!textured || (fits_uv(s->u0) && fits_uv(s->v0) &&
                                         fits_uv(s->u1) && fits_uv(s->v1)));
        bool ok;
        if (use_native) {
            uint32_t auv = textured ? pack_uv(s->u0, s->v1) : 0;
            uint32_t buv = textured ? pack_uv(s->u0, s->v0) : 0;
            uint32_t cuv = textured ? pack_uv(s->u1, s->v0) : 0;
            ok = emit_hardware_sprite(r, sprite_hdr, s->x, s->y, x1, y1, s->depth,
                                      auv, buv, cuv, s->argb);
        } else {
            ok = emit_quad_sprite(r, quad_hdr, s->x, s->y, x1, y1, s->depth,
                                  s->u0, s->v0, s->u1, s->v1, s->argb);
        }
        if (!ok)
            break;
        ++drawn;
    }
    r->stats.strips += drawn;
    r->stats.vertices += 4 * drawn;
}

void shine_emit_sprite(Renderer *r, const ShineMaterial *material, ShineSprite sprite)
{
    sprites(r, material, &sprite, 1);
}

void shine_emit_sprites(ShinePvr *r, const ShineSprites *batch)
{
    sprites(r, batch->material, batch->items, batch->count);
}

void shine_emit_particles(ShinePvr *r, const ShineParticles *batch)
{
    const ShineMaterial *material = batch->material;
    if ((material->header[0] & SHINE_PCW_TYPE_MASK) != SHINE_PCW_POLY) {
        ++r->stats.rejected;
        return;
    }
    const ShineView *view = &r->view;
    float cx = view->width * 0.5f, cy = view->height * 0.5f;
    float u0 = batch->u0, v0 = batch->v0, u1 = batch->u1, v1 = batch->v1;
    if (u0 == 0 && v0 == 0 && u1 == 0 && v1 == 0)
        u1 = v1 = 1;

    bool textured = (material->header[0] & SHINE_PCW_TEXTURE) != 0;
    bool native = native_eligible(material) &&
                  (!textured || (fits_uv(u0) && fits_uv(v0) && fits_uv(u1) && fits_uv(v1)));
    uint32_t sprite_hdr[4], quad_hdr[4];
    if (native)
        make_sprite_header(material, sprite_hdr);
    else
        make_quad_header(material, quad_hdr);
    uint32_t auv = textured ? pack_uv(u0, v1) : 0;
    uint32_t buv = textured ? pack_uv(u0, v0) : 0;
    uint32_t cuv = textured ? pack_uv(u1, v0) : 0;

    unsigned drawn = 0;
    size_t transformed = 0;
    shz_xmtrx_load_4x4(&view->camera);
    for (size_t i = 0; i < batch->count; ++i) {
        const ShineParticle *p = batch->items + i;
        if (i + 3 < batch->count)
            SHZ_PREFETCH(p + 3);
        shz_vec3_t eye = shz_xmtrx_transform_point3(p->position);
        ++transformed;
        if (eye.z < view->near_z || p->radius <= 0)
            continue;

        // Test the full square before spending a reciprocal on the center.
        float x = eye.x * view->focal_x, y = -eye.y * view->focal_y;
        float rx = p->radius * view->focal_x, ry = p->radius * view->focal_y;
        if (shz_fabsf(x) >= shz_fmaf(cx, eye.z, rx) ||
            shz_fabsf(y) >= shz_fmaf(cy, eye.z, ry))
            continue;
        float depth = shz_invf(eye.z);
        float x0 = shz_fmaf(x - rx, depth, cx), x1 = shz_fmaf(x + rx, depth, cx);
        float y0 = shz_fmaf(y - ry, depth, cy), y1 = shz_fmaf(y + ry, depth, cy);
        if (x1 <= x0 || y1 <= y0)
            continue;
        bool ok;
        if (native) {
            ok = emit_hardware_sprite(r, sprite_hdr, x0, y0, x1, y1, depth,
                                      auv, buv, cuv, p->argb);
        } else {
            ok = emit_quad_sprite(r, quad_hdr, x0, y0, x1, y1, depth,
                                  u0, v0, u1, v1, p->argb);
        }
        if (!ok)
            break;
        ++drawn;
    }
    r->stats.strips += drawn;
    r->stats.vertices += 4 * drawn;
    r->stats.transformed += (unsigned)transformed;
}
