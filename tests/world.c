// A RAM writer lets tests inspect stage packets in Tile Accelerator submission order.
#include <stdalign.h>
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <shine/pvr/uv16.h>
#include <shine/pvr/header.h>
#include <shine/shadow_field.h>
#include <shine/world.h>

static bool approx(float a, float b, float eps)
{
    return fabsf(a - b) <= eps;
}

static bool test_resolve(void *ctx, const ShineWorldMaterialDesc *desc,
                         ShinePvrHeader *out)
{
    (void)ctx;
    out->pcw = desc->pcw;
    out->isp = desc->isp;
    out->tsp = desc->tsp_base | (3u << 3) | 3u;
    out->tcw = 0x1000u + desc->tex_index;
    return true;
}

static void test_uv16(void)
{
    uint32_t packed = shine_uv16_pack(0.5f, 0.25f);
    float u = 0, v = 0;
    shine_uv16_unpack(packed, &u, &v);
    assert(u == 0.5f && v == 0.25f);
    assert(shine_uv16_lossless(0.5f, 0.25f));
    assert(shine_uv16_lossless(1.0f / 256.0f, -3.5f));

    packed = shine_uv16_pack(0.33333334f, 0.6666667f);
    shine_uv16_unpack(packed, &u, &v);
    assert(approx(u, 1.0f / 3.0f, 0.004f));
    assert(approx(v, 2.0f / 3.0f, 0.004f));
}

typedef struct {
    ShineWorldHeader hdr;
    ShineWorldMaterialDesc mats[2];
    ShineWorldBlock blocks[4];
    ShineWorldCell cells[2];
    uint16_t refs[6];
    uint16_t pad;
    ShineWorldPos pos0[3];
    ShineWorldCorner16 c0[3];
    ShineWorldPos pos1[3];
    ShineWorldCorner32 c1[3];
    ShineWorldPos pos2[3];
    ShineWorldCorner16 c2[3];
    ShineWorldPos pos3[3];
    ShineWorldCorner16 c3[3];
} TestBlob;

static void build_test_blob(TestBlob *b)
{
    memset(b, 0, sizeof(*b));
    b->hdr.magic = SHINE_WORLD_MAGIC;
    b->hdr.version = SHINE_WORLD_VERSION;
    b->hdr.total_bytes = sizeof(*b);
    b->hdr.block_count = 4;
    b->hdr.material_count = 2;
    b->hdr.cell_count = 2;
    b->hdr.ref_count = 6;
    b->hdr.blocks_offset = (uint32_t)offsetof(TestBlob, blocks);
    b->hdr.materials_offset = (uint32_t)offsetof(TestBlob, mats);
    b->hdr.cells_offset = (uint32_t)offsetof(TestBlob, cells);
    b->hdr.refs_offset = (uint32_t)offsetof(TestBlob, refs);
    b->hdr.data_offset = (uint32_t)offsetof(TestBlob, pos0);

    // Material 0: OP, UV16 textured
    b->mats[0].pcw = 0x8080000bu;
    b->mats[0].isp = 0x22c00000u;
    b->mats[0].tsp_base = 0x22800000u;
    b->mats[0].tex_index = 1;
    b->mats[0].list = SHINE_WLIST_OPAQUE;
    b->mats[0].flags = SHINE_WFLAG_TEXTURED | SHINE_WFLAG_UV16;

    // Material 1: OP, UV32 textured
    b->mats[1].pcw = 0x8080000au;
    b->mats[1].isp = 0x22800000u;
    b->mats[1].tsp_base = 0x22800000u;
    b->mats[1].tex_index = 2;
    b->mats[1].list = SHINE_WLIST_OPAQUE;
    b->mats[1].flags = SHINE_WFLAG_TEXTURED;

    // Block 0: In front of camera at z=10, facing camera (-Z normal). UV16.
    b->pos0[0] = (ShineWorldPos){-1.0f, -1.0f, 10.0f};
    b->pos0[1] = (ShineWorldPos){ 1.0f, -1.0f, 10.0f};
    b->pos0[2] = (ShineWorldPos){ 0.0f,  1.0f, 10.0f};
    b->c0[0] = (ShineWorldCorner16){0, 0, shine_uv16_pack(0.0f, 0.0f), 0xff804020u};
    b->c0[1] = (ShineWorldCorner16){16, 0, shine_uv16_pack(1.0f, 0.0f), 0xff804020u};
    b->c0[2] = (ShineWorldCorner16){32, SHINE_CORNER_EOL, shine_uv16_pack(0.5f, 1.0f), 0xff804020u};
    b->blocks[0] = (ShineWorldBlock){
        .low = {-1.0f, -1.0f, 10.0f}, .high = {1.0f, 1.0f, 10.0f},
        .pos_count = 3, .corner_count = 3, .material = 0,
        .list = SHINE_WLIST_OPAQUE, .flags = SHINE_WFLAG_TEXTURED | SHINE_WFLAG_UV16 | SHINE_WFLAG_HAS_CONE,
        .pos_offset = (uint32_t)offsetof(TestBlob, pos0),
        .corner_offset = (uint32_t)offsetof(TestBlob, c0),
        .axis = {0.0f, 0.0f, -1.0f}, .tan_sq = 0.0f, .r_over_cos = 1.5f
    };

    // Block 1: Crosses near plane (z=0.5 behind near_z=1.0, two verts at z=3.0 -> clipped quad!). UV32.
    b->pos1[0] = (ShineWorldPos){-1.0f, 0.0f, 3.0f};
    b->pos1[1] = (ShineWorldPos){ 1.0f, 0.0f, 3.0f};
    b->pos1[2] = (ShineWorldPos){ 0.0f, 1.0f, 0.5f};
    b->c1[0] = (ShineWorldCorner32){0, 0, 0.0f, 0.0f, 0xffffffffu};
    b->c1[1] = (ShineWorldCorner32){16, 0, 1.0f, 0.0f, 0xffffffffu};
    b->c1[2] = (ShineWorldCorner32){32, SHINE_CORNER_EOL, 0.5f, 1.0f, 0xff000000u};
    b->blocks[1] = (ShineWorldBlock){
        .low = {-1.0f, 0.0f, 0.5f}, .high = {1.0f, 1.0f, 3.0f},
        .pos_count = 3, .corner_count = 3, .material = 1,
        .list = SHINE_WLIST_OPAQUE, .flags = SHINE_WFLAG_TEXTURED,
        .pos_offset = (uint32_t)offsetof(TestBlob, pos1),
        .corner_offset = (uint32_t)offsetof(TestBlob, c1),
        .axis = {0.0f, 0.0f, 0.0f}, .tan_sq = -1.0f, .r_over_cos = 0.0f
    };

    // Block 2: Off-frustum (way to the right at x=500, z=10) -> frustum culled.
    b->pos2[0] = (ShineWorldPos){500.0f, 0.0f, 10.0f};
    b->pos2[1] = (ShineWorldPos){501.0f, 0.0f, 10.0f};
    b->pos2[2] = (ShineWorldPos){500.5f, 1.0f, 10.0f};
    memcpy(b->c2, b->c0, sizeof(b->c2));
    b->blocks[2] = (ShineWorldBlock){
        .low = {500.0f, 0.0f, 10.0f}, .high = {501.0f, 1.0f, 10.0f},
        .pos_count = 3, .corner_count = 3, .material = 0,
        .list = SHINE_WLIST_OPAQUE, .flags = SHINE_WFLAG_TEXTURED | SHINE_WFLAG_UV16,
        .pos_offset = (uint32_t)offsetof(TestBlob, pos2),
        .corner_offset = (uint32_t)offsetof(TestBlob, c2),
        .axis = {0.0f, 0.0f, 0.0f}, .tan_sq = -1.0f, .r_over_cos = 0.0f
    };

    // Block 3: Inside frustum at z=20, normal cone points +Z away from eye.
    b->pos3[0] = (ShineWorldPos){-1.0f, -1.0f, 20.0f};
    b->pos3[1] = (ShineWorldPos){ 1.0f, -1.0f, 20.0f};
    b->pos3[2] = (ShineWorldPos){ 0.0f,  1.0f, 20.0f};
    memcpy(b->c3, b->c0, sizeof(b->c3));
    b->blocks[3] = (ShineWorldBlock){
        .low = {-1.0f, -1.0f, 20.0f}, .high = {1.0f, 1.0f, 20.0f},
        .pos_count = 3, .corner_count = 3, .material = 0,
        .list = SHINE_WLIST_OPAQUE, .flags = SHINE_WFLAG_TEXTURED | SHINE_WFLAG_UV16 | SHINE_WFLAG_HAS_CONE,
        .pos_offset = (uint32_t)offsetof(TestBlob, pos3),
        .corner_offset = (uint32_t)offsetof(TestBlob, c3),
        .axis = {0.0f, 0.0f, 1.0f}, .tan_sq = 0.25f, .r_over_cos = 2.0f
    };

    // Cell 0 holds {0, 1, 2, 3}. Cell 1 repeats {0, 3} to test deduplication.
    b->refs[0] = 0; b->refs[1] = 1; b->refs[2] = 2; b->refs[3] = 3;
    b->refs[4] = 0; b->refs[5] = 3;
    b->cells[0].first[SHINE_WLIST_OPAQUE] = 0;
    b->cells[0].count[SHINE_WLIST_OPAQUE] = 4;
    b->cells[1].first[SHINE_WLIST_OPAQUE] = 4;
    b->cells[1].count[SHINE_WLIST_OPAQUE] = 2;
}

