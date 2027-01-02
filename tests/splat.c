#undef NDEBUG
#include <assert.h>
#include <math.h>
#include <shine.h>
#include <shine/dc_hw.h>
#include <shine/pvr/header.h>
#include <shine/pvr/lit.h>
#include <shine/pvr/sprite.h>
#include <string.h>

enum {
    TSP_SHADE_SHIFT      = 6,
    TSP_SHADE_DECAL      = 2u,
    TSP_DST_SHIFT        = 26,
    TSP_DST_ZERO         = 0u,
    TSP_SRC_SHIFT        = 29,
    TSP_SRC_DST_COLOR    = 2u,
    IRQ_RENDER_END_TSP   = 0x000004u,
    PVR_REGION_BASE      = 0x02cu,
    PVR_HBLANK           = 0x0d4u,
    PVR_VIDEO_START_X    = 0x0ecu,
    PVR_PT_ALPHA_REF     = 0x11cu,
    REGION_ENTRY_BYTES   = 24u,
    REGION_TM_OFFSET     = 16u,
    REGION_PRESORT       = 0x20000000u,
    REGION_LAST_OR_EMPTY = 0x80000000u
};

static unsigned morton_256(unsigned x, unsigned y)
{
    unsigned at = 0;
    for (unsigned bit = 0; bit < 8; ++bit)
        at |= ((y >> bit) & 1u) << (2u * bit) |
              ((x >> bit) & 1u) << (2u * bit + 1u);
    return at;
}

