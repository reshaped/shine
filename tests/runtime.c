// Exercise the public frame scheduler without touching hardware queues.
// The Python test provides fresh files from the command-line baker.
#include <assert.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <shine/pvr/header.h>
#include <shine/pvr/extrusion.h>
#include <shine/pvr/cel.h>
#include <shine/pvr/lit.h>
#include <shine/pvr/sprite.h>
#include "../src/pvr/frame.h"

typedef struct {
    const ShineTexture *slots;
    size_t count;
} TestWorldTextures;

static bool bind_test_world_material(void *ctx,
                                     const ShineWorldMaterialDesc *desc,
                                     ShinePvrHeader *out)
{
    const TestWorldTextures *textures = ctx;
    *out = (ShinePvrHeader){desc->pcw, desc->isp, desc->tsp_base, desc->tcw_init};
    if (desc->tex_group == 0xffffu || !(desc->flags & SHINE_WFLAG_TEXTURED))
        return true;
    uint16_t slot = desc->tex_slot != 0xffffu ? desc->tex_slot : desc->tex_index;
    if (!textures->slots || slot >= textures->count)
        return false;
    ShineMaterial material = shine_material(textures->slots + slot,
                                            SHINE_OPAQUE, 0);
    if (!material.header[0])
        return false;
    out->tsp = (desc->tsp_base & ~0x3fu) | (material.header[2] & 0x3fu);
    out->tcw = material.header[3];
    return true;
}

static bool open_world(ShineWorldScene *scene, const void *raw, size_t bytes,
                       ShinePvrHeader *headers, size_t header_count,
                       uint16_t *stamps, size_t stamp_count,
                       const ShineTexture *slots, size_t slot_count)
{
    if (!shine_world_scene_open_sized(scene, raw, bytes, headers, header_count,
                                      stamps, stamp_count))
        return false;
    TestWorldTextures textures = {slots, slot_count};
    return shine_world_scene_bind(scene, bind_test_world_material, &textures) ==
           scene->material_count;
}

static void *draw_world_frame(ShineWorldScene *scene,
                              const shz_mat4x4_t *camera,
                              const ShineWorldView *view,
                              const uint16_t *cells, unsigned count,
                              void *cursor, unsigned room,
                              ShineWorldStats *stats)
{
    shine_world_scene_begin(scene);
    return shine_world_scene_draw(scene, camera, view, cells, count,
                                  SHINE_WLIST_OPAQUE, cursor, true, room, stats);
}

static unsigned opened, closed, calls, fail_open, fail_close;
static ShineList active;

static bool open_list(ShineList list)
{
    assert(opened == closed);
    if (fail_open == (unsigned)list + 1)
        return false;
    ++opened;
    active = list;
    return true;
}

static bool close_list(void)
{
    assert(opened == closed + 1);
    ++closed;
    return !fail_close;
}

static void pass(const void *arg)
{
    assert(*(const ShineList *)arg == active);
    assert(active == (ShineList)calls);
    ++calls;
}

static void noop(const void *arg)
{
    (void)arg;
}

static void frame(const ShineView *view)
{
    uint32_t cursor = 0;
    ShineOutput output = {&cursor, open_list, close_list};
    ShineList order[] = {SHINE_SOLID, SHINE_SHADOWS, SHINE_PUNCH, SHINE_BLENDED};
    assert(shine_begin(view, &output));
    assert(!shine_begin(view, &output));
    for (int i = 3; i >= 0; --i)
        assert(shine_draw_pass(order[i], pass, &order[i]));
    assert(calls == 1 && shine_stats()->queued == 3);
    assert(shine_end() && !shine_end());
    assert(calls == 4 && opened == 4 && closed == 4);

    fail_open = SHINE_PUNCH + 1;
    assert(shine_begin(view, &output));
    assert(shine_draw_pass(SHINE_PUNCH, noop, NULL));
    assert(!shine_end() && opened == closed);
    fail_open = 0;
    fail_close = 1;
    assert(shine_begin(view, &output));
    assert(!shine_end() && opened == closed);
    fail_close = 0;

    assert(shine_begin(view, &output));
    unsigned n = 0;
    while (shine_draw_pass(SHINE_BLENDED, noop, NULL))
        ++n;
    assert(n && shine_stats()->queued == n && shine_stats()->rejected == 1);
    assert(!shine_end() && opened == closed);
    assert(shine_begin(view, &output) && shine_end());
    assert(!shine_stats()->queued && !shine_stats()->rejected);
}

static alignas(32) uint8_t data[65536];

static size_t load(const char *path)
{
    FILE *f = fopen(path, "rb");
    assert(f);
    size_t n = fread(data, 1, sizeof data, f);
    assert(feof(f) && !ferror(f) && n);
    fclose(f);
    return n;
}

static void mesh_asset(const ShineView *view, const char *path, bool compact)
{
    size_t n = load(path);
    ShineMesh mesh;
    assert(!shine_mesh_open(&mesh, data, n - 1));
    assert(shine_mesh_open(&mesh, data, n));
    assert(mesh.block_count == 1 && mesh.material_count == 1);
    assert((mesh.grid != NULL) == compact);
    ShineMaterial paint = shine_material(NULL, SHINE_OPAQUE, SHINE_DOUBLE_SIDED);
    ShineModel town;
    assert(shine_model_init(&town, &mesh, &paint, 1));
    ShinePipeline pipeline;
    ShineWorkspace workspace;
    assert(shine_pipeline_init(&pipeline, view));
    shine_pipeline_bind(&pipeline, &mesh, NULL);
    assert(shine_project_block(&pipeline, 0, true, true, &workspace) == SHINE_BLOCK_VISIBLE);
    assert(workspace.transformed == 3 && !workspace.behind);
    for (unsigned i = 0; i < 3; ++i) {
        const ShinePoint *p = &workspace.points[i].point;
        assert(p->x > 0 && p->x < 640 && p->y > 0 && p->y < 480);
        assert(p->inverse_z > 0.49f && p->inverse_z < 0.51f);
    }
}

static void world(const char *path, bool textured)
{
    size_t n = load(path);
    ShineWorldScene scene;
    ShinePvrHeader header;
    uint16_t stamps[2], cells[] = {0, 1};
    bool bound = open_world(&scene, data, n, &header, 1, stamps, 2, NULL, 0);
    assert(bound == !textured);
    if (textured) {
        ShineTexture slot = {.width = 32, .height = 64, .levels = 1,
                             .format = SHINE_RGB565, .vram = (void *)0xa4002000u};
        assert(open_world(&scene, data, n, &header, 1, stamps, 2, &slot, 1));
        assert(header.tcw == ((1u << 27) | 0x400u));
        assert((header.tsp & 63) == (2 << 3 | 3));

        // Verify open_world preserves baked blend, fog, clamp, and flip bits in tsp_base.
        ShineWorldHeader *wh = (ShineWorldHeader *)(void *)data;
        ShineWorldMaterialDesc *md =
            (ShineWorldMaterialDesc *)(void *)(data + wh->materials_offset);
        uint32_t saved_tsp = md->tsp_base;
        md->tsp_base = 0x94962000u; // alpha blend + clamp/flip + bilinear
        assert(open_world(&scene, data, n, &header, 1, stamps, 2, &slot, 1));
        assert((header.tsp & ~0x3fu) == (0x94962000u & ~0x3fu));
        assert((header.tsp & 0x3fu) == (2u << 3 | 3u));
        md->tsp_base = saved_tsp;
        assert(open_world(&scene, data, n, &header, 1, stamps, 2, &slot, 1));
    }
    shz_mat4x4_t identity;
    shz_mat4x4_init_identity(&identity);
    ShineWorldView view = {.width = 640, .height = 480, .near_z = 1,
                           .scale_x = 240, .scale_y = -240, .cx = 320, .cy = 240};
    ShineWorldStats stats = {0};
    alignas(32) uint32_t packets[64][8] = {0};
    void *end = draw_world_frame(&scene, &identity, &view, cells, scene.cell_count,
                                 packets, 64, &stats);
    assert(!stats.lists_full && stats.blocks_drawn == (textured ? 1u : 2u));
    assert(end == packets + stats.headers_emitted + stats.corners_emitted);
    assert(packets[0][0] == header.pcw && packets[0][3] == header.tcw);
}

static void texture(const char *path)
{
    size_t n = load(path);
    ShineImage image;
    assert(!shine_texture_open(&image, data, n - 1));
    assert(shine_texture_open(&image, data, n));
    assert(image.width == 64 && image.height == 64);
    assert(image.data_size == shine_image_format_size(image.format, 64, 64,
                                                      image.levels, image.vq));
}

static bool ram_open(ShineList list)
{
    (void)list;
    return true;
}

static bool ram_close(void)
{
    return true;
}

static void test_sprite_packets(void)
{
    alignas(32) uint32_t packets[16];
    const uint32_t uv[] = {0x3f003f80u, 0x3f000000u, 0x3f800000u};
    shine_pvr_sprite_head(packets, 1, 2, 4, 8, 0.5f);
    shine_pvr_sprite_tail(packets + 8, 2, 4, 8, 0.5f, uv[0], uv[1], uv[2]);

    // The TA infers the fourth depth. Word 12 is padding before the three UVs.
    const float positions[] = {1, 8, 0.5f, 1, 2, 0.5f, 4, 2, 0.5f, 4, 8};
    assert(packets[0] == SHINE_PVR_EOL);
    assert(!memcmp(packets + 1, positions, sizeof positions));
    assert(!memcmp(packets + 13, uv, sizeof uv));
}

static void test_materials_and_formats(void)
{
    ShineTexture pal4 = {.width = 32, .height = 32, .levels = 1,
                         .format = SHINE_PAL4, .palette_bank = 17,
                         .vram = (void *)0xa4001000u};
    ShineMaterial m4 = shine_material_ex(&pal4, SHINE_OPAQUE,
                                         SHINE_FLIP_U | SHINE_FLIP_V | SHINE_SUPERSAMPLE, 1);
    assert(m4.header[0] != 0);
    assert(((m4.header[3] >> 21) & 63u) == 17u);
    assert((m4.header[2] & (1u << 12)) != 0); // SUPERSAMPLE

    ShineTexture pal8 = {.width = 64, .height = 64, .levels = 7,
                         .format = SHINE_PAL8, .palette_bank = 3,
                         .vram = (void *)0xa4002000u};
    ShineMaterial m8 = shine_material(&pal8, SHINE_ALPHA, SHINE_RECEIVE_SHADOW);
    assert(m8.header[0] != 0);
    assert((m8.header[0] & (1u << 7)) != 0); // Translucent SHINE_RECEIVE_SHADOW
    assert(((m8.header[3] >> 25) & 3u) == 3u);

    ShineTexture bump = {.width = 32, .height = 32, .levels = 1,
                         .format = SHINE_BUMP, .vram = (void *)0xa4004000u};
    ShineMaterial mb = shine_material(&bump, SHINE_OPAQUE, 0);
    assert((mb.header[0] & (1u << 2)) != 0);  // PCW_OFFSET
    assert((mb.header[1] & (1u << 24)) != 0); // ISP_OFFSET

    ShineTexture yuv = {.width = 64, .height = 32, .levels = 1,
                        .format = SHINE_YUV422, .vram = (void *)0xa4008000u};
    ShineMaterial my = shine_material(&yuv, SHINE_OPAQUE, SHINE_OFFSET_COLOR);
    assert(my.header[0] != 0 && ((my.header[3] >> 27) & 7u) == SHINE_YUV422);
}

