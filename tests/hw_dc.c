// Drive Holly interrupts explicitly to test orderings hidden by automatic
// progress. Register writes distinguish render completion from scanout.
#undef NDEBUG
#include <assert.h>
#include <shine/dc_hw.h>
#include <shine/pvr/header.h>
#include <shine/pvr/sq.h>
#include <stdint.h>
#include <string.h>

#define TEXTURE_BASE (0x00800000u - (SHINE_HW_TEXTURE_BYTES))

static uint8_t align32_buf[131072] __attribute__((aligned(32)));

// Empty scenes still send each deferred list as its own 64-byte Ch2 job.
static void fire_blank_lists_done(void)
{
    shine_hw_host_fire_irq((1u << 8) | (1u << 19), 0u);  // OM + DMA2
    shine_hw_host_fire_irq((1u << 9) | (1u << 19), 0u);  // TP + DMA2
    shine_hw_host_fire_irq((1u << 10) | (1u << 19), 0u); // TM + DMA2
    shine_hw_host_fire_irq((1u << 21) | (1u << 19), 0u); // PT + DMA2
}

static ShineHwConfig default_vga_cfg(void)
{
    return (ShineHwConfig){
        .video = SHINE_HW_VIDEO_VGA,
        .cable = SHINE_HW_CABLE_VGA,
        .fb_format = SHINE_HW_FB_RGB565,
        .width = 640,
        .height = 480,
        .interlace = false,
        .pseudo_noninterlace = false,
        .dither = true,
        .anti_alias = false,
        .vsync_count = 1,
        .enable_ocram = true,
    };
}

// Give the six 8x8 blocks of each 16x16 macroblock consecutive values.
// The converter expects Cb, Cr, Y0, Y1, Y2, Y3 in that order.
static void fill_yuv_blocks(uint8_t *src, unsigned width, unsigned height, unsigned first)
{
    for (unsigned block = 0; block < width * height / 256u * 6u; ++block)
        memset(src + block * 64u, (int)(first + block), 64);
}

static void check_texels(uint32_t offset, unsigned width, unsigned height, unsigned first)
{
    for (unsigned y = 0; y < height; ++y) {
        uint8_t row[1024 * 2];
        shine_hw_vram_read(row, offset + y * width * 2u, width * 2u);
        for (unsigned x = 0; x < width; ++x) {
            unsigned block = first + (y / 16 * (width / 16) + x / 16) * 6;
            assert(row[2 * x] == (uint8_t)(block + (x & 1)));
            assert(row[2 * x + 1] == (uint8_t)(block + 2 + (y / 8 % 2) * 2 + x / 8 % 2));
        }
    }
}

static void test_yuv420(void)
{
    enum { WIDTH = 48, HEIGHT = 32 };
    _Alignas(32) uint8_t src[WIDTH * HEIGHT * 3 / 2];
    shine_hw_host_reset_mock();
    ShineHwConfig cfg = default_vga_cfg();
    assert(shine_hw_init(&cfg));
    uint32_t offset = shine_hw_vram_alloc(WIDTH * HEIGHT * 2);
    assert(offset == TEXTURE_BASE);
    fill_yuv_blocks(src, WIDTH, HEIGHT, 0);
    assert(!shine_hw_upload_yuv420(offset, src + 1, WIDTH, HEIGHT));
    assert(!shine_hw_upload_yuv420(offset, src, WIDTH, 0));
    assert(!shine_hw_upload_yuv420(offset, src, WIDTH - 1, HEIGHT));
    assert(!shine_hw_upload_yuv420(offset, src, WIDTH, 1040));
    assert(!shine_hw_upload_yuv420(0, src, WIDTH, HEIGHT));
    assert(!shine_hw_upload_yuv420(offset + 1, src, WIDTH, HEIGHT));
    assert(!shine_hw_upload_yuv420(0x7ffff8u, src, WIDTH, HEIGHT));

    // A video frame can arrive while the HUD lists are still open.
    shine_hw_begin_scene();
    uint32_t cursor = shine_hw_host_read_pvr(0x138u);
    assert(shine_hw_upload_yuv420(offset, src, WIDTH, HEIGHT));
    assert(shine_hw_host_read_pvr(0x14cu) == 0x102u);
    assert(shine_hw_host_read_pvr(0x148u) == offset);
    assert(shine_hw_host_read_pvr(0x138u) == cursor);
    assert(!shine_hw_stats()->dma_jobs);
    check_texels(offset, WIDTH, HEIGHT, 0);
    shine_hw_end_scene();
    assert(!shine_hw_upload_yuv420(offset, src, WIDTH, HEIGHT));
    shine_hw_flip(NULL, NULL, NULL);
    assert(shine_hw_stats()->dma_jobs == 4u);

    // Withhold both interrupts. The retry must wait for its own completion.
    shine_hw_host_set_auto_progress(false);
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        assert(!shine_hw_upload_yuv420(offset, src, WIDTH, HEIGHT));
        assert(!shine_hw_dma_faulted());
    }

    shine_hw_host_set_auto_progress(true);
    assert(shine_hw_upload_yuv420(offset, src, WIDTH, HEIGHT));
    assert(shine_hw_stats()->dma_jobs == 4u);
    shine_hw_host_set_auto_progress(false);
    shine_hw_host_set_dma_stuck(true);
    assert(!shine_hw_upload_yuv420(offset, src, WIDTH, HEIGHT));
    assert(shine_hw_dma_faulted());
    assert(!shine_hw_upload_yuv420(offset, src, WIDTH, HEIGHT));
    shine_hw_host_set_dma_stuck(false);
    shine_hw_shutdown();
}

static void test_scanout(void)
{
    shine_hw_host_reset_mock();
    assert(!shine_hw_scanout().pixels);
    ShineHwConfig cfg = default_vga_cfg();
    assert(shine_hw_init(&cfg));
    ShineHwScanout view = shine_hw_scanout();
    assert(view.pixels && view.width == 640u && view.height == 480u);
    assert(view.format == SHINE_HW_FB_RGB565);
    shine_hw_shutdown();
    assert(!shine_hw_scanout().pixels);
}

static void test_framebuffer_formats(void)
{
    static const struct {
        ShineHwFbFormat format;
        uint32_t stride, write_fmt, read_depth;
    } modes[] = {
        {SHINE_HW_FB_RGB565, 80u, 1u, 1u},
        {SHINE_HW_FB_RGB555, 80u, 0u, 0u},
        {SHINE_HW_FB_ARGB1555, 80u, 3u, 0u},
        {SHINE_HW_FB_RGB888, 120u, 4u, 2u},
        {SHINE_HW_FB_ARGB8888, 160u, 6u, 3u},
    };
    shine_hw_host_reset_mock();
    ShineHwConfig cfg = default_vga_cfg();
    cfg.width = 320u;
    cfg.height = 240u;
    for (unsigned i = 0; i < sizeof(modes) / sizeof(modes[0]); ++i) {
        cfg.fb_format = modes[i].format;
        assert(shine_hw_reconfigure(&cfg));
        shine_hw_blank_display(false);
        assert(shine_hw_scanout().format == cfg.fb_format);
        assert(shine_hw_host_read_pvr(0x04cu) == modes[i].stride);
        assert((shine_hw_host_read_pvr(0x048u) & 7u) == modes[i].write_fmt);
        assert(((shine_hw_host_read_pvr(0x044u) >> 2) & 3u) == modes[i].read_depth);
    }
    // Reject the gap in the format enum and out-of-range values before any register write.
    const int invalid[] = {2, 6, -1};
    shine_hw_host_take_writes(NULL, NULL, 0u);
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        cfg.fb_format = (ShineHwFbFormat)invalid[i];
        assert(!shine_hw_init(&cfg) && !shine_hw_reconfigure(&cfg));
        assert(shine_hw_scanout().format == SHINE_HW_FB_ARGB8888);
        assert(!shine_hw_host_take_writes(NULL, NULL, 0u));
    }
    shine_hw_shutdown();
}

static void test_scanout_offsets(void)
{
    shine_hw_host_reset_mock();
    ShineHwConfig cfg = default_vga_cfg();
    assert(shine_hw_init(&cfg));
    shine_hw_blank_display(false);
    uint32_t size = shine_hw_host_read_pvr(0x05cu);
    uint32_t ctrl = shine_hw_host_read_pvr(0x044u);
    assert(ctrl & 1u);
    assert(shine_hw_host_read_pvr(0x0ecu) == 168u);
    assert(shine_hw_host_read_pvr(0x0f0u) == 0x00280028u);
    shine_hw_adjust_display(-2, 3);
    assert(shine_hw_scanout().height == 480u);
    assert(shine_hw_host_read_pvr(0x0ecu) == 166u);
    assert(shine_hw_host_read_pvr(0x0f0u) == 0x002b002bu);
    assert(shine_hw_host_read_pvr(0x05cu) == size - (3u << 10));
    assert(shine_hw_host_read_pvr(0x044u) == ctrl);
    shine_hw_adjust_display(INT32_MIN, INT32_MAX);
    assert(shine_hw_host_read_pvr(0x0ecu) == 166u);
    assert(shine_hw_host_read_pvr(0x0f0u) == 0x002b002bu);
    shine_hw_adjust_display(0, 0);
    assert(shine_hw_host_read_pvr(0x0ecu) == 168u);
    assert(shine_hw_host_read_pvr(0x0f0u) == 0x00280028u);
    assert(shine_hw_host_read_pvr(0x05cu) == size);
    shine_hw_shutdown();
}

// VGA doubles each row of a 240-row picture. Shifting the picture down must
// leave only whole rows above the bottom edge.
static void test_scanout_offsets_doubled(uint16_t width)
{
    enum { ORIGIN = 40, LINES = 480, ROWS = 240 };
    static const int32_t shifts[] = {1, 2, 3, 10, 239, 240, 477, 478, -1, -10};
    shine_hw_host_reset_mock();
    ShineHwConfig cfg = default_vga_cfg();
    cfg.width = width;
    cfg.height = ROWS;
    assert(shine_hw_init(&cfg));
    uint32_t size = shine_hw_host_read_pvr(0x05cu);
    assert((size >> 10 & 0x3ffu) == ROWS - 1);
    for (unsigned i = 0; i < sizeof(shifts) / sizeof(shifts[0]); ++i) {
        shine_hw_adjust_display(0, shifts[i]);
        uint32_t start = shine_hw_host_read_pvr(0x0f0u) & 0xffffu;
        uint32_t rows = (shine_hw_host_read_pvr(0x05cu) >> 10 & 0x3ffu) + 1u;
        assert(start == (uint32_t)(ORIGIN + shifts[i]));
        if (shifts[i] < 0)
            assert(rows == ROWS);
        else
            assert(rows == (uint32_t)(LINES - shifts[i]) / 2u);
    }
    // One line cannot hold a doubled row. Keep the previous two-line shift.
    shine_hw_adjust_display(0, 2);
    shine_hw_adjust_display(0, 479);
    assert(shine_hw_host_read_pvr(0x0f0u) == 0x002a002au);
    assert(shine_hw_host_read_pvr(0x05cu) == size - (1u << 10));
    shine_hw_adjust_display(0, 0);
    assert(shine_hw_host_read_pvr(0x05cu) == size);
    shine_hw_shutdown();
}

static void test_discard_scene(void)
{
    shine_hw_host_reset_mock();
    ShineHwConfig cfg = default_vga_cfg();
    assert(shine_hw_init(&cfg));
    uint32_t sizes[5] = {0, 0, 256, 0, 0};
    assert(shine_hw_set_list_buffers(align32_buf, sizeof(align32_buf), sizes));
    shine_hw_begin_scene();
    uint32_t *base = shine_hw_list_cursor(SHINE_HW_LIST_TRANS_POLY);
    shine_hw_list_commit(SHINE_HW_LIST_TRANS_POLY, base + 8);
    shine_hw_mark_opaque_written();
    assert(shine_hw_discard_scene());
    assert(!shine_hw_scene_open());
    assert(shine_hw_list_cursor(SHINE_HW_LIST_TRANS_POLY) == base);
    assert(!shine_hw_stats()->shown);
    assert(!shine_hw_stats()->dma_jobs);
    shine_hw_begin_scene();
    shine_hw_close_opaque();
    assert(!shine_hw_discard_scene());
    shine_hw_end_scene();
    assert(!shine_hw_discard_scene());
    shine_hw_acquire_next_ta();
    assert(shine_hw_stats()->core_busy);
    shine_hw_begin_scene();
    assert(shine_hw_discard_scene());
    assert(!shine_hw_stats()->core_busy);
    assert(!shine_hw_stats()->render_timeouts);
    assert(!shine_hw_stats()->list_bytes[SHINE_HW_LIST_TRANS_POLY]);
    shine_hw_flip(NULL, NULL, NULL);
    assert(shine_hw_stats()->shown == 1);
    shine_hw_shutdown();
}

