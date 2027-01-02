// Dreamcast PowerVR2 CLX2 / Holly display, TA, Ch2 DMA, and VRAM driver.
//
// TA bank-switch ordering in arm_ta_bank() and render-start handoff in
// try_start_core_locked() derive from KallistiOS (pvr_buffers.c, pvr_irq.c,
// pvr_misc.c; BSD 3-clause KOS License; see THIRD_PARTY_NOTICES).
#include <shine.h>
#include <shine/dc_hw.h>
#include <shine/pvr/header.h>
#include <shine/pvr/sq.h>
#ifndef __sh__
// Keep the host model's register checks active in release builds.
#undef NDEBUG
#include <assert.h>
#endif

// PowerVR2 CLX2 / Holly ASIC register offsets (from 0xA05F8000).
#define PVR_CHIP_ID          0x000u
#define PVR_CHIP_REVISION    0x004u
#define PVR_SOFT_RESET       0x008u
#define PVR_START_RENDER     0x014u
#define PVR_PARAM_BASE       0x020u
#define PVR_REGION_BASE      0x02cu
#define PVR_SPAN_SORT        0x030u
#define PVR_BORDER_COLOR     0x040u
#define PVR_FB_READ_CTRL     0x044u
#define PVR_FB_WRITE_CTRL    0x048u
#define PVR_FB_WRITE_STRIDE  0x04cu
#define PVR_FB_READ_START1   0x050u
#define PVR_FB_READ_START2   0x054u
#define PVR_FB_READ_SIZE     0x05cu
#define PVR_FB_WRITE_START1  0x060u
#define PVR_FB_WRITE_START2  0x064u
#define PVR_FB_CLIP_X        0x068u
#define PVR_FB_CLIP_Y        0x06cu
#define PVR_SHADOW_SCALE     0x074u
#define PVR_CULL_VALUE       0x078u
#define PVR_PARAM_CONFIG     0x07cu
#define PVR_HALF_OFFSET      0x080u
#define PVR_PERP_VALUE       0x084u
#define PVR_BG_DEPTH         0x088u
#define PVR_BG_TAG           0x08cu
#define PVR_FEED_CONFIG      0x098u
#define PVR_SDRAM_REFRESH    0x0a0u
#define PVR_SDRAM_CONFIG     0x0a8u
#define PVR_FOG_TABLE_COLOR  0x0b0u
#define PVR_FOG_VERTEX_COLOR 0x0b4u
#define PVR_FOG_DENSITY      0x0b8u
#define PVR_FOG_CLAMP_MAX    0x0bcu
#define PVR_FOG_CLAMP_MIN    0x0c0u
#define PVR_HBLANK_IRQ       0x0c8u
#define PVR_VBLANK_IRQ       0x0ccu
#define PVR_SYNC_CTRL        0x0d0u
#define PVR_HBLANK           0x0d4u
#define PVR_SYNC_LOAD        0x0d8u
#define PVR_VBLANK           0x0dcu
#define PVR_SYNC_WIDTH       0x0e0u
#define PVR_TEX_CTRL         0x0e4u
#define PVR_VIDEO_CTRL       0x0e8u
#define PVR_VIDEO_START_X    0x0ecu
#define PVR_VIDEO_START_Y    0x0f0u
#define PVR_SCALER_CTRL      0x0f4u
#define PVR_PALETTE_FMT      0x108u
#define PVR_SYNC_STATUS      0x10cu
#define PVR_FB_BURST_CTRL    0x110u
#define PVR_Y_COEFF          0x118u
#define PVR_PT_ALPHA_REF     0x11cu
#define PVR_TA_OL_BASE       0x124u
#define PVR_TA_ISP_BASE      0x128u
#define PVR_TA_OL_LIMIT      0x12cu
#define PVR_TA_ISP_LIMIT     0x130u
#define PVR_TA_NEXT_OPB      0x134u
#define PVR_TA_ISP_CURRENT   0x138u
#define PVR_TA_GLOB_TILE     0x13cu
#define PVR_TA_ALLOC_CTRL    0x140u
#define PVR_TA_LIST_INIT     0x144u
#define PVR_YUV_BASE         0x148u
#define PVR_YUV_CONTROL      0x14cu
#define PVR_TA_NEXT_OPB_INIT 0x164u
#define PVR_FOG_TABLE        0x200u
#define PVR_PALETTE          0x1000u
#define PALETTE_COLORS       1024u

// Holly System Bus offsets (from 0xA05F6800).
#define SB_C2DSTAT           0x000u
#define SB_C2DLEN            0x004u
#define SB_C2DST             0x008u
#define SB_LMMODE0           0x084u
#define SB_LMMODE1           0x088u
#define SB_FFST              0x08cu
#define SB_SBREV             0x09cu
#define SB_ISTNRM            0x100u
#define SB_ISTEXT            0x104u
#define SB_ISTERR            0x108u
#define SB_IML6NRM           0x130u
#define SB_IML6EXT           0x134u
#define SB_IML6ERR           0x138u

// SH-4 DMA controller offsets from 0xffa00000. Channel 2 feeds the TA.
#define DMAC_SAR2            0x020u
#define DMAC_DAR2            0x024u
#define DMAC_DMATCR2         0x028u
#define DMAC_CHCR2           0x02cu
#define DMAC_DMAOR           0x040u
#define DMAC_BYTES           0x044u

// CHCR2_TA_BURST advances the source by 32 bytes per request.
#define CHCR2_ENABLE         0x0001u
#define CHCR2_ENDED          0x0002u
#define CHCR2_TA_BURST       0x12c0u

// Holly IRQ masks.
#define IRQ_RENDER_END_VIDEO 0x000001u
#define IRQ_RENDER_END_ISP   0x000002u
#define IRQ_RENDER_END_TSP   0x000004u
#define IRQ_RENDER_END_ALL   0x000007u
#define IRQ_VBLANK_IN        SHINE_HW_IRQ_VBLANK
#define IRQ_HBLANK_IN        SHINE_HW_IRQ_HBLANK
#define IRQ_YUV_END          0x000040u
#define IRQ_OPAQUE_END       0x000080u
#define IRQ_OPAQUE_MOD_END   0x000100u
#define IRQ_TRANS_END        0x000200u
#define IRQ_TRANS_MOD_END    0x000400u
#define IRQ_DMA2_END         0x080000u
#define IRQ_PUNCH_END        0x200000u

#define IRQ_LEVEL6_NORMAL                                                      \
    (IRQ_RENDER_END_TSP | IRQ_VBLANK_IN | IRQ_HBLANK_IN | IRQ_YUV_END |        \
     IRQ_OPAQUE_END | IRQ_OPAQUE_MOD_END | IRQ_TRANS_END | IRQ_TRANS_MOD_END | \
     IRQ_DMA2_END | IRQ_PUNCH_END)

#define IRQ_ERR_STRIP_OVERRUN 0x02u
#define IRQ_ERR_ISP_OVERFLOW  0x04u
#define IRQ_ERR_OL_OVERFLOW   0x08u
#define IRQ_LEVEL6_ERROR                                                       \
    (IRQ_ERR_STRIP_OVERRUN | IRQ_ERR_ISP_OVERFLOW | IRQ_ERR_OL_OVERFLOW)

// Reset & control bits (CLX2 SOFTRESET: bit 0 = TA, bit 1 = ISP/TSP).
#define RESET_TA             0x01u
#define RESET_RENDERER       0x02u
#define INIT_LISTS           0x80000000u
#define FB_READ_ENABLE       0x01u
#define FB_READ_LINE_DOUBLE  0x02u
#define FB_READ_FULL_CLOCK   0x00800000u
#define VIDEO_BLANK_BIT      0x08u
#define SCALER_UNITY         0x0400u
#define SCALER_INTERLACE     0x00020000u
#define SYNC_LINE_MASK       0x03ffu
#define SYNC_FIELD_BIT       0x0400u
#define SHADOW_ENABLE_BIT    0x0100u
#define FB_WRITE_TEXTURE_BIT 0x01000000u
#define CORE6_CHIP_ID        0x17fd11dbu
#define CORE6_CHIP_REVISION  0x11u

#define REGION_LAST_ENTRY    0x80000000u
#define REGION_KEEP_Z        0x40000000u
#define REGION_PRESORT       0x20000000u
#define REGION_NO_FLUSH      0x10000000u
#define REGION_LIST_EMPTY    0x80000000u

#define TA_POLYGON_INPUT     0x10000000u
#define TA_YUV_INPUT         0x10800000u
#define TA_TEX64_INPUT       0x11000000u
#define YUV420_BLOCK_BYTES   384u

// The 64-bit texture view interleaves equal spans of the two 32-bit banks.
// Each chip holds one TA bank and one framebuffer below its texture span.
#define VRAM_CHIP1_32        0x00400000u
#define VRAM_TOTAL_BYTES     0x00800000u
#define VRAM_TEX64_BYTES     (SHINE_HW_TEXTURE_BYTES)
#define VRAM_TEX64_BASE      (VRAM_TOTAL_BYTES - VRAM_TEX64_BYTES)
#define VRAM_CHIP_BUDGET_32  (VRAM_TEX64_BASE / 2u)
_Static_assert(VRAM_TEX64_BYTES > 0u && VRAM_TEX64_BYTES < VRAM_TOTAL_BYTES &&
                   (VRAM_TEX64_BYTES % 256u) == 0u,
               "The texture arena must leave two 128-byte-aligned TA + FB banks");
#define VRAM_ALIGN           32u
#define ISP_SPARE_BYTES      256u
#define BG_DEPTH             0.00001f // 1/W
#define BG_PACKET_WORDS      (sizeof(BgPlane) / 4u)
#define BG_COPY_WORDS        48u
// Three deferred lists need one DMA job each. Translucent modifiers
// can add a header, up to TM_MAX_SPANS bodies and a terminator.
// Leave one slot empty to distinguish full from empty. The wrap mask needs a power of two.
#define DMA_QUEUE_CAP        32u
#define TM_MAX_SPANS         12u
#define TM_MASK_ROWS         15u
#define TM_MASK_ROW_ALL      0x000fffffu

// The TA's tile clip has room for 480 lines. An extended PAL picture is those
// lines, stretched by CORE's scaler.
#define TA_MAX_TILE_ROWS     15u

// No single scene render takes this many vertical blanks; one that has is hung.
#define RENDER_HANG_BLANKS   10u

// Blanks are at most a PAL field apart: 20 ms, or 4 million cycles at 200 MHz.
// A poll takes more than 4 cycles, so this many polls see a blank unless blanks
// have stopped or their interrupt is masked.
#define BLANK_STALL_POLLS    1000000u

enum {
    CAP_RESET_BEFORE_RENDER = 0x10u,
    CAP_TWO_ENTRIES = 0x20u,
    CAP_DUMMY_REGION = 0x80u
};

enum {
    TA_BANK_FREE = 0,
    TA_BANK_FILLING = 1,
    TA_BANK_READY = 2,
    TA_BANK_RENDERING = 3
};

// The list queue reserves channel 2 through its last transfer. A YUV
// upload holds it until both DMA and conversion finish. If the channel
// fails to stop, only shutdown or initialization can release it.
enum {
    DMA2_FREE = 0,
    DMA2_LISTS = 1,
    DMA2_YUV = 2,
    DMA2_STUCK = 3
};

typedef struct {
    uint32_t control;
    uint32_t opaque;
    uint32_t opaque_mod;
    uint32_t trans;
    uint32_t trans_mod;
    uint32_t punch;
} RegionEntry;

typedef struct {
    uint32_t start;
    uint32_t size;
    uint32_t region_base;
    uint32_t ol_base;
    uint32_t ol_limit;
    uint32_t isp_base;
    uint32_t isp_limit;
    uint32_t next_opb_init;
    uint32_t bg_tag;
    uint32_t applied_tm_rows[TM_MASK_ROWS];
    uint32_t pending_tm_rows[TM_MASK_ROWS];
    uint32_t applied_presort_rows[TM_MASK_ROWS];
    uint32_t pending_presort_rows[TM_MASK_ROWS];
} TaBank;

typedef struct {
    float x, y, z;
    uint32_t argb;
} BgCorner;

// The background packet, laid out as CORE reads it from VRAM.
typedef struct {
    uint32_t isp;
    uint32_t tsp;
    uint32_t tcw;
    BgCorner top_left, top_right, bottom_left;
} BgPlane;
_Static_assert(sizeof(BgPlane) == 60u, "CORE reads 15 words without padding");

typedef struct {
    const uint32_t *src;
    uint32_t target;
    uint32_t bytes;
} DmaJob;

typedef struct {
    const uint32_t *start;
    uint32_t bytes;
} SharedModSpan;

// Texture VRAM allocator pools (up to 2048 blocks and 256 Small-VQ pages).
#define VRAM_MAX_BLOCKS 2048u
#define VRAM_MAX_VQ_PAGES 256u
#define VQ_PAGE_CODEBOOK 0x800u
#define VQ_MAX_SLOTS 16u

typedef struct VramBlock {
    uint32_t offset;
    uint32_t size;
    int16_t next;
    uint8_t used;
    uint8_t listed;
} VramBlock;

typedef struct {
    uint32_t page_offset;
    uint16_t slot_mask;
    uint8_t kind;
    uint8_t active;
} VqPage;

typedef struct {
    uint8_t kind;
    uint16_t slots;
    uint32_t codebook_stride;
    uint32_t page_bytes;
} VqShape;

#ifdef __sh__
#define PVR_MMIO_BASE 0xa05f8000u
#define SB_MMIO_BASE  0xa05f6800u
#define DMAC_BASE     0xffa00000u
#define VRAM32_BASE   0xa5000000u
#define VRAM64_BASE   0xa4000000u
#define SQ_BASE_ADDR  0xe0000000u
// Select the uncached alias of RAM linked at 0x0c000000 or 0x8c000000.
#define P2_SEGMENT    0xa0000000u

#define SH4_CCR       (*(volatile uint32_t *)0xff00001cu)
#define SH4_QACR0     (*(volatile uint32_t *)0xff000038u)
#define SH4_QACR1     (*(volatile uint32_t *)0xff00003cu)
#define SH4_TCNT0     (*(volatile uint32_t *)0xffd8000cu)
#define SH4_PCTRA     (*(volatile uint32_t *)0xff80002cu)
#define SH4_PDTRA     (*(volatile uint16_t *)0xff800030u)

#define AICA_VIDEO_REG (*(volatile uint32_t *)0xa0702c00u)
#define G2_DMA_BASE    0xa05f7800u

static inline uint32_t pvr_read(uint32_t off)
{
    return *(volatile uint32_t *)(PVR_MMIO_BASE + off);
}

static inline void pvr_write(uint32_t off, uint32_t val)
{
    *(volatile uint32_t *)(PVR_MMIO_BASE + off) = val;
}

static inline void pvr_verify_write(uint32_t off, uint32_t val)
{
    volatile uint32_t *reg = (volatile uint32_t *)(PVR_MMIO_BASE + off);
    *reg = val;
    (void)*reg;
}

static inline uint32_t sb_read(uint32_t off)
{
    return *(volatile uint32_t *)(SB_MMIO_BASE + off);
}

static inline void sb_write(uint32_t off, uint32_t val)
{
    *(volatile uint32_t *)(SB_MMIO_BASE + off) = val;
}

static inline uint32_t dmac_read(uint32_t off)
{
    return *(volatile uint32_t *)(DMAC_BASE + off);
}

static inline void dmac_write(uint32_t off, uint32_t val)
{
    *(volatile uint32_t *)(DMAC_BASE + off) = val;
}

static inline uint32_t dmac_prepare_source(const uint32_t *src)
{
    return (uint32_t)(uintptr_t)src & 0x1fffffe0u;
}

static inline volatile uint32_t *vram32_ptr(uint32_t offset_32)
{
    return (volatile uint32_t *)(VRAM32_BASE + offset_32);
}

static inline volatile uint8_t *vram64_ptr(uint32_t offset_64)
{
    return (volatile uint8_t *)(VRAM64_BASE + offset_64);
}

static inline uint32_t hw_irq_save(void)
{
    uint32_t sr, masked;
    __asm__ volatile("stc sr, %0" : "=r"(sr));
    masked = (sr & ~0x000000f0u) | 0x000000f0u;
    __asm__ volatile("ldc %0, sr" : : "r"(masked) : "t", "memory");
    return sr;
}

static inline void hw_irq_restore(uint32_t sr)
{
    __asm__ volatile("ldc %0, sr" : : "r"(sr) : "t", "memory");
}

static inline void hw_cache_wb_range(const void *ptr, size_t bytes)
{
    if (!bytes)
        return;
    uintptr_t line = (uintptr_t)ptr & ~(uintptr_t)31u;
    uintptr_t end = ((uintptr_t)ptr + bytes + 31u) & ~(uintptr_t)31u;
    __asm__ volatile("" : : : "memory");
    for (; line < end; line += 32u)
        __asm__ volatile("ocbwb @%0" : : "r"(line) : "memory");
    __asm__ volatile("" : : : "memory");
}

static inline void hw_cache_inv_range(const void *ptr, size_t bytes)
{
    if (!bytes)
        return;
    uintptr_t base = 0x80000000u | ((uintptr_t)ptr & 0x1fffffffu);
    uintptr_t line = base & ~(uintptr_t)31u;
    uintptr_t end = (base + bytes + 31u) & ~(uintptr_t)31u;
    __asm__ volatile("" : : : "memory");
    for (; line < end; line += 32u)
        __asm__ volatile("ocbi @%0" : : "r"(line) : "memory");
    __asm__ volatile("" : : : "memory");
}

static inline void hw_sq_emit32(uint32_t target_area, const uint32_t words[8])
{
    ShineSqStream stream;
    shine_sq_bind(&stream, (void *)(uintptr_t)target_area,
                  target_area == TA_POLYGON_INPUT);
    (void)shine_sq_emit_words(shine_sq_prepare(&stream), words);
}

static inline void hw_sq_retire(void)
{
    shine_sq_wait();
}

static __attribute__((noipa)) void hw_enable_ocram_p2(void)
{
    uint32_t cur = SH4_CCR;
    if ((cur & 0x21u) == 0x21u && !(cur & (1u << 7)))
        return;
    // Keep existing CCR policy bits; clear OIX and set OCE|ORA|OCI|ICI in one
    // CCR store followed by 8 NOPs so no stack traffic runs mid-transition.
    // SH7750 prohibits ORA=1 with OCE=0.
    uint32_t ccr_new = (cur & ~(1u << 7)) | 0x21u | 0x808u;
    volatile uint32_t *ccr_reg = (volatile uint32_t *)0xff00001cu;
    uint32_t tag_ptr = 0xf4000000u;
    uint32_t idx = 0u;
    uint32_t count = 512u;
    uint32_t p1_base = 0x80000000u;
    uint32_t mask0 = 0x1fffc000u;
    uint32_t mask1 = 0x1dffe000u;
    uint32_t r0, t1;
    __asm__ volatile(
        "mov    %[cur], %[r0]\n\t"
        "tst    #1, %[r0]\n\t"
        "bt     4f\n\t"
        "tst    #128, %[r0]\n\t"
        "bf     2f\n"
        "1:\n\t"
        "mov.l  @%[tag], %[t1]\n\t"
        "mov    %[t1], %[r0]\n\t"
        "and    #3, %[r0]\n\t"
        "cmp/eq #3, %[r0]\n\t"
        "bf     11f\n\t"
        "and    %[m0], %[t1]\n\t"
        "or     %[p1], %[t1]\n\t"
        "or     %[idx], %[t1]\n\t"
        "ocbp   @%[t1]\n"
        "11:\n\t"
        "add    #32, %[tag]\n\t"
        "dt     %[cnt]\n\t"
        "bf.s   1b\n\t"
        "add    #32, %[idx]\n\t"
        "bra    4f\n\t"
        "nop\n"
        "2:\n\t"
        "mov.l  @%[tag], %[t1]\n\t"
        "mov    %[t1], %[r0]\n\t"
        "and    #3, %[r0]\n\t"
        "cmp/eq #3, %[r0]\n\t"
        "bf     21f\n\t"
        "and    %[m1], %[t1]\n\t"
        "or     %[p1], %[t1]\n\t"
        "mov    %[idx], %[r0]\n\t"
        "shlr8  %[r0]\n\t"
        "shlr2  %[r0]\n\t"
        "shlr2  %[r0]\n\t"
        "shlr   %[r0]\n\t"
        "shll16 %[r0]\n\t"
        "shll8  %[r0]\n\t"
        "shll   %[r0]\n\t"
        "or     %[r0], %[t1]\n\t"
        "mov    %[idx], %[r0]\n\t"
        "shll16 %[r0]\n\t"
        "shll2  %[r0]\n\t"
        "shll   %[r0]\n\t"
        "shlr16 %[r0]\n\t"
        "shlr2  %[r0]\n\t"
        "shlr   %[r0]\n\t"
        "or     %[r0], %[t1]\n\t"
        "ocbp   @%[t1]\n"
        "21:\n\t"
        "add    #32, %[tag]\n\t"
        "dt     %[cnt]\n\t"
        "bf.s   2b\n\t"
        "add    #32, %[idx]\n"
        "4:\n\t"
        "mov.l  %[cnew], @%[ccr]\n\t"
        ".rept 8\n\tnop\n\t.endr"
        : [tag] "+&r"(tag_ptr), [idx] "+&r"(idx), [cnt] "+&r"(count),
          [r0] "=&z"(r0), [t1] "=&r"(t1)
        : [cur] "r"(cur), [m0] "r"(mask0), [m1] "r"(mask1), [p1] "r"(p1_base),
          [ccr] "r"(ccr_reg), [cnew] "r"(ccr_new)
        : "t", "memory");
}

static void hw_enable_ocram(void)
{
    uint32_t sr = hw_irq_save();
    void (*fn_p2)(void) =
        (void (*)(void))((uintptr_t)&hw_enable_ocram_p2 | P2_SEGMENT);
    fn_p2();
    hw_irq_restore(sr);
}

static inline bool hw_g2_fifo_wait(void)
{
    for (uint32_t guard = 0u; guard < 65536u; ++guard) {
        if (!(sb_read(SB_FFST) & 0x31u))
            return true;
    }
    return false;
}

static __attribute__((noipa)) bool hw_set_aica_cable_p2(uint32_t cable_bits)
{
    volatile uint32_t *g2 = (volatile uint32_t *)G2_DMA_BASE;
    uint32_t saved_tsel[4];
    unsigned suspended = 0u;
    bool ok = true;
    for (unsigned ch = 0; ch < 4u; ++ch) {
        volatile uint32_t *tsel = g2 + ch * 8u + 4u;
        volatile uint32_t *st = g2 + ch * 8u + 6u;
        volatile uint32_t *susp = g2 + ch * 8u + 7u;
        if (!(*susp & 1u)) {
            saved_tsel[ch] = *tsel;
            *tsel = saved_tsel[ch] | 4u; // Enable software suspend on running G2 DMA.
            *susp = 1u;
            suspended |= 1u << ch;
        }
        bool stopped = false;
        for (uint32_t guard = 0u; guard < 65536u; ++guard) {
            if (!(*st & 1u) || (*susp & 0x10u)) {
                stopped = true;
                break;
            }
        }
        if (!stopped)
            ok = false;
    }
    // Wait for SH-4/G2/AICA FIFOs to drain before PIO to AICA_VIDEO_REG.
    if (ok)
        ok = hw_g2_fifo_wait();
    if (ok) {
        uint32_t val = AICA_VIDEO_REG;
        val = (val & ~0x300u) | ((cable_bits & 3u) << 8);
        ok = hw_g2_fifo_wait();
        if (ok) {
            AICA_VIDEO_REG = val;
            ok = hw_g2_fifo_wait();
        }
        __asm__ volatile(".rept 8\n\tnop\n\t.endr" : : : "memory");
    }
    for (unsigned ch = 0; ch < 4u; ++ch) {
        if (suspended & (1u << ch)) {
            *(g2 + ch * 8u + 7u) = 0u;
            *(g2 + ch * 8u + 4u) = saved_tsel[ch];
        }
    }
    return ok;
}

static bool hw_set_aica_cable(ShineHwCable cable)
{
    uint32_t sr = hw_irq_save();
    bool (*fn_p2)(uint32_t) =
        (bool (*)(uint32_t))((uintptr_t)&hw_set_aica_cable_p2 | P2_SEGMENT);
    bool ok = fn_p2((uint32_t)cable);
    hw_irq_restore(sr);
    return ok;
}

static inline void hw_sq_point_at_ta(void)
{
    SH4_QACR0 = (TA_POLYGON_INPUT >> 24) & 0x1cu;
    SH4_QACR1 = (TA_POLYGON_INPUT >> 24) & 0x1cu;
}

#else // !__sh__ (Host mock silicon for unit tests)