static void test_frontpage_api(const ShineView *view, const char *stage_path,
                               const char *model_path)
{
    (void)view;
    // 1. Custom ShineRenderer + RAM ShineWriter
    ShineRendererSize rneed = shine_renderer_size(32, 16);
    alignas(32) uint8_t rmem[8192];
    assert(rneed.bytes <= sizeof rmem);
    ShineRenderer *renderer = shine_renderer_open(rmem, sizeof rmem, 32, 16);
    assert(renderer != NULL);

    // 2. ShineStage (BVH + single-allocation open)
    size_t stage_bytes = load(stage_path);
    alignas(32) uint8_t stage_blob[16384];
    assert(stage_bytes <= sizeof stage_blob);
    memcpy(stage_blob, data, stage_bytes);

    ShineStageSize sneed = shine_stage_size(stage_blob, stage_bytes);
    alignas(32) uint8_t smem[16384];
    assert(sneed.bytes > 0 && sneed.bytes <= sizeof smem);
    ShineStage *city = shine_stage_open(smem, sizeof smem, stage_blob, stage_bytes, NULL, 0);
    assert(city != NULL);

    // 3. ShineModel + instancing
    size_t mesh_bytes = load(model_path);
    alignas(32) uint8_t mesh_blob[16384];
    assert(mesh_bytes <= sizeof mesh_blob);
    memcpy(mesh_blob, data, mesh_bytes);
    ShineMesh van_mesh;
    assert(shine_mesh_open(&van_mesh, mesh_blob, mesh_bytes));
    ShineMaterial van_mat = shine_material(NULL, SHINE_OPAQUE, SHINE_DOUBLE_SIDED);
    ShineModel van;
    assert(shine_model_init(&van, &van_mesh, &van_mat, 1));

    // 4. Fused ShineActor (rigid runs + shared multi-bone tuple + oargb highlight).
    // Camera sits at z=0 looking +Z at actor at z=3, so front-facing normals point -Z!
    const ShineVertex bind_verts[4] = {
        {-0.5f, -0.5f, -3.0f, 0, 0, -1, 0, 0, 0xff808080u},
        { 0.5f, -0.5f, -3.0f, 0, 0, -1, 1, 0, 0xff808080u},
        {-0.5f,  0.5f, -3.0f, 0, 0, -1, 0, 1, 0xff808080u},
        { 0.5f,  0.5f, -3.0f, 0, 0, -1, 1, 1, 0xff808080u},
    };
    const uint8_t strip_bytes[5] = {4, 0, 1, 2, 3};
    const ShineDynamicMesh bind_mesh = {bind_verts, strip_bytes, 4, sizeof strip_bytes};
    const ShineWeights weights[4] = {
        {{0, 0, 0, 0}, {255, 0, 0, 0}},     // rigid bone 0
        {{0, 0, 0, 0}, {255, 0, 0, 0}},     // rigid bone 0
        {{0, 1, 0, 0}, {128, 128, 0, 0}},   // shared 50/50 tuple (bones 0,1)
        {{0, 1, 0, 0}, {128, 128, 0, 0}},   // shared 50/50 tuple (bones 0,1)
    };
    ShineTexture hero_tex = {.width = 32, .height = 32, .levels = 1,
                             .format = SHINE_RGB565, .vram = (void *)0xa4001000u};
    ShineMaterial hero_mat = shine_material(&hero_tex, SHINE_OPAQUE, SHINE_DOUBLE_SIDED);
    size_t aneed = shine_actor_size(&bind_mesh, weights, 4);
    alignas(32) uint8_t amem[2048];
    assert(aneed > 0 && aneed <= sizeof amem);
    ShineActor *hero = shine_actor_prepare(amem, sizeof amem, &bind_mesh,
                                           weights, 4, 2, &hero_mat);
    assert(hero != NULL);
    shine_actor_set_highlight(hero, 0x4080ffu);

    shz_mat4x4_t pose[2];
    shz_mat4x4_init_identity(&pose[0]);
    shz_mat4x4_init_identity(&pose[1]);
    pose[1].pos.x = 0.1f;

    // 5. Native 64 B hardware sprite batch (4 uniform-tint HUD glyphs)
    ShineMaterial hud_mat = shine_material(NULL, SHINE_ALPHA, 0);
    const ShineSprite glyphs[4] = {
        {10, 10, 16, 16, 5.0f, 0.0f, 0.0f, 0.5f, 0.5f, 0xffffffffu},
        {30, 10, 16, 16, 5.0f, 0.5f, 0.0f, 1.0f, 0.5f, 0xffffffffu},
        {50, 10, 16, 16, 5.0f, 0.0f, 0.5f, 0.5f, 1.0f, 0xffffffffu},
        {70, 10, 16, 16, 5.0f, 0.5f, 0.5f, 1.0f, 1.0f, 0xffffffffu},
    };
    ShineSprites hud = {&hud_mat, glyphs, 4};

    // 6. Shadow volume: wide face 0 (320x240) and tiny face 1 (2x0).
    // Terminal selection promotes face 0 to the terminal 0x81000040 header.
    const ShineShadowPoint sp[4] = {
        {0.0f, 0.0f, 0.5f}, {320.0f, 0.0f, 0.5f}, {0.0f, 240.0f, 0.5f},
        {10.0f, 10.0f, 0.5f}
    };
    const uint16_t si[6] = {0, 1, 2, 0, 3, 3};
    assert(shine_shadow_terminal_face(sp, si, 2) == 0);
    ShinePvrTiles empty_receivers = {{0}};
    ShineShadow culled_shadow = {sp, si, 2, &empty_receivers};
    ShineShadow active_shadow = {sp, si, 2, NULL};

    // Submit a complete +Z frame covering stage, models, actor, and HUD.
    ShineView stage_view = shine_view(shz_vec3_init(0, 0, 0), shz_vec3_init(0, 0, 1),
                                      60, 640, 480);
    stage_view.light_count = 1;
    stage_view.lights[0].direction = shz_vec3_init(0, 0, -1);
    stage_view.lights[0].color = shz_vec3_init(1, 1, 1);
    stage_view.ambient = shz_vec3_init(0.25f, 0.25f, 0.25f);

    alignas(32) uint32_t packets[256][8];
    memset(packets, 0, sizeof packets);
    ShineWriter writer = shine_writer_ram(packets, 256);

    ShineFrame *f = shine_frame_begin_writer(renderer, &stage_view, &writer,
                                             ram_open, ram_close);
    assert(f != NULL);
    assert(shine_frame_draw_stage(f, city));

    shz_mat4x4_t instances[2];
    shz_mat4x4_init_translation(&instances[0], -1.0f, 0.0f, 5.0f);
    shz_mat4x4_init_translation(&instances[1],  1.0f, 0.0f, 5.0f);
    assert(shine_frame_draw_instances(f, &van, instances, 2));

    shz_mat4x4_t hero_xf;
    shz_mat4x4_init_translation(&hero_xf, 0.0f, 0.0f, 6.0f);
    assert(shine_frame_draw_actor(f, hero, &hero_xf, pose, 2));
    assert(shine_frame_draw_shadow(f, &culled_shadow));
    assert(shine_frame_draw_shadow(f, &active_shadow));
    assert(shine_frame_draw_sprites(f, &hud));
    assert(shine_frame_end(f));

    const ShineStats *st = shine_frame_stats(f);
    assert(st->rejected == 0);
    assert(st->hardware_sprites == 4);
    assert(writer.max_packets < 256);

    // Check actor offset-color highlight, terminal wide shadow face (320.0f),
    // and deduplicated native sprite header (0xa2000001u).
    size_t emitted = 256 - writer.max_packets;
    bool saw_offset_hdr = false, saw_oargb = false;
    bool saw_terminal_wide = false;
    unsigned sprite_hdrs = 0;
    bool in_offset_poly = false;
    for (size_t i = 0; i < emitted; ++i) {
        uint32_t w0 = packets[i][0];
        if ((w0 & 0x80000000u) && w0 != SHINE_PVR_VERTEX && w0 != SHINE_PVR_EOL) {
            in_offset_poly = ((w0 & 0xe0000000u) == 0x80000000u) &&
                             (w0 & (1u << 2)) && (packets[i][1] & (1u << 24));
            if (in_offset_poly)
                saw_offset_hdr = true;
        }
        if (in_offset_poly && (w0 == SHINE_PVR_VERTEX || w0 == SHINE_PVR_EOL) &&
            packets[i][7] == 0x004080ffu) {
            saw_oargb = true;
        }
        if (w0 == 0x81000040u && i + 1 < emitted) {
            float bx;
            memcpy(&bx, &packets[i + 1][4], sizeof bx);
            if (bx == 320.0f)
                saw_terminal_wide = true;
        }
        if ((w0 & 0xf8000001u) == 0xa0000001u)
            ++sprite_hdrs;
    }
    assert(saw_offset_hdr && saw_oargb);
    assert(saw_terminal_wide);
    assert(sprite_hdrs == 1);

    // Direct SHINE_WRITE_TA streaming must match SHINE_WRITE_RAM byte-for-byte.
    alignas(32) uint32_t ta_packets[256][8];
    memset(ta_packets, 0, sizeof ta_packets);
    ShineWriter ta_writer = shine_writer_ta(ta_packets);
    f = shine_frame_begin_writer(renderer, &stage_view, &ta_writer,
                                 ram_open, ram_close);
    assert(f != NULL);
    assert(shine_frame_draw_stage(f, city));
    assert(shine_frame_draw_instances(f, &van, instances, 2));
    assert(shine_frame_draw_actor(f, hero, &hero_xf, pose, 2));
    assert(shine_frame_draw_shadow(f, &culled_shadow));
    assert(shine_frame_draw_shadow(f, &active_shadow));
    assert(shine_frame_draw_sprites(f, &hud));
    assert(shine_frame_end(f));
    assert((uint8_t *)ta_writer.dest == (uint8_t *)ta_packets + emitted * 32u);
    assert(memcmp(ta_packets, packets, emitted * 32u) == 0);

    // Untextured actor highlight must fold into vertex RGB with Offset == 0.
    ShineMaterial plain_actor_mat = shine_material(NULL, SHINE_OPAQUE, SHINE_DOUBLE_SIDED);
    ShineActor *plain_hero = shine_actor_prepare(amem, sizeof amem, &bind_mesh,
                                                 weights, 4, 2, &plain_actor_mat);
    assert(plain_hero != NULL);
    shine_actor_set_highlight(plain_hero, 0x4080ffu);
    memset(packets, 0, sizeof packets);
    writer = shine_writer_ram(packets, 32);
    f = shine_frame_begin_writer(renderer, &stage_view, &writer, ram_open, ram_close);
    assert(f && shine_frame_draw_actor(f, plain_hero, &hero_xf, pose, 2) && shine_frame_end(f));
    assert((packets[0][0] & (1u << 2)) == 0 && (packets[0][1] & (1u << 24)) == 0);
    assert(packets[1][7] == 0 && (packets[1][6] & 0xffu) > 0x80u);

    // Multi-light + 90-deg blended-bone normal parity against shine_skin + shine_project_dynamic_mesh.
    const ShineVertex parity_bind[3] = {
        {0.0f, 0.0f, 0.0f, 0.70710678f, 0.0f, 0.70710678f, 0, 0, 0xffdcdcdcu},
        {0.5f, 0.0f, 0.0f, 0.70710678f, 0.0f, 0.70710678f, 1, 0, 0xffdcdcdcu},
        {0.0f, 0.5f, 0.0f, 0.0f, 0.70710678f, 0.70710678f, 0, 1, 0xffdcdcdcu},
    };
    const uint8_t parity_strip[4] = {3, 0, 1, 2};
    const ShineDynamicMesh parity_mesh = {parity_bind, parity_strip, 3, sizeof parity_strip};
    const ShineWeights parity_w[3] = {
        {{0, 0, 0, 0}, {255, 0, 0, 0}},   // rigid
        {{0, 1, 0, 0}, {128, 128, 0, 0}}, // rare blended 50/50
        {{0, 1, 0, 0}, {64, 192, 0, 0}},  // rare blended 25/75
    };
    ShineActor *p_actor = shine_actor_prepare(amem, sizeof amem, &parity_mesh,
                                              parity_w, 3, 2, &plain_actor_mat);
    assert(p_actor != NULL);
    alignas(32) uint8_t skin_mem[512];
    const ShineSkin *skin = shine_skin_prepare(skin_mem, sizeof skin_mem, parity_w, 3, 2);
    assert(skin != NULL);
    shz_mat4x4_t rot_pose[2];
    shz_mat4x4_init_identity(&rot_pose[0]);
    shz_mat4x4_init_rotation_z(&rot_pose[1], 1.57079632679f); // 90 deg around Z
    ShineView two_light = stage_view;
    two_light.light_count = 2;
    two_light.ambient = shz_vec3_init(0.1f, 0.1f, 0.1f);
    two_light.lights[0].direction = shz_vec3_init(0.0f, 0.0f, 1.0f);
    two_light.lights[0].color = shz_vec3_init(0.6f, 0.5f, 0.4f);
    two_light.lights[1].direction = shz_vec3_init(1.0f, 0.0f, 0.0f);
    two_light.lights[1].color = shz_vec3_init(0.5f, 0.6f, 0.7f);

    ShineWorkspace ws_actor, ws_ref;
    assert(shine_project_actor(&two_light, p_actor, &hero_xf, rot_pose, 2,
                               false, &ws_actor) == SHINE_BLOCK_VISIBLE);
    ShineVertex skinned[3];
    assert(shine_skin(skin, rot_pose, 2, parity_bind, skinned));
    ShineDynamicMesh skinned_mesh = {skinned, parity_strip, 3, sizeof parity_strip};
    ShinePipeline ref_pipe;
    assert(shine_pipeline_init(&ref_pipe, &two_light));
    shine_pipeline_bind(&ref_pipe, NULL, &hero_xf);
    assert(shine_project_dynamic_mesh(&ref_pipe, &skinned_mesh, false, &ws_ref) == SHINE_BLOCK_VISIBLE);
    for (unsigned vi = 0; vi < 3; ++vi) {
        for (unsigned sh = 0; sh <= 16; sh += 8) {
            int ca = (int)((ws_actor.points[vi].argb >> sh) & 255u);
            int cr = (int)((ws_ref.points[vi].argb >> sh) & 255u);
            assert(ca - cr >= -1 && ca - cr <= 1);
        }
    }

    // Split cell draws around a strip draw must preserve translucent geometry
    // and camera projection across XMTRX changes.
    typedef struct {
        ShineWorldHeader hdr;
        ShineWorldMaterialDesc mat;
        ShineWorldBlock blocks[2];
        ShineWorldCell cells[2];
        uint16_t refs[2];
        ShineWorldPos pos0[3], pos1[3];
        ShineWorldCorner16 c0[3], c1[3];
    } TransStageBlob;
    TransStageBlob tsb;
    memset(&tsb, 0, sizeof tsb);
    tsb.hdr = (ShineWorldHeader){
        .magic = SHINE_WORLD_MAGIC, .version = SHINE_WORLD_VERSION,
        .total_bytes = sizeof tsb, .block_count = 2, .material_count = 1,
        .cell_count = 2, .ref_count = 2,
        .blocks_offset = offsetof(TransStageBlob, blocks),
        .materials_offset = offsetof(TransStageBlob, mat),
        .cells_offset = offsetof(TransStageBlob, cells),
        .refs_offset = offsetof(TransStageBlob, refs),
        .data_offset = offsetof(TransStageBlob, pos0)
    };
    tsb.mat = (ShineWorldMaterialDesc){
        .pcw = 0x82800002u, .isp = (6u << 29) | (1u << 27) | (1u << 23),
        .tsp_base = 0x94900000u, .tex_group = 0xffffu, .tex_slot = 0xffffu,
        .list = SHINE_WLIST_TRANS, .flags = SHINE_WFLAG_PLAIN | SHINE_WFLAG_UV16
    };
    tsb.pos0[0] = (ShineWorldPos){-1.0f, 0.0f, 8.0f};
    tsb.pos0[1] = (ShineWorldPos){ 0.0f, 0.0f, 8.0f};
    tsb.pos0[2] = (ShineWorldPos){-0.5f, 1.0f, 8.0f};
    tsb.pos1[0] = (ShineWorldPos){ 0.5f, 0.0f, 8.0f};
    tsb.pos1[1] = (ShineWorldPos){ 1.5f, 0.0f, 8.0f};
    tsb.pos1[2] = (ShineWorldPos){ 1.0f, 1.0f, 8.0f};
    for (unsigned i = 0; i < 3; ++i) {
        uint16_t fl = i == 2 ? SHINE_CORNER_EOL : 0;
        tsb.c0[i] = (ShineWorldCorner16){(uint16_t)(16u * i), fl, 0, 0x80ff0000u};
        tsb.c1[i] = (ShineWorldCorner16){(uint16_t)(16u * i), fl, 0, 0x8000ff00u};
    }
    tsb.blocks[0] = (ShineWorldBlock){
        .low = {-1.0f, 0.0f, 8.0f}, .high = {0.0f, 1.0f, 8.0f},
        .pos_count = 3, .corner_count = 3, .material = 0,
        .list = SHINE_WLIST_TRANS, .flags = SHINE_WFLAG_PLAIN | SHINE_WFLAG_UV16,
        .pos_offset = offsetof(TransStageBlob, pos0),
        .corner_offset = offsetof(TransStageBlob, c0),
        .tan_sq = -1.0f, .corner_mode = SHINE_CORNER_UV16
    };
    tsb.blocks[1] = (ShineWorldBlock){
        .low = {0.5f, 0.0f, 8.0f}, .high = {1.5f, 1.0f, 8.0f},
        .pos_count = 3, .corner_count = 3, .material = 0,
        .list = SHINE_WLIST_TRANS, .flags = SHINE_WFLAG_PLAIN | SHINE_WFLAG_UV16,
        .pos_offset = offsetof(TransStageBlob, pos1),
        .corner_offset = offsetof(TransStageBlob, c1),
        .tan_sq = -1.0f, .corner_mode = SHINE_CORNER_UV16
    };
    tsb.refs[0] = 0; tsb.refs[1] = 1;
    tsb.cells[0].first[SHINE_WLIST_TRANS] = 0; tsb.cells[0].count[SHINE_WLIST_TRANS] = 1;
    tsb.cells[1].first[SHINE_WLIST_TRANS] = 1; tsb.cells[1].count[SHINE_WLIST_TRANS] = 1;

    alignas(32) uint8_t tsmem[4096];
    ShineStage *tstage = shine_stage_open(tsmem, sizeof tsmem, &tsb, sizeof tsb, NULL, 0);
    assert(tstage != NULL);
    uint16_t cell_a = 0, cell_b = 1;

    alignas(32) uint32_t ref_pkts[32][8] = {{0}};
    writer = shine_writer_ram(ref_pkts, 32);
    f = shine_frame_begin_writer(renderer, &stage_view, &writer, ram_open, ram_close);
    uint16_t both_cells[2] = {0, 1};
    assert(f && shine_frame_draw_cells(f, tstage, both_cells, 2) && shine_frame_end(f));
    assert(32 - writer.max_packets == 7); // 1 shared header + 3 + 3 corners

    alignas(32) uint32_t split_pkts[32][8] = {{0}};
    writer = shine_writer_ram(split_pkts, 32);
    f = shine_frame_begin_writer(renderer, &stage_view, &writer, ram_open, ram_close);
    shz_mat4x4_t clobber_xf;
    shz_mat4x4_init_translation(&clobber_xf, 42.0f, -17.0f, 9.0f);
    assert(f && shine_frame_draw_cells(f, tstage, &cell_a, 1));
    assert(shine_frame_draw_strip(f, bind_verts, 3, &clobber_xf, &plain_actor_mat));
    assert(shine_frame_draw_cells(f, tstage, &cell_b, 1));
    assert(shine_frame_end(f));
    // 4 opaque packets (1 header + 3 strip verts) + 7 translucent stage packets = 11.
    assert(32 - writer.max_packets == 11);
    assert(memcmp(&split_pkts[4], &ref_pkts[0], 7 * 32u) == 0);

    // L3: Misaligned RAM writer rejected up front; tight packet budgets never emit partial primitives.
    ShineWriter misaligned = shine_writer_ram((uint8_t *)packets + 4, 32);
    assert(shine_frame_begin_writer(renderer, &stage_view, &misaligned, ram_open, ram_close) == NULL);

    // Strip needs 1 header + 3 verts = 4 packets; budget 3 emits 0 packets.
    writer = shine_writer_ram(packets, 3);
    f = shine_frame_begin_writer(renderer, &stage_view, &writer, ram_open, ram_close);
    assert(f && shine_frame_draw_strip(f, bind_verts, 3, &hero_xf, &plain_actor_mat));
    assert(!shine_frame_end(f) && writer.max_packets == 3);

    // Native sprite needs 1 header + 2 packets = 3; budget 2 emits 0 packets.
    writer = shine_writer_ram(packets, 2);
    f = shine_frame_begin_writer(renderer, &stage_view, &writer, ram_open, ram_close);
    assert(f && shine_frame_draw_sprite(f, &hud_mat, glyphs[0]));
    assert(!shine_frame_end(f) && writer.max_packets == 2);

    // Two consecutive sprites with matching tint share 1 header (5 packets).
    writer = shine_writer_ram(packets, 8);
    f = shine_frame_begin_writer(renderer, &stage_view, &writer, ram_open, ram_close);
    assert(f && shine_frame_draw_sprite(f, &hud_mat, glyphs[0]));
    assert(shine_frame_draw_sprite(f, &hud_mat, glyphs[1]) && shine_frame_end(f));
    assert(8 - writer.max_packets == 5);

    // 2-face shadow volume needs 6 packets; budget 5 emits 0 packets.
    writer = shine_writer_ram(packets, 5);
    f = shine_frame_begin_writer(renderer, &stage_view, &writer, ram_open, ram_close);
    assert(f && shine_frame_draw_shadow(f, &active_shadow));
    assert(!shine_frame_end(f) && writer.max_packets == 5);

    // SIZE-02: overflowing renderer counts fail cleanly with {0, 0} / NULL.
    assert(shine_renderer_size(UINT_MAX, 1).bytes == 0);
    assert(shine_renderer_size(UINT_MAX / 32u + 1u, 1).bytes == 0);
    assert(shine_renderer_open(rmem, sizeof rmem, UINT_MAX, 1) == NULL);

    // ACTOR-08: 4-but-not-8-aligned storage is rejected on 64-bit hosts without writes.
    if (alignof(void *) > 4u) {
        memset(amem, 0x5a, sizeof amem);
        assert(shine_actor_prepare(amem + 4, sizeof amem - 4, &bind_mesh,
                                   weights, 4, 2, &hero_mat) == NULL);
        for (size_t i = 0; i < sizeof amem; ++i)
            assert(amem[i] == 0x5au);
    }

    // MATERIAL-09: shine_material() smooth opaque header passes SHNW binding.
    typedef struct {
        ShineWorldHeader hdr;
        ShineWorldMaterialDesc mat;
        ShineWorldBlock block;
        ShineWorldCell cell;
        uint16_t ref;
        ShineWorldPos pos[3];
        ShineWorldCorner16 c[3];
    } SmoothPlainBlob;
    SmoothPlainBlob spb;
    memset(&spb, 0, sizeof spb);
    spb.hdr = (ShineWorldHeader){
        .magic = SHINE_WORLD_MAGIC, .version = SHINE_WORLD_VERSION,
        .total_bytes = sizeof spb, .block_count = 1, .material_count = 1,
        .cell_count = 1, .ref_count = 1,
        .blocks_offset = offsetof(SmoothPlainBlob, block),
        .materials_offset = offsetof(SmoothPlainBlob, mat),
        .cells_offset = offsetof(SmoothPlainBlob, cell),
        .refs_offset = offsetof(SmoothPlainBlob, ref),
        .data_offset = offsetof(SmoothPlainBlob, pos)
    };
    ShineMaterial smooth_plain = shine_material(NULL, SHINE_OPAQUE, 0);
    spb.mat = (ShineWorldMaterialDesc){
        .pcw = smooth_plain.header[0], .isp = smooth_plain.header[1],
        .tsp_base = smooth_plain.header[2], .tcw_init = smooth_plain.header[3],
        .tex_group = 0xffffu, .tex_slot = 0xffffu,
        .list = SHINE_WLIST_OPAQUE, .flags = SHINE_WFLAG_PLAIN
    };
    spb.pos[0] = (ShineWorldPos){-1.0f, 0.0f, 8.0f};
    spb.pos[1] = (ShineWorldPos){ 1.0f, 0.0f, 8.0f};
    spb.pos[2] = (ShineWorldPos){ 0.0f, 1.0f, 8.0f};
    for (unsigned i = 0; i < 3; ++i)
        spb.c[i] = (ShineWorldCorner16){(uint16_t)(16u * i),
                                        i == 2 ? SHINE_CORNER_EOL : 0, 0, ~0u};
    spb.block = (ShineWorldBlock){
        .low = {-1.0f, 0.0f, 8.0f}, .high = {1.0f, 1.0f, 8.0f},
        .pos_count = 3, .corner_count = 3, .material = 0,
        .list = SHINE_WLIST_OPAQUE, .flags = SHINE_WFLAG_PLAIN | SHINE_WFLAG_UV16,
        .pos_offset = offsetof(SmoothPlainBlob, pos),
        .corner_offset = offsetof(SmoothPlainBlob, c),
        .tan_sq = -1.0f, .corner_mode = SHINE_CORNER_UV16
    };
    spb.cell.count[SHINE_WLIST_OPAQUE] = 1;
    ShineStage *sp_stage = shine_stage_open(tsmem, sizeof tsmem, &spb, sizeof spb, NULL, 0);
    assert(sp_stage != NULL);

    // WRITER-11: zero-capacity RAM writers fail on visible stages.
    // Culled stages remain clean no-ops for both NULL and non-NULL buffers.
    ShineWriter empty_null = shine_writer_ram(NULL, 0);
    f = shine_frame_begin_writer(renderer, &stage_view, &empty_null, ram_open, ram_close);
    assert(f && shine_frame_draw_stage(f, sp_stage) && !shine_frame_end(f));
    assert(shine_frame_stats(f)->rejected == 1 && empty_null.max_packets == 0);

    ShineWriter empty_buf = shine_writer_ram(packets, 0);
    f = shine_frame_begin_writer(renderer, &stage_view, &empty_buf, ram_open, ram_close);
    assert(f && shine_frame_draw_stage(f, sp_stage) && !shine_frame_end(f));
    assert(shine_frame_stats(f)->rejected == 1 && empty_buf.max_packets == 0);

    ShineView away_view = shine_view(shz_vec3_init(0, 0, 0), shz_vec3_init(0, 0, -1),
                                     60, 640, 480);
    empty_null = shine_writer_ram(NULL, 0);
    f = shine_frame_begin_writer(renderer, &away_view, &empty_null, ram_open, ram_close);
    assert(f && shine_frame_draw_stage(f, sp_stage) && shine_frame_end(f));
    assert(shine_frame_stats(f)->rejected == 0);

    // SPRITE-10: bump and offset-color sprites take the quad path and zero word 7.
    ShineTexture bump_tex = {.width = 32, .height = 32, .levels = 1,
                             .format = SHINE_BUMP, .vram = (void *)0xa4002000u};
    ShineMaterial bump_mat = shine_material(&bump_tex, SHINE_OPAQUE, 0);
    assert(bump_mat.header[0] != 0);
    memset(packets, 0xef, sizeof packets);
    writer = shine_writer_ram(packets, 16);
    f = shine_frame_begin_writer(renderer, &stage_view, &writer, ram_open, ram_close);
    assert(f && shine_frame_draw_sprite(f, &bump_mat, glyphs[0]) && shine_frame_end(f));
    assert(shine_frame_stats(f)->hardware_sprites == 0);
    assert(16 - writer.max_packets == 5);
    for (unsigned v = 1; v <= 4; ++v)
        assert(packets[v][7] == 0u);
}

