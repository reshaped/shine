<div align="center">

<img src=".github/logo.png" alt="shine" width="270">

<h1>shine</h1>

<p><strong>Friendly, zero-allocation 3D rendering for the Sega Dreamcast</strong></p>

<p>
  <a href="#compile-ahead-of-time">Compile Ahead of Time</a> ·
  <a href="#draw-a-frame">Draw a Frame</a> ·
  <a href="#build">Build</a> ·
  <a href="#updating-an-existing-project">Updating</a> ·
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

- **Geometry** uses triangle strips. A mesh block holds up to 128 vertices. A stage block shares up to 128 positions across strips, with color and UVs per corner. The compiler can also build normal cones, spatial cells and lower-detail geometry for distant views.
- **Textures** support twiddled layouts, mipmaps and vector quantization. Use `--atlas atlas.json` to snap sprite UVs to the hardware’s 16-bit grid where possible. Mipmaps require a square image. The baker creates or updates the atlas file in place. Check each region’s `hardware_sprite` flag.
- **Stages** need a separate work buffer. Call [`shine_stage_size`](include/shine/stage.h) for its size and alignment.

| Source | Output | Runtime |
| --- | --- | --- |
| `.obj`, or `.gltf` and `.glb` with `--stage` | `.shnw` stage | [`shine_stage_open`](include/shine/stage.h) |
| `.gltf`, `.glb` | `.shn` mesh | [`shine_mesh_open`](include/shine/mesh.h) |
| `.png` | `.sht` texture (+ `.shp` palette for `pal4` and `pal8`) | [`shine_texture_open`](include/shine/texture.h) |

```sh
tools/shine-bake examples/courtyard.obj -o build/courtyard.shnw --lod --report
tools/shine-bake hero.glb -o build/hero.shn --compact --report
tools/shine-bake sky.png -o build/sky.sht --format rgb565 --mipmaps --vq --report
```

Drop [`assets.mk`](assets.mk) into a Makefile or [`cmake/ShineAssets.cmake`](cmake/ShineAssets.cmake) into CMake to compile art automatically during builds.

## Draw a Frame

Shine submits opaque polygons as you draw them. With the [Dreamcast driver](include/shine/dc_hw.h), they go straight to the Tile Accelerator through the SH-4’s [Store Queues](include/shine/pvr/sq.h), bypassing the data cache. `shine_end()` submits the queued shadow volumes, cutouts and translucent geometry.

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

After a successful `shine_begin`, always call `shine_end`. It returns `false` if a draw failed. Packets already submitted stay in the output.

End each frame before starting another view, even with separate renderers. For custom queue sizes, open a [`ShineRenderer`](include/shine.h) in your own buffer. The [C++ wrapper](include/shine.hpp) scopes a frame with `shine::Frame`. The [prism example](examples/prism/prism.c) draws a complete frame in C under KallistiOS.

## Build