#define MOCK_OP_SINK_WORDS 16384u
static uint32_t mock_pvr[0x2000u / 4u];
static uint32_t mock_sb[0x200u / 4u];
static uint32_t mock_dmac[DMAC_BYTES / 4u];
static const uint32_t *mock_dma_src; // Only pointer bits 5..28 reach SAR2.
static uint32_t mock_dma_stop_reads_left; // Only SB_C2DST reads count.
static uint32_t mock_vram32[VRAM_TOTAL_BYTES / 4u];
static uint32_t mock_vram64[VRAM_TOTAL_BYTES / 4u];
static uint32_t mock_op_sink[MOCK_OP_SINK_WORDS] __attribute__((aligned(32)));
static uint32_t mock_tcnt0 = 0xffffffffu;
static uint32_t mock_tcnt0_step = 64u; // Each read lowers mock_tcnt0 by this.
static uint32_t mock_auto_progress = 1u;
static bool mock_dma_stuck;
static bool mock_irqs_masked;
static uint32_t mock_burst_bytes;
static uint32_t mock_masked_burst_bytes; // Reset when IRQs are unmasked.
static uint32_t mock_longest_burst;
static ShineHwCable mock_cable = SHINE_HW_CABLE_VGA;
// Reading PVR_YUV_CONTROL latches both registers for the mock converter.
// A pending base write also discards any partial frame.
static uint32_t mock_yuv_base, mock_yuv_control;
static bool mock_yuv_base_pending;
static bool mock_yuv_partial; // Frame pending until YUV_END or a restart.
static uint32_t mock_yuv_uploads;

static inline uint32_t pvr_read(uint32_t off)
{
    if (off == PVR_YUV_CONTROL) {
        if (mock_yuv_base_pending)
            mock_yuv_partial = false;
        mock_yuv_base_pending = false;
        mock_yuv_base = mock_pvr[PVR_YUV_BASE >> 2];
        mock_yuv_control = mock_pvr[PVR_YUV_CONTROL >> 2];
    }
    return mock_pvr[(off & 0x1fffu) >> 2];
}

static uint32_t mock_write_reg[512], mock_write_val[512], mock_write_count;

static inline void pvr_write(uint32_t off, uint32_t val)
{
    if (mock_write_count < 512u) {
        mock_write_reg[mock_write_count] = off;
        mock_write_val[mock_write_count] = val;
    }
    mock_write_count++;
    mock_pvr[(off & 0x1fffu) >> 2] = val;
    if (off == PVR_YUV_BASE)
        mock_yuv_base_pending = true;
    if (off == PVR_TA_LIST_INIT && (val & INIT_LISTS))
        mock_pvr[PVR_TA_ISP_CURRENT >> 2] = mock_pvr[PVR_TA_ISP_BASE >> 2];
}

static inline void pvr_verify_write(uint32_t off, uint32_t val)
{
    pvr_write(off, val);
    (void)pvr_read(off);
}

// Unlike sb_read(SB_C2DST), this check leaves the stop countdown alone.
static inline bool mock_dma_running(void)
{
    return (mock_sb[SB_C2DST >> 2] & 1u) != 0u;
}

static inline uint32_t dmac_read(uint32_t off)
{
    return mock_dmac[off >> 2];
}

static inline void dmac_write(uint32_t off, uint32_t val)
{
    assert(!mock_dma_running());
    mock_dmac[off >> 2] = val;
}

static inline uint32_t dmac_prepare_source(const uint32_t *src)
{
    mock_dma_src = src;
    return (uint32_t)(uintptr_t)src & 0x1fffffe0u;
}

static void mock_dma_start(void);

static void mock_dma_end(void)
{
    mock_dma_stop_reads_left = 0u;
    mock_sb[SB_C2DST >> 2] = 0u;
    mock_sb[SB_C2DLEN >> 2] = 0u;
    mock_dmac[DMAC_DMATCR2 >> 2] = 0u;
    mock_dmac[DMAC_CHCR2 >> 2] |= CHCR2_ENDED;
}

static inline uint32_t sb_read(uint32_t off)
{
    if (off == SB_C2DST && mock_dma_stop_reads_left && --mock_dma_stop_reads_left == 0u)
        mock_sb[SB_C2DST >> 2] = 0u;
    return mock_sb[(off & 0x1ffu) >> 2];
}

static inline void sb_write(uint32_t off, uint32_t val)
{
    if (off == SB_ISTNRM || off == SB_ISTERR) {
        mock_sb[off >> 2] &= ~val;
    } else if (off != SB_C2DST) {
        assert((off != SB_C2DSTAT && off != SB_C2DLEN) || !mock_dma_running());
        mock_sb[(off & 0x1ffu) >> 2] = val;
    } else if (val & 1u) {
        mock_dma_start();
    } else if (mock_dma_running() && !mock_dma_stuck) {
        mock_dma_stop_reads_left = 4u;
    }
}

static inline volatile uint32_t *vram32_ptr(uint32_t offset_32)
{
    assert(offset_32 < VRAM_TOTAL_BYTES && (offset_32 & 3u) == 0u);
    return &mock_vram32[offset_32 >> 2];
}

static inline volatile uint8_t *vram64_ptr(uint32_t offset_64)
{
    return (volatile uint8_t *)mock_vram64 + (offset_64 & (VRAM_TOTAL_BYTES - 1u));
}

static inline uint32_t hw_irq_save(void)
{
    uint32_t sr = mock_irqs_masked;
    mock_irqs_masked = true;
    return sr;
}

static inline void hw_irq_restore(uint32_t sr)
{
    mock_irqs_masked = sr != 0u;
    if (!mock_irqs_masked)
        mock_masked_burst_bytes = 0u;
}

static inline void hw_cache_wb_range(const void *ptr, size_t bytes)
{
    (void)ptr;
    (void)bytes;
}
static inline void hw_sq_emit32(uint32_t target_area, const uint32_t words[8])
{
    (void)target_area;
    (void)words;
    assert(!mock_dma_running());
    mock_pvr[PVR_TA_ISP_CURRENT >> 2] += 32u;
}
static inline void hw_sq_retire(void) {}
static inline void hw_enable_ocram(void) {}
static inline bool hw_set_aica_cable(ShineHwCable cable)
{
    (void)cable;
    return true;
}
static inline void hw_sq_point_at_ta(void) {}

// Expand Cb, Cr and four Y blocks to packed UYVY in the 64-bit texture
// view. Each pair of rows shares chroma samples.
static void mock_yuv420(const uint8_t *src, uint32_t bytes)
{
    uint32_t width = ((mock_yuv_control & 63u) + 1u) * 16u;
    uint8_t *dst = (uint8_t *)mock_vram64 + mock_yuv_base;
    ++mock_yuv_uploads;
    mock_yuv_partial = true;
    for (uint32_t i = 0; i < bytes / YUV420_BLOCK_BYTES;
         ++i, src += YUV420_BLOCK_BYTES) {
        uint32_t x0 = (16u * i) % width;
        uint32_t y0 = (16u * i) / width * 16u;
        for (uint32_t y = 0; y < 16u; ++y) {
            uint8_t *row = dst + 2u * ((y0 + y) * width + x0);
            for (uint32_t x = 0; x < 16u; x += 2u) {
                uint32_t c = (y / 2u) * 8u + x / 2u;
                uint32_t luma = 128u + (y / 8u * 2u + x / 8u) * 64u +
                                (y % 8u) * 8u + x % 8u;
                row[2u * x] = src[c];
                row[2u * x + 1u] = src[luma];
                row[2u * x + 2u] = src[64u + c];
                row[2u * x + 3u] = src[luma + 1u];
            }
        }
    }
}

// The mock consumes the data immediately. Channel 2 stays busy until
// the transfer ends or a stop takes effect.
static void mock_dma_start(void)
{
    uint32_t bytes = mock_sb[SB_C2DLEN >> 2];
    assert(!mock_dma_running());
    assert(mock_dmac[DMAC_CHCR2 >> 2] == (CHCR2_TA_BURST | CHCR2_ENABLE));
    assert(bytes && mock_dmac[DMAC_DMATCR2 >> 2] * 32u == bytes);
    mock_sb[SB_C2DST >> 2] = 1u;
    if (mock_sb[SB_C2DSTAT >> 2] == TA_YUV_INPUT)
        mock_yuv420((const uint8_t *)mock_dma_src, bytes);
    else
        mock_pvr[PVR_TA_ISP_CURRENT >> 2] += bytes;
}
#endif

static void hw_dma2_init(void)
{
    (void)dmac_read(DMAC_CHCR2);
    dmac_write(DMAC_SAR2, 0u);
    dmac_write(DMAC_DAR2, 0u);
    dmac_write(DMAC_DMATCR2, 0u);
    dmac_write(DMAC_CHCR2, CHCR2_TA_BURST);
    dmac_write(DMAC_DMAOR, (dmac_read(DMAC_DMAOR) & ~0x0006u) | 0x8201u);
    sb_write(SB_LMMODE0, 0u);
    sb_write(SB_LMMODE1, 0u);
    hw_sq_point_at_ta();
}

// While SB_C2DST reads 1, only a stop request may write channel 2.
// Wait for it to read 0 before programming the other registers.
static inline bool hw_dma2_idle(void)
{
    return (sb_read(SB_C2DST) & 1u) == 0u;
}

// Call with channel 2 idle. Align src to 32 bytes and pass a positive
// multiple of 32 for bytes.
static void hw_dma2_kick(const uint32_t *src, uint32_t target, uint32_t bytes)
{
    (void)dmac_read(DMAC_CHCR2);
    dmac_write(DMAC_CHCR2, CHCR2_TA_BURST);
    dmac_write(DMAC_SAR2, dmac_prepare_source(src));
    dmac_write(DMAC_DAR2, (target - TA_POLYGON_INPUT) * 2u);
    dmac_write(DMAC_DMATCR2, bytes >> 5);
    dmac_write(DMAC_CHCR2, CHCR2_TA_BURST | CHCR2_ENABLE);
    sb_write(SB_C2DSTAT, target);
    sb_write(SB_C2DLEN, bytes);
    sb_write(SB_C2DST, 1u);
}

static void hw_dma2_ack(void)
{
    uint32_t ctrl = dmac_read(DMAC_CHCR2);
    dmac_write(DMAC_CHCR2, ctrl & ~(CHCR2_ENABLE | CHCR2_ENDED));
}

static bool hw_dma2_stop(void)
{
    sb_write(SB_C2DST, 0u);
    for (uint32_t guard = 0u; !hw_dma2_idle(); ++guard) {
        if (guard == 65536u)
            return false;
    }
    hw_dma2_ack();
    sb_write(SB_ISTNRM, IRQ_DMA2_END);
    // A stopped upload can leave the converter expecting more data.
    // Restart it and wait for the write before allowing texture bursts.
    pvr_write(PVR_YUV_BASE, 0u);
    (void)pvr_read(PVR_YUV_CONTROL);
    return true;
}

typedef struct {
    ShineHwCallback fn;
    void *arg;
} Callback;

typedef struct {
    Callback vsync, hsync, eor, wait;
} Callbacks;

static struct {
    bool initialized;
    bool shutting_down;
    volatile uint8_t in_callback;
    ShineHwConfig cfg;
    void (*irq_remove)(void *ctx);
    void *irq_ctx;
    uint32_t (*clock_read_ticks)(void *ctx);
    void *clock_ctx;
    uint32_t saved_iml6nrm;
    uint32_t saved_iml6ext;
    uint32_t saved_iml6err;
    uint32_t eff_width;
    uint32_t eff_height;
    uint32_t capabilities;
    uint32_t tiles_x;
    uint32_t tiles_y;
    uint32_t fb_count;
    uint32_t fb_bytes;
    uint32_t fb_start[2];
    uint32_t field_offset[2];
    uint32_t fb_clip_x;
    uint32_t fb_clip_y;
    uint32_t fb_read_size;
    uint32_t video_start_x;
    uint32_t video_start_y;
    uint32_t fb_read_ctrl;
    uint32_t fb_write_ctrl;
    uint32_t fb_write_stride;
    uint32_t scaler_ctrl;
    uint32_t y_coeff;
    uint32_t video_ctrl;
    uint8_t core_rev;
    bool flicker_free;
    bool pure_interlace;
    bool blanked;
    volatile uint32_t display_dirty;

    TaBank ta_bank[2];
    volatile uint8_t ta_bank_state[2];
    uint8_t active_ta_bank;
    volatile int8_t inflight_ta_bank;
    volatile int8_t render_ta_bank;

    // 2-FB chip-isolated display ring.
    volatile uint8_t display_fb;
    uint8_t next_fb_hint;
    volatile int8_t render_fb;
    volatile uint8_t ready_q[2]; // stats.ready_count framebuffers, oldest first

    // Elastic VSync counters.
    volatile uint32_t vblank_count;
    volatile uint32_t flip_vblank_count;
    uint32_t last_flip_vblank;
    uint32_t vsync_interval;
    uint32_t field_toggle;

    // Deferred list buffers (OM, TP, TM, PT).
    uint32_t *list_base[SHINE_HW_LIST_COUNT];
    uint32_t *list_cur[SHINE_HW_LIST_COUNT];
    uint32_t list_cap[SHINE_HW_LIST_COUNT];
    uint32_t list_closed_bytes[SHINE_HW_LIST_COUNT];
    uint8_t list_used_mask;
    bool opaque_written;
    bool opaque_closed;
    bool direct_frame;
    bool direct_list_open;
    ShineHwList direct_list;
    bool scene_open;
    bool scene_submitted;
    bool display_frame_queued;
    volatile bool ta_sealed;
    volatile bool scene_rejected;
    volatile bool texture_render;

    // Ch2 DMA ring & zero-copy OM->TM shared modifier spans.
    DmaJob dma_q[DMA_QUEUE_CAP];
    volatile uint8_t dma_head;
    volatile uint8_t dma_tail;
    volatile uint8_t dma_owner;
    volatile bool dma_head_started;
    volatile uint32_t yuv_pending_irqs; // Mask of pending DMA2 and YUV end IRQs.
    SharedModSpan tm_spans[TM_MAX_SPANS];
    uint8_t tm_span_count;
    uint32_t tm_shared_bytes;
    bool scene_tm_mask_set;
    uint32_t scene_tm_rows[TM_MASK_ROWS];
    bool scene_presort_set;
    uint32_t scene_presort_rows[TM_MASK_ROWS];

    BgPlane bg;

    // Timing & telemetry.
    volatile uint32_t ta_start_tcnt;
    volatile uint32_t ta_done;
    volatile uint32_t dma_start_tcnt;
    volatile bool ta_dirty; // reset the TA once CORE is idle, before its next scene
    volatile uint32_t render_start_blank; // vblank_count as CORE started
    volatile uint8_t scene_bank; // TA bank of the scene submitted last
    volatile uint32_t submitted_serial;
    volatile uint32_t bank_serial[2];
    volatile uint32_t fb_serial[2];
    volatile uint32_t fb_render_ticks[2];
    volatile ShineHwFlip last_flip;
    volatile ShineHwStats stats;

    Callbacks callbacks;

    // 64-bit Texture VRAM allocator state.
    VramBlock blocks[VRAM_MAX_BLOCKS];
    int16_t head_block;
    VqPage vq_pages[VRAM_MAX_VQ_PAGES];
    bool vram_ready;
    bool compacting;
} g_hw;

static ShineWriter direct_writer = {SHINE_WRITE_RAM, NULL, 0};

static inline uint32_t hw_timer_now(void)
{
    if (g_hw.clock_read_ticks)
        return ~g_hw.clock_read_ticks(g_hw.clock_ctx);
#ifdef __sh__
    return SH4_TCNT0;
#else
    mock_tcnt0 -= mock_tcnt0_step;
    return mock_tcnt0;
#endif
}

// The limit on a wait with IRQs enabled.
typedef struct {
    uint32_t end;   // vblank_count that ends the wait
    uint32_t blank; // vblank_count at the last poll
    uint32_t polls; // polls since vblank_count last moved
} HwWait;

static inline HwWait hw_wait_begin(uint32_t blanks)
{
    uint32_t now = g_hw.vblank_count;
    return (HwWait){.end = now + blanks, .blank = now};
}

// Call once per poll until it returns true. The wait also expires if blanks
// stop arriving.
static bool hw_wait_expired(HwWait *wait)
{
    uint32_t now = g_hw.vblank_count;
    if (now == wait->blank)
        return ++wait->polls >= BLANK_STALL_POLLS;
    wait->blank = now;
    wait->polls = 0u;
    return (int32_t)(now - wait->end) >= 0;
}

static inline void hw_invoke_wait_cb(void)
{
    if (!g_hw.callbacks.wait.fn)
        return;
    // Snapshot the hook and argument together. The wait itself needs IRQs.
    uint32_t sr = hw_irq_save();
    Callback wait = g_hw.callbacks.wait;
    hw_irq_restore(sr);
    if (!wait.fn)
        return;
    g_hw.in_callback++;
    wait.fn(wait.arg);
    g_hw.in_callback--;
}

// This poll and the next run with IRQs masked, while vblank_count stands
// still. Both return without their event if the raster has stopped.
static void hw_wait_scanline_zero(void)
{
    uint32_t polls = 0u;
    while (!(pvr_read(PVR_SYNC_STATUS) & SYNC_LINE_MASK) &&
           ++polls < BLANK_STALL_POLLS)
        ;
    polls = 0u;
    while ((pvr_read(PVR_SYNC_STATUS) & SYNC_LINE_MASK) &&
           ++polls < BLANK_STALL_POLLS)
        ;
}

static void hw_wait_vblank_in(void)
{
    sb_write(SB_ISTNRM, IRQ_VBLANK_IN);
    uint32_t polls = 0u;
    while (!(sb_read(SB_ISTNRM) & IRQ_VBLANK_IN) &&
           ++polls < BLANK_STALL_POLLS)
        ;
    sb_write(SB_ISTNRM, IRQ_VBLANK_IN);
}

static void hw_install_level6_isr(void)
{
    uint32_t sr = hw_irq_save();
    g_hw.saved_iml6nrm = sb_read(SB_IML6NRM);
    g_hw.saved_iml6ext = sb_read(SB_IML6EXT);
    g_hw.saved_iml6err = sb_read(SB_IML6ERR);
    sb_write(SB_IML6NRM, 0u);
    sb_write(SB_IML6EXT, 0u);
    sb_write(SB_IML6ERR, 0u);
    sb_write(SB_ISTNRM, IRQ_LEVEL6_NORMAL);
    sb_write(SB_ISTERR, IRQ_LEVEL6_ERROR);
    if (g_hw.cfg.host.install_irq)
        g_hw.cfg.host.install_irq(shine_hw_isr, g_hw.cfg.host.ctx);
    sb_write(SB_IML6NRM, IRQ_LEVEL6_NORMAL);
    sb_write(SB_IML6ERR, IRQ_LEVEL6_ERROR);
    hw_irq_restore(sr);
}

ShineHwCable shine_hw_detect_cable(void)
{
#ifdef __sh__
    uint32_t sr = hw_irq_save();
    // Set Port A pins 8 and 9 to input (pull-up off) and sample cable pins.
    SH4_PCTRA = (SH4_PCTRA & 0xfff0ffffu) | 0x000a0000u;
    (void)SH4_PCTRA;
    __asm__ volatile(".rept 8\n\tnop\n\t.endr" : : : "memory");
    uint32_t bits = ((uint32_t)SH4_PDTRA >> 8) & 3u;
    hw_irq_restore(sr);
    return (ShineHwCable)bits;
#else
    return mock_cable;
#endif
}

ShineHwConfig shine_hw_default_config(void)
{
    ShineHwCable cable = shine_hw_detect_cable();
    bool is_vga = (cable == SHINE_HW_CABLE_VGA);
    ShineHwConfig cfg;
    __builtin_memset(&cfg, 0, sizeof(cfg));
    cfg.video = is_vga ? SHINE_HW_VIDEO_VGA : SHINE_HW_VIDEO_NTSC;
    cfg.cable = cable;
    cfg.fb_format = SHINE_HW_FB_RGB565;
    cfg.width = 640u;
    cfg.height = 480u;
    cfg.interlace = false;
    cfg.pseudo_noninterlace = !is_vga;
    cfg.dither = true;
    cfg.vsync_count = 1u;
    return cfg;
}

static inline uint32_t float_bits(float f)
{
    union {
        float f;
        uint32_t u;
    } u = {f};
    return u.u;
}

static inline uint32_t align_up(uint32_t v, uint32_t a)
{
    return (v + (a - 1u)) & ~(a - 1u);
}

// The Y scaler needs consecutive tiles down each column, even for the
// 0x401 interlace filter. TA object lists always use row-major tile IDs.
static inline bool regions_by_column(void)
{
    return g_hw.scaler_ctrl != SCALER_UNITY;
}

// i selects the next region to render. tile selects its object pointers.
// Only the final region in traversal order may carry REGION_LAST_ENTRY.
static void write_region_array(uint32_t bank_idx)
{
    const TaBank *bank = &g_hw.ta_bank[bank_idx];
    uint32_t tx = g_hw.tiles_x;
    uint32_t ty = g_hw.tiles_y;
    uint32_t tiles = tx * ty;
    if (!tiles)
        return;

    // All 5 lists get 16-word (64-byte) OPB blocks per tile (code 2).
    const uint32_t stride = 16u * 4u;
    uint32_t op_start = bank->ol_base;
    uint32_t om_start = op_start + stride * tiles;
    uint32_t tp_start = om_start + stride * tiles;
    uint32_t tm_start = tp_start + stride * tiles;
    uint32_t pt_start = tm_start + stride * tiles;

    uint32_t dst = bank->region_base;
    if (g_hw.capabilities & CAP_DUMMY_REGION) {
        volatile uint32_t *out = vram32_ptr(dst);
        out[0] = REGION_NO_FLUSH;
        out[1] = REGION_LIST_EMPTY;
        out[2] = REGION_LIST_EMPTY;
        out[3] = REGION_LIST_EMPTY;
        out[4] = REGION_LIST_EMPTY;
        out[5] = REGION_LIST_EMPTY;
        dst += sizeof(RegionEntry);
    }

    bool two_entries = (g_hw.capabilities & CAP_TWO_ENTRIES) != 0u;
    bool by_cols = regions_by_column();

    for (uint32_t i = 0; i < tiles; ++i) {
        uint32_t x = by_cols ? (i / ty) : (i % tx);
        uint32_t y = by_cols ? (i % ty) : (i / tx);
        uint32_t tile = y * tx + x;

        RegionEntry e;
        e.control = ((i + 1u == tiles) ? REGION_LAST_ENTRY : 0u) |
                    ((y & 63u) << 8) | ((x & 63u) << 2);
        e.opaque = op_start + stride * tile;
        e.opaque_mod = om_start + stride * tile;
        e.trans = tp_start + stride * tile;
        e.trans_mod = tm_start + stride * tile;
        e.punch = pt_start + stride * tile;

        volatile uint32_t *out = vram32_ptr(dst);
        if (two_entries) {
            out[0] = (e.control & ~(REGION_LAST_ENTRY | REGION_KEEP_Z)) |
                     REGION_NO_FLUSH;
            out[1] = e.opaque;
            out[2] = e.opaque_mod;
            out[3] = e.trans;
            out[4] = e.trans_mod;
            out[5] = e.punch;
            out[6] = (e.control | REGION_KEEP_Z) & ~REGION_NO_FLUSH;
            out[7] = REGION_LIST_EMPTY;
            out[8] = REGION_LIST_EMPTY;
            out[9] = REGION_LIST_EMPTY;
            out[10] = REGION_LIST_EMPTY;
            out[11] = REGION_LIST_EMPTY;
            dst += sizeof(RegionEntry) * 2u;
        } else {
            out[0] = e.control;
            out[1] = e.opaque;
            out[2] = e.opaque_mod;
            out[3] = e.trans;
            out[4] = e.trans_mod;
            out[5] = e.punch;
            dst += sizeof(RegionEntry);
        }
    }
}

static inline uint32_t tile_row_mask(uint32_t tx)
{
    return tx >= 32u ? 0xffffffffu : (tx ? ((1u << tx) - 1u) : 0u);
}