static bool pass_saw_view;
static bool pass_nested_rejected;

static void check_pass_callback(const void *data)
{
    const ShineView *v = shine_active_view();
    pass_saw_view = (v != NULL && v->width == 640.0f);
    ShineFrame *f = (ShineFrame *)data;
    ShineMaterial m = shine_material(NULL, SHINE_OPAQUE, 0);
    ShineSprite s = {.x = 0, .y = 0, .width = 16, .height = 16, .depth = 1.0f, .argb = ~0u};
    pass_nested_rejected = !shine_frame_draw_sprite(f, &m, s);
}

static void test_round2_runtime(void)
{
    // HOT_PIPELINE-03: +INFINITY view dimensions are rejected without mutating p.
    ShineView inf_view = shine_view(shz_vec3_init(0, 0, 0), shz_vec3_init(0, 0, 1),
                                    60, 640, 480);
    uint32_t inf_bits = 0x7f800000u;
    memcpy(&inf_view.width, &inf_bits, sizeof inf_bits);
    ShinePipeline pipe = {0};
    assert(!shine_pipeline_init(&pipe, &inf_view));
    assert(pipe.view == NULL);

    // HOT_PIPELINE-02: exact unrounded front endpoint clipping at constant x=1/8.
    ShineView clip_view = {
        .width = 512.0f, .height = 512.0f,
        .focal_x = 1.0f, .focal_y = 1.0f, .near_z = 1.0f / 64.0f
    };
    shz_mat4x4_init_identity(&clip_view.camera);
    ShineWorkspace clip_work;
    memset(&clip_work, 0, sizeof clip_work);
    // Vertex 0 behind (z=-16384), vertex 1 front (z=+16384), vertex 2 front (z=+16384).
    clip_work.points[0].point = (ShinePoint){0.125f, 0.0f, -16384.0f, 0.0f};
    clip_work.view_xy[0] = shz_vec2_init(0.125f, 0.0f);
    // Front pixel x = 256 + 0.125/16384 rounds to 256.0f in binary32!
    clip_work.points[1].point = (ShinePoint){256.0f, 256.0f, 16384.0f, 1.0f / 16384.0f};
    clip_work.view_xy[1] = shz_vec2_init(0.125f, 0.0f);
    clip_work.points[2].point = (ShinePoint){256.0f, 260.0f, 16384.0f, 1.0f / 16384.0f};
    clip_work.view_xy[2] = shz_vec2_init(0.125f, 65536.0f);
    ShineClip clip_fwd, clip_rev;
    assert(shine_clip_workspace_triangle(&clip_view, &clip_work, 0, 1, 2, &clip_fwd) == 4);
    assert(shine_clip_workspace_triangle(&clip_view, &clip_work, 1, 0, 2, &clip_rev) == 4);
    assert(fabsf(clip_fwd.edge[0].point.x - 264.0f) < 0.01f);
    assert(fabsf(clip_rev.edge[0].point.x - 264.0f) < 0.01f);

    // HOT_ACTOR-01: unnormalized length-100 normal clamps highlight before cast.
    ShineVertex a_verts[3] = {
        {-1.0f, 0.0f, 5.0f, 0.0f, 0.0f, -100.0f, 0.0f, 0.0f, 0xffffffffu},
        { 1.0f, 0.0f, 5.0f, 0.0f, 0.0f, -100.0f, 1.0f, 0.0f, 0xffffffffu},
        { 0.0f, 1.0f, 5.0f, 0.0f, 0.0f, -100.0f, 0.5f, 1.0f, 0xffffffffu}
    };
    uint8_t a_strips[4] = {3, 0, 1, 2};
    ShineDynamicMesh a_mesh;
    assert(shine_dynamic_mesh_init(&a_mesh, a_verts, 3, a_strips, sizeof a_strips));
    ShineWeights a_weights[3] = {
        {.bone = {0}, .weight = {255}},
        {.bone = {0}, .weight = {255}},
        {.bone = {0}, .weight = {255}}
    };
    ShineMaterial a_mat = shine_material(NULL, SHINE_OPAQUE, 0);
    alignas(max_align_t) uint8_t a_buf[2048];
    size_t a_sz = shine_actor_size(&a_mesh, a_weights, 3);
    assert(a_sz > 0 && a_sz <= sizeof a_buf);
    ShineActor *act = shine_actor_prepare(a_buf, a_sz, &a_mesh, a_weights, 3, 1, &a_mat);
    assert(act != NULL);
    shine_actor_set_highlight(act, 0xffff0000u);
    assert(shine_actor_highlight(act) == 0x00ff0000u);
    ShineView lit_view = {
        .width = 640.0f, .height = 480.0f,
        .focal_x = 320.0f, .focal_y = 240.0f, .near_z = 0.5f,
        .ambient = shz_vec3_init(0.2f, 0.2f, 0.2f),
        .light_count = 1,
        .lights = {{shz_vec3_init(0.0f, 0.0f, -1.0f), shz_vec3_init(1.0f, 1.0f, 1.0f)}}
    };
    shz_mat4x4_init_identity(&lit_view.camera);
    shz_mat4x4_t pose[1];
    shz_mat4x4_init_identity(&pose[0]);
    ShineWorkspace a_work;
    assert(shine_project_actor(&lit_view, act, NULL, pose, 1, false, &a_work) ==
           SHINE_BLOCK_VISIBLE);
    assert(a_work.points[0].oargb == 0x00ff0000u);

    // Stage tests: primary vs alternate vs LOD cell behavior.
    typedef struct {
        ShineWorldHeader hdr;
        ShineWorldMaterialDesc mat;
        ShineWorldBlock blocks[3];
        ShineWorldCell cells[3];
        uint16_t refs[3];
        uint16_t pad;
        ShineWorldPos pos0[3];
        ShineWorldCorner16 c0[3];
        ShineWorldPos pos1[3];
        ShineWorldCorner16 c1[3];
        ShineWorldPos pos2[3];
        ShineWorldCorner16 c2[3];
    } MultiCellStage;
    MultiCellStage mcs;
    memset(&mcs, 0, sizeof mcs);
    mcs.hdr = (ShineWorldHeader){
        .magic = SHINE_WORLD_MAGIC, .version = SHINE_WORLD_VERSION,
        .total_bytes = sizeof mcs, .block_count = 3, .material_count = 1,
        .cell_count = 3, .ref_count = 3,
        .blocks_offset = (uint32_t)offsetof(MultiCellStage, blocks),
        .materials_offset = (uint32_t)offsetof(MultiCellStage, mat),
        .cells_offset = (uint32_t)offsetof(MultiCellStage, cells),
        .refs_offset = (uint32_t)offsetof(MultiCellStage, refs),
        .data_offset = (uint32_t)offsetof(MultiCellStage, pos0)
    };
    ShineMaterial plain_m = shine_material(NULL, SHINE_OPAQUE, 0);
    mcs.mat = (ShineWorldMaterialDesc){
        .pcw = plain_m.header[0], .isp = plain_m.header[1],
        .tsp_base = plain_m.header[2], .tcw_init = plain_m.header[3],
        .tex_group = SHINE_WORLD_NO_TEX, .tex_slot = SHINE_WORLD_NO_TEX,
        .list = SHINE_WLIST_OPAQUE, .flags = SHINE_WFLAG_PLAIN
    };
    // Block 0: primary cell 0 tagged with coarse cell 2 at x=95, z=100.
    mcs.pos0[0] = (ShineWorldPos){95.0f, -5.0f, 100.0f};
    mcs.pos0[1] = (ShineWorldPos){95.0f,  5.0f, 100.0f};
    mcs.pos0[2] = (ShineWorldPos){95.0f,  0.0f, 100.0f};
    // Block 1 (cell 1, alternate variant == 1): in front at z=10.
    mcs.pos1[0] = (ShineWorldPos){-1.0f, -1.0f, 10.0f};
    mcs.pos1[1] = (ShineWorldPos){ 1.0f, -1.0f, 10.0f};
    mcs.pos1[2] = (ShineWorldPos){ 0.0f,  1.0f, 10.0f};
    // Block 2 (cell 2, coarse LOD variant): same off-axis bounds, different color.
    mcs.pos2[0] = mcs.pos0[0]; mcs.pos2[1] = mcs.pos0[1]; mcs.pos2[2] = mcs.pos0[2];
    for (unsigned i = 0; i < 3; ++i) {
        uint16_t fl = i == 2 ? SHINE_CORNER_EOL : 0;
        mcs.c0[i] = (ShineWorldCorner16){(uint16_t)(16u * i), fl, 0, 0xff111111u};
        mcs.c1[i] = (ShineWorldCorner16){(uint16_t)(16u * i), fl, 0, 0xff222222u};
        mcs.c2[i] = (ShineWorldCorner16){(uint16_t)(16u * i), fl, 0, 0xff333333u};
    }
    mcs.blocks[0] = (ShineWorldBlock){
        .low = {95.0f, -5.0f, 100.0f}, .high = {95.0f, 5.0f, 100.0f},
        .pos_count = 3, .corner_count = 3, .material = 0,
        .list = SHINE_WLIST_OPAQUE, .flags = SHINE_WFLAG_PLAIN | SHINE_WFLAG_UV16,
        .pos_offset = (uint32_t)offsetof(MultiCellStage, pos0),
        .corner_offset = (uint32_t)offsetof(MultiCellStage, c0),
        .tan_sq = -1.0f, .corner_mode = SHINE_CORNER_UV16
    };
    mcs.blocks[1] = (ShineWorldBlock){
        .low = {-1.0f, -1.0f, 10.0f}, .high = {1.0f, 1.0f, 10.0f},
        .pos_count = 3, .corner_count = 3, .material = 0,
        .list = SHINE_WLIST_OPAQUE, .flags = SHINE_WFLAG_PLAIN | SHINE_WFLAG_UV16,
        .pos_offset = (uint32_t)offsetof(MultiCellStage, pos1),
        .corner_offset = (uint32_t)offsetof(MultiCellStage, c1),
        .tan_sq = -1.0f, .corner_mode = SHINE_CORNER_UV16
    };
    mcs.blocks[2] = mcs.blocks[0];
    mcs.blocks[2].pos_offset = (uint32_t)offsetof(MultiCellStage, pos2);
    mcs.blocks[2].corner_offset = (uint32_t)offsetof(MultiCellStage, c2);
    mcs.refs[0] = 0; mcs.refs[1] = 1; mcs.refs[2] = 2;
    mcs.cells[0].first[SHINE_WLIST_OPAQUE] = 0;
    mcs.cells[0].count[SHINE_WLIST_OPAQUE] = 1;
    mcs.cells[0].variant = 0;
    mcs.cells[0].reserved = SHINE_STAGE_LOD_TAG | 2u;
    mcs.cells[1].first[SHINE_WLIST_OPAQUE] = 1;
    mcs.cells[1].count[SHINE_WLIST_OPAQUE] = 1;
    mcs.cells[1].variant = 1; // ordinary alternate
    mcs.cells[2].first[SHINE_WLIST_OPAQUE] = 2;
    mcs.cells[2].count[SHINE_WLIST_OPAQUE] = 1;
    mcs.cells[2].variant = SHINE_STAGE_LOD_VARIANT;

    alignas(32) uint8_t sbuf[4096];
    ShineStage *st = shine_stage_open(sbuf, sizeof sbuf, &mcs, sizeof mcs, NULL, 0);
    assert(st != NULL);

    // HOT_STAGE-04 & 06: off-axis focal=100, x=95, z=100, extent=10 -> 10 px.
    // Automatic BVH skips variant==1; detail=8 keeps fine (0xff111111), detail=12 picks coarse (0xff333333).
    ShineView lod_view = {
        .width = 400.0f, .height = 200.0f,
        .focal_x = 100.0f, .focal_y = 100.0f, .near_z = 1.0f
    };
    shz_mat4x4_init_identity(&lod_view.camera);
    alignas(32) uint32_t spkt[16][8];
    shine_stage_set_detail(st, 8.0f);
    assert(shine_stage_prepare_view(st, &lod_view) == (1u << SHINE_WLIST_OPAQUE));
    ShineWriter sw = shine_writer_ram(spkt, 16);
    assert(shine_stage_emit_list(st, SHINE_WLIST_OPAQUE, &sw, NULL));
    assert(16 - sw.max_packets == 4); // only cell 0 emitted, not variant 1
    assert(spkt[1][6] == 0xff111111u);

    shine_stage_set_detail(st, 12.0f);
    assert(shine_stage_prepare_view(st, &lod_view) == (1u << SHINE_WLIST_OPAQUE));
    sw = shine_writer_ram(spkt, 16);
    assert(shine_stage_emit_list(st, SHINE_WLIST_OPAQUE, &sw, NULL));
    assert(16 - sw.max_packets == 4 && spkt[1][6] == 0xff333333u);

    // Alternate cell 1 remains explicitly selectable.
    const uint16_t alt_cid = 1;
    assert(shine_stage_prepare_cells(st, &lod_view, &alt_cid, 1) == (1u << SHINE_WLIST_OPAQUE));
    sw = shine_writer_ram(spkt, 16);
    assert(shine_stage_emit_list(st, SHINE_WLIST_OPAQUE, &sw, NULL));
    assert(spkt[1][6] == 0xff222222u);

    // HOT_STAGE-01: failed prepare clears prepared without advancing stamp/stats.
    uint16_t stamp_before = shine_stage_scene(st)->frame_stamp;
    unsigned drawn_before = shine_stage_stats(st)->blocks_drawn;
    assert(shine_stage_prepare_cells(st, &lod_view, NULL, 1) == 0);
    assert(shine_stage_scene(st)->frame_stamp == stamp_before);
    assert(shine_stage_stats(st)->blocks_drawn == drawn_before);
    sw = shine_writer_ram(spkt, 16);
    assert(!shine_stage_emit_list(st, SHINE_WLIST_OPAQUE, &sw, NULL));

    // HOT_STAGE-02: invalid cell IDs rejected uniformly on both sides of cell_count.
    const uint16_t bad_short[2] = {0, 99};
    const uint16_t bad_long[4] = {0, 1, 99, 0};
    assert(shine_stage_prepare_cells(st, &lod_view, bad_short, 2) == 0);
    assert(shine_stage_prepare_cells(st, &lod_view, bad_long, 4) == 0);

    // HOT_STAGE-08: two incomplete emissions increment lists_full to 2.
    assert(shine_stage_prepare_cells(st, &lod_view, &alt_cid, 1) == (1u << SHINE_WLIST_OPAQUE));
    ShineWriter tiny = shine_writer_ram(spkt, 1);
    assert(!shine_stage_emit_list(st, SHINE_WLIST_OPAQUE, &tiny, NULL));
    assert(!shine_stage_emit_list(st, SHINE_WLIST_OPAQUE, &tiny, NULL));
    assert(shine_stage_stats(st)->lists_full == 2);

    // Renderer and frame safety checks.
    ShineRendererSize rsz = shine_renderer_size(8, 4);
    alignas(32) uint8_t rbuf1[4096], rbuf2[4096];
    assert(rsz.bytes <= sizeof rbuf1);
    ShineRenderer *r1 = shine_renderer_open(rbuf1, sizeof rbuf1, 8, 4);
    ShineRenderer *r2 = shine_renderer_open(rbuf2, sizeof rbuf2, 8, 4);
    assert(r1 && r2);

    // HOT_FRAME-04: NULL writer fails cleanly.
    assert(shine_frame_begin_writer(r1, &lit_view, NULL, ram_open, ram_close) == NULL);

    alignas(32) uint32_t fpkt[64][8];
    ShineWriter fw = shine_writer_ram(fpkt, 64);
    ShineFrame *f = shine_frame_begin_writer(r1, &lit_view, &fw, ram_open, ram_close);
    assert(f != NULL);

    // HOT_FRAME-02: reopening active renderer storage fails cleanly.
    assert(shine_renderer_open(rbuf1, sizeof rbuf1, 8, 4) == NULL);
    // HOT_FRAME-07: second renderer cannot begin while first is active.
    assert(shine_frame_begin_writer(r2, &lit_view, &fw, ram_open, ram_close) == NULL);

    // HOT_FRAME-01: mutating exposed stats.queued does not drop deferred draws.
    ShineMaterial blend_m = shine_material(NULL, SHINE_ALPHA, 0);
    ShineSprite sp = {.x = 4, .y = 4, .width = 16, .height = 16, .depth = 1.0f, .argb = ~0u};
    assert(shine_frame_draw_sprite(f, &blend_m, sp));
    shine_frame_pvr(f)->stats.queued = 0;
    // HOT_FRAME-03: pass callback can read shine_active_view(), nested draw fails.
    pass_saw_view = false;
    pass_nested_rejected = false;
    assert(shine_frame_draw_pass(f, SHINE_SOLID, check_pass_callback, f));
    assert(pass_saw_view && pass_nested_rejected);
    // HOT_FRAME-06: NULL actor rejected cleanly.
    assert(!shine_frame_draw_actor(f, NULL, NULL, pose, 1));
    assert(!shine_frame_end(f));
    assert(64 - fw.max_packets == 3); // deferred sprite still emitted despite stats.queued=0!

    // Now r2 can begin cleanly after r1 ended.
    fw = shine_writer_ram(fpkt, 64);
    ShineFrame *f2 = shine_frame_begin_writer(r2, &lit_view, &fw, ram_open, ram_close);
    assert(f2 != NULL && shine_frame_end(f2));

    // Sprite tests: UV16 quad normalization, sub-ULP width, particle count.
    ShineTexture tex = {.width = 32, .height = 32, .levels = 1,
                        .format = SHINE_RGB565, .vram = (void *)0xa4002000u};
    ShineMaterial uv16_cull = shine_material(&tex, SHINE_OPAQUE, 0);
    uv16_cull.header[0] |= SHINE_PCW_UV16_BIT;
    uv16_cull.header[1] |= SHINE_ISP_UV16_BIT;
    fw = shine_writer_ram(fpkt, 64);
    f = shine_frame_begin_writer(r1, &lit_view, &fw, ram_open, ram_close);
    ShineSprite quad_sp = {
        .x = 10, .y = 10, .width = 20, .height = 20, .depth = 1.0f,
        .u0 = 0.0f, .v0 = 0.0f, .u1 = 0.1f, .v1 = 1.0f, .argb = ~0u
    };
    ShineSprite sub_ulp = {
        .x = 1.0f, .y = 1.0f, .width = 0x1p-26f, .height = 4.0f, .depth = 1.0f,
        .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1, .argb = ~0u
    };
    assert(f && shine_frame_draw_sprite(f, &uv16_cull, quad_sp));
    assert(shine_frame_draw_sprite(f, &uv16_cull, sub_ulp));
    assert(shine_frame_end(f));
    assert(shine_frame_stats(f)->strips == 1);
    assert((fpkt[0][0] & SHINE_PCW_UV16_BIT) == 0);
    assert((fpkt[0][1] & (SHINE_ISP_CULL_MASK | SHINE_ISP_UV16_BIT)) == 0);

    // HOT_SPRITES-03: 3 visible particles with 0 budget -> transformed == 1, strips == 0.
    ShineParticle parts[3] = {
        {shz_vec3_init(0, 0, 5), 1.0f, ~0u},
        {shz_vec3_init(0, 0, 6), 1.0f, ~0u},
        {shz_vec3_init(0, 0, 7), 1.0f, ~0u}
    };
    ShineParticles pbatch = {.items = parts, .count = 3, .material = &plain_m};
    fw = shine_writer_ram(fpkt, 1); // not enough for 1 header + 2 sprite packets
    f = shine_frame_begin_writer(r1, &lit_view, &fw, ram_open, ram_close);
    assert(f && shine_frame_draw_particles(f, &pbatch) && !shine_frame_end(f));
    assert(shine_frame_stats(f)->transformed == 1 && shine_frame_stats(f)->strips == 0);

    // HOT_DRAW-01 & 03: malformed live strips rejected; finite writer stops on first fail.
    uint8_t bad_stream[1] = {3};
    ShineDynamicMesh bad_mesh = {.vertices = a_verts, .strips = bad_stream,
                                 .vertex_count = 3, .strip_bytes = 1};
    fw = shine_writer_ram(fpkt, 64);
    f = shine_frame_begin_writer(r1, &lit_view, &fw, ram_open, ram_close);
    assert(f && shine_frame_draw_dynamic_mesh(f, &bad_mesh, NULL, &plain_m) && !shine_frame_end(f));
    assert(shine_frame_stats(f)->vertices == 0 && shine_frame_stats(f)->rejected == 1);

    // Budget 5 blocks a 5-vert strip and stops before the 3-vert strip.
    ShineVertex s5_verts[5] = {
        {-1, 0, 5, 0, 0, -1, 0, 0, ~0u}, {0, 0, 5, 0, 0, -1, 0, 0, ~0u},
        { 0, 1, 5, 0, 0, -1, 0, 0, ~0u}, {1, 0, 5, 0, 0, -1, 0, 0, ~0u},
        { 1, 1, 5, 0, 0, -1, 0, 0, ~0u}
    };
    uint8_t two_strips[10] = {5, 0, 1, 2, 3, 4, 3, 0, 1, 2};
    ShineDynamicMesh two_mesh;
    assert(shine_dynamic_mesh_init(&two_mesh, s5_verts, 5, two_strips, sizeof two_strips));
    fw = shine_writer_ram(fpkt, 5);
    f = shine_frame_begin_writer(r1, &lit_view, &fw, ram_open, ram_close);
    assert(f && shine_frame_draw_dynamic_mesh(f, &two_mesh, NULL, &plain_m) && !shine_frame_end(f));
    assert(fw.max_packets == 5 && shine_frame_stats(f)->strips == 0);
}

