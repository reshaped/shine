// Rotating ring of crystals and additive glints driven directly on KallistiOS.
#include <kos.h>
#include <shine.h>
#include <sh4zam/shz_trig.h>

enum {
    CRYSTAL_COUNT = 9,
    GLINT_LONG    = 10,
    GLINT_SHORT   = 2,
    SCREEN_WIDTH  = 640,
    SCREEN_HEIGHT = 480
};

static const float RING_RADIUS = 3.7f;
static const float ORBIT_SPEED = 0.55f;
static const float TWO_PI = 6.2831853f;

static const ShineVertex crystal[] = {
    { 0,  1.6f, 0,  0,  1,  0, 0, 0, 0xfff7fcff},
    { 0, -1.6f, 0,  0, -1,  0, 0, 0, 0xff5125ac},
    { 1,  0,    0,  1,  0,  0, 0, 0, 0xffff63db},
    { 0,  0,    1,  0,  0,  1, 0, 0, 0xff9465ff},
    {-1,  0,    0, -1,  0,  0, 0, 0, 0xff29faff},
    { 0,  0,   -1,  0,  0, -1, 0, 0, 0xffffb3fc}
};

// Each strip starts with its vertex count. The next four indices
// join the top and bottom faces along one edge of the crystal.
static const uint8_t strips[] = {
    4, 0, 3, 2, 1, 4, 0, 4, 3, 1,
    4, 0, 5, 4, 1, 4, 0, 2, 5, 1
};

static bool open_list(ShineList list)
{
    static const pvr_list_t lists[SHINE_BLENDED + 1] = {
        [SHINE_SOLID]   = PVR_LIST_OP_POLY,
        [SHINE_SHADOWS] = PVR_LIST_OP_MOD,
        [SHINE_PUNCH]   = PVR_LIST_PT_POLY,
        [SHINE_BLENDED] = PVR_LIST_TR_POLY
    };
    return (unsigned)list <= SHINE_BLENDED && pvr_list_begin(lists[list]) == 0;
}

static bool close_list(void)
{
    return pvr_list_finish() == 0;
}

static bool quit(void)
{
    maple_device_t *pad = maple_enum_type(0, MAPLE_FUNC_CONTROLLER);
    cont_state_t *state = pad ? maple_dev_status(pad) : NULL;
    return state && (state->buttons & CONT_START);
}

static float wrap_angle(float angle)
{
    while (angle >= TWO_PI)
        angle -= TWO_PI;
    return angle;
}

int main(void)
{
    ShineDynamicMesh mesh;
    const size_t crystal_verts = sizeof crystal / sizeof crystal[0];
    pvr_init_params_t params = pvr_default_params;
    if (!shine_dynamic_mesh_init(&mesh, crystal, crystal_verts, strips, sizeof strips) ||
        pvr_init(&params) < 0)
        return 1;

    ShineMaterial glass = shine_material(NULL, SHINE_OPAQUE, 0);
    ShineMaterial glow = shine_material(NULL, SHINE_ADD, SHINE_NO_DEPTH_WRITE);
    ShineView view = shine_view(shz_vec3_init(0, 3, 10), shz_vec3_init(0, 0, 0),
                                51.0f, SCREEN_WIDTH, SCREEN_HEIGHT);
    view.ambient = shz_vec3_init(0.34f, 0.25f, 0.51f);
    view.lights[0] = (ShineLight){shz_vec3_normalize(shz_vec3_init(1, 2, 1)),
                                  shz_vec3_init(1, 0.8f, 0.6f)};
    view.lights[1] = (ShineLight){shz_vec3_normalize(shz_vec3_init(-1, 0, 1)),
                                  shz_vec3_init(0.3f, 0.8f, 1)};
    view.light_count = 2;
    // KOS owns the scene. Share its store queue cursor so both writers
    // agree on which queue to use next.
    ShineWriter queue = shine_writer_sq(&pvr_dr_addr);
    ShineOutput output = {&queue, open_list, close_list};

    bool ok = true;
    uint64_t prev_ms = timer_ms_gettime64();
    float spin = 0.0f, orbit = 0.0f;
    while (ok && !quit()) {
        uint64_t now_ms = timer_ms_gettime64();
        float dt = (float)(now_ms - prev_ms) * 0.001f;
        prev_ms = now_ms;
        spin = wrap_angle(spin + dt);
        orbit = wrap_angle(orbit + dt * ORBIT_SPEED);

        if (pvr_wait_ready() < 0) {
            ok = false;
            break;
        }
        pvr_scene_begin();
        if (!shine_begin(&view, &output)) {
            pvr_scene_finish();
            ok = false;
            break;
        }
        bool drawn = true;
        for (int i = 0; i < CRYSTAL_COUNT && drawn; ++i) {
            float phase = orbit + (float)i * (TWO_PI / CRYSTAL_COUNT);
            shz_mat4x4_t pose;
            shz_mat4x4_init_rotation_y(&pose, phase + spin);
            pose.pos = shz_vec4_init(RING_RADIUS * shz_cosf(phase),
                                     0.5f * shz_sinf(3 * phase + spin),
                                     RING_RADIUS * shz_sinf(phase), 1);
            drawn = shine_draw_dynamic_mesh(&mesh, &pose, &glass);
            float x = view.width * (0.5f + 0.41f * shz_sinf(phase));
            float y = view.height * (0.5f + 0.3f * shz_cosf(2 * phase + spin));
            ShineSprite spark = {
                x - GLINT_LONG * 0.5f, y - GLINT_SHORT * 0.5f,
                GLINT_LONG, GLINT_SHORT, 1, 0, 0, 1, 1, 0xa0aacfff
            };
            drawn = drawn && shine_draw_sprite(&glow, spark);
            // The deferred draw copied the first bar. Reuse the local
            // sprite for the second bar of the glint.
            spark.x = x - GLINT_SHORT * 0.5f;
            spark.y = y - GLINT_LONG * 0.5f;
            spark.width = GLINT_SHORT;
            spark.height = GLINT_LONG;
            drawn = drawn && shine_draw_sprite(&glow, spark);
        }
        // Even a rejected draw leaves the frame and KOS scene open.
        bool ended = shine_end();
        bool finished = pvr_scene_finish() == 0;
        ok = ended && finished && drawn;
    }
    pvr_wait_render_done();
    pvr_shutdown();
    return ok ? 0 : 1;
}