// Render-to-texture runs at SCALER_UNITY (row-major), while the TA binned each
// tile's object pointers into its full-grid y * tiles_x + x slot.
static void write_sub_region_array(uint32_t bank_idx, uint32_t sub_tx,
                                   uint32_t sub_ty)
{
    const TaBank *bank = &g_hw.ta_bank[bank_idx];
    uint32_t full_tx = g_hw.tiles_x;
    uint32_t full_tiles = full_tx * g_hw.tiles_y;
    uint32_t sub_tiles = sub_tx * sub_ty;
    if (!full_tiles || !sub_tiles)
        return;

    const uint32_t stride = 16u * 4u;
    uint32_t op_start = bank->ol_base;
    uint32_t om_start = op_start + stride * full_tiles;
    uint32_t tp_start = om_start + stride * full_tiles;
    uint32_t tm_start = tp_start + stride * full_tiles;
    uint32_t pt_start = tm_start + stride * full_tiles;

    uint32_t dst = bank->region_base;
    if (g_hw.capabilities & CAP_DUMMY_REGION) {
        volatile uint32_t *out = vram32_ptr(dst);
        out[0] = REGION_NO_FLUSH;
        out[1] = REGION_LIST_EMPTY;
        out[2] = REGION_LIST_EMPTY;
        out[3] = REGION_LIST_EMPTY;
        out[4] = REGION_LIST_EMPTY;
        out[5] = REGION_LIST_EMPTY;
        dst += sizeof(RegionEntry);
    }

    bool two_entries = (g_hw.capabilities & CAP_TWO_ENTRIES) != 0u;
    uint32_t any_presort = 0u;
    for (uint32_t i = 0; i < sub_tiles; ++i) {
        uint32_t x = i % sub_tx;
        uint32_t y = i / sub_tx;
        uint32_t tile = y * full_tx + x;
        bool has_tm = !(y < TM_MASK_ROWS && x < 32u) ||
                      (bank->pending_tm_rows[y] & (1u << x)) != 0u;
        uint32_t presort =
            (y < TM_MASK_ROWS && x < 32u &&
             (bank->pending_presort_rows[y] & (1u << x)))
                ? REGION_PRESORT
                : 0u;
        any_presort |= presort;

        RegionEntry e;
        e.control = ((i + 1u == sub_tiles) ? REGION_LAST_ENTRY : 0u) |
                    presort | ((y & 63u) << 8) | ((x & 63u) << 2);
        e.opaque = op_start + stride * tile;
        e.opaque_mod = om_start + stride * tile;
        e.trans = tp_start + stride * tile;
        e.trans_mod = has_tm ? (tm_start + stride * tile) : REGION_LIST_EMPTY;
        e.punch = pt_start + stride * tile;

        volatile uint32_t *out = vram32_ptr(dst);
        if (two_entries) {
            out[0] = (e.control & ~(REGION_LAST_ENTRY | REGION_KEEP_Z)) |
                     REGION_NO_FLUSH;
            out[1] = e.opaque;
            out[2] = e.opaque_mod;
            out[3] = e.trans;
            out[4] = e.trans_mod;
            out[5] = e.punch;
            out[6] = (e.control | REGION_KEEP_Z) & ~REGION_NO_FLUSH;
            out[7] = REGION_LIST_EMPTY;
            out[8] = REGION_LIST_EMPTY;
            out[9] = REGION_LIST_EMPTY;
            out[10] = REGION_LIST_EMPTY;
            out[11] = REGION_LIST_EMPTY;
            dst += sizeof(RegionEntry) * 2u;
        } else {
            out[0] = e.control;
            out[1] = e.opaque;
            out[2] = e.opaque_mod;
            out[3] = e.trans;
            out[4] = e.trans_mod;
            out[5] = e.punch;
            dst += sizeof(RegionEntry);
        }
    }
    if (g_hw.core_rev == 5u)
        pvr_write(PVR_FEED_CONFIG, any_presort ? 1u : 0u);
}

// Each TA bank retains its own previous mask. Patch changed tiles just
// before rendering, using the same traversal and entry spacing as the builder.
// In a two-entry region only the first entry contains list pointers.
static void sync_bank_region_array(uint32_t bank_idx)
{
    TaBank *bank = &g_hw.ta_bank[bank_idx];
    uint32_t tx = g_hw.tiles_x;
    uint32_t ty = g_hw.tiles_y;
    if (!tx || tx > 32u || !ty || ty > TM_MASK_ROWS || g_hw.cfg.anti_alias)
        return;

    const uint32_t row_all = tile_row_mask(tx);
    const uint32_t stride = 16u * 4u;
    const uint32_t tiles = tx * ty;
    const bool by_cols = regions_by_column();
    const uint32_t tm_start = bank->ol_base + 3u * stride * tiles;
    const uint32_t entry_bytes =
        ((g_hw.capabilities & CAP_TWO_ENTRIES) ? 2u : 1u) *
        (uint32_t)sizeof(RegionEntry);
    const uint32_t step_x = by_cols ? ty * entry_bytes : entry_bytes;
    const uint32_t step_y = by_cols ? entry_bytes : tx * entry_bytes;
    const uint32_t base_dst =
        bank->region_base +
        ((g_hw.capabilities & CAP_DUMMY_REGION) ? (uint32_t)sizeof(RegionEntry)
                                                : 0u);

    uint32_t any_presort = 0u;
    for (uint32_t y = 0; y < ty; ++y) {
        uint32_t want_tm = bank->pending_tm_rows[y] & row_all;
        uint32_t diff_tm = want_tm ^ bank->applied_tm_rows[y];
        if (diff_tm) {
            bank->applied_tm_rows[y] = want_tm;
            while (diff_tm) {
                uint32_t x = (uint32_t)__builtin_ctz(diff_tm);
                diff_tm &= diff_tm - 1u;
                uint32_t tile = y * tx + x;
                volatile uint32_t *entry =
                    vram32_ptr(base_dst + y * step_y + x * step_x);
                entry[4] = (want_tm & (1u << x)) ? (tm_start + stride * tile)
                                                 : REGION_LIST_EMPTY;
            }
        }

        uint32_t want_ps = bank->pending_presort_rows[y] & row_all;
        any_presort |= want_ps;
        uint32_t diff_ps = want_ps ^ bank->applied_presort_rows[y];
        if (diff_ps) {
            bank->applied_presort_rows[y] = want_ps;
            while (diff_ps) {
                uint32_t x = (uint32_t)__builtin_ctz(diff_ps);
                diff_ps &= diff_ps - 1u;
                volatile uint32_t *entry =
                    vram32_ptr(base_dst + y * step_y + x * step_x);
                uint32_t ctl = entry[0];
                if (want_ps & (1u << x))
                    ctl |= REGION_PRESORT;
                else
                    ctl &= ~REGION_PRESORT;
                entry[0] = ctl;
                if (g_hw.capabilities & CAP_TWO_ENTRIES) {
                    uint32_t ctl2 = entry[6];
                    if (want_ps & (1u << x))
                        ctl2 |= REGION_PRESORT;
                    else
                        ctl2 &= ~REGION_PRESORT;
                    entry[6] = ctl2;
                }
            }
        }
    }
    if (g_hw.core_rev == 5u)
        pvr_write(PVR_FEED_CONFIG, any_presort ? 1u : 0u);
}

static void arm_ta_bank(uint32_t bank_idx)
{
    const TaBank *bank = &g_hw.ta_bank[bank_idx];
    if (g_hw.ta_dirty) {
        pvr_write(PVR_SOFT_RESET, RESET_TA);
        pvr_write(PVR_SOFT_RESET, 0u);
        g_hw.ta_dirty = false;
    }
    // Zero OL_LIMIT across LIST_INIT so CLX2 never faults on the prior
    // downward OPB pointer (KallistiOS pvr_sync_reg_buffer).
    pvr_write(PVR_TA_OL_LIMIT, 0u);
    pvr_write(PVR_TA_OL_BASE, bank->ol_base);
    pvr_write(PVR_TA_NEXT_OPB_INIT, bank->next_opb_init);
    pvr_write(PVR_TA_ISP_BASE, bank->isp_base);
    pvr_write(PVR_TA_ISP_LIMIT, bank->isp_limit);
    pvr_write(PVR_TA_GLOB_TILE,
              ((g_hw.tiles_y - 1u) << 16) | (g_hw.tiles_x - 1u));
    // All 5 lists enabled at OPB code 2 (16 words) + downward allocation.
    pvr_write(PVR_TA_ALLOC_CTRL, 0x00122222u);
    pvr_write(PVR_TA_LIST_INIT, INIT_LISTS);
    (void)pvr_read(PVR_TA_LIST_INIT);
    pvr_write(PVR_TA_OL_LIMIT, bank->ol_limit);

    // Clear any standing overflow latched during register arming so it cannot
    // reject the newly opened scene.
    uint32_t faults =
        sb_read(SB_ISTERR) & (IRQ_ERR_ISP_OVERFLOW | IRQ_ERR_OL_OVERFLOW);
    if (faults)
        sb_write(SB_ISTERR, faults);
}

static void rearm_active_ta_locked(uint8_t bank_idx)
{
    g_hw.active_ta_bank = bank_idx;
    g_hw.ta_bank_state[bank_idx] = TA_BANK_FILLING;
    g_hw.stats.active_ta_bank = bank_idx;
    g_hw.stats.lists_sent = 0u;
    g_hw.stats.lists_done = 0u;
    arm_ta_bank(bank_idx);
}

static void reset_list_cursors(void)
{
    for (unsigned i = 0; i < SHINE_HW_LIST_COUNT; ++i) {
        g_hw.list_cur[i] = g_hw.list_base[i];
        g_hw.list_closed_bytes[i] = 0u;
    }
    g_hw.list_used_mask = 0u;
    g_hw.opaque_written = false;
    g_hw.opaque_closed = false;
    g_hw.direct_frame = false;
    g_hw.direct_list_open = false;
    direct_writer = (ShineWriter){SHINE_WRITE_RAM, NULL, 0};
    g_hw.ta_sealed = false;
    g_hw.scene_rejected = false;
    g_hw.tm_span_count = 0u;
    g_hw.tm_shared_bytes = 0u;
    g_hw.scene_tm_mask_set = false;
    g_hw.scene_presort_set = false;
}

static inline bool submission_owns_buffers(void)
{
    return g_hw.scene_submitted || g_hw.ta_sealed ||
           g_hw.dma_owner != DMA2_FREE || g_hw.texture_render;
}

// DMA2_FREE can coincide with a previous owner's transfer. A YUV upload
// can hold the TA input after its DMA completes.
static inline bool dma2_available(void)
{
    return g_hw.dma_owner == DMA2_FREE && hw_dma2_idle();
}

static void abort_ta_and_dma_locked(uint8_t bank)
{
    g_hw.dma_head_started = false;
    // DMA can still read the source after a timeout. A failed stop
    // keeps both the buffer and the channel reserved.
    if (!hw_dma2_stop()) {
        g_hw.dma_owner = DMA2_STUCK;
        g_hw.stats.ta_busy = 0u;
        g_hw.ta_sealed = false;
        g_hw.inflight_ta_bank = -1;
        return;
    }
    g_hw.ta_dirty = true;
    sb_write(SB_ISTNRM, IRQ_DMA2_END | IRQ_OPAQUE_END | IRQ_OPAQUE_MOD_END |
                            IRQ_TRANS_END | IRQ_TRANS_MOD_END | IRQ_PUNCH_END);
    g_hw.stats.ta_busy = 0u;
    g_hw.ta_sealed = false;
    g_hw.inflight_ta_bank = -1;
    g_hw.dma_head = 0u;
    g_hw.dma_tail = 0u;
    g_hw.dma_owner = DMA2_FREE;
    g_hw.ta_bank_state[bank] = TA_BANK_FREE;
}

// Stop a render that never signalled its end and free its TA bank.
static void abort_core_locked(void)
{
    pvr_write(PVR_SOFT_RESET, RESET_RENDERER);
    pvr_write(PVR_SOFT_RESET, 0u);
    sb_write(SB_ISTNRM, IRQ_RENDER_END_ALL);
    g_hw.stats.core_busy = 0u;
    if (g_hw.render_ta_bank >= 0)
        g_hw.ta_bank_state[g_hw.render_ta_bank] = TA_BANK_FREE;
    g_hw.render_ta_bank = -1;
    g_hw.render_fb = -1;
}

static int pick_free_fb(void)
{
    uint32_t count = g_hw.fb_count;
    uint32_t start = g_hw.next_fb_hint;
    for (uint32_t step = 0; step < count; ++step) {
        uint32_t fb = (start + step) % count;
        if (fb == g_hw.display_fb)
            continue;
        if ((int)fb == g_hw.render_fb)
            continue;
        bool queued = false;
        for (uint32_t q = 0; q < g_hw.stats.ready_count; ++q) {
            if (g_hw.ready_q[q] == fb) {
                queued = true;
                break;
            }
        }
        if (!queued) {
            g_hw.next_fb_hint = (uint8_t)((fb + 1u) % count);
            return (int)fb;
        }
    }
    return -1;
}

// Call with IRQs masked. A finished picture awaiting scanout occupies the
// only other framebuffer, even when the render core is already idle.
static void try_start_core_locked(void)
{
    if (g_hw.stats.core_busy || g_hw.texture_render || g_hw.stats.ready_count > 0u)
        return;

    int ready_bank = -1;
    // Prefer older bank if both are TA_BANK_READY.
    if (g_hw.ta_bank_state[0] == TA_BANK_READY &&
        g_hw.ta_bank_state[1] == TA_BANK_READY) {
        ready_bank = (g_hw.bank_serial[0] <= g_hw.bank_serial[1]) ? 0 : 1;
    } else if (g_hw.ta_bank_state[0] == TA_BANK_READY) {
        ready_bank = 0;
    } else if (g_hw.ta_bank_state[1] == TA_BANK_READY) {
        ready_bank = 1;
    }
    if (ready_bank < 0)
        return;

    int fb = pick_free_fb();
    if (fb < 0)
        return;

    TaBank *bank = &g_hw.ta_bank[ready_bank];
    sync_bank_region_array((uint32_t)ready_bank);

    g_hw.stats.core_busy = 1u;
    g_hw.ta_bank_state[ready_bank] = TA_BANK_RENDERING;
    g_hw.render_ta_bank = (int8_t)ready_bank;
    g_hw.render_fb = (int8_t)fb;
    g_hw.render_start_blank = g_hw.vblank_count;
    g_hw.fb_serial[fb] = g_hw.bank_serial[ready_bank];

    if (g_hw.capabilities & CAP_RESET_BEFORE_RENDER) {
        pvr_write(PVR_SOFT_RESET, RESET_RENDERER);
        pvr_write(PVR_SOFT_RESET, 0u);
    }
    pvr_write(PVR_REGION_BASE, bank->region_base);
    pvr_write(PVR_PARAM_BASE, bank->isp_base);
    pvr_write(PVR_FB_WRITE_START1, g_hw.fb_start[fb]);
    pvr_write(PVR_BG_TAG, bank->bg_tag);
    pvr_write(PVR_BG_DEPTH, float_bits(BG_DEPTH) & ~15u);
    pvr_write(PVR_FB_CLIP_X, g_hw.fb_clip_x);
    pvr_write(PVR_FB_CLIP_Y, g_hw.fb_clip_y);
    pvr_write(PVR_FB_WRITE_STRIDE, g_hw.fb_write_stride);
    pvr_write(PVR_FB_WRITE_CTRL, g_hw.fb_write_ctrl);

    uint32_t next = (uint32_t)ready_bank ^ 1u;
    bool in_phase = ((uint32_t)fb == next);
    // Flush any pending TA reset while CORE is still idle.
    if (in_phase && g_hw.ta_bank_state[next] == TA_BANK_FREE && g_hw.ta_dirty) {
        pvr_write(PVR_SOFT_RESET, RESET_TA);
        pvr_write(PVR_SOFT_RESET, 0u);
        g_hw.ta_dirty = false;
    }

    sb_write(SB_ISTNRM, IRQ_RENDER_END_ALL);
    g_hw.stats.render_start_tcnt = hw_timer_now();
    pvr_write(PVR_START_RENDER, 0xffffffffu);

    // Move TA behind PVR_START_RENDER when chip-isolated; skip after a dropped
    // render so the freed bank re-arms on its matching SDRAM chip next frame.
    if (in_phase && g_hw.ta_bank_state[next] == TA_BANK_FREE) {
        arm_ta_bank(next);
        g_hw.ta_bank_state[next] = TA_BANK_FILLING;
        g_hw.active_ta_bank = (uint8_t)next;
        g_hw.stats.active_ta_bank = (uint8_t)next;
    }
}

static void grow_ta_limits_locked(bool grow_isp)
{
    const uint32_t gap = ISP_SPARE_BYTES;
    for (unsigned b = 0; b < 2u; ++b) {
        TaBank *bank = &g_hw.ta_bank[b];
        if (grow_isp) {
            if (bank->isp_limit + 0x2000u + 0x4000u <= bank->ol_base) {
                bank->isp_limit += 0x2000u;
                bank->ol_limit = (bank->isp_limit + gap) & ~63u;
                bank->isp_limit = bank->ol_limit - gap;
            }
        } else {
            if (bank->ol_limit > bank->isp_base + 0x2800u) {
                bank->ol_limit = (bank->ol_limit - 0x800u) & ~63u;
                bank->isp_limit = bank->ol_limit - gap;
            }
        }
    }
}

static void handle_errors_locked(uint32_t faults)
{
    // Handle TA overflow errors before list completion can start CORE.
    if (faults & (IRQ_ERR_ISP_OVERFLOW | IRQ_ERR_OL_OVERFLOW)) {
        if (faults & IRQ_ERR_ISP_OVERFLOW) {
            g_hw.stats.isp_overflows++;
            grow_ta_limits_locked(true);
        }
        if (faults & IRQ_ERR_OL_OVERFLOW) {
            g_hw.stats.ol_overflows++;
            grow_ta_limits_locked(false);
        }
        g_hw.scene_rejected = true;
        g_hw.ta_dirty = true;
    }
    if (faults & IRQ_ERR_STRIP_OVERRUN)
        g_hw.stats.strip_overruns++;
}

static uint32_t take_errors(void)
{
    uint32_t faults = sb_read(SB_ISTERR) & IRQ_LEVEL6_ERROR;
    if (faults)
        sb_write(SB_ISTERR, faults);
    return faults;
}

static void finalize_ta_locked(void)
{
    // Some dispatchers deliver all normal events before sampling ISTERR.
    // Don't start CORE or re-arm the TA over a pending overflow.
    if (g_hw.cfg.host.shared_irq) {
        uint32_t faults = take_errors();
        if (faults)
            handle_errors_locked(faults);
    }
    int bank_idx = g_hw.inflight_ta_bank;
    uint32_t end = hw_timer_now();
    g_hw.ta_done = ~end;
    g_hw.stats.ta_time = g_hw.ta_start_tcnt - end;
    g_hw.stats.ta_busy = 0u;
    g_hw.ta_sealed = false;
    g_hw.inflight_ta_bank = -1;

    if (bank_idx < 0)
        return;

    TaBank *bank = &g_hw.ta_bank[bank_idx];
    uint32_t isp_dst = pvr_read(PVR_TA_ISP_CURRENT);
    if (isp_dst < bank->isp_base ||
        isp_dst + BG_COPY_WORDS * 4u > bank->ol_limit)
        isp_dst = bank->isp_limit;

    g_hw.stats.vertex_bytes = isp_dst - bank->isp_base;
    uint32_t opb = pvr_read(PVR_TA_NEXT_OPB);
    if (opb >= bank->ol_limit && opb < bank->ol_base &&
        bank->ol_base - opb > g_hw.stats.opb_overflow_bytes)
        g_hw.stats.opb_overflow_bytes = bank->ol_base - opb;

    if (!g_hw.texture_render && g_hw.scene_rejected) {
        g_hw.scene_rejected = false;
        g_hw.ta_bank_state[bank_idx] = TA_BANK_FREE;
        return;
    }

    // SKIP = 1 word past x,y,z (packed ARGB).
    bank->bg_tag = (1u << 24) | (((isp_dst - bank->isp_base) << 1) & 0x00fffff8u);

    const shz_alias_uint32_t *src = (const shz_alias_uint32_t *)&g_hw.bg;
    volatile uint32_t *dst = vram32_ptr(isp_dst);
    for (uint32_t i = 0; i < BG_PACKET_WORDS; ++i)
        dst[i] = src[i];
    for (uint32_t i = BG_PACKET_WORDS; i < BG_COPY_WORDS; ++i)
        dst[i] = 0u;

    if (g_hw.texture_render)
        return;

    g_hw.bank_serial[bank_idx] = ++g_hw.submitted_serial;
    g_hw.ta_bank_state[bank_idx] = TA_BANK_READY;
    try_start_core_locked();
}

// DMA completion releases the source data. List interrupts report binning.
// Either can arrive last. An opaque interrupt can precede the other
// submissions, so also wait for the foreground to seal the scene.
static bool ta_lists_complete_locked(void)
{
    return g_hw.ta_sealed && g_hw.stats.ta_busy && g_hw.dma_owner == DMA2_FREE &&
           g_hw.stats.lists_sent != 0u &&
           (g_hw.stats.lists_done & g_hw.stats.lists_sent) ==
               g_hw.stats.lists_sent;
}

static void dma_start_next_locked(void)
{
    // If the channel is busy, the next DMA end interrupt retries this job.
    if (!hw_dma2_idle())
        return;
    // An idle channel can still have an interrupt pending. Clear it so
    // the previous transfer cannot count as our first completion.
    if (!g_hw.stats.dma_jobs) {
        sb_write(SB_ISTNRM, IRQ_DMA2_END);
        g_hw.dma_start_tcnt = hw_timer_now();
    }
    const DmaJob *job = &g_hw.dma_q[g_hw.dma_head];
    g_hw.dma_head_started = true;
    hw_dma2_kick(job->src, job->target, job->bytes);
}

static void dma_enqueue_locked(const uint32_t *src, uint32_t target,
                               uint32_t bytes)
{
    if (!bytes)
        return;
    uint8_t tail = g_hw.dma_tail;
    g_hw.dma_q[tail].src = src;
    g_hw.dma_q[tail].target = target;
    g_hw.dma_q[tail].bytes = bytes;
    g_hw.dma_tail = (uint8_t)((tail + 1u) & (DMA_QUEUE_CAP - 1u));
    if (g_hw.dma_owner == DMA2_FREE) {
        g_hw.dma_owner = DMA2_LISTS;
        dma_start_next_locked();
    }
}

static void dma_step_locked(void)
{
    // The previous owner's interrupt can start the queue. Only a job
    // this driver started can count as complete and leave the queue.
    if (g_hw.dma_head_started) {
        uint8_t head = g_hw.dma_head;
        g_hw.stats.dma_bytes += g_hw.dma_q[head].bytes;
        ++g_hw.stats.dma_jobs;
        g_hw.dma_head = (uint8_t)((head + 1u) & (DMA_QUEUE_CAP - 1u));
        g_hw.dma_head_started = false;
    }
    if (g_hw.dma_head != g_hw.dma_tail) {
        dma_start_next_locked();
    } else {
        g_hw.stats.dma_time = g_hw.dma_start_tcnt - hw_timer_now();
        g_hw.dma_owner = DMA2_FREE;
    }
}

static uint32_t detect_capabilities(uint32_t *span_sort_out)
{
#ifdef __sh__
    uint32_t bus_rev = sb_read(SB_SBREV) & 0xffu;
#else
    uint32_t bus_rev = 11u;
#endif
    uint32_t span_sort = 0x101u;
    uint32_t caps;
    if (bus_rev >= 4u && bus_rev <= 6u) {
        caps = CAP_RESET_BEFORE_RENDER | CAP_TWO_ENTRIES;
        span_sort = 0x10101u;
    } else if (bus_rev == 8u) {
        caps = CAP_RESET_BEFORE_RENDER;
    } else {
        caps = CAP_DUMMY_REGION;
    }
    if (span_sort_out)
        *span_sort_out = span_sort;
    return caps;
}

// Zero bytes per pixel marks a gap in ShineHwFbFormat. Valid entries
// supply the VRAM budget and both framebuffer register encodings.
static const struct {
    uint8_t bytes, write_fmt, read_depth;
} fb_formats[] = {
    [SHINE_HW_FB_RGB565]   = {2u, 1u, 1u},
    [SHINE_HW_FB_RGB555]   = {2u, 0u, 0u},
    [SHINE_HW_FB_ARGB1555] = {2u, 3u, 0u},
    [SHINE_HW_FB_RGB888]   = {3u, 4u, 2u},
    [SHINE_HW_FB_ARGB8888] = {4u, 6u, 3u},
};

static bool compute_effective_mode(const ShineHwConfig *cfg, uint32_t caps,
                                   uint32_t *eff_w_out, uint32_t *eff_h_out)
{
    if (!cfg)
        return false;
    if ((unsigned)cfg->video > SHINE_HW_VIDEO_PAL ||
        (unsigned)cfg->cable > SHINE_HW_CABLE_COMPOSITE)
        return false;
    if (cfg->width && cfg->width != 320u && cfg->width != 640u &&
        cfg->width != 704u && cfg->width != 832u)
        return false;
    uint32_t width = cfg->width ? cfg->width : 640u;
    uint32_t src_height = cfg->height ? cfg->height : 480u;
    bool is_pal = (cfg->video == SHINE_HW_VIDEO_PAL);
    static const uint16_t pal_heights[5] = {496u, 512u, 528u, 544u, 560u};
    if (is_pal && cfg->pal_ext) {
        if (cfg->pal_ext_ratio > 4u)
            return false;
        uint8_t ratio = cfg->pal_ext_ratio;
        if (src_height == pal_heights[ratio])
            src_height = 480u;
        else if (src_height == (uint32_t)(pal_heights[ratio] / 2u))
            src_height = 240u;
    }
    if (src_height < 32u || src_height > 480u)
        return false;
    if ((width == 704u || width == 832u) &&
        (cfg->video != SHINE_HW_VIDEO_VGA || src_height != 480u))
        return false;
    if (cfg->extended_blanking && width != 832u)
        return false;
    uint32_t height = src_height;
    if (is_pal && cfg->pal_ext) {
        uint8_t ratio = cfg->pal_ext_ratio;
        height = (src_height >= 480u) ? pal_heights[ratio]
                                      : (uint32_t)(pal_heights[ratio] / 2u);
    }

    if ((unsigned)cfg->fb_format >= sizeof(fb_formats) / sizeof(fb_formats[0]))
        return false;
    uint32_t bpp_bytes = fb_formats[cfg->fb_format].bytes;
    if (!bpp_bytes)
        return false;
    uint32_t fb_bytes = align_up(width * height * bpp_bytes, 32u);
    if (fb_bytes >= VRAM_CHIP_BUDGET_32)
        return false;

    uint32_t ta_bytes = (VRAM_CHIP_BUDGET_32 - fb_bytes) & ~127u;
    uint32_t width_scale = cfg->anti_alias ? 2u : 1u;
    uint32_t tiles_x = (width / 32u) * width_scale;
    uint32_t tiles_y = (src_height + 31u) / 32u;
    if (tiles_y > TA_MAX_TILE_ROWS)
        tiles_y = TA_MAX_TILE_ROWS;
    uint32_t tiles = tiles_x * tiles_y;
    uint32_t opb_area = 5u * 16u * 4u * tiles;
    uint32_t entries_per_tile = (caps & CAP_TWO_ENTRIES) ? 2u : 1u;
    uint32_t region_bytes =
        tiles * (uint32_t)sizeof(RegionEntry) * entries_per_tile +
        ((caps & CAP_DUMMY_REGION) ? (uint32_t)sizeof(RegionEntry) : 0u);
    if (ta_bytes < region_bytes + opb_area + 0x8000u)
        return false;

    if (eff_w_out)
        *eff_w_out = width;
    if (eff_h_out)
        *eff_h_out = height;
    return true;
}