#include <shine/shadow_field.h>
#include <shine/pvr/contour.h>
#include <shine/pvr/occluder.h>
#include <shine/pvr/receiver.h>
#include <shine/pvr/uv16.h>
#include <shine/pvr/wall.h>

static void test_round3_regressions(void)
{
    // HDR_SHADOW_FIELD-01 & 03: zero-plane hull with NULL planes; NaN fails closed.
    ShineShadowHull hull = {{-1, -1, -1}, {1, 1, 1}, 0, 0};
    ShineShadowField sf = {&hull, NULL, 1};
    assert(shine_shadow_field_test(&sf, 0.0f, 0.0f, 0.0f));
    assert(!shine_shadow_field_test(&sf, 2.0f, 0.0f, 0.0f));
    uint32_t nan_bits = 0x7fc00000u;
    float nan_f;
    memcpy(&nan_f, &nan_bits, sizeof nan_f);
    assert(!shine_shadow_field_test(&sf, nan_f, 0.0f, 0.0f));

    // HDR_UV16-01: NaN whose payload sits in low 16 bits stays NaN, never Inf.
    float snan_f;
    uint32_t snan_bits = 0x7f800001u;
    memcpy(&snan_f, &snan_bits, sizeof snan_f);
    uint16_t h = shine_uv16_half(snan_f);
    assert((h & 0x7f80u) == 0x7f80u && (h & 0x007fu) != 0u);
    assert(shine_uv16_half(shine_bits_f32(0x7f800000u)) == 0x7f80u);
    assert(shine_uv16_half(shine_bits_f32(0xff800000u)) == 0xff80u);

    // PVR_MATERIAL-01: texture spanning past 8 MiB VRAM end is rejected.
    ShineTexture oob_tex = {
        .vram = (void *)(uintptr_t)0x047fff00u,
        .format = SHINE_RGB565, .width = 64, .height = 64, .levels = 1
    };
    assert(shine_material(&oob_tex, SHINE_OPAQUE, 0).header[0] == 0);

    // PVR_SHADOW-01: huge finite off-screen vertex still marks volume visible.
    ShineShadowPoint sp[3] = {{-1e10f, -10.0f, 0.5f}, {1e10f, -10.0f, 0.5f}, {320.0f, 1e10f, 0.5f}};
    uint16_t si[3] = {0, 1, 2};
    ShineShadow huge_sh = {sp, si, 1, NULL};
    assert(shine_shadow_visible(&huge_sh, NULL));

    // PVR_PVR-02: shine_pvr_begin rejects misaligned SQ address word.
    ShinePvr pvr_bad;
    ShineView v = shine_view(shz_vec3_init(0, 0, 0), shz_vec3_init(0, 0, -1), 60, 640, 480);
    uint32_t bad_cur = 16u;
    assert(!shine_pvr_begin(&pvr_bad, &v, &bad_cur));

    // HDR_GEOMETRY-01 & 02: midpoint and plane rounding must not false-cull.
    shz_mat4x4_t tx;
    shz_mat4x4_init_translation(&tx, -(float)(1u << 24) - 2.0f, 0.0f, 0.0f);
    shz_xmtrx_load_4x4(&tx);
    float lo1[3] = {(float)(1u << 24), -1.0f, 1.0f};
    float hi1[3] = {(float)(1u << 24) + 2.0f, 1.0f, 3.0f};
    assert(shine_box_classify(lo1, hi1, 16.0f, 16.0f, 4.0f, 4.0f, 0.0f, 0.0f) !=
           SHINE_BOX_OUTSIDE);
    const float H = (float)(1u << 28);
    assert(shine_box_intersects(shz_vec3_init(H + 32.0f, 1.0f, 3.0f),
                                shz_vec3_init(H, 0.0f, 0.0f),
                                shz_vec3_init(16.0f, 1.0f, 0.0f),
                                shz_vec3_init(16.0f, 0.0f, 1.0f),
                                1.0f, 1.0f, 2.0f, 2.0f, 0.0f));

    // HDR_WALL-01 & 02: rounded box center / huge box must not false-occlude.
    ShinePvrWall wall = {0};
    shine_pvr_wall_offer(&wall, shz_vec3_init(-16, -16, 0.1f), shz_vec3_init(656, -16, 0.1f),
                         shz_vec3_init(-16, 496, 0.1f), shz_vec3_init(656, 496, 0.1f),
                         640.0f, 480.0f);
    assert(wall.area > 0.0f);
    ShineProjection proj = {320.0f, 240.0f, 320.0f, 240.0f};
    shz_mat4x4_init_translation(&tx, 0.0f, 0.0f, 9.0f);
    shz_xmtrx_load_4x4(&tx);
    float wlo[3] = {-1.0f, -1.0f, 0.0f};
    float whi[3] = {1.0f, 1.0f, (float)(1u << 28)};
    assert(!shine_pvr_wall_hides(&wall, wlo, whi, &proj));

    // HDR_CONTOUR-01 & 03: far_offset overflow fails and clears side count.
    int16_t tet_strips[] = {4, 0, 1, 2, 3, 4, 2, 3, 0, 1};
    ShineContourFace faces[SHINE_CONTOUR_FACES];
    unsigned fc = shine_contour_compile(faces, 4, tet_strips, 10, 2);
    assert(fc == 4);
    float tet_pts[12] = {0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1};
    float ldir[3] = {0, 0, 1};
    int16_t out_idx[24];
    unsigned side_cnt = 99;
    assert(shine_contour_indices(faces, 0, 0, tet_pts, ldir, out_idx, &side_cnt) == 0);
    assert(side_cnt == 0);
    assert(shine_contour_indices(faces, fc, 32768u, tet_pts, ldir, out_idx, &side_cnt) == 0);
    assert(side_cnt == 0);

    // Baked and runtime connectivity must preserve both winding and order.
    const ShineContourLink tetra[] = {
        {0, 1, 2, 1, 3, 2}, {1, 3, 2, 2, 3, 0},
        {2, 3, 0, 3, 1, 0}, {3, 1, 0, 0, 1, 2}
    };
    int16_t baked[24];
    assert(!shine_contour_links(tetra, 4, 33, tet_pts, ldir, baked, &side_cnt));
    assert(!side_cnt);
    assert(!shine_contour_links(tetra, 65, 0, tet_pts, ldir, baked, &side_cnt));
    assert(!side_cnt);
    for (int i = 0; i < 27; ++i) {
        float light[] = {i % 3 - 1, (i / 3) % 3 - 1, (i / 9) % 3 - 1};
        for (unsigned far = 0; far <= 4; far += 4) {
            unsigned sides;
            memset(out_idx, 0xa5, sizeof out_idx);
            memset(baked, 0xa5, sizeof baked);
            unsigned n = shine_contour_indices(faces, fc, far, tet_pts, light,
                                               out_idx, &side_cnt);
            assert(shine_contour_links(tetra, 4, far, tet_pts, light, baked, &sides) == n);
            assert(sides == side_cnt && !memcmp(out_idx, baked, sizeof baked));
        }
    }

    // Every receding, open exit extrapolates to the same point without
    // changing the projected edge in the viewport. Test all four sides.
    for (unsigned axis = 0; axis < 4; ++axis) {
        float step = (axis & 1) ? 256.f : -256.f;
        shz_vec3_t ray = shz_vec3_init(axis < 2 ? step : 0, axis < 2 ? 0 : step, 32);
        shz_vec3_t delta = shz_vec3_init(ray.x * proj.scale_x, ray.y * proj.scale_y, ray.z);
        float near_pts[] = {-1, -2, 60, 1, -1, 62, 0, 3, 65};
        float rings[24];
        assert(shine_pvr_extrusion(&proj, near_pts, 3, ray, rings) == SHINE_EXTRUSION_OPEN);
        shz_vec3_t tip;
        assert(shine_pvr_extrusion_fan(rings, 3, delta, proj.cx, proj.cy, &tip));
        assert(tip.z == 0x1p-32f);
        for (unsigned i = 0; i < 3; ++i) {
            const float *a = rings + i * 4;
            const float *b = a + 12;
            float t = b[2] / a[2];
            assert(t > 0 && t < 1);
            assert(fabsf(a[0]*t + tip.x*(1-t) - b[0]) < 0.001f);
            assert(fabsf(a[1]*t + tip.y*(1-t) - b[1]) < 0.001f);
        }
        shz_vec3_t invalid = delta;
        invalid.z = -1;
        assert(!shine_pvr_extrusion_fan(rings, 3, invalid, proj.cx, proj.cy, &tip));
        invalid.z = 1;
        assert(!shine_pvr_extrusion_fan(rings, 3, invalid, proj.cx, proj.cy, &tip));
        rings[20 + (axis / 2)] = 160;
        assert(!shine_pvr_extrusion_fan(rings, 3, delta, proj.cx, proj.cy, &tip));
    }

    // A receding shadow can end just inside the screen while its
    // vanishing point lies below it. Preserve the true far cap.
    {
        float pts[] = {-1, 0, 50, 1, 2, 60, 0, -2, 45};
        float rings[24];
        shz_vec3_t ray = shz_vec3_init(5, 121, 100);
        assert(shine_pvr_extrusion(&proj, pts, 3, ray, rings) == SHINE_EXTRUSION_CLOSED);
        for (unsigned i = 0; i < 3; ++i) {
            ShinePoint want;
            shine_screen_point(&proj, shz_vec3_add(shine_load3(pts + 3*i), ray), false, &want);
            assert(rings[12 + 4*i] == want.x && rings[13 + 4*i] == want.y);
            assert(rings[14 + 4*i] == want.inverse_z);
        }
        pts[7] = 30;
        assert(shine_pvr_extrusion(&proj, pts, 3, ray, rings) == SHINE_EXTRUSION_CLIP);
        pts[7] = -2;
        pts[8] = 1;
        assert(shine_pvr_extrusion(&proj, pts, 3, ray, rings) == SHINE_EXTRUSION_CLIP);
    }

    // HDR_OCCLUDER-01: NaN end depth must never authorize a trim.
    ShineOccluder occ;
    assert(shine_pvr_occluder(&occ, shz_vec3_init(0, 0, 1.0f),
                              shz_vec3_init(128, 0, 1.0f),
                              shz_vec3_init(0, 128, 1.0f), 32.0f, 128.0f));
    float ext_pts[16] = {
        16, 16, 0.5f, 2,  24, 16, 0.5f, 2,
        32, 32, 0.5f, 2,  32, 32, nan_f, 2
    };
    assert(!shine_pvr_trim_extrusion(ext_pts, 2, &occ, 1));
    assert(ext_pts[8] == 32.0f);
}