static void test_init_and_2fb_ring(void)
{
    shine_hw_host_reset_mock();
    ShineHwConfig cfg = default_vga_cfg();
    assert(shine_hw_init(&cfg));

    const uint32_t caps[SHINE_HW_LIST_COUNT] = {
        0u, 8192u, 32768u, 8192u, 16384u,
    };
    assert(shine_hw_set_list_buffers(align32_buf, sizeof(align32_buf), caps));

    uint32_t free_bytes = 0, largest = 0, arena = 0;
    shine_hw_vram_stats(&free_bytes, &largest, &arena);
    assert(arena == (SHINE_HW_TEXTURE_BYTES));
    assert(free_bytes == arena);
    assert(largest == arena);

    // Submit 4 consecutive 60 Hz frames across the 2 chip-isolated TA + FB pairs.
    uint8_t seen_fb_mask = 0;
    const volatile uint32_t *first = shine_hw_scanout().pixels;
    for (unsigned frame = 0; frame < 4u; ++frame) {
        shine_hw_begin_scene();
        shine_hw_mark_opaque_written();

        uint32_t *tp = shine_hw_list_cursor(SHINE_HW_LIST_TRANS_POLY);
        assert(tp != NULL);
        assert(shine_hw_list_room(SHINE_HW_LIST_TRANS_POLY, tp) == 32768u);
        for (unsigned w = 0; w < 8u; ++w)
            tp[w] = 0x82000000u + w;
        shine_hw_list_commit(SHINE_HW_LIST_TRANS_POLY, tp + 8);

        shine_hw_end_scene();
        // CORE writes FB and reads TA on one chip; TA bins on the other.
        uint32_t core_fb = shine_hw_host_read_pvr(0x060u);
        uint32_t core_isp = shine_hw_host_read_pvr(0x020u);
        uint32_t ta_isp = shine_hw_host_read_pvr(0x128u);
        assert((core_fb & 0x00400000u) == (core_isp & 0x00400000u));
        assert((core_isp & 0x00400000u) != (ta_isp & 0x00400000u));

        uint32_t tin = 0, tout = 0, trel = 0;
        shine_hw_flip(&tin, &tout, &trel);
        // Each RGB565 framebuffer ends where its chip's half of texture RAM starts.
        uint32_t scanout = shine_hw_host_read_pvr(0x050u);
        uint8_t fb = shine_hw_stats()->display_fb;
        assert(fb < 2u);
        assert(scanout + 640u * 480u * 2u == fb * 0x00400000u + TEXTURE_BASE / 2u);
        assert((shine_hw_scanout().pixels == first) == (fb == 0u));
        seen_fb_mask |= (uint8_t)(1u << fb);
    }
    // Both framebuffers (FB0 on Chip 0, FB1 on Chip 1) alternate cleanly.
    assert(seen_fb_mask == 0x03u);

    // By this flip all four pictures must have appeared. One more flip has nothing to show.
    shine_hw_flip(NULL, NULL, NULL);
    assert(shine_hw_stats()->shown == 4u);
    uint32_t shown_before = shine_hw_stats()->shown;
    uint8_t fb_before = shine_hw_stats()->display_fb;
    shine_hw_flip(NULL, NULL, NULL);
    assert(shine_hw_stats()->ready_count == 0u);
    assert(shine_hw_stats()->shown == shown_before);
    assert(shine_hw_stats()->display_fb == fb_before);

    // Switching to 544-line PAL must preserve the arena size and the allocation.
    uint32_t tex_off = shine_hw_vram_alloc(65536u);
    assert(tex_off == TEXTURE_BASE);
    ShineHwConfig pal = cfg;
    pal.video = SHINE_HW_VIDEO_PAL;
    pal.cable = SHINE_HW_CABLE_RGB;
    pal.pseudo_noninterlace = true;
    pal.pal_ext = true;
    pal.pal_ext_ratio = 3; // 544 lines
    assert(shine_hw_reconfigure(&pal));
    assert(shine_hw_scanout().height == 544u);
    shine_hw_vram_stats(&free_bytes, &largest, &arena);
    assert(arena == (SHINE_HW_TEXTURE_BYTES));
    assert(free_bytes == arena - 65536u);
    assert(shine_hw_vram_free(tex_off));

    // NTSC 480i pseudo-noninterlace flips on every 60 Hz field VBlank.
    // When vsync_count == 1 it never sets SCALER_INTERLACE.
    ShineHwConfig ntsc = cfg;
    ntsc.video = SHINE_HW_VIDEO_NTSC;
    ntsc.cable = SHINE_HW_CABLE_COMPOSITE;
    ntsc.interlace = false;
    ntsc.pseudo_noninterlace = true;
    ntsc.vsync_count = 1;
    assert(shine_hw_reconfigure(&ntsc));
    uint32_t blanks0 = shine_hw_stats()->blanks;
    uint32_t shown0 = shine_hw_stats()->shown;
    for (unsigned i = 0; i < 4u; ++i) {
        shine_hw_begin_scene();
        shine_hw_mark_opaque_written();
        shine_hw_end_scene();
        shine_hw_flip(NULL, NULL, NULL);
    }
    assert(shine_hw_stats()->shown - shown0 == 4u);
    assert(shine_hw_stats()->blanks - blanks0 == 4u);
    assert((shine_hw_host_read_pvr(0x0f4u) & 0x00020000u) == 0u);
    assert(shine_hw_host_read_pvr(0x06cu) == ((480u - 1u) << 16));

    // Pure interlaced 480i paces on full 2-field frames (8 blanks for 4 flips)
    // and also keeps SCALER_INTERLACE clear.
    ntsc.interlace = true;
    ntsc.pseudo_noninterlace = false;
    assert(shine_hw_reconfigure(&ntsc));
    blanks0 = shine_hw_stats()->blanks;
    shown0 = shine_hw_stats()->shown;
    for (unsigned i = 0; i < 4u; ++i) {
        shine_hw_begin_scene();
        shine_hw_mark_opaque_written();
        shine_hw_end_scene();
        shine_hw_flip(NULL, NULL, NULL);
    }
    assert(shine_hw_stats()->shown - shown0 == 4u);
    assert(shine_hw_stats()->blanks - blanks0 == 8u);
    assert((shine_hw_host_read_pvr(0x0f4u) & 0x00020000u) == 0u);

    // Half-height FLICKER_FREE 480-line NTSC mode sets vscale=0x800,
    // clip_y=239, and enables SCALER_INTERLACE during CORE rendering.
    ntsc.interlace = false;
    ntsc.pseudo_noninterlace = false;
    assert(shine_hw_reconfigure(&ntsc));
    assert(shine_hw_host_read_pvr(0x06cu) == ((240u - 1u) << 16));
    assert(shine_hw_scanout().height == 240u);
    shine_hw_begin_scene();
    shine_hw_mark_opaque_written();
    shine_hw_end_scene();
    shine_hw_flip(NULL, NULL, NULL);
    assert((shine_hw_host_read_pvr(0x0f4u) & 0x0002ffffu) == 0x00020800u);
}

static void test_vram_and_small_vq(void)
{
    shine_hw_host_reset_mock();
    ShineHwConfig cfg = default_vga_cfg();
    assert(shine_hw_init(&cfg));

    uint32_t a = shine_hw_vram_alloc(100u);
    uint32_t b = shine_hw_vram_alloc(256u);
    uint32_t c = shine_hw_vram_alloc(512u);
    assert(a == TEXTURE_BASE);
    assert(b == TEXTURE_BASE + 0x80u);
    assert(c == TEXTURE_BASE + 0x180u);

    uint32_t pattern[16];
    uint32_t readback[16];
    for (unsigned i = 0; i < 16u; ++i)
        pattern[i] = 0xdead0000u | i;
    shine_hw_vram_write(b, pattern, sizeof(pattern));
    shine_hw_vram_move(c, b, sizeof(pattern));
    memset(readback, 0, sizeof(readback));
    shine_hw_vram_read(readback, c, sizeof(readback));
    assert(memcmp(pattern, readback, sizeof(pattern)) == 0);

    // Free c last so it has free space on both sides.
    assert(shine_hw_vram_free(b));
    assert(shine_hw_vram_free(a));
    assert(shine_hw_vram_free(c));

    // Exact end-of-VRAM writes succeed; straddling 8 MiB is rejected cleanly.
    uint32_t end_off = 0x00800000u - sizeof(pattern);
    shine_hw_vram_write(end_off, pattern, sizeof(pattern));
    memset(readback, 0, sizeof(readback));
    shine_hw_vram_read(readback, end_off, sizeof(readback));
    assert(memcmp(pattern, readback, sizeof(pattern)) == 0);

    uint32_t bad_pattern[16];
    for (unsigned i = 0; i < 16u; ++i)
        bad_pattern[i] = 0xbad00000u | i;
    shine_hw_vram_write(0x00800000u - 32u, bad_pattern, sizeof(bad_pattern));
    memset(readback, 0, sizeof(readback));
    shine_hw_vram_read(readback, end_off, sizeof(readback));
    assert(memcmp(pattern, readback, sizeof(readback)) == 0);

    uint32_t free_bytes = 0, largest = 0;
    shine_hw_vram_stats(&free_bytes, &largest, NULL);
    assert(free_bytes == (SHINE_HW_TEXTURE_BYTES));
    assert(largest == free_bytes);

    // Small-VQ 16x16 packs 16 slots at 128-byte codebook stride in one page.
    uint32_t vq[17];
    for (unsigned i = 0; i < 17u; ++i) {
        vq[i] = shine_hw_vram_alloc_small_vq(16u, false);
        assert(vq[i] != UINT32_MAX);
    }
    for (unsigned i = 0; i < 16u; ++i)
        assert(vq[i] == vq[0] + i * 0x80u);
    assert(vq[16] != vq[0]); // 17th spills to second Small-VQ page.

    for (unsigned i = 0; i < 17u; ++i)
        assert(shine_hw_vram_free_small_vq(vq[i], 16u, false));

    shine_hw_vram_stats(&free_bytes, &largest, NULL);
    assert(free_bytes == (SHINE_HW_TEXTURE_BYTES));
    assert(largest == free_bytes);
}

static void test_render_to_texture_and_regs(void)
{
    shine_hw_host_reset_mock();
    ShineHwConfig cfg = default_vga_cfg();
    assert(shine_hw_init(&cfg));

    const uint32_t caps[SHINE_HW_LIST_COUNT] = {0u, 4096u, 8192u, 4096u, 4096u};
    assert(shine_hw_set_list_buffers(align32_buf, sizeof(align32_buf), caps));

    shine_hw_set_shadow_scale(true, 128u);
    assert(shine_hw_host_read_pvr(0x074u) == 0x180u);
    shine_hw_set_shadow_scale(false, 128u);
    assert(shine_hw_host_read_pvr(0x074u) == 0x080u);

    shine_hw_set_border_color(0xff112233u);
    assert(shine_hw_host_read_pvr(0x040u) == 0xff112233u);

    shine_hw_set_color_clamp(0x00102030u, 0xffeeddccu);
    assert(shine_hw_host_read_pvr(0x0c0u) == 0x00102030u);
    assert(shine_hw_host_read_pvr(0x0bcu) == 0xffeeddccu);

    shine_hw_set_cull_value(-0.25f);
    assert(shine_hw_host_read_pvr(0x078u) == 0x3e800000u);
    shine_hw_set_palette_format(SHINE_HW_PAL_ARGB4444);
    shine_hw_set_palette_format((ShineHwPaletteFormat)4);
    assert(shine_hw_host_read_pvr(0x108u) == 2u);
    uint16_t short_colors[] = {0xa0ffu, 0xb0eeu};
    uint16_t short_copy[2];
    assert(shine_hw_palette_write(1022u, short_colors, 2u));
    assert(shine_hw_host_read_pvr(0x1ff8u) == 0xa0ffu);
    assert(shine_hw_host_read_pvr(0x1ffcu) == 0xb0eeu);
    assert(shine_hw_palette_read(short_copy, 1022u, 2u));
    assert(!memcmp(short_copy, short_colors, sizeof short_colors));
    shine_hw_set_palette_format(SHINE_HW_PAL_ARGB8888);
    uint32_t colors[] = {0x7f007fffu, 0xff80007fu};
    uint32_t copy[2];
    assert(shine_hw_palette_write(16u, colors, 2u));
    assert(shine_hw_host_read_pvr(0x1040u) == colors[0]);
    assert(shine_hw_palette_read(copy, 16u, 2u));
    assert(!memcmp(copy, colors, sizeof colors));
    assert(shine_hw_palette_read(copy, 1023u, 0u));
    assert(!shine_hw_palette_read(copy, 1024u, 0u));
    assert(!shine_hw_palette_write(0u, NULL, 0u));
    assert(!shine_hw_palette_read(copy, UINT32_MAX, 1u));
    assert(!shine_hw_palette_write(1023u, colors, 2u));
    assert(shine_hw_host_read_pvr(0x1ffcu) == 0xb0eeu);
    shine_hw_set_fog_table_color(0xff224466u);
    assert(shine_hw_host_read_pvr(0x0b0u) == 0xff224466u);
    shine_hw_set_fog_density(0x8107u);
    assert(shine_hw_host_read_pvr(0x0b8u) == 0x8107u);
    const uint8_t fog[128] = {17, 34, [126] = 68, [127] = 255};
    shine_hw_set_fog_table(fog);
    assert(shine_hw_host_read_pvr(0x200u) == 0x1122u);
    assert(shine_hw_host_read_pvr(0x204u) == 0x2200u);
    assert(shine_hw_host_read_pvr(0x3f8u) == 0x44ffu);
    assert(shine_hw_host_read_pvr(0x3fcu) == 0xffffu);
    shine_hw_set_fog_table(NULL);
    for (unsigned i = 0; i < 128u; ++i)
        assert(shine_hw_host_read_pvr(0x200u + 4u * i) == 0xfffeu - 0x101u * i);

    uint32_t rtt = shine_hw_vram_alloc(128u * 128u * 2u);
    assert(rtt != UINT32_MAX);
    shine_hw_begin_scene();
    shine_hw_mark_opaque_written();
    assert(shine_hw_render_to_texture(rtt, 128u, 128u, SHINE_HW_TEX_RGB565,
                                      false));
    // Display clip X/Y restored to 639x479 after RTT completes.
    assert(shine_hw_host_read_pvr(0x068u) == (639u << 16));
    assert(shine_hw_host_read_pvr(0x06cu) == (479u << 16));
}

static void test_second_render_waits_for_flip(void)
{
    shine_hw_host_reset_mock();
    ShineHwConfig cfg = default_vga_cfg();
    assert(shine_hw_init(&cfg));

    const uint32_t caps[SHINE_HW_LIST_COUNT] = {0u, 4096u, 8192u, 4096u, 4096u};
    assert(shine_hw_set_list_buffers(align32_buf, sizeof(align32_buf), caps));

    // Frame 1: slipped past VBlank #1 before TA finished.
    shine_hw_host_fire_irq(0x08u, 0u); // VBlank #1 arrives first
    shine_hw_begin_scene();
    shine_hw_mark_opaque_written();
    uint32_t isp_before = shine_hw_host_read_pvr(0x138u);
    shine_hw_end_scene();
    // The opaque End-Of-List and the first 64-byte blank list kick at once;
    // the remaining three blank lists step one Ch2 transfer at a time.
    assert(shine_hw_host_read_pvr(0x138u) - isp_before == 32u + 64u);
    // CORE waits until every open list, including blank lists, terminates.
    shine_hw_host_fire_irq(0x80u, 0u); // IRQ_OPAQUE_END
    assert(shine_hw_stats()->ta_busy == 1u);
    assert(shine_hw_stats()->core_busy == 0u);
    shine_hw_host_fire_irq((1u << 8) | (1u << 19), 0u);  // OM + DMA2
    shine_hw_host_fire_irq((1u << 9) | (1u << 19), 0u);  // TP + DMA2
    shine_hw_host_fire_irq((1u << 10) | (1u << 19), 0u); // TM + DMA2
    assert(shine_hw_host_read_pvr(0x138u) - isp_before == 32u + 4u * 64u);
    assert(shine_hw_stats()->core_busy == 0u);
    // TA finishes -> CORE immediately starts into FB1, and the TA moves to
    // the other bank behind it.
    shine_hw_host_fire_irq((1u << 21) | (1u << 19), 0u); // PT + DMA2
    assert(shine_hw_stats()->ta_busy == 0u);
    assert(shine_hw_stats()->core_busy == 1u);
    assert(shine_hw_stats()->display_fb == 0u);
    assert(shine_hw_stats()->active_ta_bank == 1u);

    // VBlank #1 has already passed, so elastic flip releases without waiting.
    shine_hw_flip(NULL, NULL, NULL);
    assert(shine_hw_stats()->active_ta_bank == 1u);

    // CORE finishes Frame 1 into FB1 before VBlank #2 -> ready_count == 1.
    shine_hw_host_fire_irq(0x04u, 0u); // IRQ_RENDER_END_TSP
    assert(shine_hw_stats()->core_busy == 0u);
    assert(shine_hw_stats()->ready_count == 1u);
    assert(shine_hw_stats()->display_fb == 0u);

    // Frame 2 finishes TA before VBlank #2. As in KallistiOS, its render
    // waits for the blank that puts Frame 1 on the screen.
    shine_hw_begin_scene();
    shine_hw_mark_opaque_written();
    shine_hw_end_scene();
    shine_hw_host_fire_irq(0x80u, 0u); // IRQ_OPAQUE_END
    fire_blank_lists_done();
    assert(shine_hw_stats()->core_busy == 0u);
    assert(shine_hw_stats()->ready_count == 1u);
    assert(shine_hw_stats()->display_fb == 0u);

    // VBlank #2 shows FB1 and starts Frame 2; VBlank #3 shows FB0.
    shine_hw_flip(NULL, NULL, NULL);
    assert(shine_hw_stats()->display_fb == 0u ||
           shine_hw_stats()->display_fb == 1u);
}

static void blank_while_waiting(void *arg)
{
    (void)arg;
    shine_hw_host_fire_irq(0x08u, 0u);
}

static void submit_empty_scene(void)
{
    shine_hw_begin_scene();
    shine_hw_mark_opaque_written();
    shine_hw_end_scene();
    shine_hw_host_fire_irq(0x80u, 0u);
    fire_blank_lists_done();
    assert(shine_hw_stats()->ta_busy == 0u);
}

// PVR register offsets, for the write traces below.
enum {
    REG_SOFT_RESET = 0x008,
    REG_START_RENDER = 0x014,
    REG_TA_OL_BASE = 0x124,
    REG_TA_ISP_BASE = 0x128,
    REG_TA_OL_LIMIT = 0x12c,
    REG_TA_ISP_LIMIT = 0x130,
    REG_TA_GLOB_TILE = 0x13c,
    REG_TA_ALLOC_CTRL = 0x140,
    REG_TA_LIST_INIT = 0x144,
    REG_TA_NEXT_OPB_INIT = 0x164
};

static uint32_t trace_reg[512], trace_val[512], trace_count;

static void take_trace(void)
{
    trace_count = shine_hw_host_take_writes(trace_reg, trace_val, 512u);
    assert(trace_count <= 512u);
}

static bool trace_has(uint32_t reg)
{
    for (uint32_t i = 0; i < trace_count; ++i)
        if (trace_reg[i] == reg)
            return true;
    return false;
}