static void configure_video_and_fbs(const ShineHwConfig *cfg)
{
    uint32_t width = cfg->width ? cfg->width : 640u;
    uint32_t height = cfg->height ? cfg->height : 480u;
    bool is_vga = (cfg->video == SHINE_HW_VIDEO_VGA);
    bool is_pal = (cfg->video == SHINE_HW_VIDEO_PAL);
    bool two_fields =
        !is_vga && (cfg->interlace || cfg->pseudo_noninterlace || height >= 480u);
    bool flicker_free =
        !is_vga && height >= 480u && !cfg->interlace && !cfg->pseudo_noninterlace;
    bool pure_interlace =
        !is_vga && two_fields && cfg->interlace && !cfg->pseudo_noninterlace;

    static const uint16_t pal_heights[5] = {496u, 512u, 528u, 544u, 560u};
    static const uint16_t pal_vscale[5] = {0x3deu, 0x3bfu, 0x3a2u, 0x387u,
                                           0x36du};
    static const uint16_t pal_vscale_double[5] = {0x7bdu, 0x780u, 0x745u,
                                                  0x70fu, 0x6dbu};
    static const uint8_t pal_top[5] = {42u, 38u, 34u, 30u, 26u};
    uint8_t ratio = (cfg->pal_ext_ratio <= 4u) ? cfg->pal_ext_ratio : 1u;
    uint32_t src_height = height;
    if (is_pal && cfg->pal_ext) {
        if (src_height == pal_heights[ratio])
            src_height = 480u;
        else if (src_height == (uint32_t)(pal_heights[ratio] / 2u))
            src_height = 240u;
    }
    // The background covers what CORE renders, before its scaler changes the size.
    uint32_t width_scale = cfg->anti_alias ? 2u : 1u;
    g_hw.bg.top_right.x = (float)(width * width_scale);
    g_hw.bg.bottom_left.y = (float)src_height;
    if (is_pal && cfg->pal_ext)
        height = (src_height >= 480u) ? pal_heights[ratio]
                                      : (uint32_t)(pal_heights[ratio] / 2u);
    g_hw.eff_width = width;
    g_hw.eff_height = height;
    g_hw.flicker_free = flicker_free;
    g_hw.pure_interlace = pure_interlace;

    uint32_t bpp_bits = fb_formats[cfg->fb_format].bytes * 8u;
    uint32_t write_fmt = fb_formats[cfg->fb_format].write_fmt;
    uint32_t read_depth = fb_formats[cfg->fb_format].read_depth;

    // Signal generator timing registers.
    uint32_t line_clocks, lines, hblank_start, hblank_end, hsync_w;
    uint32_t vblank_start, vblank_end, vblank_in, vblank_out;
    uint32_t vsync_w, broad_w, eq_w, origin_x, origin_y1, origin_y2;
    uint32_t field_src = 0u;

    if (is_vga) {
        line_clocks = 857u;
        lines = 524u;
        hblank_end = 126u;
        hblank_start = 837u;
        vblank_end = 40u;
        vblank_start = 520u;
        vblank_in = 520u;
        vblank_out = 21u;
        hsync_w = 63u;
        vsync_w = 3u;
        broad_w = 793u;
        eq_w = 15u;
        origin_x = 168u;
        origin_y1 = 40u;
        origin_y2 = 40u;
        if (width == 704u) {
            // 640x480 VGA signal with 32 extra columns on each side, keeping
            // 73 pixel clocks of black back-porch for VGA DC restoration.
            origin_x = 136u;
            hblank_end = 136u;
            hblank_start = 840u;
        } else if (width == 832u) {
            hsync_w = 13u;
            broad_w = 843u;
            eq_w = 3u;
            origin_x = 20u;
            if (cfg->extended_blanking) {
                line_clocks = 908u;
                lines = 494u;
                origin_x = 69u;
                origin_y1 = origin_y2 = vblank_end = vblank_out = 14u;
                vblank_start = vblank_in = 494u;
            }
            hblank_end = origin_x;
            hblank_start = origin_x + width;
        }
    } else if (is_pal) {
        line_clocks = 863u;
        lines = two_fields ? 624u : 312u;
        hblank_end = 141u;
        hblank_start = 843u;
        vblank_end = two_fields ? 44u : 22u;
        vblank_start = two_fields ? 620u : 308u;
        vblank_in = (height >= 480u) ? 308u : 310u;
        vblank_out = 21u;
        hsync_w = 63u;
        vsync_w = two_fields ? 5u : 3u;
        broad_w = two_fields ? 362u : 799u;
        eq_w = two_fields ? 31u : 15u;
        field_src = two_fields ? 0u : 2u;
        origin_x = 174u;
        if (cfg->pal_ext) {
            origin_y2 = pal_top[ratio];
            origin_y1 = two_fields ? (origin_y2 - 1u) : origin_y2;
        } else {
            origin_y1 = two_fields ? 45u : 46u;
            origin_y2 = 46u;
        }
    } else {
        line_clocks = 857u;
        lines = two_fields ? 524u : 262u;
        hblank_end = 126u;
        hblank_start = 837u;
        vblank_end = two_fields ? 36u : 18u;
        vblank_start = two_fields ? 516u : 258u;
        vblank_in = (height >= 480u) ? 260u : 258u;
        vblank_out = 21u;
        hsync_w = 63u;
        vsync_w = two_fields ? 6u : 3u;
        broad_w = two_fields ? 364u : 793u;
        eq_w = two_fields ? 31u : 15u;
        origin_x = 164u;
        origin_y1 = two_fields ? 18u : 17u;
        origin_y2 = 18u;
    }

    uint32_t sync_ctrl = ((two_fields ? 1u : 0u) << 4) |
                         (((!is_vga && !is_pal) ? 1u : 0u) << 6) |
                         ((is_pal ? 1u : 0u) << 7) | (1u << 8);
    uint32_t hblank = (hblank_start & 0x7ffu) | ((hblank_end & 0x7ffu) << 16);
    uint32_t hblank_irq = (hblank_start & 0x7ffu) << 16;
    uint32_t sync_load = (line_clocks & 0x7ffu) | ((lines & 0x7ffu) << 16);
    uint32_t vblank = (vblank_start & 0x7ffu) | ((vblank_end & 0x7ffu) << 16);
    uint32_t vblank_irq = (vblank_in & 0x7ffu) | ((vblank_out & 0x7ffu) << 16);
    uint32_t sync_width = (hsync_w & 0x7fu) | ((vsync_w & 0x0fu) << 8) |
                          ((broad_w & 0x3ffu) << 12) | ((eq_w & 0x7fu) << 22);
    uint32_t repeat_px = (width == 320u) ? 1u : 0u;
    uint32_t line_double = (is_vga && height == 240u) ? FB_READ_LINE_DOUBLE : 0u;
    uint32_t pixel_delay = (g_hw.core_rev == 5u) ? 31u : 22u;
    g_hw.video_ctrl =
        ((field_src & 0x0fu) << 4) | (repeat_px << 8) | (pixel_delay << 16);

    uint32_t read_lines =
        (!is_vga && height >= 480u) ? (height / 2u) : height;
    bool alternate_rows = !is_vga && height >= 480u && !flicker_free;
    uint32_t modulus = alternate_rows ? (width * bpp_bits / 32u) + 1u : 1u;
    read_lines -= 1u;

    uint32_t vscale = SCALER_UNITY;
    uint32_t hscale = cfg->anti_alias ? 1u : 0u;
    if (cfg->anti_alias) {
        read_lines -= 1u;
        if (flicker_free)
            vscale = (is_pal && cfg->pal_ext) ? pal_vscale_double[ratio] : 0x800u;
        else
            vscale = (is_pal && cfg->pal_ext) ? pal_vscale[ratio] : 0x401u;
    } else if (flicker_free) {
        read_lines -= 1u;
        vscale = (is_pal && cfg->pal_ext) ? pal_vscale_double[ratio] : 0x800u;
    } else if (!is_vga && height >= 480u) {
        read_lines -= 1u;
        vscale = (is_pal && cfg->pal_ext) ? pal_vscale[ratio] : 0x401u;
    } else if (is_pal && cfg->pal_ext) {
        read_lines -= 1u;
        vscale = pal_vscale[ratio];
    }

    uint32_t line_longs = (width * bpp_bits / 32u) - 1u;
    uint32_t clip_h = flicker_free ? (height / 2u) : height;
    g_hw.field_offset[0] = 0u;
    g_hw.field_offset[1] = alternate_rows ? width * (bpp_bits / 8u) : 0u;
    g_hw.fb_clip_x = ((width - 1u) & 0x7ffu) << 16;
    g_hw.fb_clip_y = ((clip_h - 1u) & 0x7ffu) << 16;
    g_hw.fb_read_size = (line_longs & 0x3ffu) | ((read_lines & 0x3ffu) << 10) |
                        ((modulus & 0x3ffu) << 20);
    g_hw.y_coeff = 64u | (128u << 8);
    g_hw.scaler_ctrl = (vscale & 0xffffu) | (hscale << 16) |
                       (flicker_free ? SCALER_INTERLACE : 0u);
    g_hw.fb_write_stride = (width * bpp_bits / 64u) & 0x1ffu;
    g_hw.fb_write_ctrl =
        (write_fmt & 7u) | (((cfg->dither && bpp_bits == 16u) ? 1u : 0u) << 3);
    g_hw.fb_read_ctrl = FB_READ_ENABLE | line_double |
                        ((read_depth & 3u) << 2) |
                        (is_vga ? FB_READ_FULL_CLOCK : 0u);

    g_hw.tiles_x = (width / 32u) * width_scale;
    g_hw.tiles_y = (src_height + 31u) / 32u;
    if (g_hw.tiles_y > TA_MAX_TILE_ROWS)
        g_hw.tiles_y = TA_MAX_TILE_ROWS;

    // Chip 0 (0x000000) holds TA1 + FB0; Chip 1 (0x400000) holds TA0 + FB1.
    // CORE renders TA[k] into FB[k^1] on one chip while TA and video use the other.
    uint32_t fb_bytes = align_up(width * height * (bpp_bits / 8u), 32u);
    uint32_t ta_bytes = (VRAM_CHIP_BUDGET_32 - fb_bytes) & ~127u;
    g_hw.fb_bytes = fb_bytes;
    g_hw.fb_count = 2u;
    g_hw.ta_bank[1].start = 0x000000u;
    g_hw.ta_bank[1].size = ta_bytes;
    g_hw.fb_start[0] = ta_bytes;

    g_hw.ta_bank[0].start = VRAM_CHIP1_32;
    g_hw.ta_bank[0].size = ta_bytes;
    g_hw.fb_start[1] = VRAM_CHIP1_32 + ta_bytes;

    g_hw.ta_dirty = false;

    uint32_t tiles = g_hw.tiles_x * g_hw.tiles_y;
    uint32_t opb_area = 5u * 16u * 4u * tiles;
    uint32_t entries_per_tile =
        (g_hw.capabilities & CAP_TWO_ENTRIES) ? 2u : 1u;
    uint32_t region_bytes =
        tiles * sizeof(RegionEntry) * entries_per_tile +
        ((g_hw.capabilities & CAP_DUMMY_REGION) ? sizeof(RegionEntry) : 0u);

    for (unsigned b = 0; b < 2u; ++b) {
        TaBank *bank = &g_hw.ta_bank[b];
        uint32_t isp_bytes = (bank->size >> 2) * 3u;
        bank->region_base = (bank->start + bank->size - region_bytes) & ~31u;
        bank->ol_base = (bank->region_base - opb_area) & ~127u;
        bank->ol_limit = (bank->start + isp_bytes) & ~63u;
        if (bank->ol_limit + ISP_SPARE_BYTES >= bank->ol_base)
            bank->ol_limit = (bank->ol_base - 0x4000u) & ~63u;
        bank->next_opb_init = bank->ol_base;
        bank->isp_base = bank->start;
        bank->isp_limit = bank->ol_limit - ISP_SPARE_BYTES;
        uint32_t row_all = tile_row_mask(g_hw.tiles_x);
        for (unsigned y = 0; y < TM_MASK_ROWS; ++y) {
            bank->applied_tm_rows[y] = row_all;
            bank->pending_tm_rows[y] = row_all;
            bank->applied_presort_rows[y] = 0u;
            bank->pending_presort_rows[y] = 0u;
        }
    }

    // Clear framebuffers in VIEW_32BIT so first scanout has zero garbage.
    for (uint32_t fb = 0; fb < g_hw.fb_count; ++fb) {
        volatile uint32_t *p = vram32_ptr(g_hw.fb_start[fb]);
        uint32_t words = fb_bytes >> 2;
        for (uint32_t w = 0; w < words; ++w)
            p[w] = 0u;
    }

    hw_wait_scanline_zero();
    pvr_verify_write(PVR_VIDEO_CTRL, g_hw.video_ctrl | VIDEO_BLANK_BIT);
    pvr_verify_write(PVR_FB_READ_CTRL,
                     line_double | (is_vga ? FB_READ_FULL_CLOCK : 0u));
    pvr_verify_write(PVR_FB_READ_SIZE, 0u);
    pvr_verify_write(PVR_SYNC_CTRL, sync_ctrl);
    pvr_verify_write(PVR_SYNC_LOAD, sync_load);
    pvr_verify_write(PVR_VBLANK_IRQ, vblank_irq);
    pvr_verify_write(PVR_HBLANK, hblank);
    pvr_verify_write(PVR_VBLANK, vblank);
    pvr_verify_write(PVR_SYNC_WIDTH, sync_width);
    g_hw.video_start_x = origin_x;
    g_hw.video_start_y = origin_y1 | (origin_y2 << 16);
    pvr_verify_write(PVR_VIDEO_START_X, g_hw.video_start_x);
    pvr_verify_write(PVR_VIDEO_START_Y, g_hw.video_start_y);
    pvr_verify_write(PVR_HBLANK_IRQ, hblank_irq);

    pvr_write(PVR_FB_CLIP_X, g_hw.fb_clip_x);
    pvr_write(PVR_FB_CLIP_Y, g_hw.fb_clip_y);
    pvr_write(PVR_FB_READ_SIZE, g_hw.fb_read_size);
    pvr_write(PVR_FB_WRITE_STRIDE, g_hw.fb_write_stride);
    pvr_write(PVR_Y_COEFF, g_hw.y_coeff);
    pvr_write(PVR_SCALER_CTRL, g_hw.scaler_ctrl);
    pvr_write(PVR_FB_WRITE_CTRL, g_hw.fb_write_ctrl);

    g_hw.display_fb = 0u;
    g_hw.next_fb_hint = 1u;
    g_hw.render_fb = -1;
    pvr_write(PVR_FB_READ_START1, g_hw.fb_start[0] + g_hw.field_offset[0]);
    pvr_write(PVR_FB_READ_START2, g_hw.fb_start[0] + g_hw.field_offset[1]);

    g_hw.display_dirty = 1u;
#ifndef __sh__
    mock_pvr[PVR_SYNC_STATUS >> 2] = 0u;
#endif

    write_region_array(0u);
    write_region_array(1u);

    g_hw.ta_bank_state[0] = TA_BANK_FILLING;
    g_hw.ta_bank_state[1] = TA_BANK_FREE;
    g_hw.active_ta_bank = 0u;
    g_hw.inflight_ta_bank = -1;
    g_hw.render_ta_bank = -1;
    g_hw.stats.active_ta_bank = 0u;
    g_hw.stats.display_fb = 0u;
    g_hw.stats.ready_count = 0u;
    arm_ta_bank(0u);
}

// Opaque black. configure_video_and_fbs fills in the width and height.
static const BgPlane default_bg = {
    .isp = ((uint32_t)SHINE_ISP_DEPTH_GT << SHINE_ISP_DEPTH_SHIFT) |
           SHINE_ISP_GOURAUD,
    .tsp = 0x20800000u, // source ONE, destination ZERO, no fog
    .top_left = {.z = BG_DEPTH, .argb = 0xff000000u},
    .top_right = {.z = BG_DEPTH, .argb = 0xff000000u},
    .bottom_left = {.z = BG_DEPTH, .argb = 0xff000000u},
};

bool shine_hw_init(const ShineHwConfig *cfg)
{
    if (g_hw.in_callback || g_hw.shutting_down)
        return false;
    uint32_t span_sort = 0x101u;
    uint32_t caps = detect_capabilities(&span_sort);
    if (!compute_effective_mode(cfg, caps, NULL, NULL))
        return false;

    if (g_hw.initialized)
        shine_hw_shutdown();
    // A previous owner or a failed stop may have left channel 2 busy.
    // Stop it before programming the other registers.
    if (!hw_dma2_stop()) {
        g_hw.dma_owner = DMA2_STUCK;
        return false;
    }

    if (cfg->enable_ocram)
        hw_enable_ocram();

    uint32_t sr = hw_irq_save();
    Callbacks callbacks = g_hw.callbacks;
    __builtin_memset(&g_hw, 0, sizeof(g_hw));
    g_hw.callbacks = callbacks;
    g_hw.cfg = *cfg;
    g_hw.irq_remove = cfg->host.shared_irq ? NULL : cfg->host.remove_irq;
    g_hw.irq_ctx = cfg->host.ctx;
    g_hw.clock_read_ticks = cfg->host.read_ticks;
    g_hw.clock_ctx = cfg->host.ctx;
    g_hw.capabilities = caps;
    g_hw.vsync_interval = (cfg->vsync_count >= 2u) ? cfg->vsync_count : 1u;
    g_hw.inflight_ta_bank = -1;
    g_hw.render_ta_bank = -1;
    g_hw.render_fb = -1;
    g_hw.bg = default_bg;

    // Sync to scanline 0 before switching AICA video mode.
    // Then blank CLX2 scanout and wait for VBlank before resetting TA/CORE.
    hw_wait_scanline_zero();
    if (!hw_set_aica_cable(cfg->cable)) {
        hw_irq_restore(sr);
        return false;
    }
    pvr_write(PVR_VIDEO_CTRL, pvr_read(PVR_VIDEO_CTRL) | VIDEO_BLANK_BIT);
    hw_wait_vblank_in();

    // Sample CLX2 chip ID/revision before resetting TA & CORE.
    uint8_t core_rev = 6u;
#ifdef __sh__
    uint32_t chip_id = pvr_read(PVR_CHIP_ID);
    uint32_t chip_rev = pvr_read(PVR_CHIP_REVISION);
    if (chip_id != CORE6_CHIP_ID || chip_rev < CORE6_CHIP_REVISION)
        core_rev = 5u;
#endif
    g_hw.core_rev = core_rev;

    pvr_write(PVR_SOFT_RESET, RESET_TA | RESET_RENDERER);
    pvr_write(PVR_CHIP_ID, 0u);
    pvr_write(PVR_SOFT_RESET, 0u);

    pvr_write(PVR_SDRAM_CONFIG,
              (core_rev == 6u) ? 0x15d1c951u : 0x0dd18957u);
    pvr_write(PVR_SDRAM_REFRESH, 0x20u);
    pvr_write(PVR_SOFT_RESET, 0u);
    pvr_write(PVR_TEX_CTRL, 0u);
    pvr_write(PVR_FB_BURST_CTRL,
              (core_rev == 6u) ? 0x00093f39u : 0x00092039u);
    if (core_rev == 6u)
        pvr_write(PVR_FEED_CONFIG, 0x00800408u);
    pvr_write(PVR_SHADOW_SCALE, 0u);
    pvr_write(PVR_CULL_VALUE, float_bits(0.01f));
    pvr_write(PVR_PT_ALPHA_REF, 0x80u);
    pvr_write(PVR_PALETTE_FMT, SHINE_HW_PAL_ARGB1555);
    pvr_write(PVR_PERP_VALUE, 0u);
    pvr_write(PVR_SPAN_SORT, span_sort);
    pvr_write(PVR_FOG_DENSITY, 0xff07u);
    pvr_write(PVR_FOG_TABLE_COLOR, 0x007f7f7fu);
    pvr_write(PVR_FOG_VERTEX_COLOR, 0x007f7f7fu);
    pvr_write(PVR_FOG_CLAMP_MIN, 0x00000000u);
    pvr_write(PVR_FOG_CLAMP_MAX, 0xffffffffu);
    pvr_write(PVR_HALF_OFFSET, 7u);
    pvr_write(PVR_BG_DEPTH, float_bits(BG_DEPTH) & ~15u);
    pvr_write(PVR_BG_TAG, 0x01203000u);
    pvr_write(PVR_SHADOW_SCALE, 1u);
    pvr_write(PVR_PARAM_CONFIG,
              (core_rev == 6u) ? 0x0027df77u : 0x0007df77u);
    shine_hw_set_fog_table(NULL);

    hw_dma2_init();
    shine_hw_vram_reset();
    configure_video_and_fbs(cfg);
    if (!cfg->host.shared_irq)
        hw_install_level6_isr();

    g_hw.initialized = true;
    hw_irq_restore(sr);
    return true;
}

// Test the states in the order a scene passes through them. An interrupt between
// two reads then can't hide the scene.
static bool scene_unfinished(void)
{
    return g_hw.stats.ta_busy || g_hw.ta_bank_state[0] == TA_BANK_READY ||
           g_hw.ta_bank_state[1] == TA_BANK_READY || g_hw.stats.core_busy;
}

bool shine_hw_reconfigure(const ShineHwConfig *cfg)
{
    if (!cfg || g_hw.in_callback || g_hw.shutting_down)
        return false;
    if (!g_hw.initialized)
        return shine_hw_init(cfg);
    if (!compute_effective_mode(cfg, g_hw.capabilities, NULL, NULL))
        return false;
    if (shine_hw_scene_open() || g_hw.texture_render || shine_hw_dma_faulted())
        return false;

    // Drain any in-flight TA / CORE / Ch2 DMA work before altering scanout.
    HwWait wait = hw_wait_begin(60u);
    while ((g_hw.dma_owner != DMA2_FREE || scene_unfinished()) &&
           !hw_wait_expired(&wait))
        hw_invoke_wait_cb();

    uint32_t sr = hw_irq_save();
    if (scene_unfinished() || !dma2_available() || shine_hw_scene_open() ||
        g_hw.texture_render) {
        hw_irq_restore(sr);
        return false;
    }
    hw_wait_scanline_zero();
    if (!hw_set_aica_cable(cfg->cable)) {
        hw_irq_restore(sr);
        return false;
    }
    pvr_write(PVR_FB_READ_CTRL, g_hw.fb_read_ctrl & ~FB_READ_ENABLE);
    pvr_write(PVR_VIDEO_CTRL, g_hw.video_ctrl | VIDEO_BLANK_BIT);
    hw_wait_vblank_in();
    pvr_write(PVR_SOFT_RESET, RESET_TA | RESET_RENDERER);
    pvr_write(PVR_SOFT_RESET, 0u);

    ShineHwHost saved_host = g_hw.cfg.host;
    g_hw.cfg = *cfg;
    // Keep the installed Level-6 IRQ binding separate from clock updates.
    g_hw.cfg.host.shared_irq = saved_host.shared_irq;
    g_hw.cfg.host.install_irq = saved_host.install_irq;
    g_hw.cfg.host.remove_irq = saved_host.remove_irq;
    if (cfg->host.read_ticks) {
        g_hw.clock_read_ticks = cfg->host.read_ticks;
        g_hw.clock_ctx = cfg->host.ctx;
    }
    g_hw.cfg.host.read_ticks = g_hw.clock_read_ticks;
    g_hw.cfg.host.ctx = g_hw.clock_ctx;

    g_hw.vsync_interval = (cfg->vsync_count >= 2u) ? cfg->vsync_count : 1u;
    g_hw.stats.ta_busy = 0u;
    g_hw.stats.core_busy = 0u;
    g_hw.stats.flip_pending = 0u;
    g_hw.stats.lists_sent = 0u;
    g_hw.stats.lists_done = 0u;
    g_hw.dma_head = 0u;
    g_hw.dma_tail = 0u;
    g_hw.scene_open = false;
    g_hw.scene_submitted = false;
    g_hw.display_frame_queued = false;
    g_hw.texture_render = false;
    reset_list_cursors();

    configure_video_and_fbs(cfg);
    sb_write(SB_ISTNRM, IRQ_LEVEL6_NORMAL);
    sb_write(SB_ISTERR, IRQ_LEVEL6_ERROR);
    g_hw.last_flip_vblank = g_hw.flip_vblank_count;
    hw_irq_restore(sr);
    return true;
}

