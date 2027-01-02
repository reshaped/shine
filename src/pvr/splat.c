// Project each 3D Gaussian to its 2D screen covariance axes and emit it as one
// parallelogram hardware sprite, sorted far to near across 256 1/z buckets.
#include <shine/splat.h>
#include "draw.h"
#include "../core/finite.h"
#include <math.h>
#include <shine/pvr/sprite.h>
#include <shine/pvr/uv16.h>
#include <sh4zam/shz_mem.h>
#include <sh4zam/shz_scalar.h>
#include <sh4zam/shz_xmtrx.h>
#include <string.h>

enum {
    DEPTH_BUCKETS             = 256,
    BUCKET_END                = 0xffffu,
    MAX_RECORDS               = 0xfffeu,
    SPLAT_CHUNK               = 1024u,
    DEFAULT_PRESORT_THRESHOLD = 4u
};

#define CELL_UV_STEP        (1.0f / SHINE_SPLAT_GRID)
#define DEFAULT_SIGMA_SCALE 2.0f
#define DEFAULT_MAX_RADIUS  180.0f
#define EWA_BLUR_PX2        0.3f

static inline unsigned morton_256(unsigned x, unsigned y)
{
    unsigned at = 0;
    for (unsigned bit = 0; bit < 8; ++bit)
        at |= ((y >> bit) & 1u) << (2u * bit) |
              ((x >> bit) & 1u) << (2u * bit + 1u);
    return at;
}

void shine_splat_make_atlas(uint16_t *twiddled,
                            const uint16_t colors[SHINE_SPLAT_CELLS],
                            float sigma_extent)
{
    if (!twiddled || !colors)
        return;
    const float extent = sigma_extent > 0.0f ? sigma_extent : DEFAULT_SIGMA_SCALE;
    const float extent2 = extent * extent;
    uint8_t kernel[SHINE_SPLAT_CELL_SIDE][SHINE_SPLAT_CELL_SIDE];
    const float edge_exp = expf(-0.5f * extent2);
    const float denom = 1.0f - edge_exp;
    const bool small_extent = denom <= 1e-6f;
    const float norm = small_extent ? 0.0f : (1.0f / denom);

    for (unsigned y = 0; y < SHINE_SPLAT_CELL_SIDE; ++y) {
        for (unsigned x = 0; x < SHINE_SPLAT_CELL_SIDE; ++x) {
            // A 1-texel zeroed border keeps bilinear samples across cell edges
            // at zero alpha.
            if (x == 0 || x + 1 == SHINE_SPLAT_CELL_SIDE ||
                y == 0 || y + 1 == SHINE_SPLAT_CELL_SIDE) {
                kernel[y][x] = 0u;
                continue;
            }
            const float dx = (float)x + 0.5f - 8.0f;
            const float dy = (float)y + 0.5f - 8.0f;
            const float q = (dx * dx + dy * dy) * (1.0f / 49.0f);
            float w = 0.0f;
            if (q < 1.0f) {
                w = small_extent ? (1.0f - q)
                                 : (expf(-0.5f * q * extent2) - edge_exp) * norm;
                if (w < 0.0f)
                    w = 0.0f;
                if (w > 1.0f)
                    w = 1.0f;
            }
            kernel[y][x] = (uint8_t)(w * 255.0f + 0.5f);
        }
    }

    for (unsigned cell = 0; cell < SHINE_SPLAT_CELLS; ++cell) {
        const unsigned cx0 = (cell & 15u) * SHINE_SPLAT_CELL_SIDE;
        const unsigned cy0 = (cell >> 4) * SHINE_SPLAT_CELL_SIDE;
        const uint16_t c = colors[cell];
        const unsigned base_a = (c >> 12) & 15u;
        const uint16_t rgb = c & 0x0fffu;
        for (unsigned y = 0; y < SHINE_SPLAT_CELL_SIDE; ++y) {
            for (unsigned x = 0; x < SHINE_SPLAT_CELL_SIDE; ++x) {
                uint16_t texel = 0u;
                const unsigned k8 = kernel[y][x];
                if (k8 != 0u) {
                    // Ordered 2x2 Bayer dither smooths 4-bit ARGB4444 alpha steps.
                    const unsigned bayer = (((x ^ y) & 1u) << 1) | (y & 1u);
                    unsigned a4 = (base_a * k8 + bayer * 64u + 32u) >> 8;
                    if (a4 > 15u)
                        a4 = 15u;
                    texel = (uint16_t)((a4 << 12) | rgb);
                }
                twiddled[morton_256(cx0 + x, cy0 + y)] = texel;
            }
        }
    }
}

