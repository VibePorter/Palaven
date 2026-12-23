# 📦 Installing

What goes on the SD card, where it comes from, and how to start the game. Every file that comes from the game has to
be made from **your own copy**; this repository has none of them ([building.md](building.md) makes them).

## What you need

- A Switch that runs homebrew (Atmosphère), with room on the SD card for the game, its DLC and the shader files.
- Your Xbox 360 copy of *Mass Effect 3* (title `4541095D`): **both discs**.
- **Title Update 6** (v0.0.6.14), the Xbox LIVE update package. The NRO is built against it; the disc version alone
  does not work.
- Optional: your DLC packages, and ME2 saves for the character import ([me2-import.md](me2-import.md)).
- The build output: `me3.nro`, `deko3d_glsl.bin`, `deko3d_shaders.bin`, `deko3d_shaders.bin.idx`; optional, against
  stalls: `deko3d_shaders.pack` and `pipeline_seed.bin` ([building.md](building.md#6-the-switch-nro-wsl)).

## SD card layout

```text
sdmc:/switch/me3-nx/
  ├── me3.nro                     the game
  ├── me3.toml                    settings (configuration.md)
  ├── deko3d_glsl.bin             every game shader as GLSL (made from your game)
  ├── deko3d_shaders.bin          precompiled shader variants (made from your game)
  ├── deko3d_shaders.bin.idx      its index
  ├── deko3d_shaders.pack         (optional) the same variants as one file kept in RAM (made from your game)
  ├── pipeline_seed.bin           (optional) pipelines to build ahead
  ├── game_root/                  disc 1 + disc 2 merged, with TU6's default.xexp next to default.xex
  ├── update/                     the rest of TU6: patch_001.sfar, BIOGame/DLC/DLC_UPD_Patch01 and 02
  ├── dlc/                        DLC packages, as downloaded (one STFS file each)
  └── ME2/                        (optional) ME2 saves for the import
```

The game writes its own files next to these on first start: `me3.log`, `logs/`, `cache/` and its saves.

### The game folder

1. Extract both disc images: `python tools/extract_iso.py <disc.iso> -o <folder>` (or any Xbox 360 ISO extractor).
2. Merge them, disc 1 first: `python tools/merge_discs.py game_root <disc 1 folder> <disc 2 folder>`.
3. Extract Title Update 6: `python tools/stfs_extract.py <TU6 package> tu6`. It has a `disc001` and a `disc002` set
   that differ only in `default.xexp`: copy **disc001's** `default.xexp` next to `game_root/default.xex`, and the
   rest of the set (`patch_001.sfar`, `biogame/`) into `update/`.

The SDK applies the `.xexp` at load and mounts `update/` (the folder beside `game_root/`) as the game's `UPDATE:`
drive. Without it the log warns `no title update folder` and the game closes at start (TU6 reads its Patch02
archive from there).

> [!TIP]
> `python tools/build_asset_pack.py game_root` packs the ~4,000 loose files into `game_root.nxpack` + `.nxidx`.
> Put the pack on the SD card instead of the folder: the console opens one file instead of thousands.

### DLC

Copy the DLC package files as they are into `dlc/`. They are installed into the content store at start, before the
game looks for its downloadable content (`sa2_dlc_dir` points elsewhere). Multiplayer-only packs are not used.

## Starting the game

- **From the Homebrew Menu, with full memory:** hold **R** while starting an installed game (title takeover). The
  applet mode (album) does not have enough memory.
- **From the HOME menu:** build and install the [NSP forwarder](forwarder.md). It also gives the game the 4th CPU
  core and saves into the Switch user you pick.

## Ryujinx

Palaven runs in Ryujinx for testing (not as the main way to play). An NRO there has no path of its own, so the game
always uses `sdmc:/switch/me3-nx` inside Ryujinx's SD folder. Add these to the `me3.toml` you use there:

```toml
switch_system_font = false        # without firmware, loading the system font fails
switch_guest_views_eager = true   # Ryujinx delivers no data aborts: map guest memory up front
banjo_renut_store_cards = false
banjo_deko3d_alpha_spec = false
me3_occlusion_queries = false     # Ryujinx answers occlusion queries with 0: doors and objects would stay hidden
log_async = false                 # keep the log lines before a crash
log_file_writer = false
```

Never copy a Ryujinx `me3.toml` to the console: eager views cost memory there.
