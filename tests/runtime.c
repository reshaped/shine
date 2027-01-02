// Exercise the public frame scheduler without touching hardware queues.
// The Python test provides fresh files from the command-line baker.
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <shine.h>
#include <shine/dc_hw.h>
#include <shine/shadow_field.h>
#include <shine/pvr/header.h>
#include <shine/pvr/extrusion.h>
#include <shine/pvr/cel.h>
#include <shine/pvr/contour.h>
#include <shine/pvr/lit.h>
#include <shine/pvr/occluder.h>
#include <shine/pvr/receiver.h>
#include <shine/pvr/sprite.h>
#include <shine/pvr/uv16.h>
#include <shine/pvr/wall.h>
#include "../src/pvr/draw.h"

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

static bool pass(ShineWriter *writer, const void *arg)
{
    (void)writer;
    assert(*(const ShineList *)arg == active);
    assert(active == (ShineList)calls);
    ++calls;
    return true;
}

static bool noop(ShineWriter *writer, const void *arg)
{
    (void)writer;
    (void)arg;
    return true;
}

static void frame(const ShineView *view)
{
    uint32_t cursor = SHINE_SQ_APERTURE;
    ShineWriter writer = shine_writer_sq(&cursor);
    ShineOutput output = {&writer, open_list, close_list};
    ShineList order[] = {SHINE_SOLID, SHINE_SHADOWS, SHINE_PUNCH, SHINE_BLENDED};
    assert(shine_begin(view, &output));
    assert(!shine_begin(view, &output));
    for (int i = 3; i >= 0; --i)
        assert(shine_draw_pass(order[i], pass, &order[i]));
    assert(calls == 1 && shine_stats()->queued == 3);
    assert(shine_end() && !shine_end());
    assert(calls == 4 && opened == 4 && closed == 4);
    assert(!shine_draw_pass(SHINE_SOLID, noop, NULL) && !shine_stats()->rejected);

    fail_open = SHINE_SOLID + 1;
    assert(!shine_begin(view, &output) && !shine_end());
    fail_open = SHINE_PUNCH + 1;
    assert(shine_begin(view, &output));
    assert(shine_draw_pass(SHINE_PUNCH, noop, NULL));
    assert(!shine_end() && opened == closed);
    fail_open = 0;
    fail_close = 1;
    assert(shine_begin(view, &output));
    assert(!shine_end() && opened == closed);
    fail_close = 0;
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

        // Binding replaces the texture size in tsp_base and keeps the other bits.
        ShineWorldHeader *wh = (ShineWorldHeader *)(void *)data;
        ShineWorldMaterialDesc *md =
            (ShineWorldMaterialDesc *)(void *)(data + wh->materials_offset);
        uint32_t saved_tsp = md->tsp_base;
        md->tsp_base = 0x94962000u; // alpha blend, no fog, flip U and V, bilinear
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

static bool open_any(ShineList list)
{
    (void)list;
    return true;
}

static bool close_any(void)
{
    return true;
}

// Start a frame that sends every list to the same writer.
static bool begin_frame(const ShineView *view, ShineWriter *writer)
{
    ShineOutput output = {writer, open_any, close_any};
    return shine_begin(view, &output);
}

// Look along +Z from the origin, with one light behind the camera.
static ShineView front_view(void)
{
    ShineView view = shine_view(shz_vec3_init(0, 0, 0), shz_vec3_init(0, 0, 1),
                                60, 640, 480);
    view.light_count = 1;
    view.lights[0].direction = shz_vec3_init(0, 0, -1);
    view.lights[0].color = shz_vec3_init(1, 1, 1);
    view.ambient = shz_vec3_init(0.25f, 0.25f, 0.25f);
    return view;
}

static bool fail_pass(ShineWriter *writer, const void *data)
{
    assert(writer == data);
    return false;
}

static void test_direct_frame(void)
{
    shine_hw_host_reset_mock();
    ShineHwConfig cfg = shine_hw_default_config();
    cfg.host.shared_irq = true;
    assert(shine_hw_init(&cfg));
    ShineView view = front_view();
    const ShineOutput *output = shine_hw_output();
    const volatile ShineHwStats *stats = shine_hw_stats();
    ShineSprite rect = {.width = 16, .height = 16, .depth = 1, .argb = ~0u};
    ShineMaterial solid = shine_material(NULL, SHINE_OPAQUE, 0);
    ShineMaterial alpha = shine_material(NULL, SHINE_ALPHA, 0);
    ShineMaterial punch = shine_material(NULL, SHINE_CUTOUT, 0);

    assert(!shine_begin(&view, output));
    shine_hw_begin_scene();
    shine_hw_host_start_dma();
    assert(!shine_begin(&view, output));
    shine_hw_host_finish_dma();
    assert(shine_begin(&view, output));
    assert(shine_draw_sprite(&alpha, rect));
    assert(shine_draw_sprite(&solid, rect));
    assert(shine_draw_sprite(&punch, rect));
    assert(shine_draw_pass(SHINE_SHADOWS, noop, NULL));
    assert(shine_end());
    // The TA can finish the populated lists before the empty ones are sent.
    shine_hw_events((1u << 7) | (1u << 9) | (1u << 21), 0);
    assert(stats->ta_busy && !stats->core_busy);
    shine_hw_end_scene();
    assert(stats->list_bytes[SHINE_HW_LIST_OPAQUE_POLY]);
    assert(stats->list_bytes[SHINE_HW_LIST_TRANS_POLY]);
    assert(stats->list_bytes[SHINE_HW_LIST_PUNCH_POLY]);
    assert(!stats->list_bytes[SHINE_HW_LIST_OPAQUE_MOD]);
    assert(!stats->dma_jobs && !stats->dma_bytes && stats->lists_sent == 31);
    shine_hw_events((1u << 8) | (1u << 10), 0);
    assert(stats->core_busy && !stats->ta_busy);
    shine_hw_events((1u << 2) | (1u << 3), 0);
    assert(stats->shown == 1);
    shine_hw_acquire_next_ta();

    shine_hw_begin_scene();
    assert(shine_begin(&view, output));
    assert(shine_draw_pass(SHINE_SOLID, fail_pass, output->writer));
    assert(shine_draw_pass(SHINE_BLENDED, fail_pass, output->writer));
    assert(!shine_end() && shine_stats()->rejected == 2);
    shine_hw_end_scene();
    shine_hw_acquire_next_ta();
    shine_hw_events((1u << 2) | (1u << 3), 0);
    assert(stats->shown == 2 && !stats->list_bytes[SHINE_HW_LIST_TRANS_POLY]);
    assert(!stats->dma_jobs && !stats->list_faults);
    shine_hw_shutdown();
    shine_hw_events(1u << 3, 0);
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

    ShineMaterial flat = shine_material(NULL, SHINE_OPAQUE, SHINE_FLAT);
    assert(flat.header[0] && !(flat.header[0] & SHINE_PCW_GOURAUD) &&
           !(flat.header[1] & SHINE_ISP_GOURAUD));
}

// A quad that faces front_view once it is moved to positive Z. Two vertices
// follow bone 0. The other two share an even blend of bones 0 and 1.
static const ShineVertex bind_verts[4] = {
    {-0.5f, -0.5f, -3.0f, 0, 0, -1, 0, 0, 0xff808080u},
    { 0.5f, -0.5f, -3.0f, 0, 0, -1, 1, 0, 0xff808080u},
    {-0.5f,  0.5f, -3.0f, 0, 0, -1, 0, 1, 0xff808080u},
    { 0.5f,  0.5f, -3.0f, 0, 0, -1, 1, 1, 0xff808080u},
};
static const uint8_t strip_bytes[5] = {4, 0, 1, 2, 3};
static const ShineDynamicMesh bind_mesh = {bind_verts, strip_bytes, 4, sizeof strip_bytes};
static const ShineWeights weights[4] = {
    {{0, 0, 0, 0}, {255, 0, 0, 0}},
    {{0, 0, 0, 0}, {255, 0, 0, 0}},
    {{0, 1, 0, 0}, {128, 128, 0, 0}},
    {{0, 1, 0, 0}, {128, 128, 0, 0}},
};

static const ShineSprite glyphs[4] = {
    {10, 10, 16, 16, 5.0f, 0.0f, 0.0f, 0.5f, 0.5f, 0xffffffffu},
    {30, 10, 16, 16, 5.0f, 0.5f, 0.0f, 1.0f, 0.5f, 0xffffffffu},
    {50, 10, 16, 16, 5.0f, 0.0f, 0.5f, 0.5f, 1.0f, 0xffffffffu},
    {70, 10, 16, 16, 5.0f, 0.5f, 0.5f, 1.0f, 1.0f, 0xffffffffu},
};

// Draw a stage, two instances of a model, an actor, a shadow and a batch of
// sprites in one frame.
static void test_mixed_frame(const char *stage_path, const char *model_path)
{
    size_t stage_bytes = load(stage_path);
    alignas(32) uint8_t stage_blob[16384];
    assert(stage_bytes <= sizeof stage_blob);
    memcpy(stage_blob, data, stage_bytes);

    ShineStageSize sneed = shine_stage_size(stage_blob, stage_bytes);
    alignas(32) uint8_t smem[16384];
    assert(sneed.bytes > 0 && sneed.bytes <= sizeof smem);
    ShineStage *city = shine_stage_open(smem, sizeof smem, stage_blob, stage_bytes, NULL, 0);
    assert(city != NULL);

    size_t mesh_bytes = load(model_path);
    alignas(32) uint8_t mesh_blob[16384];
    assert(mesh_bytes <= sizeof mesh_blob);
    memcpy(mesh_blob, data, mesh_bytes);
    ShineMesh van_mesh;
    assert(shine_mesh_open(&van_mesh, mesh_blob, mesh_bytes));
    ShineMaterial van_mat = shine_material(NULL, SHINE_OPAQUE, SHINE_DOUBLE_SIDED);
    ShineModel van;
    assert(shine_model_init(&van, &van_mesh, &van_mat, 1));
    shz_mat4x4_t instances[2];
    shz_mat4x4_init_translation(&instances[0], -1.0f, 0.0f, 5.0f);
    shz_mat4x4_init_translation(&instances[1],  1.0f, 0.0f, 5.0f);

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
    shz_mat4x4_t hero_xf, pose[2];
    shz_mat4x4_init_translation(&hero_xf, 0.0f, 0.0f, 6.0f);
    shz_mat4x4_init_identity(&pose[0]);
    shz_mat4x4_init_identity(&pose[1]);
    pose[1].pos.x = 0.1f;

    ShineMaterial hud_mat = shine_material(NULL, SHINE_ALPHA, 0);
    ShineSprites hud = {&hud_mat, glyphs, 4};

    // Face 0 covers more tiles than face 1, so it must be the volume's last.
    const ShineShadowPoint sp[4] = {
        {0.0f, 0.0f, 0.5f}, {320.0f, 0.0f, 0.5f}, {0.0f, 240.0f, 0.5f},
        {10.0f, 10.0f, 0.5f}
    };
    const uint16_t si[6] = {0, 1, 2, 0, 3, 3};
    ShinePvrTiles empty_receivers = {{0}};
    ShineShadow culled_shadow = {sp, si, 2, &empty_receivers};
    ShineShadow active_shadow = {sp, si, 2, NULL};

    ShineView stage_view = front_view();
    alignas(32) uint32_t packets[256][8];
    memset(packets, 0, sizeof packets);
    ShineWriter writer = shine_writer_ram(packets, 256);
    assert(begin_frame(&stage_view, &writer));
    assert(shine_draw_stage(city));
    assert(shine_draw_instances(&van, instances, 2));
    assert(shine_draw_actor(hero, &hero_xf, pose, 2));
    assert(shine_draw_shadow(&culled_shadow));
    assert(shine_draw_shadow(&active_shadow));
    assert(shine_draw_shadow(&(ShineShadow){0})); // a caster behind the near plane
    assert(shine_draw_sprites(&hud));
    assert(shine_end());

    const ShineStats *st = shine_stats();
    assert(st->rejected == 0);
    assert(st->hardware_sprites == 4);
    assert(writer.max_packets < 256);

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
        // This header comes before the last face of a shadow volume.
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

    // The same frame sent straight to the TA must hold the same packets.
    alignas(32) uint32_t ta_packets[256][8];
    memset(ta_packets, 0, sizeof ta_packets);
    ShineWriter ta_writer = shine_writer_ta(ta_packets);
    assert(begin_frame(&stage_view, &ta_writer));
    assert(shine_draw_stage(city));
    assert(shine_draw_instances(&van, instances, 2));
    assert(shine_draw_actor(hero, &hero_xf, pose, 2));
    assert(shine_draw_shadow(&culled_shadow));
    assert(shine_draw_shadow(&active_shadow));
    assert(shine_draw_sprites(&hud));
    assert(shine_end());
    assert((uint8_t *)ta_writer.dest == (uint8_t *)ta_packets + emitted * 32u);
    assert(memcmp(ta_packets, packets, emitted * 32u) == 0);
}

// Without a texture the TA ignores the offset color, so the highlight must
// go into the vertex color.
static void test_untextured_highlight(void)
{
    alignas(32) uint8_t amem[2048];
    ShineMaterial plain_actor_mat = shine_material(NULL, SHINE_OPAQUE, SHINE_DOUBLE_SIDED);
    ShineActor *plain_hero = shine_actor_prepare(amem, sizeof amem, &bind_mesh,
                                                 weights, 4, 2, &plain_actor_mat);
    assert(plain_hero != NULL);
    shine_actor_set_highlight(plain_hero, 0x4080ffu);
    shz_mat4x4_t hero_xf, pose[2];
    shz_mat4x4_init_translation(&hero_xf, 0.0f, 0.0f, 6.0f);
    shz_mat4x4_init_identity(&pose[0]);
    shz_mat4x4_init_identity(&pose[1]);

    ShineView stage_view = front_view();
    alignas(32) uint32_t packets[32][8] = {{0}};
    ShineWriter writer = shine_writer_ram(packets, 32);
    assert(begin_frame(&stage_view, &writer) && shine_draw_actor(plain_hero, &hero_xf, pose, 2) && shine_end());
    assert((packets[0][0] & (1u << 2)) == 0 && (packets[0][1] & (1u << 24)) == 0);
    assert(packets[1][7] == 0 && (packets[1][6] & 0xffu) > 0x80u);
}

// An actor is skinned and lit in one pass. Each color channel must come within
// one step of what shine_skin followed by shine_project_dynamic_mesh gives.
static void test_actor_lighting(void)
{
    const ShineVertex parity_bind[3] = {
        {0.0f, 0.0f, 0.0f, 0.70710678f, 0.0f, 0.70710678f, 0, 0, 0xffdcdcdcu},
        {0.5f, 0.0f, 0.0f, 0.70710678f, 0.0f, 0.70710678f, 1, 0, 0xffdcdcdcu},
        {0.0f, 0.5f, 0.0f, 0.0f, 0.70710678f, 0.70710678f, 0, 1, 0xffdcdcdcu},
    };
    const uint8_t parity_strip[4] = {3, 0, 1, 2};
    const ShineDynamicMesh parity_mesh = {parity_bind, parity_strip, 3, sizeof parity_strip};
    // An actor keeps a blend that only one vertex uses apart from its shared runs.
    const ShineWeights parity_w[3] = {
        {{0, 0, 0, 0}, {255, 0, 0, 0}},
        {{0, 1, 0, 0}, {128, 128, 0, 0}},
        {{0, 1, 0, 0}, {64, 192, 0, 0}},
    };
    alignas(32) uint8_t amem[2048];
    ShineMaterial plain_actor_mat = shine_material(NULL, SHINE_OPAQUE, SHINE_DOUBLE_SIDED);
    ShineActor *p_actor = shine_actor_prepare(amem, sizeof amem, &parity_mesh,
                                              parity_w, 3, 2, &plain_actor_mat);
    assert(p_actor != NULL);
    alignas(32) uint8_t skin_mem[512];
    const ShineSkin *skin = shine_skin_prepare(skin_mem, sizeof skin_mem, parity_w, 3, 2);
    assert(skin != NULL);
    shz_mat4x4_t hero_xf, rot_pose[2];
    shz_mat4x4_init_translation(&hero_xf, 0.0f, 0.0f, 6.0f);
    shz_mat4x4_init_identity(&rot_pose[0]);
    shz_mat4x4_init_rotation_z(&rot_pose[1], 1.57079632679f); // 90 degrees
    ShineView two_light = front_view();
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
}

typedef struct {
    ShineWorldHeader hdr;
    ShineWorldMaterialDesc mat[2];
    ShineWorldBlock blocks[2];
    ShineWorldCell cells[2];
    uint16_t refs[2];
    ShineWorldPos pos0[3], pos1[3];
    ShineWorldCorner16 c0[3], c1[3];
} TwoCellStage;

// Fill blob with a stage of two cells side by side at z = 8. Each holds one
// blended triangle. The second material is a copy that no block uses.
static void build_two_cell_stage(TwoCellStage *blob)
{
    memset(blob, 0, sizeof *blob);
    blob->hdr = (ShineWorldHeader){
        .magic = SHINE_WORLD_MAGIC, .version = SHINE_WORLD_VERSION,
        .total_bytes = sizeof *blob, .block_count = 2, .material_count = 2,
        .cell_count = 2, .ref_count = 2,
        .blocks_offset = offsetof(TwoCellStage, blocks),
        .materials_offset = offsetof(TwoCellStage, mat),
        .cells_offset = offsetof(TwoCellStage, cells),
        .refs_offset = offsetof(TwoCellStage, refs),
        .data_offset = offsetof(TwoCellStage, pos0)
    };
    blob->mat[0] = blob->mat[1] = (ShineWorldMaterialDesc){
        .pcw = 0x82800002u, .isp = (6u << 29) | (1u << 27) | (1u << 23),
        .tsp_base = 0x94900000u, .tex_group = 0xffffu, .tex_slot = 0xffffu,
        .list = SHINE_WLIST_TRANS, .flags = SHINE_WFLAG_PLAIN | SHINE_WFLAG_UV16
    };
    blob->pos0[0] = (ShineWorldPos){-1.0f, 0.0f, 8.0f};
    blob->pos0[1] = (ShineWorldPos){ 0.0f, 0.0f, 8.0f};
    blob->pos0[2] = (ShineWorldPos){-0.5f, 1.0f, 8.0f};
    blob->pos1[0] = (ShineWorldPos){ 0.5f, 0.0f, 8.0f};
    blob->pos1[1] = (ShineWorldPos){ 1.5f, 0.0f, 8.0f};
    blob->pos1[2] = (ShineWorldPos){ 1.0f, 1.0f, 8.0f};
    for (unsigned i = 0; i < 3; ++i) {
        uint16_t fl = i == 2 ? SHINE_CORNER_EOL : 0;
        blob->c0[i] = (ShineWorldCorner16){(uint16_t)(16u * i), fl, 0, 0x80ff0000u};
        blob->c1[i] = (ShineWorldCorner16){(uint16_t)(16u * i), fl, 0, 0x8000ff00u};
    }
    blob->blocks[0] = (ShineWorldBlock){
        .low = {-1.0f, 0.0f, 8.0f}, .high = {0.0f, 1.0f, 8.0f},
        .pos_count = 3, .corner_count = 3, .material = 0,
        .list = SHINE_WLIST_TRANS, .flags = SHINE_WFLAG_PLAIN | SHINE_WFLAG_UV16,
        .pos_offset = offsetof(TwoCellStage, pos0),
        .corner_offset = offsetof(TwoCellStage, c0),
        .tan_sq = -1.0f, .corner_mode = SHINE_CORNER_UV16
    };
    blob->blocks[1] = (ShineWorldBlock){
        .low = {0.5f, 0.0f, 8.0f}, .high = {1.5f, 1.0f, 8.0f},
        .pos_count = 3, .corner_count = 3, .material = 0,
        .list = SHINE_WLIST_TRANS, .flags = SHINE_WFLAG_PLAIN | SHINE_WFLAG_UV16,
        .pos_offset = offsetof(TwoCellStage, pos1),
        .corner_offset = offsetof(TwoCellStage, c1),
        .tan_sq = -1.0f, .corner_mode = SHINE_CORNER_UV16
    };
    blob->refs[0] = 0; blob->refs[1] = 1;
    blob->cells[0].first[SHINE_WLIST_TRANS] = 0; blob->cells[0].count[SHINE_WLIST_TRANS] = 1;
    blob->cells[1].first[SHINE_WLIST_TRANS] = 1; blob->cells[1].count[SHINE_WLIST_TRANS] = 1;
}

// Draw one cell, a strip and another cell of the same blended stage. The strip
// loads its own matrix, yet the cells must come out as they do in one call.
static void test_split_cells(void)
{
    TwoCellStage tsb;
    build_two_cell_stage(&tsb);
    alignas(32) uint8_t tsmem[4096];
    ShineStage *tstage = shine_stage_open(tsmem, sizeof tsmem, &tsb, sizeof tsb, NULL, 0);
    assert(tstage != NULL);
    uint16_t cell_a = 0, cell_b = 1;

    ShineView stage_view = front_view();
    alignas(32) uint32_t ref_pkts[32][8] = {{0}};
    ShineWriter writer = shine_writer_ram(ref_pkts, 32);
    uint16_t both_cells[2] = {0, 1};
    assert(begin_frame(&stage_view, &writer) && shine_draw_cells(tstage, both_cells, 2) &&
           shine_end());
    assert(32 - writer.max_packets == 7); // one header and two triangles

    alignas(32) uint32_t split_pkts[32][8] = {{0}};
    writer = shine_writer_ram(split_pkts, 32);
    ShineMaterial glass = shine_material(NULL, SHINE_ALPHA, SHINE_DOUBLE_SIDED);
    shz_mat4x4_t clobber_xf;
    shz_mat4x4_init_translation(&clobber_xf, 42.0f, -17.0f, 9.0f);
    assert(begin_frame(&stage_view, &writer) && shine_draw_cells(tstage, &cell_a, 1));
    assert(shine_draw_strip(bind_verts, 3, &clobber_xf, &glass));
    assert(shine_draw_cells(tstage, &cell_b, 1));
    assert(shine_end());
    // The strip comes between the cells, so the second needs its header again.
    assert(32 - writer.max_packets == 12);
    assert(memcmp(split_pkts[0], ref_pkts[0], 4 * 32u) == 0);
    assert(split_pkts[4][0] == glass.header[0]);
    assert(memcmp(split_pkts[8], ref_pkts[0], 32u) == 0);
    assert(memcmp(split_pkts[9], ref_pkts[4], 3 * 32u) == 0);
}

// Without its tree a stage draws the same cells, and rejects a draw that needs
// to look for them.
static void test_stage_without_tree(void)
{
    TwoCellStage blob;
    build_two_cell_stage(&blob);
    const ShineStageSize size = shine_stage_size(&blob, sizeof blob);
    assert(size.bytes == size.cells_bytes + 3 * 32); // a root and two leaves
    assert(size.bytes % size.align == 0 && size.cells_bytes % size.align == 0);
    alignas(32) uint8_t whole_memory[4096], cells_memory[4096];
    assert(!shine_stage_open(whole_memory, size.bytes - 1, &blob, sizeof blob, NULL, 0));
    assert(!shine_stage_open_cells(cells_memory, size.cells_bytes - 1, &blob, sizeof blob));
    memset(cells_memory, 0xa5, sizeof cells_memory);
    ShineStage *stages[2] = {
        shine_stage_open(whole_memory, size.bytes, &blob, sizeof blob, NULL, 0),
        shine_stage_open_cells(cells_memory, size.cells_bytes, &blob, sizeof blob)
    };
    assert(stages[0] && stages[1]);

    const ShineView view = front_view();
    const uint16_t both[2] = {1, 0};
    alignas(32) uint32_t packets[2][16][8] = {{{0}}};
    for (unsigned i = 0; i < 2; ++i) {
        ShineWriter writer = shine_writer_ram(packets[i], 16);
        assert(begin_frame(&view, &writer) && shine_draw_cells(stages[i], both, 2) && shine_end());
        assert(16 - writer.max_packets == 7); // one header and two triangles
    }
    assert(!memcmp(packets[0], packets[1], sizeof packets[0]));

    ShineWriter writer = shine_writer_ram(packets[0], 16);
    assert(begin_frame(&view, &writer) && !shine_draw_stage(stages[1]) && !shine_end());
    assert(!shine_stage_prepare_view(stages[1], &view));
    for (size_t i = size.cells_bytes; i < sizeof cells_memory; ++i)
        assert(cells_memory[i] == 0xa5);
}

// A failed begin opens no frame.
static void test_invalid_output(void)
{
    ShineView view = front_view();
    alignas(32) uint32_t packets[1][8];
    ShineWriter good = shine_writer_ram(packets, 1);
    ShineWriter misaligned = shine_writer_ram(&packets[0][1], 1);
    const ShineOutput invalid[] = {
        {NULL, open_any, close_any}, {&misaligned, open_any, close_any},
        {&good, NULL, close_any}, {&good, open_any, NULL}
    };
    assert(!shine_begin(&view, NULL) && !shine_end());
    for (unsigned i = 0; i < sizeof invalid / sizeof *invalid; ++i)
        assert(!shine_begin(&view, &invalid[i]) && !shine_end());
}

static ShineWriter list_writer;
static alignas(32) uint32_t list_packets[SHINE_BLENDED + 1][8][8];
static void *list_end[SHINE_BLENDED + 1];

static bool open_own_buffer(ShineList list)
{
    active = list;
    list_writer = list == SHINE_SOLID ? shine_writer_ta(list_packets[list])
                                      : shine_writer_ram(list_packets[list], 8);
    return true;
}

static bool close_own_buffer(void)
{
    list_end[active] = list_writer.dest;
    return true;
}

// An output can send the solid list to the TA and keep each later one in a
// buffer of its own.
static void test_writer_per_list(void)
{
    ShineView view = front_view();
    ShineMaterial solid = shine_material(NULL, SHINE_OPAQUE, SHINE_DOUBLE_SIDED);
    ShineMaterial cutout = shine_material(NULL, SHINE_CUTOUT, SHINE_DOUBLE_SIDED);
    ShineMaterial glass = shine_material(NULL, SHINE_ALPHA, SHINE_DOUBLE_SIDED);
    shz_mat4x4_t transform;
    shz_mat4x4_init_translation(&transform, 0.0f, 0.0f, 6.0f);
    list_writer = shine_writer_ram(NULL, 0);
    ShineOutput output = {&list_writer, open_own_buffer, close_own_buffer};
    assert(shine_begin(&view, &output));
    assert(shine_draw_strip(bind_verts, 4, &transform, &glass));
    assert(shine_draw_strip(bind_verts, 3, &transform, &solid));
    assert(shine_draw_strip(bind_verts, 3, &transform, &cutout));
    assert(shine_end());
    assert(list_packets[SHINE_SOLID][0][0] == solid.header[0]);
    assert(list_packets[SHINE_PUNCH][0][0] == cutout.header[0]);
    assert(list_packets[SHINE_BLENDED][0][0] == glass.header[0]);
    // Each list holds a header and one strip.
    assert(list_end[SHINE_SOLID] == list_packets[SHINE_SOLID] + 4);
    assert(list_end[SHINE_PUNCH] == list_packets[SHINE_PUNCH] + 4);
    assert(list_end[SHINE_BLENDED] == list_packets[SHINE_BLENDED] + 5);
    assert(list_end[SHINE_SHADOWS] == NULL);
}

// A queued draw keeps its own copy of a transform and a ShineDynamicMesh, so the
// caller can overwrite both at once.
static void test_copied_arguments(void)
{
    ShineMaterial glass = shine_material(NULL, SHINE_ALPHA, SHINE_DOUBLE_SIDED);
    alignas(32) uint8_t amem[2048];
    ShineActor *actor = shine_actor_prepare(amem, sizeof amem, &bind_mesh, weights, 4, 2, &glass);
    assert(actor != NULL);
    shz_mat4x4_t pose[2];
    shz_mat4x4_init_identity(&pose[0]);
    shz_mat4x4_init_identity(&pose[1]);
    ShineView view = front_view();
    alignas(32) uint32_t packets[2][32][8] = {{{0}}};
    for (unsigned overwrite = 0; overwrite < 2; ++overwrite) {
        ShineWriter writer = shine_writer_ram(packets[overwrite], 32);
        shz_mat4x4_t transform;
        shz_mat4x4_init_translation(&transform, 0.0f, 0.0f, 6.0f);
        ShineDynamicMesh mesh = bind_mesh;
        assert(begin_frame(&view, &writer));
        assert(shine_draw_dynamic_mesh(&mesh, &transform, &glass));
        assert(shine_draw_actor(actor, &transform, pose, 2));
        if (overwrite) {
            memset(&transform, 0, sizeof transform);
            memset(&mesh, 0, sizeof mesh);
        }
        assert(shine_end() && writer.max_packets < 32);
    }
    assert(!memcmp(packets[0], packets[1], sizeof packets[0]));
}

// Fill each of the queue's three limits, then draw something opaque and
// blended that needs one entry more. The whole draw must be rejected, without
// sending its opaque part.
static void test_queue_limits(void)
{
    ShineView view = front_view();
    ShineMaterial materials[2] = {
        shine_material(NULL, SHINE_OPAQUE, SHINE_DOUBLE_SIDED),
        shine_material(NULL, SHINE_ALPHA, SHINE_DOUBLE_SIDED)
    };
    typedef struct {
        ShineVertex vertices[3];
        uint8_t strip[4];
    } MeshData;
    MeshData mesh_data = {{bind_verts[0], bind_verts[1], bind_verts[2]}, {3, 0, 1, 2}};
    ShineBlock mesh_blocks[2];
    for (uint16_t i = 0; i < 2; ++i)
        mesh_blocks[i] = (ShineBlock){
            .low = {-0.5f, -0.5f, -3.0f}, .high = {0.5f, 0.5f, -3.0f},
            .vertex_offset = offsetof(MeshData, vertices),
            .strip_offset = offsetof(MeshData, strip),
            .strip_bytes = 4, .vertex_count = 3, .material = i,
            .spread_squared = -1.0f
        };
    ShineMesh mesh = {.data = (const uint8_t *)&mesh_data, .blocks = mesh_blocks,
                      .block_count = 2, .material_count = 2};
    ShineModel mixed;
    assert(shine_model_init(&mixed, &mesh, materials, 2));
    shz_mat4x4_t transform;
    shz_mat4x4_init_translation(&transform, 0.0f, 0.0f, 6.0f);

    // Cell 0 is blended. Cell 1 is opaque and shares the blended block.
    TwoCellStage blob;
    build_two_cell_stage(&blob);
    ShineMaterial opaque = shine_material(NULL, SHINE_OPAQUE, 0);
    blob.mat[1] = (ShineWorldMaterialDesc){
        .pcw = opaque.header[0], .isp = opaque.header[1], .tsp_base = opaque.header[2],
        .tex_group = SHINE_WORLD_NO_TEX, .tex_slot = SHINE_WORLD_NO_TEX,
        .list = SHINE_WLIST_OPAQUE, .flags = SHINE_WFLAG_PLAIN
    };
    blob.blocks[1].material = 1;
    blob.blocks[1].list = SHINE_WLIST_OPAQUE;
    blob.cells[1].first[SHINE_WLIST_OPAQUE] = 1;
    blob.cells[1].count[SHINE_WLIST_OPAQUE] = 1;
    blob.cells[1].first[SHINE_WLIST_TRANS] = 0;
    alignas(32) uint8_t storage[4096];
    ShineStage *stage = shine_stage_open(storage, sizeof storage, &blob, sizeof blob, NULL, 0);
    assert(stage != NULL);
    static const uint16_t blended_cells[SHINE_MAX_QUEUED_CELLS];
    const uint16_t mixed_cell = 1;

    static alignas(32) uint32_t packets[4 * SHINE_MAX_QUEUED_TRANSFORMS + 8][8];
    const size_t room = sizeof packets / sizeof *packets;
    ShineWriter writer = shine_writer_ram(packets, room);
    assert(begin_frame(&view, &writer));
    for (unsigned i = 0; i < SHINE_MAX_QUEUED_DRAWS; ++i)
        assert(shine_draw_pass(SHINE_BLENDED, noop, NULL));
    assert(!shine_draw_model(&mixed, &transform));
    assert(shine_stats()->queued == SHINE_MAX_QUEUED_DRAWS && shine_stats()->rejected == 1);
    assert(writer.max_packets == room);
    // An opaque draw needs no entry.
    assert(shine_draw_strip(bind_verts, 3, &transform, &materials[0]));
    assert(room - writer.max_packets == 4 && !shine_end());

    writer = shine_writer_ram(packets, room);
    assert(begin_frame(&view, &writer));
    for (unsigned i = 0; i < SHINE_MAX_QUEUED_TRANSFORMS; ++i)
        assert(shine_draw_strip(bind_verts, 3, &transform, &materials[1]));
    assert(!shine_draw_model(&mixed, &transform));
    assert(shine_stats()->rejected == 1 && writer.max_packets == room);
    // An instance borrows its transform, so the same model still fits.
    assert(shine_draw_instances(&mixed, &transform, 1));
    assert(room - writer.max_packets == 4 && !shine_end());

    writer = shine_writer_ram(packets, room);
    assert(begin_frame(&view, &writer));
    assert(shine_draw_cells(stage, blended_cells, SHINE_MAX_QUEUED_CELLS));
    assert(!shine_draw_cells(stage, &mixed_cell, 1));
    assert(shine_stats()->rejected == 1 && writer.max_packets == room);
    assert(!shine_end());

    // The next frame starts with an empty queue.
    writer = shine_writer_ram(packets, room);
    assert(begin_frame(&view, &writer));
    assert(shine_stats()->queued == 0 && shine_stats()->rejected == 0);
    assert(shine_draw_cells(stage, &mixed_cell, 1));
    assert(room - writer.max_packets == 4 && shine_end());
    assert(room - writer.max_packets == 8);
}

static bool untouched(const uint32_t *words, size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        if (words[i] != 0xefefefefu)
            return false;
    }
    return true;
}

