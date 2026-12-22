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

## A/B tests in one run

`banjo_renut_ab_target = <id>` turns one setting on and off in turn every few seconds and logs both halves:

```text
[renut A/B] me3_umbra_shapes (target 226): on 25.97 fps, render thread 22.75 ms a frame, GPU 21.60 ms ...; off 23.54 fps, ...
```

The setting has to be **on** in `me3.toml`: the test turns it off for half of the time. "Render thread" here is the
port's renderer thread, not UE3's, so judge CPU work by the fps. Stand still, take several rounds, and compare the
medians: differences of a few tenths of a millisecond are noise. Remove the line afterwards.

| Id | |
| :--- | :--- |
| 208, 226 | `me3_umbra_latent`, `me3_umbra_shapes` |
| 211, 219, 220, 235 | grouping: `me3_prepass_batch`, `me3_base_batch`, `_textures`, `_textures2` |
| 212 - 218 | `me3_game_aa`, `me3_composite_lights`, `me3_dominant_shadows`, `me3_light_env_shadows`, `me3_ambient_occlusion`, `me3_film_grain`, `me3_light_shafts` |
| 221, 222, 223 | `me3_light_lists`, `me3_instancing`, `me3_instancing_base` |
| 227, 228, 229, 231 | `me3_native_setters`, `me3_ring_relaxed_wake`, `me3_constants_skip_same`, `me3_blocks_skip_same` |
| 232, 233, 234 | `me3_native_mesh_params`, `me3_native_umbra_tests`, `me3_native_material` |
| 225, 237 | nearly all of the above together; 232 - 235 together |
| 236 | a sweep: 237, 235, 234, 232, 233 in turn, 40 s each (a round takes 200 s) |

The names are in `AbName()` in `app/src/renut_engine/gpu/banjo_renut_tuning.cpp`.

## Freezes

`switch_profile_freeze_ms = 700` writes the stacks of all threads to `logs/rex/rex_freezes.log` when no new picture
came for 700 ms. Nothing is sampled in normal play. Do not combine it with `switch_profile_stacks` when a freeze is
what you are after.

## Checking a change on PC

Speed is measured on the console; the PC build checks that a change is **correct**. A check mode runs the game's code
next to the new code and counts the differences, which must be 0: `me3_prepass_batch_check`, `me3_base_batch_check`,
`me3_light_lists_check`, `me3_native_setters_check`, `me3_native_mesh_params_check`, `me3_native_material_check`,
`me3_native_umbra_tests_check`, `me3_umbra_shapes_check`. They are slow: use them for this only.

`tools/me3/smoke/` runs the PC build (`out\pc\sa2.exe`) by itself, muted, with its own empty user data, so your
careers are not touched. Runs land in `out\validation\`.

```powershell
# New game up to the Vancouver opening (about 5 minutes); prints PASS or FAIL with the reasons
powershell -File tools\me3\smoke\newgame.ps1 -ExtraArguments '--me3_base_batch=true','--me3_base_batch_check=true'
# Resume a copy of one save and stand still
powershell -File tools\me3\smoke\resume.ps1 -Save <...\career\Save_0006.xbsav>
```

| Tool | |
| :--- | :--- |
| `smoke/compare_runs.py`, `smoke/gpu_compare.py` | two runs side by side: draws and pictures, GPU time by kind of work |
| `smoke/batch_report.py`, `base_batch_sum.py` | how many static meshes could be, and were, grouped |
| `draw_census.py` | which passes the draws come from and how many share their state (`me3_draw_census = true`) |
| `smoke/resolve_trace.py` | the EDRAM-to-texture copies of traced frames |
