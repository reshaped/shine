#ifndef SHINE_DC_HW_H
#define SHINE_DC_HW_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <shine/floats.h>

// Reserve space for textures at the top of VRAM. The size must be less than 8
// MiB and a positive multiple of 256 bytes. Each TA and framebuffer pair gets
// half the rest. Initialization and mode changes fail if the mode won't fit.
// Build the driver and its callers with the same value.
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
    // Called with interrupts masked. Install isr for INTEVT 0x320, and remove
    // it again at shutdown. Leave both NULL if your vector table already calls
    // shine_hw_isr.
    void (*install_irq)(int32_t (*isr)(void), void *ctx);
    void (*remove_irq)(void *ctx);
    // Optional ISR-safe source of ticks, for timestamps and durations only. It
    // must count up and wrap past 0xffffffff. NULL reads SH-4 timer 0. The
    // driver never starts or checks that timer, so it must already be counting
    // down, with 0xffffffff in TCOR0. Supply a hook if a scheduler reloads
    // timer 0. In a mode change, NULL keeps the current clock.
    uint32_t (*read_ticks)(void *ctx);
    void *ctx; // passed to each hook; keep it valid until shutdown
    // The platform routes and acknowledges Holly events and forwards them
    // to shine_hw_events. Shine leaves the level 6 interrupt masks alone.
    bool shared_irq;
} ShineHwHost;

typedef struct {
    ShineHwVideo video;
    ShineHwCable cable;
    ShineHwFbFormat fb_format;
    uint16_t width;        // 320 or 640, or 704 or 832 on 480-line VGA
    uint16_t height;       // 240 or 480, before pal_ext
    // VGA ignores the next two flags. On TV, 240 lines are progressive if both
    // are false. With either flag, both fields show all 240. At 480 lines or
    // more the flags choose one of three interlaced modes:
    //
    //   both false           CORE scales each picture to half its height, and
    //                        both fields show the same lines.
    //   pseudo_noninterlace  The framebuffer keeps every line, and each field
    //                        shows every other one.
    //   interlace alone      The same, but a new picture can appear only on
    //                        field zero, every second blank.
    bool interlace;
    bool pseudo_noninterlace;
    // PAL only. Ratios 0..4 stretch 480 lines to 496..560 in steps of 16, or 240
    // lines to 248..280 in steps of 8. Draw the picture at its original height.
    bool pal_ext;
    uint8_t pal_ext_ratio;
    bool dither;
    bool anti_alias;
    // Flip boundaries per picture. Zero means one. A flip boundary is a blank
    // at which a new picture can appear.
    uint8_t vsync_count;
    // Turn half of the SH-4's data cache into 8 KiB of RAM at 0x7c001000. Only
    // shine_hw_init reads this, and the driver never turns the RAM off.
    bool enable_ocram;
    ShineHwHost host;
    bool extended_blanking; // 832x480 only, 909 clocks by 495 lines for emulators
} ShineHwConfig;

// State at the last framebuffer switch. Pictures are numbered from 1 as they
// finish binning: submitted is the newest, displayed the one now shown. render
// is its render duration in ticks.
typedef struct {
    uint32_t submitted;
    uint32_t displayed;
    uint32_t shown; // ShineHwStats.shown, the count of switches
    uint32_t blank; // ShineHwStats.blanks
    uint32_t when;  // in ticks, counting up
    uint32_t render;
} ShineHwFlip;

// The displayed framebuffer in the 32-bit VRAM view. Width and height give the
// stored dimensions in pixels before cropping or line doubling. Read it in
// 32-bit words, and before the next switch. After that the renderer may reuse
// it.
typedef struct {
    const volatile uint32_t *pixels;
    uint32_t width;
    uint32_t height;
    ShineHwFbFormat format;
} ShineHwScanout;