bool shine_hw_dma_faulted(void)
{
    return g_hw.dma_owner == DMA2_STUCK;
}

void shine_hw_shutdown(void)
{
    if (g_hw.shutting_down || g_hw.in_callback)
        return;
    uint32_t sr = hw_irq_save();
    g_hw.callbacks = (Callbacks){0};
    if (!g_hw.initialized) {
        // A stop can fail during initialization or shutdown. Retry it here.
        if (shine_hw_dma_faulted() && hw_dma2_stop())
            g_hw.dma_owner = DMA2_FREE;
        hw_irq_restore(sr);
        return;
    }
    g_hw.shutting_down = true;
    g_hw.initialized = false;

    bool shared_irq = g_hw.cfg.host.shared_irq;
    if (!shared_irq) {
        sb_write(SB_IML6NRM, 0u);
        sb_write(SB_IML6EXT, 0u);
        sb_write(SB_IML6ERR, 0u);
    }
    bool dma_quiet = hw_dma2_stop();
    pvr_write(PVR_FB_READ_CTRL, 0u);
    pvr_write(PVR_VIDEO_CTRL, g_hw.video_ctrl | VIDEO_BLANK_BIT);
    pvr_write(PVR_SOFT_RESET, RESET_TA | RESET_RENDERER);
    pvr_write(PVR_SOFT_RESET, 0u);
    sb_write(SB_ISTNRM, IRQ_LEVEL6_NORMAL);
    sb_write(SB_ISTERR, IRQ_LEVEL6_ERROR);

    void (*remove_fn)(void *) = g_hw.irq_remove;
    void *remove_ctx = g_hw.irq_ctx;
    g_hw.irq_remove = NULL;
    g_hw.irq_ctx = NULL;
    g_hw.clock_read_ticks = NULL;
    g_hw.clock_ctx = NULL;
    __builtin_memset(&g_hw.cfg.host, 0, sizeof(g_hw.cfg.host));

    for (unsigned i = 0; i < SHINE_HW_LIST_COUNT; ++i) {
        g_hw.list_base[i] = NULL;
        g_hw.list_cur[i] = NULL;
        g_hw.list_cap[i] = 0u;
        g_hw.list_closed_bytes[i] = 0u;
    }
    g_hw.stats.ta_busy = 0u;
    g_hw.stats.core_busy = 0u;
    g_hw.stats.flip_pending = 0u;
    g_hw.stats.lists_sent = 0u;
    g_hw.stats.lists_done = 0u;
    g_hw.dma_head = 0u;
    g_hw.dma_tail = 0u;
    g_hw.dma_head_started = false;
    g_hw.dma_owner = dma_quiet ? DMA2_FREE : DMA2_STUCK;
    g_hw.ta_sealed = false;
    g_hw.scene_open = false;
    g_hw.scene_submitted = false;
    g_hw.display_frame_queued = false;
    g_hw.texture_render = false;

    if (remove_fn)
        remove_fn(remove_ctx);
    if (!shared_irq) {
        sb_write(SB_IML6NRM, g_hw.saved_iml6nrm);
        sb_write(SB_IML6EXT, g_hw.saved_iml6ext);
        sb_write(SB_IML6ERR, g_hw.saved_iml6err);
    }
    g_hw.shutting_down = false;
    hw_irq_restore(sr);
}

bool shine_hw_set_list_buffers(void *storage, size_t bytes,
                               const uint32_t list_bytes[SHINE_HW_LIST_COUNT])
{
    if (!g_hw.initialized || g_hw.in_callback || g_hw.shutting_down ||
        !storage || !list_bytes || ((uintptr_t)storage & 31u))
        return false;
    if (shine_hw_scene_open() || g_hw.opaque_closed || submission_owns_buffers())
        return false;

    uint32_t caps[SHINE_HW_LIST_COUNT] = {0u};
    size_t rem = bytes;
    for (unsigned i = 1u; i < SHINE_HW_LIST_COUNT; ++i) {
        uint32_t req = list_bytes[i];
        if (!req)
            continue;
        if (req > UINT32_MAX - 63u)
            return false;
        uint32_t cap = align_up(req, 32u);
        size_t slot = (size_t)cap + 32u;
        if (slot > rem)
            return false;
        caps[i] = cap;
        rem -= slot;
    }
#ifdef __sh__
    uintptr_t saddr = (uintptr_t)storage;
    uint32_t seg = (uint32_t)(saddr & 0xe0000000u);
    if ((seg != 0x00000000u && seg != 0x80000000u && seg != 0xa0000000u) ||
        (saddr & 0x1e000000u) != 0x0c000000u)
        return false;
    size_t total_used = bytes - rem;
    if (total_used > 0x02000000u - (saddr & 0x01ffffffu))
        return false;
    // Discard any dirty P1 lines aliasing a P2 buffer so later cache
    // evictions cannot overwrite TA packets or EOL blocks.
    if (seg == 0xa0000000u && total_used > 0u)
        hw_cache_inv_range(storage, total_used);
#endif

    uint8_t *cur = (uint8_t *)storage;
    // Direct TA target for opaque polygons (0x10000000 -> QACR = 0x10).
#ifdef __sh__
    g_hw.list_base[SHINE_HW_LIST_OPAQUE_POLY] = (uint32_t *)TA_POLYGON_INPUT;
#else
    g_hw.list_base[SHINE_HW_LIST_OPAQUE_POLY] = mock_op_sink;
#endif
    g_hw.list_cap[SHINE_HW_LIST_OPAQUE_POLY] = 0u;

    for (unsigned i = 1u; i < SHINE_HW_LIST_COUNT; ++i) {
        if (caps[i]) {
            g_hw.list_base[i] = (uint32_t *)cur;
            g_hw.list_cap[i] = caps[i];
            cur += (size_t)caps[i] + 32u; // Reserve 32B trailing slot for EOL word.
        } else {
            g_hw.list_base[i] = NULL;
            g_hw.list_cap[i] = 0u;
        }
    }
    reset_list_cursors();
    return true;
}

void shine_hw_begin_scene(void)
{
    if (!g_hw.initialized || submission_owns_buffers())
        return;
    if (!g_hw.scene_open) {
        reset_list_cursors();
        g_hw.scene_open = true;
    }
}

bool shine_hw_scene_open(void)
{
    return g_hw.initialized && !g_hw.scene_submitted &&
           (g_hw.scene_open || g_hw.opaque_written || g_hw.opaque_closed ||
            g_hw.list_used_mask != 0u || g_hw.tm_span_count != 0u);
}

uint32_t *shine_hw_list_cursor(ShineHwList list)
{
    if (g_hw.direct_frame)
        return NULL;
    if (list == SHINE_HW_LIST_OPAQUE_POLY)
        return shine_hw_direct_opaque() ? g_hw.list_cur[list] : NULL;
    if (!g_hw.initialized || (unsigned)list >= SHINE_HW_LIST_COUNT ||
        submission_owns_buffers())
        return NULL;
    return g_hw.list_cur[list];
}

uint32_t shine_hw_list_room(ShineHwList list, const void *cursor)
{
    if (g_hw.direct_frame)
        return 0u;
    if (list == SHINE_HW_LIST_OPAQUE_POLY) {
        if (!shine_hw_direct_opaque())
            return 0u;
#ifdef __sh__
        return UINT32_MAX;
#else
        if (!cursor)
            return (uint32_t)sizeof(mock_op_sink);
        uintptr_t base_addr = (uintptr_t)mock_op_sink;
        uintptr_t cur_addr = (uintptr_t)cursor;
        if (cur_addr < base_addr || cur_addr > base_addr + sizeof(mock_op_sink))
            return 0u;
        return (uint32_t)(base_addr + sizeof(mock_op_sink) - cur_addr);
#endif
    }
    if (!g_hw.initialized || (unsigned)list >= SHINE_HW_LIST_COUNT ||
        submission_owns_buffers())
        return 0u;
    if (list == SHINE_HW_LIST_TRANS_MOD && g_hw.tm_span_count > 0u)
        return 0u;
    if (!g_hw.list_base[list] || !cursor)
        return 0u;
    uintptr_t base_addr = (uintptr_t)g_hw.list_base[list];
    uintptr_t cur_addr = (uintptr_t)cursor;
    if (cur_addr < base_addr)
        return 0u;
    uintptr_t used = cur_addr - base_addr;
    return (used <= g_hw.list_cap[list])
               ? (uint32_t)(g_hw.list_cap[list] - used)
               : 0u;
}

void shine_hw_list_commit(ShineHwList list, uint32_t *cursor)
{
    if (!g_hw.initialized || g_hw.direct_frame ||
        (unsigned)list >= SHINE_HW_LIST_COUNT ||
        !cursor || submission_owns_buffers())
        return;
    if (list == SHINE_HW_LIST_OPAQUE_POLY) {
        if (g_hw.opaque_closed)
            return;
#ifndef __sh__
        uintptr_t base_addr = (uintptr_t)mock_op_sink;
        uintptr_t cur_addr = (uintptr_t)cursor;
        if (cur_addr < base_addr ||
            cur_addr > base_addr + sizeof(mock_op_sink) ||
            ((cur_addr - base_addr) & 31u)) {
            if (!g_hw.scene_open)
                g_hw.scene_open = true;
            shine_hw_reject_scene();
            return;
        }
        if (cur_addr == base_addr + sizeof(mock_op_sink))
            cursor = mock_op_sink;
#endif
        if (!g_hw.scene_open)
            g_hw.scene_open = true;
        g_hw.list_cur[SHINE_HW_LIST_OPAQUE_POLY] = cursor;
        g_hw.opaque_written = true;
        g_hw.list_used_mask |= (uint8_t)(1u << list);
        return;
    }
    if (!g_hw.list_base[list])
        return;
    uintptr_t base_addr = (uintptr_t)g_hw.list_base[list];
    uintptr_t cur_addr = (uintptr_t)cursor;
    if (cur_addr < base_addr)
        return;
    uintptr_t used = cur_addr - base_addr;
    if (list == SHINE_HW_LIST_TRANS_MOD && g_hw.tm_span_count > 0u) {
        if (used > 0u) {
            if (!g_hw.scene_open)
                g_hw.scene_open = true;
            shine_hw_reject_scene();
        }
        return;
    }
    if ((used & 31u) || used > g_hw.list_cap[list]) {
        if (!g_hw.scene_open)
            g_hw.scene_open = true;
        shine_hw_reject_scene();
        return;
    }
    g_hw.list_cur[list] = cursor;
    if (used > 0u) {
        if (!g_hw.scene_open)
            g_hw.scene_open = true;
        g_hw.list_used_mask |= (uint8_t)(1u << list);
    }
}

bool shine_hw_direct_opaque(void)
{
    return g_hw.initialized && !g_hw.direct_frame && !g_hw.opaque_closed &&
           !submission_owns_buffers() && hw_dma2_idle();
}

void shine_hw_mark_opaque_written(void)
{
    if (!g_hw.initialized || g_hw.direct_frame || g_hw.opaque_closed ||
        submission_owns_buffers())
        return;
    if (!g_hw.scene_open)
        g_hw.scene_open = true;
    g_hw.opaque_written = true;
    g_hw.list_used_mask |= (uint8_t)(1u << SHINE_HW_LIST_OPAQUE_POLY);
}

static void emit_ta_packet(const uint32_t words[8])
{
    uint32_t *cur = g_hw.list_cur[SHINE_HW_LIST_OPAQUE_POLY];
#ifdef __sh__
    uint32_t target = cur ? (uint32_t)(uintptr_t)cur : TA_POLYGON_INPUT;
    ShineSqStream stream;
    shine_sq_bind(&stream, (void *)(uintptr_t)target, true);
    stream.sq = shine_sq_emit_words(shine_sq_prepare(&stream), words);
    g_hw.list_cur[SHINE_HW_LIST_OPAQUE_POLY] = (uint32_t *)shine_sq_cursor(&stream);
#else
    (void)cur;
    hw_sq_emit32(TA_POLYGON_INPUT, words);
#endif
}

static void emit_empty_opaque_header(void)
{
    static const uint32_t empty_op[8] = {
        0x80000000u, 0x00000000u, 0x00800400u, 0x00000000u,
        0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu,
    };
    emit_ta_packet(empty_op);
}

