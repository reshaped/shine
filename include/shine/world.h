#ifndef SHINE_WORLD_H
#define SHINE_WORLD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sh4zam/shz_matrix.h>
#include <shine/project.h>
#include <shine/pvr/occluder.h>
#include <shine/pvr/sq.h>
#include <shine/pvr/wall.h>

#ifdef __cplusplus
extern "C" {
#endif

// SHNW stores static positions in world space. Each block shares up to
// 128 positions across strips, with color and UVs per corner. Visible cells
// select blocks by polygon list. A picture stamp deduplicates shared blocks.
// Files use native little-endian binary32 floats and byte offsets from start.

#define SHINE_WORLD_MAGIC   0x574e4853u // "SHNW" little-endian
#define SHINE_WORLD_VERSION 1u

enum {
    SHINE_WORLD_MAX_POS = 128,
    SHINE_WORLD_LISTS   = 3 // 0 = OP (SOLID), 1 = PT (PUNCH), 2 = TR (BLENDED)
};

typedef enum {
    SHINE_WLIST_OPAQUE = 0,
    SHINE_WLIST_PUNCH  = 1,
    SHINE_WLIST_TRANS  = 2
} ShineWorldList;

// Block and material flags
enum {
    SHINE_WFLAG_TEXTURED       = 1u << 0,
    SHINE_WFLAG_UV16           = 1u << 1, // Packed UVs, including compact corners
    SHINE_WFLAG_DOUBLE_SIDED   = 1u << 2,
    SHINE_WFLAG_FLAT           = 1u << 3,
    SHINE_WFLAG_RECEIVE_SHADOW = 1u << 4, // Receives dynamic modifier volumes
    SHINE_WFLAG_NO_FOG         = 1u << 5,
    SHINE_WFLAG_HAS_CONE       = 1u << 6,
    SHINE_WFLAG_PLAIN          = 1u << 7  // Untextured (ignores UVs)
};

// Extended corner encoding (stored in ShineWorldBlock.corner_mode low byte;
// optional block hints occupy bit 8+). SHINE_CORNER_UV32 with SHINE_WFLAG_UV16
// selects 12-byte ShineWorldCorner16. Nonzero modes require SHINE_WFLAG_UV16.
typedef enum {
    SHINE_CORNER_UV32   = 0, // 16-byte ShineWorldCorner32, or Corner16 with WFLAG_UV16
    SHINE_CORNER_UV16   = 1, // 12-byte ShineWorldCorner16 (ARGB8888 + packed UV16)
    SHINE_CORNER_COMPACT = 2, // ShineWorldCorner8 with RGB565
    SHINE_CORNER_INDEXED = 3  // ShineWorldCorner8 with palette index in rgb565.
                              // Followed by uint32_t count, then count ARGB8888 words.
} ShineCornerMode;

enum {
    SHINE_CORNER_MODE_MASK = 0xffu,
    SHINE_BLOCK_NO_WALL    = 0x100u, // Block has no tall opaque 4-corner occluder quad
    SHINE_BLOCK_EXTENTS    = 0x200u, // axis holds conservative half-extents instead of a cone
    SHINE_BLOCK_LINEAR     = 0x400u, // corner i reads position i, no repeated indices
    SHINE_BLOCK_NO_GROUND  = 0x800u, // Skip search for extrusion occluders
    // The high halfword selects the depth at which an on-screen center
    // suffices for a whole-block submission. Zero uses all side planes.
    SHINE_BLOCK_WHOLE      = 1u << 16,
    SHINE_BLOCK_WHOLE_FAR  = 2u << 16
};

// Corner flag and packed position-offset bits
enum {
    SHINE_CORNER_POS_MASK  = 0x07f0u, // bits 4..10 = pos_index * 16 (0..127)
    SHINE_CORNER_POS_SHIFT = 4u,
    SHINE_CORNER_EOL       = 0x1000u, // cmd = 0xe0000000u | ((uint32_t)flags << 16)
    SHINE_CORNER_NO_GROUND = 0x2000u, // Skip triangle ending here in receiver search
    SHINE_WORLD_NO_TEX     = 0xffffu  // Sentinel for untextured group or fallback slot
};

// Unique world-space position (12 bytes).
typedef struct {
    float x, y, z;
} ShineWorldPos;

// Compact pre-lit RGB565 + UV16 strip corner (8 bytes, four per SH-4 cache line).
// Bits 4..10 hold the position index. Bit 12 ends the strip and bit 13 marks NO_GROUND.
typedef struct {
    uint16_t pos_flags;
    uint16_t rgb565;
    uint32_t uv16;
} ShineWorldCorner8;

// Pre-lit, shadow-baked UV16 strip corner (12 bytes).
// pos_offset is pos_index * 16 (pre-scaled byte offset into ShineScreenPos).
typedef struct {
    uint16_t pos_offset;
    uint16_t flags;
    uint32_t uv16;
    uint32_t argb;
} ShineWorldCorner16;

// Pre-lit, shadow-baked float-UV strip corner (16 bytes, 2 per cache line).
typedef struct {
    uint16_t pos_offset;
    uint16_t flags;
    float u, v;
    uint32_t argb;
} ShineWorldCorner32;

// Compiled 32-byte material template. Texture binding fills TSP UV-size bits
// and TCW. Standalone callers can build headers with shine_material().
typedef struct {
    uint32_t pcw;       // Complete PCW word including list, UV16, shadow, and gouraud
    uint32_t isp;       // Complete ISP word (incl. depth, cull, UV16, texture)
    uint32_t tsp_base;  // TSP word with blend/clamp/flip/filter/fog (UV size masked out)
    uint32_t tcw_init;  // Initial TCW (0 for game-bound textures, or baked TCW)
    uint16_t tex_group; // Game texture group ID (SHINE_WORLD_NO_TEX = untextured)
    uint16_t tex_slot;  // Texture slot ID (SHINE_WORLD_NO_TEX falls back to tex_index)
    uint16_t tex_index; // Texture ordinal inside the slot
    uint8_t  list;      // ShineWorldList
    uint8_t  flags;     // SHINE_WFLAG_*
    uint32_t reserved[2];   // Pad the SHNW material record to one cache line.
} ShineWorldMaterialDesc;

// Live resolved 4-word PVR2 header (16 bytes -> 2 per cache line).
typedef struct {
    uint32_t pcw, isp, tsp, tcw;
} ShinePvrHeader;

// Spatial world block (64 bytes = 2 cache lines).
// First cache line holds bounds + counts + material for fast rejection.
// Second cache line holds normal cone + stream offsets.
typedef struct {
    float low[3], high[3];
    uint16_t pos_count, corner_count;
    uint16_t material;
    uint8_t  list, flags;
    // Second cache line (offset 32):
    uint32_t pos_offset;    // Byte offset from blob start to ShineWorldPos[]
    uint32_t corner_offset; // Byte offset from blob start to ShineWorldCorner8/16/32[]
    float axis[3];          // Normal axis or baked XYZ half-extents
    float tan_sq;           // tan^2(cone_half_angle); used with SHINE_WFLAG_HAS_CONE
    float r_over_cos;       // bounding radius / cos(cone_half_angle)
    uint32_t corner_mode;   // ShineCornerMode plus optional high-bit hints
} ShineWorldBlock;

// Per-cell ordered block reference spans for each PVR2 list (24 bytes).
typedef struct {
    uint32_t first[SHINE_WORLD_LISTS];
    uint16_t count[SHINE_WORLD_LISTS];
    uint16_t variant;       // 0 = primary cell, nonzero = alternate or LOD cell
    uint32_t reserved;      // A fine cell can store SHINE_STAGE_LOD_TAG | coarse_id.
} ShineWorldCell;

// SHNW binary file header (64 bytes = 2 cache lines).
typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t total_bytes;
    uint32_t flags;
    uint32_t block_count;
    uint32_t material_count;
    uint32_t cell_count;
    uint32_t ref_count;
    uint32_t blocks_offset;
    uint32_t materials_offset;
    uint32_t cells_offset;
    uint32_t refs_offset;
    uint32_t data_offset;   // Advisory stream start offset; not validated at open
    uint32_t reserved[3];   // Pad the SHNW header to two cache lines.
} ShineWorldHeader;