typedef struct {
    uint32_t blanks;
    uint32_t shown;
    uint32_t ta_time;  // from closing the opaque list to the end of binning
    uint32_t render_time;
    uint32_t shown_render_time;
    uint32_t render_timeouts;
    uint32_t ta_timeouts;
    uint32_t isp_overflows;
    uint32_t ol_overflows;
    uint32_t strip_overruns;
    uint32_t list_faults;
    // Bytes of packets without terminators. With manual list buffers the
    // opaque count measures VRAM parameters at submission instead.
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
    uint32_t ta_wait;   // how long the last flip waited for binning
    // dma_jobs and dma_bytes count list transfers confirmed by a completion
    // interrupt for this submission. They include empty lists, terminators
    // and replayed modifier spans. YUV uploads do not count.
    // dma_time counts ticks from the first list DMA kick to the last
    // completion interrupt. It stays zero until then, even on a DMA timeout.
    uint32_t dma_time;
    uint32_t dma_bytes;
    uint32_t dma_jobs;
    // Timer when the last render started. It counts down: ~render_start_tcnt
    // is on the clock of ShineHwFlip.when.
    uint32_t render_start_tcnt;
    uint32_t vertex_bytes;       // last completed TA bank, excluding the background
    uint32_t opb_overflow_bytes; // peak extra object-list storage since init
} ShineHwStats;

typedef void (*ShineHwCallback)(void *arg);

// The cable now plugged in, and a configuration for it: 640x480 RGB565,
// dithered, VGA on a VGA cable and otherwise NTSC with pseudo_noninterlace,
// also on a PAL console.
ShineHwCable shine_hw_detect_cable(void);
ShineHwConfig shine_hw_default_config(void);

// Take over the display, both TA banks and the texture memory. The driver then
// owns DMA channel 2 and both store queues during submission. It also owns
// Holly's level 6 interrupt unless shared_irq is set. Service interrupts with
// a handler; waits that call the wait callback can instead poll shine_hw_isr
// there with level 6 masked, though YUV uploads still require interrupt
// delivery. Each wait ends after a set number of vertical blanks, or once
// blanks stop arriving.
// Initialization forgets the list buffers and every texture allocated before
// it. An invalid mode leaves a running driver alone; if initialization fails
// after shutting it down, the driver stays off and shine_hw_dma_faulted tells
// whether DMA buffers remain in use. Shutdown detaches hooks and callbacks.
// Callbacks set while the driver is off last through initialization.
bool shine_hw_init(const ShineHwConfig *cfg);

// Change modes between scenes, or initialize a driver that is off. In a driver
// that is on, an open scene or a DMA fault blocks the switch.
// So does submitted work that is unfinished after 60 blanks. A finished picture
// that still waits for its blank is dropped.
// An initialized driver keeps the installed IRQ hooks, the list buffers, its
// texture allocations, the background and blanking. The pixel clip and the
// display offset return to the new mode's defaults.
bool shine_hw_reconfigure(const ShineHwConfig *cfg);
void shine_hw_shutdown(void);

// True if channel 2 failed to stop. It may still read the source buffer.
// A YUV upload may also write the destination texture. Leave both allocated
// and untouched until shutdown or initialization clears the fault.
// If shutdown fails to stop the channel, the next shutdown tries again.
bool shine_hw_dma_faulted(void);

// Supply 32-byte-aligned main RAM while idle. SH-4 accepts P0, P1 or P2 aliases.
// list_bytes gives payload sizes. Each nonzero size rounds up to 32 bytes,
// then needs another 32 bytes for the terminator. Opaque polygons stream
// directly to the TA, so the driver ignores list_bytes[0]. The manual cursor
// API needs this even for opaque-only scenes. For shine_hw_output, skip
// this call. storage must be valid even when bytes is zero. Keep it until a later call
// replaces it, or until the driver shuts down without a DMA fault. A call that
// returns false changes nothing.
bool shine_hw_set_list_buffers(void *storage, size_t bytes,
                               const uint32_t list_bytes[SHINE_HW_LIST_COUNT]);

