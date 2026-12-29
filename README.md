<div align="center">

<img src=".github/logo.png" alt="shine" width="270">

<h1>shine</h1>

<p><strong>Friendly, zero-allocation 3D rendering for the Sega Dreamcast</strong></p>

<p>
  <a href="#draw-a-frame">Draw a Frame</a> ·
  <a href="#compile-ahead-of-time">Compile Ahead of Time</a> ·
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

## Draw a Frame

Clone Shine and SH4ZAM side by side. [CI](.github/workflows/check.yml) tests the SH4ZAM revision below. No branch holds it, so fetch it by its hash.

```sh
git clone https://github.com/reshaped/shine.git
git clone https://github.com/gyrovorbis/sh4zam.git
git -C sh4zam fetch origin 2910be4516a813fdfee031415c23302f900c1acd
git -C sh4zam checkout --detach FETCH_HEAD
```

Source the `environ.sh` of a built [KallistiOS](https://github.com/KallistiOS/KallistiOS), then build [Prism](examples/prism/prism.c), a ring of lit crystals.

```sh
. /path/to/kos/environ.sh
cd shine
make -C examples/prism
```

This writes `examples/prism/build/prism.elf`. A frame of your own looks like this:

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

Shine submits opaque polygons as you draw them. `shine_end` submits the queued shadow volumes, cutouts and translucent geometry. After a successful `shine_begin`, always call `shine_end`. It returns `false` if a draw failed. Packets already submitted stay in the output.

A [`ShineOutput`](include/shine.h) holds a [`ShineWriter`](include/shine/writer.h) and the callbacks that open and close each list. The writer decides where packets go. It can send them to the Tile Accelerator through the SH-4’s [Store Queues](include/shine/pvr/sq.h), bypassing the data cache, or write them to RAM. Prism shares KallistiOS’s own Store Queue cursor:

```c
ShineWriter queue = shine_writer_sq(&pvr_dr_addr);
ShineOutput output = {&queue, open_list, close_list};
```

For packets of your own, `shine_draw_pass` calls your loop while a list is open. [`shine_writer_next_sq`](include/shine/writer.h) gives the loop a Store Queue to start with.

Without KallistiOS, Shine’s [bare-metal driver](include/shine/dc_hw.h) runs the display. Its header shows a first frame, and the callbacks that join it to `shine_begin`.

## Compile Ahead of Time

Rendering shares the Dreamcast’s 200 MHz SH-4 with game logic, physics and animation. It’s crowded in here. Let’s be respectful.

[`shine-bake`](tools/shine-bake) builds triangle strips, packs textures and bakes static lighting into the stage’s vertex colors. It needs Python 3.9 or later, with Pillow for textures and NumPy for `--vq`.

- **Geometry** uses triangle strips. A mesh block holds up to 128 vertices. A stage block shares up to 128 positions across strips, with color and UVs per corner. The compiler can also build normal cones, spatial cells and lower-detail geometry for distant views.
- **Textures** are twiddled, with optional mipmaps and vector quantization. Mipmaps need a square image. `--atlas atlas.json` snaps sprite UVs to the hardware’s 16-bit grid and writes them back to that file. A region whose `hardware_sprite` is false doesn’t fit the grid.
- **Stages** need a separate work buffer. Call [`shine_stage_size`](include/shine/stage.h) for its size and alignment. If you pick the cells yourself, `shine_stage_open_cells` needs a smaller buffer. `--index` lists the materials in the order that a stage takes their textures. `--fog` applies the PowerVR fog table to every surface. `--receive-shadows` marks opaque and blended surfaces to take shadows. Cutouts can’t. [`shine_draw_shadow`](include/shine/shadow.h) reaches only the opaque ones. For the blended ones, see `shine_hw_share_trans_mod`.

| Source | Output | Runtime |
| --- | --- | --- |
| `.obj`, or `.gltf` and `.glb` with `--stage` | `.shnw` stage | [`shine_stage_open`](include/shine/stage.h) |
| `.gltf`, `.glb` | `.shn` mesh | [`shine_mesh_open`](include/shine/mesh.h) |
| `.png` | `.sht` texture (+ `.shp` palette for `pal4` and `pal8`) | [`shine_texture_open`](include/shine/texture.h), which leaves the `.shp` to you |

```sh
tools/shine-bake examples/courtyard.obj -o build/courtyard.shnw --lod --report
tools/shine-bake hero.glb -o build/hero.shn --compact --report
tools/shine-bake sky.png -o build/sky.sht --format rgb565 --mipmaps --vq --report
```

Include [`assets.mk`](assets.mk) in a Makefile, or [`cmake/ShineAssets.cmake`](cmake/ShineAssets.cmake) in CMake, to bake the art that your targets depend on. `assets.mk` bakes stages from `.obj` files only.

## Build

Compile Shine, SH4ZAM and their callers with `-ml` and the float option of your KallistiOS: `-m4-single`, its default since 2.2.0, or `-m4-single-only`. The two pass floats in different registers, so a caller that passes floats [won’t link](include/shine/floats.h) if built with the wrong one. [Streams](include/shine/stream.h), indexed points and ticks link only under `-m4-single-only`. C callers also need a GNU mode such as `-std=gnu17`, because the headers contain assembly. Keep ABI options such as `-mdalign` and `-fshort-enums` consistent across objects.

### Link with Make

`make` builds `build/libshine.a` with `sh-elf-gcc` and the headers in `../sh4zam`. Set `CROSS` for another toolchain, `SH4ZAM` for another checkout or `out` for another output folder. The float option is KallistiOS’s `KOS_SH4_PRECISION`, or `-m4-single-only` where that isn’t set.

```sh
make CROSS=/path/to/bin/sh-elf- SH4ZAM=/path/to/sh4zam
```

If GCC cannot find the target’s `math.h` or `string.h`, add `-I/path/to/sdk/include` to `CPPFLAGS`.

Link the archive after your objects, as in [Prism’s Makefile](examples/prism/Makefile). Shine needs only SH4ZAM’s headers. Link its library too if your code calls SH4ZAM functions that aren’t inline.

For `build/ocram/libshine.a`, add `SHINE_OCRAM=1`. That build keeps its scratch vertices in the SH-4’s operand RAM. In the linker script, map `.ocram` to the 8 KiB at `0x7c001000` and mark it `NOLOAD`, as KallistiOS’s script does. Enable operand RAM before drawing.

### Link with CMake

Use CMake 3.20 or later. Provide a `sh4zam` target, keep a checkout beside Shine or pass `-DSH4ZAM=/path/to/sh4zam` when configuring your project. Building SH4ZAM from source with CMake also requires a C++ compiler.

For Dreamcast, set `PLATFORM_DREAMCAST=ON` and pass the SH-4 flags to both C and ASM in your toolchain.

This example assumes a `shine` subdirectory and an existing target named `game`.

```cmake
add_subdirectory(shine)
target_link_libraries(game PRIVATE shine::shine)
```

For geometry and skinning alone, link `shine::core`.

### Run the host tests

Use a compiler with GNU C17 extensions and Python 3.9 or later. Without Pillow the tests skip the PNG round trips. Without NumPy they skip the vector-quantized texture round trip.

```sh
make check
```

Run `make clean` before changing compiler flags or switching SH4ZAM checkouts. This removes `build/`, including any assets you baked there. Prism keeps its own, which `make -C examples/prism clean` removes.

### Updating an existing project

Code written for [`ab9d978`](https://github.com/reshaped/shine/commit/ab9d978) needs these changes.

| Before | Now |
| --- | --- |
| `ShineOutput output = {&cursor, open, close};` | `ShineWriter queue = shine_writer_sq(&cursor);`<br>`ShineOutput output = {&queue, open, close};` |
| `shine_frame_begin`, `shine_frame_begin_writer` | `shine_begin` |
| `shine_frame_end`, `shine_frame_stats`, `shine_frame_draw_*` | `shine_end`, `shine_stats`, `shine_draw_*`, with no frame argument |
| `shine.hpp`, `shine::Frame` | `shine.h`, with a `shine_end` for every successful `shine_begin` |
| `ShineRenderer`, `SHINE_MAX_DRAWS` | One queue, whose limits are in [`shine.h`](include/shine.h) |
| `shine_frame_pvr` | The writer you gave the frame, or a `ShinePvr` of your own |
| `shine_pvr_begin(&pvr, view, &cursor)`, `shine_pvr_begin_writer` | `shine_pvr_begin(&pvr, view, &queue)` |
| `shine_volume(..., vertices, transform, ...)` | `shine_volume(..., vertices, sizeof *vertices, transform, ...)` |
| `shine_shadow_visible`, `shine_shadow_terminal_face` | Delete the calls. `shine_draw_shadow` does both. |
| `SHINE_PVR_TARGET_W`, `SHINE_PVR_TARGET_H` | `width` and `height` of the `ShineView` |
| `shine_clip_triangle` | `shine_clip_workspace_triangle` |
| `shine_image_size` | `shine_image_format_size` |
| `shine_writer_kos` | `shine_writer_sq` |
| `shine/seams.h`, `shine_model_reuse` | Delete the calls. Each block projects its own vertices. |

Before version 14, GCC only warns if you pass a cursor where Shine wants a writer.

Shine no longer used any other name that is missing. If your code needs one, copy it from `ab9d978`.

**Then recompile every caller, even where its source stays the same.** The linker can’t tell an old object from a new one. `ShineModel`, `ShineOutput`, `ShinePipeline`, `ShinePvr`, `ShinePvrTiles`, `ShineSqStream` and `ShineStageSize` have changed.

The bare-metal driver now keeps the background and blanking through a mode change. Call `shine_hw_blank_display(false)` to show the picture again.

If your KallistiOS uses `-m4-single`, `make` now builds Shine with it too. Drop `-m4-single-only` from your own flags. To draw streams, build KallistiOS with `-m4-single-only` instead. Then run `make clean` before `make`.

Baked assets still open. Bake stages again to draw them in fewer instructions. Their opaque colors then keep all 24 bits, where some were cut to RGB565, so pictures can change slightly.

[`assets.mk`](assets.mk) now keeps depfiles in `$(SHINE_OUTPUT).d`, beside the output folder. Have git ignore that folder, and delete the old `.shn.d` files. The first `make` bakes every asset again. Later, a change to an asset’s options also bakes it again.

## Inside the Box

- **Views** ([`view.h`](include/shine/view.h)) — a camera, its lens and up to four lights.
- **Materials** ([`material.h`](include/shine/material.h)) — a texture, a blend mode, and flags such as fog and shadows.
- **Stages** ([`stage.h`](include/shine/stage.h)) — static pre-lit levels, culled by cell. `--lod` bakes coarser cells for the distance.
- **Meshes** ([`mesh.h`](include/shine/mesh.h)) — compiled `.shn` geometry, and strips whose vertices you change yourself.
- **Models** ([`pvr.h`](include/shine/pvr.h)) — a mesh with its materials, for one draw or many instances.
- **Actors** ([`actor.h`](include/shine/actor.h)) — meshes that are skinned, lit and projected in one pass. The baker doesn’t read skins, so supply the vertices, weights and poses yourself.
- **Skins** ([`skin.h`](include/shine/skin.h)) — vertices or bare points, posed once for every view.
- **Sprites** ([`sprites.h`](include/shine/sprites.h)) — hardware sprites and camera-facing particles.
- **Shadows** ([`shadow.h`](include/shine/shadow.h)) — modifier volumes that darken opaque surfaces.
- **Shadow casters** ([`volume.h`](include/shine/volume.h)) — modifier volumes extruded from a closed mesh.
- **Shadow fields** ([`shadow_field.h`](include/shine/shadow_field.h)) — a test for points inside baked shadows.
- **Streams** ([`stream.h`](include/shine/stream.h)) — strips baked in the order the Tile Accelerator takes them.
- **Indexed points** ([`points.h`](include/shine/points.h)) — strips that share projected points across texture seams and joints.
- **Ticks** ([`tick.h`](include/shine/tick.h)) — streams and points culled and lit 30 times a second, and shown 60 times.
- **Projection** ([`project.h`](include/shine/project.h)) — loops that light and project points for a renderer of your own.
- **Packets** ([`pvr/`](include/shine/pvr)) — Store Queue writers, headers, sprites, cel and gloss shading, silhouettes and occluders.
- **Driver** ([`dc_hw.h`](include/shine/dc_hw.h)) — double buffering, channel 2 DMA and VRAM allocation on bare metal.

## Thanks

- **[Falco Girgis](https://github.com/gyrovorbis)** — creator of [SH4ZAM](https://github.com/gyrovorbis/sh4zam), for the SH-4 math and memory stack Shine is built on and for his Store Queue and assembly feedback.
- **[KallistiOS](https://github.com/KallistiOS/KallistiOS)** — for decades of Dreamcast hardware documentation, toolchains, and community stewardship.

## License

[MIT](LICENSE) — free to use in commercial and open-source projects. Keep [`LICENSE`](LICENSE) and [`THIRD_PARTY_NOTICES`](THIRD_PARTY_NOTICES) with your distribution (our PVR driver includes [KallistiOS](https://github.com/KallistiOS/KallistiOS)-derived code).