static void test_world_draw(void)
{
    TestBlob blob;
    build_test_blob(&blob);

    ShinePvrHeader headers[2];
    uint16_t stamps[4];
    ShineWorldScene scene;

    // Reject geometry with bad bounds or headers mismatched to the vertex format.
    uint32_t nan_bits = 0x7fc00000;
    memcpy(&blob.pos0[0].z, &nan_bits, sizeof nan_bits);
    assert(!shine_world_scene_open(&scene, &blob, sizeof blob, headers, stamps));
    blob.pos0[0].z = -1;
    assert(!shine_world_scene_open(&scene, &blob, sizeof blob, headers, stamps));
    blob.pos0[0].z = 10;
    blob.mats[0].isp ^= 1u << 22;
    assert(!shine_world_scene_open(&scene, &blob, sizeof blob, headers, stamps));
    blob.mats[0].isp ^= 1u << 22;
    blob.mats[0].pcw ^= 2u << 24;
    assert(!shine_world_scene_open(&scene, &blob, sizeof blob, headers, stamps));
    blob.mats[0].pcw ^= 2u << 24;

    // Bad magic rejected
    blob.hdr.magic = 0x12345678u;
    assert(!shine_world_scene_open(&scene, &blob, sizeof(blob), headers, stamps));
    blob.hdr.magic = SHINE_WORLD_MAGIC;

    // Truncated rejected
    assert(!shine_world_scene_open(&scene, &blob, sizeof(blob) - 1, headers, stamps));

    // Reject position offsets outside the projection scratchpad, stray
    // command bits, short strips and unfinished strips before submission.
    blob.c0[1].pos_offset = 48;
    assert(!shine_world_scene_open(&scene, &blob, sizeof(blob), headers, stamps));
    blob.c0[1].pos_offset = 16;
    blob.c0[1].flags = 1;
    assert(!shine_world_scene_open(&scene, &blob, sizeof(blob), headers, stamps));
    blob.c0[1].flags = SHINE_CORNER_EOL;
    assert(!shine_world_scene_open(&scene, &blob, sizeof(blob), headers, stamps));
    blob.c0[1].flags = blob.c0[2].flags = 0;
    assert(!shine_world_scene_open(&scene, &blob, sizeof(blob), headers, stamps));
    blob.c0[2].flags = SHINE_CORNER_EOL;

    // A failed open must leave caller-owned storage untouched.
    memset(headers, 0xaa, sizeof headers);
    memset(stamps, 0xcc, sizeof stamps);
    assert(!shine_world_scene_open_sized(&scene, &blob, sizeof blob, headers, 1, stamps, 4));
    assert(!shine_world_scene_open_sized(&scene, &blob, sizeof blob, headers, 2, stamps, 3));
    blob.mats[0].list = SHINE_WLIST_PUNCH;
    assert(!shine_world_scene_open_sized(&scene, &blob, sizeof blob, headers, 2, stamps, 4));
    assert(headers[0].pcw == 0xaaaaaaaau && stamps[0] == 0xccccu);
    blob.mats[0].list = SHINE_WLIST_OPAQUE;
    assert(shine_world_scene_open_sized(&scene, &blob, sizeof blob, headers, 2, stamps, 4));

    // Valid blob opens and binds
    assert(shine_world_scene_open(&scene, &blob, sizeof(blob), headers, stamps));
    assert(shine_world_scene_bind(&scene, test_resolve, NULL) == 2);

    shz_mat4x4_t identity;
    shz_mat4x4_init_identity(&identity);
    ShineWorldView view = {
        .scale_x = 320.0f, .scale_y = -240.0f,
        .cx = 320.0f, .cy = 240.0f,
        .near_z = 1.0f,
        .width = 640.0f, .height = 480.0f,
        .has_eye = false, .max_depth = 1000.0f
    };

    uint32_t out_buf[256] __attribute__((aligned(32)));
    memset(out_buf, 0, sizeof(out_buf));

    shine_world_scene_begin(&scene);
    uint16_t cells[2] = {0, 1};
    ShineWorldStats stats = {0};
    uint32_t *end = (uint32_t *)shine_world_scene_draw(
        &scene, &identity, &view, cells, 2, SHINE_WLIST_OPAQUE,
        out_buf, false, 32, &stats);

    // 4 blocks tested, 2 deduped, 1 frustum-culled, and 1 cone-culled.
    // Block 0 emits 1 header + 3 corners; Block 1 clips to 1 header + 4 corners.
    // Total output is 9 packets (72 words).
    assert(stats.blocks_tested == 4);
    assert(stats.blocks_deduped == 2);
    assert(stats.blocks_frustum_culled == 1);
    assert(stats.blocks_cone_culled == 1);
    assert(stats.blocks_drawn == 2);
    assert(stats.headers_emitted == 2);
    assert(stats.corners_emitted == 7);
    assert(stats.triangles_clipped == 1);
    assert((size_t)(end - out_buf) == 9u * 8u);


    // Check Block 0 header and first projected UV16 vertex at (288, 264, 0.1).
    assert(out_buf[0] == blob.mats[0].pcw);
    assert(out_buf[3] == 0x1001u);
    assert(out_buf[8] == SHINE_PVR_VERTEX);
    float vx, vy, vz;
    memcpy(&vx, &out_buf[9], 4);
    memcpy(&vy, &out_buf[10], 4);
    memcpy(&vz, &out_buf[11], 4);
    assert(approx(vx, 288.0f, 0.01f));
    assert(approx(vy, 264.0f, 0.01f));
    assert(approx(vz, 0.1f, 1e-4f));
    assert(out_buf[12] == shine_uv16_pack(0.0f, 0.0f));
    assert(out_buf[14] == 0xff804020u);
    // Third vertex is EOL
    assert(out_buf[24] == SHINE_PVR_EOL);

    // Verify Block 1 clipped quad last vertex is EOL and sits on near plane (inv_z = 1.0)
    assert(out_buf[32] == blob.mats[1].pcw);
    assert(out_buf[64] == SHINE_PVR_EOL);
    memcpy(&vz, &out_buf[67], 4);
    assert(approx(vz, 1.0f, 1e-4f));

    for (unsigned room = 0; room <= 17; ++room) {
        shine_world_scene_begin(&scene);
        ShineWorldStats trial = {0};
        memset(out_buf, 0xcd, sizeof out_buf);
        uint32_t *next = shine_world_scene_draw(&scene, &identity, &view, cells, 2,
            SHINE_WLIST_OPAQUE, out_buf, false, room, &trial);
        assert(next == out_buf + (room < 4 ? 0 : room < 9 ? 4 : 9) * 8);
        assert(*next == 0xcdcdcdcdu && trial.lists_full == (room < 9));
        next = shine_world_scene_draw(&scene, &identity, &view, cells, 2,
            SHINE_WLIST_OPAQUE, next, false, room < 4 ? 9 : 5, &trial);
        assert(next == out_buf + 9 * 8 && trial.blocks_drawn == 2);
    }

    // The UV16 strip and clipped UV32 triangle share a shade table. The strip
    // keeps each corner's alpha. At the cut, the packed offset color lies
    // between the two table values.
    ShineWorldFrame frame;
    const ShineWorldShade shades[] = {
        {0x00402010u, 0x00606060u}, {0xff123456u, 0x00112233u}
    };
    blob.c0[0].argb = 0x7faaa001u;
    blob.c1[2].argb = 0xff000001u;
    assert(shine_world_frame_prepare(&frame, &identity, &view));
    shine_world_frame_set_shades(&frame, shades, 2);
    shine_world_scene_begin(&scene);
    end = shine_world_scene_draw_prepared(&scene, &frame, cells, 2,
        SHINE_WLIST_OPAQUE, out_buf, false, 9, NULL);
    assert(end == out_buf + 9 * 8);
    assert(out_buf[0] == (blob.mats[0].pcw | SHINE_PCW_OFFSET));
    assert(out_buf[1] == (blob.mats[0].isp | SHINE_ISP_OFFSET));
    assert(out_buf[14] == 0x7f123456u && out_buf[15] == 0x00112233u);
    assert(out_buf[22] == 0xff402010u && out_buf[23] == 0x00606060u);
    assert(out_buf[32] == (blob.mats[1].pcw | SHINE_PCW_OFFSET));
    assert(out_buf[71] > 0x00112233u && out_buf[71] < 0x00606060u);
    assert(shine_world_frame_prepare(&frame, &identity, &view));
    assert(!frame.shades && !frame.shade_count);

    // Test SHINE_CORNER_COMPACT (8-byte RGB565 + UV16) directly on Block 0
    ShineWorldCorner8 c8[3] = {
        {0,  0xf800u, shine_uv16_pack(0.0f, 0.0f)}, // pure red -> 0xffff0000
        {16, 0x07e0u, shine_uv16_pack(1.0f, 0.0f)}, // pure green -> 0xff00ff00
        {32 | SHINE_CORNER_EOL, 0x001fu, shine_uv16_pack(0.5f, 1.0f)}, // pure blue -> 0xff0000ff
    };
    memcpy(blob.c0, c8, sizeof(c8));
    blob.blocks[0].corner_mode = SHINE_CORNER_COMPACT;
    assert(shine_world_scene_open(&scene, &blob, sizeof(blob), headers, stamps));
    assert(shine_world_scene_bind(&scene, test_resolve, NULL) == 2);
    shine_world_scene_begin(&scene);
    memset(out_buf, 0, sizeof(out_buf));
    uint16_t only0[1] = {0};
    ShineWorldStats cstats = {0};
    shine_world_scene_draw(&scene, &identity, &view, only0, 1, SHINE_WLIST_OPAQUE,
                           out_buf, false, 32, &cstats);
    assert(cstats.blocks_drawn == 2);
    assert(out_buf[14] == 0xffff0000u);
    assert(out_buf[22] == 0xff00ff00u);
    assert(out_buf[30] == 0xff0000ffu);
    assert(out_buf[24] == SHINE_PVR_EOL);
}