// After shine_hw_init and shine_hw_set_list_buffers, draw a frame in this
// order:
//
//     shine_hw_begin_scene();
//     // For each list with packets, check its cursor and remaining room
//     // before writing, then commit the address after the last packet.
//     uint32_t *dst = shine_hw_list_cursor(list);
//     if (dst && packet_bytes <= shine_hw_list_room(list, dst))
//         shine_hw_list_commit(list, write_packets(dst));
//     else
//         shine_hw_reject_scene();
//     shine_hw_end_scene();
//     shine_hw_flip(NULL, NULL, NULL);
//
// For the frame API, use shine_begin(view, shine_hw_output()) and shine_end
// between begin_scene and end_scene instead. This path needs no list buffers;
// on SH-4, keep each direct list below 8 MiB before its terminator. If
// shine_end fails, call shine_hw_reject_scene before shine_hw_end_scene to
// suppress the partial picture.
//
// Use a single foreground owner for frame submission and presentation. After
// shine_hw_acquire_next_ta or shine_hw_flip, check shine_hw_dma_faulted before
// reusing the list storage. A transfer timeout can leave it in use.
//
// If channel 2 is busy before the opaque list closes, direct output is
// unavailable. In that case shine_hw_close_opaque, shine_hw_end_scene and
// shine_hw_flip leave the scene open for retry, and shine_hw_begin_scene
// continues it. Check shine_hw_scene_open after shine_hw_flip. Once the opaque
// list closes, deferred lists can queue behind DMA.

// Taking a cursor alone does not open a scene. To discard direct writes before
// the first commit or mark, call shine_hw_begin_scene before writing.
void shine_hw_begin_scene(void);
bool shine_hw_scene_open(void);
// Use only with an initialized driver. With interrupts masked, require both
// !shine_hw_scene_open() and shine_hw_ta_input_ready() before a direct texture
// burst. Keep interrupts masked through the burst.
bool shine_hw_ta_input_ready(void);

// Drop the open scene without advancing the flip interval. The driver waits
// for the previous render before resetting the TA. A timeout drops that
// render too. Returns true without a reset when idle.
// Returns false if the driver is off or shutting down, the caller is in a
// callback, the opaque list is closed or a submission owns the buffers.
// With an open scene, it also returns false if channel 2 is busy.
bool shine_hw_discard_scene(void);

// The cursor is where a list's next packet goes. Every cursor is NULL during a
// DMA fault, and from a scene's submission until shine_hw_acquire_next_ta or
// shine_hw_flip returns. The opaque cursor is also NULL once its list closes
// and while channel 2 is busy. Any other cursor is NULL if its list has no
// buffer. On SH-4 the opaque cursor is an address in the TA. Write there with
// a ShineSqStream from pvr/sq.h, bound with direct_ta.
//
// Commit the next unwritten address on a 32-byte boundary. Leave a list without
// packets uncommitted, and the driver sends it empty.
// Room is in bytes, less the terminator. The opaque list on SH-4 has no buffer
// and reports UINT32_MAX while it is open.
uint32_t *shine_hw_list_cursor(ShineHwList list);
uint32_t shine_hw_list_room(ShineHwList list, const void *cursor);
void shine_hw_list_commit(ShineHwList list, uint32_t *cursor);
bool shine_hw_direct_opaque(void);
// Call this after writing to the opaque list without shine_hw_list_commit, so
// that the driver doesn't take it for empty.
void shine_hw_mark_opaque_written(void);
void shine_hw_close_opaque(void);

// Send a span of the opaque modifier list to the translucent one as well, so
// that its volumes also darken blended surfaces. Supply whole packets starting
// with a header and at least one triangle (96 bytes). Align the span to 32
// bytes and commit it to the opaque modifier list before submission. Reserve
// at least 32 payload bytes in the translucent modifier buffer. Don't also
// write to that list yourself in the same scene. Returns false if the span was
// refused.
bool shine_hw_share_trans_mod(const void *om_start, uint32_t bytes);
uint32_t shine_hw_shared_trans_mod_bytes(void);

// Up to 480 lines without anti_alias, bit x of row y enables translucent
// modifiers in tile (x, y) for this display scene. Copies (height + 31) / 32
// rows. NULL enables every tile. An empty mask skips buffered payloads and
// still closes the list.
void shine_hw_set_trans_mod_tiles(const uint32_t tile_rows[15]);

