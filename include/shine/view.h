#ifndef SHINE_VIEW_H
#define SHINE_VIEW_H

#include <sh4zam/shz_matrix.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { SHINE_MAX_LIGHTS = 4 };

typedef struct {
    shz_vec3_t direction; // From the surface toward the light, in world space.
    shz_vec3_t color;     // Linear RGB multipliers.
} ShineLight;

typedef struct {
    shz_mat4x4_t camera; // World to view, positive depth in front.
    // Viewport dimensions and focal lengths are in pixels. near_z is in view units.
    float width, height, focal_x, focal_y, near_z;
    shz_vec3_t ambient;
    unsigned light_count;
    ShineLight lights[SHINE_MAX_LIGHTS];
} ShineView;

// Build a +Y up camera for positive width, height, and vertical FOV in (0, 180)
// degrees. Coincident eye and target select world -Z.
// Defaults to near_z = 0.1 and unit white ambient.
ShineView shine_view(shz_vec3_t eye, shz_vec3_t target, float vertical_fov,
                     float width, float height);

#ifdef __cplusplus
}
#endif
#endif
