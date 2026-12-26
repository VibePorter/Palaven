# ⚙️ Configuration

All settings live in **`me3.toml`** next to the NRO (`key = value`, TOML). Built-in defaults are in
`app/me2_src/me2_main.cpp` (`BuiltInConfig()`, the `PORT_ME3` block); a line in `me3.toml` overrides one. Every key
is also accepted on the PC build's command line as `--key=value`.

> [!NOTE]
> `config/profiles/` still holds the ME2 (Lazarus) profiles; there are no tuned ME3 profiles yet. Start from the file
> below, which matches the tested console builds.

## A starting `me3.toml`

```toml
log_file = "/switch/me3-nx/me3.log"
log_level = "info"

# Input
input_gyro = 1
input_gyro_sensitivity = 3.0

# Switch presentation
me3_switch_button_icons = true
me3_switch_start_prompt = true
me3_switch_controller_label = true
me3_gameover_switch_layout = true
me3_gyro_menu = true
me3_postprocess_menu = true
me3_title_hd = true
me3_title_hd_height = 480

# Offline: hide what needs Xbox LIVE
me3_menu_hide_multiplayer = true
me3_menu_hide_online_settings = true
me3_pause_hide_online = true
me3_menu_hide_ea_footer = true
me3_menu_local_ticker = true
me3_hide_communicating = true
```

## Settings worth knowing

### Paths

| Key | |
| :--- | :--- |
| `game_data_root` | the game folder; without it the port looks for `game_root/` (or its `.nxpack`) next to the NRO |
| `update_data_root` | TU6's files, mounted as `UPDATE:`; default `update/` beside `game_root/` |
| `game_overlay_root` | a folder laid over the game folder |
| `sa2_dlc_dir` | the DLC packages; default `dlc/` next to the NRO |
| `log_file` | the log |

### Picture

| Key | |
| :--- | :--- |
| `sa2_render_height_handheld` / `_docked` | 3D scene height: 360, 480, 540, 720, 1080 (other values render at 720) |
| `me3_title_hd`, `me3_title_hd_height` | draw only the main menu's 3D scene at a higher height |
| `me3_motion_blur`, `me3_depth_of_field` | `false` turns the effect off at start ([example](../config/me3_postprocess.example.toml)) |
| `me3_postprocess_menu` | *Options → Graphics* rows for frame cap, resolution and post effects (applied at the next launch) |
| `me2_fps_limit` | `-1` the game's own pacing, `0` the display's refresh rate, `N` a cap |

### Performance

| Key | |
| :--- | :--- |
| `me3_occlusion_queries` | real answers for UE3's occlusion queries (on; turn off in Ryujinx) |
| `me3_occlusion_cpu` | CPU occlusion rasterizer for Umbra's tests: `0` off (default), `1` shadow (compare only), `2` live |
| `me3_occlusion_geometry_guard`, `me3_occlusion_cell_conservative` | guards for the live rasterizer: keep on |
| `me3_prepass_umbra_cut` | skip small occluders in the depth prepass (`20` = the game's own threshold, `0` off) |

### Experimental performance

Newer work, for UE3's render thread and the game thread. It is **off by default** (`me3_game_aa`: the game's own
setting) while it is being tested on the console. The gains are from a handheld console: the first two tables from one
place, standing still in the Earth prologue, the third from one big fight. Gains do not simply add up.

Together, the second table took that place from 26.2 to 38.0 fps, and the third the fight from 27.7 to 31.3 fps. The fourth
brought the same fight to 37.1 fps, together with parts that are on by default.

#### All of it, to paste

The settings of the newest tested build (B94). For the Switch; leave them out in Ryujinx. If something looks or sounds wrong, switch parts off one at a time. The tests also ran with
`me3_motion_blur = false` and the 3D scene at 360p (`sa2_render_height_handheld`).