// Per-draw statistics for profiling and host verification.
typedef struct {
    unsigned blocks_tested;
    unsigned blocks_deduped;
    unsigned blocks_frustum_culled;
    unsigned blocks_cone_culled;
    unsigned blocks_drawn;
    unsigned positions_transformed;
    unsigned corners_emitted;
    unsigned triangles_clipped;
    unsigned headers_emitted;
    unsigned lists_full; // Incomplete calls. Committed blocks remain stamped.
} ShineWorldStats;

// Runtime handle for an open SHNW world scene. All buffers are caller-owned.
typedef struct {
    const uint8_t *blob;
    const ShineWorldBlock *blocks;
    const ShineWorldMaterialDesc *material_descs;
    const ShineWorldCell *cells;
    const uint16_t *refs;
    uint32_t block_count;
    uint32_t material_count;
    uint32_t cell_count;
    uint32_t ref_count;
    ShinePvrHeader *headers; // Caller-owned array[material_count] of live PVR headers
    uint16_t *stamps;        // Caller-owned array[block_count] for per-picture dedup
    uint16_t frame_stamp;
} ShineWorldScene;

// Projection parameters for the active camera. Choose world units so
// each projected depth, including near_z, squares to a normal float.
// The SH-4 uses FSRRA(z*z) for positive depths. Keep projected coordinates
// within the PowerVR's input range, including corners outside the viewport.
// The renderer clips individual edges only at the near plane.
typedef struct {
    float scale_x, scale_y;
    float cx, cy;
    float near_z;
    float width, height;
    // World-space eye position for normal-cone culling.
    // When has_eye is false, view_mtx must be rigid (-R^T * t).
    float eye_x, eye_y, eye_z;
    bool  has_eye;
    // Active clip plane check: reject blocks entirely past max_depth (> near_z).
    float max_depth;
} ShineWorldView;