static void test_shadow_field(void)
{
    // The box is the cube [0, 10]^3. The planes stop it at x = 8.
    const ShineShadowPlane planes[6] = {
        {-1, 0, 0,  0}, { 1, 0, 0,  -8},
        { 0,-1, 0,  0}, { 0, 1, 0, -10},
        { 0, 0,-1,  0}, { 0, 0, 1, -10},
    };
    const ShineShadowHull hull = {
        .low = {0, 0, 0}, .high = {10, 10, 10},
        .first_plane = 0, .plane_count = 6
    };
    const ShineShadowField field = {&hull, planes, 1};
    assert(shine_shadow_field_test(&field, 5.0f, 5.0f, 5.0f));
    assert(!shine_shadow_field_test(&field, 9.0f, 5.0f, 5.0f));
    assert(!shine_shadow_field_test(&field, -0.1f, 5.0f, 5.0f));
    assert(!shine_shadow_field_test(&field, 10.1f, 5.0f, 5.0f));
}

static void test_obj(const char *path)
{
    FILE *file = fopen(path, "rb");
    uint32_t data[256];
    assert(file);
    size_t bytes = fread(data, 1, sizeof data, file);
    assert(feof(file) && !ferror(file));
    fclose(file);

    ShinePvrHeader header;
    uint16_t stamp;
    ShineWorldScene scene;
    const ShineWorldHeader *h = (const void *)data;
    assert(bytes >= sizeof *h && h->block_count == 1 && h->material_count == 1);
    assert(shine_world_scene_open(&scene, data, bytes, &header, &stamp));
    assert(scene.cell_count == 1 && scene.blocks[0].corner_count == 3);
}

enum { N = 64 };
typedef struct {
    ShineWorldHeader h;
    ShineWorldBlock b;
    ShineWorldMaterialDesc m;
    ShineWorldCell c;
    ShineWorldPos pos[N];
    union {
        ShineWorldCorner16 uv[N];
        struct {
            ShineWorldCorner8 indexed[N];
            uint32_t count, palette[2];
        };
    };
    uint16_t ref;
} Blob;

static void test_outside_crossings(Blob x, const shz_mat4x4_t *camera,
                                   const ShineWorldView *view)
{
    // Leave the box intersecting the view so the strip test must decide.
    // The third vertex is behind the eye. A side reject must not consume
    // a header, even during a tight capacity check.
    x.b.pos_count = x.b.corner_count = 3;
    x.uv[2].flags = SHINE_CORNER_EOL;
    x.b.low[0] = x.b.low[1] = -100000.0f;
    x.b.high[0] = x.b.high[1] = 100000.0f;
    x.b.low[2] = -1;
    x.b.high[2] = 2;
    for (unsigned side = 0; side < 4; ++side) {
        float sign = (side & 1) ? -1.0f : 1.0f;
        for (unsigned variant = 0; variant < 4; ++variant) {
            float a = sign * 5, b = sign * 6;
            if (variant == 1) b = -a;         // reaches the viewport
            if (variant == 2) a = sign * 2.0001f; // within guard band
            if (variant == 3) b = sign * 99999;   // extreme coordinates
            for (unsigned i = 0; i < 3; ++i) {
                float major = i == 2 ? b : a;
                float minor = i == 0 ? -.25f : .25f;
                x.pos[i] = (ShineWorldPos){side & 2 ? minor : major,
                                           side & 2 ? major : minor,
                                           i == 2 ? -1 : 2};
            }
            ShineWorldScene scene;
            ShinePvrHeader header;
            uint16_t stamp, cell = 0;
            assert(shine_world_scene_open_sized(&scene, &x, sizeof x, &header,
                                                1, &stamp, 1));
            shine_world_scene_begin(&scene);
            ShineWorldStats stats = {0};
            alignas(32) uint32_t out[6 * 8] = {0};
            void *end = shine_world_scene_draw(&scene, camera, view, &cell, 1,
                            SHINE_WLIST_OPAQUE, out, false, variant ? 5 : 0, &stats);
            assert(end == out + (variant ? 5 * 8 : 0));
            assert(stats.triangles_clipped == (variant != 0));
            assert(!stats.lists_full && out[5 * 8] == 0);
        }
    }
}