static void emit_list_eol(void)
{
    static const uint32_t eol[8] = {0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
    emit_ta_packet(eol);
    hw_sq_retire();
}

static void close_opaque_internal(void)
{
    if (g_hw.opaque_closed)
        return;
    if (!g_hw.scene_open)
        g_hw.scene_open = true;
    if (!g_hw.opaque_written) {
        emit_empty_opaque_header();
        g_hw.opaque_written = true;
    }
    g_hw.list_used_mask |= (uint8_t)(1u << SHINE_HW_LIST_OPAQUE_POLY);
    uint32_t sr = hw_irq_save();
    g_hw.ta_sealed = false;
    if (g_hw.stats.lists_sent == 0u)
        g_hw.stats.lists_done = 0u;
    else
        g_hw.stats.lists_done &= (uint8_t)~(1u << SHINE_HW_LIST_OPAQUE_POLY);
    g_hw.stats.lists_sent |= (uint8_t)(1u << SHINE_HW_LIST_OPAQUE_POLY);
    g_hw.inflight_ta_bank = (int8_t)g_hw.active_ta_bank;
    g_hw.scene_bank = g_hw.active_ta_bank;
    g_hw.stats.ta_busy = 1u;
    g_hw.ta_start_tcnt = hw_timer_now();
    hw_irq_restore(sr);

    emit_list_eol();
    g_hw.opaque_closed = true;
}

void shine_hw_close_opaque(void)
{
    if (!shine_hw_direct_opaque())
        return;
    close_opaque_internal();
}

bool shine_hw_share_trans_mod(const void *om_start, uint32_t bytes)
{
    if (!g_hw.initialized || g_hw.direct_frame || submission_owns_buffers() ||
        !om_start || bytes < 96u || (((uintptr_t)om_start | bytes) & 31u))
        return false;

    uintptr_t om_base = (uintptr_t)g_hw.list_base[SHINE_HW_LIST_OPAQUE_MOD];
    uint32_t om_cap = g_hw.list_cap[SHINE_HW_LIST_OPAQUE_MOD];
    uintptr_t start = (uintptr_t)om_start;
    if (!om_base || start < om_base || bytes > om_cap ||
        (start - om_base) > (uintptr_t)(om_cap - bytes))
        return false;

    // Opening packet must be a modifier-volume header (PCW bits 31..29 = 4).
    const uint32_t *hdr = (const uint32_t *)om_start;
    if ((hdr[0] & 0xe0000000u) != 0x80000000u)
        return false;

    // Share only while TRANS_MOD has no unshared direct packets.
    const uint32_t *tm_base = g_hw.list_base[SHINE_HW_LIST_TRANS_MOD];
    if (!tm_base || g_hw.list_cap[SHINE_HW_LIST_TRANS_MOD] < 32u ||
        g_hw.list_cur[SHINE_HW_LIST_TRANS_MOD] != tm_base)
        return false;

    if (!g_hw.scene_open && !g_hw.scene_submitted)
        g_hw.scene_open = true;

    if (g_hw.tm_span_count > 0u) {
        SharedModSpan *last = &g_hw.tm_spans[g_hw.tm_span_count - 1u];
        if ((uintptr_t)last->start + last->bytes == start) {
            last->bytes += bytes;
            g_hw.tm_shared_bytes += bytes;
            return true;
        }
    }
    if (g_hw.tm_span_count >= TM_MAX_SPANS)
        return false;

    g_hw.tm_spans[g_hw.tm_span_count].start = (const uint32_t *)om_start;
    g_hw.tm_spans[g_hw.tm_span_count].bytes = bytes;
    g_hw.tm_span_count++;
    g_hw.tm_shared_bytes += bytes;
    g_hw.list_used_mask |= (uint8_t)(1u << SHINE_HW_LIST_TRANS_MOD);
    return true;
}

uint32_t shine_hw_shared_trans_mod_bytes(void)
{
    return g_hw.tm_shared_bytes;
}

void shine_hw_set_trans_mod_tiles(const uint32_t tile_rows[15])
{
    if (!g_hw.initialized || submission_owns_buffers())
        return;
    if (!tile_rows) {
        g_hw.scene_tm_mask_set = false;
        return;
    }
    uint32_t row_all = tile_row_mask(g_hw.tiles_x);
    uint32_t rows = g_hw.tiles_y <= TM_MASK_ROWS ? g_hw.tiles_y : TM_MASK_ROWS;
    for (unsigned y = 0; y < rows; ++y)
        g_hw.scene_tm_rows[y] = tile_rows[y] & row_all;
    for (unsigned y = rows; y < TM_MASK_ROWS; ++y)
        g_hw.scene_tm_rows[y] = 0u;
    g_hw.scene_tm_mask_set = true;
}

void shine_hw_set_presort_tiles(const uint32_t tile_rows[15])
{
    if (!g_hw.initialized || submission_owns_buffers())
        return;
    if (!tile_rows) {
        g_hw.scene_presort_set = false;
        return;
    }
    uint32_t row_all = tile_row_mask(g_hw.tiles_x);
    uint32_t rows = g_hw.tiles_y <= TM_MASK_ROWS ? g_hw.tiles_y : TM_MASK_ROWS;
    for (unsigned y = 0; y < rows; ++y)
        g_hw.scene_presort_rows[y] = tile_rows[y] & row_all;
    for (unsigned y = rows; y < TM_MASK_ROWS; ++y)
        g_hw.scene_presort_rows[y] = 0u;
    g_hw.scene_presort_set = true;
}

void shine_hw_reject_scene(void)
{
    if (!g_hw.initialized)
        return;
    g_hw.scene_rejected = true;
    g_hw.stats.list_faults++;
}

// Open and close every list each frame so CLX2 terminates all tile OPBs.
// Skipped lists keep stale pointers; empty lists send a bare header plus EOL.
#define BLANK_LIST(list)                                                       \
    {0x80000000u | ((uint32_t)(list) << 24), 0x00000000u, 0x00800400u,         \
     0x00000000u, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu,          \
     0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u}
static const uint32_t blank_lists[SHINE_HW_LIST_COUNT - 1u][16]
    __attribute__((aligned(32))) = {
        BLANK_LIST(SHINE_HW_LIST_OPAQUE_MOD),
        BLANK_LIST(SHINE_HW_LIST_TRANS_POLY),
        BLANK_LIST(SHINE_HW_LIST_TRANS_MOD),
        BLANK_LIST(SHINE_HW_LIST_PUNCH_POLY),
    };
#undef BLANK_LIST

// In frame order each list is contiguous, so all five can share the TA
// cursor. No deferred packet buffers or channel 2 transfers are needed.
static bool open_direct_list(ShineList list)
{
    static const ShineHwList lists[] = {
        [SHINE_SOLID] = SHINE_HW_LIST_OPAQUE_POLY,
        [SHINE_SHADOWS] = SHINE_HW_LIST_OPAQUE_MOD,
        [SHINE_PUNCH] = SHINE_HW_LIST_PUNCH_POLY,
        [SHINE_BLENDED] = SHINE_HW_LIST_TRANS_POLY,
        [SHINE_TRANS_SHADOWS] = SHINE_HW_LIST_TRANS_MOD,
    };
    if (!g_hw.initialized || g_hw.in_callback || g_hw.shutting_down ||
        !g_hw.scene_open || g_hw.scene_submitted || g_hw.direct_list_open ||
        !dma2_available() || (unsigned)list > SHINE_TRANS_SHADOWS)
        return false;
    if (list == SHINE_SOLID) {
        if (g_hw.opaque_closed || g_hw.list_used_mask || g_hw.direct_frame)
            return false;
        g_hw.direct_frame = true;
#ifdef __sh__
        g_hw.list_cur[0] = (uint32_t *)TA_POLYGON_INPUT;
#else
        g_hw.list_cur[0] = mock_op_sink;
#endif
    } else {
        if (!g_hw.direct_frame || !g_hw.opaque_closed ||
            (g_hw.stats.lists_sent & (1u << lists[list])))
            return false;
    }
    g_hw.direct_list_open = true;
    g_hw.direct_list = lists[list];
    direct_writer = shine_writer_ta(g_hw.list_cur[0]);
#ifndef __sh__
    direct_writer.max_packets = (size_t)(mock_op_sink + MOCK_OP_SINK_WORDS - g_hw.list_cur[0]) / 8u;
#endif
    return true;
}

static bool close_direct_list(void)
{
    if (!g_hw.direct_frame || !g_hw.direct_list_open)
        return false;
    g_hw.direct_list_open = false;
    ShineHwList list = g_hw.direct_list;
    uint32_t *end = direct_writer.dest;
    direct_writer = (ShineWriter){SHINE_WRITE_RAM, NULL, 0};
    uintptr_t start = (uintptr_t)g_hw.list_cur[0];
    uint32_t bytes = (uint32_t)((uintptr_t)end - start) & SHINE_SQ_TA_CURSOR_MASK;
#ifdef __sh__
    g_hw.list_cur[0] = end;
#else
    mock_pvr[PVR_TA_ISP_CURRENT >> 2] += bytes;
    g_hw.list_cur[0] = mock_op_sink;
#endif
    g_hw.stats.list_bytes[list] = bytes;
    if (bytes > g_hw.stats.list_max_bytes[list])
        g_hw.stats.list_max_bytes[list] = bytes;

    if (list == SHINE_HW_LIST_OPAQUE_POLY) {
        g_hw.opaque_written = bytes != 0u;
        close_opaque_internal();
        return g_hw.opaque_closed;
    }
    if (bytes) {
        uint32_t sr = hw_irq_save();
        g_hw.stats.lists_sent |= (uint8_t)(1u << list);
        hw_irq_restore(sr);
        emit_list_eol();
    }
    return true;
}

const ShineOutput *shine_hw_output(void)
{
    static const ShineOutput output = {&direct_writer, open_direct_list, close_direct_list};
    return &output;
}

static void seal_direct_frame(void)
{
    // If a direct list was left open, close it cleanly so its bytes and EOL
    // are accounted for before sealing the remaining lists.
    if (g_hw.direct_list_open)
        close_direct_list();
    if (!g_hw.opaque_closed) {
        g_hw.opaque_written = false;
        close_opaque_internal();
    }
    // Even a culled list needs a header and terminator. Completions may
    // already have arrived, but cannot start CORE until ta_sealed is set.
    for (unsigned i = 1u; i < SHINE_HW_LIST_COUNT; ++i) {
        if (!(g_hw.stats.lists_sent & (1u << i))) {
            g_hw.stats.list_bytes[i] = 0u;
            emit_ta_packet(blank_lists[i - 1u]);
            emit_list_eol();
        }
    }
    g_hw.stats.dma_time = 0u;
    g_hw.stats.dma_bytes = 0u;
    g_hw.stats.dma_jobs = 0u;
    uint32_t sr = hw_irq_save();
    g_hw.stats.lists_sent = (1u << SHINE_HW_LIST_COUNT) - 1u;
    g_hw.ta_sealed = true;
    if (ta_lists_complete_locked())
        finalize_ta_locked();
    hw_irq_restore(sr);
}

static void submit_current_lists(void)
{
    // Drain any Store-Queue bursts into P2 deferred lists before closing.
    hw_sq_retire();

    // Validate shared TM spans against the final committed OM payload before
    // any EOL writes or DMA dispatch.
    uint32_t om_committed = 0u;
    if (g_hw.list_base[SHINE_HW_LIST_OPAQUE_MOD] &&
        g_hw.list_cur[SHINE_HW_LIST_OPAQUE_MOD]) {
        uintptr_t ob = (uintptr_t)g_hw.list_base[SHINE_HW_LIST_OPAQUE_MOD];
        uintptr_t oc = (uintptr_t)g_hw.list_cur[SHINE_HW_LIST_OPAQUE_MOD];
        if (oc > ob && oc - ob <= g_hw.list_cap[SHINE_HW_LIST_OPAQUE_MOD])
            om_committed = (uint32_t)(oc - ob);
    }
    if (g_hw.tm_span_count > 0u) {
        uintptr_t ob = (uintptr_t)g_hw.list_base[SHINE_HW_LIST_OPAQUE_MOD];
        for (unsigned s = 0u; s < g_hw.tm_span_count; ++s) {
            uintptr_t sa = (uintptr_t)g_hw.tm_spans[s].start;
            uint32_t sb = g_hw.tm_spans[s].bytes;
            if (!ob || sa < ob || sb > om_committed ||
                (sa - ob) > (uintptr_t)(om_committed - sb)) {
                g_hw.scene_rejected = true;
                g_hw.stats.list_faults++;
                g_hw.tm_span_count = 0u;
                g_hw.tm_shared_bytes = 0u;
                break;
            }
        }
    }

    // A partial mask saves work during rendering but leaves the geometry
    // stream intact. Only an empty mask lets us omit the entire DMA payload.
    TaBank *cur_ta_bank = &g_hw.ta_bank[g_hw.active_ta_bank];
    bool can_patch_regions = !g_hw.cfg.anti_alias && g_hw.tiles_x > 0u &&
                             g_hw.tiles_x <= 32u && g_hw.tiles_y > 0u &&
                             g_hw.tiles_y <= TM_MASK_ROWS;
    uint32_t row_all = tile_row_mask(g_hw.tiles_x);
    uint32_t total_tiles = g_hw.tiles_x * g_hw.tiles_y;
    bool use_tm_mask =
        g_hw.scene_tm_mask_set && !g_hw.texture_render && can_patch_regions;
    uint32_t active_tm_tiles = total_tiles;
    if (use_tm_mask) {
        active_tm_tiles = 0u;
        for (unsigned y = 0; y < g_hw.tiles_y; ++y) {
            uint32_t row = g_hw.scene_tm_rows[y] & row_all;
            cur_ta_bank->pending_tm_rows[y] = row;
            active_tm_tiles += (uint32_t)__builtin_popcount(row);
        }
    } else {
        for (unsigned y = 0; y < TM_MASK_ROWS; ++y)
            cur_ta_bank->pending_tm_rows[y] = row_all;
    }
    if (g_hw.scene_presort_set && can_patch_regions) {
        for (unsigned y = 0; y < g_hw.tiles_y; ++y)
            cur_ta_bank->pending_presort_rows[y] =
                g_hw.scene_presort_rows[y] & row_all;
        for (unsigned y = g_hw.tiles_y; y < TM_MASK_ROWS; ++y)
            cur_ta_bank->pending_presort_rows[y] = 0u;
    } else {
        for (unsigned y = 0; y < TM_MASK_ROWS; ++y)
            cur_ta_bank->pending_presort_rows[y] = 0u;
    }
    bool skip_all_tm_dma = use_tm_mask && active_tm_tiles == 0u;
    g_hw.stats.skipped_tm_tiles = 0u;
    g_hw.stats.saved_tm_bytes = 0u;

    if (g_hw.direct_frame) {
        if (use_tm_mask &&
            (g_hw.stats.lists_sent & (1u << SHINE_HW_LIST_TRANS_MOD)))
            g_hw.stats.skipped_tm_tiles = total_tiles - active_tm_tiles;
        seal_direct_frame();
        return;
    }

    // Close deferred lists in memory and flush D-cache (if P1) for Ch2 DMA.
    uint8_t send_mask = (uint8_t)(1u << SHINE_HW_LIST_OPAQUE_POLY);
    for (unsigned i = 1u; i < SHINE_HW_LIST_COUNT; ++i) {
        uint8_t *base = (uint8_t *)g_hw.list_base[i];
        uint8_t *cur = (uint8_t *)g_hw.list_cur[i];
        if (!base || !cur || cur <= base) {
            if (i == SHINE_HW_LIST_TRANS_MOD && base &&
                g_hw.tm_span_count > 0u && !g_hw.scene_rejected) {
                if (use_tm_mask)
                    g_hw.stats.skipped_tm_tiles =
                        total_tiles - active_tm_tiles;
                if (skip_all_tm_dma) {
                    g_hw.stats.saved_tm_bytes = g_hw.tm_shared_bytes;
                    g_hw.list_closed_bytes[i] = 0u;
                    g_hw.stats.list_bytes[i] = 0u;
                    continue;
                }
                // Build 32B opening TRANS_MOD (0x83...) header + 32B EOL in
                // TM's staging base; Ch2 DMA reads the body straight out of OM.
                uint32_t *hdr_eol = (uint32_t *)base;
                const uint32_t *src0 = g_hw.tm_spans[0].start;
                hdr_eol[0] = (src0[0] & ~0x07000000u) |
                             ((uint32_t)SHINE_HW_LIST_TRANS_MOD << 24);
                for (unsigned w = 1u; w < 8u; ++w)
                    hdr_eol[w] = src0[w];
                for (unsigned w = 8u; w < 16u; ++w)
                    hdr_eol[w] = 0u;
                if (((uintptr_t)base & 0xe0000000u) != 0xa0000000u)
                    hw_cache_wb_range(base, 64u);

                g_hw.list_closed_bytes[i] = 0u;
                g_hw.stats.list_bytes[i] = g_hw.tm_shared_bytes;
                if (g_hw.tm_shared_bytes > g_hw.stats.list_max_bytes[i])
                    g_hw.stats.list_max_bytes[i] = g_hw.tm_shared_bytes;
                send_mask |= (uint8_t)(1u << i);
                continue;
            }
            g_hw.list_closed_bytes[i] = 0u;
            g_hw.stats.list_bytes[i] = 0u;
            continue;
        }
        uintptr_t raw_bytes = (uintptr_t)(cur - base);
        if ((raw_bytes & 31u) || raw_bytes > g_hw.list_cap[i]) {
            g_hw.scene_rejected = true;
            g_hw.stats.list_faults++;
            g_hw.list_closed_bytes[i] = 0u;
            g_hw.stats.list_bytes[i] = 0u;
            continue;
        }
        uint32_t bytes = (uint32_t)raw_bytes;
        if (i == SHINE_HW_LIST_TRANS_MOD) {
            if (use_tm_mask)
                g_hw.stats.skipped_tm_tiles =
                    total_tiles - active_tm_tiles;
            if (skip_all_tm_dma) {
                g_hw.stats.saved_tm_bytes = bytes;
                g_hw.list_closed_bytes[i] = 0u;
                g_hw.stats.list_bytes[i] = 0u;
                continue;
            }
        }
        // Ensure the opening Polygon/Modifier/Sprite header carries list `i`
        // in PCW[26:24] (e.g. shine_emit_shadow emits 0x81000000 into TM).
        uint32_t *first_pkt = (uint32_t *)base;
        uint32_t ptype = first_pkt[0] & 0xe0000000u;
        if (ptype == 0x80000000u || ptype == 0xa0000000u)
            first_pkt[0] = (first_pkt[0] & ~0x07000000u) | ((uint32_t)i << 24);

        // Append 32-byte End-Of-List control block (0x00000000).
        uint32_t *eol = (uint32_t *)(base + bytes);
        for (unsigned w = 0; w < 8u; ++w)
            eol[w] = 0u;
        if (((uintptr_t)base & 0xe0000000u) != 0xa0000000u)
            hw_cache_wb_range(base, bytes + 32u);

        g_hw.list_closed_bytes[i] = bytes + 32u;
        g_hw.stats.list_bytes[i] = bytes;
        if (bytes > g_hw.stats.list_max_bytes[i])
            g_hw.stats.list_max_bytes[i] = bytes;
        send_mask |= (uint8_t)(1u << i);
    }

    uint32_t isp_cur = pvr_read(PVR_TA_ISP_CURRENT);
    uint32_t isp_base = g_hw.ta_bank[g_hw.active_ta_bank].isp_base;
    uint32_t op_isp_bytes = (isp_cur >= isp_base) ? (isp_cur - isp_base) : 0u;
    g_hw.stats.list_bytes[SHINE_HW_LIST_OPAQUE_POLY] = op_isp_bytes;
    if (op_isp_bytes > g_hw.stats.list_max_bytes[SHINE_HW_LIST_OPAQUE_POLY])
        g_hw.stats.list_max_bytes[SHINE_HW_LIST_OPAQUE_POLY] = op_isp_bytes;

    // Ensure OP has at least an empty polygon header before EOL.
    if (!g_hw.opaque_closed && !g_hw.opaque_written) {
        emit_empty_opaque_header();
        g_hw.opaque_written = true;
    }

    uint32_t sr = hw_irq_save();
    if (!g_hw.opaque_closed) {
        g_hw.stats.lists_done = 0u;
        g_hw.ta_start_tcnt = hw_timer_now();
    }
    g_hw.stats.lists_sent = (uint8_t)((1u << SHINE_HW_LIST_COUNT) - 1u);
    g_hw.inflight_ta_bank = (int8_t)g_hw.active_ta_bank;
    g_hw.scene_bank = g_hw.active_ta_bank;
    g_hw.stats.ta_busy = 1u;
    hw_irq_restore(sr);

    if (!g_hw.opaque_closed) {
        emit_list_eol();
        g_hw.opaque_closed = true;
    }

    sr = hw_irq_save();
    g_hw.stats.dma_time = 0u;
    g_hw.stats.dma_bytes = 0u;
    g_hw.stats.dma_jobs = 0u;
    for (unsigned i = 1u; i < SHINE_HW_LIST_COUNT; ++i) {
        if (g_hw.list_closed_bytes[i]) {
            dma_enqueue_locked(g_hw.list_base[i], TA_POLYGON_INPUT,
                               g_hw.list_closed_bytes[i]);
        } else if (i == SHINE_HW_LIST_TRANS_MOD && g_hw.tm_span_count > 0u &&
                   (send_mask & (1u << SHINE_HW_LIST_TRANS_MOD))) {
            const uint32_t *tm_base = g_hw.list_base[SHINE_HW_LIST_TRANS_MOD];
            dma_enqueue_locked(tm_base, TA_POLYGON_INPUT, 32u);
            // When the final shared span reaches the committed OM tail,
            // its next packet is already the flushed EOL. Include it in
            // the same Ch2 transfer. Never cross an opaque-only gap.
            bool shared_eol = false;
            for (unsigned s = 0u; s < g_hw.tm_span_count; ++s) {
                const SharedModSpan *span = &g_hw.tm_spans[s];
                uint32_t skip = s == 0u ? 32u : 0u;
                shared_eol = s + 1u == g_hw.tm_span_count &&
                    span->start + span->bytes / 4u == g_hw.list_cur[SHINE_HW_LIST_OPAQUE_MOD] &&
                    g_hw.list_closed_bytes[SHINE_HW_LIST_OPAQUE_MOD] == om_committed + 32u;
                dma_enqueue_locked(span->start + skip / 4u, TA_POLYGON_INPUT,
                                   span->bytes - skip + (shared_eol ? 32u : 0u));
            }
            if (!shared_eol)
                dma_enqueue_locked(tm_base + 8u, TA_POLYGON_INPUT, 32u);
        } else {
            // Send each empty list as its own 64-byte header + EOL Ch2 job.
            hw_cache_wb_range(blank_lists[i - 1u], 64u);
            dma_enqueue_locked(blank_lists[i - 1u], TA_POLYGON_INPUT, 64u);
        }
    }
    g_hw.ta_sealed = true;
    if (ta_lists_complete_locked())
        finalize_ta_locked();
    hw_irq_restore(sr);
}

void shine_hw_end_scene(void)
{
    if (!g_hw.initialized || g_hw.in_callback || g_hw.shutting_down ||
        shine_hw_dma_faulted())
        return;
    // Direct frames and the opaque terminator go straight to the TA. Only
    // buffered deferred lists in RAM can wait for channel 2.
    if (g_hw.scene_submitted ||
        ((g_hw.direct_frame || !g_hw.opaque_closed) && !dma2_available()))
        return;
    submit_current_lists();
    g_hw.scene_open = false;
    g_hw.scene_submitted = true;
    g_hw.display_frame_queued = true;
}

// Wait for the ISR to switch TA behind cur_bank's render start.
// Returns false if cur_bank was discarded or held for chip re-phasing.
static bool wait_for_ta_switch(uint8_t cur_bank)
{
    HwWait wait = hw_wait_begin(60u);
    for (;;) {
        uint32_t sr = hw_irq_save();
        bool moved = g_hw.active_ta_bank != cur_bank;
        if (moved) {
            g_hw.stats.lists_sent = 0u;
            g_hw.stats.lists_done = 0u;
        }
        bool done = moved || g_hw.ta_bank_state[cur_bank] == TA_BANK_FREE;
        if (!done && hw_wait_expired(&wait)) {
            // The scene never started. Stop whatever holds CORE and try once
            // more; failing that, release the scene.
            g_hw.stats.render_timeouts++;
            if (g_hw.stats.core_busy)
                abort_core_locked();
            g_hw.stats.ready_count = 0u;
            try_start_core_locked();
            if (g_hw.ta_bank_state[cur_bank] == TA_BANK_READY)
                g_hw.ta_bank_state[cur_bank] = TA_BANK_FREE;
            wait = hw_wait_begin(60u);
            hw_irq_restore(sr);
            continue;
        }
        hw_irq_restore(sr);
        if (done)
            return moved;
#ifndef __sh__
        if (mock_auto_progress) {
            uint32_t irqs = IRQ_VBLANK_IN;
            if (g_hw.stats.core_busy)
                irqs |= IRQ_RENDER_END_TSP;
            shine_hw_host_fire_irq(irqs, 0u);
            continue;
        }
#endif
        hw_invoke_wait_cb();
    }
}

static void wait_for_core_before_ta_reset(void)
{
    // Defer a pending TA reset until CORE releases the previous picture.
    HwWait wait = hw_wait_begin(60u);
    while (g_hw.ta_dirty && g_hw.stats.core_busy) {
#ifndef __sh__
        if (mock_auto_progress) {
            shine_hw_host_fire_irq(IRQ_RENDER_END_TSP, 0u);
            continue;
        }
#endif
        hw_invoke_wait_cb();
        if (hw_wait_expired(&wait)) {
            uint32_t sr_to = hw_irq_save();
            if (g_hw.stats.core_busy) {
                g_hw.stats.render_timeouts++;
                abort_core_locked();
                g_hw.stats.ready_count = 0u;
            }
            hw_irq_restore(sr_to);
            break;
        }
    }
}

bool shine_hw_discard_scene(void)
{
    if (!g_hw.initialized || g_hw.in_callback || g_hw.shutting_down ||
        g_hw.opaque_closed || submission_owns_buffers())
        return false;
    if (!shine_hw_scene_open())
        return true;
    if (!hw_dma2_idle())
        return false;

    // Direct opaque packets may have reached the TA before list_commit.
    hw_sq_retire();
    g_hw.ta_dirty = true;
    wait_for_core_before_ta_reset();
    uint32_t sr = hw_irq_save();
    rearm_active_ta_locked(g_hw.active_ta_bank);
    hw_irq_restore(sr);
    reset_list_cursors();
    g_hw.scene_open = false;
    return true;
}

void shine_hw_acquire_next_ta(void)
{
    if (!g_hw.initialized || !g_hw.scene_submitted || g_hw.in_callback ||
        g_hw.shutting_down)
        return;

    // The interrupt handler may have armed the next bank while starting
    // the render. scene_bank still identifies this submission.
    uint8_t cur_bank = g_hw.scene_bank;
    uint8_t next_bank = (uint8_t)(cur_bank ^ 1u);

    // Wait for cur_bank binning to consume deferred lists before switching TA banks.
    HwWait wait = hw_wait_begin(30u);
    while (g_hw.stats.ta_busy) {
#ifndef __sh__
        if (mock_auto_progress) {
            uint32_t list_irqs = 0u;
            if (g_hw.stats.lists_sent & (1u << SHINE_HW_LIST_OPAQUE_POLY))
                list_irqs |= IRQ_OPAQUE_END;
            if (g_hw.stats.lists_sent & (1u << SHINE_HW_LIST_OPAQUE_MOD))
                list_irqs |= IRQ_OPAQUE_MOD_END;
            if (g_hw.stats.lists_sent & (1u << SHINE_HW_LIST_TRANS_POLY))
                list_irqs |= IRQ_TRANS_END;
            if (g_hw.stats.lists_sent & (1u << SHINE_HW_LIST_TRANS_MOD))
                list_irqs |= IRQ_TRANS_MOD_END;
            if (g_hw.stats.lists_sent & (1u << SHINE_HW_LIST_PUNCH_POLY))
                list_irqs |= IRQ_PUNCH_END;
            if (g_hw.dma_owner == DMA2_LISTS)
                list_irqs |= IRQ_DMA2_END;
            shine_hw_host_fire_irq(list_irqs, 0u);
            continue;
        }
#endif
        hw_invoke_wait_cb();
        if (hw_wait_expired(&wait)) {
            uint32_t sr = hw_irq_save();
            if (g_hw.stats.ta_busy &&
                g_hw.inflight_ta_bank == (int8_t)cur_bank) {
                g_hw.stats.ta_timeouts++;
                abort_ta_and_dma_locked(cur_bank);
            }
            hw_irq_restore(sr);
            break;
        }
    }
    if (shine_hw_dma_faulted())
        return;

    if (wait_for_ta_switch(cur_bank)) {
        reset_list_cursors();
        g_hw.scene_submitted = false;
        g_hw.scene_open = false;
        return;
    }

    // If cur_bank was rejected (overflow) or held for re-phasing, reuse it.
    bool reuse_cur_bank = (g_hw.ta_bank_state[cur_bank] == TA_BANK_FREE);
    uint8_t acquire_bank = reuse_cur_bank ? cur_bank : next_bank;

    wait = hw_wait_begin(60u);
    while (g_hw.ta_bank_state[acquire_bank] != TA_BANK_FREE) {
#ifndef __sh__
        if (mock_auto_progress) {
            uint32_t irqs = IRQ_VBLANK_IN;
            if (g_hw.stats.core_busy)
                irqs |= IRQ_RENDER_END_TSP;
            shine_hw_host_fire_irq(irqs, 0u);
            continue;
        }
#endif
        hw_invoke_wait_cb();
        if (hw_wait_expired(&wait)) {
            uint32_t sr = hw_irq_save();
            if (g_hw.ta_bank_state[acquire_bank] != TA_BANK_FREE) {
                g_hw.stats.render_timeouts++;
                if (g_hw.stats.core_busy &&
                    g_hw.render_ta_bank == (int8_t)acquire_bank)
                    abort_core_locked();
                g_hw.ta_bank_state[acquire_bank] = TA_BANK_FREE;
                g_hw.stats.ready_count = 0u;
            }
            hw_irq_restore(sr);
            break;
        }
    }

    wait_for_core_before_ta_reset();

    uint32_t sr = hw_irq_save();
    rearm_active_ta_locked(acquire_bank);
    hw_irq_restore(sr);

    reset_list_cursors();
    g_hw.scene_submitted = false;
    g_hw.scene_open = false;
}

void shine_hw_flip(uint32_t *wait_in_out, uint32_t *wait_exit_out,
                   uint32_t *release_out)
{
    if (!g_hw.initialized || g_hw.in_callback || g_hw.shutting_down) {
        if (wait_in_out)
            *wait_in_out = 0u;
        if (wait_exit_out)
            *wait_exit_out = 0u;
        if (release_out)
            *release_out = 0u;
        return;
    }

    // Read shown with t_in, and the last flip with t_out, so that a release
    // lies between them.
    uint32_t sr_in = hw_irq_save();
    uint32_t t_in = ~hw_timer_now();
    uint32_t shown = g_hw.stats.shown;
    hw_irq_restore(sr_in);
    g_hw.stats.ta_wait = 0u;
    if (wait_in_out)
        *wait_in_out = t_in;

    if (!g_hw.display_frame_queued && g_hw.scene_open && !g_hw.scene_submitted)
        shine_hw_end_scene();

    // Allow at least 30 flip boundaries. Pure interlace reaches one only at
    // every second blank.
    uint32_t target_vblank = g_hw.last_flip_vblank + g_hw.vsync_interval;
    uint32_t max_blanks = 2u * (g_hw.vsync_interval > 30u ? g_hw.vsync_interval : 30u);

    if (!g_hw.display_frame_queued) {
        // No scene was submitted. Drain pending renders and wait one VSync
        // interval without overwriting display_fb.
        HwWait wait = hw_wait_begin(max_blanks);
        while (((g_hw.stats.ta_busy && !g_hw.scene_open) ||
                g_hw.ta_bank_state[0] == TA_BANK_READY ||
                g_hw.ta_bank_state[1] == TA_BANK_READY ||
                g_hw.stats.core_busy) ||
               g_hw.stats.ready_count > 0u ||
               (int32_t)(g_hw.flip_vblank_count - target_vblank) < 0) {
#ifndef __sh__
            if (mock_auto_progress) {
                uint32_t irqs = 0u;
                if (g_hw.stats.core_busy)
                    irqs |= IRQ_RENDER_END_TSP;
                if (g_hw.stats.ready_count > 0u ||
                    (int32_t)(g_hw.flip_vblank_count - target_vblank) < 0)
                    irqs |= IRQ_VBLANK_IN;
                if (irqs) {
                    shine_hw_host_fire_irq(irqs, 0u);
                    continue;
                }
            }
#endif
            hw_invoke_wait_cb();
            if (hw_wait_expired(&wait))
                break;
        }
        g_hw.last_flip_vblank = g_hw.flip_vblank_count;
        uint32_t t_out = ~hw_timer_now();
        if (wait_exit_out)
            *wait_exit_out = t_out;
        if (release_out)
            *release_out = t_out;
        return;
    }

    g_hw.stats.flip_pending = 1u;
    shine_hw_acquire_next_ta();

    HwWait wait = hw_wait_begin(max_blanks);
    while ((int32_t)(g_hw.flip_vblank_count - target_vblank) < 0) {
#ifndef __sh__
        if (mock_auto_progress) {
            uint32_t irqs = IRQ_VBLANK_IN;
            if (g_hw.stats.core_busy)
                irqs |= IRQ_RENDER_END_TSP;
            shine_hw_host_fire_irq(irqs, 0u);
            continue;
        }
#endif
        hw_invoke_wait_cb();
        if (hw_wait_expired(&wait))
            break;
    }

    // Pace the next picture from this blank after a full missed interval, or if
    // the wait gave up before the target. Keeping the target would let flips run
    // back to back in the first case, and wait too long in the second.
    uint32_t now_flip_vb = g_hw.flip_vblank_count;
    bool on_time = now_flip_vb - target_vblank < g_hw.vsync_interval;
    g_hw.last_flip_vblank = on_time ? target_vblank : now_flip_vb;

    g_hw.stats.flip_pending = 0u;
    g_hw.display_frame_queued = false;

    uint32_t sr_out = hw_irq_save();
    ShineHwFlip last = g_hw.last_flip;
    uint32_t t_out = ~hw_timer_now();
    hw_irq_restore(sr_out);
    uint32_t t_rel = last.shown != shown ? last.when : t_out;
    // A mid-frame OP close starts TA timing while the CPU is still
    // drawing. Attribute only [flip entry, min(TA complete, release)] to
    // this picture's wait. Unsigned subtraction also handles timer wrap.
    // An earlier completion is outside the interval and costs no wait.
    uint32_t tail = g_hw.ta_done - t_in;
    if (tail <= t_out - t_in)
        g_hw.stats.ta_wait = tail < t_rel - t_in ? tail : t_rel - t_in;
    if (wait_exit_out)
        *wait_exit_out = t_out;
    if (release_out)
        *release_out = t_rel;
}

bool shine_hw_render_to_texture(uint32_t offset_64, uint32_t width,
                                uint32_t height, ShineHwTexFormat fmt,
                                bool is_stride)
{
    if (!g_hw.initialized || g_hw.in_callback || g_hw.shutting_down ||
        !width || !height || width > g_hw.eff_width ||
        height > g_hw.eff_height || height > 32u * g_hw.tiles_y ||
        (offset_64 & 7u) ||
        submission_owns_buffers())
        return false;

    uint32_t pack = 0u;
    switch (fmt) {
    case SHINE_HW_TEX_RGB565:
        pack = 1u;
        break;
    case SHINE_HW_TEX_ARGB4444:
        pack = 2u;
        break;
    case SHINE_HW_TEX_ARGB1555:
        pack = 3u;
        break;
    default:
        return false;
    }

    uint32_t stride_px =
        is_stride ? ((pvr_read(PVR_TEX_CTRL) & 0x1fu) << 5) : width;
    if (!stride_px || (stride_px & 3u) || stride_px < width ||
        (stride_px >> 2) > 0x1ffu)
        return false;
    uint64_t span_bytes =
        (uint64_t)(height - 1u) * (uint64_t)stride_px * 2u + (uint64_t)width * 2u;
    if (offset_64 < VRAM_TEX64_BASE || offset_64 >= VRAM_TOTAL_BYTES ||
        span_bytes > (uint64_t)(VRAM_TOTAL_BYTES - offset_64))
        return false;

    // Atomically claim an idle CORE for RTT under the IRQ mask.
    HwWait wait = hw_wait_begin(30u);
    for (;;) {
        uint32_t sr_claim = hw_irq_save();
        if (!g_hw.stats.core_busy) {
            if ((g_hw.direct_frame || !g_hw.opaque_closed) &&
                !dma2_available()) {
                hw_irq_restore(sr_claim);
                return false;
            }
            g_hw.texture_render = true;
            hw_irq_restore(sr_claim);
            break;
        }
        hw_irq_restore(sr_claim);
#ifndef __sh__
        if (mock_auto_progress) {
            shine_hw_host_fire_irq(IRQ_RENDER_END_TSP, 0u);
            continue;
        }
#endif
        hw_invoke_wait_cb();
        if (hw_wait_expired(&wait))
            return false;
    }

    submit_current_lists();
    g_hw.scene_open = false;
    g_hw.scene_submitted = true;

    wait = hw_wait_begin(30u);
    while (g_hw.stats.ta_busy) {
#ifndef __sh__
        if (mock_auto_progress) {
            shine_hw_host_fire_irq(IRQ_OPAQUE_END | IRQ_OPAQUE_MOD_END |
                                       IRQ_TRANS_END | IRQ_TRANS_MOD_END |
                                       IRQ_PUNCH_END | IRQ_DMA2_END,
                                   0u);
            continue;
        }
#endif
        hw_invoke_wait_cb();
        if (hw_wait_expired(&wait)) {
            uint32_t sr = hw_irq_save();
            if (!g_hw.stats.ta_busy) {
                hw_irq_restore(sr);
                break;
            }
            g_hw.stats.ta_timeouts++;
            abort_ta_and_dma_locked(g_hw.active_ta_bank);
            g_hw.texture_render = false;
            if (!shine_hw_dma_faulted()) {
                rearm_active_ta_locked(g_hw.active_ta_bank);
                try_start_core_locked();
            }
            hw_irq_restore(sr);
            if (!shine_hw_dma_faulted()) {
                reset_list_cursors();
                g_hw.scene_open = false;
                g_hw.scene_submitted = false;
            }
            return false;
        }
    }

    if (g_hw.scene_rejected) {
        uint32_t sr = hw_irq_save();
        g_hw.scene_rejected = false;
        g_hw.texture_render = false;
        rearm_active_ta_locked(g_hw.active_ta_bank);
        try_start_core_locked();
        hw_irq_restore(sr);
        reset_list_cursors();
        g_hw.scene_open = false;
        g_hw.scene_submitted = false;
        return false;
    }

    uint32_t clip_w = width - 1u;
    uint32_t clip_h = height - 1u;
    uint32_t rt_tx = (width + 31u) >> 5;
    uint32_t rt_ty = (height + 31u) >> 5;
    if (rt_tx > g_hw.tiles_x)
        rt_tx = g_hw.tiles_x;
    if (rt_ty > g_hw.tiles_y)
        rt_ty = g_hw.tiles_y;
    bool cut_regions = (rt_tx > 0u && rt_ty > 0u) &&
                       (rt_tx < g_hw.tiles_x || rt_ty < g_hw.tiles_y);
    uint8_t rtt_bank_idx = g_hw.active_ta_bank;
    TaBank *bank = &g_hw.ta_bank[rtt_bank_idx];

    uint32_t sr = hw_irq_save();
    if (cut_regions)
        write_sub_region_array(rtt_bank_idx, rt_tx, rt_ty);
    else
        sync_bank_region_array(rtt_bank_idx);
    g_hw.stats.core_busy = 1u;
    if (g_hw.capabilities & CAP_RESET_BEFORE_RENDER) {
        pvr_write(PVR_SOFT_RESET, RESET_RENDERER);
        pvr_write(PVR_SOFT_RESET, 0u);
    }
    pvr_write(PVR_REGION_BASE, bank->region_base);
    pvr_write(PVR_PARAM_BASE, bank->isp_base);
    pvr_write(PVR_FB_WRITE_START1, offset_64 | FB_WRITE_TEXTURE_BIT);
    pvr_write(PVR_FB_WRITE_CTRL, (g_hw.fb_write_ctrl & ~7u) | pack);
    pvr_write(PVR_FB_WRITE_STRIDE, stride_px >> 2);
    pvr_write(PVR_FB_CLIP_X, (clip_w & 0x7ffu) << 16);
    pvr_write(PVR_FB_CLIP_Y, (clip_h & 0x7ffu) << 16);
    pvr_write(PVR_SCALER_CTRL, SCALER_UNITY);
    pvr_write(PVR_BG_TAG, bank->bg_tag);
    pvr_write(PVR_BG_DEPTH, float_bits(BG_DEPTH) & ~15u);
    sb_write(SB_ISTNRM, IRQ_RENDER_END_ALL);
    g_hw.stats.render_start_tcnt = hw_timer_now();
    pvr_write(PVR_START_RENDER, 0xffffffffu);
    hw_irq_restore(sr);

    bool render_ok = true;
    wait = hw_wait_begin(30u);
    while (g_hw.stats.core_busy) {
#ifndef __sh__
        if (mock_auto_progress) {
            shine_hw_host_fire_irq(IRQ_RENDER_END_TSP, 0u);
            continue;
        }
#endif
        hw_invoke_wait_cb();
        if (hw_wait_expired(&wait)) {
            uint32_t sr_abort = hw_irq_save();
            if (g_hw.stats.core_busy) {
                g_hw.stats.render_timeouts++;
                abort_core_locked();
                render_ok = false;
            }
            hw_irq_restore(sr_abort);
            break;
        }
    }

    sr = hw_irq_save();
    if (cut_regions) {
        write_region_array(rtt_bank_idx);
        uint32_t row_all = tile_row_mask(g_hw.tiles_x);
        for (unsigned y = 0; y < TM_MASK_ROWS; ++y) {
            bank->applied_tm_rows[y] = row_all;
            bank->applied_presort_rows[y] = 0u;
        }
    }
    g_hw.texture_render = false;
    pvr_write(PVR_FB_WRITE_CTRL, g_hw.fb_write_ctrl);
    pvr_write(PVR_FB_WRITE_STRIDE, g_hw.fb_write_stride);
    pvr_write(PVR_FB_CLIP_X, g_hw.fb_clip_x);
    pvr_write(PVR_FB_CLIP_Y, g_hw.fb_clip_y);
    pvr_write(PVR_SCALER_CTRL, g_hw.scaler_ctrl);
    rearm_active_ta_locked(g_hw.active_ta_bank);
    try_start_core_locked();
    hw_irq_restore(sr);

    reset_list_cursors();
    g_hw.scene_open = false;
    g_hw.scene_submitted = false;
    return render_ok;
}

ShineHwScanout shine_hw_scanout(void)
{
    if (!g_hw.initialized || g_hw.shutting_down)
        return (ShineHwScanout){0};
    return (ShineHwScanout){
        .pixels = vram32_ptr(g_hw.fb_start[g_hw.display_fb]),
        .width = g_hw.eff_width,
        .height = g_hw.flicker_free ? g_hw.eff_height / 2u : g_hw.eff_height,
        .format = g_hw.cfg.fb_format,
    };
}

void shine_hw_wait_vsync(void)
{
    if (!g_hw.initialized || g_hw.in_callback || g_hw.shutting_down)
        return;
#ifndef __sh__
    if (mock_auto_progress) {
        shine_hw_host_fire_irq(IRQ_VBLANK_IN, 0u);
        return;
    }
#endif
    HwWait wait = hw_wait_begin(1u);
    while (!hw_wait_expired(&wait))
        hw_invoke_wait_cb();
}

void shine_hw_set_vsync_count(uint32_t count)
{
    if (count > 255u)
        count = 255u;
    g_hw.vsync_interval = (count >= 2u) ? count : 1u;
    g_hw.cfg.vsync_count = (uint8_t)g_hw.vsync_interval;
}

void shine_hw_blank_display(bool blank)
{
    if (!g_hw.initialized)
        return;
    // A callback that calls this between two writes would leave blanked and the
    // registers apart.
    uint32_t sr = hw_irq_save();
    g_hw.blanked = blank;
    pvr_write(PVR_FB_READ_CTRL, g_hw.fb_read_ctrl & ~FB_READ_ENABLE);
    if (blank) {
        pvr_write(PVR_VIDEO_CTRL, g_hw.video_ctrl | VIDEO_BLANK_BIT);
    } else {
        pvr_write(PVR_VIDEO_CTRL, g_hw.video_ctrl);
        pvr_write(PVR_FB_READ_CTRL, g_hw.fb_read_ctrl);
    }
    hw_irq_restore(sr);
}

void shine_hw_adjust_display(int32_t x, int32_t y)
{
    if (!g_hw.initialized)
        return;
    int32_t x0 = (int32_t)g_hw.video_start_x;
    int32_t y0 = (int32_t)(g_hw.video_start_y & 0xffffu);
    int32_t y1 = (int32_t)(g_hw.video_start_y >> 16);
    int32_t last_row = (int32_t)((g_hw.fb_read_size >> 10) & 0x3ffu);
    int32_t doubled = (g_hw.fb_read_ctrl & FB_READ_LINE_DOUBLE) ? 1 : 0;
    uint32_t sr = hw_irq_save();
    if (x > 10 - x0 && x <= 1023 - x0)
        pvr_write(PVR_VIDEO_START_X, (uint32_t)(x0 + x));
    if (y >= -y0 && y > -y1 && y <= last_row << doubled) {
        pvr_write(PVR_VIDEO_START_Y,
                  (uint32_t)(y0 + y) | ((uint32_t)(y1 + y) << 16));
        // Clip at the original bottom edge on a downward shift.
        // Drop a doubled row if either line would cross that edge.
        uint32_t size = g_hw.fb_read_size;
        if (y > 0)
            size -= (uint32_t)((y + doubled) >> doubled) << 10;
        uint32_t ctrl = pvr_read(PVR_FB_READ_CTRL);
        pvr_write(PVR_FB_READ_CTRL, ctrl & ~FB_READ_ENABLE);
        pvr_write(PVR_FB_READ_SIZE, size);
        pvr_write(PVR_FB_READ_CTRL, ctrl);
    }
    hw_irq_restore(sr);
}

void shine_hw_set_border_color(uint32_t argb)
{
    pvr_write(PVR_BORDER_COLOR, argb);
}

bool shine_hw_set_back_header(uint32_t isp, uint32_t tsp)
{
    if (!g_hw.initialized || (isp & (SHINE_ISP_TEXTURE | SHINE_ISP_OFFSET)))
        return false;
    uint32_t sr = hw_irq_save();
    g_hw.bg.isp = isp & 0xfff00000u;
    g_hw.bg.tsp = tsp;
    hw_irq_restore(sr);
    return true;
}

void shine_hw_set_back_color(uint32_t top_left_argb, uint32_t top_right_argb,
                             uint32_t bottom_left_argb)
{
    if (!g_hw.initialized)
        return;
    uint32_t sr = hw_irq_save();
    g_hw.bg.top_left.argb = top_left_argb;
    g_hw.bg.top_right.argb = top_right_argb;
    g_hw.bg.bottom_left.argb = bottom_left_argb;
    hw_irq_restore(sr);
}

void shine_hw_set_shadow_scale(bool enable, uint8_t scale)
{
    uint32_t val = (enable ? SHADOW_ENABLE_BIT : 0u) | (uint32_t)scale;
    pvr_write(PVR_SHADOW_SCALE, val);
}

void shine_hw_set_color_clamp(uint32_t min_argb, uint32_t max_argb)
{
    pvr_write(PVR_FOG_CLAMP_MIN, min_argb);
    pvr_write(PVR_FOG_CLAMP_MAX, max_argb);
}

void shine_hw_set_cull_value(float area)
{
    pvr_write(PVR_CULL_VALUE, float_bits(area) & 0x7fffffffu);
}

void shine_hw_set_alpha_ref(uint8_t alpha_ref)
{
    pvr_write(PVR_PT_ALPHA_REF, (uint32_t)alpha_ref);
}

void shine_hw_set_palette_format(ShineHwPaletteFormat format)
{
    if ((unsigned)format <= SHINE_HW_PAL_ARGB8888)
        pvr_write(PVR_PALETTE_FMT, (uint32_t)format);
}

bool shine_hw_palette_write(uint32_t first, const void *colors, uint32_t count)
{
    return shine_hw_palette_write_sized(first, colors, count, SIZE_MAX);
}

bool shine_hw_palette_write_sized(uint32_t first, const void *colors, uint32_t count, size_t bytes)
{
    if (!colors || first >= PALETTE_COLORS || count > PALETTE_COLORS - first)
        return false;
    const uint8_t *src = (const uint8_t *)colors;
    bool wide = (pvr_read(PVR_PALETTE_FMT) & 3u) == SHINE_HW_PAL_ARGB8888;
    if (bytes < count * (wide ? 4u : 2u))
        return false;
    // An alignment hint lets SH-4 GCC inline copies from packed byte arrays.
    if (wide && !((uintptr_t)src & 3u)) {
        const uint8_t *aligned = __builtin_assume_aligned(src, 4);
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t color;
            __builtin_memcpy(&color, aligned + i * 4u, 4u);
            pvr_write(PVR_PALETTE + (first + i) * 4u, color);
        }
        return true;
    }
    if (!wide && !((uintptr_t)src & 1u)) {
        const uint8_t *aligned = __builtin_assume_aligned(src, 2);
        for (uint32_t i = 0; i < count; ++i) {
            uint16_t color;
            __builtin_memcpy(&color, aligned + i * 2u, 2u);
            pvr_write(PVR_PALETTE + (first + i) * 4u, color);
        }
        return true;
    }
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t color = 0;
        if (wide)
            __builtin_memcpy(&color, src + i * 4u, 4u);
        else {
            uint16_t packed;
            __builtin_memcpy(&packed, src + i * 2u, 2u);
            color = packed;
        }
        pvr_write(PVR_PALETTE + (first + i) * 4u, color);
    }
    return true;
}

