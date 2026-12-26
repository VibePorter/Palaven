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
| 238, 239, 248 | `me3_object_table`, `me3_own_visibility`, `me3_own_visibility_new_max` |
| 240, 241, 242, 247 | `me3_static_prepass`, `me3_static_base`, `me3_static_light`, `me3_static_helper`; 252 = all four |
| 243, 244, 245, 249, 250 | `me3_particles_live_copy`, `me3_particles_parallel`, `_pack`, `me3_particle_verts`, `me3_texture_update`; 253 = all five |
| 255 | `me3_occlusion_no_wait`; 251 = 238 - 250 and 255 together |
| 256 - 260 | `me3_particles_check_cache`, `me3_anim_unseen_half`, `me3_anim_small_half`, `me3_byte_loops`, `me3_script_native`; 261 = all five |
| 263 | `me3_sound_native` |
| 265, 266, 268 | `me3_own_visibility_doors`, `me3_own_visibility_quick`, `me3_own_visibility_lead`; 267 = all three |
| 236 | a sweep: 237, 235, 234, 232, 233 in turn, 40 s each (a round takes 200 s) |
| 269, 270, 273 | `me3_actor_updates`, `me3_loop_prefetch`, `me3_actor_ticks`; 271 = all three |
| 274, 275, 276 | `me3_zero_level_cards`, `me3_kick_clean_direct`, `me3_card_blocks`; 277 = all three |
| 278, 279, 281 | `me3_particles_second_helper`, `me3_particles_alone_us`, `me3_static_helper_rest_ms`; 280 = 278 and 279 |
| 282, 283 | `me3_pose_native`, `me3_pose_buffers`; 284 = both |
| 285 - 289 | `me3_level_unload`, `me3_gc_mark`, `me3_gc_list`, `me3_gc_no_wait`, `me3_gc_min_gap_s` |
| 290, 292 | `me3_gc_unhash`, `me3_gc_first_pass` |

254 (a sweep of 251, 239, 252, 247, 255 and 238, about 3.3 minutes a round), 262 (261) and 264 (263) also log `[me3-ab]`
lines with the CPU time of the game's own threads. These show a gain even where the frame cap hides it.

The names are in `AbName()` in `app/src/renut_engine/gpu/banjo_renut_tuning.cpp`.

## Freezes

`switch_profile_freeze_ms = 700` writes the stacks of all threads to `logs/rex/rex_freezes.log` when no new picture
came for 700 ms. Nothing is sampled in normal play. Do not combine it with `switch_profile_stacks` when a freeze is
what you are after.

## Hitches

`me3_hitch_ms = 100` logs every frame of 100 ms or more with what each thread was doing (`[hitch]`), and long waits for
textures (`[tex-wait]`). `me3_frame_trace = 30` logs the frame time and draws of every 30 frames (`[trace]`).

`switch_profile_long_frame_ms = 80` records what every thread did in each frame of 80 ms or more, at most 8 a minute, in
`logs/rex/rex_long_frames.log`. Read it with the ELF of the same NRO:

```sh
python3 tools/me3/long_frames_report.py logs/rex/rex_long_frames.log --elf out/deployments/<sha>/me3.elf
```

`me3_gc_times = true` logs what each garbage collection and level removal cost and who asked for it (`[gc]`, `[level-unload]`), `me3_loading_log = true`
the parts of a load (`[loading]`).

## Checking a change on PC

Speed is measured on the console; the PC build checks that a change is **correct**. A check mode runs the game's code
next to the new code and counts the differences, which must be 0: `me3_prepass_batch_check`, `me3_base_batch_check`,
`me3_light_lists_check`, `me3_native_setters_check`, `me3_native_mesh_params_check`, `me3_native_material_check`,
`me3_native_umbra_tests_check`, `me3_umbra_shapes_check`, `me3_object_table_check`, `me3_static_prepass_check`,
`me3_static_base_check`, `me3_static_light_check`, `me3_static_helper_check`, `me3_particles_live_copy_check`,
`me3_particle_verts_check`, `me3_particles_check_verify`, `me3_texture_update_check`, `me3_actor_updates_check`,
`me3_actor_ticks_check`, `me3_pose_native_check`, `me3_pose_buffers_check`, `me3_loading_check`, `me3_card_blocks_check`,
`me3_level_unload_check`, `me3_gc_mark_check`, `me3_gc_list_check`, `me3_sound_native = 2`. They are slow: use them for this only.

`tools/me3/smoke/` runs the PC build (`out\pc\sa2.exe`) by itself, muted, with its own empty user data, so your
careers are not touched. Runs land in `out\validation\`.

```powershell
# New game up to the Vancouver opening (about 5 minutes); prints PASS or FAIL with the reasons
powershell -File tools\me3\smoke\newgame.ps1 -ExtraArguments '--me3_base_batch=true','--me3_base_batch_check=true'
# Resume a copy of one save and stand still
powershell -File tools\me3\smoke\resume.ps1 -Save <...\career\Save_0006.xbsav>
```

`saves.ps1` does this for a list of saves with the settings of a console `me3.toml`, several at a time, and
`saves_report.py` sums up the logs:

```powershell
powershell -File tools\me3\smoke\saves.ps1 -List <file: "name|mode|save.xbsav" a line> -Out results.txt -Toml <me3.toml>
```

`-Slot 1`, `-Slot 2`, `-Slot 3` run up to three of these side by side.

`tools\me3\renderdoc_save.ps1 -Name london -Save <...>` starts the game under RenderDoc from a copy of a save, for you to
play: F12 captures into `out\pc\captures\`. `renderdoc_long.ps1` does the same for long sessions with the hitch logs on.

| Tool | |
| :--- | :--- |
| `smoke/compare_runs.py`, `smoke/gpu_compare.py` | two runs side by side: draws and pictures, GPU time by kind of work |
| `smoke/batch_report.py`, `base_batch_sum.py` | how many static meshes could be, and were, grouped |
| `draw_census.py` | which passes the draws come from and how many share their state (`me3_draw_census = true`) |
| `smoke/resolve_trace.py` | the EDRAM-to-texture copies of traced frames |