static void test_atlas_and_splats(void)
{
    static uint16_t atlas[SHINE_SPLAT_ATLAS_SIDE * SHINE_SPLAT_ATLAS_SIDE];
    uint16_t palette[SHINE_SPLAT_CELLS];
    for (unsigned i = 0; i < SHINE_SPLAT_CELLS; ++i)
        palette[i] = (uint16_t)(0xf000u | ((i & 15u) << 8) | ((i >> 4) << 4) | 0x0au);
    shine_splat_make_atlas(atlas, palette, 2.0f);

    // Every cell must have a fully zeroed 1-texel border and peak alpha inside.
    for (unsigned cell = 0; cell < SHINE_SPLAT_CELLS; ++cell) {
        unsigned x0 = (cell & 15u) * 16u, y0 = (cell >> 4) * 16u;
        for (unsigned i = 0; i < 16u; ++i) {
            assert(atlas[morton_256(x0 + i, y0)] == 0u);
            assert(atlas[morton_256(x0 + i, y0 + 15u)] == 0u);
            assert(atlas[morton_256(x0, y0 + i)] == 0u);
            assert(atlas[morton_256(x0 + 15u, y0 + i)] == 0u);
        }
        assert((atlas[morton_256(x0 + 8u, y0 + 8u)] >> 12) >= 13u);
    }

    // Small positive extent must use the limiting falloff without NaN.
    palette[0] = 0xffffu;
    shine_splat_make_atlas(atlas, palette, 1e-5f);
    assert((atlas[morton_256(8u, 8u)] >> 12) >= 14u);
    assert((atlas[morton_256(8u, 7u)] >> 12) == 15u);
    assert(atlas[morton_256(0u, 0u)] == 0u);

    // 2x2 Bayer dither at symmetric center texels (7..8, 7..8) must form a
    // diagonal checkerboard rather than vertical stripes or a flat block.
    palette[0] = 0x1fffu;
    shine_splat_make_atlas(atlas, palette, 12.0f);
    unsigned a00 = atlas[morton_256(7u, 7u)] >> 12;
    unsigned a10 = atlas[morton_256(8u, 7u)] >> 12;
    unsigned a01 = atlas[morton_256(7u, 8u)] >> 12;
    unsigned a11 = atlas[morton_256(8u, 8u)] >> 12;
    assert(a00 == 0u && a11 == 0u && a10 == 1u && a01 == 1u);

    ShineTexture tex = {
        .vram = (void *)(uintptr_t)0x00700000u,
        .format = SHINE_ARGB4444,
        .width = 256,
        .height = 256,
        .levels = 1
    };
    ShineMaterial mat =
        shine_material(&tex, SHINE_ALPHA, SHINE_UNLIT | SHINE_NO_DEPTH_WRITE);
    assert(mat.header[0] != 0);

    // All four project to the center tile, so max_per_tile = 3 drops the fourth.
    alignas(32) ShineSplat splats[4] = {
        {.x = 0.0f, .y = 0.0f, .z = 4.0f, .cell = 10,
         .m = {{0.4f, 0, 0, 0}, {0, 0.1f, 0, 0}, {0, 0, 0.1f, 0}}},
        {.x = 0.0f, .y = 0.0f, .z = 12.0f, .cell = 20,
         .m = {{0.3f, 0, 0, 0}, {0, 0.3f, 0, 0}, {0, 0, 0.3f, 0}}},
        {.x = 0.0f, .y = 0.0f, .z = 8.0f, .cell = 30,
         .m = {{0.2f, 0.2f, 0, 0}, {-0.1f, 0.1f, 0, 0}, {0, 0, 0.1f, 0}}},
        {.x = 0.0f, .y = 0.0f, .z = 6.0f, .cell = 40,
         .m = {{0.1f, 0, 0, 0}, {0, 0.1f, 0, 0}, {0, 0, 0.1f, 0}}},
    };
    alignas(32) ShineSplatRecord scratch[4];
    ShinePvrTiles presort_tiles = {0};

    static alignas(32) uint32_t out_buf[64 * 8];
    static ShineWriter writer;
    writer = shine_writer_ram(out_buf, 64);

    ShineView view = shine_view(shz_vec3_init(0, 0, 0),
                                shz_vec3_init(0, 0, 1), 60.0f, 832.0f, 480.0f);
    ShinePvr pvr;
    assert(shine_pvr_begin(&pvr, &view, &writer));

    ShineSplatBatch batch = {
        .material = &mat,
        .items = splats,
        .count = 4,
        .scratch = scratch,
        .scratch_capacity = 4,
        .sigma_scale = 2.0f,
        .max_radius_px = 160.0f,
        .max_per_tile = 3,
        .presort_threshold = 2,
        .presort_tiles = &presort_tiles
    };
    shine_emit_splats(&pvr, &batch);

    // One shared header and two packets per surviving splat make 7 slots.
    assert(pvr.stats.headers == 1u);
    assert(pvr.stats.hardware_sprites == 3u);
    assert(pvr.stats.strips == 3u);
    assert(pvr.stats.vertices == 12u);
    assert((uint32_t *)writer.dest - out_buf == 7 * 8);
    assert((out_buf[0] & SHINE_PCW_TYPE_MASK) == SHINE_PCW_SPRITE);

    // Sprite az holds 1/z, so far-to-near order is ascending (1/12 < 1/8 < 1/4).
    ShinePvrSpriteHead s0, s1, s2;
    ShinePvrSpriteTail s2_tail;
    memcpy(&s0, out_buf + 8, sizeof s0);
    memcpy(&s1, out_buf + 24, sizeof s1);
    memcpy(&s2, out_buf + 40, sizeof s2);
    memcpy(&s2_tail, out_buf + 48, sizeof s2_tail);
    assert(s0.az < s1.az && s1.az < s2.az);
    // Near splat (s2) is stretched >3x wider horizontally along AB than vertically along BC.
    const float abx = s2.bx - s2.ax, aby = s2.by - s2.ay;
    const float bcx = s2.cx - s2.bx, bcy = s2_tail.cy - s2.by;
    assert(abx * abx + aby * aby > 9.0f * (bcx * bcx + bcy * bcy));
    assert(fabsf(abx) > 3.0f * fabsf(aby));
    // Center tile (832/2 = 416 -> tile 13, 480/2 = 240 -> tile 7) stamped for presort.
    assert(presort_tiles.rows[7] & (1u << 13));

    // Rectangle-wide max_per_tile: a wide splat centered in neighbor tile 14
    // must be dropped when its footprint overlaps already-full tile 13, with
    // ample writer capacity so writer exhaustion cannot mask a cap bug.
    alignas(32) ShineSplat neighbor_splats[2] = {
        {.x = 0.0f, .y = 0.0f, .z = 4.0f, .cell = 1,
         .m = {{0.05f, 0, 0, 0}, {0, 0.05f, 0, 0}, {0, 0, 0.05f, 0}}},
        {.x = 0.5f, .y = 0.0f, .z = 4.0f, .cell = 2,
         .m = {{0.5f, 0, 0, 0}, {0, 0.05f, 0, 0}, {0, 0, 0.05f, 0}}},
    };
    ShinePvrTiles untouched_tiles = {0};
    writer = shine_writer_ram(out_buf, 16);
    assert(shine_pvr_begin(&pvr, &view, &writer));
    ShineSplatBatch unsorted_batch = {
        .material = &mat,
        .items = neighbor_splats,
        .count = 2,
        .sigma_scale = 2.0f,
        .max_radius_px = 160.0f,
        .max_per_tile = 1,
        .presort_threshold = 1,
        .disable_presort = true,
        .presort_tiles = &untouched_tiles
    };
    shine_emit_splats(&pvr, &unsorted_batch);
    assert(pvr.stats.hardware_sprites == 1u && pvr.stats.rejected == 0u);
    assert(untouched_tiles.rows[7] == 0u);

    // Oversized axes must be skipped without NaN even with tile cap disabled.
    alignas(32) ShineSplat huge_splat = {
        .x = 0.0f, .y = 0.0f, .z = 4.0f, .cell = 3,
        .m = {{1e20f, 0, 0, 0}, {0, 1e20f, 0, 0}, {0, 0, 0.1f, 0}}
    };
    writer = shine_writer_ram(out_buf, 16);
    assert(shine_pvr_begin(&pvr, &view, &writer));
    ShineSplatBatch huge_batch = {
        .material = &mat,
        .items = &huge_splat,
        .count = 1,
        .disable_presort = true
    };
    shine_emit_splats(&pvr, &huge_batch);
    assert(pvr.stats.hardware_sprites == 0u && pvr.stats.rejected == 0u);

    // Sub-1e-7 reciprocal depth span must still presort far-before-near.
    alignas(32) ShineSplat far_splats[2] = {
        {.x = 0.0f, .y = 0.0f, .z = 8388608.0f, .cell = 4,
         .m = {{8388608.0f, 0, 0, 0}, {0, 8388608.0f, 0, 0}, {0, 0, 1.0f, 0}}},
        {.x = 0.0f, .y = 0.0f, .z = 16777216.0f, .cell = 5,
         .m = {{16777216.0f, 0, 0, 0}, {0, 16777216.0f, 0, 0}, {0, 0, 1.0f, 0}}},
    };
    writer = shine_writer_ram(out_buf, 16);
    assert(shine_pvr_begin(&pvr, &view, &writer));
    ShineSplatBatch far_batch = {
        .material = &mat,
        .items = far_splats,
        .count = 2,
        .scratch = scratch,
        .scratch_capacity = 4
    };
    shine_emit_splats(&pvr, &far_batch);
    assert(pvr.stats.hardware_sprites == 2u);
    memcpy(&s0, out_buf + 8, sizeof s0);
    memcpy(&s1, out_buf + 24, sizeof s1);
    assert(s0.az < s1.az);

    // 257 distinct depths submitted near-to-far must still emit strictly far-to-near
    // even when multiple distinct depths share one of the 256 buckets.
    static alignas(32) ShineSplat many_splats[257];
    static alignas(32) ShineSplatRecord many_scratch[257];
    static alignas(32) uint32_t many_out[600 * 8];
    for (unsigned i = 0; i < 257u; ++i) {
        many_splats[i] = (ShineSplat){
            .x = 0.0f, .y = 0.0f, .z = 2.0f + 0.05f * (float)i, .cell = (uint16_t)(i & 255u),
            .m = {{0.1f, 0, 0, 0}, {0, 0.1f, 0, 0}, {0, 0, 0.1f, 0}}
        };
    }
    writer = shine_writer_ram(many_out, 600);
    assert(shine_pvr_begin(&pvr, &view, &writer));
    ShineSplatBatch many_batch = {
        .material = &mat,
        .items = many_splats,
        .count = 257,
        .scratch = many_scratch,
        .scratch_capacity = 257
    };
    shine_emit_splats(&pvr, &many_batch);
    assert(pvr.stats.hardware_sprites == 257u);
    for (unsigned i = 1; i < 257u; ++i) {
        ShinePvrSpriteHead prev_h, cur_h;
        memcpy(&prev_h, many_out + 8 + (i - 1u) * 16u, sizeof prev_h);
        memcpy(&cur_h, many_out + 8 + i * 16u, sizeof cur_h);
        assert(prev_h.az < cur_h.az);
    }

    // Exclusion volumes still emit when receivers lie outside the volume's tile bounds.
    ShinePvrTiles excl_receivers = {0};
    excl_receivers.rows[0] = 1u;
    ShineShadowPoint esp[3] = {{325, 325, 0.5f}, {345, 325, 0.5f}, {325, 345, 0.5f}};
    uint16_t esi[3] = {0, 1, 2};
    ShineShadow excl = {esp, esi, 1, &excl_receivers};
    writer = shine_writer_ram(out_buf, 64);
    assert(shine_pvr_begin(&pvr, &view, &writer));
    shine_emit_exclusion_shadow(&pvr, &excl);
    assert(pvr.stats.headers == 1u && pvr.stats.strips == 1u);
}

