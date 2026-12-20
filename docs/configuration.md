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

### Game

| Key | |
| :--- | :--- |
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

`log_level`, `switch_profile_report` / `switch_profile_stacks` (see [measuring.md](measuring.md)) and the many
`*_diag_*` / `*_trace` / `*_verify` keys, all off by default. Turn one on for a single run when a guide or an issue
asks for it: most cost frame rate. A/B test keys (`banjo_renut_ab_target`) are for measurements only; remove them
afterwards.