static void test_crossing_run(void) {
    const unsigned flags = SHINE_WFLAG_TEXTURED | SHINE_WFLAG_UV16;
    Blob x = {
        .h = {.magic=SHINE_WORLD_MAGIC, .version=SHINE_WORLD_VERSION,
              .total_bytes=sizeof(Blob), .block_count=1, .material_count=1,
              .cell_count=1, .ref_count=1, .blocks_offset=offsetof(Blob,b),
              .materials_offset=offsetof(Blob,m), .cells_offset=offsetof(Blob,c),
              .refs_offset=offsetof(Blob,ref), .data_offset=offsetof(Blob,pos)},
        .b = {.low={-1,-1,.5f}, .high={1,1,3}, .pos_count=N, .corner_count=N,
              .flags=flags, .corner_mode=SHINE_CORNER_UV16,
              .pos_offset=offsetof(Blob,pos), .corner_offset=offsetof(Blob,uv)},
        .m = {.pcw=0x8080000b, .isp=0x82c00000, .flags=flags},
        .c = {.count={1}}
    };
    for (unsigned i=0; i<N; ++i) {
        x.pos[i] = (ShineWorldPos){(float)i/N-.5f, i%2 ? -.25f : .25f, 3};
        x.uv[i] = (ShineWorldCorner16){16*i, i+1 == N ? SHINE_CORNER_EOL : 0,
                                        0x3f003f00, 0xffffffff};
    }
    shz_mat4x4_t camera;
    shz_mat4x4_init_identity(&camera);
    ShineWorldView view = {.scale_x=320, .scale_y=-240, .cx=320, .cy=240,
                           .near_z=1, .width=640, .height=480};
    test_outside_crossings(x, &camera, &view);
    // At this depth the fraction from either far vertex rounds to one.
    // Both intersections still have distinct screen coordinates.
    {
        Blob y = x;
        y.b.pos_count = y.b.corner_count = 3;
        y.b.low[0] = -0x1p29f;
        y.b.high[0] = 0x1p29f;
        y.b.high[2] = 0x1p30f;
        y.pos[0] = (ShineWorldPos){-0x1p29f, 0, 0x1p30f};
        y.pos[1] = (ShineWorldPos){ 0x1p29f, 0, 0x1p30f};
        y.pos[2] = (ShineWorldPos){0, .5f, .5f};
        y.uv[2].flags = SHINE_CORNER_EOL;
        ShineWorldScene scene;
        ShinePvrHeader header;
        uint16_t stamp, cell = 0;
        assert(shine_world_scene_open_sized(&scene, &y, sizeof y, &header, 1, &stamp, 1));
        shine_world_scene_begin(&scene);
        alignas(32) uint32_t out[5 * 8] = {0};
        assert(shine_world_scene_draw(&scene, &camera, &view, &cell, 1,
                 SHINE_WLIST_OPAQUE, out, false, 5, NULL) == out + 5 * 8);
        float x0, x1;
        memcpy(&x0, out + 3 * 8 + 1, sizeof x0);
        memcpy(&x1, out + 4 * 8 + 1, sizeof x1);
        assert(approx(x0, 240, .01f) && approx(x1, 400, .01f));
    }
    // Extents must bound both endpoints including projection slack. The
    // old form remains valid when the block has a normal cone instead.
    {
        Blob y = x;
        ShineWorldScene scene;
        ShinePvrHeader header;
        uint16_t stamp, cell = 0;
        y.b.corner_mode |= SHINE_BLOCK_EXTENTS | SHINE_BLOCK_LINEAR;
        y.b.axis[0] = y.b.axis[1] = 1.0f + 0x1p-21f;
        y.b.axis[2] = 1.25f * (1.0f + 0x1p-21f);
        assert(shine_world_scene_open_sized(&scene, &y, sizeof y, &header, 1, &stamp, 1));
        Blob huge = y;
        huge.b.low[0] = huge.b.high[0] = 0x1p127f;
        for (unsigned i = 0; i < huge.b.pos_count; ++i)
            huge.pos[i].x = huge.b.low[0];
        assert(!shine_world_scene_open_sized(&scene, &huge, sizeof huge, &header, 1, &stamp, 1));
        y.b.corner_mode |= SHINE_BLOCK_WHOLE;
        assert(!shine_world_scene_open_sized(&scene, &y, sizeof y, &header, 1, &stamp, 1));
        y.b.corner_mode |= SHINE_BLOCK_NO_WALL | SHINE_BLOCK_WHOLE_FAR;
        assert(!shine_world_scene_open_sized(&scene, &y, sizeof y, &header, 1, &stamp, 1));
        y.b.corner_mode &= ~SHINE_BLOCK_WHOLE;
        assert(shine_world_scene_open_sized(&scene, &y, sizeof y, &header, 1, &stamp, 1));
        y.b.corner_mode |= SHINE_BLOCK_WHOLE;
        y.b.corner_mode &= ~SHINE_BLOCK_WHOLE_FAR;
        assert(shine_world_scene_open_sized(&scene, &y, sizeof y, &header, 1, &stamp, 1));
        shine_world_scene_begin(&scene);
        alignas(32) uint32_t out[65 * 8] = {0};
        assert(shine_world_scene_draw(&scene, &camera, &view, &cell, 1,
                 SHINE_WLIST_OPAQUE, out, false, 65, NULL) == out + 65 * 8);
        y.uv[1].pos_offset = 0;
        assert(!shine_world_scene_open_sized(&scene, &y, sizeof y, &header, 1, &stamp, 1));
        y.uv[1].pos_offset = 16;
        y.b.flags |= SHINE_WFLAG_HAS_CONE;
        assert(!shine_world_scene_open_sized(&scene, &y, sizeof y, &header, 1, &stamp, 1));
        y.b.flags &= ~SHINE_WFLAG_HAS_CONE;
        y.b.axis[1] = 1.0f;
        assert(!shine_world_scene_open_sized(&scene, &y, sizeof y, &header, 1, &stamp, 1));
        uint32_t nan_bits = 0x7fc00000u;
        memcpy(y.b.axis + 1, &nan_bits, sizeof nan_bits);
        assert(!shine_world_scene_open_sized(&scene, &y, sizeof y, &header, 1, &stamp, 1));
    }
    for (unsigned i=0; i<4; ++i) {
        if (i == 1) x.pos[N-1].z = .5f;
        ShineWorldScene scene;
        ShinePvrHeader header;
        uint16_t stamp, cell=0;
        ShineWorldStats stats={0};
        alignas(32) uint32_t out[512*8]={0};
        assert(shine_world_scene_open_sized(&scene,&x,sizeof x,&header,1,&stamp,1));
        shine_world_scene_begin(&scene);
        void *end = shine_world_scene_draw(&scene,&camera,&view,&cell,1,
                       SHINE_WLIST_OPAQUE,out,false,i==3 ? 67 : i==2 ? 68 : 512,&stats);
        size_t packets = ((unsigned char *)end - (unsigned char *)out)/32;
        assert(packets == (i == 3 ? 0 : i ? 68 : 65));
        assert(stats.lists_full == (i == 3));
        assert(stats.triangles_clipped == (i == 1 || i == 2));
        assert(packets == stats.headers_emitted + stats.corners_emitted);
        if (stats.lists_full) assert(end == out && out[0] == 0);
    }
    x.b.corner_mode = SHINE_CORNER_INDEXED;
    x.b.flags = x.m.flags = flags | SHINE_WFLAG_FLAT;
    x.m.pcw &= ~2u;
    x.m.isp &= ~(1u << 23);
    x.count = 2;
    x.palette[0] = 0xff778899;
    x.palette[1] = 0x40556677;
    for (unsigned i = 0; i < N; ++i)
        x.indexed[i] = (ShineWorldCorner8){16*i | (i+1 == N ? SHINE_CORNER_EOL : 0),
                                          i+1 == N, 0x3f003f00};
    ShineWorldScene scene;
    ShinePvrHeader header;
    uint16_t stamp, cell = 0;
    x.count = 1;
    assert(!shine_world_scene_open_sized(&scene, &x, sizeof x, &header, 1, &stamp, 1));
    x.count = 2;
    assert(shine_world_scene_open_sized(&scene, &x, sizeof x, &header, 1, &stamp, 1));
    alignas(32) uint32_t packets[68*8] = {0};
    ShineWorldFrame frame;
    assert(shine_world_frame_prepare(&frame, &camera, &view));
    shine_world_scene_begin(&scene);
    assert(shine_world_scene_draw_prepared(&scene, &frame, &cell, 1, SHINE_WLIST_OPAQUE,
           packets, false, 68, NULL) == packets + 68*8);
    for (unsigned i = 1; i < 68; ++i)
        assert(packets[8*i+6] == x.palette[i >= 64]);
    // Verify direct unindexed XYZ bypass (pos_count == corner_count == 3),
    // cross-call active_header deduplication, and road-occluder collection.
    TestBlob dblob;
    build_test_blob(&dblob);
    dblob.mats[1].isp = (6u << 29) | 0x02800000u; // GEQUAL depth-writing road
    ShineWorldScene dscene;
    ShinePvrHeader dheaders[2];
    uint16_t dstamps[4];
    assert(shine_world_scene_open(&dscene, &dblob, sizeof dblob, dheaders, dstamps));
    assert(shine_world_scene_bind(&dscene, test_resolve, NULL) == 2);

    ShineWorldView dview = {
        .scale_x = 320.0f, .scale_y = -240.0f,
        .cx = 320.0f, .cy = 240.0f,
        .near_z = 1.0f, .width = 640.0f, .height = 480.0f
    };
    shz_mat4x4_t did;
    shz_mat4x4_init_identity(&did);
    ShineWorldFrame dframe;
    assert(shine_world_frame_prepare(&dframe, &did, &dview));
    ShineOccluder occs[8];
    unsigned occ_count = 0;
    shine_world_frame_collect_occluders(&dframe, occs, &occ_count, 8, 180.0f);

    alignas(32) uint32_t dbuf[128] = {0};
    ShinePvrHeader active_hdr = dheaders[0]; // Pre-load Block 0 header
    uint16_t c0_id = 0;
    ShineWorldStats dstats = {0};
    shine_world_scene_begin(&dscene);
    uint32_t *dend = (uint32_t *)shine_world_scene_draw_ex(
        &dscene, &dframe, &c0_id, 1, SHINE_WLIST_OPAQUE,
        dbuf, false, 16, &active_hdr, &dstats);
    // Block 0 shares active_hdr, emitting 1 header instead of 2.
    // Block 1 crosses near_z=1.0 and enters occs[].
    assert(dstats.headers_emitted == 1);
    assert(dstats.corners_emitted == 7);
    assert((size_t)(dend - dbuf) == 8u * 8u);
    assert(occ_count == 1);

    // Ground hints affect only the candidate search, including triangles
    // that produce two clipped pieces. They must never change the PCW.
    for (unsigned kind = 0; kind < 2; ++kind) {
        alignas(32) uint32_t repeat[128] = {0};
        build_test_blob(&dblob);
        dblob.mats[1].isp = (6u << 29) | 0x02800000u;
        dblob.c0[0].flags |= SHINE_CORNER_NO_GROUND;
        dblob.c0[2].flags |= SHINE_CORNER_NO_GROUND;
        if (kind == 0)
            dblob.c1[2].flags |= SHINE_CORNER_NO_GROUND;
        else
            dblob.blocks[1].corner_mode |= SHINE_BLOCK_NO_GROUND;
        assert(shine_world_scene_open(&dscene, &dblob, sizeof dblob, dheaders, dstamps));
        assert(shine_world_scene_bind(&dscene, test_resolve, NULL) == 2);
        active_hdr = dheaders[0];
        occ_count = 0;
        shine_world_scene_begin(&dscene);
        assert(shine_world_scene_draw_ex(&dscene, &dframe, &c0_id, 1,
                SHINE_WLIST_OPAQUE, repeat, false, 16, &active_hdr, NULL) == repeat + 64);
        assert(occ_count == 0);
        assert(!memcmp(dbuf, repeat, sizeof dbuf));
    }
}