// Every point of a shortened end ring lies inside the surface's inset
// edges and behind its depth cutoff.
static void check_trim_planes(const ShineOccluder *surface, const float *ring)
{
    for (unsigned i = 0; i < 3; ++i, ring += 4) {
        for (unsigned j = 0; j <= surface->edges; ++j) {
            shz_vec3_t p = surface->plane[j];
            double limit = j == surface->edges ? ring[2] : 0;
            assert((double)p.x * ring[0] + (double)p.y * ring[1] + p.z > limit);
        }
    }
}

static void test_extrusion_trim(void)
{
    const ShineProjection view = {64, 64, 64, 64};
    const float cap[] = {-1, 0, 2, 0, -.9375f, 3, 0, .25f, 6};
    shz_vec3_t last = shz_vec3_init(128, 160, .7f);
    ShineOccluder floor;
    assert(shine_pvr_occluder_strip(&floor, shz_vec3_init(0, 80, .7f),
                                    shz_vec3_init(128, 80, .7f),
                                    shz_vec3_init(0, 160, .7f), &last, 112, 128));
    float original[24] = {0}, cut[24];
    for (unsigned i = 3; i < 24; i += 4) original[i] = (float)i;
    assert(shine_pvr_extrusion(&view, cap, 3, shz_vec3_init(0, 40, 3), original) ==
           SHINE_EXTRUSION_OPEN);

    // Only the end ring moves toward the cap. The fourth lane belongs to the caller.
    memcpy(cut, original, sizeof cut);
    assert(shine_pvr_trim_extrusion(cut, 3, &floor, 1));
    assert(!memcmp(cut, original, 12 * sizeof(float)));
    for (unsigned i = 12; i < 24; i += 4) {
        assert(cut[i + 3] == original[i + 3]);
        assert(cut[i + 1] > original[i - 11] && cut[i + 1] < original[i + 1]);
    }
    check_trim_planes(&floor, cut + 12);

    // A surface behind the end, or one too narrow for it, cuts nothing.
    ShineOccluder behind = floor, narrow = floor;
    behind.plane[behind.edges] = shz_vec3_init(0, 0, .01f);
    narrow.right = original[12];
    const ShineOccluder *rejected[] = {&behind, &narrow};
    for (unsigned i = 0; i < 2; ++i) {
        memcpy(cut, original, sizeof cut);
        assert(!shine_pvr_trim_extrusion(cut, 3, rejected[i], 1));
        assert(!memcmp(cut, original, sizeof cut));
    }
}

