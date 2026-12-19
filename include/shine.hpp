#ifndef SHINE_HPP
#define SHINE_HPP

#include <shine.h>

namespace shine {

/* RAII wrapper around one active ShineFrame (see shine_frame_begin).
 * Failed begin leaves the Frame inactive: operator bool(), draw(), and end()
 * return false. end() consumes the handle once; ~Frame() ignores end errors. */
class Frame {
    ShineFrame *frame;

public:
    Frame(const ShineView &view, const ShineOutput &output,
          ShineRenderer *renderer = nullptr)
        : frame(shine_frame_begin(renderer, &view, &output)) {}
    Frame(const Frame &) = delete;
    Frame &operator=(const Frame &) = delete;
    ~Frame() { if (frame) shine_frame_end(frame); }

    explicit operator bool() const { return frame != nullptr; }

    /* Non-owning C handle, valid until end() or destruction. Do not call
     * shine_frame_end() on it directly; Frame owns closing. */
    ShineFrame *raw() const & { return frame; }
    ShineFrame *raw() const && = delete;

    /* Deferred lists borrow models, meshes and stages until end().
     * Actors, poses, materials and batch descriptors are also borrowed. */
    bool draw(ShineStage &stage) const
    {
        return frame && shine_frame_draw_stage(frame, &stage);
    }

    bool draw(ShineStage &stage, const uint16_t *cells, size_t count) const
    {
        return frame && shine_frame_draw_cells(frame, &stage, cells, count);
    }

    bool draw(const ShineModel &model,
              const shz_mat4x4_t *transform = nullptr) const
    {
        return frame && shine_frame_draw_model(frame, &model, transform);
    }

    bool draw(const ShineModel &model,
              const shz_mat4x4_t *transforms, size_t count) const
    {
        return frame && shine_frame_draw_instances(frame, &model, transforms, count);
    }

    bool draw(const ShineMesh &mesh, const ShineMaterial &material,
              const shz_mat4x4_t *transform = nullptr) const
    {
        return frame && shine_frame_draw_mesh(frame, &mesh, transform, &material);
    }

    bool draw(const ShineActor &actor, const shz_mat4x4_t *pose, size_t bone_count,
              const shz_mat4x4_t *transform = nullptr) const
    {
        return frame && shine_frame_draw_actor(frame, &actor, transform, pose, bone_count);
    }

    bool draw(const ShineDynamicMesh &mesh, const ShineMaterial &material,
              const shz_mat4x4_t *transform = nullptr) const
    {
        return frame && shine_frame_draw_dynamic_mesh(frame, &mesh, transform, &material);
    }

    bool draw(ShineSprite sprite, const ShineMaterial &material) const
    {
        return frame && shine_frame_draw_sprite(frame, &material, sprite);
    }

    bool draw(const ShineSprites &batch) const
    {
        return frame && shine_frame_draw_sprites(frame, &batch);
    }

    bool draw(const ShineParticles &batch) const
    {
        return frame && shine_frame_draw_particles(frame, &batch);
    }

    bool draw(const ShineShadow &shadow) const
    {
        return frame && shine_frame_draw_shadow(frame, &shadow);
    }

    /* Reject temporary rvalues (const and non-const) for borrowed arguments.
     * Caller-owned arrays (pose, batch storage) must also outlive the frame. */
    bool draw(const ShineStage &&) const = delete;
    bool draw(const ShineStage &&, const uint16_t *, size_t) const = delete;
    bool draw(const ShineModel &&, const shz_mat4x4_t * = nullptr) const = delete;
    bool draw(const ShineModel &&, const shz_mat4x4_t *, size_t) const = delete;
    bool draw(const ShineActor &&, const shz_mat4x4_t *, size_t,
              const shz_mat4x4_t * = nullptr) const = delete;
    bool draw(const ShineMesh &&, const ShineMaterial &, const shz_mat4x4_t * = nullptr) const = delete;
    bool draw(const ShineMesh &, const ShineMaterial &&, const shz_mat4x4_t * = nullptr) const = delete;
    bool draw(const ShineDynamicMesh &, const ShineMaterial &&, const shz_mat4x4_t * = nullptr) const = delete;
    bool draw(ShineSprite, const ShineMaterial &&) const = delete;
    bool draw(const ShineSprites &&) const = delete;
    bool draw(const ShineParticles &&) const = delete;
    bool draw(const ShineShadow &&) const = delete;

    /* Callbacks must not end or destroy their owning Frame. */
    bool end()
    {
        if (!frame)
            return false;
        ShineFrame *f = frame;
        frame = nullptr;
        return shine_frame_end(f);
    }
};

} // namespace shine
#endif