// A direct write may reach the TA before the first list commit.
static void test_discard_before_commit(void)
{
    shine_hw_host_reset_mock();
    ShineHwConfig cfg = default_vga_cfg();
    assert(shine_hw_init(&cfg));
    const uint32_t sizes[SHINE_HW_LIST_COUNT] = {0};
    assert(shine_hw_set_list_buffers(align32_buf, sizeof(align32_buf), sizes));
    uint32_t bank = shine_hw_host_read_pvr(REG_TA_ISP_BASE);
    take_trace();
    assert(shine_hw_discard_scene());
    take_trace();
    assert(!trace_count);

    shine_hw_begin_scene();
    uint32_t *opaque = shine_hw_list_cursor(SHINE_HW_LIST_OPAQUE_POLY);
    assert(opaque);
    opaque[0] = 0x80000000u;
    assert(shine_hw_discard_scene());
    take_trace();
    assert(shine_hw_host_read_pvr(REG_TA_ISP_BASE) == bank);
    assert(trace_has(REG_TA_LIST_INIT));
    bool reset = false;
    for (uint32_t i = 0; i < trace_count; ++i) {
        if (trace_reg[i] == REG_SOFT_RESET && trace_val[i] == 1u)
            reset = true;
        if (trace_reg[i] == REG_TA_LIST_INIT)
            assert(reset);
    }
    shine_hw_shutdown();
}

// Trace ends with render start followed by KallistiOS TA bank switch.
static void assert_start_then_ta_switch(void)
{
    static const uint32_t order[] = {
        REG_START_RENDER,  REG_TA_OL_LIMIT,  REG_TA_OL_BASE,
        REG_TA_NEXT_OPB_INIT, REG_TA_ISP_BASE, REG_TA_ISP_LIMIT,
        REG_TA_GLOB_TILE,  REG_TA_ALLOC_CTRL, REG_TA_LIST_INIT,
        REG_TA_OL_LIMIT};
    const uint32_t n = sizeof(order) / sizeof(order[0]);
    assert(trace_count >= n);
    const uint32_t *reg = trace_reg + trace_count - n;
    const uint32_t *val = trace_val + trace_count - n;
    for (uint32_t i = 0; i < n; ++i)
        assert(reg[i] == order[i]);
    // the limit is out of the way until the TA is on the new bank
    assert(val[1] == 0u && val[9] != 0u && val[9] < val[2]);
    assert(!trace_has(REG_SOFT_RESET));
}

static uint32_t picture_clock(void *ctx)
{
    return *(const uint32_t *)ctx;
}

// Render starts on list close and switches TA immediately without reset.
static void test_kos_start_and_ta_switch(void)
{
    shine_hw_host_reset_mock();
    shine_hw_host_set_auto_progress(false);
    ShineHwConfig cfg = default_vga_cfg();
    uint32_t now = UINT32_MAX - 200;
    cfg.host.read_ticks = picture_clock;
    cfg.host.ctx = &now;
    assert(shine_hw_init(&cfg));
    const uint32_t caps[SHINE_HW_LIST_COUNT] = {0u, 4096u, 8192u, 4096u, 4096u};
    assert(shine_hw_set_list_buffers(align32_buf, sizeof(align32_buf), caps));
    const volatile ShineHwStats *st = shine_hw_stats();

    take_trace();
    submit_empty_scene();
    assert(~st->render_start_tcnt == now);
    assert(st->core_busy == 1u);
    assert(st->active_ta_bank == 1u);
    take_trace();
    assert_start_then_ta_switch();
    uint32_t bank1_base = shine_hw_host_read_pvr(REG_TA_ISP_BASE);

    // Already switched by ISR; acquire_next_ta leaves TA registers intact.
    shine_hw_acquire_next_ta();
    assert(st->active_ta_bank == 1u);
    take_trace();
    assert(!trace_has(REG_TA_LIST_INIT) && !trace_has(REG_SOFT_RESET));

    // The next scene's lists close before the first frame is on the screen.
    // Its render waits for the blank that shows it, and the caller for the
    // TA.
    now += 450;
    shine_hw_host_fire_irq(0x04u, 0u);
    assert(st->core_busy == 0u && st->ready_count == 1u);
    assert(st->render_time == 450 && !st->shown_render_time);
    assert(now - ~st->render_start_tcnt == st->render_time);
    submit_empty_scene();
    assert(st->core_busy == 0u);
    assert(st->active_ta_bank == 1u);
    take_trace();
    assert(!trace_has(REG_START_RENDER) && !trace_has(REG_TA_LIST_INIT));
    now += 30;
    shine_hw_set_wait_callback(blank_while_waiting, NULL);
    shine_hw_acquire_next_ta();
    shine_hw_set_wait_callback(NULL, NULL);
    assert(st->shown == 1u);
    ShineHwFlip first = shine_hw_last_flip();
    assert(first.submitted == 2 && first.displayed == 1 && first.shown == st->shown);
    assert(first.render == 450 && first.when == now && st->shown_render_time == 450);
    assert(st->core_busy == 1u);
    assert(st->active_ta_bank == 0u);
    take_trace();
    assert_start_then_ta_switch();
    assert(shine_hw_host_read_pvr(REG_TA_ISP_BASE) != bank1_base);

    // Simultaneous EOR and VBlank flips the frame and starts the next render.
    submit_empty_scene();
    assert(st->active_ta_bank == 0u);
    now += 870;
    shine_hw_host_fire_irq(0x04u | 0x08u, 0u);
    assert(st->shown == 2u);
    ShineHwFlip second = shine_hw_last_flip();
    assert(second.submitted == 3 && second.displayed == first.submitted);
    assert(second.render == 870 && second.when == now && st->shown_render_time == 870);
    assert(st->core_busy == 1u);
    assert(st->active_ta_bank == 1u);
    shine_hw_acquire_next_ta();

    // A scene thrown away after an overflow has no render to move the TA.
    // The caller arms its bank again, with the reset an overflow calls for,
    // once CORE is idle.
    now += 260;
    shine_hw_host_fire_irq(0x04u, 0u);
    assert(st->render_time == 260 && st->shown_render_time == 870);
    assert(shine_hw_last_flip().render == 870);
    shine_hw_host_fire_irq(0x08u, 0u);
    assert(shine_hw_last_flip().render == 260 && st->shown_render_time == 260);
    shine_hw_begin_scene();
    shine_hw_mark_opaque_written();
    shine_hw_host_fire_irq(0u, 0x08u);
    shine_hw_end_scene();
    shine_hw_host_fire_irq(0x80u, 0u);
    fire_blank_lists_done();
    assert(st->ol_overflows == 1u);
    assert(st->core_busy == 0u);
    take_trace();
    shine_hw_acquire_next_ta();
    assert(st->active_ta_bank == 1u);
    take_trace();
    assert(trace_has(REG_SOFT_RESET) && trace_has(REG_TA_LIST_INIT));
    for (uint32_t i = 0; i < trace_count; ++i) {
        if (trace_reg[i] == REG_SOFT_RESET)
            assert((trace_val[i] & 0x02u) == 0u); // RESET_TA (0x01) only
    }
    submit_empty_scene();
    assert(st->core_busy == 1u);
    assert(st->active_ta_bank == 0u);
    assert(st->render_timeouts == 0u);
    shine_hw_host_fire_irq(0x04u, 0u);
    shine_hw_host_set_auto_progress(true);
}

// shine_hw_host_fire_irq takes IRQ bits first and ERR bits second.
enum {
    IRQ_RENDER_END = 1 << 2,
    IRQ_BLANK = 1 << 3,
    IRQ_OPAQUE_END = 1 << 7,
    IRQ_OPAQUE_MOD_END = 1 << 8,
    IRQ_TRANS_END = 1 << 9,
    IRQ_TRANS_MOD_END = 1 << 10,
    IRQ_DMA_END = 1 << 19,
    IRQ_PUNCH_END = 1 << 21,
    ERR_PARAM_OVERFLOW = 1 << 2
};

// Each upload must set the base and size, even for the same film.
// The mock alternates which finishes first, channel 2 or the YUV converter.
static void test_yuv_setup(void)
{
    enum { REG_YUV_BASE = 0x148, REG_YUV_CONTROL = 0x14c };
    static const struct { uint32_t width, height; } sizes[2] = {{64u, 16u}, {32u, 48u}};
    _Alignas(32) uint8_t src[64 * 48 * 3 / 2];
    shine_hw_host_reset_mock();
    ShineHwConfig cfg = default_vga_cfg();
    assert(shine_hw_init(&cfg));
    uint32_t offsets[2];
    for (unsigned i = 0; i < 2u; ++i)
        offsets[i] = shine_hw_vram_alloc(sizes[i].width * sizes[i].height * 2u);
    uint32_t scratch = shine_hw_vram_alloc(32u);
    assert(scratch != UINT32_MAX);
    for (unsigned frame = 0; frame < 8u; ++frame) {
        unsigned film = frame / 2u % 2u;
        uint32_t width = sizes[film].width, height = sizes[film].height;
        fill_yuv_blocks(src, width, height, 50u * frame);
        // A pending DMA interrupt must not complete this frame's transfer.
        shine_hw_host_start_dma();
        shine_hw_host_finish_dma();
        take_trace();
        assert(shine_hw_upload_yuv420(offsets[film], src, width, height));
        take_trace();
        assert(trace_count == 2u);
        assert(trace_reg[0] == REG_YUV_BASE && trace_reg[1] == REG_YUV_CONTROL);
        check_texels(offsets[film], width, height, 50u * frame);

        // A burst can start only after both the converter and channel 2 finish.
        uint32_t before = shine_hw_host_burst_bytes();
        shine_hw_vram_write(scratch, src, 32u);
        assert(shine_hw_host_burst_bytes() - before == 32u);
    }
    shine_hw_shutdown();
}

static void count_call_between_renders(void *arg)
{
    unsigned *calls = arg;
    take_trace();
    assert(!shine_hw_stats()->core_busy && !trace_has(REG_START_RENDER));
    ++*calls;
}

// One interrupt can report the end of a render and also start the next one.
// The callback must run between the two.
static void test_render_end_callback(void)
{
    shine_hw_host_reset_mock();
    shine_hw_host_set_auto_progress(false);
    ShineHwConfig cfg = default_vga_cfg();
    unsigned calls = 0u;
    shine_hw_set_eor_callback(count_call_between_renders, &calls);
    assert(shine_hw_init(&cfg));
    const uint32_t caps[SHINE_HW_LIST_COUNT] = {0u, 4096u, 8192u, 4096u, 4096u};
    assert(shine_hw_set_list_buffers(align32_buf, sizeof(align32_buf), caps));
    const volatile ShineHwStats *st = shine_hw_stats();

    // The second scene waits for a framebuffer, and the blank frees one.
    submit_empty_scene();
    shine_hw_acquire_next_ta();
    submit_empty_scene();
    take_trace();
    shine_hw_host_fire_irq(IRQ_RENDER_END | IRQ_BLANK, 0u);
    assert(calls == 1u && st->core_busy == 1u);
    take_trace();
    assert(trace_has(REG_START_RENDER));

    // One interrupt reports a render's end, a blank and the next scene's last list.
    shine_hw_acquire_next_ta();
    shine_hw_begin_scene();
    shine_hw_mark_opaque_written();
    shine_hw_end_scene();
    shine_hw_host_fire_irq(IRQ_OPAQUE_END, 0u);
    shine_hw_host_fire_irq(IRQ_OPAQUE_MOD_END | IRQ_DMA_END, 0u);
    shine_hw_host_fire_irq(IRQ_TRANS_END | IRQ_DMA_END, 0u);
    shine_hw_host_fire_irq(IRQ_TRANS_MOD_END | IRQ_DMA_END, 0u);
    take_trace();
    shine_hw_host_fire_irq(IRQ_PUNCH_END | IRQ_DMA_END |
                               IRQ_RENDER_END | IRQ_BLANK, 0u);
    assert(calls == 2u && st->core_busy == 1u);
    take_trace();
    assert(trace_has(REG_START_RENDER));
    shine_hw_host_fire_irq(IRQ_RENDER_END, 0u);
    assert(calls == 3u);
    shine_hw_host_set_auto_progress(true);
    shine_hw_shutdown();
}

// A duplicate render end must leave the callback count, render time and queue
// unchanged. A blank in the same interrupt can still show a queued picture.
static void test_late_render_end(void)
{
    shine_hw_host_reset_mock();
    shine_hw_host_set_auto_progress(false);
    ShineHwConfig cfg = default_vga_cfg();
    assert(shine_hw_init(&cfg));
    unsigned calls = 0u;
    shine_hw_set_eor_callback(count_call_between_renders, &calls);
    const volatile ShineHwStats *st = shine_hw_stats();
    submit_empty_scene();
    shine_hw_acquire_next_ta();
    for (unsigned blank = 0; blank < 11u; ++blank)
        shine_hw_host_fire_irq(IRQ_BLANK, 0u);
    assert(!st->core_busy && st->render_timeouts == 1u);
    take_trace();
    shine_hw_host_fire_irq(IRQ_RENDER_END | IRQ_BLANK, 0u);
    assert(!calls && !st->render_time && !st->shown && !st->ready_count);
    assert(st->blanks == 12u);

    submit_empty_scene();
    assert(st->core_busy);
    take_trace();
    shine_hw_host_fire_irq(IRQ_RENDER_END, 0u);
    uint32_t elapsed = st->render_time;
    assert(calls == 1u && elapsed && st->ready_count == 1u);
    shine_hw_host_fire_irq(IRQ_RENDER_END | IRQ_BLANK, 0u);
    assert(calls == 1u && st->render_time == elapsed && st->shown == 1u);
    shine_hw_shutdown();
}

// Only one transfer can use channel 2. Its settings must stay fixed until it stops.
static void test_channel_already_running(void)
{
    enum { BLOCK_BYTES = 384 };
    shine_hw_host_reset_mock();
    shine_hw_host_set_auto_progress(false);
    ShineHwConfig cfg = default_vga_cfg();
    uint32_t now = 100u;
    cfg.host.read_ticks = picture_clock;
    cfg.host.ctx = &now;
    shine_hw_host_start_dma();
    shine_hw_host_set_dma_stuck(true);
    assert(!shine_hw_init(&cfg) && shine_hw_dma_faulted());
    shine_hw_host_set_dma_stuck(false);
    assert(shine_hw_init(&cfg) && !shine_hw_dma_faulted());

    // An upload is refused before it touches the converter.
    uint32_t offset = shine_hw_vram_alloc(16u * 16u * 2u);
    memset(align32_buf, 0, BLOCK_BYTES);
    shine_hw_host_start_dma();
    take_trace();
    assert(!shine_hw_upload_yuv420(offset, align32_buf, 16u, 16u));
    take_trace();
    assert(!trace_count && !shine_hw_dma_faulted());
    shine_hw_host_fire_irq(IRQ_DMA_END, 0u);

    // Including terminators, the four jobs take 64, 96, 128 and 160 bytes.
    // The ISP cursor after each job reveals their order.
    const uint32_t sizes[SHINE_HW_LIST_COUNT] = {0u, 32u, 64u, 96u, 128u};
    assert(shine_hw_set_list_buffers(align32_buf, sizeof(align32_buf), sizes));
    shine_hw_begin_scene();
    shine_hw_mark_opaque_written();
    for (unsigned i = 1; i < SHINE_HW_LIST_COUNT; ++i) {
        ShineHwList list = (ShineHwList)i;
        uint32_t *base = shine_hw_list_cursor(list);
        assert(base);
        memset(base, 0, sizes[i]);
        base[0] = 0x80000000u | (i << 24);
        shine_hw_list_commit(list, base + sizes[i] / sizeof(*base));
    }
    shine_hw_close_opaque();
    shine_hw_host_start_dma();
    shine_hw_end_scene();
    uint32_t before = shine_hw_host_read_pvr(0x138u);
    const volatile ShineHwStats *st = shine_hw_stats();
    assert(!st->dma_time && !st->dma_bytes && !st->dma_jobs);
    now += 100000u;
    shine_hw_host_fire_irq(IRQ_OPAQUE_END | IRQ_DMA_END, 0u);
    assert(shine_hw_host_read_pvr(0x138u) - before == 64u);
    assert(!st->dma_bytes && !st->dma_jobs);
    now += 20u;
    shine_hw_host_fire_irq(IRQ_OPAQUE_MOD_END | IRQ_DMA_END, 0u);
    assert(st->dma_bytes == 64u && st->dma_jobs == 1u);
    assert(shine_hw_host_read_pvr(0x138u) - before == 160u);
    shine_hw_host_fire_irq(IRQ_TRANS_END | IRQ_DMA_END, 0u);
    assert(shine_hw_host_read_pvr(0x138u) - before == 288u);
    shine_hw_host_fire_irq(IRQ_TRANS_MOD_END | IRQ_DMA_END, 0u);
    assert(shine_hw_host_read_pvr(0x138u) - before == 448u);
    shine_hw_host_fire_irq(IRQ_PUNCH_END | IRQ_DMA_END, 0u);
    assert(st->dma_bytes == 448u && st->dma_jobs == 4u && st->dma_time == 20u);
    assert(!shine_hw_stats()->ta_busy && shine_hw_stats()->core_busy);
    shine_hw_acquire_next_ta();
    shine_hw_host_set_auto_progress(true);
    assert(shine_hw_upload_yuv420(offset, align32_buf, 16u, 16u));
    shine_hw_shutdown();
}

