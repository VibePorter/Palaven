# 🛠️ Building Palaven

From your Xbox 360 discs to `me3.nro` and its shader files. The PC side (code generator, shader conversion, the PC
build) runs on **Windows**; the Switch NRO is built in **WSL** (Ubuntu 24.04) with devkitA64.

> [!IMPORTANT]
> Everything made in these steps from the game (`assets/`, `app/generated/`, the shader folders under `out/`, the
> NRO) stays on your machine. `.gitignore` keeps it out of git: never force-add it.

> [!NOTE]
> This is the maintainer's working flow. The chain has not yet been re-run end to end from a fresh clone; if a step
> fails for you, please open an issue with its log.

## 0. What you need

| | |
| :--- | :--- |
| Windows 10/11 | **Visual Studio 2022 Build Tools** (MSVC libraries + Windows SDK), **LLVM/clang 20**, **CMake** 3.28+, **Ninja**, **Git**, **Python 3.10+** (with Pillow) |
| WSL | **Ubuntu 24.04** with devkitPro (devkitA64, libnx, switch portlibs): `sudo bash tools/nx/setup_wsl.sh` checks and explains |
| RAM | 16 GB: keep `JOBS` at 6 or less for the Switch build; the LTO link alone takes ~8 GB |
| Your game | both discs of *Mass Effect 3* (Xbox 360), the **Title Update 6** package, DLC packages if you have them |

`tools\win\env.ps1` loads the Windows toolchain into a PowerShell session. It looks in the default install folders;
set `SA2_LLVM`, `SA2_VSDIR`, `SA2_CMAKE_DIR` or `SA2_NINJA_DIR` if yours differ.

## 1. Source and third-party code

```sh
git clone https://github.com/VibePorter/Palaven.git
cd Palaven
python tools/fetch_thirdparty.py        # sdk/thirdparty: ReXGlue SDK and its submodules
python tools/fetch_app_thirdparty.py    # app/thirdparty: plume's and XenosRecomp's submodules at pinned commits
```

The repository keeps only the third-party files this port changed; both scripts add everything else and never
overwrite a tracked file.

## 2. The game files

```sh
python tools/extract_iso.py "<disc 1>.iso" -o out/disc1
python tools/extract_iso.py "<disc 2>.iso" -o out/disc2
python tools/merge_discs.py assets/game_root out/disc1 out/disc2
python tools/stfs_extract.py "<Title Update 6 package>" out/tu6
```

Copy `out/tu6/.../disc001/default.xexp` next to `assets/game_root/default.xex`, and the rest of that set
(`patch_001.sfar`, `biogame/`) into `assets/update/`. Put DLC packages in `out/pc/dlc/` for the PC build.

TU6 (v0.0.6.14) is a **full relink** of the disc version: every address moved. All hooks in `app/` use TU6
addresses, so the code must be generated from the patched program.

## 3. The code generator and the game's C++

```powershell
. tools\win\env.ps1
cd sdk
cmake --preset win-amd64
cmake --build out/build/win-amd64 --config Release --target rexglue
cd ..
powershell -NoProfile -ExecutionPolicy Bypass -File tools\codegen.ps1 -Flavor optimised
```

`codegen.ps1` translates `assets\game_root\default.xex` (the SDK applies `default.xexp` first) into `app\generated\`
with the ME3 inputs `app\overrides.toml` and `app\perf_overrides.toml`, then runs the post-codegen passes
(`tools\post_codegen.py`). It also writes `out\default_image.bin`, the patched image the analysis tools read.

- **Stamp trap:** the codegen stamp fingerprints the inputs and the SDK version, not the generator binary. After a
  change in `sdk/src/codegen`, delete `app\generated\default\codegen.stamp` and run codegen again.
- **New hooks:** after hooking a function the optimised code calls directly, run `python tools/me3/after_hook.py`
  (or codegen again), or the hook is silently bypassed and the number-mode proofs go stale. This also applies after updating the source: new hooks in
  `app/me3_src/` need it.

## 4. The PC build (Vulkan through plume)

Useful for logic checks and RenderDoc, and it captures the shaders the game compiles at run time (step 5).

```powershell
. tools\win\env.ps1
cd app; cmake --preset win-pc; cd ..
powershell -File tools\win\run.ps1 out\pc_build_a.log "ninja -C out\pc renut_gpu/shader_cache.cpp"   # shaders
python tools\me3\embed_shader_cache.py out\pc\renut_gpu\shader_cache.cpp                           # after each shader step
powershell -File tools\win\run.ps1 out\pc_build_b.log "cmake --build out\pc --target sa2"            # program
```

`shader_cache.cpp` is about 1.2 GB of numbers, and clang can run out of memory on it even with 32 GB of RAM.
`embed_shader_cache.py` (needs numpy and a clang with `#embed`, 19 or newer) moves the numbers into two binary files.