// A strip, a sprite and a shadow volume must each fit whole or take no packets.
static void test_packet_budgets(void)
{
    ShineView stage_view = front_view();
    alignas(32) uint32_t packets[8][8];
    memset(packets, 0xef, sizeof packets);

    // A header and three vertices need four packets.
    ShineMaterial plain_actor_mat = shine_material(NULL, SHINE_OPAQUE, SHINE_DOUBLE_SIDED);
    shz_mat4x4_t hero_xf;
    shz_mat4x4_init_translation(&hero_xf, 0.0f, 0.0f, 6.0f);
    ShineWriter writer = shine_writer_ram(packets, 3);
    assert(begin_frame(&stage_view, &writer) && shine_draw_strip(bind_verts, 3, &hero_xf, &plain_actor_mat));
    assert(!shine_end() && writer.max_packets == 3 && untouched(packets[0], 64));

    // A sprite needs a header and two packets.
    ShineMaterial hud_mat = shine_material(NULL, SHINE_ALPHA, 0);
    writer = shine_writer_ram(packets, 2);
    assert(begin_frame(&stage_view, &writer) && shine_draw_sprite(&hud_mat, glyphs[0]));
    assert(!shine_end() && writer.max_packets == 2 && untouched(packets[0], 64));

    // Each of the two shadow faces needs a header and two packets.
    const ShineShadowPoint sp[3] = {
        {0.0f, 0.0f, 0.5f}, {320.0f, 0.0f, 0.5f}, {0.0f, 240.0f, 0.5f}
    };
    const uint16_t si[6] = {0, 1, 2, 0, 2, 1};
    ShineShadow active_shadow = {sp, si, 2, NULL};
    writer = shine_writer_ram(packets, 5);
    assert(begin_frame(&stage_view, &writer) && shine_draw_shadow(&active_shadow));
    assert(!shine_end() && writer.max_packets == 5 && untouched(packets[0], 64));
}