static void test_sphere_view(void)
{
    shz_mat4x4_t m;
    shz_mat4x4_init_identity(&m);
    ShineSphereView v = shine_sphere_view(&m, 320, -320, 320, 240, 1);
    assert(shine_sphere_visible(&v, shz_vec3_init(0, 0, -1), 2));
    assert(!shine_sphere_visible(&v, shz_vec3_init(0, 0, -2), 2));
    assert(!shine_sphere_visible(&v, shz_vec3_init(-12, 0, 10), 1));
    assert(!shine_sphere_visible(&v, shz_vec3_init(0, 9, 10), 1));

    // Reuse the same address with a scaled and sheared camera.
    m.col[0].x = 3;
    m.col[0].z = -2;
    v = shine_sphere_view(&m, 320, -320, 320, 240, 1);
    assert(shine_sphere_visible(&v, shz_vec3_init(-12, 0, 10), 1));
    assert(shine_sphere_visible(&v, shz_vec3_init(0, 0, -2), 2));
    assert(!shine_sphere_visible(&v, shz_vec3_init(16, 0, 10), 1));

    // Independently pull all five plane normals through the matrix in
    // double precision. Include rank-deficient transforms.
    uint32_t state = 1;
    for (unsigned sample = 0; sample < 1024; ++sample) {
        for (unsigned i = 0; i < 3; ++i) {
            state = state * 1664525u + 1013904223u;
            uint32_t r = sample % 31 ? state : 0x808080u;
            m.col[i].x = ((int)(r & 255) - 128) / 16.0f;
            m.col[i].y = ((int)((r >> 8) & 255) - 128) / 16.0f;
            m.col[i].z = ((int)((r >> 16) & 255) - 128) / 16.0f;
        }
        v = shine_sphere_view(&m, 537, -419, 343, 251, 0.5f);
        for (int sign = -1; sign <= 1; sign += 2) {
            double x = 0, y = 0, z = 0;
            for (unsigned i = 0; i < 3; ++i) {
                double d = m.col[i].z;
                double a = 537.0 * m.col[i].x + sign * 343.0 * d;
                double b = -419.0 * m.col[i].y + sign * 251.0 * d;
                x += a * a;
                y += b * b;
                z += d * d;
            }
            assert(v.x_radius >= sqrt(x));
            assert(v.y_radius >= sqrt(y));
            assert(v.z_radius >= sqrt(z));
        }
    }
}