typedef struct {
    float a, b, c, d;
    uint8_t px, py, pz, pad0;
    uint8_t nx, ny, nz, pad1;
} ShineWorldPlane;

// A world can change its lighting without rewriting the corners.
// The corner supplies alpha. Only the low 24 bits of rgb are used.
// Textured blocks add offset after texturing. Plain blocks ignore it.
typedef struct {
    uint32_t rgb, offset;
} ShineWorldShade;

typedef struct __attribute__((aligned(8))) {
    shz_mat4x4_t scaled_mtx;
    ShineWorldPlane planes[6];
    // Rows 0..4 store absolute plane normals. Lane 3 holds near Z or a side slope.
    // Row 5 holds the two inscribed viewport slopes and two whole-block depth limits.
    float abs_planes[6][4];
    unsigned plane_count;
    unsigned active_planes; // Optional reject plane mask; near safety stays mandatory.
    float eye_x, eye_y, eye_z;
    float cx, cy, rx, by, near_z, inv_near_z;
    float wall_span_k;
    // Limits for the signed side-plane test on near-crossing strips.
    // A negative coordinate limit disables rejection for this view.
    float cut_limit, cut_depth, cut_threshold;
    ShineWorldView view;
    ShineOccluder *occluders;
    unsigned *occluder_count;
    unsigned occluder_capacity;
    float occluder_exit_y;
    ShinePvrWall *wall;
    const ShineWorldShade *shades;
    unsigned shade_count;
} ShineWorldFrame;

// Prepare frustum planes, eye, and scaled XMTRX once per camera view.
// Prepared draws reload XMTRX from frame->scaled_mtx on entry.
bool shine_world_frame_prepare(ShineWorldFrame *frame, const shz_mat4x4_t *view_mtx,
                               const ShineWorldView *view);

// Set the table after shine_world_frame_prepare, which clears it on success.
// The frame borrows shades through the last draw. Pass NULL or a count of
// zero to use the corners' own colors again.
//
// For 12- and 16-byte corners, bits 0..11 of argb select the shade and bits
// 24..31 supply alpha. Bits 12..23 are ignored. An index outside the table
// selects shade zero. Compact corners ignore the table.
void shine_world_frame_set_shades(ShineWorldFrame *frame,
                                  const ShineWorldShade *shades, unsigned count);