// Sprites drawn one at a time share a header while material and color match.
static void test_shared_sprite_header(void)
{
    ShineView stage_view = front_view();
    ShineMaterial hud_mat = shine_material(NULL, SHINE_ALPHA, 0);
    alignas(32) uint32_t packets[8][8];
    ShineWriter writer = shine_writer_ram(packets, 8);
    assert(begin_frame(&stage_view, &writer) && shine_draw_sprite(&hud_mat, glyphs[0]));
    assert(shine_draw_sprite(&hud_mat, glyphs[1]) && shine_end());
    assert(8 - writer.max_packets == 5);
}

// Where pointers take 8 bytes, storage aligned to 4 must be refused unwritten.
static void test_misaligned_actor_storage(void)
{
    if (alignof(void *) > 4u) {
        ShineMaterial hero_mat = shine_material(NULL, SHINE_OPAQUE, 0);
        alignas(32) uint8_t amem[2048];
        memset(amem, 0x5a, sizeof amem);
        assert(shine_actor_prepare(amem + 4, sizeof amem - 4, &bind_mesh,
                                   weights, 4, 2, &hero_mat) == NULL);
        for (size_t i = 0; i < sizeof amem; ++i)
            assert(amem[i] == 0x5au);
    }
}

typedef struct {
    ShineWorldHeader hdr;
    ShineWorldMaterialDesc mat;
    ShineWorldBlock block;
    ShineWorldCell cell;
    uint16_t ref;
    ShineWorldPos pos[3];
    ShineWorldCorner16 corners[3];
} OneBlockStage;