// Up to 480 lines without anti_alias, bit x of row y turns off translucent
// autosort in tile (x, y) for this scene and blends translucent packets in
// submission order. Copies (height + 31) / 32 rows. NULL restores autosort in
// every tile. On CORE5, any selected tile disables autosort for the entire
// render.
void shine_hw_set_presort_tiles(const uint32_t tile_rows[15]);

// Drop the open scene when it is submitted, and count a list fault.
// shine_hw_discard_scene drops it at once.
void shine_hw_reject_scene(void);

// A loop can call shine_hw_end_scene and shine_hw_acquire_next_ta without
// shine_hw_flip. Then vsync_count has no effect. Each finished picture reaches
// scanout at the next flip boundary. After shine_hw_end_scene for picture N,
// shine_hw_acquire_next_ta waits for a TA bank, normally until picture N - 1
// reaches scanout. The first scene needs no prior switch. A drop can shorten
// the wait.
void shine_hw_end_scene(void);
void shine_hw_acquire_next_ta(void);
// If no scene was submitted since the last flip, shine_hw_flip first calls
// shine_hw_end_scene for an open one. It then waits until the next scene can
// begin, and paces flips vsync_count boundaries apart. The picture may reach
// the screen only after it returns.
//
// The outputs may be NULL. They get the time at which the call began, the time
// at which it returned, and the time of the last framebuffer switch in
// between. The last is the time of return if no picture was queued or none was
// switched. Use shine_hw_last_flip to identify the picture actually shown.
void shine_hw_flip(uint32_t *wait_in_out, uint32_t *wait_exit_out,
                   uint32_t *release_out);

// Render the open scene into a linear RGB565, ARGB4444 or ARGB1555 texture.
// offset_64 is a byte offset aligned to eight bytes, and the span through the
// last pixel must fit in the texture arena. To sample with an unmodified
// ShineMaterial, align offset_64 to 32 bytes and render with a pitch equal to
// the material texture's declared width. The rectangle must fit the active mode
// and have at most 480 lines. The row pitch in pixels must cover width and be
// divisible by four. is_stride selects the programmed stride instead of width.
// On false the target is undefined. Check shine_hw_dma_faulted before reusing
// list storage; if it is false, shine_hw_scene_open tells whether an
// unsubmitted scene remains open.
bool shine_hw_render_to_texture(uint32_t offset_64, uint32_t width,
                                uint32_t height, ShineHwTexFormat fmt,
                                bool is_stride);

// Returns a zeroed view when no display is configured.
ShineHwScanout shine_hw_scanout(void);
// Wait for the next blank. If blanks stop arriving, it returns without one.
void shine_hw_wait_vsync(void);
void shine_hw_set_vsync_count(uint32_t count);
// Blanking lasts through new pictures and mode changes, until a call with
// false or a new initialization. The call does nothing if the driver is off.
void shine_hw_blank_display(bool blank);
// Shift the picture from the configured origin. x counts pixels on a 640-pixel
// line. A 320-pixel picture shows each pixel twice. y counts field lines.
// Moving the picture down cuts whole rows off its bottom, rounding up on
// 240-line VGA, where each row spans two lines. An offset out of range is
// ignored, and the other one still counts. (0, 0) restores the configured
// origin and read height.
void shine_hw_adjust_display(int32_t x, int32_t y);
void shine_hw_set_border_color(uint32_t argb);
// Both background calls need an initialized driver. Initialization makes the
// background opaque black, and a mode change keeps what these calls set.
// The TA bank takes the current background header and colors when binning
// finishes. Each corner has XYZ and one packed color. If the header requires
// texture coordinates or a second color, the call returns false without a
// change. Otherwise it keeps ISP bits 31..20 and all of TSP.
bool shine_hw_set_back_header(uint32_t isp, uint32_t tsp);
void shine_hw_set_back_color(uint32_t top_left_argb, uint32_t top_right_argb,
                             uint32_t bottom_left_argb);
