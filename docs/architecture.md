# 🧭 How Palaven works

```text
 default.xex + TU6 .xexp ──▶ ReXGlue code generator ──▶ app/generated (C++ of every guest function)
                                                              │
           app/me3_src (ME3 hooks) ───────────────────────────┤
           app/me2_src (shared game code from Lazarus) ───────┤
           app/src/renut_engine (renderer) ───────────────────┤──▶ devkitA64 + LTO + PGO ──▶ me3.nro
           sdk/ (Xbox 360 kernel, XAM, audio, input, FS) ─────┘      (or clang ──▶ sa2.exe on PC)
                                                                     at run time
 game shaders ──▶ XenosRecomp ──▶ SPIR-V ──▶ GLSL / DKSH ──────────▶ deko3d (Switch) / Vulkan (PC)
```

Palaven is the Mass Effect 3 build of the [Lazarus](https://github.com/VibePorter/Lazarus) (ME2) tree: the same
sources build either game, chosen at configure time (`PORT_GAME=me3`, `PORT_ME3` in C++; the default here).

## 1. The CPU side: static recompilation

The game is a PowerPC (Xenon) program. The [ReXGlue](https://github.com/rexglue/rexglue-sdk) code generator turns
every function of `default.xex` (with TU6 applied) into a C++ function `sub_<address>(ctx, base)`: guest registers
in `ctx`, guest memory at `base` (big-endian, byte-swapped on access). `app/overrides.toml` tells it where its own
analysis is unsure; `app/perf_overrides.toml` holds the optimised flavour's options, and `tools/post_codegen.py`
rewrites the result further.

Each generated function is a **weak** symbol. Defining `REX_HOOK_RAW(sub_X)` anywhere replaces it at link time and
`__imp__sub_X` still calls the original: that is how every hook and native in the port works. All addresses are TU6
(v0.0.6.14, image base `0x82000000`).

> The "sa2" and "me2" in many names are inherited from the ports this tree descends from (sa2-nx, mgr-nx-deko,
> Lazarus); they were kept so the scripts keep working.

## 2. The runtime: `sdk/`

ReXGlue's runtime with Xenia's Xbox 360 kernel emulation (`xboxkrnl`, `xam`), a virtual file system (game folder or
its asset pack, `UPDATE:`, DLC content, overlays), XMA audio decoding (FFmpeg), input, threads, and the **Horizon
layer** for the Switch (guest memory views, exceptions, cores and priorities, libnx input, audio output). Changes
against upstream are in `patches/`.

## 3. The GPU side: Renut

The Xbox 360 GPU is never emulated. **Renut** (`app/src/renut_engine`) hooks 35 functions of the game's own XDK
Direct3D (create device, draws, shader binds, resolves, swap, fences), matched against another XDK 2.0 title, keeps
the D3D state from the device the game fills in, and replays each frame through
[plume](https://github.com/renderbag/plume) on **deko3d** (Switch) or **Vulkan** (PC):

- `gpu/d3d/`: the hooks and the device layout (ME3's differs from the reference XDK by region);
- `gpu/render/`: draws, surfaces, textures, resolves, the EDRAM aliases UE3 relies on;
- `gpu/backend/`: frame recording on a worker thread, uploads, presentation;
- `banjo_renut_deko3d.cpp`: shader packages and DKSH variants.

Shaders are converted ahead of time (Xenos microcode → HLSL → SPIR-V → GLSL → DKSH), because compiling them on the
console would stall the game.

## 4. Game-specific work

| Where | |
| :--- | :--- |
| `app/me3_src/me3_hooks.cpp` | the D3D hook table for ME3 |
| `me3_occlusion_queries.cpp`, `me3_occlusion_raster.cpp` | real answers for UE3's occlusion queries; the CPU rasterizer for Umbra's tests |
| `me3_perf_hooks.cpp`, `me3_state_census.cpp` | render-thread hooks ported from ME2, state census |
| `me3_prepass_batch.cpp`, `me3_base_batch.cpp`, `me3_static_replay.cpp` | static meshes that share their draw state drawn in groups: depth prepass and main colour pass (section 5) |
| `me3_native_setters.cpp`, `me3_native_mesh_params.cpp`, `me3_native_material.cpp`, `me3_native_umbra_tests.cpp` | native versions of hot render-thread functions: draw state, mesh and material parameters, Umbra's test boxes |
| `me3_own_visibility.cpp` | the port's own search for visible objects, instead of Umbra's; it also draws what is behind an opening door early |
| `me3_static_prepass.cpp`, `me3_static_base.cpp`, `me3_static_light.cpp`, `me3_static_engine.h` | the static world drawn by native code: depth, main colour, sunlight |
| `me3_static_helper.cpp`, `me3_static_helper_lists.cpp` | the same lists made ahead on another core |
| `me3_object_table.cpp` | native per-object preparation |
| `me3_particles.cpp`, `me3_particles_parallel.cpp`, `me3_particle_verts.cpp` | particles: live ones only, two cores, native sprite vertices |
| `me3_texture_update.cpp` | the texture streaming update without its wait |
| `me3_pose_native.cpp`, `me3_pose_buffers.cpp` | animations decoded by native code; animation jobs that keep their memory |
| `me3_actor_updates.cpp`, `me3_actor_ticks.cpp` | the loops over actors with fewer cache misses and calls |
| `me3_gc_mark.cpp`, `me3_gc_delete.cpp`, `me3_gc_unhash.cpp`, `me3_gc_delay.cpp`, `me3_level_unload.cpp` | garbage collection (marking, deleting, merging requests) and the removal of streamed levels |
| `me3_loading.cpp` | indexes for the name searches at the start, the texture wait of a load |
| `me3_anim_rate.cpp`, `me3_script.cpp` | animation at half rate for unseen characters; a native interpreter for UnrealScript |
| `me3_sound.cpp` | hot loops of the Wwise sound engine in native code |
| `me3_light_lists.cpp` | per object, walks only the lights that can affect it |
| `me3_gfx_switches.cpp` | switches for the game's own graphics features (its anti-aliasing, ambient occlusion, light shafts, ...) |
| `me3_hitches.cpp`, `me3_tick_census.cpp`, `me3_static_links.cpp`, `me3_static_ahead.cpp`, `me3_draw_census.cpp`, `me3_light_shadow_batch.cpp`, `me3_shader_origin.cpp` | counters and traces for development |
| `me3_me2_import.cpp`, `me3_me2_save.cpp` | the ME2 character import ([me2-import.md](me2-import.md)) |
| `me3_button_icons.cpp`, `me3_start_prompt.cpp`, `me3_gameover_layout.cpp` | Switch button glyphs and prompts; `me3_interrupt_colour.h` recolours the Paragon interrupt prompt |
| `me3_language.cpp`, `me3_postprocess.cpp`, `me3_gyro_menu.cpp`, `me3_ini_override.cpp` | language choice, post-effect and gyro option rows, the game's ini settings |
| `me3_offline_menu.cpp`, `me3_network_offline.cpp`, `me3_network_indicator.cpp`, `me3_connection_timeout.cpp`, `me3_stubs.cpp` | offline play: online menus hidden, network waits shortened |
| `me3_gaw_monitor.cpp`, `me3_reaper_save_observer.cpp` | Galaxy at War terminal and the main menu's Reaper map, offline |
| `me3_lzx.cpp`, `me3_lzx_fast.h` | XMem LZX decompression of the game's packages, with our own decoder |
| `app/me2_src/` | code shared with ME2: start-up, `BuiltInConfig()` (both games' defaults), culling, natives, menus |

## 5. Less work for the game's own threads

UE3's render thread draws each static mesh by itself: it sets the shaders, the material, the light map and the
transform, then draws. That thread, not the GPU, limited the frame rate in busy scenes. These ideas reduce its work:

- **Skip what is hidden.** The game's Umbra library draws test boxes and asks the GPU whether any pixel was visible.
  The GPU's answer comes a frame or more too late, so the port used to answer "visible" every time.
  `me3_umbra_latent` and `me3_umbra_shapes` use the answers of earlier frames instead: an object is hidden only after
  repeated fresh "nothing visible" answers, and camera cuts clear the table.
- **Group what is alike.** Neighbours in a static mesh list often differ only in transform and light map. The first
  mesh of a group goes through the game's code; the rest are attached to it with only their own data. Meshes that do
  not fit stay with the game's code. The colour pass has three lists: `sub_829D5448` (light per vertex),
  `sub_829D4ED8` and `sub_829D5278` (light map textures).
- **Do the same work natively.** Small functions called for every draw are rewritten in C++, and the static world's
  passes are drawn by native code as a whole.
- **Use another core.** The static lists are made ahead on a second core while the render thread goes on.
- **Never wait for the GPU.** Occlusion answers that are late are replaced by the object's last known one.

In fights the game thread is the limit instead: scripts, animation, particles, and the sound engine it shares cores with.

Two files of native code are made from your own copy of the game during codegen, not part of this repository:
`me3_particle_tick.inc` and `me3_sound_scalar.inc` in `app/generated/default` (`tools/me3/split_particle_tick.py`,
`tools/me3/sound_scalar.py`, both run by `tools/post_codegen.py`).

Each part has its own switch. Most groupings and native functions also have a check mode that compares their result
with the game's own code ([measuring.md](measuring.md)).

## 6. Folders

| Folder | |
| :--- | :--- |
| `app/` | the application: CMake, game hooks, renderer, codegen configuration |
| `sdk/` | the ReXGlue SDK fork (BSD-3-Clause) |
| `shaders/` | XenosRecomp fork and shader library tools |
| `tools/` | codegen, post-codegen passes, shader conversion, analysis; `me3/` = ME3 RE and porting, `nx/` = Switch build, `win/` = Windows, `deko/` = shader collection |
| `config/` | example settings |
| `forwarder/` | the NSP forwarder's packer |
| `patches/` | third-party changes as diffs against their upstream |
| `docs/` | these guides |