// Fill blob with a stage of one opaque triangle at z = 8. Its block has no
// normal cone.
static void build_one_block_stage(OneBlockStage *blob)
{
    memset(blob, 0, sizeof *blob);
    blob->hdr = (ShineWorldHeader){
        .magic = SHINE_WORLD_MAGIC, .version = SHINE_WORLD_VERSION,
        .total_bytes = sizeof *blob, .block_count = 1, .material_count = 1,
        .cell_count = 1, .ref_count = 1,
        .blocks_offset = offsetof(OneBlockStage, block),
        .materials_offset = offsetof(OneBlockStage, mat),
        .cells_offset = offsetof(OneBlockStage, cell),
        .refs_offset = offsetof(OneBlockStage, ref),
        .data_offset = offsetof(OneBlockStage, pos)
    };
    ShineMaterial plain = shine_material(NULL, SHINE_OPAQUE, 0);
    blob->mat = (ShineWorldMaterialDesc){
        .pcw = plain.header[0], .isp = plain.header[1],
        .tsp_base = plain.header[2], .tcw_init = plain.header[3],
        .tex_group = SHINE_WORLD_NO_TEX, .tex_slot = SHINE_WORLD_NO_TEX,
        .list = SHINE_WLIST_OPAQUE, .flags = SHINE_WFLAG_PLAIN
    };
    blob->pos[0] = (ShineWorldPos){-1.0f, 0.0f, 8.0f};
    blob->pos[1] = (ShineWorldPos){ 1.0f, 0.0f, 8.0f};
    blob->pos[2] = (ShineWorldPos){ 0.0f, 1.0f, 8.0f};
    for (unsigned i = 0; i < 3; ++i)
        blob->corners[i] = (ShineWorldCorner16){(uint16_t)(16u * i),
                                                i == 2 ? SHINE_CORNER_EOL : 0, 0, ~0u};
    blob->block = (ShineWorldBlock){
        .low = {-1.0f, 0.0f, 8.0f}, .high = {1.0f, 1.0f, 8.0f},
        .pos_count = 3, .corner_count = 3, .material = 0,
        .list = SHINE_WLIST_OPAQUE, .flags = SHINE_WFLAG_PLAIN | SHINE_WFLAG_UV16,
        .pos_offset = offsetof(OneBlockStage, pos),
        .corner_offset = offsetof(OneBlockStage, corners),
        .tan_sq = -1.0f, .corner_mode = SHINE_CORNER_UV16
    };
    blob->cell.count[SHINE_WLIST_OPAQUE] = 1;
}

// With no room for packets, a stage in view fails the frame and a stage out
// of view doesn't.
static void test_empty_writer(void)
{
    OneBlockStage blob;
    build_one_block_stage(&blob);
    alignas(32) uint8_t storage[4096];
    ShineStage *stage = shine_stage_open(storage, sizeof storage, &blob, sizeof blob, NULL, 0);
    assert(stage != NULL);

    ShineView stage_view = front_view();
    ShineWriter empty_null = shine_writer_ram(NULL, 0);
    assert(begin_frame(&stage_view, &empty_null) && shine_draw_stage(stage) && !shine_end());
    assert(shine_stats()->rejected == 1 && empty_null.max_packets == 0);

    alignas(32) uint32_t packets[1][8];
    ShineWriter empty_buf = shine_writer_ram(packets, 0);
    assert(begin_frame(&stage_view, &empty_buf) && shine_draw_stage(stage) && !shine_end());
    assert(shine_stats()->rejected == 1 && empty_buf.max_packets == 0);

    ShineView away_view = shine_view(shz_vec3_init(0, 0, 0), shz_vec3_init(0, 0, -1),
                                     60, 640, 480);
    empty_null = shine_writer_ram(NULL, 0);
    assert(begin_frame(&away_view, &empty_null) && shine_draw_stage(stage) && shine_end());
    assert(shine_stats()->rejected == 0);
}