```toml
# Hidden objects: Umbra answers from earlier frames, then our own search
me3_umbra_latent = 2
me3_umbra_shapes = 2
me3_umbra_shapes_age = 40
me3_umbra_retest_frames = 8
me3_umbra_retest_occluded = 4
me3_own_visibility = true
me3_own_visibility_new_max = 100
me3_own_visibility_new_area = 1.0
# Less popping behind doors and on turns: cost on the console not measured
me3_own_visibility_doors = true
me3_own_visibility_quick = true
me3_own_visibility_lead = 8
me3_own_visibility_retest_moving = 2
me3_occlusion_no_wait = true
me3_prepass_umbra_cut = 20

# Static world: grouping, native passes, lists made on another core
me3_prepass_batch = true
me3_base_batch = true
me3_base_batch_textures = true
me3_static_prepass = true
me3_static_base = true
me3_static_light = true
me3_static_helper = true
me3_static_helper_cores = "E:2"
me3_static_helper_rest_ms = 4.0

# Native render-thread functions
me3_object_table = true
me3_light_lists = true
me3_native_setters = true
me3_native_mesh_params = true
me3_native_umbra_tests = true
me3_native_material = true
me3_constants_skip_same = true

# Particles and texture streaming
me3_particles_live_copy = true
me3_particles_parallel = true
me3_particles_parallel_pack = true
me3_particles_parallel_cores = "A:3"
me3_particles_second_helper = true
me3_particles_second_cores = "6:2"
me3_particles_alone_us = 150
me3_particle_verts = true
me3_texture_update = true

# Fights: particle checks, animation, scripts, sound
me3_particles_check_cache = true
me3_anim_unseen_half = true
me3_anim_small_half = 0.2
me3_byte_loops = true
me3_script_native = 1
me3_sound_native = 1
me3_pose_native = true
me3_pose_buffers = true
me3_actor_updates = true
me3_actor_ticks = true
me3_loop_prefetch = true
audio_xma_pcm_cache_kb = 16384
audio_xma_pcm_cache_frames = 128
profile_settings_async = true
kernel_critsec_spin = 384
thread_event_set_spin = 100
thread_event_set_lockfree = true

# The port's own draw thread
me3_zero_level_cards = true
me3_kick_clean_direct = true
me3_card_blocks = true

# Stutters: garbage collection, streamed levels
me3_gc_mark = true
me3_level_unload = true
me3_gc_list = true
me3_gc_no_wait = true
me3_gc_min_gap_s = 20.0

# The game's own FXAA off (the port's stays on)
me3_game_aa = 0

# UE3's render thread alone on core 0. Needs the 4th core: use the NSP forwarder
switch_guest_thread_cores = "824DFBB8:1:0,82BEC130:E:2,82F189E0:E:3,8332F5C8:E:2,83530898:E:2,82FF85F8:E:2,82FF85C0:E:2,8317D598:E:2,8365DBB8:E:2,824DF2C0:E:2,82E98820:E:2,82F423F8:E:2,82EE95C8:E:2,82E32CF8:E:2,82E384E0:E:2,8314B988:E:2"
```

What each one does:

**Hidden objects, grouping, native setters**

| Key | | Gain a frame |
| :--- | :--- | :--- |
| `me3_umbra_latent` | answer Umbra's visibility tests from earlier frames' GPU counts (`2` = on). An object can appear a moment late | 2.8 ms |
| `me3_umbra_shapes` | the same for tests that are not a plain box (`2` = on; needs `me3_umbra_latent = 2`) | 3.8 ms |
| `me3_prepass_batch` | draw the depth prepass's static meshes in groups | 2.0 ms |
| `me3_base_batch`, `me3_base_batch_textures` | the same for the main colour pass: vertex light maps, light map textures | 0.6 ms, none measurable |
| `me3_base_batch_textures2` | the main colour pass's third list | none measurable |
| `me3_instancing` | copies of one mesh in the prepass groups in one draw call | none measurable |
| `me3_light_lists` | look only at the lights that matter for each object | none measurable |
| `me3_native_setters` | native draw state setters | none measurable |
| `me3_native_mesh_params`, `me3_native_material`, `me3_native_umbra_tests` | native mesh and material parameter setters, native Umbra test boxes | 0.6, 0.6, 0.4 ms (all together 1.3 ms) |
| `me3_constants_skip_same`, `me3_blocks_skip_same`, `me3_ring_relaxed_wake` | skip repeated constant uploads; a cheaper check before waking the renderer thread | none measurable |
| `me3_game_aa` | `0` turns the game's own FXAA off (the port's, `me2_renut_fxaa`, stays) | 2.4 ms of GPU time |

**Own visibility, static renderer, particles**

