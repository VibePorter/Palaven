<div align="center">

<img src="extras/palaven_banner.png" alt="Palaven" width="760">

### BioWare's *Mass Effect 3* (Xbox 360, Title Update 6), statically recompiled for the Nintendo Switch and PC

[![Platform](https://img.shields.io/badge/Switch-homebrew-e60012?style=for-the-badge&logo=nintendoswitch&logoColor=white)](docs/install.md)
[![Renderer](https://img.shields.io/badge/renderer-deko3d%20%2B%20Vulkan-f07820?style=for-the-badge)](docs/architecture.md)
[![Game](https://img.shields.io/badge/game-TU6%20(0.0.6.14)-5cc2f2?style=for-the-badge)](#-what-it-is)
[![Status](https://img.shields.io/badge/status-work%20in%20progress-ffb040?style=for-the-badge)](#-status)
[![License](https://img.shields.io/badge/License-GPL--3.0-555?style=for-the-badge)](LICENSE)

</div>

---

> [!IMPORTANT]
> **No game files are included, and none may ever be added.** Palaven is made from **your own** Xbox 360 copy of
> *Mass Effect 3* (title 4541095D) and its Title Update 6. The code generated from the game, the converted shaders and
> the finished NRO / executable are all built on your computer from your files.

## 🧬 What it is

Palaven is the *Mass Effect 3* sibling of [Lazarus](https://github.com/VibePorter/Lazarus) (Mass Effect 2):

- **Static recompilation.** The game's PowerPC program (`default.xex` + TU6) is translated to C++ by the
  [ReXGlue](https://github.com/rexglue/rexglue-sdk) code generator and compiled for the Switch's ARM CPU (or for x64 PC).
  No emulator runs at play time: the Xbox 360 kernel, file system, audio (XMA) and input come from the SDK's runtime.
- **A Direct3D-level renderer.** *Renut* hooks the game's own Direct3D calls (35 hooks, matched against another XDK 2.0
  title) and replays them through [plume](https://github.com/renderbag/plume): deko3d on the Switch, Vulkan on PC.
  Shaders are converted ahead of time (Xenos microcode → SPIR-V → GLSL → DKSH).
- **ME3-specific work:** TU6 addresses throughout (TU6 is a full relink), Umbra occlusion answers (GPU queries and a
  guarded CPU rasteriser), a perf-hook set ported from ME2, DLC mounted in place, ME2 character import, Switch button
  glyphs and gyro aiming.

The game is ME3 at **TU6 (v0.0.6.14)**, XDK 2.0.20764, image base `0x82000000`. Packages use XMem LZX compression.

## 🚧 Status

> [!WARNING]
> Work in progress. There is no download and no supported install path yet: you build it yourself.
> The PC build is the logic-check target; Switch builds exist (B61-B64 at the time of writing) and run on hardware and
> in Ryujinx, with performance still being measured. Expect rough edges.

## 🛠️ Building from source

You need your own game dump (disc/GoD content, the TU6 package and any DLC). Nothing derived from it is committed
(see [`.gitignore`](.gitignore) and [CONTRIBUTING.md](CONTRIBUTING.md)).

| Step | Where |
| :--- | :--- |
| Environment, codegen (`tools\codegen.ps1 -Flavor optimised`) | [docs/building.md](docs/building.md) |
| PC build (`PORT_GAME=me3`, Vulkan via plume) | `cmake --preset win-pc` in `app/`, target `sa2` |
| Switch build (WSL, devkitPro, deko3d NRO) | `tools/nx/build_switch.sh sync build` |
| Third-party sources | `tools/fetch_thirdparty.py`, then the diffs in [`patches/`](patches/README.md) |

The Switch deliverable is one folder, `switch/me3-nx/`: `me3.nro`, `me3.toml`, `deko3d_glsl.bin`,
`deko3d_shaders.bin` and its `.idx`.

## 📂 Layout

| Path | Contents |
| :--- | :--- |
| `app/me3_src/` | ME3-only game hooks (D3D, occlusion queries, raster, perf hooks, stubs) |
| `app/me2_src/` | shared app code inherited from ME2 (`me2_main.cpp` holds the built-in config defaults for both games) |
| `app/overrides.toml`, `perf_overrides.toml` | ME3 codegen inputs |
| `sdk/` | ReXGlue SDK: recompiler, runtime, kernel (BSD-3-Clause) |
| `tools/`, `tools/me3/` | build, RE and porting scripts |
| `shaders/`, `config/`, `forwarder/`, `patches/` | shader code, profiles, HOME-menu forwarder, upstream patches |

## 📚 Documentation

- [Installing](docs/install.md): the SD card, TU6, DLC, Ryujinx
- [Configuration](docs/configuration.md): `me3.toml`
- [ME2 import](docs/me2-import.md): bringing your ME2 Shepard
- [Known issues](docs/known-issues.md)
- [Building](docs/building.md), [architecture](docs/architecture.md), [debugging](docs/debugging.md),
  [measuring](docs/measuring.md), [PGO](docs/pgo.md), [forwarder](docs/forwarder.md)

## 🙏 Credits

Palaven stands on [Lazarus](https://github.com/VibePorter/Lazarus), [mgr-nx-deko](https://github.com/tuancapoo/mgr-nx-deko)
(tuancapoo), the [ReXGlue SDK](https://github.com/rexglue/rexglue-sdk), [plume](https://github.com/renderbag/plume),
XenosRecomp and the other projects in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) and
[UPSTREAM_SA2_NOTICES.md](UPSTREAM_SA2_NOTICES.md).

*Mass Effect* is a trademark of Electronic Arts / BioWare. This project is unaffiliated and ships no game content.
Licensed GPL-3.0; `sdk/` is BSD-3-Clause, `shaders/` MIT.