// With enable, a modifier volume multiplies the color of a
// SHINE_RECEIVE_SHADOW surface by scale / 256. Initialization leaves this off.
void shine_hw_set_shadow_scale(bool enable, uint8_t scale);
void shine_hw_set_color_clamp(uint32_t min_argb, uint32_t max_argb);
// Set CORE's triangle area threshold. The sign is ignored. The initial value is 0.01f.
void shine_hw_set_cull_value(float area) SHINE_TAKES_FLOATS(shine_hw_set_cull_value);
// Pixels of punch-through polygons with alpha < alpha_ref are discarded.
// Initialization sets 128.
void shine_hw_set_alpha_ref(uint8_t alpha_ref);
// Initialization selects ARGB1555. An invalid format leaves the setting unchanged.
void shine_hw_set_palette_format(ShineHwPaletteFormat format);
// The palette holds 1024 colors. Pack four bytes per color in ARGB8888
// and two in other formats. The buffer may be unaligned. Keep the format
// fixed during the transfer. Both calls return false without transferring
// colors if the buffer is NULL, first >= 1024 or count > 1024 - first.
bool shine_hw_palette_write(uint32_t first, const void *colors, uint32_t count);
bool shine_hw_palette_read(void *colors, uint32_t first, uint32_t count);
// The sized calls check the supplied byte count. If it is too small for
// count colors in the current format, they return false without changing
// the palette or buffer.
bool shine_hw_palette_write_sized(uint32_t first, const void *colors, uint32_t count, size_t bytes);
bool shine_hw_palette_read_sized(void *colors, uint32_t first, uint32_t count, size_t bytes);
void shine_hw_set_fog_table_color(uint32_t argb);
// density is the register's own format: a mantissa in the high byte and a
// signed power of two in the low.
void shine_hw_set_fog_density(uint16_t density);
// samples[0] is the fog's opacity farthest from the camera, and samples[127]
// nearest. The PowerVR interpolates between them. NULL restores the ramp from
// 255 to 127.
void shine_hw_set_fog_table(const uint8_t samples[128]);
// Set the texture pitch in pixels. Use multiples of 32 from 32 through 992.
void shine_hw_set_stride_width(uint32_t width);
// Inclusive pixel bounds. Invalid rectangles leave the current clip unchanged.
void shine_hw_set_pixel_clip(uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1);

// Callbacks run in the interrupt handler or while the driver waits. Don't
// block, and don't initialize or shut down the driver in one.
void shine_hw_set_vsync_callback(ShineHwCallback fn, void *arg);
void shine_hw_set_hsync_callback(ShineHwCallback fn, void *arg);
// The end-of-render callback runs before the next render can start.
// Use it to update registers such as the fog table between renders.
// If a render times out, the driver stops it without calling this hook.
void shine_hw_set_eor_callback(ShineHwCallback fn, void *arg);
// Waits for binning, a render or a blank call this hook at every poll. YUV
// uploads, channel 2 stops and polls with IRQs masked don't. A wait ends after a
// million polls without a blank, so a slow hook prolongs a stall.
void shine_hw_set_wait_callback(ShineHwCallback fn, void *arg);

// Stats are live and may change between reads. last_flip copies a single
// presentation record with interrupts masked.
const volatile ShineHwStats *shine_hw_stats(void);
ShineHwFlip shine_hw_last_flip(void);
// The level 6 handler. Call it from your vector table if ShineHwHost installs
// none. Returns 0.
int32_t shine_hw_isr(void);

// For shared_irq platforms. Route these bits from SB_ISTNRM and SB_ISTERR
// with interrupts masked. HBlank may be omitted without an hsync callback.
// If the platform clears both banks at once, deliver faults with or before
// completions.
#define SHINE_HW_IRQ_VBLANK 0x00000008u
#define SHINE_HW_IRQ_HBLANK 0x00000020u
#define SHINE_HW_IRQ_NORMAL 0x002807ecu
#define SHINE_HW_IRQ_ERROR  0x0000000eu
void shine_hw_events(uint32_t normal, uint32_t errors);

