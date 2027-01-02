// Drive Holly interrupts explicitly to test orderings hidden by automatic
// progress. Register writes distinguish render completion from scanout.
#undef NDEBUG
#include <assert.h>
#include <shine.h>
#include <shine/dc_hw.h>
#include <shine/pvr.h>
#include <shine/pvr/header.h>
#include <shine/pvr/sq.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define TEXTURE_BASE (0x00800000u - (SHINE_HW_TEXTURE_BYTES))

static uint8_t align32_buf[131072] __attribute__((aligned(32)));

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
    ERR_PARAM_OVERFLOW = 1 << 2,
    ERR_OBJECT_OVERFLOW = 1 << 3
};

// Empty scenes still send each deferred list as its own 64-byte Ch2 job.
static void fire_blank_lists_done(void)
{
    shine_hw_host_fire_irq(IRQ_OPAQUE_MOD_END | IRQ_DMA_END, 0u);
    shine_hw_host_fire_irq(IRQ_TRANS_END | IRQ_DMA_END, 0u);
    shine_hw_host_fire_irq(IRQ_TRANS_MOD_END | IRQ_DMA_END, 0u);
    shine_hw_host_fire_irq(IRQ_PUNCH_END | IRQ_DMA_END, 0u);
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

// Reset the mock and start the driver at 640x480 without list buffers.
static ShineHwConfig start_vga(void)
{
    shine_hw_host_reset_mock();
    ShineHwConfig cfg = default_vga_cfg();
    assert(shine_hw_init(&cfg));
    return cfg;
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

    // A video frame can arrive while a scene is still open.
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

// Each field reads from its own start address. Its last row must end inside the
// framebuffer.
static void test_fields_stay_in_framebuffer(void)
{
    const ShineHwConfig vga = start_vga();
    for (unsigned mode = 0; mode < 48u; ++mode) {
        ShineHwConfig cfg = vga;
        cfg.video = mode & 1u ? SHINE_HW_VIDEO_PAL : SHINE_HW_VIDEO_NTSC;
        cfg.cable = SHINE_HW_CABLE_COMPOSITE;
        cfg.height = mode & 2u ? 240u : 480u;
        cfg.anti_alias = mode & 4u;
        cfg.pal_ext = mode & 8u;
        cfg.interlace = mode / 16u == 1u;
        cfg.pseudo_noninterlace = mode / 16u == 2u;
        assert(shine_hw_reconfigure(&cfg));
        uint32_t size = shine_hw_host_read_pvr(0x05cu);
        uint32_t row_words = (size & 0x3ffu) + 1u;
        uint32_t rows = (size >> 10 & 0x3ffu) + 1u;
        uint32_t pitch_words = row_words + (size >> 20) - 1u;
        uint32_t read = 4u * ((rows - 1u) * pitch_words + row_words);
        uint32_t end = shine_hw_host_read_pvr(0x050u) + 640u * 2u * shine_hw_scanout().height;
        assert(shine_hw_host_read_pvr(0x050u) + read <= end);
        assert(shine_hw_host_read_pvr(0x054u) + read <= end);
    }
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

        uint32_t *tp = shine_hw_list_cursor(SHINE_HW_LIST_TRANS_POLY);
        assert(tp != NULL);
        assert(shine_hw_list_room(SHINE_HW_LIST_TRANS_POLY, tp) == 32768u);
        for (unsigned w = 0; w < 8u; ++w)
            tp[w] = 0x82000000u + w;
        shine_hw_list_commit(SHINE_HW_LIST_TRANS_POLY, tp + 8);

        shine_hw_end_scene();
        take_trace();
        uint32_t tin = 0, tout = 0, trel = 0;
        shine_hw_flip(&tin, &tout, &trel);
        // This picture's render has started. CORE writes FB and reads TA on one
        // chip; TA bins on the other.
        take_trace();
        assert(trace_has(REG_START_RENDER));
        uint32_t core_fb = shine_hw_host_read_pvr(0x060u);
        uint32_t core_isp = shine_hw_host_read_pvr(0x020u);
        uint32_t ta_isp = shine_hw_host_read_pvr(0x128u);
        assert((core_fb & 0x00400000u) == (core_isp & 0x00400000u));
        assert((core_isp & 0x00400000u) != (ta_isp & 0x00400000u));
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
    shine_hw_host_fire_irq(IRQ_BLANK, 0u); // VBlank #1 arrives first
    shine_hw_begin_scene();
    uint32_t isp_before = shine_hw_host_read_pvr(0x138u);
    shine_hw_end_scene();
    // The empty opaque list and the first blank list go at once, 64 bytes each.
    // The remaining three blank lists step one Ch2 transfer at a time.
    assert(shine_hw_host_read_pvr(0x138u) - isp_before == 2u * 64u);
    // CORE waits until every open list, including blank lists, terminates.
    shine_hw_host_fire_irq(IRQ_OPAQUE_END, 0u);
    assert(shine_hw_stats()->ta_busy == 1u);
    assert(shine_hw_stats()->core_busy == 0u);
    shine_hw_host_fire_irq(IRQ_OPAQUE_MOD_END | IRQ_DMA_END, 0u);
    shine_hw_host_fire_irq(IRQ_TRANS_END | IRQ_DMA_END, 0u);
    shine_hw_host_fire_irq(IRQ_TRANS_MOD_END | IRQ_DMA_END, 0u);
    assert(shine_hw_host_read_pvr(0x138u) - isp_before == 5u * 64u);
    assert(shine_hw_stats()->core_busy == 0u);
    // TA finishes -> CORE immediately starts into FB1, and the TA moves to
    // the other bank behind it.
    shine_hw_host_fire_irq(IRQ_PUNCH_END | IRQ_DMA_END, 0u);
    assert(shine_hw_stats()->ta_busy == 0u);
    assert(shine_hw_stats()->core_busy == 1u);
    assert(shine_hw_stats()->display_fb == 0u);
    assert(shine_hw_stats()->active_ta_bank == 1u);

    // VBlank #1 has already passed, so elastic flip releases without waiting.
    shine_hw_flip(NULL, NULL, NULL);
    assert(shine_hw_stats()->active_ta_bank == 1u);

    // CORE finishes Frame 1 into FB1 before VBlank #2 -> ready_count == 1.
    shine_hw_host_fire_irq(IRQ_RENDER_END, 0u);
    assert(shine_hw_stats()->core_busy == 0u);
    assert(shine_hw_stats()->ready_count == 1u);
    assert(shine_hw_stats()->display_fb == 0u);

    // Frame 2 finishes TA before VBlank #2. As in KallistiOS, its render
    // waits for the blank that puts Frame 1 on the screen.
    shine_hw_begin_scene();
    shine_hw_end_scene();
    shine_hw_host_fire_irq(IRQ_OPAQUE_END, 0u);
    fire_blank_lists_done();
    assert(shine_hw_stats()->core_busy == 0u);
    assert(shine_hw_stats()->ready_count == 1u);
    assert(shine_hw_stats()->display_fb == 0u);

    // VBlank #2 shows FB1 and starts Frame 2 into FB0.
    shine_hw_flip(NULL, NULL, NULL);
    assert(shine_hw_stats()->display_fb == 1u);
}

static void blank_while_waiting(void *arg)
{
    (void)arg;
    shine_hw_host_fire_irq(IRQ_BLANK, 0u);
}

static void submit_empty_scene(void)
{
    shine_hw_begin_scene();
    shine_hw_end_scene();
    shine_hw_host_fire_irq(IRQ_OPAQUE_END, 0u);
    fire_blank_lists_done();
    assert(shine_hw_stats()->ta_busy == 0u);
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
    shine_hw_host_fire_irq(IRQ_RENDER_END, 0u);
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
    shine_hw_host_fire_irq(IRQ_RENDER_END | IRQ_BLANK, 0u);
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
    shine_hw_host_fire_irq(IRQ_RENDER_END, 0u);
    assert(st->render_time == 260 && st->shown_render_time == 870);
    assert(shine_hw_last_flip().render == 870);
    shine_hw_host_fire_irq(IRQ_BLANK, 0u);
    assert(shine_hw_last_flip().render == 260 && st->shown_render_time == 260);
    shine_hw_begin_scene();
    shine_hw_host_fire_irq(0u, ERR_OBJECT_OVERFLOW);
    shine_hw_end_scene();
    shine_hw_host_fire_irq(IRQ_OPAQUE_END, 0u);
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
    shine_hw_host_fire_irq(IRQ_RENDER_END, 0u);
    shine_hw_host_set_auto_progress(true);
}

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
    shine_hw_flip(NULL, NULL, NULL);
    shine_hw_begin_scene();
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
    gap = shine_hw_vram_alloc(UPLOAD_BYTES);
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

// Timer 0 belongs to the program, which can leave it in any of these states.
typedef enum {
    TIMER_FREE,    // runs down through all 32 bits at 781.25 kHz
    TIMER_RELOADS, // KallistiOS's scheduler reloads it every 10 ms at 12.47 MHz
    TIMER_STOPPED,
    TIMER_COUNT
} Timer;

// The count at a time in microseconds.
static uint32_t timer_count(Timer timer, uint32_t time)
{
    enum { RELOAD = 124687 };
    if (timer == TIMER_FREE)
        return UINT32_MAX - (uint32_t)(time * 781250ull / 1000000u);
    if (timer == TIMER_RELOADS)
        return RELOAD - (uint32_t)(time * 12468720ull / 1000000u % (RELOAD + 1));
    return UINT32_MAX;
}

// The clock counts microseconds. It schedules the list interrupts TA_TIME
// after it first sees ta_busy. NEVER means no event is scheduled.
#define NEVER UINT32_MAX
enum { CLOCK_STEP = 10, BLANK_TIME = 16683, TA_TIME = 800 };
typedef struct {
    Timer timer;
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
    shine_hw_host_set_timer(timer_count(c->timer, c->now));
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
static Pace run_loop(ShineHwConfig cfg, Timer timer, uint32_t update,
                     uint32_t draw, uint32_t render)
{
    enum { PICTURES = 300, WARMUP_PICTURES = 60 };
    shine_hw_host_reset_mock();
    shine_hw_host_set_auto_progress(false);
    assert(shine_hw_init(&cfg));
    const volatile ShineHwStats *st = shine_hw_stats();
    Clock clock = {.timer = timer, .next_blank = BLANK_TIME, .lists_end = NEVER,
                   .render_end = NEVER, .render_time = render};
    shine_hw_host_set_timer(timer_count(timer, 0u));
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
    Pace pace = run_loop(default_vga_cfg(), TIMER_FREE, update, draw, render);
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
    Pace pace = run_loop(cfg, TIMER_FREE, 2000u, 6000u, 9000u);
    assert(pace.pictures == pace.blanks);
    cfg.video = SHINE_HW_VIDEO_NTSC;
    cfg.cable = SHINE_HW_CABLE_COMPOSITE;
    cfg.interlace = true;
    pace = run_loop(cfg, TIMER_FREE, 2000u, 6000u, 9000u);
    assert(2u * pace.pictures == pace.blanks);
}

static void test_waits_ignore_timer(void)
{
    for (Timer timer = 0; timer < TIMER_COUNT; ++timer) {
        Pace pace = run_loop(default_vga_cfg(), timer, 2000u, 6000u, 9000u);
        assert(pace.pictures == pace.blanks);
    }
}

static void end_lists_while_waiting(void *arg)
{
    (void)arg;
    if (shine_hw_stats()->ta_busy) {
        shine_hw_host_fire_irq(IRQ_OPAQUE_END, 0u);
        fire_blank_lists_done();
    }
}

// No blank arrives here, so each call must give up by itself.
static void test_waits_end_without_blanks(void)
{
    ShineHwConfig cfg = start_vga();
    shine_hw_host_set_auto_progress(false);
    const volatile ShineHwStats *st = shine_hw_stats();
    shine_hw_wait_vsync();
    shine_hw_flip(NULL, NULL, NULL); // no scene

    // The lists never end.
    shine_hw_begin_scene();
    shine_hw_end_scene();
    shine_hw_acquire_next_ta();
    assert(st->ta_timeouts == 1u);
    shine_hw_begin_scene();
    assert(!shine_hw_render_to_texture(TEXTURE_BASE, 64u, 64u, SHINE_HW_TEX_RGB565, false));
    assert(st->ta_timeouts == 2u && !st->render_timeouts);

    // The render never ends.
    submit_empty_scene();
    assert(!shine_hw_reconfigure(&cfg));
    shine_hw_flip(NULL, NULL, NULL);
    shine_hw_begin_scene();
    assert(!shine_hw_render_to_texture(TEXTURE_BASE, 64u, 64u, SHINE_HW_TEX_RGB565, false));
    assert(st->core_busy && !st->render_timeouts);
    assert(shine_hw_discard_scene());
    assert(st->render_timeouts == 1u);
    submit_empty_scene();
    shine_hw_acquire_next_ta(); // The TA waits for this render to give back its bank.
    assert(st->render_timeouts == 2u);
    shine_hw_shutdown();

    start_vga();
    shine_hw_host_set_auto_progress(false);
    shine_hw_set_wait_callback(end_lists_while_waiting, NULL);
    shine_hw_begin_scene();
    assert(!shine_hw_render_to_texture(TEXTURE_BASE, 64u, 64u, SHINE_HW_TEX_RGB565, false));
    assert(st->render_timeouts == 1u && !st->ta_timeouts);
    assert(!st->blanks);
    shine_hw_shutdown();
}

// Blanks arrive this many polls apart. A wait gives up after a million polls
// without one.
enum { POLLS_PER_BLANK = 600000 };

// The lists end at the fourth blank and the render at the eighth.
static void blank_rarely(void *arg)
{
    uint32_t *polls = arg;
    if (++*polls % POLLS_PER_BLANK)
        return;
    shine_hw_host_fire_irq(IRQ_BLANK, 0u);
    if (*polls == 4u * POLLS_PER_BLANK) {
        shine_hw_host_fire_irq(IRQ_OPAQUE_END, 0u);
        fire_blank_lists_done();
    } else if (*polls == 8u * POLLS_PER_BLANK) {
        shine_hw_host_fire_irq(IRQ_RENDER_END, 0u);
    }
}

// While blanks arrive, only their number ends a wait.
static void test_waits_outlast_many_polls(void)
{
    ShineHwConfig cfg = start_vga();
    shine_hw_host_set_auto_progress(false);
    uint32_t polls = 0u;
    shine_hw_set_wait_callback(blank_rarely, &polls);
    shine_hw_begin_scene();
    assert(shine_hw_render_to_texture(TEXTURE_BASE, 64u, 64u, SHINE_HW_TEX_RGB565, false));
    submit_empty_scene();
    polls = 4u * POLLS_PER_BLANK;
    assert(shine_hw_reconfigure(&cfg));
    assert(polls == 8u * POLLS_PER_BLANK);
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
        shine_hw_host_fire_irq(IRQ_BLANK, 0u);
    assert(st->core_busy == 1u && st->render_timeouts == 0u);
    shine_hw_host_fire_irq(IRQ_RENDER_END, 0u);
    shine_hw_host_fire_irq(IRQ_BLANK, 0u);
    assert(st->shown == 1u);

    // Hang a render with a second scene queued; VBlank #11 resets CORE only
    // and starts the queued scene while holding TA to restore chip pairing.
    submit_empty_scene();
    shine_hw_acquire_next_ta();
    assert(st->core_busy == 1u && st->active_ta_bank == 0u);
    submit_empty_scene();
    for (unsigned n = 0; n < 10u; ++n)
        shine_hw_host_fire_irq(IRQ_BLANK, 0u);
    assert(st->render_timeouts == 0u);
    take_trace();
    shine_hw_host_fire_irq(IRQ_BLANK, 0u);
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
    shine_hw_host_fire_irq(IRQ_RENDER_END, 0u);
    shine_hw_host_fire_irq(IRQ_BLANK, 0u);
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
    shine_hw_host_fire_irq(IRQ_RENDER_END | IRQ_BLANK, 0u);

    shine_hw_host_set_auto_progress(true);
    uint32_t shown = st->shown;
    for (unsigned n = 0; n < 12u; ++n) {
        shine_hw_begin_scene();
        shine_hw_end_scene();
        shine_hw_acquire_next_ta();
        shine_hw_flip(NULL, NULL, NULL);
    }
    assert(st->render_timeouts == 1u && st->ta_timeouts == 0u);
    assert(st->shown >= shown + 10u);
}

static void end_render_after_ta_timeout(void *arg)
{
    (void)arg;
    if (shine_hw_stats()->ta_timeouts && shine_hw_stats()->core_busy) {
        take_trace();
        assert(!trace_has(REG_SOFT_RESET));
        shine_hw_host_fire_irq(IRQ_RENDER_END, 0u);
    }
}

// The second scene's lists never end while CORE renders the first. The TA reset
// must wait for that render.
static void test_ta_timeout_spares_render(void)
{
    start_vga();
    shine_hw_host_set_auto_progress(false);
    const volatile ShineHwStats *st = shine_hw_stats();
    submit_empty_scene();
    shine_hw_acquire_next_ta();
    shine_hw_begin_scene();
    shine_hw_end_scene();
    assert(st->core_busy);
    take_trace();
    shine_hw_set_wait_callback(end_render_after_ta_timeout, NULL);
    shine_hw_acquire_next_ta();
    take_trace();
    assert(trace_has(REG_SOFT_RESET) && trace_has(REG_TA_LIST_INIT));
    assert(st->ta_timeouts == 1u && !st->render_timeouts && st->ready_count == 1u);
    shine_hw_shutdown();
}

// Without blanks the finished picture never leaves the queue. The next scene
// takes its framebuffer, so the queue must read empty.
static void test_recovery_empties_ready_queue(void)
{
    start_vga();
    shine_hw_host_set_auto_progress(false);
    const volatile ShineHwStats *st = shine_hw_stats();
    submit_empty_scene();
    shine_hw_acquire_next_ta();
    shine_hw_host_fire_irq(IRQ_RENDER_END, 0u);
    submit_empty_scene();
    assert(st->ready_count == 1u && !st->core_busy);
    shine_hw_acquire_next_ta();
    assert(!st->ready_count);
    shine_hw_shutdown();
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
        {pal, 20, 15, 0x387, true},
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
            shine_hw_end_scene();
            shine_hw_flip(NULL, NULL, NULL);
            uint32_t current = shine_hw_host_read_pvr(0x02cu);
            assert(current != previous);
            previous = current;
            assert(shine_hw_host_read_pvr(REG_TA_GLOB_TILE) ==
                   ((cases[i].height - 1u) << 16 | (cases[i].width - 1u)));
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
    shine_hw_host_fire_irq(IRQ_OPAQUE_END, 0u);
    shine_hw_host_fire_irq(IRQ_OPAQUE_MOD_END | IRQ_DMA_END, 0u);
    shine_hw_host_fire_irq(IRQ_TRANS_END | IRQ_DMA_END, 0u);
    shine_hw_host_fire_irq(IRQ_DMA_END, 0u);
    shine_hw_host_fire_irq(IRQ_TRANS_MOD_END | IRQ_DMA_END, 0u);
    shine_hw_host_fire_irq(IRQ_PUNCH_END | IRQ_DMA_END, 0u);
    assert(st->core_busy == 1u);

    uint32_t region_base = shine_hw_host_read_pvr(0x02cu);
    check_region_order(20u, 15u, filtered, rows);
    shine_hw_host_fire_irq(IRQ_RENDER_END | IRQ_BLANK, 0u);
    shine_hw_acquire_next_ta();

    // Scene 2: zero active TM tiles -> skips TM volume DMA (sends 64B blank TM).
    uint32_t zero_rows[15] = {0};
    shine_hw_begin_scene();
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
    shine_hw_host_fire_irq(IRQ_OPAQUE_END, 0u);
    fire_blank_lists_done(); // One blank TM job.
    assert(st->core_busy == 1u);
    assert(shine_hw_host_read_pvr(0x02cu) != region_base);
    check_region_order(20u, 15u, filtered, zero_rows);
    shine_hw_host_fire_irq(IRQ_RENDER_END | IRQ_BLANK, 0u);
    shine_hw_acquire_next_ta();

    // The first bank must restore all 300 pointers without a new mask.
    shine_hw_host_set_auto_progress(true);
    shine_hw_begin_scene();
    shine_hw_end_scene();
    assert(st->skipped_tm_tiles == 0u && st->saved_tm_bytes == 0u);
    shine_hw_flip(NULL, NULL, NULL);
    assert(shine_hw_host_read_pvr(0x02cu) == region_base);
    check_region_order(20u, 15u, filtered, NULL);

    // Rendering to a texture must restore the second bank and the display scaler.
    shine_hw_begin_scene();
    assert(shine_hw_render_to_texture(TEXTURE_BASE, 128u, 128u,
                                      SHINE_HW_TEX_RGB565, false));
    assert(shine_hw_host_read_pvr(0x02cu) != region_base);
    assert(shine_hw_host_read_pvr(0x0f4u) == (filtered ? 0x401u : 0x400u));
    check_region_order(20u, 15u, filtered, NULL);
}

static void test_midframe_close_opaque_and_dma_chain(void)
{
    shine_hw_host_reset_mock();
    ShineHwConfig cfg = default_vga_cfg();
    assert(shine_hw_init(&cfg));

    const uint32_t caps[SHINE_HW_LIST_COUNT] = {0u, 4096u, 8192u, 4096u, 4096u};
    assert(shine_hw_set_list_buffers(align32_buf, sizeof(align32_buf), caps));

    shine_hw_begin_scene();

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
    shine_hw_host_fire_irq(IRQ_OPAQUE_END, 0u);
    assert(shine_hw_stats()->ta_busy == 1u);
    assert(shine_hw_stats()->core_busy == 0u);

    shine_hw_end_scene();
    assert(shine_hw_stats()->ta_busy == 1u);
    assert(shine_hw_stats()->core_busy == 0u);

    // Step Ch2 DMA across OM, TP, TM, and PT.
    // TA stays busy until dma_busy clears, even after all list-end IRQs arrive.
    shine_hw_host_fire_irq(IRQ_DMA_END | IRQ_OPAQUE_MOD_END, 0u);
    assert(shine_hw_stats()->ta_busy == 1u);
    shine_hw_host_fire_irq(IRQ_DMA_END | IRQ_TRANS_END, 0u);
    assert(shine_hw_stats()->ta_busy == 1u);
    shine_hw_host_fire_irq(IRQ_DMA_END | IRQ_TRANS_MOD_END | IRQ_PUNCH_END, 0u);
    assert(shine_hw_stats()->ta_busy == 1u);
    assert(shine_hw_stats()->core_busy == 0u);

    // Final Ch2 DMA completion seals the scene and kicks CORE immediately.
    shine_hw_host_fire_irq(IRQ_DMA_END, 0u);
    assert(shine_hw_stats()->ta_busy == 0u);
    assert(shine_hw_stats()->core_busy == 1u);

    shine_hw_host_fire_irq(IRQ_RENDER_END, 0u);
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
        shine_hw_end_scene();
        shine_hw_acquire_next_ta();
    }
    assert(shine_hw_stats()->list_faults == 0u);

    // 2. Display scene -> end_scene -> acquire_next_ta -> RTT -> flip.
    uint32_t rtt = shine_hw_vram_alloc(64u * 64u * 2u);
    assert(rtt != UINT32_MAX);

    uint32_t shown0 = shine_hw_stats()->shown;
    shine_hw_begin_scene();
    shine_hw_end_scene();
    shine_hw_acquire_next_ta();

    assert(shine_hw_direct_opaque());
    shine_hw_begin_scene();
    assert(shine_hw_render_to_texture(rtt, 64u, 64u, SHINE_HW_TEX_RGB565, false));

    shine_hw_flip(NULL, NULL, NULL);
    assert(shine_hw_stats()->shown > shown0);
    assert(shine_hw_stats()->list_faults == 0u);

    // 3. Pulling fresh cursors after acquire_next_ta must NOT auto-submit a
    // second blank frame inside shine_hw_flip (prevents 30 Hz strobe!).
    shine_hw_set_vsync_count(2u);
    shine_hw_flip(NULL, NULL, NULL); // Drain any ready frame first
    uint32_t shown_base = shine_hw_stats()->shown;
    shine_hw_begin_scene();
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

    // Only opaque receivers take the last 96 bytes. TRANS_MOD must send
    // its own EOL after the shared prefix.
    uint32_t *om = shine_hw_list_cursor(SHINE_HW_LIST_OPAQUE_MOD);
    memset(om, 0, 192u);
    om[0] = om[24] = 0x81000040u;
    om[8] = om[32] = 0xf0000000u;
    shine_hw_list_commit(SHINE_HW_LIST_OPAQUE_MOD, om + 48);
    assert(shine_hw_share_trans_mod(om, 96u));
    shine_hw_end_scene();
    assert(shine_hw_stats()->list_bytes[SHINE_HW_LIST_TRANS_MOD] == 96u);
    shine_hw_host_fire_irq(IRQ_OPAQUE_END, 0u);
    shine_hw_host_fire_irq(IRQ_OPAQUE_MOD_END | IRQ_DMA_END, 0u);
    shine_hw_host_fire_irq(IRQ_TRANS_END | IRQ_DMA_END, 0u);
    shine_hw_host_fire_irq(IRQ_DMA_END, 0u);
    shine_hw_host_fire_irq(IRQ_DMA_END, 0u);
    shine_hw_host_fire_irq(IRQ_TRANS_MOD_END | IRQ_DMA_END, 0u);
    assert(!shine_hw_stats()->core_busy);
    shine_hw_host_fire_irq(IRQ_PUNCH_END | IRQ_DMA_END, 0u);
    assert(shine_hw_stats()->core_busy && !shine_hw_stats()->list_faults);
    assert(shine_hw_stats()->dma_jobs == 6u);
}

static void test_zero_copy_shared_trans_mod_dma(void)
{
    shine_hw_host_reset_mock();
    ShineHwConfig cfg = default_vga_cfg();
    assert(shine_hw_init(&cfg));

    // 288 shared bytes need only 64 bytes of TM buffer, for a header and an EOL.
    const uint32_t caps[SHINE_HW_LIST_COUNT] = {0u, 8192u, 8192u, 64u, 4096u};
    assert(shine_hw_set_list_buffers(align32_buf, sizeof(align32_buf), caps));

    shine_hw_begin_scene();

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

    // Unpaired opaque-only gap: 96B.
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

static void test_vram_alloc_too_large(void)
{
    start_vga();
    // Rounding this size up to 32 bytes wraps to zero.
    assert(shine_hw_vram_alloc(0xfffffff0u) == UINT32_MAX);
    uint32_t free_b = 0, largest = 0;
    shine_hw_vram_stats(&free_b, &largest, NULL);
    assert(free_b == (SHINE_HW_TEXTURE_BYTES) && largest == free_b);
}

static void test_vram_move(void)
{
    start_vga();
    uint8_t src_data[5000], dst_check[5000], ref[5000];
    for (size_t i = 0; i < sizeof(src_data); ++i)
        src_data[i] = (uint8_t)(i * 37u + 11u);
    uint32_t base = TEXTURE_BASE;
    shine_hw_vram_write(base, src_data, (uint32_t)sizeof(src_data));

    // A source that runs past the end of VRAM leaves the destination alone.
    shine_hw_vram_move(base, 0x00800000u - 16u, 64u);
    shine_hw_vram_read(dst_check, base, (uint32_t)sizeof(dst_check));
    assert(memcmp(dst_check, src_data, sizeof(src_data)) == 0);

    // Overlapping spans move as memmove does, in either direction.
    memcpy(ref, src_data, sizeof(ref));
    memmove(ref + 128u, ref, 3000u);
    shine_hw_vram_move(base + 128u, base, 3000u);
    shine_hw_vram_read(dst_check, base, (uint32_t)sizeof(dst_check));
    assert(memcmp(dst_check, ref, sizeof(ref)) == 0);

    memmove(ref, ref + 128u, 3000u);
    shine_hw_vram_move(base, base + 128u, 3000u);
    shine_hw_vram_read(dst_check, base, (uint32_t)sizeof(dst_check));
    assert(memcmp(dst_check, ref, sizeof(ref)) == 0);
}

// The first texture in a small-VQ page has the page's own offset. Freeing it
// with vram_free would free the other textures too.
static void test_vram_free_refuses_small_vq(void)
{
    start_vga();
    uint32_t vq0 = shine_hw_vram_alloc_small_vq(16u, false);
    assert(vq0 != UINT32_MAX);
    assert(!shine_hw_vram_free(vq0));
    uint32_t vq1 = shine_hw_vram_alloc_small_vq(16u, false);
    assert(vq1 != UINT32_MAX && vq1 != vq0);
    assert(shine_hw_vram_free_small_vq(vq0, 16u, false));
    assert(shine_hw_vram_free_small_vq(vq1, 16u, false));
}

// A page cut from the middle of a free block needs two of the 2,048 blocks.
// With only one left, the request fails and the free block stays whole.
static void test_small_vq_page_needs_two_blocks(void)
{
    start_vga();
    uint32_t last = 0u;
    for (unsigned i = 0; i < 2046u; ++i)
        last = shine_hw_vram_alloc(32u);
    assert((last + 32u) % 2048u != 0u);
    assert(shine_hw_vram_alloc_small_vq(16u, false) == UINT32_MAX);
    uint32_t free_bytes = 0, largest = 0;
    shine_hw_vram_stats(&free_bytes, &largest, NULL);
    assert(free_bytes == 0x00800000u - (last + 32u) && largest == free_bytes);

    assert(shine_hw_vram_free(last));
    assert(shine_hw_vram_alloc_small_vq(16u, false) != UINT32_MAX);
}

// Without a callback the caller can't learn where a block went, so none move.
static void test_compact_needs_callback(void)
{
    start_vga();
    uint32_t b0 = shine_hw_vram_alloc(128u);
    uint32_t b1 = shine_hw_vram_alloc(128u);
    assert(shine_hw_vram_free(b0));
    shine_hw_vram_compact(NULL, NULL);
    assert(shine_hw_vram_free(b1));
}

static bool s_compact_alloc_failed;

static void compact_cb_check(uint32_t old_off, uint32_t new_off, void *user)
{
    (void)old_off;
    (void)new_off;
    (void)user;
    if (shine_hw_vram_alloc(64u) == UINT32_MAX)
        s_compact_alloc_failed = true;
}

static void test_no_alloc_while_compacting(void)
{
    start_vga();
    uint32_t b0 = shine_hw_vram_alloc(128u);
    shine_hw_vram_alloc(128u); // moves down once b0 is free
    assert(shine_hw_vram_free(b0));
    shine_hw_vram_compact(compact_cb_check, NULL);
    assert(s_compact_alloc_failed);
}

typedef struct {
    uint32_t from[3], to[3];
    unsigned count;
} MoveLog;

static void log_move(uint32_t from, uint32_t to, void *arg)
{
    MoveLog *log = arg;
    assert(log->count < 3u);
    log->from[log->count] = from;
    log->to[log->count++] = to;
}

static void write_tag(uint32_t offset, uint32_t tag)
{
    shine_hw_vram_write(offset, &tag, sizeof(tag));
}

static uint32_t read_tag(uint32_t offset)
{
    uint32_t tag;
    shine_hw_vram_read(&tag, offset, sizeof(tag));
    return tag;
}

// A small-VQ page keeps its offset, so the memory on each side of it closes up
// on its own.
static void test_compact_around_small_vq_page(void)
{
    enum { A_BYTES = 480, B_BYTES = 4096, C_BYTES = 2048 };
    start_vga();
    // The arena starts on a multiple of 256 bytes, so a never ends on one. The
    // page's 2 KiB alignment then leaves a second gap between them.
    uint32_t low_gap = shine_hw_vram_alloc(1024u);
    uint32_t a = shine_hw_vram_alloc(A_BYTES);
    uint32_t page = shine_hw_vram_alloc_small_vq(16u, false);
    assert(page > a + A_BYTES);
    uint32_t high_gap = shine_hw_vram_alloc(2048u);
    uint32_t b = shine_hw_vram_alloc(B_BYTES);
    uint32_t c = shine_hw_vram_alloc(C_BYTES);
    write_tag(a, 1u);
    write_tag(page, 2u);
    write_tag(b, 3u);
    write_tag(c, 4u);
    assert(shine_hw_vram_free(low_gap));
    assert(shine_hw_vram_free(high_gap));
    uint32_t free_before = 0, free_after = 0, largest = 0;
    shine_hw_vram_stats(&free_before, NULL, NULL);

    MoveLog log = {0};
    shine_hw_vram_compact(log_move, &log);
    uint32_t new_c = high_gap + B_BYTES;
    assert(log.count == 3u);
    assert(log.from[0] == a && log.to[0] == low_gap);
    assert(log.from[1] == b && log.to[1] == high_gap);
    assert(log.from[2] == c && log.to[2] == new_c);
    assert(read_tag(low_gap) == 1u && read_tag(page) == 2u);
    assert(read_tag(high_gap) == 3u && read_tag(new_c) == 4u);

    // Each side is left with one free block that reaches the page or the end.
    shine_hw_vram_stats(&free_after, &largest, NULL);
    assert(free_after == free_before);
    assert(largest == 0x00800000u - (new_c + C_BYTES));
    uint32_t new_gap = low_gap + A_BYTES;
    assert(shine_hw_vram_alloc(page - new_gap - 32u) == new_gap);
    assert(shine_hw_vram_alloc(32u) == page - 32u);

    // Every block is still in the list, so freeing them all empties the arena.
    assert(shine_hw_vram_free(low_gap) && shine_hw_vram_free(new_gap));
    assert(shine_hw_vram_free(page - 32u));
    assert(shine_hw_vram_free_small_vq(page, 16u, false));
    assert(shine_hw_vram_free(high_gap) && shine_hw_vram_free(new_c));
    shine_hw_vram_stats(NULL, &largest, NULL);
    assert(largest == (SHINE_HW_TEXTURE_BYTES));
}

// With all 2,048 blocks in use, compaction has no spare one to work with.
static void test_compact_full_block_list(void)
{
    enum { SMALL_BLOCKS = 2047, SMALL_BYTES = 32 };
    static uint32_t small[SMALL_BLOCKS];
    start_vga();
    uint32_t rest = (SHINE_HW_TEXTURE_BYTES) - SMALL_BLOCKS * SMALL_BYTES;
    assert(shine_hw_vram_alloc(rest) == TEXTURE_BASE);
    for (unsigned i = 0; i < SMALL_BLOCKS; ++i)
        small[i] = shine_hw_vram_alloc(SMALL_BYTES);
    assert(small[SMALL_BLOCKS - 1] == 0x00800000u - SMALL_BYTES);

    unsigned moves = 0u;
    shine_hw_vram_compact(count_move, &moves);
    assert(moves == 0u);

    for (unsigned i = 0; i < SMALL_BLOCKS; i += 2u)
        assert(shine_hw_vram_free(small[i]));
    shine_hw_vram_compact(count_move, &moves);
    assert(moves == SMALL_BLOCKS / 2);
    uint32_t free_bytes = 0, largest = 0;
    shine_hw_vram_stats(&free_bytes, &largest, NULL);
    assert(free_bytes == (SMALL_BLOCKS + 1) / 2 * SMALL_BYTES && largest == free_bytes);

    // The gaps merged into one block. The other blocks can be allocated again.
    for (unsigned i = 0; i < SMALL_BLOCKS; i += 2u)
        assert(shine_hw_vram_alloc(SMALL_BYTES) != UINT32_MAX);
}

// One block covers the whole arena, first free and then used.
static void test_compact_single_block(void)
{
    start_vga();
    unsigned moves = 0u;
    shine_hw_vram_compact(count_move, &moves);
    assert(shine_hw_vram_alloc(SHINE_HW_TEXTURE_BYTES) == TEXTURE_BASE);
    shine_hw_vram_compact(count_move, &moves);
    assert(moves == 0u && shine_hw_vram_free(TEXTURE_BASE));
}

// A size that can't fit fails and leaves the current buffers in place.
static void test_list_buffers_too_large(void)
{
    start_vga();
    const uint32_t ok_caps[SHINE_HW_LIST_COUNT] = {0u, 0u, 4096u, 0u, 0u};
    assert(shine_hw_set_list_buffers(align32_buf, 4096u + 32u, ok_caps));
    // The second size wraps to zero when it rounds up to 32 bytes.
    const uint32_t bad_caps[][SHINE_HW_LIST_COUNT] = {{0u, 0u, 0xffffffe0u, 0u, 0u},
                                                      {0u, 0u, 0xfffffff0u, 0u, 0u}};
    for (unsigned i = 0; i < 2u; ++i)
        assert(!shine_hw_set_list_buffers(align32_buf, sizeof(align32_buf), bad_caps[i]));
    assert(shine_hw_list_room(SHINE_HW_LIST_TRANS_POLY,
                              shine_hw_list_cursor(SHINE_HW_LIST_TRANS_POLY)) == 4096u);
}

// A submitted scene owns the list buffers, so begin_scene can't open another.
// CORE waits for the last of its lists.
static void test_submitted_scene_owns_buffers(void)
{
    ShineHwConfig cfg = start_vga();
    shine_hw_host_set_auto_progress(false);
    const uint32_t ok_caps[SHINE_HW_LIST_COUNT] = {0u, 0u, 4096u, 0u, 0u};
    assert(shine_hw_set_list_buffers(align32_buf, 4096u + 32u, ok_caps));
    shine_hw_begin_scene();
    uint32_t *tp = shine_hw_list_cursor(SHINE_HW_LIST_TRANS_POLY);
    assert(tp != NULL);
    for (unsigned w = 0; w < 8u; ++w)
        tp[w] = 0x82000000u + w;
    shine_hw_list_commit(SHINE_HW_LIST_TRANS_POLY, tp + 8);
    shine_hw_end_scene();

    shine_hw_begin_scene();
    assert(shine_hw_list_cursor(SHINE_HW_LIST_TRANS_POLY) == NULL);
    assert(!shine_hw_set_list_buffers(align32_buf, sizeof(align32_buf), ok_caps));
    assert(!shine_hw_reconfigure(&cfg));
    assert(shine_hw_stats()->ta_busy == 1u);

    shine_hw_host_fire_irq(IRQ_OPAQUE_END | IRQ_DMA_END | IRQ_OPAQUE_MOD_END, 0u);
    assert(shine_hw_stats()->ta_busy == 1u);
    shine_hw_host_fire_irq(IRQ_DMA_END | IRQ_TRANS_END, 0u);
    assert(shine_hw_stats()->ta_busy == 1u);
    assert(shine_hw_stats()->core_busy == 0u);
    shine_hw_host_fire_irq(IRQ_DMA_END | IRQ_TRANS_MOD_END, 0u);
    assert(shine_hw_stats()->ta_busy == 1u);
    assert(shine_hw_stats()->core_busy == 0u);
    shine_hw_host_fire_irq(IRQ_DMA_END | IRQ_PUNCH_END, 0u);
    assert(shine_hw_stats()->ta_busy == 0u);
    assert(shine_hw_stats()->core_busy == 1u);
    shine_hw_host_fire_irq(IRQ_RENDER_END, 0u);
    assert(shine_hw_stats()->core_busy == 0u);
}

// The mark tells close_opaque that the list has its own header. Only the
// terminator follows.
static void test_marked_opaque_needs_no_header(void)
{
    start_vga();
    const uint32_t none[SHINE_HW_LIST_COUNT] = {0};
    assert(shine_hw_set_list_buffers(align32_buf, sizeof(align32_buf), none));
    shine_hw_begin_scene();
    uint32_t *opaque = shine_hw_list_cursor(SHINE_HW_LIST_OPAQUE_POLY);
    memset(opaque, 0, 32u);
    opaque[0] = 0x80000000u;
    shine_hw_mark_opaque_written();
    uint32_t before = shine_hw_host_read_pvr(0x138u);
    shine_hw_close_opaque();
    assert(shine_hw_host_read_pvr(0x138u) - before == 32u);
}

// Closing the opaque list takes its cursor away. The scene is still open, so
// the list buffers can't change.
static void test_closed_opaque_list(void)
{
    start_vga();
    const uint32_t caps[SHINE_HW_LIST_COUNT] = {0u, 2048u, 2048u, 2048u, 0u};
    assert(shine_hw_set_list_buffers(align32_buf, sizeof(align32_buf), caps));
    shine_hw_begin_scene();
    shine_hw_close_opaque();
    assert(!shine_hw_set_list_buffers(align32_buf, sizeof(align32_buf), caps));
    assert(shine_hw_list_cursor(SHINE_HW_LIST_OPAQUE_POLY) == NULL);
}

// Open a scene, commit 96 bytes of opaque modifiers and share them with the
// translucent list. Return their address.
static uint32_t *begin_shared_scene(void)
{
    start_vga();
    const uint32_t caps[SHINE_HW_LIST_COUNT] = {0u, 2048u, 2048u, 2048u, 0u};
    assert(shine_hw_set_list_buffers(align32_buf, sizeof(align32_buf), caps));
    shine_hw_begin_scene();
    uint32_t *om = shine_hw_list_cursor(SHINE_HW_LIST_OPAQUE_MOD);
    assert(om != NULL);
    memset(om, 0, 96u);
    om[0] = 0x81000040u;
    om[8] = 0xf0000000u;
    shine_hw_list_commit(SHINE_HW_LIST_OPAQUE_MOD, om + 24);
    assert(shine_hw_share_trans_mod(om, 96u));
    return om;
}

static void test_shared_span_excludes_direct_writes(void)
{
    begin_shared_scene();
    assert(shine_hw_list_room(SHINE_HW_LIST_TRANS_MOD,
                              shine_hw_list_cursor(SHINE_HW_LIST_TRANS_MOD)) == 0u);
}

static void test_shared_span_needs_header(void)
{
    uint32_t *om = begin_shared_scene();
    om[24] = 0xf0000000u; // a vertex
    assert(!shine_hw_share_trans_mod(om + 24, 96u));
}

// A caller may share a span before committing it. If the commit never comes,
// end_scene rejects the scene.
static void test_uncommitted_span_rejects_scene(void)
{
    uint32_t *om = begin_shared_scene();
    om[24] = 0x81000000u;
    assert(shine_hw_share_trans_mod(om + 24, 96u));
    uint32_t shown_before = shine_hw_stats()->shown;
    shine_hw_end_scene();
    shine_hw_flip(NULL, NULL, NULL);
    assert(shine_hw_stats()->shown == shown_before);
}

// A target must lie in the texture arena and be no larger than the picture.
static void test_texture_target_bounds(void)
{
    start_vga();
    shine_hw_begin_scene();
    assert(!shine_hw_render_to_texture(TEXTURE_BASE - 8u, 64u, 64u, SHINE_HW_TEX_RGB565, false));
    assert(!shine_hw_render_to_texture(0x00800000u - 64u * 64u * 2u + 32u,
                                       64u, 64u, SHINE_HW_TEX_RGB565, false));
    assert(!shine_hw_render_to_texture(TEXTURE_BASE, 1024u, 1024u,
                                       SHINE_HW_TEX_RGB565, false));
    assert(shine_hw_render_to_texture(0x00800000u - 64u * 64u * 2u,
                                      64u, 64u, SHINE_HW_TEX_RGB565, false));
}

// Extended PAL shows 512 lines, but the TA bins only the 480 they come from.
static void test_texture_taller_than_binning(void)
{
    ShineHwConfig pal = start_vga();
    pal.video = SHINE_HW_VIDEO_PAL;
    pal.cable = SHINE_HW_CABLE_COMPOSITE;
    pal.pal_ext = true;
    pal.pal_ext_ratio = 1u;
    assert(shine_hw_reconfigure(&pal));
    shine_hw_begin_scene();
    assert(!shine_hw_render_to_texture(TEXTURE_BASE, 512u, 512u, SHINE_HW_TEX_RGB565, false));
    assert(shine_hw_scene_open());
    assert(shine_hw_render_to_texture(TEXTURE_BASE, 512u, 480u, SHINE_HW_TEX_RGB565, false));
}

static void test_rejected_texture_scene(void)
{
    start_vga();
    shine_hw_begin_scene();
    shine_hw_reject_scene();
    assert(!shine_hw_render_to_texture(TEXTURE_BASE, 64u, 64u,
                                       SHINE_HW_TEX_RGB565, false));
}

// render_to_texture gives the lists 30 blanks to finish. After it fails, the
// next scene must still render.
static void test_texture_binning_timeout(void)
{
    start_vga();
    shine_hw_host_set_auto_progress(false);
    shine_hw_set_wait_callback(blank_while_waiting, NULL);
    shine_hw_begin_scene();
    assert(!shine_hw_render_to_texture(TEXTURE_BASE, 64u, 64u,
                                       SHINE_HW_TEX_RGB565, false));
    assert(shine_hw_stats()->ta_timeouts >= 1u);
    assert(shine_hw_stats()->blanks == 30u);
    assert(shine_hw_stats()->core_busy == 0u);

    shine_hw_host_set_auto_progress(true);
    shine_hw_begin_scene();
    assert(shine_hw_render_to_texture(TEXTURE_BASE, 64u, 64u, SHINE_HW_TEX_RGB565, false));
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
        shine_hw_host_fire_irq(IRQ_OPAQUE_END, 0u);
        fire_blank_lists_done();
    } else if (d->ticks == d->render_at) {
        shine_hw_host_fire_irq(IRQ_RENDER_END, 0u);
    } else {
        shine_hw_host_fire_irq(IRQ_BLANK, 0u);
    }
}

// The list and render interrupts can arrive inside the wait callback.
static void test_texture_render_ends_in_wait_callback(void)
{
    start_vga();
    shine_hw_host_set_auto_progress(false);
    DelayedIrqCtx dctx = {.ticks = 0, .op_at = 2u, .render_at = 4u};
    shine_hw_set_wait_callback(delayed_irq_wait, &dctx);
    shine_hw_begin_scene();
    assert(shine_hw_render_to_texture(TEXTURE_BASE, 64u, 64u, SHINE_HW_TEX_RGB565, false));
    assert(shine_hw_stats()->core_busy == 0u);
    shine_hw_shutdown();
}

// The list interrupts arrive, but the render's never does.
static void test_texture_render_timeout(void)
{
    start_vga();
    shine_hw_host_set_auto_progress(false);
    DelayedIrqCtx dctx = {.ticks = 0, .op_at = 2u, .render_at = UINT32_MAX};
    shine_hw_set_wait_callback(delayed_irq_wait, &dctx);
    const volatile ShineHwStats *st = shine_hw_stats();
    shine_hw_begin_scene();
    assert(!shine_hw_render_to_texture(TEXTURE_BASE, 64u, 64u,
                                       SHINE_HW_TEX_RGB565, false));
    assert(st->render_timeouts == 1u);
    assert(shine_hw_stats()->core_busy == 0u);
    shine_hw_shutdown();
}

// A 480-line TV mode with neither interlace flag is flicker-free. It scales
// each picture to 240 rows.
static void start_flicker_free(void)
{
    ShineHwConfig ff = start_vga();
    ff.video = SHINE_HW_VIDEO_NTSC;
    ff.cable = SHINE_HW_CABLE_COMPOSITE;
    assert(shine_hw_reconfigure(&ff));
}

static void test_flicker_free_clip(void)
{
    start_flicker_free();
    shine_hw_set_pixel_clip(0u, 0u, 639u, 255u); // past row 239, so ignored
    assert(shine_hw_host_read_pvr(0x06cu) == (239u << 16));
    shine_hw_set_pixel_clip(10u, 20u, 319u, 200u);
    assert(shine_hw_host_read_pvr(0x06cu) == (20u | (200u << 16)));
}

// A texture renders unscaled. The display's scale returns afterwards.
static void test_texture_render_scale(void)
{
    start_flicker_free();
    shine_hw_begin_scene();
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
    assert(shine_hw_host_read_pvr(0x0f4u) == 0x00020800u);
}

// A refused mode leaves the display registers alone, before initialization
// and after it.
static void test_wide_vga(void)
{
    shine_hw_host_reset_mock();
    ShineHwConfig cfg = default_vga_cfg();
    cfg.width = 832u;
    assert(shine_hw_init(&cfg));
    assert(shine_hw_scanout().width == 832u);
    assert(shine_hw_host_read_pvr(0xd8u) == ((524u << 16) | 857u));
    assert(shine_hw_host_read_pvr(0xecu) == 20u);
    assert(shine_hw_host_read_pvr(0xd4u) == ((20u << 16) | 852u));
    assert(shine_hw_host_read_pvr(0xe0u) == ((3u << 22) | (843u << 12) | (3u << 8) | 13u));
    cfg.extended_blanking = true;
    assert(shine_hw_reconfigure(&cfg));
    assert(shine_hw_host_read_pvr(0xd8u) == ((494u << 16) | 908u));
    assert(shine_hw_host_read_pvr(0xd4u) == ((69u << 16) | 901u));
    assert(shine_hw_host_read_pvr(0xecu) == 69u);

    cfg.width = 640u;
    assert(!shine_hw_reconfigure(&cfg));
    cfg.extended_blanking = false;
    assert(shine_hw_reconfigure(&cfg));
    cfg.width = 832u;
    cfg.video = SHINE_HW_VIDEO_NTSC;
    assert(!shine_hw_reconfigure(&cfg));
    assert(shine_hw_scanout().width == 640u);
    shine_hw_shutdown();
}

static void test_refused_mode(void)
{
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
}

static void test_pal_extended_height(void)
{
    start_vga();
    // pal_ext_ratio picks the height, but the requested one must be valid too.
    ShineHwConfig bad_pal = default_vga_cfg();
    bad_pal.video = SHINE_HW_VIDEO_PAL;
    bad_pal.pal_ext = true;
    bad_pal.height = 2000u;
    assert(!shine_hw_reconfigure(&bad_pal));

    ShineHwConfig pal = default_vga_cfg();
    pal.video = SHINE_HW_VIDEO_PAL;
    pal.cable = SHINE_HW_CABLE_COMPOSITE;
    pal.interlace = true;
    pal.pal_ext = true;
    pal.pal_ext_ratio = 4u; // 560 lines
    pal.height = 560u;
    assert(shine_hw_reconfigure(&pal));
    assert(shine_hw_host_read_pvr(0x6cu) == ((560u - 1u) << 16));
    // Neither new background colors nor a picture may change the height.
    shine_hw_set_back_color(0x00112233u, 0x00445566u, 0x00778899u);
    shine_hw_begin_scene();
    shine_hw_end_scene();
    shine_hw_flip(NULL, NULL, NULL);
    assert(shine_hw_host_read_pvr(0x6cu) == ((560u - 1u) << 16));
}

// VGA shows 320x240 at 640x480 by repeating each pixel and doubling each line.
static void test_vga_320x240(void)
{
    start_vga();
    ShineHwConfig vga320 = default_vga_cfg();
    vga320.width = 320u;
    vga320.height = 240u;
    assert(shine_hw_reconfigure(&vga320));
    assert((shine_hw_host_read_pvr(0x0e8u) & 0x0100u) != 0u);
    assert((shine_hw_host_read_pvr(0x044u) & 0x0002u) != 0u);
}

static void test_reconfigure_refuses_open_scene(void)
{
    ShineHwConfig cfg = start_vga();
    shine_hw_begin_scene();
    assert(!shine_hw_reconfigure(&cfg));
}

static void finish_renders_while_waiting(void *arg)
{
    (void)arg;
    shine_hw_host_fire_irq(shine_hw_stats()->core_busy ? IRQ_RENDER_END : IRQ_BLANK, 0u);
}

// The second scene is binned, but it can't render until a blank shows the first.
// The mode change must wait for both.
static void test_reconfigure_waits_for_binned_scene(void)
{
    ShineHwConfig cfg = start_vga();
    shine_hw_host_set_auto_progress(false);
    submit_empty_scene();
    shine_hw_acquire_next_ta();
    shine_hw_host_fire_irq(IRQ_RENDER_END, 0u);
    submit_empty_scene();
    assert(!shine_hw_stats()->ta_busy && !shine_hw_stats()->core_busy);
    assert(!shine_hw_reconfigure(&cfg));
    shine_hw_set_wait_callback(finish_renders_while_waiting, NULL);
    take_trace();
    assert(shine_hw_reconfigure(&cfg));
    take_trace();
    assert(shine_hw_stats()->shown == 1u && trace_has(REG_START_RENDER));
    shine_hw_shutdown();
}

// A mode change must forget which lists the last scene finished. Otherwise
// the next scene could start CORE before its own lists end.
static void test_reconfigure_clears_list_ends(void)
{
    ShineHwConfig cfg = start_vga();
    shine_hw_host_set_auto_progress(false);
    submit_empty_scene();
    shine_hw_host_fire_irq(IRQ_RENDER_END, 0u);
    assert(shine_hw_stats()->lists_done == 0x1fu);
    assert(shine_hw_reconfigure(&cfg));
    assert(shine_hw_stats()->lists_done == 0u && shine_hw_stats()->lists_sent == 0u);

    shine_hw_begin_scene();
    shine_hw_close_opaque();
    shine_hw_host_fire_irq(IRQ_OPAQUE_END, 0u);
    shine_hw_end_scene();
    shine_hw_host_fire_irq(IRQ_OPAQUE_MOD_END | IRQ_DMA_END, 0u);
    shine_hw_host_fire_irq(IRQ_TRANS_END | IRQ_DMA_END, 0u);
    shine_hw_host_fire_irq(IRQ_TRANS_MOD_END | IRQ_DMA_END, 0u);
    // The last transfer ends before its list does.
    shine_hw_host_fire_irq(IRQ_DMA_END, 0u);
    assert(shine_hw_stats()->core_busy == 0u);
    shine_hw_host_fire_irq(IRQ_PUNCH_END, 0u);
    assert(shine_hw_stats()->core_busy == 1u);
}

typedef struct {
    uint32_t isp, tsp, tcw;
    struct {
        float x, y, z;
        uint32_t argb;
    } corner[3]; // top left, top right, bottom left
} Background;
_Static_assert(offsetof(Background, corner[2].argb) == 56,
               "CORE reads the last of 15 words here");

// Show an empty picture and return the packet that its background tag selects.
static Background show_background(void)
{
    shine_hw_begin_scene();
    shine_hw_end_scene();
    shine_hw_flip(NULL, NULL, NULL);
    uint32_t tag = shine_hw_host_read_pvr(0x8cu);
    assert((tag & ~0x00fffff8u) == 1u << 24); // one word follows each XYZ
    uint32_t offset = shine_hw_host_read_pvr(0x20u) + ((tag & 0x00fffff8u) >> 1);
    uint32_t words[sizeof(Background) / 4u];
    for (unsigned i = 0; i < sizeof(words) / 4u; ++i)
        words[i] = shine_hw_host_read_vram32(offset + 4u * i);
    Background bg;
    memcpy(&bg, words, sizeof(bg));
    return bg;
}

static bool display_enabled(void)
{
    return (shine_hw_host_read_pvr(0x44u) & 1u) &&
           !(shine_hw_host_read_pvr(0xe8u) & 8u);
}

static void test_background_plane(void)
{
    start_vga();
    assert(shine_hw_set_back_header(0xc8800123u, 0x208004c0u));
    assert(!shine_hw_set_back_header(SHINE_ISP_TEXTURE, 0u));
    assert(!shine_hw_set_back_header(SHINE_ISP_OFFSET, 0u));
    shine_hw_set_back_color(0x00112233u, 0x00445566u, 0x00778899u);
    Background bg = show_background();
    assert(bg.isp == 0xc8800000u && bg.tsp == 0x208004c0u);
    assert(bg.corner[0].argb == 0x00112233u);
    assert(bg.corner[1].argb == 0x00445566u);
    assert(bg.corner[2].argb == 0x00778899u);

    // Zero is a valid ISP word. Changing colors must preserve the header.
    assert(shine_hw_set_back_header(0u, 0x208004c0u));
    shine_hw_set_back_color(1u, 2u, 3u);
    bg = show_background();
    assert(bg.isp == 0u && bg.tsp == 0x208004c0u);
    assert(bg.corner[0].argb == 1u);
}

// Antialiasing halves a 1280-pixel picture. Extended PAL stretches 480 lines.
static void test_background_covers_rendered_size(void)
{
    ShineHwConfig cfg = start_vga();
    cfg.anti_alias = true;
    assert(shine_hw_reconfigure(&cfg));
    Background bg = show_background();
    assert(bg.corner[1].x == 1280.0f && bg.corner[2].y == 480.0f);
    cfg.anti_alias = false;
    cfg.video = SHINE_HW_VIDEO_PAL;
    cfg.cable = SHINE_HW_CABLE_COMPOSITE;
    cfg.pal_ext = true;
    cfg.pal_ext_ratio = 4u;
    assert(shine_hw_reconfigure(&cfg));
    bg = show_background();
    assert(bg.corner[1].x == 640.0f && bg.corner[2].y == 480.0f);
}

// A mode change moves only the corners that the picture's size decides.
static void test_reconfigure_keeps_background_and_blanking(void)
{
    static const uint16_t sizes[][2] = {{640, 480}, {320, 240}};
    ShineHwConfig cfg = start_vga();
    assert(shine_hw_set_back_header(0xc8800000u, 0x208004c0u));
    shine_hw_set_back_color(0x00112233u, 0x00445566u, 0x00778899u);
    show_background();
    assert(display_enabled());
    shine_hw_blank_display(true);
    assert(!display_enabled());
    for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
        cfg.width = sizes[i][0];
        cfg.height = sizes[i][1];
        assert(shine_hw_reconfigure(&cfg));
        const Background want = {
            0xc8800000u, 0x208004c0u, 0u,
            {{0.0f, 0.0f, 0.00001f, 0x00112233u},
             {cfg.width, 0.0f, 0.00001f, 0x00445566u},
             {0.0f, cfg.height, 0.00001f, 0x00778899u}},
        };
        Background bg = show_background();
        assert(!memcmp(&bg, &want, sizeof(bg)));
        assert(shine_hw_stats()->shown == i + 2u);
        assert(!display_enabled());
    }
    shine_hw_blank_display(false);
    assert(display_enabled());
}

static void test_init_resets_background_and_blanking(void)
{
    ShineHwConfig cfg = start_vga();
    assert(shine_hw_set_back_header(0xc8800000u, 0x208004c0u));
    shine_hw_set_back_color(1u, 2u, 3u);
    shine_hw_blank_display(true);
    assert(shine_hw_init(&cfg));
    const Background black = {
        0x80800000u, 0x20800000u, 0u,
        {{0.0f, 0.0f, 0.00001f, 0xff000000u},
         {640.0f, 0.0f, 0.00001f, 0xff000000u},
         {0.0f, 480.0f, 0.00001f, 0xff000000u}},
    };
    Background bg = show_background();
    assert(!memcmp(&bg, &black, sizeof(bg)));
    assert(display_enabled());
}

static void test_interlace_shows_on_field_zero(void)
{
    ShineHwConfig il = start_vga();
    shine_hw_host_set_auto_progress(false);
    il.video = SHINE_HW_VIDEO_NTSC;
    il.cable = SHINE_HW_CABLE_COMPOSITE;
    il.interlace = true;
    assert(shine_hw_reconfigure(&il));
    uint32_t shown_il = shine_hw_stats()->shown;
    submit_empty_scene();
    shine_hw_host_fire_irq(IRQ_RENDER_END, 0u);
    assert(shine_hw_stats()->ready_count == 1u);
    shine_hw_host_fire_irq(IRQ_BLANK, 0u); // field one
    assert(shine_hw_stats()->shown == shown_il);
    assert(shine_hw_stats()->ready_count == 1u);
    shine_hw_host_fire_irq(IRQ_BLANK, 0u); // field zero
    assert(shine_hw_stats()->shown == shown_il + 1u);
    assert(shine_hw_stats()->ready_count == 0u);
}

// A flip with no scene, or with a rejected one, shows nothing but still waits
// vsync_count blanks.
static void test_flip_without_picture(bool rejected)
{
    start_vga();
    shine_hw_set_vsync_count(2u);
    if (rejected) {
        shine_hw_begin_scene();
        shine_hw_reject_scene();
    }
    uint32_t vb0 = shine_hw_stats()->blanks;
    uint32_t sh0 = shine_hw_stats()->shown;
    shine_hw_flip(NULL, NULL, NULL);
    assert(shine_hw_stats()->blanks - vb0 == 2u);
    assert(shine_hw_stats()->shown == sh0);
}

// Pure interlace reaches a flip boundary at every second blank.
static void test_longest_flip_interval(bool interlace)
{
    ShineHwConfig cfg = start_vga();
    shine_hw_host_set_auto_progress(false);
    if (interlace) {
        cfg.video = SHINE_HW_VIDEO_NTSC;
        cfg.cable = SHINE_HW_CABLE_COMPOSITE;
        cfg.interlace = true;
        assert(shine_hw_reconfigure(&cfg));
    }
    shine_hw_set_vsync_count(255u);
    shine_hw_set_wait_callback(blank_while_waiting, NULL);
    shine_hw_flip(NULL, NULL, NULL);
    assert(shine_hw_stats()->blanks == (interlace ? 510u : 255u));
    shine_hw_shutdown();
}

// The first three flips give up because blanks have stopped. They must not
// lengthen the flip after blanks return.
static void test_flip_after_blanks_return(void)
{
    start_vga();
    shine_hw_host_set_auto_progress(false);
    for (unsigned i = 0; i < 3u; ++i) {
        submit_empty_scene();
        shine_hw_host_fire_irq(IRQ_RENDER_END, 0u);
        shine_hw_flip(NULL, NULL, NULL);
    }
    assert(!shine_hw_stats()->blanks);
    shine_hw_set_wait_callback(blank_while_waiting, NULL);
    shine_hw_flip(NULL, NULL, NULL);
    assert(shine_hw_stats()->blanks == 1u);
    shine_hw_shutdown();
}

static void tick_and_blank(void *arg)
{
    *(uint32_t *)arg += 10u;
    shine_hw_host_fire_irq(IRQ_BLANK, 0u);
}

// The clock reads the same at a switch and at the entry of the next flip. That
// switch came before the flip, so it isn't the release.
static void test_release_ignores_earlier_switch(void)
{
    shine_hw_host_reset_mock();
    shine_hw_host_set_auto_progress(false);
    ShineHwConfig cfg = default_vga_cfg();
    uint32_t now = 0u, in, out, release;
    cfg.host.read_ticks = picture_clock;
    cfg.host.ctx = &now;
    cfg.vsync_count = 2u;
    assert(shine_hw_init(&cfg));
    shine_hw_set_wait_callback(tick_and_blank, &now);
    for (unsigned shown = 0; shown < 2u; ++shown) {
        assert(shine_hw_stats()->shown == shown && shine_hw_last_flip().when == now);
        submit_empty_scene();
        shine_hw_flip(&in, &out, &release);
        assert(in < out && release == out);
        shine_hw_host_fire_irq(IRQ_RENDER_END | IRQ_BLANK, 0u);
    }
    shine_hw_shutdown();
}

static unsigned s_vsync_cb_hits;

// The driver ignores both calls while a callback runs.
static void reentrant_vsync_cb(void *arg)
{
    (void)arg;
    s_vsync_cb_hits++;
    shine_hw_wait_vsync();
    shine_hw_shutdown();
}

static void test_reentrant_callback(void)
{
    start_vga();
    s_vsync_cb_hits = 0u;
    shine_hw_set_vsync_callback(reentrant_vsync_cb, NULL);
    shine_hw_wait_vsync();
    assert(s_vsync_cb_hits == 1u);
    assert(shine_hw_direct_opaque()); // false after a shutdown
}

// The second shutdown finds the driver off, with a callback set since the first.
static void test_shutdown_drops_callbacks(void)
{
    ShineHwConfig cfg = start_vga();
    s_vsync_cb_hits = 0u;
    shine_hw_set_vsync_callback(reentrant_vsync_cb, NULL);
    shine_hw_wait_vsync();
    assert(s_vsync_cb_hits == 1u);
    shine_hw_shutdown();
    assert(shine_hw_init(&cfg));
    shine_hw_wait_vsync();
    assert(s_vsync_cb_hits == 1u);

    shine_hw_shutdown();
    shine_hw_set_vsync_callback(reentrant_vsync_cb, NULL);
    shine_hw_shutdown();
    assert(shine_hw_init(&cfg));
    shine_hw_wait_vsync();
    assert(s_vsync_cb_hits == 1u);
}

static void test_shutdown_drops_list_buffers(void)
{
    ShineHwConfig cfg = start_vga();
    const uint32_t sizes[SHINE_HW_LIST_COUNT] = {0u, 32u, 32u, 32u, 32u};
    assert(shine_hw_set_list_buffers(align32_buf, sizeof(align32_buf), sizes));
    for (ShineHwList list = 0; list < SHINE_HW_LIST_COUNT; ++list)
        assert(shine_hw_list_cursor(list));
    shine_hw_shutdown();
    for (ShineHwList list = 0; list < SHINE_HW_LIST_COUNT; ++list)
        assert(!shine_hw_list_cursor(list));
    assert(shine_hw_init(&cfg));
    for (ShineHwList list = 0; list < SHINE_HW_LIST_COUNT; ++list)
        assert(!shine_hw_list_cursor(list));
}

// A failed stop of channel 2 outlasts shutdown. Initialization fails until the
// channel stops.
static void test_init_after_failed_stop(void)
{
    ShineHwConfig cfg = start_vga();
    shine_hw_host_set_auto_progress(false);
    shine_hw_host_set_dma_stuck(true);
    shine_hw_set_wait_callback(blank_while_waiting, NULL);
    shine_hw_begin_scene();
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

    // Without a clock of its own, a mode change keeps the last one.
    comp.host = (ShineHwHost){0};
    assert(shine_hw_reconfigure(&comp));

    uint32_t wait_in = 0u, wait_out = 0u, release = 0u;
    shine_hw_begin_scene();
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
    shine_hw_host_fire_irq(IRQ_OPAQUE_END, 0u);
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

static void test_direct_output_lifecycle(void)
{
    start_vga();
    const ShineOutput *out = shine_hw_output();
    assert(out && out->writer && out->open && out->close);

    // Must fail before begin_scene or out of range.
    assert(!out->open(SHINE_SOLID));
    assert(!out->open((ShineList)99));

    shine_hw_begin_scene();
    // Cannot open non-SOLID before SOLID.
    assert(!out->open(SHINE_BLENDED));

    assert(out->open(SHINE_SOLID));
    // During direct_frame, list-buffer / direct-opaque APIs refuse access.
    assert(!shine_hw_direct_opaque());
    assert(shine_hw_list_cursor(SHINE_HW_LIST_OPAQUE_POLY) == NULL);
    assert(shine_hw_list_room(SHINE_HW_LIST_OPAQUE_POLY, out->writer->dest) == 0u);
    assert(!out->open(SHINE_SOLID));
    assert(!out->open(SHINE_PUNCH));

    uint32_t *pkt = (uint32_t *)out->writer->dest;
    pkt[0] = 0x80800000u;
    out->writer->dest = pkt + 8;
    assert(out->close());
    assert(shine_hw_stats()->list_bytes[SHINE_HW_LIST_OPAQUE_POLY] == 32u);

    // Re-opening SOLID fails, opening BLENDED works once.
    assert(!out->open(SHINE_SOLID));
    assert(out->open(SHINE_BLENDED));
    pkt = (uint32_t *)out->writer->dest;
    pkt[0] = 0x82800000u;
    out->writer->dest = pkt + 8;
    assert(out->close());
    assert(shine_hw_stats()->list_bytes[SHINE_HW_LIST_TRANS_POLY] == 32u);
    assert(!out->open(SHINE_BLENDED));

    shine_hw_end_scene();
    shine_hw_flip(NULL, NULL, NULL);

    // Sealing with an unclosed SOLID list still completes cleanly.
    shine_hw_begin_scene();
    assert(out->open(SHINE_SOLID));
    shine_hw_end_scene();
    shine_hw_flip(NULL, NULL, NULL);
}

static void test_input_validation_and_shutdown_irq(void)
{
    shine_hw_host_reset_mock();
    // Background setters require an initialized driver.
    assert(!shine_hw_set_back_header(0xc8800000u, 0x208004c0u));
    shine_hw_set_back_color(0x11223344u, 0x55667788u, 0x99aabbccu);

    ShineHwConfig bad = default_vga_cfg();
    bad.video = (ShineHwVideo)99;
    assert(!shine_hw_init(&bad));
    bad = default_vga_cfg();
    bad.cable = (ShineHwCable)99;
    assert(!shine_hw_init(&bad));
    bad = default_vga_cfg();
    bad.video = SHINE_HW_VIDEO_PAL;
    bad.cable = SHINE_HW_CABLE_COMPOSITE;
    bad.pal_ext = true;
    bad.pal_ext_ratio = 5u;
    assert(!shine_hw_init(&bad));

    // Stride width ignores 0, unaligned, and > 992, accepts 32..992 multiples of 32.
    start_vga();
    shine_hw_set_stride_width(128u);
    assert((shine_hw_host_read_pvr(0x0e4u) & 0x1fu) == 4u);
    shine_hw_set_stride_width(0u);
    shine_hw_set_stride_width(48u);
    shine_hw_set_stride_width(1024u);
    assert((shine_hw_host_read_pvr(0x0e4u) & 0x1fu) == 4u);
    shine_hw_set_stride_width(992u);
    assert((shine_hw_host_read_pvr(0x0e4u) & 0x1fu) == 31u);

    // Shutdown disables back-header updates again cleanly.
    shine_hw_shutdown();
    assert(!shine_hw_set_back_header(0xc8800000u, 0x208004c0u));
}

static void test_ta_input_ready(void)
{
    shine_hw_shutdown();
    assert(shine_hw_ta_input_ready());

    ShineHwConfig cfg = shine_hw_default_config();
    assert(shine_hw_init(&cfg));
    uint32_t sizes[SHINE_HW_LIST_COUNT] = {0, 2048, 2048, 2048, 2048};
    assert(shine_hw_set_list_buffers(align32_buf, sizeof align32_buf, sizes));
    shine_hw_host_set_auto_progress(false);
    assert(shine_hw_ta_input_ready());

    shine_hw_begin_scene();
    shine_hw_host_fire_irq(0u, ERR_PARAM_OVERFLOW);
    shine_hw_end_scene();
    shine_hw_host_fire_irq(IRQ_OPAQUE_END, 0u);
    fire_blank_lists_done();
    assert(!shine_hw_scene_open());
    assert(!shine_hw_stats()->ta_busy);
    assert(!shine_hw_ta_input_ready());

    shine_hw_host_fire_irq(IRQ_RENDER_END, 0u);
    shine_hw_acquire_next_ta();
    assert(shine_hw_ta_input_ready());
    shine_hw_shutdown();
}

static void test_direct_list_open_guards(void)
{
    start_vga();
    const ShineOutput *out = shine_hw_output();

    // Double open without close and double close without open are refused.
    shine_hw_begin_scene();
    assert(out->open(SHINE_SOLID));
    assert(!out->open(SHINE_SOLID));
    assert(!out->open(SHINE_PUNCH));
    uint32_t *w = (uint32_t *)out->writer->dest;
    memset(w, 0, 32u);
    out->writer->dest = w + 8;
    assert(out->close());
    assert(!out->close());
    assert(shine_hw_stats()->list_bytes[SHINE_HW_LIST_OPAQUE_POLY] == 32u);

    // Opening a second list and calling shine_hw_end_scene closes it cleanly.
    assert(out->open(SHINE_PUNCH));
    assert(!out->open(SHINE_BLENDED));
    w = (uint32_t *)out->writer->dest;
    memset(w, 0, 64u);
    out->writer->dest = w + 16;
    shine_hw_end_scene();
    assert(shine_hw_stats()->list_bytes[SHINE_HW_LIST_PUNCH_POLY] == 64u);
    assert(!out->close());

    // Ending a scene while SHINE_SOLID is open preserves its streamed bytes.
    shine_hw_flip(NULL, NULL, NULL);
    shine_hw_begin_scene();
    assert(out->open(SHINE_SOLID));
    w = (uint32_t *)out->writer->dest;
    memset(w, 0, 96u);
    out->writer->dest = w + 24;
    shine_hw_end_scene();
    assert(shine_hw_stats()->list_bytes[SHINE_HW_LIST_OPAQUE_POLY] == 96u);
    shine_hw_shutdown();

    // 512-line VGA exceeds TA's 15-row cap and must be rejected; 240-line extended PAL copies only 8 tile rows;
    // permanent-vector shutdown (!shared_irq && !remove_irq) restores saved level-6 masks.
    shine_hw_host_reset_mock();
    ShineHwConfig vga512 = default_vga_cfg();
    vga512.height = 512u;
    assert(!shine_hw_init(&vga512));

    ShineHwConfig pal240 = default_vga_cfg();
    pal240.video = SHINE_HW_VIDEO_PAL;
    pal240.cable = SHINE_HW_CABLE_COMPOSITE;
    pal240.height = 240u;
    pal240.pal_ext = true;
    pal240.pal_ext_ratio = 4u;
    pal240.host = (ShineHwHost){0};
    assert(shine_hw_init(&pal240));
    uint32_t mask8[8] = {1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u};
    shine_hw_begin_scene();
    shine_hw_set_trans_mod_tiles(mask8);
    shine_hw_set_presort_tiles(mask8);
    shine_hw_discard_scene();
    shine_hw_shutdown();
}

int main(void)
{
    test_direct_output_lifecycle();
    test_input_validation_and_shutdown_irq();
    test_scanout();
    test_framebuffer_formats();
    test_scanout_offsets();
    test_scanout_offsets_doubled(320u);
    test_scanout_offsets_doubled(640u);
    test_fields_stay_in_framebuffer();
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
    test_waits_ignore_timer();
    test_waits_end_without_blanks();
    test_waits_outlast_many_polls();
    test_hung_render_recovery();
    test_ta_timeout_spares_render();
    test_recovery_empties_ready_queue();
    test_region_order();
    test_trans_mod_tile_culling(false);
    test_trans_mod_tile_culling(true);
    test_midframe_close_opaque_and_dma_chain();
    test_acquire_next_ta_without_flip_and_with_rtt();
    test_unshared_modifier_tail();
    test_zero_copy_shared_trans_mod_dma();
    test_vram_alloc_too_large();
    test_vram_move();
    test_vram_free_refuses_small_vq();
    test_small_vq_page_needs_two_blocks();
    test_compact_needs_callback();
    test_no_alloc_while_compacting();
    test_compact_around_small_vq_page();
    test_compact_full_block_list();
    test_compact_single_block();
    test_list_buffers_too_large();
    test_submitted_scene_owns_buffers();
    test_marked_opaque_needs_no_header();
    test_closed_opaque_list();
    test_shared_span_excludes_direct_writes();
    test_shared_span_needs_header();
    test_uncommitted_span_rejects_scene();
    test_texture_target_bounds();
    test_texture_taller_than_binning();
    test_rejected_texture_scene();
    test_texture_binning_timeout();
    test_texture_render_ends_in_wait_callback();
    test_texture_render_timeout();
    test_flicker_free_clip();
    test_texture_render_scale();
    test_wide_vga();
    test_refused_mode();
    test_pal_extended_height();
    test_vga_320x240();
    test_reconfigure_refuses_open_scene();
    test_reconfigure_waits_for_binned_scene();
    test_reconfigure_clears_list_ends();
    test_background_plane();
    test_background_covers_rendered_size();
    test_reconfigure_keeps_background_and_blanking();
    test_init_resets_background_and_blanking();
    test_interlace_shows_on_field_zero();
    test_flip_without_picture(false);
    test_flip_without_picture(true);
    test_longest_flip_interval(false);
    test_longest_flip_interval(true);
    test_flip_after_blanks_return();
    test_release_ignores_earlier_switch();
    test_reentrant_callback();
    test_shutdown_drops_callbacks();
    test_shutdown_drops_list_buffers();
    test_init_after_failed_stop();
    test_vram_and_small_vq();
    test_render_to_texture_and_regs();
    test_host_hooks_and_cable_detect();
    test_ta_input_ready();
    test_direct_list_open_guards();
    return 0;
}