bool shine_hw_palette_read(void *colors, uint32_t first, uint32_t count)
{
    return shine_hw_palette_read_sized(colors, first, count, SIZE_MAX);
}

bool shine_hw_palette_read_sized(void *colors, uint32_t first, uint32_t count, size_t bytes)
{
    if (!colors || first >= PALETTE_COLORS || count > PALETTE_COLORS - first)
        return false;
    uint8_t *dst = (uint8_t *)colors;
    bool wide = (pvr_read(PVR_PALETTE_FMT) & 3u) == SHINE_HW_PAL_ARGB8888;
    if (bytes < count * (wide ? 4u : 2u))
        return false;
    if (wide && !((uintptr_t)dst & 3u)) {
        uint8_t *aligned = __builtin_assume_aligned(dst, 4);
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t color = pvr_read(PVR_PALETTE + (first + i) * 4u);
            __builtin_memcpy(aligned + i * 4u, &color, 4u);
        }
        return true;
    }
    if (!wide && !((uintptr_t)dst & 1u)) {
        uint8_t *aligned = __builtin_assume_aligned(dst, 2);
        for (uint32_t i = 0; i < count; ++i) {
            uint16_t color = (uint16_t)pvr_read(PVR_PALETTE + (first + i) * 4u);
            __builtin_memcpy(aligned + i * 2u, &color, 2u);
        }
        return true;
    }
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t color = pvr_read(PVR_PALETTE + (first + i) * 4u);
        if (wide)
            __builtin_memcpy(dst + i * 4u, &color, 4u);
        else {
            uint16_t packed = (uint16_t)color;
            __builtin_memcpy(dst + i * 2u, &packed, 2u);
        }
    }
    return true;
}

void shine_hw_set_fog_table_color(uint32_t argb)
{
    pvr_write(PVR_FOG_TABLE_COLOR, argb);
}

void shine_hw_set_fog_density(uint16_t density)
{
    pvr_write(PVR_FOG_DENSITY, density);
}

void shine_hw_set_fog_table(const uint8_t samples[128])
{
    if (!samples) {
        for (uint32_t i = 0; i < 128u; ++i)
            pvr_write(PVR_FOG_TABLE + i * 4u, ((255u - i) << 8) | (254u - i));
        return;
    }
    uint32_t last = samples[127];
    for (unsigned i = 128u; i-- > 0u;) {
        uint32_t current = samples[i];
        pvr_write(PVR_FOG_TABLE + i * 4u, (current << 8) | last);
        last = current;
    }
}

void shine_hw_set_stride_width(uint32_t width)
{
    if (!width || (width & 31u) || width > 992u)
        return;
    uint32_t code = (width >> 5) & 0x1fu;
    uint32_t tc = (pvr_read(PVR_TEX_CTRL) & ~0x1fu) | code;
    pvr_write(PVR_TEX_CTRL, tc);
}

