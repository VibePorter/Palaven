# 📊 Measuring

With `switch_profile_report = true` the game writes a report every `switch_profile_report_s` seconds to
`logs/rex/rex_profile.log`, and a short line every 10 seconds to `me3.log`:

```text
[renut] 10.0 s: 294 game frames (29.30 fps), render thread busy 4.07 ms a frame, GPU ... ms a frame; 103227 draws, ...
```

- **game frames / fps:** frames the game presented;
- **render thread busy:** the port's renderer thread (Renut) per frame;
- **GPU:** the GPU's own time per frame, when `renut_gpu_profile` is on (costs a little);
- **draws:** how much the game asked for.

The threads that matter most in the report: UE3's render thread (`X824DFBB8`, `RenderingThreadMain` =
`sub_825C42B8`) and the game loop (`X82BEC130`).

Rules of thumb:

- **fps low, render thread low, GPU low:** the game's own CPU threads are the limit (most often UE3's render thread).
  Graphics settings barely help; fewer draws (occlusion, culling) do. Clocks above that point change little.
- **GPU near 33 ms:** lower `sa2_render_height_*`.
- Compare runs at the **same place and the same clocks**: one standing spot for 30 s is more useful than a long
  mixed session.

`switch_profile_stacks = true` adds sampled guest stacks of the hottest threads (small cost). Turn them into a
report against the build's ELF:

```sh
python3 tools/switch_profile_report.py logs/rex/rex_profile.log --elf out/deployments/<sha>/me3.elf
```

For A/B tests in one run, `banjo_renut_ab_target = <id>` alternates a chosen setting on and off; remove the line
afterwards.