// Both texture allocators return byte offsets in the 64-bit VRAM view.
// They use the top SHINE_HW_TEXTURE_BYTES of the 8 MiB address space.
// Both return UINT32_MAX on failure. Small-VQ allocations can share codebook
// pages: write the codebook at the returned offset and its indices 2048 bytes
// later, using only entries in that allocation's codebook. Free what
// shine_hw_vram_alloc returns with shine_hw_vram_free, and what
// shine_hw_vram_alloc_small_vq returns with shine_hw_vram_free_small_vq using
// the same width and mipmap setting.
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
// shine_hw_vram_write uses the store queues, so don't call it with a packet
// half written, or in a callback. Bursts require a 4-byte-aligned source and a
// 32-byte-aligned offset. With a scene open or the TA or channel 2 busy, the
// driver writes a word at a time. It also uses word writes for any tail
// shorter than 32 bytes. On SH-4, keep FPSCR.PR and FPSCR.SZ clear for bursts.
// The driver masks interrupts for up to 8 KiB at a time.
void shine_hw_vram_write(uint32_t offset_64, const void *src, uint32_t bytes);
void shine_hw_vram_read(void *dst, uint32_t offset_64, uint32_t bytes);

// Convert 16x16 YUV420 macroblocks to a linear YUV422 texture. Each
// macroblock holds Cb, Cr, then four Y blocks in raster order. Width and
// height each range from 16 to 1024 pixels in steps of 16. Supply
// width * height * 3/2 bytes in 32-byte-aligned main RAM. Reserve
// width * height * 2 bytes at an 8-byte-aligned offset in the texture arena.
// Call on the foreground thread with IRQs enabled and no partial store-queue
// slot. Upload before closing the opaque list or after acquiring the next TA.
// No render in progress may sample the destination.
// Waits for channel 2 and the converter without calling the wait hook.
// After a TA overflow, uploads fail until shine_hw_acquire_next_ta,
// shine_hw_discard_scene or shine_hw_render_to_texture resets the TA. A failed
// transfer can leave a partial texture even if the channel stopped. Check
// shine_hw_dma_faulted() before reusing either buffer on failure. Sampling the
// result requires a linear YUV422 header; shine_material cannot build one.
bool shine_hw_upload_yuv420(uint32_t offset_64, const void *src,
                            uint32_t width, uint32_t height);

// Move bytes within VRAM, or slide allocations together to join the free space
// around pinned VQ pages. Compact only while the driver is idle: a busy or
// faulted DMA channel prevents it. on_move gets each block's old and new
// offset, and can't be NULL. Only record them there. Don't allocate or free.
// After compaction, rebuild affected materials and rebind moved stage
// textures.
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
// Hold timer 0 at count. Until the first call, each read lowers it by 64.
void shine_hw_host_set_timer(uint32_t count);
// Simulate a transfer started by a previous owner. Finishing the transfer
// leaves its completion interrupt pending without running the handler.
void shine_hw_host_start_dma(void);
void shine_hw_host_finish_dma(void);
// burst_bytes counts bytes written in bursts since reset.
// longest_burst gives the most bytes sent in bursts under one IRQ mask.
uint32_t shine_hw_host_burst_bytes(void);
uint32_t shine_hw_host_longest_burst(void);
void shine_hw_host_set_cable(ShineHwCable cable);
uint32_t shine_hw_host_read_pvr(uint32_t reg_offset);
uint32_t shine_hw_host_read_vram32(uint32_t offset_32);
// Copy the first min(total, cap, 512) writes oldest-first into regs and vals,
// discard the trace, and return total, the number of writes since the previous
// call or reset.
uint32_t shine_hw_host_take_writes(uint32_t *regs, uint32_t *vals,
                                   uint32_t cap);
void shine_hw_host_fire_irq(uint32_t normal_bits, uint32_t error_bits);
#endif

#ifdef __cplusplus
}
#endif

#endif