static ShineFrame *s_pass_frame;
static const ShineMaterial *s_pass_mat;
static const ShineDynamicMesh *s_pass_dyn;

static void pass_emit_same_material(const void *data)
{
    (void)data;
    ShinePvr *pvr = shine_frame_pvr(s_pass_frame);
    ShineGeometry g = {.material = s_pass_mat, .dynamic = *s_pass_dyn};
    shine_emit_geometry(pvr, &g, SHINE_SOLID);
}

static void test_pvr_submit_pro_regressions(void)
{
    ShineView v = shine_view(shz_vec3_init(0, 0, 0), shz_vec3_init(0, 0, 1),
                             60, 640, 480);
    ShineVertex verts[3] = {
        {-1.0f, -1.0f, 4.0f, 0, 0, -1, 0, 0, ~0u},
        { 1.0f, -1.0f, 4.0f, 0, 0, -1, 1, 0, ~0u},
        { 0.0f,  1.0f, 4.0f, 0, 0, -1, 0, 1, ~0u},
    };
    uint8_t strips[4] = {3, 0, 1, 2};
    ShineDynamicMesh dyn = {0};
    assert(shine_dynamic_mesh_init(&dyn, verts, 3, strips, sizeof strips));

    // PVR_SUBMIT_PRO-05: zero PCW or bad blend rejected on immediate emit.
    uint32_t pkts[32][8] __attribute__((aligned(32)));
    ShineWriter w = shine_writer_ram(pkts, 32);
    ShinePvr pvr;
    assert(shine_pvr_begin_writer(&pvr, &v, &w));
    ShineMaterial bad_pcw = {.blend = SHINE_OPAQUE};
    ShineGeometry g_bad = {.material = &bad_pcw, .dynamic = dyn};
    shine_emit_geometry(&pvr, &g_bad, SHINE_SOLID);
    assert(pvr.stats.rejected == 1u && pvr.stats.headers == 0u);

    ShineMaterial bad_blend = shine_material(NULL, SHINE_OPAQUE, 0);
    bad_blend.blend = (ShineBlend)99;
    g_bad.material = &bad_blend;
    shine_emit_geometry(&pvr, &g_bad, SHINE_SOLID);
    assert(pvr.stats.rejected == 2u && pvr.stats.headers == 0u);

    // PVR_SUBMIT_PRO-06: DRAW_PASS invalidates cached header before entry.
    ShineMaterial solid = shine_material(NULL, SHINE_OPAQUE, 0);
    w = shine_writer_ram(pkts, 32);
    ShineRendererSize rs = shine_renderer_size(8, 8);
    alignas(32) uint8_t rbuf[4096];
    assert(rs.bytes <= sizeof rbuf);
    ShineRenderer *ren = shine_renderer_open(rbuf, rs.bytes, 8, 8);
    assert(ren != NULL);
    ShineFrame *f = shine_frame_begin_writer(ren, &v, &w, ram_open, ram_close);
    assert(f != NULL);
    assert(shine_frame_draw_dynamic_mesh(f, &dyn, NULL, &solid));
    assert(shine_frame_stats(f)->headers == 1u);
    s_pass_frame = f;
    s_pass_mat = &solid;
    s_pass_dyn = &dyn;
    assert(shine_frame_draw_pass(f, SHINE_SOLID, pass_emit_same_material, NULL));
    assert(shine_frame_stats(f)->headers == 2u);
    assert(shine_frame_end(f));
}