If you already use Shine, [check the layout changes](#updating-an-existing-project) before rebuilding.

Run the commands below from the Shine directory. Make and CMake use `../sh4zam` by default. To use the [revision tested in CI](.github/workflows/check.yml), clone [SH4ZAM](https://github.com/gyrovorbis/sh4zam) into a fresh directory.

```sh
git clone https://github.com/gyrovorbis/sh4zam.git ../sh4zam-shine &&
    git -C ../sh4zam-shine checkout --detach 2910be4516a813fdfee031415c23302f900c1acd
```

### Run the host tests

Use a compiler with GNU C17 extensions and Python 3.9 or later. Without Pillow the tests skip the PNG round trips. Without NumPy they skip the vector-quantized texture round trip.

```sh
make check SH4ZAM=../sh4zam-shine
```

Run `make clean` before changing compiler flags or switching SH4ZAM checkouts. This removes `build/`, including any assets you baked there.

### Build for Dreamcast

Compile Shine, SH4ZAM and their callers with `-ml -m4-single-only`. Shine’s assembly expects floating-point arguments in specific registers. Keep ABI options such as `-mdalign` and `-fshort-enums` consistent across objects.

#### Try Prism with KallistiOS

With KallistiOS configured and SH4ZAM built for Dreamcast, build [Prism](examples/prism/prism.c) as `examples/prism/build/prism.elf`. The `SH4ZAM` path selects the headers. Prism links with `-lsh4zam` by default. To link your own build, pass `SH4ZAM_LIB=/path/to/libsh4zam.a`.

```sh
make -C examples/prism SH4ZAM="$PWD/../sh4zam-shine"
```

#### Build the library with Make

You need SH-4 GCC and the target’s C headers. If GCC cannot find the target’s `math.h` or `string.h`, add `-I/path/to/sdk/include` to `CPPFLAGS`.

```sh
make SH4ZAM=../sh4zam-shine CROSS=sh-elf-
```

Link `build/libshine.a` followed by SH4ZAM and `-lm`, as in [Prism’s Makefile](examples/prism/Makefile).

For `build/ocram/libshine.a`, add `SHINE_OCRAM=1`. Map `.ocram` to SH-4 operand RAM in the linker script and enable operand RAM before drawing.

### Link with CMake

Use CMake 3.20 or later. Provide a `sh4zam` target or pass `-DSH4ZAM=/path/to/sh4zam-shine` when configuring your project. Building SH4ZAM from source with CMake also requires a C++ compiler.

For Dreamcast, set `PLATFORM_DREAMCAST=ON` and pass the SH-4 flags to both C and ASM in your toolchain.

This example assumes a `shine` subdirectory and an existing target named `game`.

```cmake
add_subdirectory(shine)
target_link_libraries(game PRIVATE shine::shine)
```

For geometry and skinning alone, link `shine::core`.

### Updating an existing project

**Recompile every caller against the new headers.** [`ShineWorldFrame`](include/shine/world.h) grew by eight bytes on SH-4. Relinking an old object can leave too little room for the frame.

[`ShineHwStats`](include/shine/dc_hw.h) now ends with `render_start_tcnt`. On SH-4 the struct grew from 116 to 120 bytes. The `develop` snapshot at `f7b50c6` placed the new field before `render_time`, so callers built against that layout can read the wrong counters.

Align [`ShineStreamChunk`](include/shine/stream.h) arrays to 32 bytes. Compared with `f7b50c6`, the stride changed from 72 to 96 bytes on 64-bit hosts and stayed 64 bytes on SH-4. [`ShineStreamPlane`](include/shine/stream.h) and [`ShinePointsCorner`](include/shine/points.h) need eight-byte alignment.

If you used `shine_points_light_vertices` in an earlier snapshot, supply one shade per point in [`ShineTickPoints.shades`](include/shine/tick.h) before calling `shine_tick_points`. The functions below produce intensities. For a type 0 header, supply packed ARGB instead.

- For float normals, call [`shine_diffuse`](include/shine/project.h) on each normal with the scaled model-space light direction in XYZ and ambient in W.
- For packed normals with ten bits per component, use [`shine_stream_light`](include/shine/stream.h).

Some SH4ZAM 0.11.0 headers lack `shz_xmtrx_load_add_4x4`. Make and CMake select separate load and add calls automatically. If you compile [tick.c](src/pvr/tick.c) directly with those headers, define `SHINE_SPLIT_MATRIX_LOAD`.

## Inside the Box

- **Stages** ([`stage.h`](include/shine/stage.h)) — static pre-lit levels with cell BVH frustum culling, distant LOD substitutes, and compact 8-byte corners.
- **Meshes & Models** ([`mesh.h`](include/shine/mesh.h), [`pvr.h`](include/shine/pvr.h)) — compiled `.shn` geometry (`ShineMesh`) with normal-cone culling and seam reuse, paired with materials into `ShineModel` for multi-material drawing and instancing.
- **Actors & Dynamic Meshes** ([`actor.h`](include/shine/actor.h), [`mesh.h`](include/shine/mesh.h)) — single-pass `XMTRX` skeletal skinning with rim highlights (`ShineActor`), plus mutable CPU-generated strips (`ShineDynamicMesh`). For joint-local geometry, [project lit points](include/shine/project.h) once per pose and [emit indexed corners](include/shine/pvr/lit.h) in strip order. Each eight-byte corner carries its own UVs so texture seams can share projected points.
- **Sprites & Shadows** ([`sprites.h`](include/shine/sprites.h), [`shadow.h`](include/shine/shadow.h)) — 64-byte hardware sprites, billboards, tile-culled modifier volumes, and [`shadow_field.h`](include/shine/shadow_field.h) point tests.
- **Ticks** ([`tick.h`](include/shine/tick.h)) — cull and light once per tick, then send the recorded draws for an intermediate and a final picture. For [stream meshes](include/shine/stream.h) and [indexed points](include/shine/points.h), keep the headers, corners, points, shades and borrowed runs unchanged through the last send.
- **Store Queues** ([`sq.h`](include/shine/pvr/sq.h), [`writer.h`](include/shine/writer.h)) — one unified 32-byte Store Queue writer driving direct Tile Accelerator streaming (`0x10000000`) and uncached P2 deferred lists.
- **Output** ([`shine.h`](include/shine.h), [`dc_hw.h`](include/shine/dc_hw.h)) — pass `shine_begin` a `ShineOutput` with callbacks for your driver. Shine’s bare-metal driver handles double buffering, channel 2 DMA and VRAM allocation.

## Thanks

- **[Falco Girgis](https://github.com/gyrovorbis)** — creator of [SH4ZAM](https://github.com/gyrovorbis/sh4zam), for the SH-4 math and memory stack Shine is built on and for his Store Queue and assembly feedback.
- **[KallistiOS](https://github.com/KallistiOS/KallistiOS)** — for decades of Dreamcast hardware documentation, toolchains, and community stewardship.

## License

[MIT](LICENSE) — free to use in commercial and open-source projects. Keep [`LICENSE`](LICENSE) and [`THIRD_PARTY_NOTICES`](THIRD_PARTY_NOTICES) with your distribution (our PVR driver includes [KallistiOS](https://github.com/KallistiOS/KallistiOS)-derived code).