static inline void make_splat_sprite_header(const ShineMaterial *material,
                                            uint32_t out[4])
{
    const uint32_t *h = material->header;
    const uint32_t tex = h[0] & SHINE_PCW_TEXTURE;
    out[0] = SHINE_PCW_SPRITE | SHINE_PCW_UV16_BIT |
             (h[0] & (SHINE_PCW_LIST_MASK | SHINE_PCW_SHADOW)) | tex;
    out[1] = (h[1] & ~(SHINE_ISP_CULL_MASK | SHINE_ISP_GOURAUD |
                       SHINE_ISP_OFFSET | SHINE_ISP_UV16_BIT)) |
             (tex ? SHINE_ISP_UV16_BIT : 0u);
    out[2] = h[2];
    out[3] = h[3];
}

// Emit one parallelogram sprite at constant depth inv_z, in two slots.
SHZ_FORCE_INLINE void emit_splat_quad(PacketBatch *b,
                                      float sx, float sy, float inv_z,
                                      float ax, float ay, float bx, float by,
                                      unsigned cell)
{
    const float u0 = (float)(cell & 15u) * CELL_UV_STEP;
    const float v0 = (float)((cell >> 4) & 15u) * CELL_UV_STEP;
    const float u1 = u0 + CELL_UV_STEP;
    const float v1 = v0 + CELL_UV_STEP;
    const uint32_t auv = shine_uv16_pack(u0, v0);
    const uint32_t buv = shine_uv16_pack(u1, v0);
    const uint32_t cuv = shine_uv16_pack(u1, v1);

    const float c0x = sx - ax - bx, c0y = sy - ay - by;
    const float c1x = sx + ax - bx, c1y = sy + ay - by;
    const float c2x = sx + ax + bx, c2y = sy + ay + by;
    const float c3x = sx - ax + bx, c3y = sy - ay + by;

    uint32_t *head = batch_slot(b);
    uint32_t *tail = batch_slot(b);
#ifdef __sh__
    uint32_t *p = head + 8;
    uint32_t eol = SHINE_PVR_EOL;
    __asm__ volatile(
        "fmov.s %[c2x], @-%[p]\n\t"
        "fmov.s %[dz], @-%[p]\n\t"
        "fmov.s %[c1y], @-%[p]\n\t"
        "fmov.s %[c1x], @-%[p]\n\t"
        "fmov.s %[dz], @-%[p]\n\t"
        "fmov.s %[c0y], @-%[p]\n\t"
        "fmov.s %[c0x], @-%[p]\n\t"
        "mov.l  %[eol], @-%[p]\n\t"
        "pref   @%[p]"
        : [p] "+&r"(p), "=m"(*(uint32_t (*)[8])head)
        : [c0x] "f"(c0x), [c0y] "f"(c0y), [c1x] "f"(c1x), [c1y] "f"(c1y),
          [c2x] "f"(c2x), [dz] "f"(inv_z), [eol] "r"(eol));
    shine_pvr_sprite_tail(tail, c2y, c3x, c3y, inv_z, auv, buv, cuv);
#else
    const ShinePvrSpriteHead sh = {
        SHINE_PVR_EOL, c0x, c0y, inv_z, c1x, c1y, inv_z, c2x
    };
    memcpy(head, &sh, sizeof sh);
    shine_pvr_commit(head);
    shine_pvr_sprite_tail(tail, c2y, c3x, c3y, inv_z, auv, buv, cuv);
#endif
}