| Key | | Gain a frame |
| :--- | :--- | :--- |
| `me3_own_visibility` | the port's own search for visible objects instead of Umbra's; needs `me3_umbra_latent = 2` | 6.0 ms |
| `me3_own_visibility_new_max`, `me3_own_visibility_new_area` | after a turn, how many unchecked objects are drawn at once (`100` and `1.0` were tested) | |
| `me3_own_visibility_doors`, `me3_own_visibility_quick`, `me3_own_visibility_lead`, `me3_own_visibility_retest_moving` | less popping: draw what is behind a door as it opens, test the neighbours of an object that comes into view at once, look ahead while the camera moves (`8` frames), test hidden objects more often then (`2`) | costs more draws, most on fast turns; not measured on the console |
| `me3_static_prepass`, `me3_static_base`, `me3_static_light` | static meshes drawn by native code: depth prepass, main colour, sunlight | 6.8 ms with the next row |
| `me3_static_helper` | their lists made ahead on another core; needs the four settings above. `me3_static_helper_cores = "E:2"` | 1.9 ms of it |
| `me3_occlusion_no_wait` | the game's own occlusion reads never wait for the GPU. An object can be missing for a frame | 2.7 ms |
| `me3_object_table` | native per-object preparation | 0.5 ms |
| `me3_particles_live_copy`, `me3_particles_parallel`, `me3_particles_parallel_pack`, `me3_particle_verts`, `me3_texture_update` | only live particles copied, effects updated and packed on two cores (`me3_particles_parallel_cores = "A:3"`), sprite vertices, texture streaming update without waiting | about 1.2 ms of the game thread, together |

**Fights: the game thread**

| Key | | Gain a frame |
| :--- | :--- | :--- |
| `me3_particles_check_cache` | the per-frame check of every effect remembers its answer | all five together: 3.3 ms of the game thread |
| `me3_anim_unseen_half`, `me3_anim_small_half` | characters out of view, and very small ones (`0.2`), animated every other frame | |
| `me3_byte_loops`, `me3_script_native` | the game's scripts: 8-byte reads in one go, a native interpreter (`1`) | |
| `me3_sound_native` | the sound engine's mixer, pitch, filters, echo and limiter in native code (`1`) | the sound thread needs 23-24 % less CPU; no clear gain in fps |

**Newer: fights, draw thread, stutters (2026-12-24)**

| Key | | What was measured |
| :--- | :--- | :--- |
| `me3_pose_native`, `me3_pose_buffers` | character animations decoded by native code; animation jobs keep their memory | all of B90 together: the fight from 30.8 to 37.1 fps |
| `me3_actor_updates`, `me3_actor_ticks`, `me3_loop_prefetch` | loops over actors and textures with fewer cache misses, no calls for idle actors | about 1 ms of the game thread |
| `me3_particles_second_helper`, `me3_particles_alone_us` | a second particle helper, and none woken for batches under `150` microseconds | not timed alone |
| `me3_static_helper_rest_ms` | the static-list helper rests while the render thread has this much time to spare | not timed alone |
| `audio_xma_pcm_cache_kb`, `audio_xma_pcm_cache_frames` | decoded sounds are kept, so a sound played again is not decoded again | not timed alone |
| `profile_settings_async` | the settings the game saves are written by a thread of their own | 40-48 ms, no longer in a frame |
| `thread_event_set_lockfree`, `thread_event_set_spin`, `kernel_critsec_spin` | cheaper waking and waiting between threads. First suspect if the game hangs | not timed alone |
| `me3_zero_level_cards`, `me3_kick_clean_direct`, `me3_card_blocks` | fewer memory checks and waits on the draw thread. Garbled textures: turn the second off first | not timed alone |
| `me3_gc_mark` | garbage collection: the marking by native code, with the game thread helping | 31 to 17 ms a collection |
| `me3_level_unload` | removing a streamed level | about 18 ms (one measurement) to 3 |
| `me3_gc_list`, `me3_gc_no_wait` | deleting from a list instead of searching all objects, without waiting for the render thread | runs fine on the console; no gain measured |
| `me3_gc_first_pass` | garbage collection: the first pass over all objects reads ahead; needs `me3_gc_mark` | not measured on the console (half the time on the PC with an empty cache) |
| `me3_gc_unhash` | garbage collection: the name tables are searched once, not once per object; needs `me3_gc_list` | not measured on the console; no gain on the PC |
| `me3_gc_min_gap_s`, `me3_gc_delay_free_mb` | garbage collections nothing depends on wait until this many seconds after the last one (0 = off), unless less than so many MB of the game's memory are free | 4.3 to 3.0 collections a minute |