The result is `out\pc\sa2.exe`. The game is chosen at configure time with `PORT_GAME=me3` (the default).

## 5. Switch shaders (Windows)

The renderer draws with the game's own shaders, converted ahead of time:

```text
your game ──collect──▶ containers ──XenosRecomp──▶ SPIR-V + shader_cache.cpp ──SPIRV-Cross / uam──▶ GLSL + DKSH
```

```sh
bash tools/deko/collect_shaders.sh assets/game_root out/shader_containers [<DLC folder> ...]   # WSL or Git Bash
```

```powershell
powershell -File tools\win\me3_switch_shaders.ps1        # -SkipTools once the tools are built
```

`me3_switch_shaders.ps1` builds SPIRV-Cross, XenosRecomp and uam (once), adds the shaders the PC build captured at
run time (`out\pc\shader_capture\*.bin`), translates every container and converts them to GLSL and DKSH. It prints
the `SHADER_CACHE_CPP`, `GLSL_DIR` and `DKSH_DIR` exports for step 6.

A few dozen shaders are compiled by the game from HLSL while it runs and are in no file: play the PC build through
some missions first, so they land in `shader_capture/`. The console writes the ones it misses to its own
`shader_capture/`; copy those containers over too.

## 6. The Switch NRO (WSL)

```sh
export SHADER_CACHE_CPP=... GLSL_DIR=... DKSH_DIR=...     # from step 5
bash tools/nx/build_switch.sh sync build
```

The result is in `out/sd/switch/me3-nx/` (`OUT_SD` changes it): `me3.nro` and the shader files. The unstripped ELF
of every build is kept in `out/deployments/<sha256 of the NRO>/` for crash stacks.

The `build` step copies the default-only DKSH cache. For the full cache (every variant compiled ahead of time, fewer
pipeline builds during play):

```sh
python tools/deko3d_variant_cache.py --all-ps --glsl "$GLSL_DIR" --out out/deko3d_cache_all/deko3d_shaders.bin
python tools/deko3d_cache_index.py out/deko3d_cache_all/deko3d_shaders.bin
```

and copy its `deko3d_shaders.bin` + `.idx` over the ones in the SD folder. Rebuild it after any shader reconversion.

With `me3_shader_trace = "shader_trace"` the console records every variant it still had to compile. Add them to the cache with
`python tools/deko3d_variant_cache.py --texts <shader_trace> --merge <old deko3d_shaders.bin> --out <new deko3d_shaders.bin>`,
then make the index again.

Two more optional files next to the NRO reduce stalls: `deko3d_shaders.pack`, the same cache as one small file that is
kept in RAM (`python tools/deko3d_cache_pack.py out/deko3d_cache_all/deko3d_shaders.bin`), and `pipeline_seed.bin`, a list
of pipelines to build ahead, made from the lists of earlier runs (`tools/me3/pipeline_seed.py`). Rebuild the pack
whenever `deko3d_shaders.bin` changes.

| Variation | |
| :--- | :--- |
| `DEV=1` | no LTO: minutes instead of ~12 |
| `PGO=generate` / `PGO=use` | profile-guided builds, see [pgo.md](pgo.md) |
| `JOBS=4` | less memory |

`BUILD_ROOT` (default `~/me3-build`) is the Linux build tree; `sync` mirrors the source into it with `--delete`, so
never point it at another project's tree.

## Tests

SDK self-tests: `powershell -File tools\win\run_sdk_tests.ps1`.