static void test_materials_and_env(void)
{
    ShineTexture bump = {
        .vram = (void *)(uintptr_t)0x00720000u,
        .format = SHINE_BUMP,
        .width = 64,
        .height = 64,
        .levels = 1
    };
    ShineMaterial bump_op =
        shine_material(&bump, SHINE_OPAQUE, SHINE_UNLIT | SHINE_DECAL);
    assert(bump_op.header[0] & SHINE_PCW_OFFSET);
    assert(((bump_op.header[2] >> TSP_SHADE_SHIFT) & 3u) == TSP_SHADE_DECAL);

    ShineTexture albedo = {
        .vram = (void *)(uintptr_t)0x00740000u,
        .format = SHINE_RGB565,
        .width = 64,
        .height = 64,
        .levels = 1
    };
    ShineMaterial punch_mul = shine_material(
        &albedo, SHINE_PUNCH_MULTIPLY, SHINE_UNLIT | SHINE_FOG);
    assert(((punch_mul.header[0] >> SHINE_PCW_LIST_SHIFT) & 7u) == 4u);
    assert((punch_mul.header[1] >> SHINE_ISP_DEPTH_SHIFT) == SHINE_ISP_DEPTH_GEQ);
    assert((punch_mul.header[2] >> TSP_SRC_SHIFT) == TSP_SRC_DST_COLOR);
    assert(((punch_mul.header[2] >> TSP_DST_SHIFT) & 7u) == TSP_DST_ZERO);

    ShineMaterial accum = shine_material(
        &albedo, SHINE_ALPHA, SHINE_SRC_ACCUM | SHINE_DST_ACCUM);
    assert((accum.header[2] & (3u << 24)) == (3u << 24));

    // Main-RAM addresses like 0x8c000020 must not mask into VRAM offsets.
    ShineTexture main_ram_tex = albedo;
    main_ram_tex.vram = (void *)(uintptr_t)0x8c000020u;
    assert(shine_material(&main_ram_tex, SHINE_OPAQUE, 0).header[0] == 0u);

    alignas(32) uint32_t pkts[16 * 8];
    memset(pkts, 0xff, sizeof pkts);
    const float expected_colors[8] = {
        0.9f, 0.4f, 0.7f, 0.2f,
        0.8f, 0.6f, 0.3f, 0.5f
    };
    uint32_t *sq = shine_sq_emit_intensity_offset_header(
        pkts, accum.header[0] & ~SHINE_PCW_GOURAUD, accum.header[1],
        accum.header[2], accum.header[3],
        expected_colors[0], expected_colors[1], expected_colors[2], expected_colors[3],
        expected_colors[4], expected_colors[5], expected_colors[6], expected_colors[7]);
    assert(sq == pkts + 2 * 8);
    assert(pkts[0] & SHINE_PCW_OFFSET);
    for (unsigned i = 4; i < 8; ++i)
        assert(pkts[i] == 0u);
    for (unsigned i = 0; i < 8; ++i) {
        float got;
        memcpy(&got, &pkts[8 + i], sizeof got);
        assert(got == expected_colors[i]);
    }

    ShineGlossPoint pts[3] = {
        {.z = 5, .x = 100, .y = 200, .ooz = 0.2f, .inten = 0.5f, .spec = 0.8f, .nx = 0.0f, .ny = 0.0f},
        {.z = 5, .x = 100, .y = 100, .ooz = 0.2f, .inten = 0.2f, .spec = 0.0f, .nx = 0.5f, .ny = -0.5f},
        {.z = 5, .x = 200, .y = 200, .ooz = 0.2f, .inten = -0.3f, .spec = -0.1f, .nx = -0.5f, .ny = 0.5f},
    };
    const uint8_t u8_strip[4] = {3, 0, 2, 1};
    sq = shine_sq_emit_env_u8_strips(sq, pts, u8_strip, sizeof u8_strip, 0.25f, 1.0f);
    assert(sq == pkts + 5 * 8);
    float u0, v0;
    memcpy(&u0, &pkts[2 * 8 + 4], 4);
    memcpy(&v0, &pkts[2 * 8 + 5], 4);
    assert(fabsf(u0 - 0.5f) < 1e-5f && fabsf(v0 - 0.5f) < 1e-5f);
}