// A draw that names a missing cell fails the frame. The good draw queued before
// it still arrives.
static void test_missing_cell(void)
{
    OneBlockStage blob;
    build_one_block_stage(&blob);
    ShineMaterial glass = shine_material(NULL, SHINE_ALPHA, 0);
    blob.mat.pcw = glass.header[0];
    blob.mat.isp = glass.header[1];
    blob.mat.tsp_base = glass.header[2];
    blob.mat.list = blob.block.list = SHINE_WLIST_TRANS;
    blob.cell.count[SHINE_WLIST_OPAQUE] = 0;
    blob.cell.count[SHINE_WLIST_TRANS] = 1;
    alignas(32) uint8_t storage[4096];
    ShineStage *stage = shine_stage_open(storage, sizeof storage, &blob, sizeof blob, NULL, 0);
    assert(stage != NULL);

    const uint16_t good = 0, missing = 99;
    ShineView view = front_view();
    alignas(32) uint32_t packets[8][8];
    ShineWriter writer = shine_writer_ram(packets, 8);
    assert(begin_frame(&view, &writer) && shine_draw_cells(stage, &good, 1));
    assert(!shine_draw_cells(stage, &missing, 1));
    assert(!shine_end() && shine_stats()->rejected == 1);
    assert(8 - writer.max_packets == 4); // one header and one triangle

    // Immediate emitters return nothing, so the count is all that shows it.
    ShinePvr pvr;
    writer = shine_writer_ram(packets, 8);
    assert(shine_pvr_begin(&pvr, &view, &writer));
    shine_emit_stage_cells(&pvr, stage, &missing, 1, SHINE_BLENDED);
    assert(pvr.stats.rejected == 1 && writer.max_packets == 8);
    shine_emit_stage_cells(&pvr, stage, &good, 1, SHINE_BLENDED);
    assert(pvr.stats.rejected == 1 && writer.max_packets == 4);

    // A rebind leaves the stage unprepared.
    assert(shine_stage_rebind(stage, NULL, 0) == 1);
    shine_emit_stage_prepared(&pvr, stage, SHINE_BLENDED);
    assert(pvr.stats.rejected == 2 && writer.max_packets == 4);
}

// A frame copies its cells, so the caller's array may be gone when it ends. The
// stage must keep no selection that points there.
static void test_frame_clears_selection(void)
{
    OneBlockStage blob;
    build_one_block_stage(&blob);
    alignas(32) uint8_t storage[4096];
    ShineStage *stage = shine_stage_open(storage, sizeof storage, &blob, sizeof blob, NULL, 0);
    assert(stage != NULL);

    ShineView view = front_view();
    alignas(32) uint32_t packets[8][8];
    ShineWriter writer = shine_writer_ram(packets, 8);
    uint16_t cells[2] = {0, 0}; // more than the stage has
    assert(begin_frame(&view, &writer) && shine_draw_cells(stage, cells, 2) && shine_end());
    assert(8 - writer.max_packets == 4);
    memset(cells, 0xff, sizeof cells);

    ShinePvr pvr;
    assert(shine_pvr_begin(&pvr, &view, &writer));
    shine_emit_stage_prepared(&pvr, stage, SHINE_SOLID);
    assert(pvr.stats.rejected == 1);
    assert(!shine_stage_emit_list(stage, SHINE_WLIST_OPAQUE, &writer, NULL));
    shine_emit_stage(&pvr, stage, SHINE_SOLID);
    assert(pvr.stats.rejected == 1 && writer.max_packets == 0);
}

// A bump map takes an offset color at each vertex, which a hardware sprite
// has no room for. The sprite must become a quad with that word zero.
static void test_bump_sprite(void)
{
    ShineTexture bump_tex = {.width = 32, .height = 32, .levels = 1,
                             .format = SHINE_BUMP, .vram = (void *)0xa4002000u};
    ShineMaterial bump_mat = shine_material(&bump_tex, SHINE_OPAQUE, 0);
    assert(bump_mat.header[0] != 0);
    ShineView stage_view = front_view();
    alignas(32) uint32_t packets[16][8];
    memset(packets, 0xef, sizeof packets);
    ShineWriter writer = shine_writer_ram(packets, 16);
    assert(begin_frame(&stage_view, &writer) && shine_draw_sprite(&bump_mat, glyphs[0]) && shine_end());
    assert(shine_stats()->hardware_sprites == 0);
    assert(16 - writer.max_packets == 5);
    for (unsigned v = 1; v <= 4; ++v)
        assert(packets[v][7] == 0u);
}

static void test_infinite_view(void)
{
    ShineView inf_view = front_view();
    uint32_t inf_bits = 0x7f800000u;
    memcpy(&inf_view.width, &inf_bits, sizeof inf_bits);
    ShinePipeline pipe = {0};
    assert(!shine_pipeline_init(&pipe, &inf_view));
    assert(pipe.view == NULL);
}

// Vertex 0 lies far behind the eye and the other two far in front. All three
// have x = 1/8, which is pixel 264 at the near plane, so both cuts belong
// there. Cuts made from the front vertices' pixels, rounded to 256, would miss.
static void test_clip_far_vertices(void)
{
    ShineView clip_view = {
        .width = 512.0f, .height = 512.0f,
        .focal_x = 1.0f, .focal_y = 1.0f, .near_z = 1.0f / 64.0f
    };
    shz_mat4x4_init_identity(&clip_view.camera);
    ShineWorkspace clip_work;
    memset(&clip_work, 0, sizeof clip_work);
    clip_work.points[0].point = (ShinePoint){0.125f, 0.0f, -16384.0f, 0.0f};
    clip_work.view_xy[0] = shz_vec2_init(0.125f, 0.0f);
    clip_work.points[1].point = (ShinePoint){256.0f, 256.0f, 16384.0f, 1.0f / 16384.0f};
    clip_work.view_xy[1] = shz_vec2_init(0.125f, 0.0f);
    clip_work.points[2].point = (ShinePoint){256.0f, 260.0f, 16384.0f, 1.0f / 16384.0f};
    clip_work.view_xy[2] = shz_vec2_init(0.125f, 65536.0f);
    ShineClip clip_fwd, clip_rev;
    assert(shine_clip_workspace_triangle(&clip_view, &clip_work, 0, 1, 2, &clip_fwd) == 4);
    assert(shine_clip_workspace_triangle(&clip_view, &clip_work, 1, 0, 2, &clip_rev) == 4);
    assert(fabsf(clip_fwd.edge[0].point.x - 264.0f) < 0.01f);
    assert(fabsf(clip_rev.edge[0].point.x - 264.0f) < 0.01f);
    // The strip's second triangle keeps the first one's winding.
    assert(clip_fwd.vertices[0] == &clip_fwd.edge[0] && clip_fwd.vertices[1] == &clip_fwd.edge[1] &&
           clip_fwd.vertices[2] == &clip_work.points[2] && clip_fwd.vertices[3] == &clip_work.points[1]);
}

// A normal of length 100 would take the highlight far past the color it was
// set to. Each channel must stop there.
static void test_highlight_clamp(void)
{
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
    ShineView lit_view = front_view();
    shz_mat4x4_t pose[1];
    shz_mat4x4_init_identity(&pose[0]);
    ShineWorkspace a_work;
    assert(shine_project_actor(&lit_view, act, NULL, pose, 1, false, &a_work) ==
           SHINE_BLOCK_VISIBLE);
    assert(a_work.points[0].oargb == 0x00ff0000u);
}

// Open a stage of three cells, each a triangle of its own color, and set view
// to a camera that sees them all. Cell 2 is the coarse version of cell 0. Cell
// 1 is an alternate that only an explicit list can select.
static ShineStage *open_lod_stage(ShineView *view)
{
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
    static MultiCellStage mcs;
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
    mcs.pos0[0] = (ShineWorldPos){95.0f, -5.0f, 100.0f};
    mcs.pos0[1] = (ShineWorldPos){95.0f,  5.0f, 100.0f};
    mcs.pos0[2] = (ShineWorldPos){95.0f,  0.0f, 100.0f};
    mcs.pos1[0] = (ShineWorldPos){-1.0f, -1.0f, 10.0f};
    mcs.pos1[1] = (ShineWorldPos){ 1.0f, -1.0f, 10.0f};
    mcs.pos1[2] = (ShineWorldPos){ 0.0f,  1.0f, 10.0f};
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
    mcs.cells[1].variant = 1;
    mcs.cells[2].first[SHINE_WLIST_OPAQUE] = 2;
    mcs.cells[2].count[SHINE_WLIST_OPAQUE] = 1;
    mcs.cells[2].variant = SHINE_STAGE_LOD_VARIANT;

    *view = (ShineView){
        .width = 400.0f, .height = 200.0f,
        .focal_x = 100.0f, .focal_y = 100.0f, .near_z = 1.0f
    };
    shz_mat4x4_init_identity(&view->camera);
    static alignas(32) uint8_t sbuf[4096];
    ShineStage *st = shine_stage_open(sbuf, sizeof sbuf, &mcs, sizeof mcs, NULL, 0);
    assert(st != NULL);
    return st;
}

static void test_stage_cell_selection(void)
{
    ShineView lod_view;
    ShineStage *st = open_lod_stage(&lod_view);
    alignas(32) uint32_t spkt[16][8];

    // Cell 0 is 10 units tall at depth 100, which makes 10 pixels. By its
    // distance, 138, it would measure 7 and lose its detail at 8.
    shine_stage_set_detail(st, 8.0f);
    assert(shine_stage_prepare_view(st, &lod_view) == (1u << SHINE_WLIST_OPAQUE));
    ShineWriter sw = shine_writer_ram(spkt, 16);
    assert(shine_stage_emit_list(st, SHINE_WLIST_OPAQUE, &sw, NULL));
    assert(16 - sw.max_packets == 4); // one triangle, so cell 1 stayed out
    assert(spkt[1][6] == 0xff111111u);

    shine_stage_set_detail(st, 12.0f);
    assert(shine_stage_prepare_view(st, &lod_view) == (1u << SHINE_WLIST_OPAQUE));
    sw = shine_writer_ram(spkt, 16);
    assert(shine_stage_emit_list(st, SHINE_WLIST_OPAQUE, &sw, NULL));
    assert(16 - sw.max_packets == 4 && spkt[1][6] == 0xff333333u);

    const uint16_t alt_cid = 1;
    assert(shine_stage_prepare_cells(st, &lod_view, &alt_cid, 1) == (1u << SHINE_WLIST_OPAQUE));
    sw = shine_writer_ram(spkt, SIZE_MAX);
    assert(shine_stage_emit_list(st, SHINE_WLIST_OPAQUE, &sw, NULL));
    assert(sw.dest == spkt + 4 && sw.max_packets == SIZE_MAX);
    assert(spkt[1][6] == 0xff222222u);
}

