// The camera looks along positive view Z. Its basis vectors form rows,
// even though SH4ZAM stores the matrix by columns.
#include <shine/view.h>
#include <sh4zam/shz_trig.h>

static const float shine_default_near_z = 0.1f;

ShineView shine_view(shz_vec3_t eye, shz_vec3_t target, float vertical_fov,
                     float width, float height)
{
    shz_vec3_t forward = shz_vec3_normalize_or(shz_vec3_sub(target, eye),
                                               shz_vec3_init(0, 0, -1));
    shz_vec3_t world_up = shz_vec3_init(0, 1, 0);
    // Looking straight up or down makes the cross product vanish.
    // Project world X onto the view plane to fix the camera's roll.
    shz_vec3_t fallback_right = shz_vec3_normalize_or(
        shz_vec3_sub(shz_vec3_init(1, 0, 0), shz_vec3_scale(forward, forward.x)),
        shz_vec3_init(1, 0, 0));
    shz_vec3_t right = shz_vec3_normalize_or(
        shz_vec3_cross(forward, world_up), fallback_right);
    shz_vec3_t up = shz_vec3_cross(right, forward);
    float focal = shz_divf(0.5f * height, shz_tanf_deg(vertical_fov * 0.5f));
    ShineView view = {
        .width = width, .height = height,
        .focal_x = focal, .focal_y = focal, .near_z = shine_default_near_z,
        .ambient = shz_vec3_init(1, 1, 1)
    };
    view.camera.left = shz_vec4_init(right.x, up.x, forward.x, 0);
    view.camera.up = shz_vec4_init(right.y, up.y, forward.y, 0);
    view.camera.forward = shz_vec4_init(right.z, up.z, forward.z, 0);
    view.camera.pos = shz_vec4_init(-shz_vec3_dot(right, eye), -shz_vec3_dot(up, eye),
                                   -shz_vec3_dot(forward, eye), 1);
    return view;
}