static void test_wall_occlusion(void)
{
    typedef struct {
        ShineWorldHeader hdr;
        ShineWorldMaterialDesc mats[2];
        ShineWorldBlock blocks[4];
        ShineWorldCell cell;
        uint16_t refs[4];
        ShineWorldPos wpos[4];
        ShineWorldCorner16 wc[4];
        ShineWorldPos bpos[3];
        ShineWorldCorner16 bc[3];
        ShineWorldPos fpos[3];
        ShineWorldCorner16 fc[3];
    } WallBlob;

    WallBlob wb;
    memset(&wb, 0, sizeof wb);
    wb.hdr.magic = SHINE_WORLD_MAGIC;
    wb.hdr.version = SHINE_WORLD_VERSION;
    wb.hdr.total_bytes = sizeof wb;
    wb.hdr.block_count = 4;
    wb.hdr.material_count = 2;
    wb.hdr.cell_count = 1;
    wb.hdr.ref_count = 4;
    wb.hdr.blocks_offset = (uint32_t)offsetof(WallBlob, blocks);
    wb.hdr.materials_offset = (uint32_t)offsetof(WallBlob, mats);
    wb.hdr.cells_offset = (uint32_t)offsetof(WallBlob, cell);
    wb.hdr.refs_offset = (uint32_t)offsetof(WallBlob, refs);
    wb.hdr.data_offset = (uint32_t)offsetof(WallBlob, wpos);

    const unsigned flags = SHINE_WFLAG_TEXTURED | SHINE_WFLAG_UV16;
    // Mat 0: Opaque GEQUAL (6 << 29), CullSmall (1 << 27), ZWrite enabled
    wb.mats[0].pcw = 0x8080000bu;
    wb.mats[0].isp = (6u << 29) | (1u << 27) | 0x02c00000u;
    wb.mats[0].flags = flags;
    // Mat 1: Opaque ALWAYS (7 << 29) -> never occluded by depth wall
    wb.mats[1].pcw = 0x8080000bu;
    wb.mats[1].isp = (7u << 29) | (1u << 27) | 0x02c00000u;
    wb.mats[1].flags = flags;

    // Z-order quad strip spanning [-3.5, 3.5] x [-2.5, 2.5] at z = 4.
    wb.wpos[0] = (ShineWorldPos){-3.5f,  2.5f, 4.0f};
    wb.wpos[1] = (ShineWorldPos){ 3.5f,  2.5f, 4.0f};
    wb.wpos[2] = (ShineWorldPos){-3.5f, -2.5f, 4.0f};
    wb.wpos[3] = (ShineWorldPos){ 3.5f, -2.5f, 4.0f};
    for (unsigned i = 0; i < 4; ++i)
        wb.wc[i] = (ShineWorldCorner16){16u * i, i == 3 ? SHINE_CORNER_EOL : 0, 0, ~0u};
    wb.blocks[0] = (ShineWorldBlock){
        .low = {-3.5f, -2.5f, 4.0f}, .high = {3.5f, 2.5f, 4.0f},
        .pos_count = 4, .corner_count = 4, .material = 0,
        .flags = flags, .corner_mode = SHINE_CORNER_UV16,
        .pos_offset = (uint32_t)offsetof(WallBlob, wpos),
        .corner_offset = (uint32_t)offsetof(WallBlob, wc),
        .tan_sq = -1.0f
    };

    // Block 1: Behind wall at z=20 (GEQUAL) -> occluded.
    wb.bpos[0] = (ShineWorldPos){-1.0f, -1.0f, 20.0f};
    wb.bpos[1] = (ShineWorldPos){ 1.0f, -1.0f, 20.0f};
    wb.bpos[2] = (ShineWorldPos){ 0.0f,  1.0f, 20.0f};
    for (unsigned i = 0; i < 3; ++i)
        wb.bc[i] = (ShineWorldCorner16){16u * i, i == 2 ? SHINE_CORNER_EOL : 0, 0, ~0u};
    wb.blocks[1] = (ShineWorldBlock){
        .low = {-1.0f, -1.0f, 20.0f}, .high = {1.0f, 1.0f, 20.0f},
        .pos_count = 3, .corner_count = 3, .material = 0,
        .flags = flags, .corner_mode = SHINE_CORNER_UV16,
        .pos_offset = (uint32_t)offsetof(WallBlob, bpos),
        .corner_offset = (uint32_t)offsetof(WallBlob, bc),
        .tan_sq = -1.0f
    };

    // Block 2: In front of wall at z=2 -> drawn.
    wb.fpos[0] = (ShineWorldPos){-0.5f, -0.5f, 2.0f};
    wb.fpos[1] = (ShineWorldPos){ 0.5f, -0.5f, 2.0f};
    wb.fpos[2] = (ShineWorldPos){ 0.0f,  0.5f, 2.0f};
    memcpy(wb.fc, wb.bc, sizeof wb.fc);
    wb.blocks[2] = (ShineWorldBlock){
        .low = {-0.5f, -0.5f, 2.0f}, .high = {0.5f, 0.5f, 2.0f},
        .pos_count = 3, .corner_count = 3, .material = 0,
        .flags = flags, .corner_mode = SHINE_CORNER_UV16,
        .pos_offset = (uint32_t)offsetof(WallBlob, fpos),
        .corner_offset = (uint32_t)offsetof(WallBlob, fc),
        .tan_sq = -1.0f
    };

    // Block 3: Behind wall at z=20, ALWAYS depth test -> drawn.
    wb.blocks[3] = wb.blocks[1];
    wb.blocks[3].material = 1;

    wb.refs[0] = 0; wb.refs[1] = 1; wb.refs[2] = 2; wb.refs[3] = 3;
    wb.cell.count[SHINE_WLIST_OPAQUE] = 4;

    ShineWorldScene scene;
    ShinePvrHeader headers[2];
    uint16_t stamps[4], cid = 0;
    assert(shine_world_scene_open(&scene, &wb, sizeof wb, headers, stamps));
    assert(shine_world_scene_bind(&scene, test_resolve, NULL) == 2);

    shz_mat4x4_t id;
    shz_mat4x4_init_identity(&id);
    ShineWorldView view = {
        .scale_x = 320.0f, .scale_y = -240.0f,
        .cx = 320.0f, .cy = 240.0f,
        .near_z = 1.0f, .width = 640.0f, .height = 480.0f
    };
    ShineWorldFrame frame;
    assert(shine_world_frame_prepare(&frame, &id, &view));
    ShinePvrWall wall = {0};
    shine_world_frame_set_wall(&frame, &wall);

    alignas(32) uint32_t out[128] = {0};
    ShineWorldStats stats = {0};
    shine_world_scene_begin(&scene);
    shine_world_scene_draw_prepared(&scene, &frame, &cid, 1, SHINE_WLIST_OPAQUE,
                                    out, false, 16, &stats);
    assert(wall.area > 640.0f * 480.0f * 0.5f);
    assert(stats.blocks_tested == 4);
    assert(stats.blocks_frustum_culled == 1);
    assert(stats.blocks_drawn == 3);
    assert(stats.corners_emitted == 10);

    // Off-center principal point (cx=160, cy=240 on 640x480).
    // A wall over x in [0, 400] leaves the right edge open, so x=500 survives.
    ShinePvrWall off_wall = {0};
    shine_pvr_wall_offer(&off_wall,
                         shz_vec3_init(-8.0f, -8.0f, 0.25f),
                         shz_vec3_init(404.0f, -8.0f, 0.25f),
                         shz_vec3_init(-8.0f, 488.0f, 0.25f),
                         shz_vec3_init(404.0f, 488.0f, 0.25f),
                         640.0f, 480.0f);
    assert(off_wall.area > 0.0f);
    assert((off_wall.closed_edges & 2u) == 0u); // right edge < 640 is open
    shz_xmtrx_init_identity();
    const ShineProjection off_proj = {320.0f, -240.0f, 160.0f, 240.0f};
    // x_view = 10.625 at z = 10 projects to x = 500 (visible).
    const float vis_lo[3] = {10.5f, -0.1f, 10.0f};
    const float vis_hi[3] = {10.75f, 0.1f, 10.2f};
    assert(!shine_pvr_wall_hides(&off_wall, vis_lo, vis_hi, &off_proj));
    // x_view = 0.2 at z = 10 projects to x = 166.4 inside [0, 396] (hidden).
    const float hid_lo[3] = {0.1f, -0.1f, 10.0f};
    const float hid_hi[3] = {0.3f,  0.1f, 10.2f};
    assert(shine_pvr_wall_hides(&off_wall, hid_lo, hid_hi, &off_proj));

    // Prepared ShineWorldFrame must reload its scaled camera matrix into XMTRX
    // even if intervening model/sprite draws overwrite XMTRX.
    shz_mat4x4_t bogus;
    shz_mat4x4_init_translation(&bogus, 999.0f, -777.0f, 555.0f);
    shz_xmtrx_load_4x4(&bogus);
    ShinePvrWall wall2 = {0};
    shine_world_frame_set_wall(&frame, &wall2);
    alignas(32) uint32_t out2[128] = {0};
    ShineWorldStats stats2 = {0};
    shine_world_scene_begin(&scene);
    shine_world_scene_draw_prepared(&scene, &frame, &cid, 1, SHINE_WLIST_OPAQUE,
                                    out2, false, 16, &stats2);
    assert(stats2.corners_emitted == 10);
    assert(memcmp(out, out2, (stats2.headers_emitted + stats2.corners_emitted) * 32u) == 0);

    // A user clip can expose geometry behind the apparent wall.
    headers[0].pcw |= 2u << 16;
    wall2 = (ShinePvrWall){0};
    ShineWorldStats clipped = {0};
    shine_world_scene_begin(&scene);
    shine_world_scene_draw_prepared(&scene, &frame, &cid, 1, SHINE_WLIST_OPAQUE,
                                    out2, false, 16, &clipped);
    assert(wall2.area == 0.0f && clipped.blocks_drawn == 4);
    headers[0].pcw &= ~SHINE_PCW_USER_CLIP;

    // Misaligned destination buffer must report lists_full and write 0 bytes.
    ShineWorldStats bad_stats = {0};
    shine_world_scene_begin(&scene);
    void *bad_ret = shine_world_scene_draw_prepared(&scene, &frame, &cid, 1,
                                                    SHINE_WLIST_OPAQUE,
                                                    (uint8_t *)out2 + 4, false,
                                                    16, &bad_stats);
    assert(bad_ret == (uint8_t *)out2 + 4 && bad_stats.lists_full == 1);
}