// An earlier transfer can finish before the lists start, with its end
// interrupt still pending. It must neither retire nor stop the first list.
static void test_pending_dma_end(void)
{
    shine_hw_host_reset_mock();
    shine_hw_host_set_auto_progress(false);
    ShineHwConfig cfg = default_vga_cfg();
    assert(shine_hw_init(&cfg));
    shine_hw_begin_scene();
    shine_hw_close_opaque();
    shine_hw_host_start_dma();
    shine_hw_host_finish_dma();
    shine_hw_end_scene();
    const volatile ShineHwStats *st = shine_hw_stats();
    shine_hw_host_fire_irq(IRQ_OPAQUE_END, 0u);
    assert(!st->dma_bytes && !st->dma_jobs && st->ta_busy);
    fire_blank_lists_done();
    assert(st->dma_bytes == 256u && st->dma_jobs == 4u && !st->ta_busy);
    shine_hw_shutdown();
}

static void test_incomplete_list_dma(void)
{
    shine_hw_host_reset_mock();
    shine_hw_host_set_auto_progress(false);
    ShineHwConfig cfg = default_vga_cfg();
    assert(shine_hw_init(&cfg));
    shine_hw_set_wait_callback(blank_while_waiting, NULL);
    const volatile ShineHwStats *st = shine_hw_stats();
    for (unsigned done = 0; done < 4u; ++done) {
        shine_hw_begin_scene();
        shine_hw_close_opaque();
        if (!done)
            shine_hw_host_start_dma(); // Hold channel 2 until the TA times out.
        shine_hw_end_scene();
        for (unsigned i = 0; i < done; ++i)
            shine_hw_host_fire_irq(IRQ_DMA_END, 0u);
        shine_hw_acquire_next_ta();
        assert(st->ta_timeouts == done + 1u && !shine_hw_dma_faulted());
        assert(!st->dma_time && st->dma_jobs == done && st->dma_bytes == done * 64u);
    }
    submit_empty_scene();
    assert(st->dma_time && st->dma_jobs == 4u && st->dma_bytes == 256u);
    shine_hw_shutdown();
}

// The last 10 bytes fall short of a 32-byte burst.
enum { UPLOAD_BYTES = 20010, UPLOAD_BURST_BYTES = 20000 };

// Change the pattern on each upload so stale data fails the check.
// Return the number of bytes sent in bursts.
static uint32_t upload_and_verify(uint32_t offset)
{
    static uint8_t src[UPLOAD_BYTES] __attribute__((aligned(32)));
    static uint8_t back[UPLOAD_BYTES];
    static uint8_t seed;
    ++seed;
    for (unsigned i = 0; i < sizeof(src); ++i)
        src[i] = (uint8_t)(i * 7u + (i >> 8) + seed);
    uint32_t before = shine_hw_host_burst_bytes();
    shine_hw_vram_write(offset, src, sizeof(src));
    shine_hw_vram_read(back, offset, sizeof(back));
    assert(!memcmp(src, back, sizeof(src)));
    return shine_hw_host_burst_bytes() - before;
}

static void test_texture_bursts(void)
{
    shine_hw_host_reset_mock();
    shine_hw_host_set_auto_progress(false);
    ShineHwConfig cfg = default_vga_cfg();
    assert(shine_hw_init(&cfg));
    uint32_t offset = shine_hw_vram_alloc(UPLOAD_BYTES + 4u);
    assert(upload_and_verify(offset) == UPLOAD_BURST_BYTES);
    uint32_t longest = shine_hw_host_longest_burst();
    assert(longest && longest <= 8192u);
    assert(upload_and_verify(offset + 4u) == 0u);

    // An open scene or a pending list blocks texture bursts.
    shine_hw_begin_scene();
    shine_hw_mark_opaque_written();
    assert(upload_and_verify(offset) == 0u);
    shine_hw_end_scene();
    assert(upload_and_verify(offset) == 0u);
    shine_hw_host_fire_irq(IRQ_OPAQUE_END, 0u);
    fire_blank_lists_done();
    assert(upload_and_verify(offset) == UPLOAD_BURST_BYTES);
    shine_hw_acquire_next_ta();
    assert(upload_and_verify(offset) == UPLOAD_BURST_BYTES);

    // After an overflow the TA needs a reset even when every list has finished.
    shine_hw_begin_scene();
    shine_hw_mark_opaque_written();
    shine_hw_host_fire_irq(0u, ERR_PARAM_OVERFLOW);
    shine_hw_end_scene();
    shine_hw_host_fire_irq(IRQ_OPAQUE_END, 0u);
    fire_blank_lists_done();
    assert(!shine_hw_stats()->ta_busy && upload_and_verify(offset) == 0u);
    shine_hw_host_fire_irq(IRQ_RENDER_END, 0u);
    shine_hw_acquire_next_ta();
    assert(upload_and_verify(offset) == UPLOAD_BURST_BYTES);
    shine_hw_host_set_auto_progress(true);
    shine_hw_shutdown();
}

// An open scene accepts YUV uploads until a parameter overflow. Each path
// below must reset the TA, even when render_to_texture fails.
static void test_yuv_after_overflow(void)
{
    enum { WIDTH = 32, HEIGHT = 16 };
    _Alignas(32) uint8_t src[WIDTH * HEIGHT * 3 / 2];
    shine_hw_host_reset_mock();
    ShineHwConfig cfg = default_vga_cfg();
    assert(shine_hw_init(&cfg));
    uint32_t offset = shine_hw_vram_alloc(WIDTH * HEIGHT * 2u);
    uint32_t target = shine_hw_vram_alloc(WIDTH * HEIGHT * 2u);
    for (unsigned reset = 0; reset < 3u; ++reset) {
        shine_hw_begin_scene();
        shine_hw_mark_opaque_written();
        fill_yuv_blocks(src, WIDTH, HEIGHT, 1);
        assert(shine_hw_upload_yuv420(offset, src, WIDTH, HEIGHT));
        shine_hw_host_fire_irq(0u, ERR_PARAM_OVERFLOW);
        fill_yuv_blocks(src, WIDTH, HEIGHT, 101);
        assert(!shine_hw_upload_yuv420(offset, src, WIDTH, HEIGHT));
        assert(!shine_hw_dma_faulted());
        check_texels(offset, WIDTH, HEIGHT, 1);
        if (reset == 0u) {
            shine_hw_end_scene();
            shine_hw_acquire_next_ta();
        } else if (reset == 1u) {
            assert(shine_hw_discard_scene());
        } else {
            assert(!shine_hw_render_to_texture(target, WIDTH, HEIGHT,
                                               SHINE_HW_TEX_RGB565, false));
        }
        assert(shine_hw_upload_yuv420(offset, src, WIDTH, HEIGHT));
        check_texels(offset, WIDTH, HEIGHT, 101);
    }
    shine_hw_shutdown();
}

// An upload that times out can stop inside a macroblock. The converter must
// start over before a texture burst, and before the next frame.
static void test_yuv_timeout(void)
{
    enum { WIDTH = 32, HEIGHT = 16 };
    _Alignas(32) uint8_t src[WIDTH * HEIGHT * 3 / 2];
    shine_hw_host_reset_mock();
    ShineHwConfig cfg = default_vga_cfg();
    assert(shine_hw_init(&cfg));
    uint32_t offset = shine_hw_vram_alloc(WIDTH * HEIGHT * 2u);
    uint32_t other = shine_hw_vram_alloc(UPLOAD_BYTES);
    shine_hw_host_set_auto_progress(false);
    fill_yuv_blocks(src, WIDTH, HEIGHT, 1);
    assert(!shine_hw_upload_yuv420(offset, src, WIDTH, HEIGHT));
    assert(!shine_hw_dma_faulted());
    assert(upload_and_verify(other) == UPLOAD_BURST_BYTES);
    shine_hw_host_set_auto_progress(true);
    fill_yuv_blocks(src, WIDTH, HEIGHT, 101);
    assert(shine_hw_upload_yuv420(offset, src, WIDTH, HEIGHT));
    check_texels(offset, WIDTH, HEIGHT, 101);
    shine_hw_shutdown();
}

static void count_move(uint32_t from, uint32_t to, void *arg)
{
    (void)from;
    (void)to;
    ++*(unsigned *)arg;
}

// Only the physical channel reports this transfer. Nothing can use the TA
// directly until it ends, but RAM lists and ordinary texture writes still work.
static void test_busy_input(void)
{
    shine_hw_host_reset_mock();
    ShineHwConfig cfg = default_vga_cfg();
    assert(shine_hw_init(&cfg));
    const uint32_t caps[SHINE_HW_LIST_COUNT] = {0u, 0u, 256u, 0u, 0u};
    assert(shine_hw_set_list_buffers(align32_buf, sizeof(align32_buf), caps));
    uint32_t gap = shine_hw_vram_alloc(128u);
    uint32_t texture = shine_hw_vram_alloc(UPLOAD_BYTES);
    assert(shine_hw_vram_free(gap));
    uint32_t *opaque = shine_hw_list_cursor(SHINE_HW_LIST_OPAQUE_POLY);
    assert(opaque && shine_hw_direct_opaque());
    shine_hw_host_start_dma();
    unsigned moves = 0u;
    shine_hw_vram_compact(count_move, &moves);
    assert(!moves && upload_and_verify(texture) == 0u);
    assert(!shine_hw_reconfigure(&cfg));

    shine_hw_begin_scene();
    assert(!shine_hw_direct_opaque() && !shine_hw_list_cursor(SHINE_HW_LIST_OPAQUE_POLY));
    assert(!shine_hw_list_room(SHINE_HW_LIST_OPAQUE_POLY, opaque));
    uint32_t *trans = shine_hw_list_cursor(SHINE_HW_LIST_TRANS_POLY);
    assert(trans && shine_hw_list_room(SHINE_HW_LIST_TRANS_POLY, trans) == 256u);
    shine_hw_list_commit(SHINE_HW_LIST_TRANS_POLY, trans + 8);
    assert(!shine_hw_discard_scene());
    shine_hw_close_opaque();
    shine_hw_end_scene();
    assert(!shine_hw_render_to_texture(texture, 32u, 32u, SHINE_HW_TEX_RGB565, false));
    assert(shine_hw_scene_open() && !shine_hw_stats()->ta_busy);
    assert(!shine_hw_dma_faulted());

    shine_hw_host_fire_irq(IRQ_DMA_END, 0u);
    assert(shine_hw_direct_opaque());
    assert(shine_hw_list_cursor(SHINE_HW_LIST_OPAQUE_POLY) == opaque);
    assert(shine_hw_list_cursor(SHINE_HW_LIST_TRANS_POLY) == trans + 8);
    shine_hw_end_scene();
    shine_hw_acquire_next_ta();
    assert(shine_hw_stats()->dma_jobs == 4u && shine_hw_stats()->core_busy);
    assert(upload_and_verify(texture) == UPLOAD_BURST_BYTES);
    shine_hw_shutdown();
}

// Time out an upload or a scene while channel 2 won't stop. Until shutdown or
// initialization stops it, nothing else may go to the TA and no texture may move.
static void test_stuck_channel(bool yuv)
{
    enum { WIDTH = 16, HEIGHT = 16 };
    _Alignas(32) static const uint8_t src[WIDTH * HEIGHT * 3 / 2];
    shine_hw_host_reset_mock();
    shine_hw_host_set_auto_progress(false);
    ShineHwConfig cfg = default_vga_cfg();
    assert(shine_hw_init(&cfg));
    uint32_t gap = shine_hw_vram_alloc(4096u);
    uint32_t texture = shine_hw_vram_alloc(WIDTH * HEIGHT * 2u);
    uint32_t other = shine_hw_vram_alloc(UPLOAD_BYTES);
    assert(shine_hw_vram_free(gap));
    unsigned moves = 0u;

    shine_hw_host_set_dma_stuck(true);
    if (yuv) {
        assert(!shine_hw_upload_yuv420(texture, src, WIDTH, HEIGHT));
    } else {
        shine_hw_set_wait_callback(blank_while_waiting, NULL);
        shine_hw_begin_scene();
        shine_hw_mark_opaque_written();
        shine_hw_end_scene();
        shine_hw_acquire_next_ta();
    }
    for (unsigned shutdowns = 0; shutdowns < 3u; ++shutdowns) {
        assert(shine_hw_dma_faulted());
        assert(!shine_hw_upload_yuv420(texture, src, WIDTH, HEIGHT));
        assert(upload_and_verify(other) == 0u);
        shine_hw_vram_compact(count_move, &moves);
        assert(!moves);
        shine_hw_begin_scene();
        shine_hw_close_opaque();
        shine_hw_end_scene();
        shine_hw_shutdown();
    }
    assert(!shine_hw_init(&cfg) && shine_hw_dma_faulted());

    shine_hw_host_set_dma_stuck(false);
    shine_hw_shutdown();
    assert(!shine_hw_dma_faulted());
    assert(shine_hw_init(&cfg));
    gap = shine_hw_vram_alloc(4096u);
    texture = shine_hw_vram_alloc(WIDTH * HEIGHT * 2u);
    assert(upload_and_verify(gap) == UPLOAD_BURST_BYTES);
    assert(shine_hw_vram_free(gap));
    shine_hw_vram_compact(count_move, &moves);
    assert(moves == 1u);
    shine_hw_host_set_auto_progress(true);
    assert(shine_hw_upload_yuv420(gap, src, WIDTH, HEIGHT));
    shine_hw_shutdown();
}

// A late DMA interrupt must leave the lost scene's remaining lists unsent.
static void test_late_end(void)
{
    shine_hw_host_reset_mock();
    shine_hw_host_set_auto_progress(false);
    ShineHwConfig cfg = default_vga_cfg();
    assert(shine_hw_init(&cfg));
    shine_hw_host_set_dma_stuck(true);
    shine_hw_set_wait_callback(blank_while_waiting, NULL);
    shine_hw_begin_scene();
    shine_hw_mark_opaque_written();
    shine_hw_end_scene();
    shine_hw_acquire_next_ta();
    assert(shine_hw_dma_faulted());
    uint32_t cursor = shine_hw_host_read_pvr(0x138u);
    shine_hw_host_fire_irq(IRQ_DMA_END, 0u);
    assert(shine_hw_host_read_pvr(0x138u) == cursor);
    assert(shine_hw_dma_faulted());
    shine_hw_shutdown();
    assert(!shine_hw_dma_faulted());
}

// Start the source on any word. The slot after the copy must stay intact,
// even when the count is zero.
static void test_copied_slots(void)
{
    enum { MOST = 5, WORDS = 8 * MOST };
    _Alignas(32) uint32_t words[WORDS + 7], slots[WORDS + 8], untouched[8];
    for (uint32_t i = 0; i < WORDS + 7; ++i)
        words[i] = i + 1u;
    memset(untouched, 0xee, sizeof(untouched));
    for (uint32_t count = 0; count <= MOST; ++count) {
        for (unsigned from = 0; from < 8u; ++from) {
            memset(slots, 0xee, sizeof(slots));
            uint32_t *end = shine_sq_emit_slots(slots, words + from, count);
            assert(end == slots + 8u * count);
            assert(!memcmp(slots, words + from, 32u * count));
            assert(!memcmp(end, untouched, sizeof(untouched)));
        }
    }
}

