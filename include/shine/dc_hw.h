#ifndef SHINE_DC_HW_H
#define SHINE_DC_HW_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Reserve the top of VRAM for textures. Supply the same setting to the
// driver and its callers. The rest splits equally between two TA + FB banks.
#ifndef SHINE_HW_TEXTURE_BYTES
#define SHINE_HW_TEXTURE_BYTES 0x00400000u
#endif

#ifdef __cplusplus
extern "C" {
#endif

// PowerVR2 CLX2 list indices, matching PCW bits 24..26.
typedef enum {
    SHINE_HW_LIST_OPAQUE_POLY = 0,
    SHINE_HW_LIST_OPAQUE_MOD = 1,
    SHINE_HW_LIST_TRANS_POLY = 2,
    SHINE_HW_LIST_TRANS_MOD = 3,
    SHINE_HW_LIST_PUNCH_POLY = 4,
    SHINE_HW_LIST_COUNT = 5
} ShineHwList;

typedef enum {
    SHINE_HW_VIDEO_NTSC = 0,
    SHINE_HW_VIDEO_VGA = 1,
    SHINE_HW_VIDEO_PAL = 2
} ShineHwVideo;

typedef enum {
    SHINE_HW_CABLE_VGA = 0,
    SHINE_HW_CABLE_RESERVED = 1,
    SHINE_HW_CABLE_RGB = 2,
    SHINE_HW_CABLE_COMPOSITE = 3
} ShineHwCable;

typedef enum {
    SHINE_HW_FB_RGB565 = 0,
    SHINE_HW_FB_RGB555 = 1,
    SHINE_HW_FB_ARGB1555 = 3,
    SHINE_HW_FB_RGB888 = 4,
    SHINE_HW_FB_ARGB8888 = 5
} ShineHwFbFormat;

// Texture pixel formats, matching TCW bits 27..29.
typedef enum {
    SHINE_HW_TEX_ARGB1555 = 0,
    SHINE_HW_TEX_RGB565 = 1,
    SHINE_HW_TEX_ARGB4444 = 2,
    SHINE_HW_TEX_YUV422 = 3,
    SHINE_HW_TEX_BUMP = 4,
    SHINE_HW_TEX_PAL4 = 5,
    SHINE_HW_TEX_PAL8 = 6
} ShineHwTexFormat;

typedef enum {
    SHINE_HW_PAL_ARGB1555 = 0,
    SHINE_HW_PAL_RGB565 = 1,
    SHINE_HW_PAL_ARGB4444 = 2,
    SHINE_HW_PAL_ARGB8888 = 3
} ShineHwPaletteFormat;

typedef struct {
    // Optional OS hooks for shine_hw_init and shine_hw_shutdown.
    // install_irq runs with IRQs masked; wire isr to SH-4 INTEVT 0x320.
    // Leave NULL when wired statically.
    void (*install_irq)(int32_t (*isr)(void), void *ctx);
    void (*remove_irq)(void *ctx);
    // Optional ISR-safe monotonic 32-bit up-counter; NULL reads SH-4 TMU0.
    uint32_t (*read_ticks)(void *ctx);
    void *ctx;
} ShineHwHost;

typedef struct {
    ShineHwVideo video;
    ShineHwCable cable;
    ShineHwFbFormat fb_format;
    uint16_t width;        // 320 or 640
    uint16_t height;       // 240, 480, or PAL extended 496..560
    bool interlace;        // true for 480i/576i TV modes, false for VGA/240p
    // On TV, this allows a flip on either field. Pure interlace flips on field zero.
    bool pseudo_noninterlace;
    bool pal_ext;
    uint8_t pal_ext_ratio; // 0..4 selects 496..560 lines in 16-line steps
    bool dither;
    bool anti_alias;
    uint8_t vsync_count;   // Flip boundaries per picture. Zero means one.
    bool enable_ocram;     // Enable 8 KiB SH-4 Operand Cache RAM at 0x7C000000
    ShineHwHost host;      // OS IRQ and tick hooks; zero for static VBR + TMU0
} ShineHwConfig;

// Snapshot at the last framebuffer switch. submitted is the latest serial
// to finish binning. displayed identifies the picture that reached scanout.
// when is an ascending tick count. render is that picture's render duration in ticks.
typedef struct {
    uint32_t submitted;
    uint32_t displayed;
    uint32_t shown;
    uint32_t blank;
    uint32_t when;
    uint32_t render;
} ShineHwFlip;

// The displayed framebuffer in the 32-bit VRAM view. Read whole words
// before the next display switch. The inactive buffer can be overwritten.
typedef struct {
    const volatile uint32_t *pixels;
    uint32_t width;
    uint32_t height;
    ShineHwFbFormat format;
} ShineHwScanout;

typedef struct {
    uint32_t blanks;
    uint32_t shown;
    uint32_t ta_time;  // OP close through final TA completion, including CPU overlap.
    uint32_t render_start_tcnt; // Descending timer at the last CORE kick.
    uint32_t render_time;
    uint32_t shown_render_time;
    uint32_t render_timeouts;
    uint32_t ta_timeouts;
    uint32_t isp_overflows;
    uint32_t ol_overflows;
    uint32_t strip_overruns;
    uint32_t list_faults;
    // The opaque list reports the ISP parameter bytes in use at submission.
    // The deferred lists report their payload before the end-of-list word,
    // zero for a blank list. dma_bytes is what channel 2 actually moved.
    uint32_t list_bytes[SHINE_HW_LIST_COUNT];
    uint32_t list_max_bytes[SHINE_HW_LIST_COUNT];
    uint32_t skipped_tm_tiles;
    uint32_t saved_tm_bytes;
    uint8_t ta_busy;
    uint8_t core_busy;
    uint8_t flip_pending;
    uint8_t active_ta_bank;
    uint8_t display_fb;
    uint8_t ready_count;
    // Bit n tracks list n in both masks. Empty lists still report completion.
    uint8_t lists_sent;
    uint8_t lists_done;
    uint32_t ta_wait;   // Portion of the last flip through TA completion.
    uint32_t dma_time;  // First list DMA kick to last Ch2 completion IRQ.
    uint32_t dma_bytes; // Includes EOL, empty lists and OM spans replayed to TM.
    uint32_t dma_jobs;
} ShineHwStats;


typedef void (*ShineHwCallback)(void *arg);

// Read Dreamcast Port A video cable sense pins (0xFF800030 bits 8..9).
// default_config probes the cable and picks 640x480 RGB565 VGA or NTSC.
ShineHwCable shine_hw_detect_cable(void);
ShineHwConfig shine_hw_default_config(void);

// Configure CLX2 scanout, the 2-FB ring, both TA banks, and texture VRAM.
// Requires exclusive Holly Level-6, SH-4 Ch2 DMA, and SQ/QACR ownership.
// Blocking waits require IRQs enabled. Shutdown detaches hooks and callbacks.
bool shine_hw_init(const ShineHwConfig *cfg);

// Change modes between scenes. An open scene or a DMA fault blocks the switch.
// An initialized driver keeps the installed IRQ hooks and its texture allocations.
bool shine_hw_reconfigure(const ShineHwConfig *cfg);
void shine_hw_shutdown(void);

// True if channel 2 failed to stop. It can still read its source, and a YUV
// upload can still write its texture. Keep both allocated and untouched until
// shutdown or initialization clears the fault. If a shutdown leaves the fault
// set, a later one tries again.
bool shine_hw_dma_faulted(void);

// Supply 32-byte-aligned main RAM while idle. SH-4 accepts P0, P1 or P2 aliases.
// list_bytes gives payload sizes. Each nonzero size rounds up to 32 bytes,
// then needs another 32 bytes for the terminator. Opaque polygons stream
// directly to the TA, so the driver ignores list_bytes[0].
bool shine_hw_set_list_buffers(void *storage, size_t bytes,
                               const uint32_t list_bytes[SHINE_HW_LIST_COUNT]);

// Frame submission and 2-FB presentation lifecycle (single foreground owner).
// After acquire_next_ta or flip, check shine_hw_dma_faulted before
// reusing the list storage. A transfer timeout can leave it in use.
void shine_hw_begin_scene(void);
bool shine_hw_scene_open(void);
// Drop an open picture without submitting it or advancing the flip interval.
// Fails once the opaque list is closed or submission owns the buffers.
bool shine_hw_discard_scene(void);

// Commit the next unwritten address on a 32-byte boundary.
// Room is in bytes, excluding the terminator. Direct opaque writes on SH-4
// report UINT32_MAX while open because they bypass the staging buffer.
uint32_t *shine_hw_list_cursor(ShineHwList list);
uint32_t shine_hw_list_room(ShineHwList list, const void *cursor);
void shine_hw_list_commit(ShineHwList list, uint32_t *cursor);
bool shine_hw_direct_opaque(void);
// Mark direct writes that bypass list_commit so close skips the empty header.
void shine_hw_mark_opaque_written(void);
void shine_hw_close_opaque(void);

// Replay opaque modifiers for translucent receivers without copying the geometry.
// Supply whole packets starting with a header and at least one triangle (96 bytes).
// Align the span to 32 bytes and commit it to the opaque modifier list before submission.
// Reserve at least 32 payload bytes in the translucent modifier buffer.
// Shared spans exclude direct writes to that list. False means the span was not queued.
bool shine_hw_share_trans_mod(const void *om_start, uint32_t bytes);
uint32_t shine_hw_shared_trans_mod_bytes(void);

// On 640x480 displays without AA, bit x of row y enables translucent
// modifiers for tile (x, y). The driver copies 15 rows for this scene.
// NULL enables every tile. An empty mask skips the payload but still closes the list.
void shine_hw_set_trans_mod_tiles(const uint32_t tile_rows[15]);
void shine_hw_reject_scene(void);
// A loop may call these two and never shine_hw_flip. Each picture then shows at
// the first flip boundary after its render, and vsync_count has no effect.
// shine_hw_acquire_next_ta paces the loop. It returns once the picture before
// the one that just ended has shown, or sooner if a scene was dropped.
void shine_hw_end_scene(void);
void shine_hw_acquire_next_ta(void);
// The optional outputs are ascending tick timestamps at entry, exit and release.
// With a picture queued, release records the last framebuffer switch during the wait.
// It defaults to exit when no picture was queued or no switch occurred.
// Use shine_hw_last_flip to identify the picture actually shown.
void shine_hw_flip(uint32_t *wait_in_out, uint32_t *wait_exit_out,
                   uint32_t *release_out);

// Render the open scene to a 16-bit linear surface inside 64-bit texture VRAM.
// offset_64 is a byte offset aligned to eight bytes. The rectangle must fit the active mode.
// The row pitch in pixels must cover width and be divisible by four.
// is_stride selects the programmed stride instead of width.
// A failure before submission leaves the scene open. Submission consumes
// the scene and rearms the TA unless channel 2 fails to stop.
// The target is undefined on false.
bool shine_hw_render_to_texture(uint32_t offset_64, uint32_t width,
                                uint32_t height, ShineHwTexFormat fmt,
                                bool is_stride);

// Display & rasterizer state registers.
// Returns a zeroed view when no display is configured.
ShineHwScanout shine_hw_scanout(void);
void shine_hw_wait_vsync(void);
void shine_hw_set_vsync_count(uint32_t count);
void shine_hw_blank_display(bool blank);
// Offsets of the picture from the configured origin. x counts pixels of a line
// 640 wide, and y counts lines of the field. A picture 320 wide shows each pixel
// twice, and one 240 high on VGA shows each row on two lines. The picture's
// bottom edge never moves down: a shift drops the rows that would pass it. An
// offset out of range is ignored.
void shine_hw_adjust_display(int32_t x, int32_t y);
void shine_hw_set_border_color(uint32_t argb);
// The background plane has XYZ and one packed color per vertex.
// Headers requiring texture coordinates or a second color are rejected.
bool shine_hw_set_back_header(uint32_t isp, uint32_t tsp);
void shine_hw_set_back_color(uint32_t top_argb, uint32_t mid_argb,
                             uint32_t bot_argb);
void shine_hw_set_shadow_scale(bool enable, uint8_t scale);
void shine_hw_set_color_clamp(uint32_t min_argb, uint32_t max_argb);
void shine_hw_set_cull_value(float area);
void shine_hw_set_palette_format(ShineHwPaletteFormat format);
// Palette indices and counts are in colors. The active palette format
// selects 16- or 32-bit entries in the caller's packed array.
bool shine_hw_palette_write(uint32_t first, const void *colors, uint32_t count);
bool shine_hw_palette_read(void *colors, uint32_t first, uint32_t count);
void shine_hw_set_fog_table_color(uint32_t argb);
// Hardware encoding: 8-bit mantissa followed by an 8-bit signed exponent.
void shine_hw_set_fog_density(uint16_t density);
// One opacity byte per sample. The hardware interpolates adjacent samples.
void shine_hw_set_fog_table(const uint8_t samples[128]);
// Set the texture pitch in pixels. Use multiples of 32 from 32 through 992.
void shine_hw_set_stride_width(uint32_t width);
// Inclusive pixel bounds. Invalid rectangles leave the current clip unchanged.
void shine_hw_set_pixel_clip(uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1);

// Callbacks run in ISR or spin-wait context; avoid blocking or lifecycle calls.
void shine_hw_set_vsync_callback(ShineHwCallback fn, void *arg);
void shine_hw_set_hsync_callback(ShineHwCallback fn, void *arg);
// The end-of-render callback runs before the next render can start. Registers
// that a render reads, such as the fog table, can change there without tearing.
// A render that hangs is stopped without a call.
void shine_hw_set_eor_callback(ShineHwCallback fn, void *arg);
void shine_hw_set_wait_callback(ShineHwCallback fn, void *arg);

// Stats are live and may change between reads. last_flip copies a single
// presentation record with interrupts masked.
const volatile ShineHwStats *shine_hw_stats(void);
ShineHwFlip shine_hw_last_flip(void);
int32_t shine_hw_isr(void);

// 64-bit Texture VRAM allocator and Small-VQ shared codebook page manager.
// Returns offsets in the top SHINE_HW_TEXTURE_BYTES of the 8 MiB address
// space, or UINT32_MAX on failure.
// Match vram_alloc with vram_free, and alloc_small_vq with free_small_vq.
uint32_t shine_hw_vram_alloc(uint32_t bytes);
bool shine_hw_vram_free(uint32_t offset_64);
uint32_t shine_hw_vram_alloc_small_vq(uint32_t width, bool mipmapped);
bool shine_hw_vram_free_small_vq(uint32_t offset_64, uint32_t width,
                                 bool mipmapped);
// Forget all allocations, including shared pages. Existing offsets may be reused.
void shine_hw_vram_reset(void);
void shine_hw_vram_stats(uint32_t *total_free, uint32_t *largest_block,
                         uint32_t *arena_capacity);

// Upload or read back 64-bit Texture VRAM within 8 MiB.
// Serialize SQ producers with vram_write; avoid SQ uploads inside callbacks.
// A write bursts only while no scene is open and the TA and channel 2 are idle,
// from a source aligned to 4 bytes to an offset aligned to 32. Otherwise it goes
// a word at a time, as do the last bytes short of 32.
// A burst masks interrupts for up to 8 KiB at a time. It may prefetch the cache
// line after the source.
void shine_hw_vram_write(uint32_t offset_64, const void *src, uint32_t bytes);
void shine_hw_vram_read(void *dst, uint32_t offset_64, uint32_t bytes);

// Convert 16x16 YUV420 macroblocks (Cb, Cr, then four Y blocks in raster
// order) to a linear YUV422 texture. The 32-byte-aligned RAM source holds
// width * height * 3/2 bytes. Each dimension is a multiple of 16 up to
// 1024. Supply width * height * 2 bytes at an 8-byte-aligned texture offset.
// Call on the foreground thread with IRQs enabled and list DMA idle.
// Waits for both channel 2 and the converter, without calling the wait hook.
// Fails from a TA overflow until acquire_next_ta, discard_scene or
// render_to_texture resets the TA.
// On failure check shine_hw_dma_faulted() before recycling the source or the texture.
bool shine_hw_upload_yuv420(uint32_t offset_64, const void *src,
                            uint32_t width, uint32_t height);

// Move a 64-bit VRAM span, or compact movable blocks around pinned VQ pages.
// Call compact while idle with a non-NULL on_move callback and exclusive
// allocator ownership. Update only texture handles inside on_move. Compact moves
// nothing during a DMA fault.
// After compaction, rebuild affected materials and rebind moved stage textures.
typedef void (*ShineHwVramMoveFn)(uint32_t old_offset_64,
                                  uint32_t new_offset_64, void *user);
void shine_hw_vram_move(uint32_t dst_offset_64, uint32_t src_offset_64,
                        uint32_t bytes);
void shine_hw_vram_compact(ShineHwVramMoveFn on_move, void *user);

#ifndef __sh__
// Host simulation hooks for unit testing the CLX2 driver without hardware.
void shine_hw_host_reset_mock(void);
void shine_hw_host_set_auto_progress(bool enable);
void shine_hw_host_set_dma_stuck(bool stuck);
void shine_hw_host_set_cable(ShineHwCable cable);
uint32_t shine_hw_host_read_pvr(uint32_t reg_offset);
uint32_t shine_hw_host_read_vram32(uint32_t offset_32);
// Drain PVR register writes oldest-first into regs/vals (up to cap).
// Returns the total writes recorded since the previous call.
uint32_t shine_hw_host_take_writes(uint32_t *regs, uint32_t *vals,
                                   uint32_t cap);
void shine_hw_host_fire_irq(uint32_t normal_bits, uint32_t error_bits);
#endif

#ifdef __cplusplus
}
#endif

#endif