static void test_stage_failures(void)
{
    ShineView lod_view;
    ShineStage *st = open_lod_stage(&lod_view);
    alignas(32) uint32_t spkt[16][8];

    // Each emission that runs out of room counts once.
    const uint16_t alt_cid = 1;
    assert(shine_stage_prepare_cells(st, &lod_view, &alt_cid, 1) == (1u << SHINE_WLIST_OPAQUE));
    ShineWriter tiny = shine_writer_ram(spkt, 1);
    assert(!shine_stage_emit_list(st, SHINE_WLIST_OPAQUE, &tiny, NULL));
    assert(!shine_stage_emit_list(st, SHINE_WLIST_OPAQUE, &tiny, NULL));
    assert(shine_stage_stats(st)->lists_full == 2);

    // Draw the cell, then fail to prepare another list. The failure leaves
    // nothing to emit, but keeps the stamp and statistics of the drawn cell.
    ShineWriter sw = shine_writer_ram(spkt, 16);
    assert(shine_stage_emit_list(st, SHINE_WLIST_OPAQUE, &sw, NULL));
    uint16_t stamp_before = shine_stage_scene(st)->frame_stamp;
    unsigned drawn_before = shine_stage_stats(st)->blocks_drawn;
    assert(drawn_before == 1);
    assert(shine_stage_prepare_cells(st, &lod_view, NULL, 1) == 0);
    assert(shine_stage_scene(st)->frame_stamp == stamp_before);
    assert(shine_stage_stats(st)->blocks_drawn == drawn_before);
    sw = shine_writer_ram(spkt, 16);
    assert(!shine_stage_emit_list(st, SHINE_WLIST_OPAQUE, &sw, NULL));

    // An unknown cell must be refused, both in a list that fits the stage and
    // in one longer than its cell count.
    const uint16_t bad_short[2] = {0, 99};
    const uint16_t bad_long[4] = {0, 1, 99, 0};
    assert(shine_stage_prepare_cells(st, &lod_view, bad_short, 2) == 0);
    assert(shine_stage_prepare_cells(st, &lod_view, bad_long, 4) == 0);

    uint32_t inf = 0x7f800000u;
    ShineView invalid = lod_view;
    memcpy(&invalid.width, &inf, sizeof inf);
    assert(!shine_stage_prepare_cells(st, &invalid, &alt_cid, 1));
    invalid = lod_view;
    memcpy(&invalid.focal_x, &inf, sizeof inf);
    assert(!shine_stage_prepare_cells(st, &invalid, &alt_cid, 1));
    assert(!shine_stage_emit_list(st, SHINE_WLIST_OPAQUE, &sw, NULL));
}

static ShineView scale_view(ShineView view, float scale)
{
    for (unsigned i = 0; i < 4; ++i)
        view.camera.col[i].xyz = shz_vec3_scale(view.camera.col[i].xyz, scale);
    view.near_z *= scale;
    return view;
}

// Scaling a camera changes the depths it measures, not the pixels a cell covers.
static void test_detail_under_scaled_camera(void)
{
    ShineView lod_view;
    ShineStage *st = open_lod_stage(&lod_view);
    const float scales[] = {0.01f, 1.0f, 100.0f};
    for (unsigned i = 0; i < sizeof scales / sizeof *scales; ++i) {
        ShineView view = scale_view(lod_view, scales[i]);
        for (unsigned coarse = 0; coarse < 2; ++coarse) {
            alignas(32) uint32_t packets[4][8];
            ShineWriter writer = shine_writer_ram(packets, 4);
            // The cell measures 10 pixels.
            shine_stage_set_detail(st, coarse ? 12.0f : 8.0f);
            assert(shine_stage_prepare_view(st, &view));
            assert(shine_stage_emit_list(st, SHINE_WLIST_OPAQUE, &writer, NULL));
            assert(packets[1][6] == (coarse ? 0xff333333u : 0xff111111u));
        }
    }
}

static ShineWorldStats draw_one_block_stage(ShineStage *stage, const ShineView *view)
{
    alignas(32) uint32_t packets[4][8];
    ShineWriter writer = shine_writer_ram(packets, 4);
    assert(shine_stage_prepare_view(stage, view) == 1u << SHINE_WLIST_OPAQUE);
    assert(shine_stage_emit_list(stage, SHINE_WLIST_OPAQUE, &writer, NULL));
    return *shine_stage_stats(stage);
}

// Scaling a camera doesn't move its eye. The triangle at z = 8 faces an eye at
// z = 16 and turns its back on one at the origin.
static void test_scaled_camera(void)
{
    OneBlockStage blob;
    build_one_block_stage(&blob);
    blob.block.flags |= SHINE_WFLAG_HAS_CONE;
    blob.block.axis[2] = 1.0f;
    blob.block.tan_sq = 0.0f;
    blob.block.r_over_cos = 1.25f;
    alignas(32) uint8_t storage[4096];
    ShineStage *stage = shine_stage_open(storage, sizeof storage, &blob, sizeof blob, NULL, 0);
    assert(stage != NULL);

    ShineView facing = shine_view(shz_vec3_init(0, 0, 16), shz_vec3_init(0, 0, 8),
                                  60, 640, 480);
    ShineView behind = front_view();
    const float scales[] = {0.001f, 0.01f, 1.0f, 100.0f};
    for (unsigned i = 0; i < sizeof scales / sizeof *scales; ++i) {
        ShineView view = scale_view(facing, scales[i]);
        ShineWorldStats stats = draw_one_block_stage(stage, &view);
        assert(stats.blocks_drawn == 1 && stats.blocks_cone_culled == 0);
        view = scale_view(behind, scales[i]);
        stats = draw_one_block_stage(stage, &view);
        assert(stats.blocks_drawn == 0 && stats.blocks_cone_culled == 1);
    }

    // A camera that flattens X has no inverse. The transpose still gives the
    // eye's Z, which is all this cone needs.
    facing.camera.left.xyz = behind.camera.left.xyz = shz_vec3_init(0, 0, 0);
    assert(draw_one_block_stage(stage, &facing).blocks_drawn == 1);
    assert(draw_one_block_stage(stage, &behind).blocks_cone_culled == 1);
}

static unsigned nested_failures;

static bool nest_calls(ShineWriter *writer, const void *data)
{
    (void)writer;
    const ShineOutput *output = data;
    ShineView view = front_view();
    ShineMaterial solid = shine_material(NULL, SHINE_OPAQUE, 0);
    ShineSprite sprite = {.x = 0, .y = 0, .width = 16, .height = 16, .depth = 1.0f, .argb = ~0u};
    nested_failures += !shine_begin(&view, output);
    nested_failures += !shine_draw_sprite(&solid, sprite);
    nested_failures += !shine_end();
    return true;
}

// A caller's mistakes must not lose a draw that is already queued. This one
// begins, draws and ends inside a pass on either side of shine_end, and passes
// no actor.
static void test_queue_survives_misuse(void)
{
    ShineView lit_view = front_view();
    alignas(32) uint32_t fpkt[64][8];
    ShineWriter fw = shine_writer_ram(fpkt, 64);
    ShineOutput output = {&fw, open_any, close_any};
    assert(shine_begin(&lit_view, &output));
    ShineMaterial blend_m = shine_material(NULL, SHINE_ALPHA, 0);
    ShineSprite sp = {.x = 4, .y = 4, .width = 16, .height = 16, .depth = 1.0f, .argb = ~0u};
    assert(shine_draw_pass(SHINE_PUNCH, nest_calls, &output));
    assert(shine_draw_sprite(&blend_m, sp));
    nested_failures = 0;
    assert(shine_draw_pass(SHINE_SOLID, nest_calls, &output));
    assert(nested_failures == 3 && shine_stats()->rejected == 1);
    shz_mat4x4_t pose[1];
    shz_mat4x4_init_identity(&pose[0]);
    assert(!shine_draw_actor(NULL, NULL, pose, 1));
    assert(!shine_end());
    assert(nested_failures == 6 && shine_stats()->rejected == 3);
    assert(64 - fw.max_packets == 3); // the sprite's header and two packets
}

static void test_inexact_sprite_uvs(void)
{
    ShineTexture tex = {.width = 32, .height = 32, .levels = 1,
                        .format = SHINE_RGB565, .vram = (void *)0xa4002000u};
    ShineMaterial uv16_cull = shine_material(&tex, SHINE_OPAQUE, 0);
    uv16_cull.header[0] |= SHINE_PCW_UV16_BIT;
    uv16_cull.header[1] |= SHINE_ISP_UV16_BIT;
    ShineView lit_view = front_view();
    alignas(32) uint32_t fpkt[64][8];
    ShineWriter fw = shine_writer_ram(fpkt, 64);
    // 0.1 needs more than the 16 bits a hardware sprite keeps. The quad drawn
    // in its place takes full UVs and stays two-sided, whatever the material.
    ShineSprite quad_sp = {
        .x = 10, .y = 10, .width = 20, .height = 20, .depth = 1.0f,
        .u0 = 0.0f, .v0 = 0.0f, .u1 = 0.1f, .v1 = 1.0f, .argb = ~0u
    };
    // This width is lost when added to x, which leaves nothing to draw.
    ShineSprite sub_ulp = {
        .x = 1.0f, .y = 1.0f, .width = 0x1p-26f, .height = 4.0f, .depth = 1.0f,
        .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1, .argb = ~0u
    };
    assert(begin_frame(&lit_view, &fw) && shine_draw_sprite(&uv16_cull, quad_sp));
    assert(shine_draw_sprite(&uv16_cull, sub_ulp));
    assert(shine_end());
    assert(shine_stats()->strips == 1);
    assert((fpkt[0][0] & SHINE_PCW_UV16_BIT) == 0);
    assert((fpkt[0][1] & (SHINE_ISP_CULL_MASK | SHINE_ISP_UV16_BIT)) == 0);
}

// All three particles are in view, but one packet can't hold the first. The
// batch must stop there and not transform the others.
static void test_particle_budget(void)
{
    ShineParticle parts[3] = {
        {shz_vec3_init(0, 0, 5), 1.0f, ~0u},
        {shz_vec3_init(0, 0, 6), 1.0f, ~0u},
        {shz_vec3_init(0, 0, 7), 1.0f, ~0u}
    };
    ShineMaterial plain_m = shine_material(NULL, SHINE_OPAQUE, 0);
    ShineParticles pbatch = {.items = parts, .count = 3, .material = &plain_m};
    ShineView lit_view = front_view();
    alignas(32) uint32_t fpkt[1][8];
    ShineWriter fw = shine_writer_ram(fpkt, 1);
    assert(begin_frame(&lit_view, &fw) && shine_draw_particles(&pbatch) && !shine_end());
    assert(shine_stats()->transformed == 1 && shine_stats()->strips == 0);
}

static void test_malformed_strip(void)
{
    uint8_t bad_stream[1] = {3}; // a count of three with no indices after it
    ShineDynamicMesh bad_mesh = {.vertices = bind_verts, .strips = bad_stream,
                                 .vertex_count = 3, .strip_bytes = 1};
    ShineMaterial plain_m = shine_material(NULL, SHINE_OPAQUE, 0);
    ShineView lit_view = front_view();
    alignas(32) uint32_t fpkt[64][8];
    ShineWriter fw = shine_writer_ram(fpkt, 64);
    assert(begin_frame(&lit_view, &fw) && shine_draw_dynamic_mesh(&bad_mesh, NULL, &plain_m) && !shine_end());
    assert(shine_stats()->vertices == 0 && shine_stats()->rejected == 1);
}