static uint32_t observed_rtt_regions;

static void inspect_rtt_regions_while_busy(void *arg)
{
    (void)arg;
    if (shine_hw_stats()->ta_busy) {
        shine_hw_host_fire_irq(0x00280780u, 0u);
        return;
    }
    if (!shine_hw_stats()->core_busy)
        return;
    uint32_t first = shine_hw_host_read_pvr(PVR_REGION_BASE) + REGION_ENTRY_BYTES;
    uint32_t count = 0;
    for (uint32_t i = 0; i < 400u; ++i) {
        uint32_t ctl = shine_hw_host_read_vram32(first + i * REGION_ENTRY_BYTES);
        ++count;
        if (ctl & REGION_LAST_OR_EMPTY)
            break;
    }
    observed_rtt_regions = count;
    shine_hw_host_fire_irq(IRQ_RENDER_END_TSP, 0u);
}

static void test_widescreen_tilecut_presort_and_trans_shadows(void)
{
    shine_hw_host_reset_mock();
    ShineHwConfig cfg = shine_hw_default_config();
    cfg.video = SHINE_HW_VIDEO_VGA;
    cfg.cable = SHINE_HW_CABLE_VGA;
    cfg.width = 832;
    cfg.height = 480;
    assert(shine_hw_init(&cfg));

    // PVR_PT_ALPHA_REF starts at 128.
    assert(shine_hw_host_read_pvr(PVR_PT_ALPHA_REF) == 0x80u);
    shine_hw_set_alpha_ref(96u);
    assert(shine_hw_host_read_pvr(PVR_PT_ALPHA_REF) == 96u);

    // A 128x128 render-to-texture pass on 832x480 cuts the Region Array from
    // 26x15 tiles to 4x4 during the render.
    uint32_t rtt = shine_hw_vram_alloc(128u * 130u * 2u);
    assert(rtt != UINT32_MAX);
    shine_hw_host_set_auto_progress(false);
    shine_hw_set_wait_callback(inspect_rtt_regions_while_busy, NULL);
    observed_rtt_regions = 0;

    ShineView view = shine_view(shz_vec3_init(0, 0, 0),
                                shz_vec3_init(0, 0, 1), 60.0f, 128.0f, 128.0f);
    shine_hw_begin_scene();
    assert(shine_begin(&view, shine_hw_output()));
    assert(shine_end());
    assert(shine_hw_render_to_texture(rtt, 128u, 128u, SHINE_HW_TEX_RGB565, false));
    assert(observed_rtt_regions == 16u);

    // Skip the 24-byte dummy region entry; all 26x15 display tiles are restored.
    uint32_t first_reg = shine_hw_host_read_pvr(PVR_REGION_BASE) + REGION_ENTRY_BYTES;
    uint32_t full_count = 0;
    for (uint32_t i = 0; i < 400u; ++i) {
        uint32_t ctl = shine_hw_host_read_vram32(first_reg + i * REGION_ENTRY_BYTES);
        ++full_count;
        if (ctl & REGION_LAST_OR_EMPTY)
            break;
    }
    assert(full_count == 26u * 15u);

    shine_hw_set_wait_callback(NULL, NULL);
    shine_hw_host_set_auto_progress(true);

    uint32_t tm_rows[15] = {0};
    uint32_t ps_rows[15] = {0};
    tm_rows[10] = (1u << 25); // rightmost column 25 of 832x480
    ps_rows[3] = (1u << 24);

    ShineShadowPoint sp[3] = {{10, 10, 0.5f}, {40, 10, 0.5f}, {10, 40, 0.5f}};
    uint16_t si[3] = {0, 1, 2};
    ShineShadow vol = {sp, si, 1, NULL};

    ShineView wide_view = shine_view(shz_vec3_init(0, 0, 0),
                                     shz_vec3_init(0, 0, 1), 60.0f, 832.0f, 480.0f);
    shine_hw_begin_scene();
    shine_hw_set_trans_mod_tiles(tm_rows);
    shine_hw_set_presort_tiles(ps_rows);
    assert(shine_begin(&wide_view, shine_hw_output()));
    assert(shine_draw_exclusion_shadow(&vol));
    assert(shine_draw_trans_shadow(&vol));
    assert(shine_end());
    shine_hw_end_scene();
    assert(shine_hw_stats()->skipped_tm_tiles == 390u - 1u);
    assert(shine_hw_stats()->list_bytes[SHINE_HW_LIST_TRANS_MOD] == 96u);
    shine_hw_flip(NULL, NULL, NULL);

    uint32_t active_reg = shine_hw_host_read_pvr(PVR_REGION_BASE) + REGION_ENTRY_BYTES;
    uint32_t t0_tm = shine_hw_host_read_vram32(active_reg + 0u * REGION_ENTRY_BYTES + REGION_TM_OFFSET);
    uint32_t t25_tm = shine_hw_host_read_vram32(active_reg + (10u * 26u + 25u) * REGION_ENTRY_BYTES + REGION_TM_OFFSET);
    assert(t0_tm == REGION_LAST_OR_EMPTY);
    assert((t25_tm & REGION_LAST_OR_EMPTY) == 0u);
    uint32_t t0_ctl = shine_hw_host_read_vram32(active_reg + 0u * REGION_ENTRY_BYTES);
    uint32_t t24_ctl = shine_hw_host_read_vram32(active_reg + (3u * 26u + 24u) * REGION_ENTRY_BYTES);
    assert((t0_ctl & REGION_PRESORT) == 0u);
    assert((t24_ctl & REGION_PRESORT) == REGION_PRESORT);

    // Buffered TRANS_MOD on 832x480 with > 300 active tiles must count against 390 total tiles.
    static alignas(32) uint32_t list_mem[256];
    const uint32_t list_caps[SHINE_HW_LIST_COUNT] = {256, 128, 128, 128, 128};
    assert(shine_hw_set_list_buffers(list_mem, sizeof list_mem, list_caps));
    uint32_t tm_dense[15];
    for (int y = 0; y < 14; ++y)
        tm_dense[y] = (1u << 25) - 1u; // 14 * 25 = 350 active tiles (> 300)
    tm_dense[14] = 0u;
    shine_hw_begin_scene();
    shine_hw_set_trans_mod_tiles(tm_dense);
    uint32_t *tm_cur = shine_hw_list_cursor(SHINE_HW_LIST_TRANS_MOD);
    assert(tm_cur != NULL);
    memset(tm_cur, 0, 96u);
    tm_cur[0] = 0x83000000u;
    shine_hw_list_commit(SHINE_HW_LIST_TRANS_MOD, tm_cur + 24u);
    shine_hw_end_scene();
    assert(shine_hw_stats()->skipped_tm_tiles == 390u - 350u);
    shine_hw_flip(NULL, NULL, NULL);
    const uint32_t zero_caps[SHINE_HW_LIST_COUNT] = {0};
    assert(shine_hw_set_list_buffers(list_mem, 0u, zero_caps));

    // 704x480 spans 22x15 = 330 tiles, with active video on clocks 136..840.
    cfg.width = 704;
    assert(shine_hw_reconfigure(&cfg));
    assert((shine_hw_host_read_pvr(PVR_HBLANK) >> 16) == 136u);
    assert((shine_hw_host_read_pvr(PVR_HBLANK) & 0x7ffu) == 840u);
    assert((shine_hw_host_read_pvr(PVR_VIDEO_START_X) & 0x3ffu) == 136u);
    uint32_t tm_704[15] = {0};
    tm_704[4] = (1u << 21); // rightmost column 21 of 704x480
    ShineView view_704 = shine_view(shz_vec3_init(0, 0, 0),
                                    shz_vec3_init(0, 0, 1), 60.0f, 704.0f, 480.0f);
    shine_hw_begin_scene();
    shine_hw_set_trans_mod_tiles(tm_704);
    assert(shine_begin(&view_704, shine_hw_output()));
    assert(shine_draw_trans_shadow(&vol));
    assert(shine_end());
    shine_hw_end_scene();
    assert(shine_hw_stats()->skipped_tm_tiles == 330u - 1u);
    shine_hw_flip(NULL, NULL, NULL);

    // Off-screen receiver bit (31, 17) outside 704x480 must not emit an exclusion shadow.
    ShinePvrTiles offscreen_rx = {0};
    offscreen_rx.rows[17] = 1u << 31;
    ShineShadow excl_off = {.points = vol.points, .indices = vol.indices, .triangle_count = 1,
                            .receivers = &offscreen_rx};
    shine_hw_begin_scene();
    assert(shine_begin(&view_704, shine_hw_output()));
    assert(shine_draw_exclusion_shadow(&excl_off));
    assert(shine_end());
    assert(shine_stats()->strips == 0u);
    shine_hw_end_scene();
    shine_hw_flip(NULL, NULL, NULL);

    // Large finite covariance axes whose square exceeds FLT_MAX still cap to max_radius_px,
    // and equal-depth splats preserve input order.
    ShineTexture tex = {.vram = (void *)(uintptr_t)0x700000u, .format = SHINE_ARGB4444,
                        .width = 256, .height = 256, .levels = 1};
    ShineMaterial mat = shine_material(&tex, SHINE_ALPHA, SHINE_UNLIT | SHINE_NO_DEPTH_WRITE);
    alignas(32) ShineSplat edge_splats[3] = {
        {.x = 0, .y = 0, .z = 4.0f, .cell = 1,
         .m = {{1e8f, 0, 0, 0}, {0, 5e7f, 0, 0}, {0, 0, 1.0f, 0}}},
        {.x = 0, .y = 0, .z = 4.0f, .cell = 2,
         .m = {{0.1f, 0, 0, 0}, {0, 0.1f, 0, 0}, {0, 0, 0.1f, 0}}},
        {.x = 0, .y = 0, .z = 4.0f, .cell = 3,
         .m = {{0.1f, 0, 0, 0}, {0, 0.1f, 0, 0}, {0, 0, 0.1f, 0}}},
    };
    alignas(32) ShineSplatRecord rec_scratch[3];
    alignas(32) uint32_t out_words[64];
    ShineWriter ram = shine_writer_ram(out_words, 16);
    ShinePvr pvr;
    assert(shine_pvr_begin(&pvr, &view_704, &ram));
    ShineSplatBatch edge_batch = {.material = &mat, .items = edge_splats, .count = 3,
                                  .scratch = rec_scratch, .scratch_capacity = 3,
                                  .max_radius_px = 120.0f};
    shine_emit_splats(&pvr, &edge_batch);
    assert(pvr.stats.hardware_sprites == 3u && pvr.stats.strips == 3u && pvr.stats.vertices == 12u);
    ShinePvrSpriteHead h0, h1, h2;
    ShinePvrSpriteTail t0, t1, t2;
    memcpy(&h0, out_words + 8, sizeof h0);
    memcpy(&t0, out_words + 16, sizeof t0);
    memcpy(&h1, out_words + 24, sizeof h1);
    memcpy(&t1, out_words + 32, sizeof t1);
    memcpy(&h2, out_words + 40, sizeof h2);
    memcpy(&t2, out_words + 48, sizeof t2);
    assert(fabsf((h0.bx - h0.ax) - 240.0f) < 1.0f);
    assert(t0.auv < t1.auv && t1.auv < t2.auv);

    shine_hw_shutdown();
}

int main(void)
{
    test_atlas_and_splats();
    test_materials_and_env();
    test_widescreen_tilecut_presort_and_trans_shadows();
    return 0;
}