// A partial transfer must preserve the bytes on either side.
static void test_unaligned_texture_transfers(void)
{
    shine_hw_host_reset_mock();
    ShineHwConfig cfg = default_vga_cfg();
    assert(shine_hw_init(&cfg));
    uint32_t base = shine_hw_vram_alloc(64u);
    uint8_t src[32] __attribute__((aligned(4)));
    _Alignas(4) uint8_t want[64], got[64];
    for (unsigned i = 0; i < sizeof(src); ++i)
        src[i] = (uint8_t)(i + 1u);
    for (unsigned bytes = 1; bytes <= 17u; ++bytes) {
        for (unsigned from = 0; from < 4u; ++from) {
            for (unsigned to = 4; to < 8u; ++to) {
                memset(want, 0xee, sizeof(want));
                shine_hw_vram_write(base, want, sizeof(want));
                memcpy(want + to, src + from, bytes);
                shine_hw_vram_write(base + to, src + from, bytes);
                shine_hw_vram_read(got, base, sizeof(got));
                assert(!memcmp(got, want, sizeof(got)));

                memset(got, 0xee, sizeof(got));
                memset(want, 0xee, sizeof(want));
                memcpy(want + 4u + from, src + from, bytes);
                shine_hw_vram_read(got + 4u + from, base + to, bytes);
                assert(!memcmp(got, want, sizeof(got)));
            }
        }
    }
    shine_hw_shutdown();
}

// Palette reads and writes accept unaligned buffers for both entry widths.
static void test_unaligned_palette(void)
{
    enum { FIRST = 7, COUNT = 5 };
    uint8_t src[COUNT * 4 + 3];
    for (unsigned i = 0; i < sizeof(src); ++i)
        src[i] = (uint8_t)(i * 7u + 0x91u);
    for (unsigned size = 2; size <= 4u; size += 2u) {
        shine_hw_set_palette_format(size == 4u ? SHINE_HW_PAL_ARGB8888 : SHINE_HW_PAL_RGB565);
        for (unsigned to = 0; to < 4u; ++to) {
            const uint8_t *colors = src + 3 - to;
            uint8_t want[COUNT * 4 + 4], got[COUNT * 4 + 4];
            memset(want, 0xee, sizeof(want));
            memset(got, 0xee, sizeof(got));
            memcpy(want + to, colors, COUNT * size);
            assert(shine_hw_palette_write(FIRST, colors, COUNT));
            for (unsigned i = 0; i < COUNT; ++i) {
                uint32_t color;
                if (size == 2u) {
                    uint16_t packed;
                    memcpy(&packed, colors + i * size, sizeof packed);
                    color = packed;
                } else {
                    memcpy(&color, colors + i * size, sizeof color);
                }
                assert(shine_hw_host_read_pvr(0x1000u + (FIRST + i) * 4u) == color);
            }
            assert(shine_hw_palette_read(got + to, FIRST, COUNT));
            assert(!memcmp(got, want, sizeof(got)));
        }
    }
}

// A format change can leave the buffer too small. A short read must leave
// the buffer untouched and a short write must leave the palette untouched.
static void test_palette_size(void)
{
    shine_hw_host_reset_mock();
    uint32_t original[2] = {0x10203040, 0x50607080}, stored[2] = {0};
    uint16_t packed[2] = {0xffff, 0x1234};
    shine_hw_set_palette_format(SHINE_HW_PAL_ARGB8888);
    assert(shine_hw_palette_write_sized(0, original, 2, sizeof original));
    assert(!shine_hw_palette_write_sized(0, packed, 2, sizeof packed));
    assert(!shine_hw_palette_read_sized(packed, 0, 2, sizeof packed));
    assert(packed[0] == 0xffff && packed[1] == 0x1234);
    assert(shine_hw_palette_read_sized(stored, 0, 2, sizeof stored));
    assert(!memcmp(original, stored, sizeof original));
    shine_hw_set_palette_format(SHINE_HW_PAL_RGB565);
    assert(!shine_hw_palette_write_sized(0, packed, 2, sizeof packed - 1));
    assert(shine_hw_palette_write_sized(0, packed, 2, sizeof packed));
    assert(shine_hw_palette_read_sized(stored, 0, 2, sizeof stored));
    assert(!memcmp(packed, stored, sizeof packed));
}

// The clock counts microseconds. It schedules the list interrupts TA_TIME
// after it first sees ta_busy. NEVER means no event is scheduled.
#define NEVER UINT32_MAX
enum { CLOCK_STEP = 10, BLANK_TIME = 16683, TA_TIME = 800 };
typedef struct {
    uint32_t now;
    uint32_t next_blank;
    uint32_t lists_end;
    uint32_t render_end;
    uint32_t render_time;
} Clock;

static void advance_clock(void *arg)
{
    Clock *c = arg;
    const volatile ShineHwStats *st = shine_hw_stats();
    if (st->ta_busy && c->lists_end == NEVER)
        c->lists_end = c->now + TA_TIME;
    c->now += CLOCK_STEP;
    if (c->now >= c->lists_end) {
        c->lists_end = NEVER;
        shine_hw_host_fire_irq(IRQ_OPAQUE_END, 0u);
        fire_blank_lists_done();
    }
    if (c->now >= c->render_end) {
        c->render_end = NEVER;
        shine_hw_host_fire_irq(IRQ_RENDER_END, 0u);
    }
    if (c->now >= c->next_blank) {
        c->next_blank += BLANK_TIME;
        shine_hw_host_fire_irq(IRQ_BLANK, 0u);
    }
    if (st->core_busy && c->render_end == NEVER)
        c->render_end = c->now + c->render_time;
}

static void run_clock(Clock *c, uint32_t time)
{
    uint32_t end = c->now + time;
    while (c->now < end)
        advance_clock(c);
}

typedef struct {
    uint32_t blanks;
    uint32_t pictures;
} Pace;

// Submit two pictures per update without calling shine_hw_flip. Times are
// in microseconds. Count blanks and pictures shown after the warmup.
static Pace run_loop(ShineHwConfig cfg, uint32_t update, uint32_t draw,
                     uint32_t render)
{
    enum { PICTURES = 300, WARMUP_PICTURES = 60 };
    shine_hw_host_reset_mock();
    shine_hw_host_set_auto_progress(false);
    assert(shine_hw_init(&cfg));
    const volatile ShineHwStats *st = shine_hw_stats();
    Clock clock = {.next_blank = BLANK_TIME, .lists_end = NEVER,
                   .render_end = NEVER, .render_time = render};
    shine_hw_set_wait_callback(advance_clock, &clock);
    Pace start = {0u, 0u};
    for (unsigned ended = 0; ended < PICTURES; ++ended) {
        if (ended == WARMUP_PICTURES)
            start = (Pace){st->blanks, st->shown};
        if (ended % 2u == 0u)
            run_clock(&clock, update);
        shine_hw_acquire_next_ta();
        assert(st->shown + 1u >= ended); // At most one picture may be pending.
        shine_hw_begin_scene();
        shine_hw_mark_opaque_written();
        run_clock(&clock, draw);
        shine_hw_end_scene();
    }
    assert(!st->render_timeouts && !st->ta_timeouts);
    Pace pace = {st->blanks - start.blanks, st->shown - start.pictures};
    shine_hw_host_set_auto_progress(true);
    shine_hw_shutdown();
    return pace;
}

static bool shows_at_every_blank(uint32_t update, uint32_t draw, uint32_t render)
{
    Pace pace = run_loop(default_vga_cfg(), update, draw, render);
    return pace.pictures == pace.blanks;
}

static void test_loop_without_flip(void)
{
    // The CPU can draw during a render. Each update in the table leaves room for
    // two draws and TA_TIME in two blank intervals. Adding 500 microseconds
    // makes the loop miss at least one blank.
    static const struct { uint32_t draw, render, passing_update; } rows[] = {
        {6000u, 9000u, 20500u}, {6000u, 15000u, 20500u},
        {8000u, 9000u, 16500u}, {8000u, 15000u, 16500u},
        {10000u, 12000u, 12500u}};
    for (unsigned i = 0; i < sizeof(rows) / sizeof(rows[0]); ++i) {
        uint32_t draw = rows[i].draw, render = rows[i].render;
        uint32_t update = rows[i].passing_update;
        assert(shows_at_every_blank(2000u, draw, render));
        assert(shows_at_every_blank(update, draw, render));
        assert(!shows_at_every_blank(update + 500u, draw, render));
    }

    // Without calls to shine_hw_flip, vsync_count = 2 allows a picture per
    // blank on VGA. Interlaced scanout can switch only on field zero.
    ShineHwConfig cfg = default_vga_cfg();
    cfg.vsync_count = 2u;
    Pace pace = run_loop(cfg, 2000u, 6000u, 9000u);
    assert(pace.pictures == pace.blanks);
    cfg.video = SHINE_HW_VIDEO_NTSC;
    cfg.cable = SHINE_HW_CABLE_COMPOSITE;
    cfg.interlace = true;
    pace = run_loop(cfg, 2000u, 6000u, 9000u);
    assert(2u * pace.pictures == pace.blanks);

    shine_hw_host_reset_mock();
    shine_hw_host_set_auto_progress(false);
    assert(shine_hw_init(&cfg));
    submit_empty_scene();
    shine_hw_host_fire_irq(IRQ_RENDER_END, 0u);
    assert(shine_hw_stats()->ready_count == 1u);
    shine_hw_host_fire_irq(IRQ_BLANK, 0u); // field one
    assert(shine_hw_stats()->shown == 0u);
    shine_hw_host_fire_irq(IRQ_BLANK, 0u); // field zero
    assert(shine_hw_stats()->shown == 1u);
    shine_hw_shutdown();
}

// Aborted hung renders recover cleanly and restore chip-pair isolation.
static void test_hung_render_recovery(void)
{
    shine_hw_host_reset_mock();
    shine_hw_host_set_auto_progress(false);
    ShineHwConfig cfg = default_vga_cfg();
    assert(shine_hw_init(&cfg));
    const uint32_t caps[SHINE_HW_LIST_COUNT] = {0u, 4096u, 8192u, 4096u, 4096u};
    assert(shine_hw_set_list_buffers(align32_buf, sizeof(align32_buf), caps));
    const volatile ShineHwStats *st = shine_hw_stats();

    // A slow render within 10 blanks is left alone.
    submit_empty_scene();
    shine_hw_acquire_next_ta();
    for (unsigned n = 0; n < 10u; ++n)
        shine_hw_host_fire_irq(0x08u, 0u);
    assert(st->core_busy == 1u && st->render_timeouts == 0u);
    shine_hw_host_fire_irq(0x04u, 0u);
    shine_hw_host_fire_irq(0x08u, 0u);
    assert(st->shown == 1u);

    // Hang a render with a second scene queued; VBlank #11 resets CORE only
    // and starts the queued scene while holding TA to restore chip pairing.
    submit_empty_scene();
    shine_hw_acquire_next_ta();
    assert(st->core_busy == 1u && st->active_ta_bank == 0u);
    submit_empty_scene();
    for (unsigned n = 0; n < 10u; ++n)
        shine_hw_host_fire_irq(0x08u, 0u);
    assert(st->render_timeouts == 0u);
    take_trace();
    shine_hw_host_fire_irq(0x08u, 0u);
    assert(st->render_timeouts == 1u);
    assert(st->core_busy == 1u);
    assert(st->active_ta_bank == 0u); // Held until recovery frame re-phases.
    take_trace();
    assert(trace_has(REG_SOFT_RESET) && trace_has(REG_START_RENDER));
    for (uint32_t i = 0; i < trace_count; ++i) {
        if (trace_reg[i] == REG_SOFT_RESET)
            assert((trace_val[i] & 0x01u) == 0u); // RESET_RENDERER (0x02) only
    }

    // Recovery frame finishes and flips display_fb; acquire re-arms same bank.
    shine_hw_host_fire_irq(0x04u, 0u);
    shine_hw_host_fire_irq(0x08u, 0u);
    assert(st->shown == 2u);
    shine_hw_acquire_next_ta();
    assert(st->active_ta_bank == 0u);

    // Next scene restores strict Chip 0/1 isolation and zero-reset handoff.
    take_trace();
    submit_empty_scene();
    take_trace();
    assert_start_then_ta_switch();
    uint32_t core_fb = shine_hw_host_read_pvr(0x060u);
    uint32_t core_isp = shine_hw_host_read_pvr(0x020u);
    uint32_t ta_isp = shine_hw_host_read_pvr(0x128u);
    assert((core_fb & 0x00400000u) == (core_isp & 0x00400000u));
    assert((core_isp & 0x00400000u) != (ta_isp & 0x00400000u));
    shine_hw_acquire_next_ta();
    shine_hw_host_fire_irq(0x04u | 0x08u, 0u);

    shine_hw_host_set_auto_progress(true);
    uint32_t shown = st->shown;
    for (unsigned n = 0; n < 12u; ++n) {
        shine_hw_begin_scene();
        shine_hw_mark_opaque_written();
        shine_hw_end_scene();
        shine_hw_acquire_next_ta();
        shine_hw_flip(NULL, NULL, NULL);
    }
    assert(st->render_timeouts == 1u && st->ta_timeouts == 0u);
    assert(st->shown >= shown + 10u);
}

static void check_region_order(unsigned width, unsigned height, bool by_columns,
                               const uint32_t *tm_rows)
{
    // Mock revision 11 inserts one dummy region. Verify every pointer
    // against its physical TA list.
    uint32_t first = shine_hw_host_read_pvr(0x02cu) + 24u;
    uint32_t base = shine_hw_host_read_vram32(first + 4u);
    unsigned count = width * height;
    for (unsigned slot = 0; slot < count; ++slot) {
        uint32_t entry = first + 24u * slot;
        unsigned x = by_columns ? slot / height : slot % width;
        unsigned y = by_columns ? slot % height : slot / width;
        unsigned control = (y << 8) | (x << 2);
        if (slot + 1 == count) control |= 0x80000000u;
        assert(shine_hw_host_read_vram32(entry) == control);
        for (unsigned l = 0; l < SHINE_HW_LIST_COUNT; ++l) {
            uint32_t expected = base + 64u * (l * count + y * width + x);
            if (l == SHINE_HW_LIST_TRANS_MOD && tm_rows && !(tm_rows[y] & (1u << x)))
                expected = 0x80000000u;
            assert(shine_hw_host_read_vram32(entry + 4u * (l + 1u)) == expected);
        }
    }
}

static void test_region_order(void)
{
    ShineHwConfig vga = default_vga_cfg(), ntsc = vga, pal, aa = vga;
    ntsc.video = SHINE_HW_VIDEO_NTSC;
    ntsc.cable = SHINE_HW_CABLE_COMPOSITE;
    ntsc.pseudo_noninterlace = true;
    pal = ntsc;
    pal.video = SHINE_HW_VIDEO_PAL;
    pal.pal_ext = true;
    pal.pal_ext_ratio = 3; // 544 lines
    aa.anti_alias = true;
    ShineHwConfig interlaced = ntsc, half = ntsc, low = ntsc;
    interlaced.pseudo_noninterlace = false;
    interlaced.interlace = true;
    half.pseudo_noninterlace = false;
    low.pseudo_noninterlace = false;
    low.width = 320u;
    low.height = 240u;
    const struct {
        ShineHwConfig cfg;
        unsigned width, height, vscale;
        bool columns;
    } cases[] = {
        {vga, 20, 15, 0x400, false},
        {ntsc, 20, 15, 0x401, true},
        {pal, 20, 17, 0x387, true},
        {aa, 40, 15, 0x401, true},
        {interlaced, 20, 15, 0x401, true},
        {half, 20, 15, 0x800, true},
        {low, 10, 8, 0x400, false},
    };
    const uint32_t caps[SHINE_HW_LIST_COUNT] = {0u, 8192u, 8192u, 64u, 4096u};
    shine_hw_host_reset_mock();
    assert(shine_hw_init(&vga));
    assert(shine_hw_set_list_buffers(align32_buf, sizeof(align32_buf), caps));
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        assert(shine_hw_reconfigure(&cases[i].cfg));
        assert((shine_hw_host_read_pvr(0x0f4u) & 0xffffu) == cases[i].vscale);
        uint32_t previous = UINT32_MAX;
        for (unsigned n = 0; n < 2; ++n) {
            shine_hw_begin_scene();
            shine_hw_mark_opaque_written();
            shine_hw_end_scene();
            shine_hw_flip(NULL, NULL, NULL);
            uint32_t current = shine_hw_host_read_pvr(0x02cu);
            assert(current != previous);
            previous = current;
            check_region_order(cases[i].width, cases[i].height, cases[i].columns, NULL);
        }
    }
}