// The first strip needs a header and five vertices, one packet too many. The
// second would fit, but a mesh must stop at the first strip that doesn't.
static void test_strip_budget(void)
{
    ShineVertex s5_verts[5] = {
        {-1, 0, 5, 0, 0, -1, 0, 0, ~0u}, {0, 0, 5, 0, 0, -1, 0, 0, ~0u},
        { 0, 1, 5, 0, 0, -1, 0, 0, ~0u}, {1, 0, 5, 0, 0, -1, 0, 0, ~0u},
        { 1, 1, 5, 0, 0, -1, 0, 0, ~0u}
    };
    uint8_t two_strips[10] = {5, 0, 1, 2, 3, 4, 3, 0, 1, 2};
    ShineDynamicMesh two_mesh;
    assert(shine_dynamic_mesh_init(&two_mesh, s5_verts, 5, two_strips, sizeof two_strips));
    ShineMaterial plain_m = shine_material(NULL, SHINE_OPAQUE, 0);
    ShineView lit_view = front_view();
    alignas(32) uint32_t fpkt[5][8];
    ShineWriter fw = shine_writer_ram(fpkt, 5);
    assert(begin_frame(&lit_view, &fw) && shine_draw_dynamic_mesh(&two_mesh, NULL, &plain_m) && !shine_end());
    assert(fw.max_packets == 5 && shine_stats()->strips == 0);
}


// The near plane cuts both triangles of a strip. All that is left of each takes
// the color of its last corner, whether that corner is in front or behind.
static void test_flat_clip(void)
{
    const ShineVertex v[4] = {
        {-1, 0, -1, 0, 0, 1, 0, 0, 0xff000011u}, {-1, 1, 5, 0, 0, 1, 0, 0, 0xff002200u},
        { 1, 0, -1, 0, 0, 1, 0, 0, 0xff330000u}, { 1, 1, 5, 0, 0, 1, 0, 0, 0xff444444u}
    };
    const ShineMaterial flat = shine_material(NULL, SHINE_OPAQUE,
                                              SHINE_FLAT | SHINE_UNLIT | SHINE_DOUBLE_SIDED);
    const ShineView view = front_view();
    alignas(32) uint32_t packets[8][8];
    ShineWriter writer = shine_writer_ram(packets, 8);
    assert(begin_frame(&view, &writer) && shine_draw_strip(v, 4, NULL, &flat) && shine_end());
    // One header, a triangle with one corner in front and one with two.
    assert(writer.max_packets == 0 && shine_stats()->clipped_triangles == 2);
    assert(packets[3][0] == SHINE_PVR_EOL && packets[3][6] == v[2].argb);
    assert(packets[6][6] == v[3].argb);
    assert(packets[7][0] == SHINE_PVR_EOL && packets[7][6] == v[3].argb);
}

static void test_shadow_field(void)
{
    // A hull without planes is its box alone.
    ShineShadowHull hull = {{-1, -1, -1}, {1, 1, 1}, 0, 0};
    ShineShadowField sf = {&hull, NULL, 1};
    assert(shine_shadow_field_test(&sf, 0.0f, 0.0f, 0.0f));
    assert(!shine_shadow_field_test(&sf, 2.0f, 0.0f, 0.0f));
    const float nan_f = shine_bits_f32(0x7fc00000u);
    assert(!shine_shadow_field_test(&sf, nan_f, 0.0f, 0.0f));
}

static void test_uv16_special_values(void)
{
    // Dropping the low 16 bits of this NaN would leave infinity.
    float snan_f;
    uint32_t snan_bits = 0x7f800001u;
    memcpy(&snan_f, &snan_bits, sizeof snan_f);
    uint16_t h = shine_uv16_half(snan_f);
    assert((h & 0x7f80u) == 0x7f80u && (h & 0x007fu) != 0u);
    assert(shine_uv16_half(shine_bits_f32(0x7f800000u)) == 0x7f80u);
    assert(shine_uv16_half(shine_bits_f32(0xff800000u)) == 0xff80u);
}

static void test_texture_past_vram(void)
{
    // The texture takes 8 KiB and starts 256 bytes before the end of VRAM.
    ShineTexture oob_tex = {
        .vram = (void *)(uintptr_t)0x047fff00u,
        .format = SHINE_RGB565, .width = 64, .height = 64, .levels = 1
    };
    assert(shine_material(&oob_tex, SHINE_OPAQUE, 0).header[0] == 0);
}

// A cursor must name a queue that maps into the TA's 8 MiB polygon window. The
// YUV converter follows it.
static void test_sq_cursor_range(void)
{
    ShinePvr pvr;
    ShineView v = front_view();
    uint32_t cursor;
    ShineWriter w = shine_writer_sq(&cursor);
    const uint32_t good[] = {0xe0000000u, 0xe0000020u, 0xe07fffe0u};
    for (unsigned i = 0; i < sizeof good / sizeof *good; ++i) {
        cursor = good[i];
        assert(shine_pvr_begin(&pvr, &v, &w));
    }
    const uint32_t bad[] = {0, 0xdfffffe0u, 0xe0000010u, 0xe0800000u, 0xe4000000u};
    for (unsigned i = 0; i < sizeof bad / sizeof *bad; ++i) {
        cursor = bad[i];
        assert(!shine_pvr_begin(&pvr, &v, &w));
    }
}

// Three packets of a caller's own leave the third one's queue as the last.
static void test_lent_sq(void)
{
    uint32_t last = 0xe0000000u;
    ShineWriter w = shine_writer_sq(&last);
    uint32_t *sq = shine_writer_next_sq(&w);
    assert((uintptr_t)sq == 0xe0000020u && last == 0xe0000000u);
    shine_writer_set_next_sq(&w, sq + 3 * 8);
    assert(last == 0xe0000020u);
    assert((uintptr_t)shine_writer_next_sq(&w) == 0xe0000000u);
}

static void test_sq_batch_cursor(void)
{
    ShineView v = front_view();
    uint32_t last = SHINE_SQ_APERTURE;
    ShineWriter w = shine_writer_sq(&last);
    ShinePvr pvr;
    assert(shine_pvr_begin(&pvr, &v, &w));

    PacketBatch b;
    assert(batch_begin(&b, &pvr, 3));
    uintptr_t s0 = (uintptr_t)batch_slot(&b);
    uintptr_t s1 = (uintptr_t)batch_slot(&b);
    uintptr_t s2 = (uintptr_t)batch_slot(&b);
    assert((s0 & 32u) == 32u && s1 == s0 + 32u && s2 == s0 + 64u);
    batch_end(&b, &pvr);
    assert(shine_valid_sq_cursor(last) && last == (uint32_t)s2);
    assert((uintptr_t)shine_writer_next_sq(&w) == SHINE_SQ_APERTURE);

    // An empty batch keeps the last queue and stays inside the TA window.
    assert(batch_begin(&b, &pvr, 0));
    batch_end(&b, &pvr);
    assert(shine_valid_sq_cursor(last) && (last & 32u) == 32u);

    // Even at the end of the 8 MiB window, the next batch restarts near its base.
    last = SHINE_SQ_APERTURE + SHINE_SQ_TA_WINDOW - SHINE_PACKET_ALIGN;
    assert(batch_begin(&b, &pvr, 2));
    uintptr_t n0 = (uintptr_t)batch_slot(&b);
    uintptr_t n1 = (uintptr_t)batch_slot(&b);
    assert(n0 <= SHINE_SQ_APERTURE + 2u * SHINE_PACKET_ALIGN);
    assert(!(n0 & 32u) && n1 == n0 + 32u);
    batch_end(&b, &pvr);
    assert(shine_valid_sq_cursor(last) && (last & 32u) == 32u);
}

// Both boxes reach into the view. Their coordinates are so large that they
// round by a unit or more, which must not cull them.
static void test_large_box_rounding(void)
{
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
}

// The box starts at depth 9, in front of a wall at depth 10. It is 2^28 deep,
// so its middle rounds up by 7. That must not move its front past the wall.
static void test_deep_box_at_wall(void)
{
    ShinePvrWall wall = {0};
    shine_pvr_wall_offer(&wall, shz_vec3_init(-16, -16, 0.1f), shz_vec3_init(656, -16, 0.1f),
                         shz_vec3_init(-16, 496, 0.1f), shz_vec3_init(656, 496, 0.1f),
                         640.0f, 480.0f);
    assert(wall.area > 0.0f);
    ShineProjection proj = {320.0f, 240.0f, 320.0f, 240.0f};
    shz_mat4x4_t tx;
    shz_mat4x4_init_translation(&tx, 0.0f, 0.0f, 9.0f);
    shz_xmtrx_load_4x4(&tx);
    float wlo[3] = {-1.0f, -1.0f, 0.0f};
    float whi[3] = {1.0f, 1.0f, (float)(1u << 28)};
    assert(!shine_pvr_wall_hides(&wall, wlo, whi, &proj));
}

static void test_contour(void)
{
    // A face count or a far ring out of range must give no triangles and clear
    // the side count, in the compiled form and in the baked links.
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
    side_cnt = 99;
    assert(shine_contour_indices(faces, fc, 32768u, tet_pts, ldir, out_idx, &side_cnt) == 0);
    assert(side_cnt == 0);

    const ShineContourLink tetra[] = {
        {0, 1, 2, 1, 3, 2}, {1, 3, 2, 2, 3, 0},
        {2, 3, 0, 3, 1, 0}, {3, 1, 0, 0, 1, 2}
    };
    int16_t baked[24];
    side_cnt = 99;
    assert(!shine_contour_links(tetra, 4, 33, tet_pts, ldir, baked, &side_cnt));
    assert(!side_cnt);
    side_cnt = 99;
    assert(!shine_contour_links(tetra, 65, 0, tet_pts, ldir, baked, &side_cnt));
    assert(!side_cnt);

    // Both forms must agree on the triangles, their winding and their order for
    // light from any side, with a far cap and without.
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
}

// A receding shadow that leaves through one side of the screen can end in a
// fan to its vanishing point. Each far end must lie on the line from its near
// end to that point. Test all four sides.
static void test_open_extrusion_fan(void)
{
    ShineProjection proj = {320.0f, 240.0f, 320.0f, 240.0f};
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
}

