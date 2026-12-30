#ifndef SHINE_DRAW_H
#define SHINE_DRAW_H

#include <stddef.h>
#include <shine/pvr.h>
#include <shine/pvr/sq.h>

// The caller opens the target list and owns the writer until emission finishes.
typedef ShinePvr Renderer;
// Geometry selects one source per draw. A model supplies its own material table.
typedef ShineGeometry Geometry;

_Static_assert(offsetof(ShineProjected, point.x) == 0 &&
               offsetof(ShineProjected, point.y) == 4 &&
               offsetof(ShineProjected, point.inverse_z) == 12 &&
               offsetof(ShineProjected, u) == 16 &&
               offsetof(ShineProjected, v) == 20 &&
               offsetof(ShineProjected, argb) == 24 &&
               offsetof(ShineProjected, oargb) == 28,
               "ShineProjected layout must match TA vertex offsets");

SHZ_FORCE_INLINE ShineList list_for(ShineBlend blend)
{
    return blend == SHINE_OPAQUE ? SHINE_SOLID :
           (blend == SHINE_CUTOUT || blend == SHINE_PUNCH_MULTIPLY)
               ? SHINE_PUNCH
               : SHINE_BLENDED;
}

// Each packet fills a store queue. Direct TA destinations must stay
// inside the 8 MiB window beginning at SHINE_SQ_TA_BASE.
enum {
    SHINE_PACKET_ALIGN      = 32u,
    SHINE_PACKET_ALIGN_MASK = SHINE_PACKET_ALIGN - 1u,
    SHINE_SQ_TA_WINDOW      = 0x800000u
};

static inline bool shine_valid_sq_cursor(uint32_t value)
{
    return !(value & SHINE_PACKET_ALIGN_MASK) &&
           value - SHINE_SQ_APERTURE < SHINE_SQ_TA_WINDOW;
}

static inline bool shine_valid_writer(const ShineWriter *writer)
{
    uintptr_t dest = (uintptr_t)writer->dest;
    if (writer->mode == SHINE_WRITE_SQ)
        return dest && !(dest & 3u) && shine_valid_sq_cursor(*(const uint32_t *)writer->dest);
    if ((writer->mode != SHINE_WRITE_RAM && writer->mode != SHINE_WRITE_TA) ||
        (!dest && (writer->mode == SHINE_WRITE_TA || writer->max_packets)) ||
        (dest & SHINE_PACKET_ALIGN_MASK))
        return false;
#ifdef __sh__
    if (writer->mode == SHINE_WRITE_TA &&
        dest - SHINE_SQ_TA_BASE >= SHINE_SQ_TA_WINDOW)
        return false;
#endif
    return true;
}

// Check the entire batch before writing its header. Only batch_open_reserved
// debits a finite packet budget.
SHZ_FORCE_INLINE bool renderer_reserve(Renderer *r, size_t packets)
{
    if (__builtin_expect(r->cursor != NULL, 1))
        return true;
    ShineWriter *w = r->writer;
    if ((w->mode != SHINE_WRITE_RAM && w->mode != SHINE_WRITE_TA) ||
        !w->dest || ((uintptr_t)w->dest & SHINE_PACKET_ALIGN_MASK) ||
        w->max_packets < packets) {
        ++r->stats.rejected;
        return false;
    }
#ifdef __sh__
    if (w->mode == SHINE_WRITE_TA &&
        (uintptr_t)w->dest - SHINE_SQ_TA_BASE >= SHINE_SQ_TA_WINDOW) {
        ++r->stats.rejected;
        return false;
    }
#endif
    return true;
}

// Every writer steps cur by 32 bytes a packet. In the store queues that flips
// bit 5, which picks the queue. Store-queue and direct-TA batches restart in
// the first 64 KiB, so a batch to the TA must fit in SHINE_SQ_TA_BURST_BYTES.
typedef struct {
    ShineSqStream stream;
    uintptr_t start_cur;
    uintptr_t cur;
} PacketBatch;