void shine_hw_set_pixel_clip(uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
{
    if (!g_hw.initialized || x0 > x1 || y0 > y1)
        return;
    uint32_t max_h = g_hw.flicker_free ? (g_hw.eff_height / 2u) : g_hw.eff_height;
    if (x1 >= g_hw.eff_width || y1 >= max_h)
        return;
    uint32_t clip_x = (x0 & 0x7ffu) | ((x1 & 0x7ffu) << 16);
    uint32_t clip_y = (y0 & 0x7ffu) | ((y1 & 0x7ffu) << 16);
    uint32_t sr = hw_irq_save();
    g_hw.fb_clip_x = clip_x;
    g_hw.fb_clip_y = clip_y;
    if (!g_hw.stats.core_busy && !g_hw.texture_render) {
        pvr_write(PVR_FB_CLIP_X, clip_x);
        pvr_write(PVR_FB_CLIP_Y, clip_y);
    }
    hw_irq_restore(sr);
}

static void set_callback(Callback *callback, ShineHwCallback fn, void *arg)
{
    uint32_t sr = hw_irq_save();
    *callback = (Callback){fn, arg};
    hw_irq_restore(sr);
}

void shine_hw_set_vsync_callback(ShineHwCallback fn, void *arg)
{
    set_callback(&g_hw.callbacks.vsync, fn, arg);
}

void shine_hw_set_hsync_callback(ShineHwCallback fn, void *arg)
{
    set_callback(&g_hw.callbacks.hsync, fn, arg);
}

void shine_hw_set_eor_callback(ShineHwCallback fn, void *arg)
{
    set_callback(&g_hw.callbacks.eor, fn, arg);
}

void shine_hw_set_wait_callback(ShineHwCallback fn, void *arg)
{
    set_callback(&g_hw.callbacks.wait, fn, arg);
}

const volatile ShineHwStats *shine_hw_stats(void)
{
    return &g_hw.stats;
}

ShineHwFlip shine_hw_last_flip(void)
{
    uint32_t sr = hw_irq_save();
    ShineHwFlip snap = g_hw.last_flip;
    hw_irq_restore(sr);
    return snap;
}

static void handle_vblank_locked(void)
{
    g_hw.field_toggle = (pvr_read(PVR_SYNC_STATUS) & SYNC_FIELD_BIT) >> 10;

    g_hw.vblank_count++;
    g_hw.stats.blanks = g_hw.vblank_count;
    bool flip_boundary = !g_hw.pure_interlace || g_hw.field_toggle == 0u;
    if (flip_boundary)
        g_hw.flip_vblank_count++;

    // Recover if CORE has stalled beyond RENDER_HANG_BLANKS so any queued
    // scene behind it can proceed.
    if (g_hw.stats.core_busy && !g_hw.texture_render &&
        g_hw.vblank_count - g_hw.render_start_blank > RENDER_HANG_BLANKS) {
        g_hw.stats.render_timeouts++;
        abort_core_locked();
    }

    if (g_hw.stats.ready_count > 0u && flip_boundary) {
        uint8_t next_fb = g_hw.ready_q[0];
        g_hw.ready_q[0] = g_hw.ready_q[1];
        g_hw.stats.ready_count--;
        g_hw.display_fb = next_fb;
        g_hw.stats.display_fb = next_fb;
        g_hw.stats.shown++;
        g_hw.stats.shown_render_time = g_hw.fb_render_ticks[next_fb];

        pvr_write(PVR_FB_READ_START1,
                  g_hw.fb_start[next_fb] + g_hw.field_offset[0]);
        pvr_write(PVR_FB_READ_START2,
                  g_hw.fb_start[next_fb] + g_hw.field_offset[1]);

        if (g_hw.display_dirty && !g_hw.blanked) {
            pvr_write(PVR_VIDEO_CTRL, g_hw.video_ctrl);
            pvr_write(PVR_FB_READ_CTRL, g_hw.fb_read_ctrl);
            g_hw.display_dirty = 0u;
        }

        g_hw.last_flip.submitted = g_hw.submitted_serial;
        g_hw.last_flip.displayed = g_hw.fb_serial[next_fb];
        g_hw.last_flip.shown = g_hw.stats.shown;
        g_hw.last_flip.blank = g_hw.stats.blanks;
        g_hw.last_flip.when = ~hw_timer_now();
        g_hw.last_flip.render = g_hw.fb_render_ticks[next_fb];
    }

    // Start a waiting TA_BANK_READY scene once the prior frame is on screen.
    try_start_core_locked();
}

static void run_callback(const Callback *callback)
{
    uint32_t sr = hw_irq_save();
    if (callback->fn) {
        g_hw.in_callback++;
        callback->fn(callback->arg);
        g_hw.in_callback--;
    }
    hw_irq_restore(sr);
}

_Static_assert(SHINE_HW_IRQ_NORMAL == IRQ_LEVEL6_NORMAL, "normal interrupt mask");
_Static_assert(SHINE_HW_IRQ_ERROR == IRQ_LEVEL6_ERROR, "error interrupt mask");

int32_t shine_hw_isr(void)
{
    uint32_t status = sb_read(SB_ISTNRM) & IRQ_LEVEL6_NORMAL;
    uint32_t faults = take_errors();
    if (status)
        sb_write(SB_ISTNRM, status | ((status & IRQ_RENDER_END_TSP) ? IRQ_RENDER_END_ALL : 0u));
    shine_hw_events(status, faults);
    return 0;
}

void shine_hw_events(uint32_t status, uint32_t faults)
{
    if (!g_hw.initialized)
        return;
    if (faults)
        handle_errors_locked(faults);

    // Retire RENDER_END before VBLANK_IN when both arrive together so this
    // VBlank flips the completed framebuffer immediately.
    if ((status & IRQ_RENDER_END_TSP) && g_hw.stats.core_busy) {
        uint32_t ticks = g_hw.stats.render_start_tcnt - hw_timer_now();
        g_hw.stats.render_time = ticks;
        g_hw.stats.core_busy = 0u;

        if (!g_hw.texture_render) {
            int bank_idx = g_hw.render_ta_bank;
            int fb = g_hw.render_fb;
            g_hw.render_ta_bank = -1;
            g_hw.render_fb = -1;
            if (bank_idx >= 0)
                g_hw.ta_bank_state[bank_idx] = TA_BANK_FREE;
            if (fb >= 0 && g_hw.stats.ready_count < 2u) {
                g_hw.fb_render_ticks[fb] = ticks;
                g_hw.ready_q[g_hw.stats.ready_count++] = (uint8_t)fb;
            }
        }
        // VBlank, DMA or list completion below can start the next render.
        // Let the callback update registers first.
        run_callback(&g_hw.callbacks.eor);
    }

    if (status & IRQ_VBLANK_IN)
        handle_vblank_locked();

    if ((status & IRQ_DMA2_END) && hw_dma2_idle()) {
        hw_dma2_ack();
        if (g_hw.dma_owner == DMA2_YUV) {
            g_hw.yuv_pending_irqs &= ~IRQ_DMA2_END;
        } else if (g_hw.dma_owner == DMA2_LISTS) {
            dma_step_locked();
            if (ta_lists_complete_locked())
                finalize_ta_locked();
        }
    }

    if (status & IRQ_YUV_END)
        g_hw.yuv_pending_irqs &= ~IRQ_YUV_END;

    static const struct {
        uint32_t irq;
        uint8_t bit;
    } list_irqs[SHINE_HW_LIST_COUNT] = {
        {IRQ_OPAQUE_END, 1u << SHINE_HW_LIST_OPAQUE_POLY},
        {IRQ_OPAQUE_MOD_END, 1u << SHINE_HW_LIST_OPAQUE_MOD},
        {IRQ_TRANS_END, 1u << SHINE_HW_LIST_TRANS_POLY},
        {IRQ_TRANS_MOD_END, 1u << SHINE_HW_LIST_TRANS_MOD},
        {IRQ_PUNCH_END, 1u << SHINE_HW_LIST_PUNCH_POLY},
    };
    for (unsigned i = 0; i < SHINE_HW_LIST_COUNT; ++i) {
        if (status & list_irqs[i].irq) {
            g_hw.stats.lists_done |= list_irqs[i].bit;
            if (ta_lists_complete_locked())
                finalize_ta_locked();
        }
    }

    if (status & IRQ_VBLANK_IN)
        run_callback(&g_hw.callbacks.vsync);
    if (status & IRQ_HBLANK_IN)
        run_callback(&g_hw.callbacks.hsync);
}

// 64-bit Texture VRAM allocator and Small-VQ shared codebook page manager.

static int16_t alloc_block_node(void)
{
    for (uint32_t i = 0; i < VRAM_MAX_BLOCKS; ++i) {
        if (!g_hw.blocks[i].listed) {
            g_hw.blocks[i].listed = 1u;
            g_hw.blocks[i].used = 0u;
            g_hw.blocks[i].next = -1;
            return (int16_t)i;
        }
    }
    return -1;
}

// Shorten a free block to bytes, less than its size, and list the rest as a
// free block after it. Without a spare node, returns false and changes nothing.
static bool split_block(VramBlock *b, uint32_t bytes)
{
    int16_t rest = alloc_block_node();
    if (rest < 0)
        return false;
    g_hw.blocks[rest].offset = b->offset + bytes;
    g_hw.blocks[rest].size = b->size - bytes;
    g_hw.blocks[rest].next = b->next;
    b->size = bytes;
    b->next = rest;
    return true;
}

static void merge_next_block(VramBlock *b)
{
    VramBlock *next = &g_hw.blocks[b->next];
    b->size += next->size;
    b->next = next->next;
    next->listed = 0u;
}

void shine_hw_vram_reset(void)
{
    if (g_hw.compacting)
        return;
    __builtin_memset(g_hw.blocks, 0, sizeof(g_hw.blocks));
    __builtin_memset(g_hw.vq_pages, 0, sizeof(g_hw.vq_pages));
    int16_t root = alloc_block_node();
    g_hw.blocks[root].offset = VRAM_TEX64_BASE;
    g_hw.blocks[root].size = VRAM_TEX64_BYTES;
    g_hw.blocks[root].used = 0u;
    g_hw.blocks[root].next = -1;
    g_hw.head_block = root;
    g_hw.vram_ready = true;
}

uint32_t shine_hw_vram_alloc(uint32_t bytes)
{
    if (g_hw.compacting)
        return UINT32_MAX;
    if (!g_hw.vram_ready)
        shine_hw_vram_reset();
    if (bytes > VRAM_TEX64_BYTES)
        return UINT32_MAX;
    if (!bytes)
        bytes = VRAM_ALIGN;
    bytes = align_up(bytes, VRAM_ALIGN);

    // Best-fit search across sorted address-ordered block list.
    int16_t best = -1;
    uint32_t best_size = UINT32_MAX;
    for (int16_t cur = g_hw.head_block; cur >= 0;
         cur = g_hw.blocks[cur].next) {
        VramBlock *b = &g_hw.blocks[cur];
        if (!b->used && b->size >= bytes && b->size < best_size) {
            best = cur;
            best_size = b->size;
            if (best_size == bytes)
                break;
        }
    }
    if (best < 0)
        return UINT32_MAX;

    VramBlock *b = &g_hw.blocks[best];
    if (b->size > bytes && !split_block(b, bytes))
        return UINT32_MAX;
    b->used = 1u;
    return b->offset;
}

static bool is_vq_page_offset(uint32_t offset_64);

bool shine_hw_vram_free(uint32_t offset_64)
{
    if (g_hw.compacting || !g_hw.vram_ready || is_vq_page_offset(offset_64))
        return false;

    int16_t prev = -1;
    int16_t cur = g_hw.head_block;
    while (cur >= 0 && g_hw.blocks[cur].offset != offset_64) {
        prev = cur;
        cur = g_hw.blocks[cur].next;
    }
    if (cur < 0 || !g_hw.blocks[cur].used)
        return false;

    VramBlock *b = &g_hw.blocks[cur];
    b->used = 0u;
    if (b->next >= 0 && !g_hw.blocks[b->next].used)
        merge_next_block(b);
    if (prev >= 0 && !g_hw.blocks[prev].used)
        merge_next_block(&g_hw.blocks[prev]);
    return true;
}

// Textures of the same shape share a page. Each returned offset names
// one slot, so freeing it requires the original width and mipmap flag.
static bool get_vq_shape(uint32_t width, bool mipmapped, VqShape *out)
{
    switch (width) {
    case 8u:
        *out = mipmapped ? (VqShape){2u, 16u, 0x80u, 0xfa0u}
                         : (VqShape){1u, 16u, 0x80u, 0xf90u};
        return true;
    case 16u:
        *out = mipmapped ? (VqShape){4u, 16u, 0x80u, 0xfe0u}
                         : (VqShape){3u, 16u, 0x80u, 0xfc0u};
        return true;
    case 32u:
        *out = mipmapped ? (VqShape){6u, 4u, 0x200u, 0xf60u}
                         : (VqShape){5u, 8u, 0x100u, 0x1000u};
        return true;
    case 64u:
        *out = mipmapped ? (VqShape){8u, 1u, 0x800u, 0xd60u}
                         : (VqShape){7u, 2u, 0x400u, 0x1000u};
        return true;
    default:
        return false;
    }
}

uint32_t shine_hw_vram_alloc_small_vq(uint32_t width, bool mipmapped)
{
    if (g_hw.compacting)
        return UINT32_MAX;
    if (!g_hw.vram_ready)
        shine_hw_vram_reset();
    VqShape shape;
    if (!get_vq_shape(width, mipmapped, &shape))
        return UINT32_MAX;

    uint16_t full_mask = (shape.slots == 16u)
                             ? 0xffffu
                             : (uint16_t)((1u << shape.slots) - 1u);

    for (uint32_t i = 0; i < VRAM_MAX_VQ_PAGES; ++i) {
        VqPage *pg = &g_hw.vq_pages[i];
        if (pg->active && pg->kind == shape.kind &&
            pg->slot_mask != full_mask) {
            for (uint32_t s = 0; s < shape.slots; ++s) {
                if (!(pg->slot_mask & (1u << s))) {
                    pg->slot_mask |= (uint16_t)(1u << s);
                    return pg->page_offset + s * shape.codebook_stride;
                }
            }
        }
    }

    // Allocate a new 2 KiB-aligned Small-VQ page.
    int16_t target_idx = -1;
    uint32_t aligned_off = 0u;
    for (int16_t cur = g_hw.head_block; cur >= 0;
         cur = g_hw.blocks[cur].next) {
        VramBlock *b = &g_hw.blocks[cur];
        if (b->used)
            continue;
        uint32_t cand = align_up(b->offset, VQ_PAGE_CODEBOOK);
        if (cand + align_up(shape.page_bytes, VRAM_ALIGN) <=
            b->offset + b->size) {
            target_idx = cur;
            aligned_off = cand;
            break;
        }
    }
    if (target_idx < 0)
        return UINT32_MAX;

    int page_slot = -1;
    for (uint32_t i = 0; i < VRAM_MAX_VQ_PAGES; ++i) {
        if (!g_hw.vq_pages[i].active) {
            page_slot = (int)i;
            break;
        }
    }
    if (page_slot < 0)
        return UINT32_MAX;

    VramBlock *b = &g_hw.blocks[target_idx];
    VramBlock *prefix = NULL;
    if (aligned_off > b->offset) {
        prefix = b;
        if (!split_block(prefix, aligned_off - prefix->offset))
            return UINT32_MAX;
        b = &g_hw.blocks[prefix->next];
    }
    uint32_t alloc_bytes = align_up(shape.page_bytes, VRAM_ALIGN);
    if (b->size > alloc_bytes && !split_block(b, alloc_bytes)) {
        if (prefix)
            merge_next_block(prefix);
        return UINT32_MAX;
    }
    b->used = 1u;

    VqPage *pg = &g_hw.vq_pages[page_slot];
    pg->active = 1u;
    pg->kind = shape.kind;
    pg->page_offset = b->offset;
    pg->slot_mask = 1u;
    return pg->page_offset;
}

bool shine_hw_vram_free_small_vq(uint32_t offset_64, uint32_t width,
                                 bool mipmapped)
{
    if (g_hw.compacting)
        return false;
    VqShape shape;
    if (!get_vq_shape(width, mipmapped, &shape))
        return false;

    for (uint32_t i = 0; i < VRAM_MAX_VQ_PAGES; ++i) {
        VqPage *pg = &g_hw.vq_pages[i];
        if (!pg->active || pg->kind != shape.kind)
            continue;
        if (offset_64 < pg->page_offset)
            continue;
        uint32_t rel = offset_64 - pg->page_offset;
        if (rel >= shape.slots * shape.codebook_stride ||
            (rel % shape.codebook_stride) != 0u)
            continue;
        uint32_t slot = rel / shape.codebook_stride;
        if (!(pg->slot_mask & (1u << slot)))
            return false;
        pg->slot_mask &= (uint16_t)~(1u << slot);
        if (pg->slot_mask == 0u) {
            uint32_t page_off = pg->page_offset;
            pg->active = 0u;
            shine_hw_vram_free(page_off);
        }
        return true;
    }
    return false;
}

void shine_hw_vram_stats(uint32_t *total_free, uint32_t *largest_block,
                         uint32_t *arena_capacity)
{
    if (!g_hw.vram_ready)
        shine_hw_vram_reset();
    uint32_t sum = 0u;
    uint32_t max_blk = 0u;
    for (int16_t cur = g_hw.head_block; cur >= 0;
         cur = g_hw.blocks[cur].next) {
        const VramBlock *b = &g_hw.blocks[cur];
        if (!b->used) {
            sum += b->size;
            if (b->size > max_blk)
                max_blk = b->size;
        }
    }
    if (total_free)
        *total_free = sum;
    if (largest_block)
        *largest_block = max_blk;
    if (arena_capacity)
        *arena_capacity = VRAM_TEX64_BYTES;
}

static void vram64_write_mmio(uint32_t offset_64, const uint8_t *src,
                              uint32_t bytes)
{
    uint32_t off = offset_64;
    if (off & 3u) {
        uint32_t aligned = off & ~3u;
        uint32_t lead = off & 3u;
        uint32_t n = 4u - lead;
        if (n > bytes)
            n = bytes;
        volatile uint32_t *p = (volatile uint32_t *)vram64_ptr(aligned);
        uint32_t w = *p;
        uint8_t tmp[4];
        __builtin_memcpy(tmp, &w, 4u);
        __builtin_memcpy(tmp + lead, src, n);
        __builtin_memcpy(&w, tmp, 4u);
        *p = w;
        off += n;
        src += n;
        bytes -= n;
    }
    if (bytes >= 4u) {
        volatile uint32_t *d32 = (volatile uint32_t *)vram64_ptr(off);
        uint32_t words = bytes >> 2;
        // The alignment hint lets SH-4 GCC load words without calling memcpy.
        if (!((uintptr_t)src & 3u)) {
            const uint8_t *aligned = __builtin_assume_aligned(src, 4);
            for (uint32_t i = 0; i < words; ++i) {
                uint32_t w;
                __builtin_memcpy(&w, aligned + i * 4u, 4u);
                d32[i] = w;
            }
        } else {
            for (uint32_t i = 0; i < words; ++i) {
                uint32_t w;
                __builtin_memcpy(&w, src + i * 4u, 4u);
                d32[i] = w;
            }
        }
        uint32_t done = words << 2;
        off += done;
        src += done;
        bytes -= done;
    }
    if (bytes > 0u) {
        volatile uint32_t *p = (volatile uint32_t *)vram64_ptr(off);
        uint32_t w = *p;
        uint8_t tmp[4];
        __builtin_memcpy(tmp, &w, 4u);
        __builtin_memcpy(tmp, src, bytes);
        __builtin_memcpy(&w, tmp, 4u);
        *p = w;
    }
}

bool shine_hw_upload_yuv420(uint32_t offset_64, const void *src,
                            uint32_t width, uint32_t height)
{
    if (!g_hw.initialized || g_hw.in_callback || g_hw.shutting_down ||
        submission_owns_buffers() || g_hw.stats.ta_busy || g_hw.compacting ||
        !src || ((uintptr_t)src & 31u) || !width || !height ||
        ((width | height) & 15u) || width > 1024u || height > 1024u ||
        (offset_64 & 7u) || offset_64 < VRAM_TEX64_BASE ||
        offset_64 > VRAM_TOTAL_BYTES - width * height * 2u)
        return false;

    uint32_t cols = width / 16u, rows = height / 16u;
    uint32_t bytes = cols * rows * YUV420_BLOCK_BYTES;
#ifdef __sh__
    uintptr_t addr = (uintptr_t)src;
    uint32_t seg = addr & 0xe0000000u;
    if ((seg != 0u && seg != 0x80000000u && seg != 0xa0000000u) ||
        (addr & 0x1e000000u) != 0x0c000000u ||
        bytes > 0x02000000u - (addr & 0x01ffffffu))
        return false;
    if (seg != 0xa0000000u)
        hw_cache_wb_range(src, bytes);
#endif

    // YUV shares channel 2 with the lists. Keep it out of the list
    // queue so it contributes no bytes to the picture's list totals.
    hw_sq_retire();
    uint32_t sr = hw_irq_save();
    // After an overflow the TA may stop taking data. Refuse uploads
    // until the TA resets.
    if (g_hw.ta_dirty || !dma2_available()) {
        hw_irq_restore(sr);
        return false;
    }
    sb_write(SB_ISTNRM, IRQ_YUV_END | IRQ_DMA2_END);
    g_hw.dma_owner = DMA2_YUV;
    g_hw.yuv_pending_irqs = IRQ_YUV_END | IRQ_DMA2_END;
    // Writing the base restarts the converter. Reading the control
    // register back waits for both posted writes.
    pvr_write(PVR_YUV_BASE, offset_64);
    pvr_verify_write(PVR_YUV_CONTROL, ((rows - 1u) << 8) | (cols - 1u));
    hw_dma2_kick(src, TA_YUV_INPUT, bytes);
    hw_irq_restore(sr);

    HwWait wait = hw_wait_begin(30u);
    while (g_hw.yuv_pending_irqs) {
#ifndef __sh__
        // Exercise both completion orders. Each device signals once,
        // even if the handler leaves its interrupt pending.
        if (mock_auto_progress && (mock_dma_running() || mock_yuv_partial)) {
            bool dma = mock_dma_running() && (!mock_yuv_partial || (mock_yuv_uploads & 1u));
            shine_hw_host_fire_irq(dma ? IRQ_DMA2_END : IRQ_YUV_END, 0u);
            continue;
        }
#endif
        if (hw_wait_expired(&wait)) {
            sr = hw_irq_save();
            bool done = !g_hw.yuv_pending_irqs;
            bool stopped = done || hw_dma2_stop();
            sb_write(SB_ISTNRM, IRQ_YUV_END);
            g_hw.yuv_pending_irqs = 0u;
            g_hw.dma_owner = stopped ? DMA2_FREE : DMA2_STUCK;
            hw_irq_restore(sr);
            return done;
        }
    }
    g_hw.dma_owner = DMA2_FREE;
    return true;
}

// Restore the caller's interrupt mask after at most this many bytes.
#define BURST_SLICE_BYTES 8192u

bool shine_hw_ta_input_ready(void)
{
    return !g_hw.in_callback && !g_hw.stats.ta_busy &&
           !g_hw.texture_render && !g_hw.ta_dirty &&
           g_hw.dma_owner == DMA2_FREE &&
           (!g_hw.initialized || hw_dma2_idle());
}

// Lists and texture bursts share the TA input. A sealed scene releases
// it once both DMA and binning finish, even before acquire_next_ta.
// An overflow requires a TA reset first.
static bool ta_input_is_free_locked(void)
{
    return !shine_hw_scene_open() && shine_hw_ta_input_ready();
}

// The offset and byte count must be multiples of 32 bytes. The source
// needs only 4-byte alignment.
static void burst_locked(uint32_t offset_64, const uint32_t *wsrc,
                         uint32_t bytes)
{
#ifdef __sh__
    uint32_t old_qacr0 = SH4_QACR0;
    uint32_t old_qacr1 = SH4_QACR1;
    ShineSqStream stream;
    shine_sq_bind(&stream, (void *)(uintptr_t)(TA_TEX64_INPUT + offset_64), false);
    (void)shine_sq_emit_slots(shine_sq_prepare(&stream), wsrc, bytes >> 5);
    shine_sq_wait();
    SH4_QACR0 = old_qacr0;
    SH4_QACR1 = old_qacr1;
#else
    // A burst during DMA can make the TA lose data. Even after DMA
    // ends, a burst must not interrupt a YUV macroblock.
    assert(mock_irqs_masked && !mock_dma_running() && !mock_yuv_partial);
    __builtin_memcpy(mock_vram64 + (offset_64 >> 2), wsrc, bytes);
    mock_burst_bytes += bytes;
    mock_masked_burst_bytes += bytes;
    if (mock_masked_burst_bytes > mock_longest_burst)
        mock_longest_burst = mock_masked_burst_bytes;
#endif
}

void shine_hw_vram_write(uint32_t offset_64, const void *src, uint32_t bytes)
{
    if (!src || !bytes || offset_64 >= VRAM_TOTAL_BYTES ||
        bytes > VRAM_TOTAL_BYTES - offset_64)
        return;

    if (g_hw.initialized && !g_hw.in_callback &&
        !((offset_64 | (uintptr_t)src) & 3u) && !(offset_64 & 31u)) {
        while (bytes >= 32u) {
            uint32_t slice =
                bytes < BURST_SLICE_BYTES ? bytes & ~31u : BURST_SLICE_BYTES;
            uint32_t sr = hw_irq_save();
            // An interrupt between two slices can report an overflow.
            if (!ta_input_is_free_locked()) {
                hw_irq_restore(sr);
                break;
            }
            burst_locked(offset_64, (const uint32_t *)src, slice);
            hw_irq_restore(sr);
            offset_64 += slice;
            src = (const uint8_t *)src + slice;
            bytes -= slice;
        }
    }
    vram64_write_mmio(offset_64, (const uint8_t *)src, bytes);
}

void shine_hw_vram_read(void *dst, uint32_t offset_64, uint32_t bytes)
{
    if (!dst || !bytes || offset_64 >= VRAM_TOTAL_BYTES ||
        bytes > VRAM_TOTAL_BYTES - offset_64)
        return;
    const volatile uint8_t *src8 = vram64_ptr(offset_64);
    uint8_t *dst8 = (uint8_t *)dst;
    if (!(((uintptr_t)src8 | bytes) & 3u)) {
        const volatile uint32_t *s32 = (const volatile uint32_t *)src8;
        uint32_t n = bytes >> 2;
        // The alignment hint lets SH-4 GCC store words without calling memcpy.
        if (!((uintptr_t)dst8 & 3u)) {
            uint8_t *aligned = __builtin_assume_aligned(dst8, 4);
            for (uint32_t i = 0; i < n; ++i) {
                uint32_t w = s32[i];
                __builtin_memcpy(aligned + i * 4u, &w, 4u);
            }
            return;
        }
        for (uint32_t i = 0; i < n; ++i) {
            uint32_t w = s32[i];
            __builtin_memcpy(dst8 + i * 4u, &w, 4u);
        }
        return;
    }
    for (uint32_t i = 0; i < bytes; ++i)
        dst8[i] = src8[i];
}

void shine_hw_vram_move(uint32_t dst_offset_64, uint32_t src_offset_64,
                        uint32_t bytes)
{
    if (dst_offset_64 == src_offset_64 || !bytes)
        return;
    if (src_offset_64 >= VRAM_TOTAL_BYTES ||
        bytes > VRAM_TOTAL_BYTES - src_offset_64 ||
        dst_offset_64 >= VRAM_TOTAL_BYTES ||
        bytes > VRAM_TOTAL_BYTES - dst_offset_64)
        return;
    uint32_t scratch[512]; // 2 KiB stack chunk
    if (dst_offset_64 < src_offset_64) {
        uint32_t off = 0u;
        while (off < bytes) {
            uint32_t chunk = (bytes - off > sizeof(scratch))
                                 ? (uint32_t)sizeof(scratch)
                                 : (bytes - off);
            shine_hw_vram_read(scratch, src_offset_64 + off, chunk);
            shine_hw_vram_write(dst_offset_64 + off, scratch, chunk);
            off += chunk;
        }
    } else {
        uint32_t rem = bytes;
        while (rem > 0u) {
            uint32_t chunk =
                (rem > sizeof(scratch)) ? (uint32_t)sizeof(scratch) : rem;
            rem -= chunk;
            shine_hw_vram_read(scratch, src_offset_64 + rem, chunk);
            shine_hw_vram_write(dst_offset_64 + rem, scratch, chunk);
        }
    }
}

static bool is_vq_page_offset(uint32_t offset_64)
{
    for (uint32_t i = 0; i < VRAM_MAX_VQ_PAGES; ++i) {
        if (g_hw.vq_pages[i].active &&
            g_hw.vq_pages[i].page_offset == offset_64)
            return true;
    }
    return false;
}

void shine_hw_vram_compact(ShineHwVramMoveFn on_move, void *user)
{
    if (!on_move || !g_hw.vram_ready || g_hw.compacting || g_hw.in_callback ||
        g_hw.stats.ta_busy || g_hw.stats.core_busy ||
        !dma2_available() || g_hw.scene_open ||
        g_hw.scene_submitted || g_hw.texture_render)
        return;
    g_hw.compacting = true;

    // A free block trades places with each movable block above it, which slides
    // that block down. It absorbs the free blocks it meets, and stops at a
    // pinned page.
    int16_t *link = &g_hw.head_block;
    while (*link >= 0) {
        int16_t gap_idx = *link;
        VramBlock *gap = &g_hw.blocks[gap_idx];
        if (gap->used || gap->next < 0) {
            link = &gap->next;
            continue;
        }
        VramBlock *b = &g_hw.blocks[gap->next];
        if (!b->used) {
            merge_next_block(gap);
            continue;
        }
        // Each live Small-VQ slot refers to its own offset inside a page.
        // The move callback can relocate only whole allocations, so pin those pages.
        if (is_vq_page_offset(b->offset)) {
            link = &b->next;
            continue;
        }

        uint32_t old_off = b->offset;
        b->offset = gap->offset;
        gap->offset += b->size;
        *link = gap->next;
        gap->next = b->next;
        b->next = gap_idx;
        link = &b->next;
        shine_hw_vram_move(b->offset, old_off, b->size);
        on_move(old_off, b->offset, user);
    }
    g_hw.compacting = false;
}

#ifndef __sh__
void shine_hw_host_reset_mock(void)
{
    __builtin_memset(mock_pvr, 0, sizeof(mock_pvr));
    __builtin_memset(mock_sb, 0, sizeof(mock_sb));
    __builtin_memset(mock_dmac, 0, sizeof(mock_dmac));
    mock_dma_stop_reads_left = 0u;
    __builtin_memset(mock_vram32, 0, sizeof(mock_vram32));
    __builtin_memset(mock_vram64, 0, sizeof(mock_vram64));
    __builtin_memset(&g_hw, 0, sizeof(g_hw));
    mock_write_count = 0u;
    mock_tcnt0 = 0xffffffffu;
    mock_tcnt0_step = 64u;
    mock_auto_progress = 1u;
    mock_dma_stuck = false;
    mock_irqs_masked = false;
    mock_burst_bytes = 0u;
    mock_masked_burst_bytes = 0u;
    mock_longest_burst = 0u;
    mock_yuv_base = 0u;
    mock_yuv_control = 0u;
    mock_yuv_base_pending = false;
    mock_yuv_partial = false;
    mock_yuv_uploads = 0u;
    mock_cable = SHINE_HW_CABLE_VGA;
}

void shine_hw_host_set_dma_stuck(bool stuck)
{
    mock_dma_stuck = stuck;
}

void shine_hw_host_start_dma(void)
{
    mock_sb[SB_C2DST >> 2] = 1u;
}

void shine_hw_host_finish_dma(void)
{
    mock_dma_end();
    mock_sb[SB_ISTNRM >> 2] |= IRQ_DMA2_END;
}

void shine_hw_host_set_auto_progress(bool enable)
{
    mock_auto_progress = enable ? 1u : 0u;
}

void shine_hw_host_set_timer(uint32_t count)
{
    mock_tcnt0 = count;
    mock_tcnt0_step = 0u;
}

void shine_hw_host_set_cable(ShineHwCable cable)
{
    mock_cable = cable;
}

uint32_t shine_hw_host_read_pvr(uint32_t reg_offset)
{
    return mock_pvr[(reg_offset & 0x1fffu) >> 2];
}

uint32_t shine_hw_host_read_vram32(uint32_t offset_32)
{
    return *vram32_ptr(offset_32);
}

uint32_t shine_hw_host_burst_bytes(void)
{
    return mock_burst_bytes;
}

uint32_t shine_hw_host_longest_burst(void)
{
    return mock_longest_burst;
}

uint32_t shine_hw_host_take_writes(uint32_t *regs, uint32_t *vals,
                                   uint32_t cap)
{
    uint32_t count = mock_write_count;
    for (uint32_t i = 0; i < count && i < cap && i < 512u; ++i) {
        regs[i] = mock_write_reg[i];
        vals[i] = mock_write_val[i];
    }
    mock_write_count = 0u;
    return count;
}

void shine_hw_host_fire_irq(uint32_t normal_bits, uint32_t error_bits)
{
    if ((normal_bits & IRQ_VBLANK_IN) &&
        g_hw.cfg.video != SHINE_HW_VIDEO_VGA &&
        (g_hw.cfg.interlace || g_hw.cfg.pseudo_noninterlace ||
         g_hw.eff_height >= 480u)) {
        mock_pvr[PVR_SYNC_STATUS >> 2] ^= SYNC_FIELD_BIT;
    }
    if (normal_bits & IRQ_DMA2_END)
        mock_dma_end();
    if (normal_bits & IRQ_YUV_END)
        mock_yuv_partial = false;
    mock_sb[SB_ISTNRM >> 2] |= normal_bits;
    mock_sb[SB_ISTERR >> 2] |= error_bits;
    shine_hw_isr();
}
#endif
