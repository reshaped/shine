#ifndef SHINE_WORLD_H
#define SHINE_WORLD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sh4zam/shz_matrix.h>
#include <shine/floats.h>
#include <shine/project.h>
#include <shine/pvr/occluder.h>
#include <shine/pvr/sq.h>
#include <shine/pvr/wall.h>

#ifdef __cplusplus
extern "C" {
#endif

// An SHNW file is a static level in world space. Cells list the blocks to
// draw, for each polygon list. Cells can share a block, and a stamp keeps it
// from being drawn twice in a picture. A block's strips share up to 128
// positions. Values are little-endian. Offsets are bytes from the start of the
// file.

#define SHINE_WORLD_MAGIC   0x574e4853u // "SHNW" little-endian
#define SHINE_WORLD_VERSION 1u

enum {
    SHINE_WORLD_MAX_POS = 128,
    SHINE_WORLD_LISTS   = 3 // one per ShineWorldList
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

// The corner type, in the low byte of corner_mode. Every mode but the first
// needs SHINE_WFLAG_UV16.
typedef enum {
    SHINE_CORNER_UV32   = 0, // ShineWorldCorner32, or ShineWorldCorner16 with SHINE_WFLAG_UV16
    SHINE_CORNER_UV16   = 1, // 12-byte ShineWorldCorner16 (ARGB8888 + packed UV16)
    SHINE_CORNER_COMPACT = 2, // ShineWorldCorner8 with RGB565
    SHINE_CORNER_INDEXED = 3  // ShineWorldCorner8 with palette index in rgb565.
                              // Followed by uint32_t count, then count ARGB8888 words.
} ShineCornerMode;

enum {
    SHINE_CORNER_MODE_MASK = 0xffu,
    SHINE_BLOCK_NO_WALL    = 0x100u, // no quad for shine_world_frame_set_wall to use
    SHINE_BLOCK_EXTENTS    = 0x200u, // axis is half the box's size, rounded up, not a cone
    SHINE_BLOCK_LINEAR     = 0x400u, // corner i reads position i, no repeated indices
    SHINE_BLOCK_NO_GROUND  = 0x800u, // nothing for shine_world_frame_collect_occluders
    // Past a depth set by the high 16 bits, a block whose center is on screen
    // is sent whole, without a test of its sides. Zero always tests them.
    SHINE_BLOCK_WHOLE      = 1u << 16,
    SHINE_BLOCK_WHOLE_FAR  = 2u << 16
};

// Corner flag and packed position-offset bits
enum {
    SHINE_CORNER_POS_MASK  = 0x07f0u, // the position's index times 16, its byte offset in ShineScreenPos[]
    SHINE_CORNER_POS_SHIFT = 4u,
    SHINE_CORNER_EOL       = 0x1000u, // cmd = 0xe0000000u | ((uint32_t)flags << 16)
    SHINE_CORNER_NO_GROUND = 0x2000u, // the triangle that ends here is no occluder
    SHINE_WORLD_NO_TEX     = 0xffffu  // tex_group: no texture. tex_slot: use tex_index.
};

// Unique world-space position (12 bytes).
typedef struct {
    float x, y, z;
} ShineWorldPos;

// Compact pre-lit RGB565 + UV16 strip corner (8 bytes, four per SH-4 cache line).
typedef struct {
    uint16_t pos_flags;
    uint16_t rgb565;
    uint32_t uv16;
} ShineWorldCorner8;

// Pre-lit, shadow-baked UV16 strip corner (12 bytes).
typedef struct {
    uint16_t pos_offset; // as SHINE_CORNER_POS_MASK
    uint16_t flags;
    uint32_t uv16;
    uint32_t argb;
} ShineWorldCorner16;

// Pre-lit, shadow-baked float-UV strip corner (16 bytes, 2 per cache line).
typedef struct {
    uint16_t pos_offset; // as SHINE_CORNER_POS_MASK
    uint16_t flags;
    float u, v;
    uint32_t argb;
} ShineWorldCorner32;

// A material as baked. Binding a texture adds its size to TSP and sets TCW.
typedef struct {
    uint32_t pcw;       // Complete PCW word including list, UV16, shadow, and gouraud
    uint32_t isp;       // Complete ISP word (incl. depth, cull, UV16, texture)
    uint32_t tsp_base;  // TSP word with blend/clamp/flip/filter/fog (UV size masked out)
    uint32_t tcw_init;  // 0 until a texture is bound, unless baked
    uint16_t tex_group; // your own texture group, or SHINE_WORLD_NO_TEX
    uint16_t tex_slot;  // your own texture slot, or SHINE_WORLD_NO_TEX to use tex_index
    uint16_t tex_index; // Texture ordinal inside the slot
    uint8_t  list;      // ShineWorldList
    uint8_t  flags;     // SHINE_WFLAG_*
    uint32_t reserved[2];   // Pad the SHNW material record to one cache line.
} ShineWorldMaterialDesc;

// A material's polygon header with its texture bound.
typedef struct {
    uint32_t pcw, isp, tsp, tcw;
} ShinePvrHeader;

// Strips with one material, in two cache lines.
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

// Where a cell's blocks start in refs, and how many there are, for each list.
typedef struct {
    uint32_t first[SHINE_WORLD_LISTS];
    uint16_t count[SHINE_WORLD_LISTS];
    uint16_t variant;       // 0 = primary cell, nonzero = alternate or LOD cell
    uint32_t reserved;      // SHINE_STAGE_LOD_TAG | its coarse cell in a fine cell, otherwise yours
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

// Draws add to these.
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
    unsigned lists_full; // draws that ran out of room
} ShineWorldStats;

// An open file. It borrows blob, headers and stamps.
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
    ShinePvrHeader *headers; // one per material
    uint16_t *stamps;        // one per block
    uint16_t frame_stamp;
} ShineWorldScene;

// Projection parameters for the active camera. Keep depths, near_z included,
// where z * z is a normal float, because the SH-4 divides with FSRRA(z * z).
// Keep projected coordinates within the PowerVR's input range, including
// corners outside the viewport. The renderer clips individual edges only at
// the near plane.
typedef struct {
    float scale_x, scale_y;
    float cx, cy;
    float near_z;
    float width, height;
    // World-space eye position for normal-cone culling. With has_eye false, it
    // comes from view_mtx, which must then be rigid.
    float eye_x, eye_y, eye_z;
    bool  has_eye;
    // Skip blocks wholly past this depth, if it is more than near_z.
    float max_depth;
} ShineWorldView;

typedef struct {
    float a, b, c, d;
    uint8_t px, py, pz, pad0;
    uint8_t nx, ny, nz, pad1;
} ShineWorldPlane;

// Colors that corners can select instead of their own. See
// shine_world_frame_set_shades. Only the low 24 bits of rgb are used. offset
// is added after the texture, so untextured blocks ignore it.
typedef struct {
    uint32_t rgb, offset;
} ShineWorldShade;

// One view, prepared for drawing by shine_world_frame_prepare.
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

// Prepare a view for shine_world_scene_draw_prepared and
// shine_world_scene_draw_ex, which set XMTRX themselves.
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

// Have draws record the opaque surfaces that cross screen row exit_y, for
// shine_pvr_trim_extrusion. Only two-sided ones count. Draws append them at
// *count, so set it to zero first. The frame borrows occluders and count
// through the last draw.
void shine_world_frame_collect_occluders(ShineWorldFrame *frame,
                                         ShineOccluder *occluders,
                                         unsigned *count, unsigned capacity,
                                         float exit_y)
    SHINE_TAKES_FLOATS(shine_world_frame_collect_occluders);

// Cull blocks hidden behind wall. Two-sided opaque quads can extend the
// wall if they write depth and have no user clip.
void shine_world_frame_set_wall(ShineWorldFrame *frame, ShinePvrWall *wall);

// shine_world_scene_draw_ex without an active_header, so each call sends its
// first header again.
void *shine_world_scene_draw_prepared(ShineWorldScene *scene, const ShineWorldFrame *frame,
                                      const uint16_t *cell_ids, unsigned cell_count,
                                      ShineWorldList list, void *dest, bool direct_ta,
                                      unsigned max_packets, ShineWorldStats *stats);

// Stream visible blocks for one prepared view and PowerVR2 list.
// Call shine_world_scene_begin before the first list. dest must be 32-byte
// aligned. On SH-4 this reloads XMTRX and binds QACR0/1.
//
// active_header must be NULL, zeroed for a fresh list, or the last header on
// that list. Reset it when switching lists.
//
// max_packets counts headers too. Pass UINT32_MAX for the TA. A draw that runs
// out of room adds one to stats->lists_full, and calling it again continues
// where it stopped. Before a new view, new textures or a second copy of the
// picture, call shine_world_scene_begin again. Calls share scratch space, so
// finish one before the next. Draws add to *stats, so clear it first, or pass
// NULL. Returns where the next packet goes.
void *shine_world_scene_draw_ex(ShineWorldScene *scene, const ShineWorldFrame *frame,
                                const uint16_t *cell_ids, unsigned cell_count,
                                ShineWorldList list, void *dest, bool direct_ta,
                                unsigned max_packets, ShinePvrHeader *active_header,
                                ShineWorldStats *stats);

// Write the header for desc to *out. Return false while its texture isn't
// loaded, and draws skip its blocks until the next bind. Keep the culling of
// desc->isp. A block baked with a normal cone is skipped from behind even if
// its header is two-sided.
typedef bool (*ShineResolveMaterial)(void *ctx, const ShineWorldMaterialDesc *desc,
                                     ShinePvrHeader *out);

// Open a 4-byte-aligned, little-endian SHNW file in place. Capacities are
// element counts. Keep blob immutable and all buffers disjoint through draw.
// Validation failure leaves the scene and both arrays unchanged.
bool shine_world_scene_open_sized(ShineWorldScene *scene, const void *blob, size_t size,
                                  ShinePvrHeader *headers, size_t header_count,
                                  uint16_t *stamps, size_t stamp_count);

// As above, but it doesn't check the arrays' sizes. Give it the file's
// material_count headers and block_count stamps.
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

// shine_world_frame_prepare and shine_world_scene_draw_prepared in one call.
// view_mtx takes the world to view space, +Z ahead.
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