void shine_emit_splats(ShinePvr *r, const ShineSplatBatch *batch)
{
    if (!r || !batch || !batch->material || !batch->material->header[0] ||
        (unsigned)batch->material->blend > SHINE_PUNCH_MULTIPLY ||
        (!batch->items && batch->count)) {
        if (r)
            ++r->stats.rejected;
        return;
    }
    if (!batch->count)
        return;

    const bool presort = !batch->disable_presort;
    if (presort && (!batch->scratch || batch->scratch_capacity == 0)) {
        ++r->stats.rejected;
        return;
    }

    size_t limit = batch->count;
    if (presort) {
        if (limit > batch->scratch_capacity)
            limit = batch->scratch_capacity;
        if (limit > MAX_RECORDS)
            limit = MAX_RECORDS;
    }

    shz_mat4x4_t model_view __attribute__((aligned(32)));
    if (batch->transform)
        shz_mat4x4_mult(&model_view, &r->view.camera, batch->transform);
    else
        shz_mat4x4_copy(&model_view, &r->view.camera);
    shz_xmtrx_load_4x4(&model_view);

    const float width = r->view.width;
    const float height = r->view.height;
    const float cx = 0.5f * width;
    const float cy = 0.5f * height;
    const float fx = r->view.focal_x;
    const float fy = r->view.focal_y;
    const float near_z = r->view.near_z > 0.05f ? r->view.near_z : 0.05f;
    const float k = batch->sigma_scale > 0.0f ? batch->sigma_scale : DEFAULT_SIGMA_SCALE;
    const float max_r = batch->max_radius_px > 0.0f ? batch->max_radius_px : DEFAULT_MAX_RADIUS;
    const float early_r = 1.41421356f * max_r;
    const uint8_t tile_cap = batch->max_per_tile;
    const uint8_t ps_thresh =
        batch->presort_threshold ? batch->presort_threshold : DEFAULT_PRESORT_THRESHOLD;
    const bool track_tiles = tile_cap != 0u || (presort && batch->presort_tiles != NULL);
    const float max_grid_w = (float)(SHINE_PVR_TILES_X << SHINE_PVR_TILE_SHIFT);
    const float max_grid_h = (float)(SHINE_PVR_TILES_Y << SHINE_PVR_TILE_SHIFT);
    if (tile_cap && (width > max_grid_w || height > max_grid_h)) {
        ++r->stats.rejected;
        return;
    }

    uint8_t tile_load[SHINE_PVR_TILES_Y][SHINE_PVR_TILES_X];
    int max_tx = 0, max_ty = 0;
    float track_w = 0.0f, track_h = 0.0f;
    if (track_tiles) {
        memset(tile_load, 0, sizeof tile_load);
        track_w = shz_fminf(width, max_grid_w);
        track_h = shz_fminf(height, max_grid_h);
        max_tx = (int)(track_w - 1.0f) >> SHINE_PVR_TILE_SHIFT;
        max_ty = (int)(track_h - 1.0f) >> SHINE_PVR_TILE_SHIFT;
    }

    uint32_t hdr[4];
    make_splat_sprite_header(batch->material, hdr);
    const uint32_t sprite_color = 0xffffffffu;

    size_t drawn = 0;
    float iz_min = 1e30f, iz_max = 0.0f;

    const ShineSplat *s = batch->items;
    for (size_t i = 0; i < limit; ++i, ++s) {
        if (i + 2 < limit) {
            SHZ_PREFETCH(s + 2);
            SHZ_PREFETCH((const char *)(s + 2) + 32);
        }

        const shz_vec4_t pc =
            shz_xmtrx_transform_vec4(shz_vec4_init(s->x, s->y, s->z, 1.0f));
        if (pc.z < near_z)
            continue;

        const float iz = shz_invf_fsrra(pc.z);
        const float fx_iz = fx * iz;
        const float fy_iz = fy * iz;
        const float sx = cx + fx_iz * pc.x;
        const float sy = cy - fy_iz * pc.y;
        if (sx < -early_r || sx > width + early_r ||
            sy < -early_r || sy > height + early_r)
            continue;

        const shz_vec4_t a0 = shz_xmtrx_transform_vec4(
            shz_vec4_init(s->m[0][0], s->m[0][1], s->m[0][2], 0.0f));
        const shz_vec4_t a1 = shz_xmtrx_transform_vec4(
            shz_vec4_init(s->m[1][0], s->m[1][1], s->m[1][2], 0.0f));
        const shz_vec4_t a2 = shz_xmtrx_transform_vec4(
            shz_vec4_init(s->m[2][0], s->m[2][1], s->m[2][2], 0.0f));

        // Project each axis through the screen Jacobian of (cx + fx*x/z, cy - fy*y/z).
        const float px = pc.x * iz;
        const float py = pc.y * iz;
        const float g00 = fx_iz * (a0.x - px * a0.z);
        const float g10 = fy_iz * (py * a0.z - a0.y);
        const float g01 = fx_iz * (a1.x - px * a1.z);
        const float g11 = fy_iz * (py * a1.z - a1.y);
        const float g02 = fx_iz * (a2.x - px * a2.z);
        const float g12 = fy_iz * (py * a2.z - a2.y);

        // Add 0.3 px^2 of EWA low-pass blur to the 2x2 screen covariance.
        const float cov_a = g00 * g00 + g01 * g01 + g02 * g02 + EWA_BLUR_PX2;
        const float cov_b = g00 * g10 + g01 * g11 + g02 * g12;
        const float cov_c = g10 * g10 + g11 * g11 + g12 * g12 + EWA_BLUR_PX2;

        // Avoid subtraction cancellation and intermediate square overflow on the
        // major eigenvector and minor variance before max_radius_px applies.
        const float mid = 0.5f * (cov_a + cov_c);
        const float hd = 0.5f * (cov_a - cov_c);
        const float m = shz_fmaxf(shz_fabsf(hd), shz_fabsf(cov_b));
        float disc = 0.0f;
        float vx = cov_a >= cov_c ? 1.0f : 0.0f;
        float vy = 1.0f - vx;
        if (!(m == 0.0f)) {
            const float nhd = hd / m;
            const float nb = cov_b / m;
            const float nd2 = nhd * nhd + nb * nb;
            const float nd = nd2 * shz_inv_sqrtf_fsrra(nd2);
            disc = m * nd;
            const float rx = nhd >= 0.0f ? nd + nhd : nb;
            const float ry = nhd >= 0.0f ? nb : nd - nhd;
            const float rlen2 = rx * rx + ry * ry;
            if (rlen2 > 1e-10f) {
                const float rinv = shz_inv_sqrtf_fsrra(rlen2);
                vx = rx * rinv;
                vy = ry * rinv;
            }
        }
        const float l1 = mid + disc;

        const float n0 = -vy * g00 + vx * g10;
        const float n1 = -vy * g01 + vx * g11;
        const float n2 = -vy * g02 + vx * g12;
        const float l2 = n0 * n0 + n1 * n1 + n2 * n2 + EWA_BLUR_PX2;

        const float s1 = l1 * shz_inv_sqrtf_fsrra(l1);
        const float s2 = l2 * shz_inv_sqrtf_fsrra(l2);
        float r1, r2;
        if (s1 > 0.0f && k > max_r * shz_invf_fsrra(s1)) {
            // Scale by s2 / s1 before k so huge sigma_scale never overflows prior to the cap.
            r1 = max_r;
            r2 = s2 * (max_r * shz_invf_fsrra(s1));
        } else {
            r1 = k * s1;
            r2 = k * s2;
        }

        const float ax = vx * r1, ay = vy * r1;
        const float bx = -vy * r2, by = vx * r2;
        const float ext_x = shz_fabsf(ax) + shz_fabsf(bx);
        const float ext_y = shz_fabsf(ay) + shz_fabsf(by);
        const float x0 = sx - ext_x, x1 = sx + ext_x;
        const float y0 = sy - ext_y, y1 = sy + ext_y;
        if (!finite_pos_result(iz) || !finite_result(x0) || !finite_result(x1) ||
            !finite_result(y0) || !finite_result(y1) ||
            x1 <= 0.0f || x0 >= width || y1 <= 0.0f || y0 >= height ||
            x1 <= x0 || y1 <= y0)
            continue;

        int tx0 = 0, tx1 = -1, ty0 = 0, ty1 = -1;
        if (track_tiles && x0 < track_w && y0 < track_h) {
            const float cx0 = shz_fminf(shz_fmaxf(0.0f, x0), track_w - 1.0f);
            const float cx1 = shz_fminf(shz_fmaxf(0.0f, x1), track_w - 1.0f);
            const float cy0 = shz_fminf(shz_fmaxf(0.0f, y0), track_h - 1.0f);
            const float cy1 = shz_fminf(shz_fmaxf(0.0f, y1), track_h - 1.0f);
            tx0 = (int)cx0 >> SHINE_PVR_TILE_SHIFT;
            tx1 = (int)cx1 >> SHINE_PVR_TILE_SHIFT;
            ty0 = (int)cy0 >> SHINE_PVR_TILE_SHIFT;
            ty1 = (int)cy1 >> SHINE_PVR_TILE_SHIFT;
            if (tx1 > max_tx) tx1 = max_tx;
            if (ty1 > max_ty) ty1 = max_ty;

            if (tile_cap) {
                bool tile_full = false;
                for (int ty = ty0; ty <= ty1 && !tile_full; ++ty) {
                    for (int tx = tx0; tx <= tx1; ++tx) {
                        if (tile_load[ty][tx] >= tile_cap) {
                            tile_full = true;
                            break;
                        }
                    }
                }
                if (tile_full)
                    continue;
            }
        }

        if (!presort) {
            const unsigned need_hdr = !header_matches(r, hdr, sprite_color);
            PacketBatch sb;
            if (!batch_begin(&sb, r, need_hdr + 2u))
                return;
            if (track_tiles) {
                for (int ty = ty0; ty <= ty1; ++ty) {
                    for (int tx = tx0; tx <= tx1; ++tx) {
                        if (tile_load[ty][tx] < 255u)
                            ++tile_load[ty][tx];
                    }
                }
            }
            if (need_hdr)
                batch_header_state(&sb, r, hdr, sprite_color);
            emit_splat_quad(&sb, sx, sy, iz, ax, ay, bx, by, s->cell & 255u);
            batch_end(&sb, r);
            ++r->stats.transformed;
            ++r->stats.hardware_sprites;
            ++r->stats.strips;
            r->stats.vertices += 4u;
            ++drawn;
            continue;
        }

        if (track_tiles) {
            for (int ty = ty0; ty <= ty1; ++ty) {
                for (int tx = tx0; tx <= tx1; ++tx) {
                    if (tile_load[ty][tx] < 255u)
                        ++tile_load[ty][tx];
                }
            }
        }
        ++r->stats.transformed;

        ShineSplatRecord *rec = &batch->scratch[drawn++];
#ifdef __sh__
        if (((uintptr_t)rec & 0xe000001fu) == 0x80000000u)
            shz_dcache_alloc_line(rec);
#endif
        rec->sx = sx;
        rec->sy = sy;
        rec->inv_z = iz;
        rec->ax = ax;
        rec->ay = ay;
        rec->bx = bx;
        rec->by = by;
        rec->cell = (uint16_t)(s->cell & 255u);
        rec->next = BUCKET_END;
        if (iz < iz_min) iz_min = iz;
        if (iz > iz_max) iz_max = iz;
    }

    if (!presort || !drawn)
        return;

    const unsigned need_hdr = !header_matches(r, hdr, sprite_color);
    if (!renderer_reserve(r, need_hdr + 2u * drawn))
        return;
    if (batch->presort_tiles) {
        for (int ty = 0; ty <= max_ty; ++ty) {
            uint32_t row = 0u;
            for (int tx = 0; tx <= max_tx; ++tx) {
                if (tile_load[ty][tx] >= ps_thresh)
                    row |= 1u << tx;
            }
            batch->presort_tiles->rows[ty] |= row;
        }
    }
    if (need_hdr) {
        PacketBatch hb;
        batch_open_reserved(&hb, r, 1u);
        batch_header_state(&hb, r, hdr, sprite_color);
        batch_end(&hb, r);
    }

    // Bucket-sort [iz_min..iz_max] ascending (smaller 1/z is farther from the eye),
    // ordering within each bucket by ascending 1/z and keeping input order on ties.
    uint16_t heads[DEPTH_BUCKETS];
    memset(heads, 0xff, sizeof heads);

    const float span = iz_max - iz_min;
    const bool fast_span = span > 1e-7f;
    const float bucket_scale =
        fast_span ? ((float)(DEPTH_BUCKETS - 1) * shz_invf_fsrra(span)) : 0.0f;

    for (size_t i = drawn; i-- > 0;) {
        ShineSplatRecord *rec = &batch->scratch[i];
        int b = 0;
        if (fast_span)
            b = (int)((rec->inv_z - iz_min) * bucket_scale);
        else if (span > 0.0f)
            b = (int)(((rec->inv_z - iz_min) / span) * (float)(DEPTH_BUCKETS - 1));
        if (b < 0)
            b = 0;
        else if (b >= DEPTH_BUCKETS)
            b = DEPTH_BUCKETS - 1;
        uint16_t *link = &heads[b];
        while (*link != BUCKET_END && batch->scratch[*link].inv_z < rec->inv_z)
            link = &batch->scratch[*link].next;
        rec->next = *link;
        *link = (uint16_t)i;
    }

    PacketBatch pb;
    size_t left = drawn;
    size_t in_chunk = 0;
    for (int b = 0; b < DEPTH_BUCKETS; ++b) {
        for (uint16_t idx = heads[b]; idx != BUCKET_END;
             idx = batch->scratch[idx].next) {
            if (!in_chunk) {
                in_chunk = left > SPLAT_CHUNK ? SPLAT_CHUNK : left;
                batch_open_reserved(&pb, r, 2u * in_chunk);
            }
            const ShineSplatRecord *rec = &batch->scratch[idx];
            emit_splat_quad(&pb, rec->sx, rec->sy, rec->inv_z,
                            rec->ax, rec->ay, rec->bx, rec->by, rec->cell);
            ++r->stats.hardware_sprites;
            ++r->stats.strips;
            r->stats.vertices += 4u;
            --left;
            if (--in_chunk == 0)
                batch_end(&pb, r);
        }
    }
}
