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
| `me3_me2_import.cpp`, `me3_me2_save.cpp` | the ME2 character import ([me2-import.md](me2-import.md)) |
| `me3_button_icons.cpp`, `me3_start_prompt.cpp`, `me3_gameover_layout.cpp` | Switch button glyphs and prompts |
| `me3_language.cpp`, `me3_postprocess.cpp`, `me3_gyro_menu.cpp`, `me3_ini_override.cpp` | language choice, post-effect and gyro option rows, the game's ini settings |
| `me3_offline_menu.cpp`, `me3_network_offline.cpp`, `me3_network_indicator.cpp`, `me3_connection_timeout.cpp`, `me3_stubs.cpp` | offline play: online menus hidden, network waits shortened |
| `me3_gaw_monitor.cpp`, `me3_reaper_save_observer.cpp` | Galaxy at War terminal and the main menu's Reaper map, offline |
| `me3_lzx.cpp` | XMem LZX decompression of the game's packages |
| `app/me2_src/` | code shared with ME2: start-up, `BuiltInConfig()` (both games' defaults), culling, natives, menus |

## 5. Folders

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