`switch_guest_thread_cores` places game threads on cores by hand; the tested builds keep UE3's render thread alone on
core 0 (`"824DFBB8:1:0,82BEC130:E:2,82F189E0:E:3"` is the start of that list: thread entry, core mask, preferred core).

Do not use the Umbra settings in Ryujinx: it answers every occlusion query with 0 ([install.md](install.md)). Own
visibility and the static helper need them, so they stay off there too.

### Hitches

On by default on the Switch: new textures are uploaded over several frames, and pipelines are built ahead.

| Key | |
| :--- | :--- |
| `me2_renut_upload_budget_kb` | texture upload per frame (`4096`; `0` = all at once). A new texture can be soft for a moment |
| `me3_dksh_ram` | keep the compiled shaders in RAM, from `deko3d_shaders.pack` ([building.md](building.md#6-the-switch-nro-wsl)) |
| `me3_pipeline_seed` | a list of pipelines to build ahead (`pipeline_seed.bin`) |

### Loading and sound

On by default (the read settings on the Switch only).

| Key | |
| :--- | :--- |
| `me3_lzx_fast` | our own LZX decoder, checked against libmspack over both discs and the DLC |
| `filesystem_pack_window_kb`, `filesystem_name_index` | bigger reads from a package, an index for file names |
| `sa2_io_readahead` | the next part of a file fetched in the background |
| `me3_export_index`, `me3_native_index` | indexes for the name searches at the start |
| `me3_texture_wait_ms`, `me3_texture_wait_frame_ms` | the wait for textures at the end of a load; the loading picture moves ten times a second meanwhile |
| `audio_output_gain` | loudness: `2.0` = 6 dB more with rounded peaks, `1.0` = as the game makes it |

### The game's own graphics features

`-1` leaves the game's choice, `0` turns the feature off, `1` on. Not timed on the console yet.

| Key | |
| :--- | :--- |
| `me3_ambient_occlusion`, `me3_film_grain`, `me3_light_shafts` | ambient occlusion, film grain, light shafts |
| `me3_dominant_shadows`, `me3_light_env_shadows` | the main light's whole-scene shadows; characters' shadows from their light environment |
| `me3_composite_lights` | lights without shadows join an object's light environment instead of drawing it once more |

### Game

| Key | |
| :--- | :--- |
| `me3_interrupt_paragon_colour` | the Paragon interrupt prompt with bright letters on a blue glow instead of one flat colour (on) |
| `me3_language` | `default`, `english`, `german`, `french`, `spanish`, `italian`, `japanese`, `polish`, `russian` or `system` |
| `me3_me2_import`, `me3_me2_import_dir`, `me3_me2_import_all` | the ME2 import ([me2-import.md](me2-import.md)) |
| `me3_menu_hide_multiplayer`, `me3_menu_hide_online_settings`, `me3_pause_hide_online` | hide the online entries |
| `me3_menu_local_ticker`, `me3_menu_campaign_war_assets` | a local main-menu ticker instead of the online one, optionally with the career's war assets |
| `me3_hide_communicating` | hide the "Communicating" network indicator |
| `me3_game_version` | the version line in the title screen's footer |

### Input

| Key | |
| :--- | :--- |
| `input_rumble_async` | vibration sent by its own thread (on) |
| `input_gyro` | `0` off, `1` while ZL is held, `2` always; also in *Options → Controller* with `me3_gyro_menu` |
| `input_gyro_sensitivity`, `input_gyro_invert_x` / `_y` | sensitivity and axis flips |

### Logs and diagnostics

`me3_shader_trace = "shader_trace"` records shader variants compiled while the game runs ([building.md](building.md#6-the-switch-nro-wsl)).
`log_level`, `switch_profile_report` / `switch_profile_stacks` / `switch_profile_freeze_ms` (see [measuring.md](measuring.md)) and the many
`*_diag_*` / `*_trace` / `*_check` / `*_census` keys, all off by default. Turn one on for a single run when a guide or an issue
asks for it: most cost frame rate. A/B test keys (`banjo_renut_ab_target`) are for measurements only; remove them
afterwards.