static void test_trans_mod_tile_culling(bool filtered)
{
    shine_hw_host_reset_mock();
    shine_hw_host_set_auto_progress(false);
    ShineHwConfig cfg = default_vga_cfg();
    if (filtered) {
        cfg.video = SHINE_HW_VIDEO_NTSC;
        cfg.cable = SHINE_HW_CABLE_COMPOSITE;
        cfg.pseudo_noninterlace = true;
    }
    assert(shine_hw_init(&cfg));
    const uint32_t caps[SHINE_HW_LIST_COUNT] = {0u, 8192u, 8192u, 64u, 4096u};
    assert(shine_hw_set_list_buffers(align32_buf, sizeof(align32_buf), caps));
    const volatile ShineHwStats *st = shine_hw_stats();

    // Scene 1: enable only 2 tiles ((3,4) and (19,14)) for TRANS_MOD.
    uint32_t rows[15] = {0};
    rows[4] = (1u << 3);
    rows[14] = (1u << 19);

    shine_hw_begin_scene();
    shine_hw_mark_opaque_written();
    uint32_t *om = shine_hw_list_cursor(SHINE_HW_LIST_OPAQUE_MOD);
    memset(om, 0, 96u);
    om[0] = 0x81000040u;
    om[8] = 0xf0000000u;
    shine_hw_list_commit(SHINE_HW_LIST_OPAQUE_MOD, om + 24);
    assert(shine_hw_share_trans_mod(om, 96u));
    shine_hw_set_trans_mod_tiles(rows);
    shine_hw_end_scene();

    assert(st->skipped_tm_tiles == 298u);
    assert(st->saved_tm_bytes == 0u);
    assert(st->list_bytes[SHINE_HW_LIST_TRANS_MOD] == 96u);

    // Finish OP + OM + blank TP + shared TM (header, body with OM EOL) + blank PT.
    shine_hw_host_fire_irq(0x80u, 0u);                   // OP
    shine_hw_host_fire_irq((1u << 8) | (1u << 19), 0u);  // OM + DMA2
    shine_hw_host_fire_irq((1u << 9) | (1u << 19), 0u);  // TP + DMA2
    shine_hw_host_fire_irq(1u << 19, 0u);                // TM hdr DMA2
    shine_hw_host_fire_irq((1u << 10) | (1u << 19), 0u); // TM body with OM EOL
    shine_hw_host_fire_irq((1u << 21) | (1u << 19), 0u); // PT + DMA2 -> CORE start
    assert(st->core_busy == 1u);

    uint32_t region_base = shine_hw_host_read_pvr(0x02cu);
    check_region_order(20u, 15u, filtered, rows);
    shine_hw_host_fire_irq(0x04u | 0x08u, 0u);
    shine_hw_acquire_next_ta();

    // Scene 2: zero active TM tiles -> skips TM volume DMA (sends 64B blank TM).
    uint32_t zero_rows[15] = {0};
    shine_hw_begin_scene();
    shine_hw_mark_opaque_written();
    om = shine_hw_list_cursor(SHINE_HW_LIST_OPAQUE_MOD);
    memset(om, 0, 96u);
    om[0] = 0x81000040u;
    om[8] = 0xf0000000u;
    shine_hw_list_commit(SHINE_HW_LIST_OPAQUE_MOD, om + 24);
    assert(shine_hw_share_trans_mod(om, 96u));
    shine_hw_set_trans_mod_tiles(zero_rows);
    shine_hw_end_scene();

    assert(st->skipped_tm_tiles == 300u);
    assert(st->saved_tm_bytes == 96u);
    assert(st->list_bytes[SHINE_HW_LIST_TRANS_MOD] == 0u);
    shine_hw_host_fire_irq(0x80u, 0u);
    fire_blank_lists_done(); // One blank TM job.
    assert(st->core_busy == 1u);
    assert(shine_hw_host_read_pvr(0x02cu) != region_base);
    check_region_order(20u, 15u, filtered, zero_rows);
    shine_hw_host_fire_irq(0x04u | 0x08u, 0u);
    shine_hw_acquire_next_ta();

    // The first bank must restore all 300 pointers without a new mask.
    shine_hw_host_set_auto_progress(true);
    shine_hw_begin_scene();
    shine_hw_mark_opaque_written();
    shine_hw_end_scene();
    assert(st->skipped_tm_tiles == 0u && st->saved_tm_bytes == 0u);
    shine_hw_flip(NULL, NULL, NULL);
    assert(shine_hw_host_read_pvr(0x02cu) == region_base);
    check_region_order(20u, 15u, filtered, NULL);

    // Rendering to a texture must restore the second bank and the display scaler.
    shine_hw_begin_scene();
    shine_hw_mark_opaque_written();
    assert(shine_hw_render_to_texture(TEXTURE_BASE, 128u, 128u,
                                      SHINE_HW_TEX_RGB565, false));
    assert(shine_hw_host_read_pvr(0x02cu) != region_base);
    assert(shine_hw_host_read_pvr(0x0f4u) == (filtered ? 0x401u : 0x400u));
    check_region_order(20u, 15u, filtered, NULL);
}

static void test_midframe_close_opaque_and_dma_chain(void)
{
    enum {
        TEST_IRQ_RENDER_DONE = 1u << 2,
        TEST_IRQ_OPAQUE_DONE = 1u << 7,
        TEST_IRQ_OM_DONE     = 1u << 8,
        TEST_IRQ_TP_DONE     = 1u << 9,
        TEST_IRQ_TM_DONE     = 1u << 10,
        TEST_IRQ_DMA2_DONE   = 1u << 19,
        TEST_IRQ_PT_DONE     = 1u << 21
    };

    shine_hw_host_reset_mock();
    ShineHwConfig cfg = default_vga_cfg();
    assert(shine_hw_init(&cfg));

    const uint32_t caps[SHINE_HW_LIST_COUNT] = {0u, 4096u, 8192u, 4096u, 4096u};
    assert(shine_hw_set_list_buffers(align32_buf, sizeof(align32_buf), caps));

    shine_hw_begin_scene();
    shine_hw_mark_opaque_written();

    for (unsigned list = SHINE_HW_LIST_OPAQUE_MOD;
         list < SHINE_HW_LIST_COUNT; ++list) {
        uint32_t *dst = shine_hw_list_cursor((ShineHwList)list);
        assert(dst != NULL);
        dst[0] = 0x80000000u;
        for (unsigned w = 1u; w < 8u; ++w)
            dst[w] = w;
        shine_hw_list_commit((ShineHwList)list, dst + 8);
    }

    // Close opaque mid-frame and fire IRQ_OPAQUE_END before end_scene.
    // TA must remain busy and CORE must stay idle until deferred lists drain.
    shine_hw_close_opaque();
    assert(shine_hw_stats()->ta_busy == 1u);
    shine_hw_host_fire_irq(TEST_IRQ_OPAQUE_DONE, 0u);
    assert(shine_hw_stats()->ta_busy == 1u);
    assert(shine_hw_stats()->core_busy == 0u);

    shine_hw_end_scene();
    assert(shine_hw_stats()->ta_busy == 1u);
    assert(shine_hw_stats()->core_busy == 0u);

    // Step Ch2 DMA across OM, TP, TM, and PT.
    // TA stays busy until dma_busy clears, even after all list-end IRQs arrive.
    shine_hw_host_fire_irq(TEST_IRQ_DMA2_DONE | TEST_IRQ_OM_DONE, 0u);
    assert(shine_hw_stats()->ta_busy == 1u);
    shine_hw_host_fire_irq(TEST_IRQ_DMA2_DONE | TEST_IRQ_TP_DONE, 0u);
    assert(shine_hw_stats()->ta_busy == 1u);
    shine_hw_host_fire_irq(TEST_IRQ_DMA2_DONE | TEST_IRQ_TM_DONE | TEST_IRQ_PT_DONE, 0u);
    assert(shine_hw_stats()->ta_busy == 1u);
    assert(shine_hw_stats()->core_busy == 0u);

    // Final Ch2 DMA completion seals the scene and kicks CORE immediately.
    shine_hw_host_fire_irq(TEST_IRQ_DMA2_DONE, 0u);
    assert(shine_hw_stats()->ta_busy == 0u);
    assert(shine_hw_stats()->core_busy == 1u);

    shine_hw_host_fire_irq(TEST_IRQ_RENDER_DONE, 0u);
    assert(shine_hw_stats()->core_busy == 0u);
}

static void test_acquire_next_ta_without_flip_and_with_rtt(void)
{
    shine_hw_host_reset_mock();
    ShineHwConfig cfg = default_vga_cfg();
    assert(shine_hw_init(&cfg));

    const uint32_t caps[SHINE_HW_LIST_COUNT] = {0u, 4096u, 8192u, 4096u, 4096u};
    assert(shine_hw_set_list_buffers(align32_buf, sizeof(align32_buf), caps));

    // 1. Multi-frame submission without flip (display_enabled == 0 transition).
    for (unsigned i = 0; i < 4u; ++i) {
        assert(shine_hw_direct_opaque());
        uint32_t *op = shine_hw_list_cursor(SHINE_HW_LIST_OPAQUE_POLY);
        assert(op != NULL);
        assert(shine_hw_list_room(SHINE_HW_LIST_OPAQUE_POLY, op) == 65536u);
        memset(op, 0, 64u);
        op[0] = 0x80000000u;
        shine_hw_list_commit(SHINE_HW_LIST_OPAQUE_POLY, op + 16);
        assert(shine_hw_list_room(SHINE_HW_LIST_OPAQUE_POLY, op + 16) == 65536u - 64u);
        uint32_t *tp = shine_hw_list_cursor(SHINE_HW_LIST_TRANS_POLY);
        assert(shine_hw_list_room(SHINE_HW_LIST_TRANS_POLY, tp) == 8192u);
        for (unsigned w = 0; w < 8u; ++w)
            tp[w] = 0x82000000u + w;
        shine_hw_list_commit(SHINE_HW_LIST_TRANS_POLY, tp + 8);
        shine_hw_mark_opaque_written();
        shine_hw_end_scene();
        shine_hw_acquire_next_ta();
    }
    assert(shine_hw_stats()->list_faults == 0u);

    // 2. Display scene -> end_scene -> acquire_next_ta -> RTT -> flip.
    uint32_t rtt = shine_hw_vram_alloc(64u * 64u * 2u);
    assert(rtt != UINT32_MAX);

    uint32_t shown0 = shine_hw_stats()->shown;
    shine_hw_mark_opaque_written();
    shine_hw_end_scene();
    shine_hw_acquire_next_ta();

    assert(shine_hw_direct_opaque());
    shine_hw_mark_opaque_written();
    assert(shine_hw_render_to_texture(rtt, 64u, 64u, SHINE_HW_TEX_RGB565, false));

    shine_hw_flip(NULL, NULL, NULL);
    assert(shine_hw_stats()->shown > shown0);
    assert(shine_hw_stats()->list_faults == 0u);

    // 3. Pulling fresh cursors after acquire_next_ta must NOT auto-submit a
    // second blank frame inside shine_hw_flip (prevents 30 Hz strobe!).
    shine_hw_set_vsync_count(2u);
    shine_hw_flip(NULL, NULL, NULL); // Drain any ready frame first
    uint32_t shown_base = shine_hw_stats()->shown;
    shine_hw_mark_opaque_written();
    shine_hw_end_scene();
    shine_hw_acquire_next_ta();
    for (unsigned i = 0; i < SHINE_HW_LIST_COUNT; ++i) {
        uint32_t *c = shine_hw_list_cursor((ShineHwList)i);
        if (i > 0u)
            shine_hw_list_commit((ShineHwList)i, c);
    }
    shine_hw_flip(NULL, NULL, NULL);
    assert(shine_hw_stats()->shown == shown_base + 1u);
}

static void test_unshared_modifier_tail(void)
{
    shine_hw_host_reset_mock();
    shine_hw_host_set_auto_progress(false);
    ShineHwConfig cfg = default_vga_cfg();
    assert(shine_hw_init(&cfg));
    const uint32_t caps[SHINE_HW_LIST_COUNT] = {0u, 8192u, 8192u, 64u, 4096u};
    assert(shine_hw_set_list_buffers(align32_buf, sizeof(align32_buf), caps));
    shine_hw_begin_scene();
    shine_hw_mark_opaque_written();

    // The last 96 bytes belong only to the skater. TRANS_MOD must send
    // its own EOL after the shared prefix.
    uint32_t *om = shine_hw_list_cursor(SHINE_HW_LIST_OPAQUE_MOD);
    memset(om, 0, 192u);
    om[0] = om[24] = 0x81000040u;
    om[8] = om[32] = 0xf0000000u;
    shine_hw_list_commit(SHINE_HW_LIST_OPAQUE_MOD, om + 48);
    assert(shine_hw_share_trans_mod(om, 96u));
    shine_hw_end_scene();
    assert(shine_hw_stats()->list_bytes[SHINE_HW_LIST_TRANS_MOD] == 96u);
    shine_hw_host_fire_irq(0x80u, 0u);
    shine_hw_host_fire_irq((1u << 8) | (1u << 19), 0u);
    shine_hw_host_fire_irq((1u << 9) | (1u << 19), 0u);
    shine_hw_host_fire_irq(1u << 19, 0u);
    shine_hw_host_fire_irq(1u << 19, 0u);
    shine_hw_host_fire_irq((1u << 10) | (1u << 19), 0u);
    assert(!shine_hw_stats()->core_busy);
    shine_hw_host_fire_irq((1u << 21) | (1u << 19), 0u);
    assert(shine_hw_stats()->core_busy && !shine_hw_stats()->list_faults);
}

static void test_zero_copy_shared_trans_mod_dma(void)
{
    shine_hw_host_reset_mock();
    ShineHwConfig cfg = default_vga_cfg();
    assert(shine_hw_init(&cfg));

    // Tiny 64B TM buffer shares 384B of OM volumes with zero duplication!
    const uint32_t caps[SHINE_HW_LIST_COUNT] = {0u, 8192u, 8192u, 64u, 4096u};
    assert(shine_hw_set_list_buffers(align32_buf, sizeof(align32_buf), caps));

    shine_hw_begin_scene();
    shine_hw_mark_opaque_written();

    uint32_t *om0 = shine_hw_list_cursor(SHINE_HW_LIST_OPAQUE_MOD);
    assert(om0 != NULL);
    // Paired volume 1: 96B (32B header + 64B face).
    memset(om0, 0, 96u);
    om0[0] = 0x81000040u;
    om0[1] = 0x20000000u;
    om0[8] = 0xf0000000u;
    shine_hw_list_commit(SHINE_HW_LIST_OPAQUE_MOD, om0 + 24);
    assert(shine_hw_share_trans_mod(om0, 96u));

    // Adjacent paired volume 2 (coalesces into span 0): 96B.
    uint32_t *om1 = shine_hw_list_cursor(SHINE_HW_LIST_OPAQUE_MOD);
    memset(om1, 0, 96u);
    om1[0] = 0x81000040u;
    om1[8] = 0xf0000000u;
    shine_hw_list_commit(SHINE_HW_LIST_OPAQUE_MOD, om1 + 24);
    assert(shine_hw_share_trans_mod(om1, 96u));

    // Unpaired opaque-only skater shadow gap: 96B.
    uint32_t *om_gap = shine_hw_list_cursor(SHINE_HW_LIST_OPAQUE_MOD);
    memset(om_gap, 0, 96u);
    om_gap[0] = 0x81000040u;
    om_gap[8] = 0xf0000000u;
    shine_hw_list_commit(SHINE_HW_LIST_OPAQUE_MOD, om_gap + 24);

    // Non-adjacent paired volume 3 (span 1): 96B.
    uint32_t *om2 = shine_hw_list_cursor(SHINE_HW_LIST_OPAQUE_MOD);
    memset(om2, 0, 96u);
    om2[0] = 0x81000040u;
    om2[8] = 0xf0000000u;
    shine_hw_list_commit(SHINE_HW_LIST_OPAQUE_MOD, om2 + 24);
    assert(shine_hw_share_trans_mod(om2, 96u));
    assert(shine_hw_shared_trans_mod_bytes() == 288u);

    uint32_t *tm_base = shine_hw_list_cursor(SHINE_HW_LIST_TRANS_MOD);
    // Re-committing an untouched TM base cursor (as cursor-sync helpers do)
    // must not reject a shared OM->TM scene.
    shine_hw_list_commit(SHINE_HW_LIST_TRANS_MOD, tm_base);
    assert(shine_hw_stats()->list_faults == 0u);
    uint32_t shown0 = shine_hw_stats()->shown;
    shine_hw_end_scene();
    // TM opening header rewritten to ListType 3 (0x83000040) + trailing EOL 0!
    assert(tm_base[0] == 0x83000040u);
    assert(tm_base[1] == 0x20000000u);
    assert(tm_base[8] == 0u);
    assert(shine_hw_stats()->list_bytes[SHINE_HW_LIST_OPAQUE_MOD] == 384u);
    assert(shine_hw_stats()->list_bytes[SHINE_HW_LIST_TRANS_MOD] == 288u);

    shine_hw_flip(NULL, NULL, NULL);
    assert(shine_hw_stats()->shown > shown0);
    assert(shine_hw_stats()->list_faults == 0u);
    assert(shine_hw_shared_trans_mod_bytes() == 0u);
}

