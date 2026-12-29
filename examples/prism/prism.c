// A self-contained Dreamcast program. The startup code masks interrupts,
// so service the video driver in its wait loop.
#include <shine/dc_hw.h>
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

static void poll_video(void *arg)
{
    (void)arg;
    shine_hw_isr();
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
    ShineHwConfig video = shine_hw_default_config();
    if (!shine_dynamic_mesh_init(&mesh, crystal, crystal_verts, strips, sizeof strips) ||
        !shine_hw_init(&video))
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
    shine_hw_set_wait_callback(poll_video, NULL);
    float spin = 0.0f, orbit = 0.0f;
    for (;;) {
        spin = wrap_angle(spin + 1.0f / 60.0f);
        orbit = wrap_angle(orbit + ORBIT_SPEED / 60.0f);

        shine_hw_begin_scene();
        if (!shine_begin(&view, shine_hw_output()))
            break;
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
        bool ended = shine_end();
        shine_hw_end_scene();
        shine_hw_flip(NULL, NULL, NULL);
        if (!ended || !drawn || shine_hw_dma_faulted())
            break;
    }
    shine_hw_shutdown();
    return 1;
}