// A single opaque, textured triangle that faces both ways.
typedef struct {
    ShineWorldHeader hdr;
    ShineWorldMaterialDesc mat;
    ShineWorldBlock block;
    ShineWorldCell cell;
    uint16_t ref;
    uint16_t pad;
    ShineWorldPos pos[3];
    ShineWorldCorner32 c[3];
} OneBlockBlob;

static void build_one_block(OneBlockBlob *b, ShineWorldPos p0, ShineWorldPos p1,
                            ShineWorldPos p2)
{
    memset(b, 0, sizeof *b);
    b->hdr = (ShineWorldHeader){
        .magic = SHINE_WORLD_MAGIC, .version = SHINE_WORLD_VERSION,
        .total_bytes = sizeof *b, .block_count = 1, .material_count = 1,
        .cell_count = 1, .ref_count = 1,
        .blocks_offset = (uint32_t)offsetof(OneBlockBlob, block),
        .materials_offset = (uint32_t)offsetof(OneBlockBlob, mat),
        .cells_offset = (uint32_t)offsetof(OneBlockBlob, cell),
        .refs_offset = (uint32_t)offsetof(OneBlockBlob, ref),
        .data_offset = (uint32_t)offsetof(OneBlockBlob, pos)
    };
    b->mat = (ShineWorldMaterialDesc){
        .pcw = 0x8080000au, .isp = 0x82800000u, .tsp_base = 0x22800000u,
        .tex_index = 1, .list = SHINE_WLIST_OPAQUE, .flags = SHINE_WFLAG_TEXTURED
    };
    b->block = (ShineWorldBlock){
        .low = {fminf(p0.x, fminf(p1.x, p2.x)), fminf(p0.y, fminf(p1.y, p2.y)),
                fminf(p0.z, fminf(p1.z, p2.z))},
        .high = {fmaxf(p0.x, fmaxf(p1.x, p2.x)), fmaxf(p0.y, fmaxf(p1.y, p2.y)),
                 fmaxf(p0.z, fmaxf(p1.z, p2.z))},
        .pos_count = 3, .corner_count = 3, .material = 0,
        .list = SHINE_WLIST_OPAQUE, .flags = SHINE_WFLAG_TEXTURED,
        .pos_offset = (uint32_t)offsetof(OneBlockBlob, pos),
        .corner_offset = (uint32_t)offsetof(OneBlockBlob, c),
        .tan_sq = -1.0f
    };
    b->cell.count[SHINE_WLIST_OPAQUE] = 1;
    b->pos[0] = p0;
    b->pos[1] = p1;
    b->pos[2] = p2;
    b->c[0] = (ShineWorldCorner32){0, 0, 0.0f, 0.0f, 0xffffffffu};
    b->c[1] = (ShineWorldCorner32){16, 0, 1.0f, 0.0f, 0xffffffffu};
    b->c[2] = (ShineWorldCorner32){32, SHINE_CORNER_EOL, 0.5f, 1.0f, 0xffffffffu};
}

static ShineWorldView one_block_view(float near_z)
{
    return (ShineWorldView){
        .scale_x = 320.0f, .scale_y = -240.0f, .cx = 320.0f, .cy = 240.0f,
        .near_z = near_z, .width = 640.0f, .height = 480.0f
    };
}

static ShineWorldStats draw_one_block(ShineWorldScene *scene, const ShineWorldFrame *frame,
                                      uint32_t out[8 * 8])
{
    ShineWorldStats st = {0};
    uint16_t cid = 0;
    shine_world_scene_begin(scene);
    shine_world_scene_draw_prepared(scene, frame, &cid, 1, SHINE_WLIST_OPAQUE,
                                    out, false, 8, &st);
    return st;
}

