# 🐞 Debugging

## Logs

| File | |
| :--- | :--- |
| `me3.log` (next to the NRO) | the runtime log. It **appends** across sessions: each session starts with a `[me2-deko] ... built <date> <time>` line, which also identifies the NRO |
| `deko3d.log` | renderer log; `uam` compile lines there mean a shader pipeline was built while the game ran (a stall) |
| `logs/rex/rex_profile.log` | the periodic performance report ([measuring.md](measuring.md)) |
| `logs/rex/rex_freezes.log` | thread stacks during a freeze, with `switch_profile_freeze_ms` set |
| `logs/rex/rex_long_frames.log` | every thread during single long frames, with `switch_profile_long_frame_ms` set ([measuring.md](measuring.md#freezes)) |
| `shader_capture/`, `shader_trace/` | shaders the build does not know; shader variants compiled during play (`me3_shader_trace`) |

Useful tags: `[me3]`, `[me3-queries]`, `[me3-occlusion]`, `[tex-stream]`, `[null-tex]`, `[clock]`, `[achievements]`,
`[base-batch]`, `[light-walk]`, `[instancing]`, `[game-draws]`, `[renut A/B]`, `[me3-ab]`, `[hitch]`, `[tex-wait]`, `[trace]`,
`[me3-script]`, `[me3-sound]`, `[shader-origin]`, `[shader-trace]`, `[gc]`, `[level-unload]`, `[loading]`, `[lzx]`, `[save]`.

In **Ryujinx** logs land in `sdmc:/switch/me3-nx/` of Ryujinx's SD folder, and Ryujinx's own log
(`Logs/Ryujinx_*.log`) has the guest stack of a crash ("`Guest stack trace`" with offsets into the NRO). Set
`log_async = false` and `log_file_writer = false` to keep the lines before a crash.

## Turning a crash stack into function names

Every build keeps its unstripped ELF in `out/deployments/<sha256 of the NRO>/`. Find the right one with
`sha256sum me3.nro`, then:

```sh
aarch64-none-elf-addr2line -e out/deployments/<sha>/me3.elf -f -C -i -p 0x2496650 0x2709158 ...
```

Names come out as `__imp__sub_82XXXXXX`: the guest function at that TU6 address, whose C++ is in
`app/generated/default` (search for `DEFINE_REX_FUNC(sub_82XXXXXX)`; every instruction is there as a comment). LTO
folds functions, so a frame now and then names a neighbour.

## Inside the game's code

- `out/default_image.bin` (written by codegen) is the patched TU6 image.
- `tools/me3/ppc_dis.py` disassembles it (needs Capstone); `tools/me3/xexinfo.py` reads the XEX headers.
- `tools/me3/me3_renut_hooks.py`, `port_values.py`, `dev_offsets.py`: the D3D hook map and device layout.
- The PC build runs the same code under a debugger and RenderDoc (`tools/me3/rd_report.py` reads captures headless).

## Before reporting an issue

Attach `me3.log` (the last session), `deko3d.log`, your `me3.toml`, the NRO's sha256 and, for a crash, the Ryujinx
log or the console's crash report. Say which clocks you used and which save / place it happened in.
