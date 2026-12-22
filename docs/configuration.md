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

Newer work, mostly for UE3's render thread. It is **off by default** (`me3_game_aa`: the game's own setting) while it
is being tested on the console. The gains are from one place, standing still in the Earth prologue on a handheld
console; expect less from the Umbra settings while the camera moves.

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

Do not use the Umbra settings in Ryujinx: it answers every occlusion query with 0 ([install.md](install.md)).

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

### Input

| Key | |
| :--- | :--- |
| `input_gyro` | `0` off, `1` while ZL is held, `2` always; also in *Options → Controller* with `me3_gyro_menu` |
| `input_gyro_sensitivity`, `input_gyro_invert_x` / `_y` | sensitivity and axis flips |

### Logs and diagnostics

`log_level`, `switch_profile_report` / `switch_profile_stacks` / `switch_profile_freeze_ms` (see [measuring.md](measuring.md)) and the many
`*_diag_*` / `*_trace` / `*_check` / `*_census` keys, all off by default. Turn one on for a single run when a guide or an issue
asks for it: most cost frame rate. A/B test keys (`banjo_renut_ab_target`) are for measurements only; remove them
afterwards.