// The middle of each depth range lies halfway between two floats. It rounds up
// in the first range and down in the second. Either way the vertex at depth 0
// must be clipped, so no inverse depth may exceed 1 / near_z.
static void test_rounding_at_the_near_plane(void)
{
    const float z_pairs[2][2] = {
        {16777218.0f, 16777220.0f},
        {16777216.0f, 16777218.0f}
    };
    for (unsigned d = 0; d < 2; ++d) {
        float zlo = z_pairs[d][0], zhi = z_pairs[d][1];
        OneBlockBlob blob;
        build_one_block(&blob, (ShineWorldPos){-0.1f, -0.1f, zlo},
                        (ShineWorldPos){0.1f, -0.1f, zhi},
                        (ShineWorldPos){0.0f, 0.1f, zhi});
        ShineWorldScene scene;
        ShinePvrHeader hdrs[1];
        uint16_t stamps[1];
        assert(shine_world_scene_open(&scene, &blob, sizeof blob, hdrs, stamps));
        assert(shine_world_scene_bind(&scene, test_resolve, NULL) == 1);

        shz_mat4x4_t vm;
        shz_mat4x4_init_translation(&vm, 0.0f, 0.0f, -zlo);
        ShineWorldView view = one_block_view(0.5f);
        ShineWorldFrame frame;
        assert(shine_world_frame_prepare(&frame, &vm, &view));
        alignas(32) uint32_t out[8 * 8] = {0};
        ShineWorldStats st = draw_one_block(&scene, &frame, out);
        assert(st.triangles_clipped == 1);
        assert(st.corners_emitted == 4);
        for (unsigned v = 1; v <= 4; ++v) {
            uint32_t bits = out[v * 8 + 3];
            float inv_z;
            memcpy(&inv_z, &bits, sizeof inv_z);
            assert((bits & 0x7f800000u) != 0x7f800000u &&
                   inv_z > 0.0f && inv_z <= 2.001f);
        }
    }
}

// A caller may drop the near plane from active_planes, but geometry nearer than
// near_z must still be culled.
static void test_near_plane_is_mandatory(void)
{
    OneBlockBlob blob;
    build_one_block(&blob, (ShineWorldPos){-0.1f, -0.1f, 0.5f},
                    (ShineWorldPos){0.1f, -0.1f, 0.5f},
                    (ShineWorldPos){0.0f, 0.1f, 0.5f});
    ShineWorldScene scene;
    ShinePvrHeader hdrs[1];
    uint16_t stamps[1];
    assert(shine_world_scene_open(&scene, &blob, sizeof blob, hdrs, stamps));
    assert(shine_world_scene_bind(&scene, test_resolve, NULL) == 1);
    shz_mat4x4_t id;
    shz_mat4x4_init_identity(&id);
    ShineWorldView view = one_block_view(1.0f);
    ShineWorldFrame frame;
    assert(shine_world_frame_prepare(&frame, &id, &view));
    frame.active_planes = 0x1eu; // every base plane but the near one
    alignas(32) uint32_t out[8 * 8] = {0};
    ShineWorldStats st = draw_one_block(&scene, &frame, out);
    assert(st.corners_emitted == 0 && st.blocks_frustum_culled == 1);
}

// The eye is 8192 units along the cone's axis and 1 unit off it. A float drops
// the 1 from the squared distance, 2^26 + 1. The block must still be drawn.
static void test_cone_near_its_axis(void)
{
    OneBlockBlob blob;
    build_one_block(&blob, (ShineWorldPos){-1.0f, -1.0f, 0.0f},
                    (ShineWorldPos){1.0f, -1.0f, 0.0f},
                    (ShineWorldPos){0.0f, 1.0f, 0.0f});
    blob.block.flags |= SHINE_WFLAG_HAS_CONE;
    blob.block.axis[2] = 1.0f;
    blob.block.tan_sq = 268435456.0f;
    blob.block.r_over_cos = 1024.0f;
    ShineWorldScene scene;
    ShinePvrHeader hdrs[1];
    uint16_t stamps[1];
    assert(shine_world_scene_open(&scene, &blob, sizeof blob, hdrs, stamps));
    assert(shine_world_scene_bind(&scene, test_resolve, NULL) == 1);
    shz_mat4x4_t eye_m;
    shz_mat4x4_init_translation(&eye_m, -1.0f, 0.0f, 8192.0f);
    ShineWorldView view = one_block_view(1.0f);
    view.has_eye = true;
    view.eye_x = 1.0f;
    view.eye_z = -8192.0f;
    ShineWorldFrame frame;
    assert(shine_world_frame_prepare(&frame, &eye_m, &view));
    alignas(32) uint32_t out[8 * 8] = {0};
    ShineWorldStats st = draw_one_block(&scene, &frame, out);
    assert(st.blocks_cone_culled == 0 && st.blocks_drawn == 1);
}

// The hardware may cull a one-sided face, so only a two-sided floor counts as
// hiding what lies behind it.
static void test_culled_floor_hides_nothing(void)
{
    for (unsigned two_sided = 0; two_sided < 2; ++two_sided) {
        OneBlockBlob blob;
        build_one_block(&blob, (ShineWorldPos){-4.0f, -2.0f, 0.5f},
                        (ShineWorldPos){4.0f, -2.0f, 16.0f},
                        (ShineWorldPos){-4.0f, -2.0f, 16.0f});
        if (!two_sided)
            blob.mat.isp |= 3u << 27; // cull clockwise faces
        ShineWorldScene scene;
        ShinePvrHeader hdrs[1];
        uint16_t stamps[1];
        assert(shine_world_scene_open(&scene, &blob, sizeof blob, hdrs, stamps));
        assert(shine_world_scene_bind(&scene, test_resolve, NULL) == 1);
        shz_mat4x4_t id;
        shz_mat4x4_init_identity(&id);
        ShineWorldView view = one_block_view(1.0f);
        ShineWorldFrame frame;
        assert(shine_world_frame_prepare(&frame, &id, &view));
        ShineOccluder occ[4];
        unsigned occ_count = 0;
        shine_world_frame_collect_occluders(&frame, occ, &occ_count, 4, 300.0f);
        alignas(32) uint32_t out[8 * 8] = {0};
        assert(draw_one_block(&scene, &frame, out).blocks_drawn == 1);
        assert(occ_count == two_sided);
    }
}

typedef struct {
    ShineWorldHeader hdr;
    ShineWorldMaterialDesc mat;
    ShineWorldBlock block;
    ShineWorldCell cell;
    uint16_t ref;
    uint16_t pad;
    ShineWorldPos pos[7];
    uint32_t corners[7 * 4]; // room for the widest layout
} LayoutBlob;