// Record selected two-sided opaque surfaces crossing exit_y to trim
// shadow extrusions.
void shine_world_frame_collect_occluders(ShineWorldFrame *frame,
                                         ShineOccluder *occluders,
                                         unsigned *count, unsigned capacity,
                                         float exit_y);

// Cull blocks hidden behind wall. Two-sided opaque quads can extend the
// wall if they write depth and have no user clip.
void shine_world_frame_set_wall(ShineWorldFrame *frame, ShinePvrWall *wall);

// Draw a prepared frame without cross-call header deduplication.
// Follows the shared draw, budget, stamp, and scratch contract on _ex.
void *shine_world_scene_draw_prepared(ShineWorldScene *scene, const ShineWorldFrame *frame,
                                      const uint16_t *cell_ids, unsigned cell_count,
                                      ShineWorldList list, void *dest, bool direct_ta,
                                      unsigned max_packets, ShineWorldStats *stats);

// Stream visible blocks for one prepared view and PowerVR2 list.
// Call shine_world_scene_begin before the first list. dest must be 32-byte
// aligned. On SH-4 this reloads XMTRX and binds QACR0/1.
//
// active_header must be NULL, zeroed for a fresh list, or the last header
// on that list. Reset it when switching lists.
// max_packets is a hard limit including headers. Pass UINT32_MAX for TA.
// Incomplete draws increment stats->lists_full and roll back the first
// skipped block's stamp. Retry with a zeroed or valid active_header.
// A stamp covers one view, binding set, and set of destinations. Calls
// share projection scratch and must not overlap. Returns shine_sq_cursor.
void *shine_world_scene_draw_ex(ShineWorldScene *scene, const ShineWorldFrame *frame,
                                const uint16_t *cell_ids, unsigned cell_count,
                                ShineWorldList list, void *dest, bool direct_ta,
                                unsigned max_packets, ShinePvrHeader *active_header,
                                ShineWorldStats *stats);

// Callback to resolve one material descriptor into a live 4-word PVR2 header.
// Return false if the texture is not currently resident (block will be skipped).
typedef bool (*ShineResolveMaterial)(void *ctx, const ShineWorldMaterialDesc *desc,
                                     ShinePvrHeader *out);

// Open a 4-byte-aligned, little-endian SHNW file in place. Capacities are
// element counts. Keep blob immutable and all buffers disjoint through draw.
// Validation failure leaves the scene and both arrays unchanged.
bool shine_world_scene_open_sized(ShineWorldScene *scene, const void *blob, size_t size,
                                  ShinePvrHeader *headers, size_t header_count,
                                  uint16_t *stamps, size_t stamp_count);

// For callers that have already checked the header against their directory.
// Provide at least material_count headers and block_count stamps.
bool shine_world_scene_open(ShineWorldScene *scene, const void *blob, size_t size,
                            ShinePvrHeader *headers, uint16_t *stamps);

// Resolve materials through the callback. Returns the bound count.
// Unresolved or invalid entries clear pcw to zero so draws skip them.
unsigned shine_world_scene_bind(ShineWorldScene *scene,
                                ShineResolveMaterial resolve, void *ctx);

// Call before the first draw and once per new picture. Keep the same stamp
// when retrying a full list so already submitted blocks stay skipped.
// The stamp array clears only when the 16-bit counter wraps.
void shine_world_scene_begin(ShineWorldScene *scene);

// Prepare view_mtx and call shine_world_scene_draw_prepared.
// view_mtx is the +Z-forward world->view matrix. See draw_ex for contract.
void *shine_world_scene_draw(ShineWorldScene *scene,
                             const shz_mat4x4_t *view_mtx,
                             const ShineWorldView *view,
                             const uint16_t *cell_ids, unsigned cell_count,
                             ShineWorldList list,
                             void *dest, bool direct_ta,
                             unsigned max_packets,
                             ShineWorldStats *stats);

#ifdef __cplusplus
}
#endif
#endif