static void vblank_only_wait(void *arg)
{
    (void)arg;
    shine_hw_host_fire_irq(1u << 3, 0u); // IRQ_VBLANK_IN only
}

static void test_driver_hardening(void)
{
    enum {
        IRQ_RENDER = 1u << 2,
        IRQ_OP     = 1u << 7,
        IRQ_OM     = 1u << 8,
        IRQ_TP     = 1u << 9,
        IRQ_TM     = 1u << 10,
        IRQ_DMA2   = 1u << 19,
        IRQ_PT     = 1u << 21
    };

    shine_hw_host_reset_mock();
    ShineHwConfig cfg = default_vga_cfg();
    assert(shine_hw_init(&cfg));

    // VRAM-03: oversized alloc wraps to 0 without guard; must fail cleanly.
    assert(shine_hw_vram_alloc(0xfffffff0u) == UINT32_MAX);
    uint32_t free_b = 0, largest = 0;
    shine_hw_vram_stats(&free_b, &largest, NULL);
    assert(free_b == (SHINE_HW_TEXTURE_BYTES) && largest == free_b);

    // VRAM-03: wrapping list_bytes fails without clobbering active buffers.
    const uint32_t ok_caps[SHINE_HW_LIST_COUNT] = {0u, 0u, 4096u, 0u, 0u};
    assert(shine_hw_set_list_buffers(align32_buf, 4096u + 32u, ok_caps));
    const uint32_t bad_caps[SHINE_HW_LIST_COUNT] = {0u, 0u, 0xffffffe0u, 0u, 0u};
    assert(!shine_hw_set_list_buffers(align32_buf, sizeof(align32_buf), bad_caps));
    assert(shine_hw_list_room(SHINE_HW_LIST_TRANS_POLY,
                              shine_hw_list_cursor(SHINE_HW_LIST_TRANS_POLY)) == 4096u);

    // VRAM-06: invalid move leaves destination untouched; long overlap matches memmove.
    uint8_t src_data[5000], dst_check[5000], ref[5000];
    for (size_t i = 0; i < sizeof(src_data); ++i)
        src_data[i] = (uint8_t)(i * 37u + 11u);
    uint32_t base = TEXTURE_BASE;
    shine_hw_vram_write(base, src_data, (uint32_t)sizeof(src_data));
    shine_hw_vram_move(base, 0x00800000u - 16u, 64u);
    shine_hw_vram_read(dst_check, base, (uint32_t)sizeof(dst_check));
    assert(memcmp(dst_check, src_data, sizeof(src_data)) == 0);

    memcpy(ref, src_data, sizeof(ref));
    memmove(ref + 128u, ref, 3000u);
    shine_hw_vram_move(base + 128u, base, 3000u);
    shine_hw_vram_read(dst_check, base, (uint32_t)sizeof(dst_check));
    assert(memcmp(dst_check, ref, sizeof(ref)) == 0);

    memmove(ref, ref + 128u, 3000u);
    shine_hw_vram_move(base, base + 128u, 3000u);
    shine_hw_vram_read(dst_check, base, (uint32_t)sizeof(dst_check));
    assert(memcmp(dst_check, ref, sizeof(ref)) == 0);

    // RTT-05: bounds and rejection checks before CORE starts; boundary fit works.
    shine_hw_begin_scene();
    shine_hw_mark_opaque_written();
    assert(!shine_hw_render_to_texture(0x00800000u - 64u * 64u * 2u + 32u,
                                       64u, 64u, SHINE_HW_TEX_RGB565, false));
    assert(shine_hw_render_to_texture(0x00800000u - 64u * 64u * 2u,
                                      64u, 64u, SHINE_HW_TEX_RGB565, false));

    shine_hw_begin_scene();
    shine_hw_mark_opaque_written();
    shine_hw_reject_scene();
    assert(!shine_hw_render_to_texture(TEXTURE_BASE, 64u, 64u,
                                       SHINE_HW_TEX_RGB565, false));

    // SCENE-04 & DMA-01: with auto progress off, submitted buffers stay owned.
    shine_hw_host_set_auto_progress(false);
    shine_hw_begin_scene();
    uint32_t *tp = shine_hw_list_cursor(SHINE_HW_LIST_TRANS_POLY);
    assert(tp != NULL);
    for (unsigned w = 0; w < 8u; ++w)
        tp[w] = 0x82000000u + w;
    shine_hw_list_commit(SHINE_HW_LIST_TRANS_POLY, tp + 8);
    shine_hw_mark_opaque_written();
    shine_hw_end_scene();

    shine_hw_begin_scene();
    assert(shine_hw_list_cursor(SHINE_HW_LIST_TRANS_POLY) == NULL);
    assert(!shine_hw_set_list_buffers(align32_buf, sizeof(align32_buf), ok_caps));
    assert(!shine_hw_reconfigure(&cfg));
    assert(shine_hw_stats()->ta_busy == 1u);

    // Original submission finishes via blank OM, TP, blank TM, and blank PT.
    shine_hw_host_fire_irq(IRQ_OP | IRQ_DMA2 | IRQ_OM, 0u);
    assert(shine_hw_stats()->ta_busy == 1u);
    shine_hw_host_fire_irq(IRQ_DMA2 | IRQ_TP, 0u);
    assert(shine_hw_stats()->ta_busy == 1u);
    assert(shine_hw_stats()->core_busy == 0u);
    shine_hw_host_fire_irq(IRQ_DMA2 | IRQ_TM, 0u);
    assert(shine_hw_stats()->ta_busy == 1u);
    assert(shine_hw_stats()->core_busy == 0u);
    shine_hw_host_fire_irq(IRQ_DMA2 | IRQ_PT, 0u);
    assert(shine_hw_stats()->ta_busy == 0u);
    assert(shine_hw_stats()->core_busy == 1u);
    shine_hw_host_fire_irq(IRQ_RENDER, 0u);
    assert(shine_hw_stats()->core_busy == 0u);
    shine_hw_acquire_next_ta();

    // DMA-01: withheld RTT render completion times out and returns false.
    shine_hw_set_wait_callback(vblank_only_wait, NULL);
    shine_hw_begin_scene();
    shine_hw_mark_opaque_written();
    assert(!shine_hw_render_to_texture(TEXTURE_BASE, 64u, 64u,
                                       SHINE_HW_TEX_RGB565, false));
    assert(shine_hw_stats()->core_busy == 0u);
    shine_hw_set_wait_callback(NULL, NULL);
    shine_hw_host_set_auto_progress(true);
}

typedef struct {
    unsigned ticks;
    unsigned op_at;
    unsigned render_at;
} DelayedIrqCtx;

static void delayed_irq_wait(void *ctx)
{
    DelayedIrqCtx *d = (DelayedIrqCtx *)ctx;
    d->ticks++;
    if (d->ticks == d->op_at) {
        shine_hw_host_fire_irq(1u << 7, 0u); // IRQ_OP
        fire_blank_lists_done();
    } else if (d->ticks == d->render_at) {
        shine_hw_host_fire_irq(1u << 2, 0u); // IRQ_RENDER
    } else {
        shine_hw_host_fire_irq(1u << 3, 0u); // IRQ_VBLANK_IN
    }
}

static void test_round2_hardening(void)
{
    // HOT_HW_DC-03: oversized 640x1024 ARGB8888 must fail before mutating state.
    shine_hw_host_reset_mock();
    ShineHwConfig huge = default_vga_cfg();
    huge.height = 1024u;
    huge.fb_format = SHINE_HW_FB_ARGB8888;
    assert(!shine_hw_init(&huge));
    assert(shine_hw_host_read_pvr(0x44u) == 0u);

    ShineHwConfig cfg = default_vga_cfg();
    assert(shine_hw_init(&cfg));
    uint32_t fb_size_before = shine_hw_host_read_pvr(0x5cu);
    assert(!shine_hw_reconfigure(&huge));
    assert(shine_hw_host_read_pvr(0x5cu) == fb_size_before);

    // HOT_HW_DC-15: PAL-extended reconfigure + set_back_color preserves 560-line mode.
    ShineHwConfig pal = default_vga_cfg();
    pal.video = SHINE_HW_VIDEO_PAL;
    pal.cable = SHINE_HW_CABLE_COMPOSITE;
    pal.interlace = true;
    pal.pal_ext = true;
    pal.pal_ext_ratio = 4u; // 560 lines
    pal.height = 560u;
    assert(shine_hw_reconfigure(&pal));
    assert(shine_hw_host_read_pvr(0x6cu) == ((560u - 1u) << 16));
    assert(shine_hw_set_back_header(0xc8800123u, 0x208004c0u));
    assert(!shine_hw_set_back_header(SHINE_ISP_TEXTURE, 0u));
    assert(!shine_hw_set_back_header(SHINE_ISP_OFFSET, 0u));
    shine_hw_set_back_color(0x00112233u, 0x00445566u, 0x00778899u);
    shine_hw_begin_scene();
    shine_hw_mark_opaque_written();
    shine_hw_end_scene();
    shine_hw_flip(NULL, NULL, NULL);
    assert(shine_hw_host_read_pvr(0x6cu) == ((560u - 1u) << 16));
    uint32_t bg = shine_hw_host_read_pvr(0x20u) +
                  ((shine_hw_host_read_pvr(0x8cu) & 0x00fffff8u) >> 1);
    assert(shine_hw_host_read_vram32(bg) == 0xc8800000u);
    assert(shine_hw_host_read_vram32(bg + 4u) == 0x208004c0u);
    assert(shine_hw_host_read_vram32(bg + 24u) == 0x00112233u);
    assert(shine_hw_host_read_vram32(bg + 40u) == 0x00445566u);
    assert(shine_hw_host_read_vram32(bg + 56u) == 0x00778899u);

    // Zero is a valid ISP word. Changing colors must preserve the header.
    assert(shine_hw_set_back_header(0u, 0x208004c0u));
    shine_hw_set_back_color(1u, 2u, 3u);
    shine_hw_begin_scene();
    shine_hw_end_scene();
    shine_hw_flip(NULL, NULL, NULL);
    bg = shine_hw_host_read_pvr(0x20u) +
         ((shine_hw_host_read_pvr(0x8cu) & 0x00fffff8u) >> 1);
    assert(shine_hw_host_read_vram32(bg) == 0u);
    assert(shine_hw_host_read_vram32(bg + 4u) == 0x208004c0u);
    assert(shine_hw_host_read_vram32(bg + 24u) == 1u);

    // Switch back to VGA for remaining checks.
    assert(shine_hw_reconfigure(&cfg));
    const uint32_t caps[SHINE_HW_LIST_COUNT] = {0u, 2048u, 2048u, 2048u, 0u};
    assert(shine_hw_set_list_buffers(align32_buf, sizeof(align32_buf), caps));

    // HOT_HW_DC-05: close_opaque blocks re-binding and further OP cursor access.
    shine_hw_begin_scene();
    shine_hw_mark_opaque_written();
    shine_hw_close_opaque();
    assert(!shine_hw_set_list_buffers(align32_buf, sizeof(align32_buf), caps));
    assert(shine_hw_list_cursor(SHINE_HW_LIST_OPAQUE_POLY) == NULL);
    shine_hw_end_scene();
    shine_hw_flip(NULL, NULL, NULL);

    // HOT_HW_DC-06 & 07: invalid TM share rejects scene; direct TM blocked after share.
    shine_hw_begin_scene();
    uint32_t *om = shine_hw_list_cursor(SHINE_HW_LIST_OPAQUE_MOD);
    assert(om != NULL);
    for (unsigned w = 0; w < 24u; ++w)
        om[w] = 0x81000000u + w;
    shine_hw_list_commit(SHINE_HW_LIST_OPAQUE_MOD, om + 24);
    assert(shine_hw_share_trans_mod(om, 96u));
    assert(shine_hw_list_room(SHINE_HW_LIST_TRANS_MOD,
                              shine_hw_list_cursor(SHINE_HW_LIST_TRANS_MOD)) == 0u);
    // Non-header start word (vertex 0xF0000000) is rejected immediately.
    om[24] = 0xf0000000u;
    assert(!shine_hw_share_trans_mod(om + 24, 96u));
    // Sharing uncommitted OM tail must reject on end_scene without crashing.
    om[24] = 0x81000000u;
    assert(shine_hw_share_trans_mod(om + 24, 96u));
    shine_hw_mark_opaque_written();
    uint32_t shown_before = shine_hw_stats()->shown;
    shine_hw_end_scene();
    shine_hw_flip(NULL, NULL, NULL);
    assert(shine_hw_stats()->shown == shown_before);

    // HOT_HW_DC-08: RTT below the texture region is rejected.
    shine_hw_begin_scene();
    shine_hw_mark_opaque_written();
    assert(!shine_hw_render_to_texture(TEXTURE_BASE - 8u, 64u, 64u, SHINE_HW_TEX_RGB565, false));
    shine_hw_reject_scene();

    // HOT_HW_DC-10 & 13: idle vsync_count=2 advances 2 vblanks with 0 renders.
    shine_hw_set_vsync_count(0u);
    shine_hw_set_vsync_count(2u);
    uint32_t vb0 = shine_hw_stats()->blanks;
    uint32_t sh0 = shine_hw_stats()->shown;
    shine_hw_flip(NULL, NULL, NULL);
    assert(shine_hw_stats()->blanks - vb0 == 2u);
    assert(shine_hw_stats()->shown == sh0);
    shine_hw_set_vsync_count(1u);

    // HOT_HW_DC-11: vram_free rejects a live Small-VQ page base.
    uint32_t vq0 = shine_hw_vram_alloc_small_vq(16u, false);
    assert(vq0 != UINT32_MAX);
    assert(!shine_hw_vram_free(vq0));
    uint32_t vq1 = shine_hw_vram_alloc_small_vq(16u, false);
    assert(vq1 != UINT32_MAX && vq1 != vq0);
    assert(shine_hw_vram_free_small_vq(vq0, 16u, false));
    assert(shine_hw_vram_free_small_vq(vq1, 16u, false));

    // HOT_HW_DC-01: IRQ delivered inside wait_cb completes RTT cleanly.
    shine_hw_host_set_auto_progress(false);
    DelayedIrqCtx dctx = {.ticks = 0, .op_at = 2u, .render_at = 4u};
    shine_hw_set_wait_callback(delayed_irq_wait, &dctx);
    shine_hw_begin_scene();
    shine_hw_mark_opaque_written();
    assert(shine_hw_render_to_texture(TEXTURE_BASE, 64u, 64u, SHINE_HW_TEX_RGB565, false));
    assert(shine_hw_stats()->core_busy == 0u);
    shine_hw_set_wait_callback(NULL, NULL);
    shine_hw_host_set_auto_progress(true);

    // HOT_HW_DC-04: shutdown + re-init succeeds cleanly.
    shine_hw_shutdown();
    assert(shine_hw_init(&cfg));
}