SHZ_FORCE_INLINE void batch_open_reserved(PacketBatch *b, Renderer *r, size_t packets)
{
    if (__builtin_expect(r->cursor != NULL, 1)) {
        b->stream = (ShineSqStream){0};
        b->start_cur = 0u;
        b->cur = SHINE_SQ_APERTURE + SHINE_PACKET_ALIGN +
                 (*r->cursor & SHINE_PACKET_ALIGN);
        return;
    }
    ShineWriter *w = r->writer;
    shine_sq_bind(&b->stream, w->dest, w->mode == SHINE_WRITE_TA);
    if (w->max_packets != SIZE_MAX)
        w->max_packets -= packets;
    b->cur = (uintptr_t)shine_sq_prepare(&b->stream);
    b->start_cur = b->cur;
}

SHZ_FORCE_INLINE bool batch_begin(PacketBatch *b, Renderer *r, size_t packets)
{
    if (!renderer_reserve(r, packets))
        return false;
    batch_open_reserved(b, r, packets);
    return true;
}

SHZ_FORCE_INLINE uint32_t *batch_slot(PacketBatch *b)
{
    uint32_t *dst = (uint32_t *)__builtin_assume_aligned((void *)b->cur, 32);
    b->cur += SHINE_PACKET_ALIGN;
    return dst;
}

// Store the last queue address in *r->cursor, or advance r->writer->dest past
// the slots taken. Unused packets reserved from max_packets are not returned.
SHZ_FORCE_INLINE void batch_end(PacketBatch *b, Renderer *r)
{
    if (__builtin_expect(r->cursor != NULL, 1)) {
        *r->cursor = (uint32_t)(b->cur - SHINE_PACKET_ALIGN);
        return;
    }
    if (b->stream.direct_ta) {
        b->stream.sq = (uint32_t *)b->cur;
        r->writer->dest = shine_sq_cursor(&b->stream);
        return;
    }
    shine_sq_finish(&b->stream);
    r->writer->dest = (uint8_t *)r->writer->dest + (b->cur - b->start_cur);
}

// A sprite tint lives outside the four material words and can force a new header.
SHZ_FORCE_INLINE bool header_matches(const Renderer *r, const uint32_t words[4], uint32_t color)
{
    const uint32_t *b = r->header;
    return words[0] == b[0] && words[1] == b[1] &&
           words[2] == b[2] && words[3] == b[3] &&
           r->header_color == color;
}

SHZ_FORCE_INLINE unsigned bind_cost(const Renderer *r, const ShineMaterial *material)
{
    return header_matches(r, material->header, 0) ? 0u : 1u;
}

SHZ_FORCE_INLINE void batch_header(PacketBatch *b, const uint32_t words[4], uint32_t color)
{
    (void)shine_sq_emit_header_color(batch_slot(b), words[0], words[1],
                                     words[2], words[3], color);
}

SHZ_FORCE_INLINE void batch_header_state(PacketBatch *b, Renderer *r,
                                         const uint32_t words[4], uint32_t color)
{
    batch_header(b, words, color);
    for (unsigned i = 0; i < 4; ++i)
        r->header[i] = words[i];
    r->header_color = color;
    ++r->stats.headers;
}

SHZ_FORCE_INLINE void batch_bind(PacketBatch *b, Renderer *r, const ShineMaterial *material)
{
    batch_header_state(b, r, material->header, 0u);
}

SHZ_FORCE_INLINE void batch_vtx(PacketBatch *b, uint32_t command,
                                float x, float y, float depth,
                                float u, float v, uint32_t argb)
{
    (void)shine_sq_emit_vtx(batch_slot(b), command, x, y, depth, u, v, argb);
}

SHZ_FORCE_INLINE void batch_vtx_offset(PacketBatch *b, uint32_t command,
                                       float x, float y, float depth,
                                       float u, float v,
                                       uint32_t argb, uint32_t oargb)
{
    (void)shine_sq_emit_vtx_offset(batch_slot(b), command, x, y, depth,
                                   u, v, argb, oargb);
}

