<div align="center">

<img src=".github/logo.png" alt="shine" width="270">

<h1>shine</h1>

<p><strong>Friendly, zero-allocation 3D rendering for the Sega Dreamcast</strong></p>

<p>
  <a href="#compile-ahead-of-time">Compile Ahead of Time</a> ·
  <a href="#draw-a-frame">Draw a Frame</a> ·
  <a href="#build">Build</a> ·
  <a href="#inside-the-box">Inside the Box</a> ·
  <a href="#thanks">Thanks</a>
</p>

<p>
  <a href="https://github.com/reshaped/shine/actions/workflows/check.yml"><img src="https://github.com/reshaped/shine/actions/workflows/check.yml/badge.svg" alt="CI"></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-MIT-22C55E" alt="MIT License"></a>
  <img src="https://img.shields.io/badge/language-C17%20%7C%20C%2B%2B17-0862E5" alt="C17 | C++17">
  <img src="https://img.shields.io/badge/platform-Dreamcast-FF7A3D" alt="Dreamcast">
</p>

</div>

The Sega Dreamcast is an engineering marvel. Its SH-4 can multiply a 4×4 matrix by a vector in [one instruction](https://skmp.dev/blog/sh4-fpu/). PowerVR2, bless its heart, can’t project a single vertex. It can, however, sort, texture and shade triangles.

**Shine** pairs a 3D renderer for the Dreamcast with an asset compiler for your PC. Two core principles:

- **Anything you can do at build time has no business in the hot path.**
- **Don’t touch the cache if you don’t have to.**

For the math we can’t bake, Shine uses the highly optimized [SH4ZAM](https://github.com/gyrovorbis/sh4zam) library. Its hand-tuned assembly squeezes every last drop of juice out of the SH-4 for culling, skinning, transforms and lighting. We also use its memory routines to prefetch vertices and reserve cache lines for the results.

You supply the buffers. Shine opens compiled assets in place and draws frames without allocating heap memory.

## Compile Ahead of Time

Rendering shares the Dreamcast’s 200 MHz SH-4 with game logic, physics and animation. It’s crowded in here. Let’s be respectful.

[`shine-bake`](tools/shine-bake) builds triangle strips, packs textures and bakes static lighting into the stage’s vertex colors.

- **Geometry** uses triangle strips in blocks of up to 128 vertices. The compiler can also build normal cones, spatial cells and lower-detail geometry for distant views.
- **Textures** support twiddled layouts, mipmaps and vector quantization. Use `--atlas` to align sprite boundaries with the hardware’s 16-bit UV coordinates.
- **Stages** need a separate work buffer. Call [`shine_stage_size`](include/shine/stage.h) for its size and alignment.

| Source | Output | Runtime |
| --- | --- | --- |
| `.obj`, `.gltf`, `.glb` (`--stage`) | `.shnw` stage | [`shine_stage_open`](include/shine/stage.h) |
| `.gltf`, `.glb` | `.shn` mesh | [`shine_mesh_open`](include/shine/mesh.h) |
| `.png` | `.sht` texture (+ `.shp` palette) | [`shine_texture_open`](include/shine/texture.h) |

```sh
tools/shine-bake examples/courtyard.obj -o build/courtyard.shnw --lod --report
tools/shine-bake hero.glb -o build/hero.shn --compact --report
tools/shine-bake sky.png -o build/sky.sht --format rgb565 --mipmaps --vq --report
```

Drop [`assets.mk`](assets.mk) into a Makefile or [`cmake/ShineAssets.cmake`](cmake/ShineAssets.cmake) into CMake to compile art automatically during builds.

## Draw a Frame

Shine streams opaque polygons straight to the Tile Accelerator through the SH-4’s [Store Queues](include/shine/pvr/sq.h). These writes bypass the data cache. `shine_end()` submits the queued shadow volumes, cutouts and translucent geometry.

```c
#include <shine.h>

bool draw_frame(const ShineView *view, const ShineOutput *output,
                ShineStage *stage, const ShineActor *hero,
                const shz_mat4x4_t *transform, const shz_mat4x4_t *pose,
                size_t bones, const ShineSprites *hud)
{
    if (!shine_begin(view, output))
        return false;

    shine_draw_stage(stage);
    shine_draw_actor(hero, transform, pose, bones);
    shine_draw_sprites(hud);
    return shine_end();
}
```

For multiple views or custom queue sizes, open a [`ShineRenderer`](include/shine.h) in your own buffer. The [C++ wrapper](include/shine.hpp) scopes a frame with `shine::Frame`. The [prism example](examples/prism/prism.c) draws a complete frame in C under KallistiOS.

## Build

Host tests require a C17 compiler, Python 3.9 or later and a local [SH4ZAM](https://github.com/gyrovorbis/sh4zam) checkout. Install Pillow and NumPy to include PNG and vector-quantized texture round trips.

```sh
make check SH4ZAM=../sh4zam
```

Cross-compiling `build/libshine.a` requires SH-4 GCC and target C headers, including `math.h` and `string.h`. If your toolchain keeps the headers outside its search path, set `CPPFLAGS` to include the target SDK directory.

```sh
make SH4ZAM=../sh4zam CROSS=sh-elf-
make SH4ZAM=../sh4zam CROSS=sh-elf- SHINE_OCRAM=1
```

- `SHINE_OCRAM=1` builds `build/ocram/libshine.a`. Map the `.ocram` section to SH-4 operand RAM in your linker script and enable operand RAM before drawing.
- In CMake 3.20+, call `add_subdirectory(shine)` and link `shine::shine` (or `shine::core` for standalone geometry and skinning).
- With KallistiOS set up, `make -C examples/prism` builds `examples/prism/build/prism.elf` (pass `SH4ZAM_LIB=/path/to/libsh4zam.a` if SH4ZAM isn't installed as a KOS port).

## Inside the Box

- **Stages** ([`stage.h`](include/shine/stage.h)) — static pre-lit levels with cell BVH frustum culling, distant LOD substitutes, and compact 8-byte corners.
- **Meshes & Models** ([`mesh.h`](include/shine/mesh.h), [`pvr.h`](include/shine/pvr.h)) — compiled `.shn` geometry (`ShineMesh`) with normal-cone culling and seam reuse, paired with materials into `ShineModel` for multi-material drawing and instancing.
- **Actors & Dynamic Meshes** ([`actor.h`](include/shine/actor.h), [`mesh.h`](include/shine/mesh.h)) — single-pass `XMTRX` skeletal skinning with rim highlights (`ShineActor`), plus mutable CPU-generated strips (`ShineDynamicMesh`). For joint-local geometry, [project lit points](include/shine/project.h) once per pose and [emit indexed corners](include/shine/pvr/lit.h) in strip order. Each eight-byte corner carries its own UVs so texture seams can share projected points.
- **Sprites & Shadows** ([`sprites.h`](include/shine/sprites.h), [`shadow.h`](include/shine/shadow.h)) — 64-byte hardware sprites, billboards, tile-culled modifier volumes, and [`shadow_field.h`](include/shine/shadow_field.h) point tests.
- **Store Queues** ([`sq.h`](include/shine/pvr/sq.h), [`writer.h`](include/shine/writer.h)) — one unified 32-byte Store Queue writer driving direct Tile Accelerator streaming (`0x10000000`) and uncached P2 deferred lists.
- **Output** ([`shine.h`](include/shine.h), [`dc_hw.h`](include/shine/dc_hw.h)) — supply a `ShineOutput` for your own display driver or use Shine’s bare-metal driver for double buffering, channel 2 DMA and VRAM allocation.

## Thanks

- **[Falco Girgis](https://github.com/gyrovorbis)** — creator of [SH4ZAM](https://github.com/gyrovorbis/sh4zam), for the SH-4 math and memory stack Shine is built on and for his Store Queue and assembly feedback.
- **[KallistiOS](https://github.com/KallistiOS/KallistiOS)** — for decades of Dreamcast hardware documentation, toolchains, and community stewardship.

## License

[MIT](LICENSE) — free to use in commercial and open-source projects. Keep [`LICENSE`](LICENSE) and [`THIRD_PARTY_NOTICES`](THIRD_PARTY_NOTICES) with your distribution (our PVR driver includes [KallistiOS](https://github.com/KallistiOS/KallistiOS)-derived code).