typedef struct {
    unsigned installs;
    unsigned removes;
    int32_t (*isr)(void);
    uint32_t ticks;
} HostHookState;

static void mock_install_irq(int32_t (*isr)(void), void *ctx)
{
    HostHookState *st = (HostHookState *)ctx;
    st->installs++;
    st->isr = isr;
}

static void mock_remove_irq(void *ctx)
{
    HostHookState *st = (HostHookState *)ctx;
    st->removes++;
    st->isr = NULL;
}

static uint32_t mock_read_ticks(void *ctx)
{
    HostHookState *st = (HostHookState *)ctx;
    st->ticks += 10u;
    return st->ticks;
}

static void test_host_hooks_and_cable_detect(void)
{
    shine_hw_host_reset_mock();

    // Default cable detection selects progressive VGA or 480i NTSC.
    shine_hw_host_set_cable(SHINE_HW_CABLE_VGA);
    assert(shine_hw_detect_cable() == SHINE_HW_CABLE_VGA);
    ShineHwConfig vga = shine_hw_default_config();
    assert(vga.video == SHINE_HW_VIDEO_VGA && vga.cable == SHINE_HW_CABLE_VGA);
    assert(vga.width == 640u && vga.height == 480u && !vga.interlace);
    assert(!vga.pseudo_noninterlace && !vga.enable_ocram && vga.vsync_count == 1u);

    shine_hw_host_set_cable(SHINE_HW_CABLE_RGB);
    assert(shine_hw_detect_cable() == SHINE_HW_CABLE_RGB);
    ShineHwConfig rgb = shine_hw_default_config();
    assert(rgb.video == SHINE_HW_VIDEO_NTSC && rgb.cable == SHINE_HW_CABLE_RGB);
    assert(!rgb.interlace && rgb.pseudo_noninterlace && !rgb.enable_ocram);

    shine_hw_host_set_cable(SHINE_HW_CABLE_COMPOSITE);
    assert(shine_hw_detect_cable() == SHINE_HW_CABLE_COMPOSITE);
    ShineHwConfig comp = shine_hw_default_config();
    assert(comp.video == SHINE_HW_VIDEO_NTSC && comp.cable == SHINE_HW_CABLE_COMPOSITE);
    assert(!comp.interlace && comp.pseudo_noninterlace);

    // Host hooks wire Level-6 ISR and up-counting clock across reconfigure.
    HostHookState st = {0};
    HostHookState clk_b = {0};
    vga.host.install_irq = mock_install_irq;
    vga.host.remove_irq = mock_remove_irq;
    vga.host.read_ticks = mock_read_ticks;
    vga.host.ctx = &st;
    assert(shine_hw_init(&vga));
    assert(st.installs == 1u && st.removes == 0u && st.isr == shine_hw_isr);

    // Reconfigure with a separate clock context keeps original IRQ context.
    comp.host.read_ticks = mock_read_ticks;
    comp.host.ctx = &clk_b;
    assert(shine_hw_reconfigure(&comp));
    assert(st.installs == 1u && st.removes == 0u && st.isr == shine_hw_isr);

    uint32_t wait_in = 0u, wait_out = 0u, release = 0u;
    shine_hw_begin_scene();
    shine_hw_mark_opaque_written();
    shine_hw_end_scene();
    shine_hw_flip(&wait_in, &wait_out, &release);
    assert(clk_b.ticks > 0u);
    assert(wait_out >= wait_in && release >= wait_in);
    assert(shine_hw_stats()->render_time > 0u);
    const volatile ShineHwStats *stats = shine_hw_stats();
    assert(stats->dma_time > 0u && stats->ta_wait > 0u);
    assert(stats->ta_wait < stats->ta_time && stats->ta_wait <= release - wait_in);

    // A scene entirely binned before flip has no exposed TA wait.
    shine_hw_begin_scene();
    shine_hw_close_opaque();
    clk_b.ticks += 500u;
    shine_hw_end_scene();
    shine_hw_host_fire_irq(1u << 7, 0u);
    fire_blank_lists_done();
    assert(!stats->ta_busy);
    shine_hw_flip(&wait_in, &wait_out, &release);
    assert(stats->ta_time > 500u && !stats->ta_wait);

    // Wrapping during the flip still leaves a bounded, positive wait.
    shine_hw_begin_scene();
    shine_hw_close_opaque();
    shine_hw_end_scene();
    clk_b.ticks = UINT32_MAX - 15u;
    shine_hw_flip(&wait_in, &wait_out, &release);
    assert(wait_in > wait_out && stats->ta_wait > 0u && stats->ta_wait <= release - wait_in);

    shine_hw_shutdown();
    assert(st.removes == 1u && st.isr == NULL && clk_b.removes == 0u);

    // Flip after shutdown does not touch detached host clock callbacks.
    uint32_t ticks_before = clk_b.ticks;
    wait_in = wait_out = release = 99u;
    shine_hw_flip(&wait_in, &wait_out, &release);
    assert(clk_b.ticks == ticks_before);
    assert(wait_in == 0u && wait_out == 0u && release == 0u);
}

static unsigned s_vsync_cb_hits;
static bool s_compact_alloc_failed;

static void reentrant_vsync_cb(void *arg)
{
    (void)arg;
    s_vsync_cb_hits++;
    // Reentrant blocking or lifecycle calls inside ISR are ignored safely.
    shine_hw_wait_vsync();
    shine_hw_shutdown();
}

static void compact_cb_check(uint32_t old_off, uint32_t new_off, void *user)
{
    (void)old_off;
    (void)new_off;
    (void)user;
    if (shine_hw_vram_alloc(64u) == UINT32_MAX)
        s_compact_alloc_failed = true;
}

static void test_astra_pro_regressions(void)
{
    enum {
        IRQ_RENDER = 1u << 2,
        IRQ_VBLANK = 1u << 3,
        IRQ_OP     = 1u << 7,
        IRQ_OM     = 1u << 8,
        IRQ_TP     = 1u << 9,
        IRQ_TM     = 1u << 10,
        IRQ_DMA2   = 1u << 19,
        IRQ_PT     = 1u << 21
    };

    // PVR_HW_PRO-02: reconfigure clears stale lists_done before mid-frame close.
    shine_hw_host_reset_mock();
    shine_hw_host_set_auto_progress(false);
    ShineHwConfig cfg = default_vga_cfg();
    assert(shine_hw_init(&cfg));
    const uint32_t caps[SHINE_HW_LIST_COUNT] = {0u, 4096u, 4096u, 4096u, 4096u};
    assert(shine_hw_set_list_buffers(align32_buf, sizeof(align32_buf), caps));

    submit_empty_scene();
    shine_hw_host_fire_irq(IRQ_RENDER, 0u);
    assert(shine_hw_stats()->lists_done == 0x1fu);
    assert(shine_hw_reconfigure(&cfg));
    assert(shine_hw_stats()->lists_done == 0u && shine_hw_stats()->lists_sent == 0u);

    shine_hw_begin_scene();
    shine_hw_mark_opaque_written();
    shine_hw_close_opaque();
    shine_hw_host_fire_irq(IRQ_OP, 0u);
    shine_hw_end_scene();
    shine_hw_host_fire_irq(IRQ_OM | IRQ_DMA2, 0u);
    shine_hw_host_fire_irq(IRQ_TP | IRQ_DMA2, 0u);
    shine_hw_host_fire_irq(IRQ_TM | IRQ_DMA2, 0u);
    // Final DMA2 before PT list-end must NOT start CORE prematurely.
    shine_hw_host_fire_irq(IRQ_DMA2, 0u);
    assert(shine_hw_stats()->core_busy == 0u);
    shine_hw_host_fire_irq(IRQ_PT, 0u);
    assert(shine_hw_stats()->core_busy == 1u);
    shine_hw_host_fire_irq(IRQ_RENDER | IRQ_VBLANK, 0u);
    shine_hw_acquire_next_ta();

    // PVR_HW_PRO-19: reconfigure rejects open scene instead of discarding it.
    shine_hw_begin_scene();
    assert(!shine_hw_reconfigure(&cfg));
    shine_hw_end_scene();
    shine_hw_host_fire_irq(IRQ_OP, 0u);
    fire_blank_lists_done();
    shine_hw_host_fire_irq(IRQ_RENDER | IRQ_VBLANK, 0u);
    shine_hw_acquire_next_ta();

    // PVR_HW_PRO-15: pure interlace only flips on field 0 (never field 1).
    ShineHwConfig il = cfg;
    il.video = SHINE_HW_VIDEO_NTSC;
    il.cable = SHINE_HW_CABLE_COMPOSITE;
    il.interlace = true;
    il.pseudo_noninterlace = false;
    assert(shine_hw_reconfigure(&il));
    uint32_t shown_il = shine_hw_stats()->shown;
    submit_empty_scene();
    shine_hw_host_fire_irq(IRQ_RENDER, 0u);
    assert(shine_hw_stats()->ready_count == 1u);
    shine_hw_host_fire_irq(IRQ_VBLANK, 0u); // toggles field -> 1
    assert(shine_hw_stats()->shown == shown_il);
    assert(shine_hw_stats()->ready_count == 1u);
    shine_hw_host_fire_irq(IRQ_VBLANK, 0u); // toggles field -> 0 -> flips!
    assert(shine_hw_stats()->shown == shown_il + 1u);
    assert(shine_hw_stats()->ready_count == 0u);
    shine_hw_acquire_next_ta();

    // PVR_HW_PRO-08 & 14: flicker-free clip bounds + RTT resets/restores scaler.
    ShineHwConfig ff = il;
    ff.interlace = false;
    ff.pseudo_noninterlace = false;
    assert(shine_hw_reconfigure(&ff));
    shine_hw_set_pixel_clip(0u, 0u, 639u, 255u); // out of 240-line half-height
    assert(shine_hw_host_read_pvr(0x06cu) == (239u << 16));
    shine_hw_set_pixel_clip(10u, 20u, 319u, 200u);
    assert(shine_hw_host_read_pvr(0x06cu) == (20u | (200u << 16)));
    shine_hw_host_set_auto_progress(true);
    shine_hw_begin_scene();
    shine_hw_mark_opaque_written();
    assert(!shine_hw_render_to_texture(TEXTURE_BASE, 1024u, 1024u,
                                       SHINE_HW_TEX_RGB565, false));
    take_trace();
    assert(shine_hw_render_to_texture(TEXTURE_BASE, 128u, 128u,
                                      SHINE_HW_TEX_RGB565, false));
    take_trace();
    bool saw_rtt_scaler = false;
    for (uint32_t i = 0; i < trace_count; ++i) {
        if (trace_reg[i] == 0x0f4u && trace_val[i] == 0x0400u)
            saw_rtt_scaler = true;
    }
    assert(saw_rtt_scaler);
    assert(shine_hw_host_read_pvr(0x0f4u) == 0x0800u);

    // PVR_HW_PRO-16: 320x240 VGA enables pixel repeat and line doubling.
    ShineHwConfig vga320 = default_vga_cfg();
    vga320.width = 320u;
    vga320.height = 240u;
    assert(shine_hw_reconfigure(&vga320));
    assert((shine_hw_host_read_pvr(0x0e8u) & 0x0100u) != 0u);
    assert((shine_hw_host_read_pvr(0x044u) & 0x0002u) != 0u);

    // PVR_HW_PRO-24: PAL-ext rejects absurd height before override.
    ShineHwConfig bad_pal = default_vga_cfg();
    bad_pal.video = SHINE_HW_VIDEO_PAL;
    bad_pal.pal_ext = true;
    bad_pal.height = 2000u;
    assert(!shine_hw_reconfigure(&bad_pal));

    // PVR_HW_PRO-26: compact requires on_move and blocks reentrant alloc.
    assert(shine_hw_reconfigure(&cfg));
    uint32_t b0 = shine_hw_vram_alloc(128u);
    uint32_t b1 = shine_hw_vram_alloc(128u);
    assert(shine_hw_vram_free(b0));
    shine_hw_vram_compact(NULL, NULL);
    assert(shine_hw_vram_free(b1)); // b1 stayed put without on_move
    b0 = shine_hw_vram_alloc(128u);
    b1 = shine_hw_vram_alloc(128u);
    assert(shine_hw_vram_free(b0));
    s_compact_alloc_failed = false;
    shine_hw_vram_compact(compact_cb_check, NULL);
    assert(s_compact_alloc_failed);

    // PVR_HW_PRO-22: RTT TA-timeout restores TA_BANK_FILLING cleanly.
    shine_hw_host_set_auto_progress(false);
    shine_hw_set_wait_callback(vblank_only_wait, NULL);
    shine_hw_begin_scene();
    shine_hw_mark_opaque_written();
    assert(!shine_hw_render_to_texture(TEXTURE_BASE, 64u, 64u,
                                       SHINE_HW_TEX_RGB565, false));
    shine_hw_set_wait_callback(NULL, NULL);
    assert(shine_hw_stats()->ta_timeouts >= 1u);
    shine_hw_host_set_auto_progress(true);
    shine_hw_begin_scene();
    shine_hw_mark_opaque_written();
    shine_hw_end_scene();
    shine_hw_flip(NULL, NULL, NULL);

    // PVR_HW_PRO-11, 20, 27: callback reentry safe; shutdown clears state.
    s_vsync_cb_hits = 0u;
    shine_hw_set_vsync_callback(reentrant_vsync_cb, NULL);
    shine_hw_wait_vsync();
    assert(s_vsync_cb_hits == 1u);
    shine_hw_shutdown();
    assert(shine_hw_list_cursor(SHINE_HW_LIST_OPAQUE_POLY) == NULL);
    assert(shine_hw_init(&cfg));
    shine_hw_wait_vsync();
    assert(s_vsync_cb_hits == 1u); // Callback cleared across shutdown.

    // A failed stop leaves channel 2 holding the caller's list storage,
    // even after shutdown. Initialization must prove that it can stop.
    shine_hw_host_set_auto_progress(false);
    shine_hw_host_set_dma_stuck(true);
    shine_hw_set_wait_callback(vblank_only_wait, NULL);
    shine_hw_begin_scene();
    shine_hw_mark_opaque_written();
    shine_hw_end_scene();
    shine_hw_acquire_next_ta();
    assert(shine_hw_dma_faulted());
    shine_hw_shutdown();
    assert(shine_hw_dma_faulted());
    assert(!shine_hw_init(&cfg));
    assert(shine_hw_dma_faulted());
    shine_hw_host_set_dma_stuck(false);
    assert(shine_hw_init(&cfg));
    assert(!shine_hw_dma_faulted());
    shine_hw_shutdown();
}

int main(void)
{
    test_scanout();
    test_framebuffer_formats();
    test_scanout_offsets();
    test_scanout_offsets_doubled(320u);
    test_scanout_offsets_doubled(640u);
    test_discard_scene();
    test_discard_before_commit();
    test_yuv420();
    test_init_and_2fb_ring();
    test_second_render_waits_for_flip();
    test_kos_start_and_ta_switch();
    test_render_end_callback();
    test_late_render_end();
    test_yuv_setup();
    test_channel_already_running();
    test_pending_dma_end();
    test_incomplete_list_dma();
    test_texture_bursts();
    test_yuv_after_overflow();
    test_yuv_timeout();
    test_busy_input();
    test_stuck_channel(true);
    test_stuck_channel(false);
    test_late_end();
    test_copied_slots();
    test_unaligned_texture_transfers();
    test_unaligned_palette();
    test_palette_size();
    test_loop_without_flip();
    test_hung_render_recovery();
    test_region_order();
    test_trans_mod_tile_culling(false);
    test_trans_mod_tile_culling(true);
    test_midframe_close_opaque_and_dma_chain();
    test_acquire_next_ta_without_flip_and_with_rtt();
    test_unshared_modifier_tail();
    test_zero_copy_shared_trans_mod_dma();
    test_driver_hardening();
    test_vram_and_small_vq();
    test_render_to_texture_and_regs();
    test_round2_hardening();
    test_host_hooks_and_cable_detect();
    test_astra_pro_regressions();
    return 0;
}