SHZ_FORCE_INLINE void batch_projected(PacketBatch *b, const ShineProjected *p, uint32_t cmd)
{
    uint32_t *out = batch_slot(b);
#ifdef __sh__
    // Skip view Z between Y and reciprocal Z. The paired stores then
    // fill the packet backwards, leaving the first word for the command.
    const uint8_t *s = (const uint8_t *)__builtin_assume_aligned(p, 32);
    uint32_t *d = out + 8;
    __asm__ volatile(
        "fmov.s @%[s]+, fr2\n\t"
        "fmov.s @%[s]+, fr4\n\t"
        "add    #4, %[s]\n\t"
        "fmov.s @%[s]+, fr5\n\t"
        "fschg\n\t"
        "fmov.d @%[s]+, dr6\n\t"
        "fmov.d @%[s]+, dr0\n\t"
        "mov.l  %[cmd], @(0, %[out])\n\t"
        "fmov.d dr0, @-%[d]\n\t"
        "fmov.d dr6, @-%[d]\n\t"
        "fmov.d dr4, @-%[d]\n\t"
        "fschg\n\t"
        "fmov.s fr2, @-%[d]\n\t"
        "pref   @%[out]"
        : [s] "+&r"(s), [d] "+&r"(d), "=m"(*(uint32_t (*)[8])out)
        : [out] "r"(out), [cmd] "r"(cmd), "m"(*p)
        : "fr0", "fr1", "fr2", "fr4", "fr5", "fr6", "fr7");
#else
    (void)shine_sq_emit_vtx_offset(out, cmd, p->point.x, p->point.y,
                                   p->point.inverse_z, p->u, p->v,
                                   p->argb, p->oargb);
#endif
}

#ifdef SHINE_OCRAM
// Shared 6,688-byte OCRAM overlay owned by one active draw at a time.
extern ShineWorkspace shine_ocram_work;
#endif

// The most faces an index array can hold. Their packet count fits in a size_t.
#define SHINE_SHADOW_MAX_FACES (SIZE_MAX / (3 * sizeof(uint16_t)))

// Single sprites use the same UV precision test and quad fallback as batches.
void shine_emit_sprite(Renderer *renderer, const ShineMaterial *material, ShineSprite sprite);
// Shared workspace is exclusive from projection through the last strip emit.
// Match renderer->view to the projection when clipping. Strips must hold valid
// indices into the current projection; emission stops on writer exhaustion.
ShineWorkspace *shine_active_workspace(void);
void shine_emit_workspace_strips(Renderer *renderer, const ShineMaterial *material,
                                 const uint8_t *strips, unsigned bytes);

// The cells that one stage draw selects.
typedef struct {
    const uint16_t *cells;
    unsigned count;
    unsigned lists; // 1 << ShineWorldList for each list the cells use
} StageSlice;

// Select the given cells, or those in view when explicit_cells is false.
// A camera that sees nothing succeeds with no lists. An invalid view or cell
// list fails and leaves *slice, the stamp and the statistics alone.
// slice->cells stays valid until the next preparation. It is the caller's own
// array if that is longer than the stage's cell count.
// Nonzero frame_id reuses the cached view and stamp within one unchanged picture.
// A failure there keeps the preparation that the picture's queued draws need.
// Success there leaves nothing for shine_emit_stage_prepared, because the caller
// can reuse its array as soon as the frame has copied it.
bool shine_stage_prepare_frame(ShineStage *stage, const ShineView *view,
                               uint32_t frame_id, const uint16_t *cells,
                               size_t cell_count, bool explicit_cells,
                               StageSlice *slice);
void shine_emit_stage_slice(ShinePvr *pvr, ShineStage *stage,
                            const StageSlice *slice, ShineList list);

#endif
