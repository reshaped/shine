<div align="center">

<img src=".github/logo.png" alt="shine" width="270">

<h1>shine</h1>

<p><strong>Friendly, zero-allocation 3D rendering for the Sega Dreamcast</strong></p>

<p>
  <a href="#draw-a-frame">Draw a Frame</a> ·
  <a href="#compile-ahead-of-time">Compile Ahead of Time</a> ·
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

3D rendering on the Dreamcast can look intimidating from the outside, and old myths treat the console like weak hardware. Neither holds up. With [SH4ZAM](https://github.com/gyrovorbis/sh4zam) on the 200 MHz SH-4, `FTRV` and `FIPR` chew through transforms and lighting while PowerVR2 sorts and shades whole tiles in hardware.

**Shine** is built on one idea: **compile the hard work ahead of time.** Your PC packs standard art into 32-byte-aligned Dreamcast binaries, so at runtime you hand Shine a pointer, allocate nothing on the heap, and draw your scene in a few plain calls.

## Draw a Frame

Submit draws in whatever order makes sense for your game. Shine streams opaque polygons straight to the Tile Accelerator and queues shadows, cutouts, and translucent passes until `shine_end()`:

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

Open a [`ShineRenderer`](include/shine.h) in your own buffer when you want multiple views or custom queue sizes, or include [`shine.hpp`](include/shine.hpp) for an RAII `shine::Frame`. For a complete standalone KallistiOS demo using `<shine.h>` directly, see [`examples/prism/prism.c`](examples/prism/prism.c).

## Compile Ahead of Time

A 200 MHz console with 16 MB of RAM shouldn't burn frame time parsing meshes, building triangle strips, or compressing textures. [`tools/shine-bake`](tools/shine-bake) does all of that at compile time and writes flat, 32-byte-aligned Dreamcast binaries ready to open in place:

- **Geometry** comes pre-stripified into 128-vertex cache-sized blocks with baked normal cones, spatial cells, and optional distant LOD substitutes.
- **Textures** arrive pre-twiddled, mipmapped, VQ-compressed, and optionally snapped to exact 16-bit hardware-sprite UV atlases (`--atlas`).
- **Runtime loading** opens assets in place with zero heap allocation (stages use a caller-sized work buffer)—no parsers, no `malloc`, and no surprise hitches.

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

## Build

You can try Shine and run the host test suite on macOS or Linux with no Dreamcast SDK installed. All you need is a C17 compiler, Python 3.9+, and a local [SH4ZAM](https://github.com/gyrovorbis/sh4zam) checkout (install `Pillow` and `numpy` to include PNG and VQ texture round-trips):

```sh
make check SH4ZAM=../sh4zam
```

Cross-compile `build/libshine.a` for the Dreamcast with an SH-4 GCC toolchain:

```sh
make SH4ZAM=../sh4zam CROSS=sh-elf-
make SH4ZAM=../sh4zam CROSS=sh-elf- SHINE_OCRAM=1
```

- Pass `SHINE_OCRAM=1` (`build/ocram/libshine.a`) to place the 6.5 KiB projection scratchpad in SH-4 operand RAM (`.ocram`).
- In CMake 3.20+, call `add_subdirectory(shine)` and link `shine::shine` (or `shine::core` for standalone geometry and skinning).
- With KallistiOS set up, `make -C examples/prism` builds `examples/prism/build/prism.elf` (pass `SH4ZAM_LIB=/path/to/libsh4zam.a` if SH4ZAM isn't installed as a KOS port).

## Inside the Box

- **Stages** ([`stage.h`](include/shine/stage.h)) — static pre-lit levels with cell BVH frustum culling, distant LOD substitutes, and compact 8-byte corners.
- **Meshes & Models** ([`mesh.h`](include/shine/mesh.h), [`pvr.h`](include/shine/pvr.h)) — compiled `.shn` geometry (`ShineMesh`) with normal-cone culling and seam reuse, paired with materials into `ShineModel` for multi-material drawing and instancing.
- **Actors & Dynamic Meshes** ([`actor.h`](include/shine/actor.h), [`mesh.h`](include/shine/mesh.h)) — single-pass `XMTRX` skeletal skinning with rim highlights (`ShineActor`), plus mutable CPU-generated strips (`ShineDynamicMesh`).
- **Sprites & Shadows** ([`sprites.h`](include/shine/sprites.h), [`shadow.h`](include/shine/shadow.h)) — 64-byte hardware sprites, billboards, tile-culled modifier volumes, and [`shadow_field.h`](include/shine/shadow_field.h) point tests.
- **Store Queues** ([`sq.h`](include/shine/pvr/sq.h), [`writer.h`](include/shine/writer.h)) — one unified 32-byte Store Queue writer driving direct Tile Accelerator streaming (`0x10000000`) and uncached P2 deferred lists.
- **Flexible Backends** ([`shine.h`](include/shine.h), [`dc_hw.h`](include/shine/dc_hw.h)) — plug a 3-field `ShineOutput` straight into KallistiOS or your own renderer, or run bare-metal on Shine's built-in 2-framebuffer CLX2, Ch2 DMA, and 64-bit VRAM driver.

## Thanks

- **[Falco Girgis](https://github.com/gyrovorbis)** — creator of [SH4ZAM](https://github.com/gyrovorbis/sh4zam), for the SH-4 math and memory stack Shine is built on and for his Store Queue and assembly feedback.
- **[KallistiOS](https://github.com/KallistiOS/KallistiOS)** — for decades of Dreamcast hardware documentation, toolchains, and community stewardship.

## License

[MIT](LICENSE) — free to use in commercial and open-source projects. Keep [`LICENSE`](LICENSE) and [`THIRD_PARTY_NOTICES`](THIRD_PARTY_NOTICES) with your distribution (our PVR driver includes [KallistiOS](https://github.com/KallistiOS/KallistiOS)-derived code).