static void test_lit_corners(void)
{
    static const float points[] = {
        1, 2, 0.5f, 0.75f, 3, 4, 0.25f, 1.5f, 5, 6, 0.125f, 0,
    };
    static const ShineLitCorner corners[] = {
        {0, 0xe000, -256, 0}, {1, 0xe000, 256, 256}, {2, 0xf000, 0, 1024},
        {2, 0xe000, 0, 0}, {1, 0xe000, 256, 256}, {0, 0xf000, 512, 1024},
    };
    _Alignas(32) uint32_t actual[6 * 8 + 1], expected[6 * 8];
    actual[48] = 0xdeadbeef;
    assert(shine_sq_emit_lit_corners(actual, points, corners, 0, 1) == actual);
    assert(shine_sq_emit_lit_corners(actual, points, corners, 6, 1.0f / 1024) ==
           actual + 48);
    for (unsigned i = 0; i < 6; ++i) {
        const float *p = points + (i < 3 ? i : 5 - i) * 4;
        shine_sq_emit_vtx_intens(expected + i * 8,
            i % 3 == 2 ? SHINE_PVR_EOL : SHINE_PVR_VERTEX,
            p[0], p[1], p[2], corners[i].u / 1024.0f, corners[i].v / 1024.0f,
            p[3], p[3] - 1);
    }
    assert(!memcmp(actual, expected, sizeof expected) && actual[48] == 0xdeadbeef);
    ShineLitSample packed[6];
    for (unsigned i = 0; i < 6; ++i)
        assert(shine_lit_sample(packed + i, corners[i].point, i % 3 == 2,
                                corners[i].u / 1024.0f, corners[i].v / 1024.0f));
    assert(!shine_lit_sample(packed, 256, true, 0, 0));
    assert(!shine_lit_sample(packed, 1, true, 0.1234567f, 0));
    memset(actual, 0, sizeof expected);
    assert(shine_sq_emit_lit_samples(actual, points, packed, 0) == actual);
    assert(shine_sq_emit_lit_samples(actual, points, packed, 6) == actual + 48);
    assert(!memcmp(actual, expected, sizeof expected) && actual[48] == 0xdeadbeef);
    static const int16_t strips[] = {
         3, 0, -256, 0, 1, 256, 256, 2, 0, 1024,
        -3, 2, 0, 0, 1, 256, 256, 0, 512, 1024,
    };
    memset(actual, 0, sizeof expected);
    assert(shine_sq_emit_lit_strips(actual, points, strips, 2, true,
                                    1.0f / 1024) == actual + 48);
    assert(!memcmp(actual, expected, sizeof expected) && actual[48] == 0xdeadbeef);
    const int16_t plain[] = {-3, 0, 1, 2};
    for (unsigned i = 0; i < 3; ++i)
        expected[8*i+4] = expected[8*i+5] = 0;
    assert(shine_sq_emit_lit_strips(actual, points, plain, 1, false, 0) == actual + 24);
    assert(!memcmp(actual, expected, sizeof expected));
}

static void test_outline(void)
{
    const uint32_t color = 0xff123456;
    static const ShineCelPoint points[] = {
        {.sx = 0, .sy = 0, .ooz = .25f},
        {.sx = 0, .sy = 1, .ooz = .50f},
        {.sx = 1, .sy = 0, .ooz = .75f},
        {.sx = 1, .sy = 1, .ooz = .75f},
    };
    static const int16_t strips[] = {
        5, 0, 1, 2, 0, 1,       // front, back, front
        -3, 2, 1, 0,             // reversed
        3, 2, 1, 0,              // culled
        4, 0, 1, 2, 3,           // continuous
        2, 0, 1,
    };
    static const unsigned order[] = {0, 1, 2, 2, 0, 1, 2, 1, 0, 0, 1, 2, 3};
    _Alignas(32) uint32_t actual[13 * 8 + 1] = {0}, expected[13 * 8] = {0};
    actual[104] = 0xdeadbeef;
    assert(shine_sq_emit_outline(actual, points, NULL, 0, color) == actual);
    assert(shine_sq_emit_outline(actual, points, strips, 5, color) == actual + 104);
    for (unsigned i = 0; i < 13; ++i) {
        const ShineCelPoint *p = points + order[i];
        uint32_t cmd = i == 2 || i == 5 || i == 8 || i == 12 ?
                       SHINE_PVR_EOL : SHINE_PVR_VERTEX;
        shine_sq_emit_vtx_plain_pos(expected + i * 8, cmd, &p->sx, color);
    }
    assert(!memcmp(actual, expected, sizeof expected) && actual[104] == 0xdeadbeef);
}

static const uint32_t cel_colors[] = {0xff102030u, 0xff90abcdu};

static void test_cel_strips(void)
{
    const ShineProjection view = {1, 1, 0, 0};
    // The shared BC edge crosses y=.5. Check both uses of the directed
    // intersection, including the signed UV on the first and last point.
    static const ShineCelPoint points[] = {
        {1, 0, 0, .5f, 1, 0, 0, 2},
        {0, 0, 1, .5f, -1, 0, 2, 2},
        {1, 1, 0, .5f, 1, 2, 0, 2},
        {0, 1, 1, .5f, -1, 2, 2, 2},
    };
    static const int16_t strips[] = {
        4, 0, -256, 0, 1, -256, 256, 2, 256, 0, 3, 256, 256,
        -3, 0, -256, 0, 1, -256, 256, 2, 256, 0, // back face
        0
    };
    _Alignas(32) uint32_t out[10 * 8 + 1] = {0};
    out[80] = 0xdeadbeef;
    assert(shine_sq_emit_cel_strips(out, points, NULL, 0, 1.f, cel_colors,
                                    &view) == out);
    assert(shine_sq_emit_cel_strips(out, points, strips, 3, 1.f/256.f, cel_colors,
                                    &view) == out + 80);
    assert(out[80] == 0xdeadbeef);
    unsigned shared = 0;
    float expected[] = {.5f, .5f, .5f, 0.f, .5f};
    for (unsigned i = 0; i < 10; ++i) {
        uint32_t *v = out + i * 8;
        assert(v[0] == (i % 5 == 4 ? SHINE_PVR_EOL : SHINE_PVR_VERTEX));
        shared += memcmp(v + 1, expected, sizeof expected) == 0;
    }
    assert(shared == 2);
}

// The host can check the SH-4 cursor arithmetic without writing to the queues.
static void test_direct_ta_cursor(void)
{
    ShineSqStream stream = {.direct_ta = 1};
    uintptr_t start = SHINE_SQ_TA_BASE;
    shine_sq_wrap_ta(&stream, start);
    assert(shine_sq_ta_cursor(&stream) == start);

    // Starting a new burst after 2048 packets reuses the first queue address.
    // The logical cursor must retain the 64 KiB already sent.
    stream.sq = (uint32_t *)((uintptr_t)stream.sq + 65536);
    assert(shine_sq_ta_cursor(&stream) == start + 65536);
    shine_sq_wrap_ta(&stream, shine_sq_ta_cursor(&stream));
    assert((uintptr_t)stream.sq == SHINE_SQ_APERTURE);
    assert(shine_sq_ta_cursor(&stream) == start + 65536);
    stream.sq = (uint32_t *)((uintptr_t)stream.sq + 32);
    assert(shine_sq_ta_cursor(&stream) == start + 65536 + 32);

    // The last logical slot maps to SQ1 at the end of the first 64 KiB.
    // Two more packets wrap the logical cursor at 8 MiB.
    shine_sq_wrap_ta(&stream, start + 0x800000 - 32);
    assert((uintptr_t)stream.sq == SHINE_SQ_APERTURE + 65536 - 32);
    stream.sq = (uint32_t *)((uintptr_t)stream.sq + 64);
    assert(shine_sq_ta_cursor(&stream) == start + 32);
}

static void test_modifier_packet(void)
{
    _Alignas(32) uint32_t out[25];
    const float points[] = {1.5f, -0.0f, 0.25f, -43.0f, 12.0f, 0.5f,
                            0.0f, 480.0f, 1.0f};
    for (unsigned start = 0; start <= 8; start += 8) {
        memset(out, 0xff, sizeof out);
        uint32_t *end = shine_sq_emit_modifier(out + start, points, points + 3, points + 6);
        assert(end == out + start + 16 && *end == UINT32_MAX);
        assert(out[start] == SHINE_PVR_EOL);
        assert(!memcmp(out + start + 1, points, sizeof points));
        for (unsigned i = 10; i < 16; ++i)
            assert(out[start + i] == 0);
    }
}

static void test_modifier_side(void)
{
    _Alignas(32) uint32_t out[49];
    float p[4][3] = {{12, 2, .1f}, {13, 2, .125f}, {196, 120, .5f}, {197, 120, .625f}};
    for (unsigned start = 0; start <= 8; start += 8) {
        for (unsigned last = 0; last < 2; ++last) {
            for (int shift = -1; shift <= 1; ++shift) {
                p[1][0] = p[0][0] + (float)shift;
                p[3][0] = p[2][0] + (float)shift;
                memset(out, 0xff, sizeof out);
                uint32_t pcw = last ? 0x81800040u : 0;
                uint32_t *a = out + start;
                uint32_t *end = shine_sq_emit_modifier_side(a, p[0], p[1], p[2], p[3],
                                                            pcw, 1u << 29);
                uint32_t *b = a + 16 + 8 * last;
                assert(end == b + 16 && *end == UINT32_MAX);
                assert(*a == SHINE_PVR_EOL && *b == SHINE_PVR_EOL);
                assert(!memcmp(a + 1, p[0], 12));
                assert(!memcmp(a + 4, p[shift > 0 ? 2 : 3], 12));
                assert(!memcmp(a + 7, p[1], 12));
                assert(!memcmp(b + 1, p[shift > 0 ? 1 : 0], 12));
                assert(!memcmp(b + 4, p[2], 12));
                assert(!memcmp(b + 7, p[3], 12));
                if (last)
                    assert(a[16] == pcw && a[17] == (1u << 29));
            }
        }
    }
}

int main(int argc, char **argv)
{
    assert(argc >= 5);
    test_direct_ta_cursor();
    test_lit_corners();
    test_outline();
    test_cel_strips();
    test_modifier_packet();
    test_modifier_side();
    test_extrusion_trim();
    test_sphere_view();
    ShineView view = shine_view(shz_vec3_init(0, 0, 0), shz_vec3_init(0, 0, -1),
                                60, 640, 480);
    frame(&view);
    mesh_asset(&view, argv[1], false);
    mesh_asset(&view, argv[2], true);
    world(argv[3], true);
    world(argv[4], false);
    test_sprite_packets();
    test_materials_and_formats();
    test_frontpage_api(&view, argv[4], argv[1]);
    test_round2_runtime();
    test_round3_regressions();
    test_pvr_submit_pro_regressions();
    for (int i = 5; i < argc; ++i)
        texture(argv[i]);
    puts("frame and asset tests passed");
    return 0;
}