// The far end lies just inside the screen, though its vanishing point is below
// it. The shadow must keep its true far cap.
static void test_closed_extrusion(void)
{
    ShineProjection proj = {320.0f, 240.0f, 320.0f, 240.0f};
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

// A NaN depth at the end of a shadow must not count as hidden.
static void test_trim_nan_depth(void)
{
    ShineOccluder occ;
    assert(shine_pvr_occluder(&occ, shz_vec3_init(0, 0, 1.0f),
                              shz_vec3_init(128, 0, 1.0f),
                              shz_vec3_init(0, 128, 1.0f), 32.0f, 128.0f));
    float ext_pts[16] = {
        16, 16, 0.5f, 2,  24, 16, 0.5f, 2,
        32, 32, 0.5f, 2,  32, 32, shine_bits_f32(0x7fc00000u), 2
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

static void test_invalid_materials(void)
{
    ShineView v = front_view();
    uint32_t pkts[32][8] __attribute__((aligned(32)));
    ShineWriter w = shine_writer_ram(pkts, 32);
    ShinePvr pvr;
    assert(shine_pvr_begin(&pvr, &v, &w));
    ShineMaterial bad_pcw = {.blend = SHINE_OPAQUE};
    ShineGeometry g_bad = {.material = &bad_pcw, .dynamic = bind_mesh};
    shine_emit_geometry(&pvr, &g_bad, SHINE_SOLID);
    assert(pvr.stats.rejected == 1u && pvr.stats.headers == 0u);

    ShineMaterial bad_blend = shine_material(NULL, SHINE_OPAQUE, 0);
    bad_blend.blend = (ShineBlend)99;
    g_bad.material = &bad_blend;
    shine_emit_geometry(&pvr, &g_bad, SHINE_SOLID);
    assert(pvr.stats.rejected == 2u && pvr.stats.headers == 0u);
}

typedef struct {
    const ShineView *view;
    ShineGeometry geometry;
} GeometryPass;

static bool draw_geometry(ShineWriter *writer, const void *data)
{
    const GeometryPass *pass = data;
    ShinePvr pvr;
    assert(shine_pvr_begin(&pvr, pass->view, writer));
    shine_emit_geometry(&pvr, &pass->geometry, SHINE_SOLID);
    return true;
}

// A pass and the frame take turns on one writer. Neither knows which header the
// other left active, so each must send its own, even for the same material.
static void test_header_around_pass(void)
{
    ShineVertex verts[3] = {
        {-1.0f, -1.0f, 4.0f, 0, 0, -1, 0, 0, ~0u},
        { 1.0f, -1.0f, 4.0f, 0, 0, -1, 1, 0, ~0u},
        { 0.0f,  1.0f, 4.0f, 0, 0, -1, 0, 1, ~0u},
    };
    uint8_t strips[4] = {3, 0, 1, 2};
    ShineDynamicMesh dyn = {0};
    assert(shine_dynamic_mesh_init(&dyn, verts, 3, strips, sizeof strips));
    ShineMaterial solid = shine_material(NULL, SHINE_OPAQUE, 0);
    ShineView v = front_view();
    alignas(32) uint32_t pkts[32][8];
    ShineWriter w = shine_writer_ram(pkts, 32);
    GeometryPass own = {&v, {.material = &solid, .dynamic = dyn}};
    assert(begin_frame(&v, &w));
    assert(shine_draw_dynamic_mesh(&dyn, NULL, &solid));
    assert(shine_draw_pass(SHINE_SOLID, draw_geometry, &own));
    assert(shine_draw_dynamic_mesh(&dyn, NULL, &solid));
    assert(shine_stats()->headers == 2u && shine_end());
    assert(32 - w.max_packets == 12);
    for (unsigned i = 0; i < 12; i += 4)
        assert(!memcmp(pkts[i], solid.header, sizeof solid.header));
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
    ShineSqStream stream = {.direct_ta = true};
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

static float float_from_bits(uint32_t bits)
{
    __asm__("" : "+r"(bits));
    float value;
    memcpy(&value, &bits, sizeof value);
    return value;
}

static void test_invalid_inputs_and_nan(void)
{
    const float qnan = float_from_bits(0x7fc00000u);
    const float pinf = float_from_bits(0x7f800000u);

    // shine_project_lit must count NaN depth as clipped even under -ffast-math.
    ShineProjection lit_proj = {
        .scale_x = 100.0f, .scale_y = 100.0f,
        .cx = 320.0f, .cy = 240.0f
    };
    shz_mat4x4_t id;
    shz_mat4x4_init_identity(&id);
    shz_xmtrx_load_4x4(&id);
    float nan_v[6] = {0.0f, 0.0f, qnan, 0.0f, 0.0f, 1.0f};
    float out_pt[4] = {0};
    assert(shine_project_lit(&lit_proj, shz_vec4_init(0, 0, 1, 0),
                             nan_v, out_pt, 1, 1.0f) == 1);

    // shine_shadow_field_test must reject NULL planes when a hull has planes,
    // and reject NaN coordinates even under -ffast-math.
    ShineShadowHull hull_with_plane = {
        .low = {-1.0f, -1.0f, -1.0f}, .high = {1.0f, 1.0f, 1.0f},
        .first_plane = 0, .plane_count = 1
    };
    ShineShadowField null_planes = {
        .hulls = &hull_with_plane, .planes = NULL, .hull_count = 1
    };
    assert(!shine_shadow_field_test(&null_planes, 0.0f, 0.0f, 0.0f));
    ShineShadowHull box_hull = {
        .low = {-1.0f, -1.0f, -1.0f}, .high = {1.0f, 1.0f, 1.0f},
        .first_plane = 0, .plane_count = 0
    };
    ShineShadowField box_field = {
        .hulls = &box_hull, .planes = NULL, .hull_count = 1
    };
    assert(shine_shadow_field_test(&box_field, 0.0f, 0.0f, 0.0f));
    assert(!shine_shadow_field_test(&box_field, qnan, 0.0f, 0.0f));

    // shine_stage_set_detail must clamp/clear +Inf and NaN; shine_stage_emit_list
    // must validate the writer even on empty lists and allow max_packets == 0
    // for SHINE_WRITE_SQ.
    ShineView lod_view;
    ShineStage *st = open_lod_stage(&lod_view);
    shine_stage_set_detail(st, pinf);
    assert(shine_stage_prepare_view(st, &lod_view) == (1u << SHINE_WLIST_OPAQUE));
    shine_stage_set_detail(st, qnan);
    assert(shine_stage_prepare_view(st, &lod_view) == (1u << SHINE_WLIST_OPAQUE));

    ShineWriter bad_writer = {.mode = SHINE_WRITE_RAM, .dest = NULL, .max_packets = 8};
    assert(!shine_stage_emit_list(st, SHINE_WLIST_OPAQUE, &bad_writer, NULL));
    assert(!shine_stage_emit_list(st, SHINE_WLIST_TRANS, &bad_writer, NULL));

    uint32_t bad_sq = 0xe0800000u;
    ShineWriter bad_sq_writer = {.mode = SHINE_WRITE_SQ, .dest = &bad_sq, .max_packets = 0};
    assert(!shine_stage_emit_list(st, SHINE_WLIST_TRANS, &bad_sq_writer, NULL));

    uint32_t good_sq = 0xe0000000u;
    ShineWriter sq_writer = {.mode = SHINE_WRITE_SQ, .dest = &good_sq, .max_packets = 0};
    assert(shine_stage_emit_list(st, SHINE_WLIST_TRANS, &sq_writer, NULL));

    alignas(32) uint32_t ram_buf[64];
    ShineWriter ram_writer = shine_writer_ram(ram_buf, 8);
    assert(shine_stage_emit_list(st, SHINE_WLIST_OPAQUE, &ram_writer, NULL));
    assert((uint32_t *)ram_writer.dest > ram_buf && shine_stage_stats(st)->blocks_drawn > 0);

    // shine_emit_actor and shine_emit_shadow must record rejected draws on malformed inputs,
    // while empty shadow volumes remain a valid no-op.
    ShinePvr pvr;
    ShineWriter ok_writer = shine_writer_ram(ram_buf, 8);
    assert(shine_pvr_begin(&pvr, &lod_view, &ok_writer));
    shine_emit_actor(&pvr, NULL, NULL, NULL, 0, NULL);
    assert(pvr.stats.rejected == 1);
    ShineShadow empty_shadow = {0};
    shine_emit_shadow(&pvr, &empty_shadow);
    assert(pvr.stats.rejected == 1);
    ShineShadow bad_shadow = {.triangle_count = 1};
    shine_emit_shadow(&pvr, &bad_shadow);
    assert(pvr.stats.rejected == 2);

    uint8_t dummy_byte = 0;
    ShineMesh zero_blocks = {.data = &dummy_byte, .block_count = 0, .material_count = 1};
    ShineMaterial ok_mat = shine_material(NULL, SHINE_OPAQUE, SHINE_UNLIT);
    ShineModel model_out = {0};
    assert(!shine_model_init(&model_out, &zero_blocks, &ok_mat, 1));
    ShineMesh missing_blocks = {.data = &dummy_byte, .block_count = 1, .material_count = 1};
    ShineGeometry bad_geom = {.mesh = &missing_blocks, .material = &ok_mat};
    shine_emit_geometry(&pvr, &bad_geom, SHINE_SOLID);
    assert(pvr.stats.rejected == 3);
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
    test_invalid_inputs_and_nan();
    test_extrusion_trim();
    test_sphere_view();
    ShineView view = shine_view(shz_vec3_init(0, 0, 0), shz_vec3_init(0, 0, -1),
                                60, 640, 480);
    frame(&view);
    mesh_asset(&view, argv[1], false);
    mesh_asset(&view, argv[2], true);
    world(argv[3], true);
    world(argv[4], false);
    test_direct_frame();
    test_sprite_packets();
    test_materials_and_formats();
    test_mixed_frame(argv[4], argv[1]);
    test_untextured_highlight();
    test_actor_lighting();
    test_split_cells();
    test_stage_without_tree();
    test_invalid_output();
    test_writer_per_list();
    test_copied_arguments();
    test_queue_limits();
    test_packet_budgets();
    test_shared_sprite_header();
    test_misaligned_actor_storage();
    test_empty_writer();
    test_missing_cell();
    test_frame_clears_selection();
    test_bump_sprite();
    test_infinite_view();
    test_clip_far_vertices();
    test_highlight_clamp();
    test_stage_cell_selection();
    test_stage_failures();
    test_scaled_camera();
    test_detail_under_scaled_camera();
    test_queue_survives_misuse();
    test_inexact_sprite_uvs();
    test_particle_budget();
    test_malformed_strip();
    test_strip_budget();
    test_flat_clip();
    test_shadow_field();
    test_uv16_special_values();
    test_texture_past_vram();
    test_sq_cursor_range();
    test_lent_sq();
    test_sq_batch_cursor();
    test_large_box_rounding();
    test_deep_box_at_wall();
    test_contour();
    test_open_extrusion_fan();
    test_closed_extrusion();
    test_trim_nan_depth();
    test_invalid_materials();
    test_header_around_pass();
    for (int i = 5; i < argc; ++i)
        texture(argv[i]);
    puts("frame and asset tests passed");
    return 0;
}
