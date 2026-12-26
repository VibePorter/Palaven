<div align="center">

<img src="extras/palaven_banner.png" alt="Palaven" width="760">

### BioWare's *Mass Effect 3* (Xbox 360, Title Update 6), statically recompiled for the Nintendo Switch and PC

[![Platform](https://img.shields.io/badge/Switch-homebrew-e60012?style=for-the-badge&logo=nintendoswitch&logoColor=white)](docs/install.md)
[![Renderer](https://img.shields.io/badge/renderer-deko3d%20%2B%20Vulkan-f07820?style=for-the-badge)](docs/architecture.md)
[![Game](https://img.shields.io/badge/game-TU6%20(0.0.6.14)-5cc2f2?style=for-the-badge)](#-what-it-is)
[![Status](https://img.shields.io/badge/status-work%20in%20progress-ffb040?style=for-the-badge)](#-status)
[![License](https://img.shields.io/badge/License-GPL--3.0-555?style=for-the-badge)](LICENSE)

**[What it is](#-what-it-is)** · **[Status](#-status)** · **[Highlights](#-highlights)** · **[What we fixed](#-what-we-fixed)** ·
**[Editions](#-supported-editions)** · **[Install](#-install)** · **[Build](#%EF%B8%8F-building-from-source)** ·
**[Controls](#-controls)** · **[FAQ](#-faq)** · **[Troubleshooting](#-troubleshooting)** · **[Next](#-what-is-next)** ·
**[Story](#-how-it-came-together)** · **[Docs](#-documentation)** · **[Credits](#-credits)**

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
  The ~70,900 shaders of the game, its update and DLC are converted ahead of time (Xenos microcode → SPIR-V → GLSL →
  DKSH).
- **ME3-specific work:** TU6 addresses throughout (TU6 is a full relink), a visibility search and a static mesh renderer
  of its own, particles updated on two cores, native versions of hot game code (render thread, scripts, the Wwise sound
  engine), DLC mounted in place, ME2 character import, Switch button glyphs and gyro aiming.

The game is ME3 at **TU6 (v0.0.6.14)**, XDK 2.0.20764, image base `0x82000000`. Packages use XMem LZX compression.

## 🚧 Status

> [!WARNING]
> Work in progress. There is no download and no supported install path yet: you build it yourself.
> The PC build is the logic-check target; Switch builds run on hardware and in Ryujinx. Expect rough edges.

**Speed is much better than a week ago.** The game targets 30 fps. A demanding test spot in the Earth prologue, a big fight
and the Menae mission now run above that most of the time; single long frames (stutters) are what is left. Measured in December 2026 on a handheld console (CPU 1020,
GPU 460.8, memory 1600 MHz, 4 cores) with the 3D scene at **640x360**, upscaled to 720p, and motion
blur off; a higher scene resolution needs more GPU time:

| Build | Standing still in the Earth prologue | What was added |
| :--- | :--- | :--- |
| B81 with its new parts off | 20.5 fps | |
| B83 | ~25.8 | hidden objects skipped (Umbra), static meshes drawn in groups, native setters |
| B85 | 32.1 | our own visibility search instead of Umbra, our own renderer for static meshes, particles on two cores |
| B87 | 38.0 (slightly lighter view; 26.2 with the new parts off) | the game no longer waits for the GPU's occlusion answers |
| B91 | 41.5-44.5 | faster translated code, a lighter draw thread, fewer wake-ups between threads |

| Build | In a big fight | What was added |
| :--- | :--- | :--- |
| B88 with its new parts off | 27.7 fps | |
| B88 | 31.3 (a quarter of the measured stretches still under 30) | cheaper scripts, animation and particle checks |
| B90 | 37.1 (no 10-second stretch under 30) | animations decoded by native code, fewer cache misses, a second particle helper, decoded sounds kept |

The Menae mission (Palaven's moon), about eight minutes played freely on B93: 41.9 fps on average, 31.4 in the slowest ten seconds,
with the 3D scene at 360p. At 480p, on B94, it was 36.1 and 26.4.
These are separate sessions played by hand, so small differences between builds mean nothing.

**Stutters:** in those eight minutes ten frames took longer than 80 ms. Four of them were interface screens being built for the
first time, one a change of area. Collecting unused objects ("garbage collection") still takes about 30 ms each time; its marking
step went from 31 to 17 ms in B93, and removing a streamed level from about 18 ms (one measurement) to 3. B94 waits up to 20 seconds
with collections nothing depends on: on Menae they went from 4.3 to 3.0 a minute.

**Loading:** the start is several seconds shorter since B90 (failed file searches took 5.4 s, now 0.03; name searches about 3 s,
now 0.24).

These parts are **off by default** until they are proven. To get the speeds above, paste
[this block of settings](docs/configuration.md#all-of-it-to-paste) into `me3.toml`. What else does not work yet is in [Known issues](docs/known-issues.md).

## ⚡ Highlights

<div align="center">

| | Feature | What it does |
| :---: | :--- | :--- |
| 🎨 | **Native deko3d renderer** | The game's Direct3D calls drawn by deko3d: no GPU emulation, no Vulkan driver in the NRO |
| 👁️ | **Own visibility search** | Objects behind walls are skipped by the port's own search instead of the game's Umbra library (experimental, off by default) |
| 🧱 | **Own static mesh renderer** | Depth, main colour and sunlight passes of the static world drawn by native code, prepared on a second core (experimental, off by default) |
| 🔥 | **Hot natives + PGO** | C++ versions of hot game code (render thread, scripts, particles, sound), profile-guided builds |
| 🧵 | **More cores used** | Static mesh lists and particles prepared beside the game's own threads (experimental, off by default) |
| 🌊 | **Fewer hitches** | New textures uploaded over several frames, compiled shaders kept in RAM, pipelines built ahead, shorter garbage collections (the last one off by default) |
| 💿 | **Faster loading** | Our own LZX decoder, bigger reads fetched ahead, indexed file and name searches |
| 🔊 | **Louder sound** | 6 dB more, with the loudest peaks rounded off (`audio_output_gain`) |
| 🎮 | **Switch button glyphs** | Xbox button icons and prompts replaced, including the conversation interrupts (LT/RT → ZL/ZR) |
| 🎯 | **Gyro aiming** | Hold ZL and aim with motion; option rows in *Options → Controller* |
| 📳 | **Rumble** | The game's vibration on the Switch controllers, sent by its own thread |
| 🧬 | **ME2 character import** | Put ME2 saves (PC or Xbox 360) in a folder and use the game's own *Import ME2 Character* |
| 🖥️ | **Graphics options in the game** | Frame cap, resolution, motion blur and depth of field in *Options → Graphics* |
| 📴 | **Made for offline play** | Online menu entries hidden, the wait for EA's servers cut short; the main menu's monitors show your own campaign |
| 💾 | **Switch user saves** | With the NSP forwarder the game saves into the chosen Switch user's save data |
| 📦 | **DLC and Title Update 6** | DLC packages and the update's files are mounted |
| 🌍 | **Text languages** | `me3_language`: English, German, French, Spanish, Italian, Japanese, Polish, Russian (what your discs contain) |

</div>

Some of these are switched on in `me3.toml`: [a starting file](docs/configuration.md#a-starting-me3toml).

## 🔧 What we fixed

Problems found in logs, RenderDoc captures and reports from play.

<div align="center">

| | Problem | Cause | Fix |
| :---: | :--- | :--- | :--- |
| 🌑 | Black background behind the title screen | A CPU shortcut (denormals flushed to zero) also zeroed small integers copied through float registers, so Umbra hid the scene | exact copies: the scene is back |
| 👁️ | Everything in view drawn, also behind walls | Umbra's queries were always answered "visible", because the GPU's answer comes too late | answers from earlier frames: **2.8 + 3.8 ms** a frame at the Earth spot (experimental) |
| 🌫️ | White haze while the camera turns | The motion-blur copies were made 32 times too bright | scale rule of another game switched off for ME3 |
| 🎞️ | Motion blur stayed after turning it off | The combined post-effect shader has its own blur scale | that scale is zeroed too |
| 👀 | Eyes visible through closed eyelids (PC) | Colour draws leaned too far towards the camera in depth | a much smaller lean |
| 🎬 | 3-second freezes at relay and other movies | Movie frames were held back as empty frames | they are shown |
| 📦 | Shaders missing from DLC and update files | Xbox LZX has no padding byte after odd uncompressed blocks; the standard decoder expects one | the shader scanner reads all of them |
| 🧬 | Imported Shepard's name shown as squares | ME3 reads the imported first name with its bytes swapped | corrected during the import |
| 🪨 | Flickering rocks in London (PC) | Meshes with one colour for all their vertices lost it | the colour is kept |
| ⬛ | Black screen at start, now and then | The console refused a memory mapping and the renderer retried for ever | the block is mapped in pieces (not seen again since, so not proven) |
| 🪐 | Black planets on the galaxy map (seen fixed on the PC) | Our own filter for small lights also dropped the light of small moving objects | the filter is for static meshes only |
| 🌿 | Black squares on the bushes in Shepard's dream | The shader translator skipped `getGradients` | translated, and so are stored gradients |
| 📚 | 630 shaders missing from the conversion | Eleven packages have a byte-swapped header and were taken for uncompressed files | the scanner reads them |
| 💾 | The picture stood still while the game saved its settings | One file and one commit per setting, on the game's own thread | written by a thread of its own (`profile_settings_async`) |
| 🧭 | Hidden menu entries and the 480p title scene lost with the native script interpreter | It ran some calls past the menu hooks | those calls go through the hooks |
| 💬 | Paragon interrupt prompt hard to see | The conversation wheel tints it to one flat colour | bright letters on a blue glow |

</div>

## ✅ Supported editions

Palaven is built for the **Xbox 360** release (title ID `4541095D`) with **Title Update 6**. The NRO must be built from
the same `default.xex` + `default.xexp` you play with.

<div align="center">

| Edition | Base `default.xex` | With TU6 | Status |
| :--- | :---: | :---: | :--- |
| The maintainer's two-disc dump (English voices; text in eight languages) | 0.0.0.14 | 0.0.6.14 | ✅ runs on console, in Ryujinx and on PC |
| Other regional discs | | | ❔ not tested |
| Without Title Update 6 | 0.0.0.x | | ❌ not supported (TU6 moved every address) |

</div>

`me3.log` names the version at start: `XEX patch applied successfully: base version: 0.0.0.14, new version: 0.0.6.14`.

## 📦 Install

The full guide, with the game files, DLC and Ryujinx, is **[docs/install.md](docs/install.md)**. In short:

1. **Build the NRO and its shader files from your game** ([building](#%EF%B8%8F-building-from-source)). There are no
   prebuilt downloads.
2. Copy the game (both discs merged, plus TU6) and the build to `sdmc:/switch/me3-nx/`.
3. Write a `me3.toml` ([a starting file](docs/configuration.md#a-starting-me3toml)).
4. Start `me3.nro` **with full memory** (hold **R** while starting a game), or install the
   [NSP forwarder](docs/forwarder.md), which also unlocks the 4th CPU core and Switch user saves.

```text
sdmc:/switch/me3-nx/
  ├── me3.nro                        ← tools/nx/build_switch.sh
  ├── me3.toml                       ← your settings
  ├── deko3d_glsl.bin                ← the game's shaders (from your game)
  ├── deko3d_shaders.bin (+ .idx)    ← precompiled shader variants (from your game)
  ├── deko3d_shaders.pack            ← (optional) the same variants, kept in RAM: fewer stalls
  ├── pipeline_seed.bin              ← (optional) pipelines to build ahead
  ├── game_overlay/                  ← (optional) files laid over the game's (`game_overlay_root`)
  ├── game_root/                     ← your game: both discs merged, TU6's default.xexp
  ├── update/                        ← the rest of TU6
  ├── dlc/                           ← your DLC packages
  └── ME2/                           ← (optional) ME2 saves to import
```

## 🛠️ Building from source

You need your own game dump (disc/GoD content, the TU6 package and any DLC). Nothing derived from it is committed
(see [`.gitignore`](.gitignore) and [CONTRIBUTING.md](CONTRIBUTING.md)).

| Step | Where |
| :--- | :--- |
| Environment, codegen (`tools\codegen.ps1 -Flavor optimised`) | [docs/building.md](docs/building.md) |
| PC build (`PORT_GAME=me3`, Vulkan via plume) | `cmake --preset win-pc` in `app/`, target `sa2` |
| Switch build (WSL, devkitPro, deko3d NRO) | `tools/nx/build_switch.sh sync build` |
| Third-party sources | `tools/fetch_thirdparty.py`, then the diffs in [`patches/`](patches/README.md) |

The outline (the step-by-step guide is **[docs/building.md](docs/building.md)**):

```sh
# 0. Source and the third-party libraries the repository does not carry
git clone https://github.com/VibePorter/Palaven.git && cd Palaven
python tools/fetch_thirdparty.py          # SDK libraries (ReXGlue and its submodules)
python tools/fetch_app_thirdparty.py      # plume / XenosRecomp submodules

# 1. Windows: your game into assets/game_root (+ TU6's default.xexp), the code generator, the C++ of the game
powershell -File tools\codegen.ps1 -Flavor optimised

# 2. Windows: the game's shaders (Xenos -> SPIR-V -> GLSL / DKSH)
powershell -File tools\win\me3_switch_shaders.ps1

# 3. WSL: the Switch NRO (devkitA64), with the exports step 2 printed
sudo bash tools/nx/setup_wsl.sh
SHADER_CACHE_CPP=... GLSL_DIR=... DKSH_DIR=... bash tools/nx/build_switch.sh sync build
```

The Switch deliverable is one folder, `switch/me3-nx/`: `me3.nro`, `me3.toml`, `deko3d_glsl.bin`,
`deko3d_shaders.bin` and its `.idx`, plus the optional `deko3d_shaders.pack` and `pipeline_seed.bin`.

## 📂 Layout

| Path | Contents |
| :--- | :--- |
| `app/me3_src/` | ME3-only game hooks (D3D, visibility, static mesh renderer, particles, scripts, sound, menus, ME2 import) |
| `app/me2_src/` | shared app code inherited from ME2 (`me2_main.cpp` holds the built-in config defaults for both games) |
| `app/overrides.toml`, `perf_overrides.toml` | ME3 codegen inputs |
| `sdk/` | ReXGlue SDK: recompiler, runtime, kernel (BSD-3-Clause) |
| `tools/`, `tools/me3/` | build, RE and porting scripts; `tools/me3/smoke/` = automatic PC test runs, `tools/me3/renderdoc_*.ps1` = play under RenderDoc |
| `shaders/`, `config/`, `forwarder/`, `patches/` | shader code, profiles, HOME-menu forwarder, upstream patches |

## 🎮 Controls

The game's Xbox layout maps to the Switch **by letter for A and B** and **by position for X and Y**; with
`me3_switch_button_icons` the on-screen glyphs follow:

| Switch | Xbox 360 pad | | Switch | Xbox 360 pad |
| :--- | :--- | --- | :--- | :--- |
| **A** / **B** | A / B | | **L** / **R** | LB / RB |
| **Y** (left) | X (left) | | **ZL** / **ZR** | LT / RT (interrupts: ZL / ZR) |
| **X** (top) | Y (top) | | **+** / **−** | Start / Back |
| **ZL** + motion | gyro aim (`input_gyro = 1`) | | **L + R + X / Y** | gyro sensitivity up / down |

## ❓ FAQ

<details>
<summary><b>Where is the download?</b></summary>

There is none, and there will not be one with game content in it. The NRO contains code translated from the game,
and the shader files are made from the game's shaders, so you build both from your own copy
([docs/building.md](docs/building.md)).
</details>

<details>
<summary><b>Does it run on an unmodified Switch?</b></summary>

No. It is homebrew: you need a console running Atmosphère. The NSP forwarder also needs sigpatches.
</details>

<details>
<summary><b>Can I use the PC, PS3, Wii U or Legendary Edition files?</b></summary>

No. Palaven is the Xbox 360 program, and it needs the Xbox 360 discs and Title Update 6. Other versions have
different program code and data formats.
</details>

<details>
<summary><b>Can I bring my Mass Effect 2 Shepard?</b></summary>

Yes, from PC (`.pcsav`) or Xbox 360 (`.xbsav`) ME2 saves: [docs/me2-import.md](docs/me2-import.md). It is confirmed on
the PC build; console testing is ongoing.
</details>

<details>
<summary><b>Can I continue my own Mass Effect 3 save?</b></summary>

There is no ready tool for it yet. The port reads the Xbox 360 save format (`.xbsav`); PC saves would have to be
converted first.
</details>

<details>
<summary><b>Does multiplayer work?</b></summary>

No. EA's services and Xbox LIVE do not exist here. The campaign is the target, and the online menu entries can be
hidden ([docs/configuration.md](docs/configuration.md)).
</details>

<details>
<summary><b>Is it full speed?</b></summary>

Mostly: see [Status](#-status). With [the experimental settings](docs/configuration.md#all-of-it-to-paste) on and
the 3D scene at 360p, the Earth prologue, a big fight there and the Menae mission stayed above 30 fps in every measured
ten seconds, with single stutters in between. Other missions are not measured with the newest builds yet. Without these
settings, busy places stay well below 30.
</details>

<details>
<summary><b>Should I play in Ryujinx?</b></summary>

Ryujinx is for testing and debugging; the console is the target. It needs a few extra settings
([docs/install.md](docs/install.md#ryujinx)).
</details>

## 🩺 Troubleshooting

| What you see | What to check |
| :--- | :--- |
| The game closes at start, the log says `no title update folder` | `update/` is missing next to `game_root/` ([install.md](docs/install.md)) |
| It does not start from the album | not enough memory there: hold **R** while starting a game, or use the forwarder |
| Ryujinx crashes at start | the Ryujinx lines are missing from its `me3.toml` ([install.md](docs/install.md#ryujinx)) |
| Doors or objects missing in Ryujinx | `me3_occlusion_queries = false` there, and the Umbra settings off |
| Short stalls when something new appears | `deko3d_shaders.bin` or its `.idx` is missing, old or only the small default one ([building.md](docs/building.md#6-the-switch-nro-wsl)) |
| Low frame rate in busy places | the [experimental settings](docs/configuration.md#all-of-it-to-paste) are off by default; the 3D scene height (`sa2_render_height_handheld`, `360` in our tests) |
| An object missing for a moment | a side effect of the experimental visibility settings: try `me3_occlusion_no_wait = false`, then `me3_own_visibility = false` |
| Missions, triggers or conversations stuck | try `me3_script_native = 0`, and please report it |
| Things appear late behind doors or on turns | the four [popping settings](docs/configuration.md#experimental-performance) (`me3_own_visibility_doors` and the ones next to it) |
| Crackling or wrong sound | try `me3_sound_native = 0`; too loud or too quiet: `audio_output_gain` |
| Characters twisted, frozen or jumping | try `me3_pose_native = false`, then `me3_pose_buffers = false` |
| A crash or vanished objects some minutes into play | try `me3_gc_mark = false`, and please report it |
| A scene or a load that stands still, or memory running out | try `me3_gc_min_gap_s = 0.0`, and please report it |
| Anything else | [known issues](docs/known-issues.md), then [what to attach to a report](docs/debugging.md#before-reporting-an-issue) |

## 🧭 What is next

- **Stutters:** interface screens built for the first time, and what is left of a garbage collection (about 34 ms: marking the
  objects in use 22, telling the others to go 8).
- **Speed:** the missions not measured yet, with less work for the game thread.
- **Freezes** of several seconds, reported on older builds: find the cause if they come back.
- **Story blockers** reported by a tester, such as the last run in London ([known issues](docs/known-issues.md#game)).
- **Settings profiles** made for ME3, and a build from a fresh clone, step by step.

## 📜 How it came together

Dates are 2026.

- **10 Dec:** the port starts from Lazarus's tree. ME3's program is translated, moves to **Title Update 6** the same day
  and runs on the PC.
- **12-13 Dec:** the first Switch builds: the title screen in Ryujinx, then in game on a real Switch, 18-30 fps at 720p.
  The black title background and the white haze are fixed.
- **14-15 Dec:** optimised code generation and native functions, about twenty builds in two days.
- **16-18 Dec:** Switch glyphs, gyro rows, graphics options, offline menus, language choice, and the **ME2 import**.
- **19 Dec:** profile-guided (PGO) builds.
- **20 Dec:** the port becomes public as **Palaven**.
- **22 Dec:** the game's render thread in the cross-hairs: Umbra answers and mesh groups take the test spot in the Earth
  prologue from 20.5 to about 26 fps.
- **23 Dec:** our own visibility search and static mesh renderer, work moved to other cores, native scripts and sound
  loops: the same spot reaches 38 fps, a big fight 31. The black squares on the bushes in Shepard's dream are fixed, and
  less pops in behind doors and on turns.
- **24 Dec:** native animation decoding and fewer cache misses: the fight reaches 37 fps, the Earth spot about 44. Loads get
  shorter, the sound louder, the planets their light back; garbage collections and level changes stutter less.
- **25-26 Dec:** three fixes: objects vanishing in Shepard's cabin and a hang while it loads, flicker when aiming, a rare
  crash in the native script interpreter. A new profile is recorded on the console for the next PGO build.

## 📚 Documentation

| Guide | |
| :--- | :--- |
| [install.md](docs/install.md) | SD card layout, game files, TU6, DLC, Ryujinx |
| [building.md](docs/building.md) | Everything from your discs to the NRO |
| [configuration.md](docs/configuration.md) | `me3.toml` and the settings worth knowing |
| [me2-import.md](docs/me2-import.md) | Importing a Mass Effect 2 Shepard |
| [forwarder.md](docs/forwarder.md) | The HOME-menu NSP: 4th core, user saves |
| [known-issues.md](docs/known-issues.md) | What does not work yet |
| [architecture.md](docs/architecture.md) | How the port works, folder by folder |
| [measuring.md](docs/measuring.md) | The performance report, A/B tests, automatic PC test runs |
| [debugging.md](docs/debugging.md) | Logs, crash stacks, Ryujinx |
| [pgo.md](docs/pgo.md) | Profile-guided builds |

## 🙏 Credits

Palaven stands on the work of many people, most of it through Lazarus. Licenses and the exact files each project contributed:
**[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)** and **[UPSTREAM_SA2_NOTICES.md](UPSTREAM_SA2_NOTICES.md)**.

**The ports this one grew from**

- **[Lazarus](https://github.com/VibePorter/Lazarus)** (Mass Effect 2): the tree Palaven started from
- **[mgr-nx-deko](https://github.com/tuancapoo/mgr-nx-deko)** by tuancapoo: the tree Lazarus started from (the deko3d
  build, Renut retargeted to another game, the tooling around it)
- **[sa2-nx](https://github.com/ChanseyIsTheBest/sa2-nx)** by ChanseyIsTheBest: the renderer integration, the
  application structure and most of the build and analysis scripts
- **banjo-nx** by ChanseyIsTheBest (Banjo-Kazooie: Nuts & Bolts): Renut's deko3d tuning, plume's deko3d back end, the
  device layout Renut was written for
- **[reNut](https://github.com/masterspike52/reNut)** by masterspike52: the Direct3D-level renderer itself
- **[masseffect-nx](https://github.com/nebadasSwifty/masseffect-nx)** by NebadasSwifty: the Mass Effect recompilation
  base, the native renderer, the shader scanner, the CPU enhancement and native-function framework
- **[nfsmw-nx](https://github.com/StevensND/nfsmw-nx)** by StevensND: the SDK's Horizon (Switch) layer, the profiling
  and PGO method, the toolchain file and several scripts
- **[NFSMW Recompiled](https://github.com/madelrandel-blip/NFSMW-Recompiled)** by madelrandel-blip: the recompilation
  project the ports above started from

**Ports we learned from and borrowed fixes from**

- **[renut_nx_ultimate_base](https://github.com/ChanseyIsTheBest/renut_nx_ultimate_base)** by ChanseyIsTheBest: many
  renderer, SDK and code generator changes, ported one by one for ME3
- **[mp3-nx](https://github.com/VasilkovND/mp3-nx)** by VasilkovND: XMA and package-reading fixes, call traces for
  unregistered functions
- **[mirrorsedge-nx](https://github.com/etonedemid/mirrorsedge-nx)** by etonedemid: the `NtOpenFile` fix
- **[watchdogs-nx](https://github.com/BanhMi93P/watchdogs-nx)** by BanhMi93P: a deko3d option, by way of the ultimate base
- **[Blume](https://github.com/VibePorter/Blume)** (Watch Dogs): DLC used in place, command-line fixes
- **[Mass Effect Cinnamon](https://github.com/jvankooo/masseffect-cinnamon)** by jvankooo: gyro aiming, and the
  layout of Lazarus's README, which this one follows
- **[naruto-rise-of-a-ninja-nx](https://github.com/malinkin-s/naruto-rise-of-a-ninja-nx)** by malinkin-s: plume bind
  caches, draw batching, record-worker findings
- **[mk9-nx](https://github.com/Thorhax/mk9-nx)** by Thorhax: performance ideas (critical-section spinning, heap and deko3d memory tuning)
- **[ds2-nx](https://github.com/VasilkovND/ds2-nx)** by VasilkovND: XMA wake-up and thread yield fixes in the SDK
- **[Silent Hill: Downpour Switch](https://github.com/fungalspores/silent-hill-downpour-switch)** by fungalspores: the
  first (NVK) attempt's app layer
- **[prototype-switch](https://github.com/fungalspores/prototype-switch)** by fungalspores: the NSP forwarder packer and
  the codegen preparation step
- **sasrt-nx**, **futari-nx**, **peggle2-nx** and **UnleashedRecomp-NX**: post-codegen passes, the frame latency
  probe, the HLSL front end and plume's Switch changes, as they reached us through sa2-nx and banjo-nx

**Recompilation and runtime**

- **[ReXGlue SDK](https://github.com/rexglue/rexglue-sdk)** by Tom Clay and contributors: the code generator and
  runtime
- **[Xenia](https://xenia.jp)** by Ben Vanik and the Xenia contributors, and
  **[xenia-canary](https://github.com/xenia-canary/xenia-canary)**: the Xbox 360 kernel and GPU knowledge in the SDK,
  and the GPU fixes ported from canary
- **[libnx](https://github.com/switchbrew/libnx)** (switchbrew) and **[devkitPro](https://devkitpro.org)**
  (devkitA64, newlib, the Switch portlibs)
- **[FFmpeg](https://ffmpeg.org)**: XMA and WMA audio decoding; **[libmspack](https://www.cabextract.org.uk/libmspack/)**
  by Stuart Caie: LZX decompression

**Graphics and shaders**

- **[plume](https://github.com/renderbag/plume)** by renderbag and contributors: the graphics API layer
  (deko3d, Vulkan, D3D12)
- **[deko3d](https://github.com/devkitPro/deko3d)** and **[uam](https://github.com/devkitPro/uam)** by fincs, with
  SwitchWakerHD's patches; Mesa's nouveau compiler inside uam
- **[XenosRecomp](https://github.com/hedge-dev/XenosRecomp)** by hedge-dev and contributors (and the reblue fork):
  Xenos shaders to HLSL / SPIR-V; **[UnleashedRecomp](https://github.com/hedge-dev/UnleashedRecomp)**, where much of
  this toolchain began
- **[DirectXShaderCompiler](https://github.com/microsoft/DirectXShaderCompiler)** (Microsoft, via
  [dxc-bin](https://github.com/renderbag/dxc-bin)), **[SPIRV-Cross](https://github.com/KhronosGroup/SPIRV-Cross)**,
  **[glslang](https://github.com/KhronosGroup/glslang)**, **[SPIRV-Tools](https://github.com/KhronosGroup/SPIRV-Tools)**
  and **[SPIRV-Headers](https://github.com/KhronosGroup/SPIRV-Headers)** (Khronos)
- **[smol-v](https://github.com/aras-p/smol-v)** by Aras Pranckevičius: SPIR-V compression
- **[FSR 1](https://github.com/GPUOpen-Effects/FidelityFX-FSR)** (AMD FidelityFX) and **FXAA 3.11** (NVIDIA): the final
  upscale and anti-aliasing
- **[Vulkan-Headers](https://github.com/KhronosGroup/Vulkan-Headers)**,
  **[volk](https://github.com/zeux/volk)** by Arseny Kapoulkine,
  **[Vulkan Memory Allocator](https://github.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator)** and
  **[D3D12 Memory Allocator](https://github.com/GPUOpen-LibrariesAndSDKs/D3D12MemoryAllocator)** (AMD GPUOpen): the PC
  build's graphics back ends

**Libraries**

- **[fmt](https://github.com/fmtlib/fmt)**, **[spdlog](https://github.com/gabime/spdlog)**,
  **[toml++](https://github.com/marzer/tomlplusplus)**, **[CLI11](https://github.com/CLIUtils/CLI11)**,
  **[utfcpp](https://github.com/nemtrif/utfcpp)**
- **[xxHash](https://github.com/Cyan4973/xxHash)** by Yann Collet, **[Zstandard](https://github.com/facebook/zstd)**
  (Meta), **[SIMDe](https://github.com/simd-everywhere/simde)**, **[o1heap](https://github.com/pavel-kirienko/o1heap)**
  by Pavel Kirienko
- **[Dear ImGui](https://github.com/ocornut/imgui)** by Omar Cornut, **[stb](https://github.com/nothings/stb)** by
  Sean Barrett (PNG decoding)
- **[aes_128](https://github.com/openluopworld/aes_128)** by LuoPeng, **[tiny-AES-c](https://github.com/kokke/tiny-AES-c)**,
  disruptorplus, the RenderDoc API header, and the PowerPC disassembler shipped with ReXGlue
- PC build and tests only: **[SDL3](https://www.libsdl.org)**, **[MoltenVK](https://github.com/KhronosGroup/MoltenVK)**,
  the Vulkan loader, **[Catch2](https://github.com/catchorg/Catch2)**

**Tools and know-how**

- **[Gibbed.MassEffect2](https://github.com/gibbed/Gibbed.MassEffect2)** by Rick (gibbed): the save format behind
  the ME2 import
- **[Forwarder-Mod](https://github.com/Skywalker25/Forwarder-Mod)** (nx-hbloader authors): the NSP forwarder's loader
- **Ryujinx** and **Eden**: testing without a console; **[RenderDoc](https://renderdoc.org)** by Baldur Karlsson: frame captures on the PC build
- **[Atmosphère](https://github.com/Atmosphere-NX/Atmosphere)**: running homebrew on the console

## ⚖️ Legal

Palaven is an unofficial fan project, not affiliated with or endorsed by BioWare, Electronic Arts, Microsoft or
Nintendo. *Mass Effect* is a trademark of EA International (Studio and Publishing) Ltd. You need your own legally
obtained copy of the game. The port's own code is GPL-3.0 ([LICENSE](LICENSE)); the SDK is BSD-3-Clause, `shaders/` is
MIT, and the third-party parts keep their licenses ([THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)).