// Strips of three and four corners. A block takes seven at once, so pairs leave one over.
// With seven positions each corner is transformed as it is sent. With four they are projected first.
static void check_layout(ShineCornerMode mode, bool textured, unsigned positions)
{
    static const uint16_t rgb565[3] = {0xf800u, 0x07e0u, 0x001fu};
    static const uint32_t argb[3] = {0xffff0000u, 0xff00ff00u, 0xff0000ffu};
    bool uv16 = mode != SHINE_CORNER_UV32;
    uint8_t flags = (uint8_t)((textured ? SHINE_WFLAG_TEXTURED : SHINE_WFLAG_PLAIN) |
                              (uv16 ? SHINE_WFLAG_UV16 : 0));
    LayoutBlob b = {
        .hdr = {
            .magic = SHINE_WORLD_MAGIC, .version = SHINE_WORLD_VERSION,
            .total_bytes = sizeof b, .block_count = 1, .material_count = 1,
            .cell_count = 1, .ref_count = 1,
            .blocks_offset = (uint32_t)offsetof(LayoutBlob, block),
            .materials_offset = (uint32_t)offsetof(LayoutBlob, mat),
            .cells_offset = (uint32_t)offsetof(LayoutBlob, cell),
            .refs_offset = (uint32_t)offsetof(LayoutBlob, ref),
            .data_offset = (uint32_t)offsetof(LayoutBlob, pos)
        },
        .mat = {
            .pcw = 0x80800002u | (textured ? 8u | uv16 : 0u),
            .isp = 0x80800000u | (textured ? 0x02000000u | (uint32_t)uv16 << 22 : 0u),
            .tsp_base = 0x22800000u, .list = SHINE_WLIST_OPAQUE, .flags = flags
        },
        .block = {
            .low = {-1.0f, -1.0f, 2.0f}, .high = {1.0f, 1.0f, 4.0f},
            .pos_count = (uint16_t)positions, .corner_count = 7,
            .list = SHINE_WLIST_OPAQUE, .flags = flags,
            .pos_offset = (uint32_t)offsetof(LayoutBlob, pos),
            .corner_offset = (uint32_t)offsetof(LayoutBlob, corners),
            .tan_sq = -1.0f, .corner_mode = mode
        },
        .cell.count[SHINE_WLIST_OPAQUE] = 1
    };
    for (unsigned i = 0; i < positions; ++i)
        b.pos[i] = (ShineWorldPos){(float)i / 8.0f, i & 1 ? 1.0f : -1.0f, i & 2 ? 2.0f : 4.0f};
    for (unsigned i = 0; i < 7; ++i) {
        uint16_t offset = (uint16_t)(i % positions << SHINE_CORNER_POS_SHIFT);
        uint16_t eol = i == 2 || i == 6 ? SHINE_CORNER_EOL : 0;
        float u = (float)i / 4.0f, v = 1.0f - u;
        uint32_t uv = shine_uv16_pack(u, v);
        if (mode == SHINE_CORNER_UV32)
            ((ShineWorldCorner32 *)b.corners)[i] =
                (ShineWorldCorner32){offset, eol, u, v, argb[i % 3]};
        else if (mode == SHINE_CORNER_UV16)
            ((ShineWorldCorner16 *)b.corners)[i] =
                (ShineWorldCorner16){offset, eol, uv, argb[i % 3]};
        else
            ((ShineWorldCorner8 *)b.corners)[i] = (ShineWorldCorner8){
                offset | eol, mode == SHINE_CORNER_INDEXED ? (uint16_t)(i % 3) : rgb565[i % 3], uv};
    }
    if (mode == SHINE_CORNER_INDEXED) {
        uint32_t *palette = b.corners + 7 * sizeof(ShineWorldCorner8) / sizeof *b.corners;
        *palette = 3;
        memcpy(palette + 1, argb, sizeof argb);
    }

    ShineWorldScene scene;
    ShinePvrHeader hdrs[1];
    uint16_t stamps[1];
    assert(shine_world_scene_open(&scene, &b, sizeof b, hdrs, stamps));
    assert(shine_world_scene_bind(&scene, test_resolve, NULL) == 1);
    shz_mat4x4_t id;
    shz_mat4x4_init_identity(&id);
    ShineWorldView view = one_block_view(1.0f);
    ShineWorldFrame frame;
    assert(shine_world_frame_prepare(&frame, &id, &view));
    alignas(32) uint32_t out[8 * 8] = {0};
    assert(draw_one_block(&scene, &frame, out).corners_emitted == 7);
    for (unsigned i = 0; i < 7; ++i) {
        const uint32_t *packet = out + 8 * (i + 1);
        const ShineWorldPos *p = &b.pos[i % positions];
        float point[3], uv[2] = {(float)i / 4.0f, 1.0f - (float)i / 4.0f};
        memcpy(point, packet + 1, sizeof point);
        assert(packet[0] == (i == 2 || i == 6 ? 0xf0000000u : 0xe0000000u));
        assert(approx(point[0], 320.0f + 320.0f * p->x / p->z, 0.001f) &&
               approx(point[1], 240.0f - 240.0f * p->y / p->z, 0.001f) &&
               approx(point[2], 1.0f / p->z, 0.00001f));
        if (textured && uv16)
            assert(packet[4] == shine_uv16_pack(uv[0], uv[1]));
        else if (textured)
            assert(!memcmp(packet + 4, uv, sizeof uv));
        assert(packet[6] == argb[i % 3]);
    }
}

static void test_layouts(void)
{
    for (int mode = SHINE_CORNER_UV32; mode <= SHINE_CORNER_INDEXED; ++mode)
        for (unsigned path = 0; path < 4; ++path)
            check_layout((ShineCornerMode)mode, path & 1, path & 2 ? 4 : 7);
}

static void test_overflow_bounds_and_nan_guards(void)
{
    // A block whose bounds sum or span overflows binary32 must be refused even
    // without SHINE_BLOCK_EXTENTS.
    typedef struct {
        ShineWorldHeader hdr;
        ShineWorldMaterialDesc mat;
        ShineWorldBlock block;
        ShineWorldCell cell;
        uint16_t ref;
        uint16_t pad;
        ShineWorldPos pos[3];
        ShineWorldCorner16 corners[3];
    } HugeBlob;
    HugeBlob b = {
        .hdr = {
            .magic = SHINE_WORLD_MAGIC, .version = SHINE_WORLD_VERSION,
            .total_bytes = sizeof b, .block_count = 1, .material_count = 1,
            .cell_count = 1, .ref_count = 1,
            .blocks_offset = (uint32_t)offsetof(HugeBlob, block),
            .materials_offset = (uint32_t)offsetof(HugeBlob, mat),
            .cells_offset = (uint32_t)offsetof(HugeBlob, cell),
            .refs_offset = (uint32_t)offsetof(HugeBlob, ref),
            .data_offset = (uint32_t)offsetof(HugeBlob, pos)
        },
        .mat = {.pcw = 0x80800002u, .isp = 0x80800000u, .tsp_base = 0x22800000u},
        .block = {
            .low = {0x1p127f, -1.0f, 2.0f}, .high = {0x1p127f, 1.0f, 4.0f},
            .pos_count = 3, .corner_count = 3,
            .pos_offset = (uint32_t)offsetof(HugeBlob, pos),
            .corner_offset = (uint32_t)offsetof(HugeBlob, corners),
            .tan_sq = -1.0f, .corner_mode = SHINE_CORNER_UV16
        },
        .cell.count[SHINE_WLIST_OPAQUE] = 1,
        .pos = {{0, 0, 2}, {1, 0, 2}, {0, 1, 2}},
        .corners = {{0, 0, 0, ~0u}, {16, 0, 0, ~0u}, {32, SHINE_CORNER_EOL, 0, ~0u}}
    };
    ShineWorldScene scene;
    ShinePvrHeader hdrs[1];
    uint16_t stamps[1];
    assert(!shine_world_scene_open(&scene, &b, sizeof b, hdrs, stamps));
    b.block.low[0] = -0x1.8p127f;
    b.block.high[0] = 0x1.8p127f;
    assert(!shine_world_scene_open(&scene, &b, sizeof b, hdrs, stamps));

    // max_depth = +INFINITY leaves the far plane off; NaN max_depth or eye fails.
    shz_mat4x4_t id;
    shz_mat4x4_init_identity(&id);
    ShineWorldView wv = one_block_view(1.0f);
    float inf, nan_val;
    uint32_t inf_bits = 0x7f800000u, nan_bits = 0x7fc00000u;
    memcpy(&inf, &inf_bits, 4);
    memcpy(&nan_val, &nan_bits, 4);
    wv.max_depth = inf;
    ShineWorldFrame frame;
    assert(shine_world_frame_prepare(&frame, &id, &wv));
    assert(frame.plane_count == 5 && frame.active_planes == 0x1fu);
    wv.max_depth = nan_val;
    assert(!shine_world_frame_prepare(&frame, &id, &wv));
    wv.max_depth = 0.0f;
    wv.has_eye = true;
    wv.eye_x = nan_val;
    assert(!shine_world_frame_prepare(&frame, &id, &wv));

    // shine_shadow_field_test must return false for NaN and NULL planes.
    ShineShadowHull box_hull = {.low = {-1, -1, -1}, .high = {1, 1, 1}, .plane_count = 0};
    ShineShadowField field = {.hulls = &box_hull, .planes = NULL, .hull_count = 1};
    assert(shine_shadow_field_test(&field, 0, 0, 0));
    assert(!shine_shadow_field_test(&field, nan_val, 0, 0));
    assert(!shine_shadow_field_test(&field, 0, nan_val, 0));
    assert(!shine_shadow_field_test(&field, 0, 0, nan_val));
    box_hull.plane_count = 1;
    assert(!shine_shadow_field_test(&field, 0, 0, 0));
}

int main(int argc, char **argv)
{
    if (argc == 2)
        test_obj(argv[1]);
    test_crossing_run();
    test_uv16();
    test_world_draw();
    test_shadow_field();
    test_wall_occlusion();
    test_rounding_at_the_near_plane();
    test_near_plane_is_mandatory();
    test_cone_near_its_axis();
    test_culled_floor_hides_nothing();
    test_layouts();
    test_overflow_bounds_and_nan_guards();
    puts("world tests passed");
    return 0;
}
