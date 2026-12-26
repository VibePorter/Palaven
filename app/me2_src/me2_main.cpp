#if defined(PORT_ME3)
#include <rex/cvar.h>
#if defined(ME3_MEMORY_TRAIL)
#include "me3_src/me3_trail_writer.h"
#endif
#if defined(ME3_MEMORY_TRACE)
void Me3TraceSetup();
#endif
#include <rex/ppc/diet_ops.h>
REXCVAR_DEFINE_BOOL(me3_snan_copies, false, "ME3", "Preserve signaling NaN payloads on folded lfs/stfs copies")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// ME3 (2026-12-19, ultimate base port 960; Table Tennis's console finding): the Switch exception handler commits guest
// physical memory on its first touch inside the guest window too (sdk/src/core/commit_first_touch_rule.h). Before it, such
// a touch was fatal on the console. ME3 turns it on in its built-in config; ME2 builds keep their behaviour.
REXCVAR_DEFINE_BOOL(me3_commit_first_touch, false, "ME3",
                    "Switch: the first touch of guest physical memory not committed yet commits it (a 4 MB chunk) and "
                    "retries, inside the guest window too. false: such a touch is fatal, as before")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
#if defined(__SWITCH__)
extern "C" uint32_t g_rex_commit_first_touch;  // sdk/src/core/exception_handler_switch.cpp
#endif

#endif
// Mass Effect 2 (Xbox 360): application entry point (me2-nx-deko: Renut's Direct3D-level renderer, from mgr-nx-deko).
//
// The project is still named "sa2" for the generated files (tools/codegen.ps1 and generated/rexglue.cmake use that
// prefix). The Direct3D hooks are in src/renut_engine/gpu/d3d/hooks and me2_src/me2_hooks.cpp.

#include "generated/default/sa2_init.h"

#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <functional>
#include <chrono>
#include <thread>
#include <optional>
#include <stdexcept>

#include <rex/cvar.h>
#include <rex/filesystem.h>
#include <rex/filesystem/devices/pack_device.h>  // ME3: FindGameRoot accepts a pack-only game folder
#include <rex/logging.h>
#include <rex/perf/counter.h>
#include <rex/rex_app.h>
#include <rex/runtime.h>
#include <rex/ui/keybinds.h>
#include <rex/input/input_system.h>
#include <rex/system/xthread.h>

#include "me2_switch_save.h"
#if defined(PORT_ME3)
#include "sa2_dlc.h"
#endif

namespace me2::me1_import {
void Startup(rex::Runtime* runtime);  // me2_me1_import.cpp
}
#if defined(PORT_ME3)
namespace me3::gyro {
void Load(rex::Runtime* runtime);
}
namespace me3::postprocess {
void LoadMenuChoices(rex::Runtime* runtime);
}
namespace me3::language {
void Apply();  // me3_language.cpp: me3_language -> user_language
}
#endif
namespace me2::gyro_menu {
void Load();  // me2_gyro_menu.cpp: the Options rows' saved gyro choices
}



#if defined(MGR_NATIVE_RENDERER) || defined(MGR_RENUT_RENDERER)
#include "cpu/sa2_enhancements.h"
#include "me/sa2_render_mode.h"
#if REX_PLATFORM_SWITCH
#include "sa2_pgo.h"  // ME2 (2026-10-27): PGO profile collection (ME2_PGO=generate builds only)
#endif
#endif

// ME2 (2026-10-26, from masseffect-cinnamon masseffect_exclusive_core, sdk/src/ui/switch_perf.cpp ApplyExclusiveCore):
// once the hottest guest thread (the game thread) uses over 60 % of a core it gets core K alone; 20 + K also raises
// the second-hottest guest thread (UE3's render thread) to priority 0x2B, above Renut's render thread (0x2C, core 1)
// and record worker (0x2D, core 0) that preempt it at the guest priority 0x3B. ME1 measured +1.8 fps with 22.
// Applied by the profiler's 10 s report (switch_profile_report). -1 = off.
// 2026-10-26: off by default. The built-in config had switch_profile_report = false (from mgr-nx-deko), so the report,
// and with it this setting, never ran on the console; now that the report is on, 22 would raise UE3's render thread
// above the game's audio server (0x2D) for the first time while the audio already cuts out. Decide from the profile.
REXCVAR_DEFINE_INT32(me2_exclusive_core, -1, "ME2",
                     "Switch: K = game thread alone on core K; +20 = UE3 render thread at priority 0x2B; +10 = light "
                     "guest threads allowed on K; -1 = off")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
#if REX_PLATFORM_SWITCH
extern "C" void RexSwitchPerfExclusiveCore(int core);
#endif

REXCVAR_DEFINE_BOOL(me2_shared_input, true, "ME2 input",
                    "Route all controllers to player 1 (the signed-in profile)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

#if defined(MGR_RENUT_RENDERER)
#include "renut_engine/gpu/banjo_renut_select.h"
#include "renut_engine/perf/frame_stats.h"  // ME3: the overlay's guest FPS line
#include "renut_engine/gpu/overlay/app_integration.h"
#include "renut_engine/gpu/banjo_renut_tuning.h"
#include "renut_engine/gpu/banjo_renut_capture.h"
#include "sa2_capture.h"
#endif

#if defined(MGR_NATIVE_RENDERER)
#include "cpu/sa2_enhancements.h"
#include "me/me_native_system.h"
#include "sa2_capture.h"
#include "me/me_startup_prewarm.h"
#include <imgui.h>

REXCVAR_DECLARE(bool, mgr_native_reuse_scratch);
REXCVAR_DECLARE(bool, mgr_wwise_native_dsp);
REXCVAR_DEFINE_BOOL(me2_startup_prewarm, true, "ME2 cache",
                    "Show graphics preparation progress and finish prewarming before starting the game")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace {
class MgrPrewarmDialog final : public rex::ui::ImGuiDialog {
 public:
  explicit MgrPrewarmDialog(rex::ui::ImGuiDrawer* drawer) : ImGuiDialog(drawer) {}
  void OnDraw(ImGuiIO& io) override {
    const auto progress = me::native::startup::Read();
    const double now = ImGui::GetTime();
    if (started_ < 0) started_ = now;
    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(io.DisplaySize);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.025f, 0.045f, 0.065f, 1));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0);
    ImGui::Begin("##mgr-prewarm", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                 ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoInputs);
    const float width = io.DisplaySize.x * 0.76f;
    ImGui::SetCursorPos(ImVec2(io.DisplaySize.x * 0.12f, io.DisplaySize.y * 0.34f));
    ImGui::BeginGroup();
    ImGui::TextColored(ImVec4(0.2f, 0.85f, 0.95f, 1), "MASS EFFECT 2");
    ImGui::Spacing();
    ImGui::TextUnformatted("PREPARING GRAPHICS");
    ImGui::Spacing();
    if (progress.total) {
      ImGui::Text("Pipelines: %u / %u", progress.visited, progress.total);
      ImGui::ProgressBar(float(progress.visited) / float(progress.total), ImVec2(width, 22));
    } else {
      ImGui::TextUnformatted(progress.finished ? "No pipelines to prepare." : "Loading graphics cache...");
    }
    ImGui::Spacing();
    ImGui::TextUnformatted("The first launch may take longer. Please wait.");
    ImGui::Text("Elapsed: %.0f s", now - started_);
    if (progress.finished) {
      if (progress.failed || progress.missing) {
        ImGui::TextUnformatted("Some entries could not be prepared. Continuing to game...");
      } else {
        ImGui::TextUnformatted("Ready. Starting game...");
      }
    }
    ImGui::EndGroup();
    ImGui::End();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
  }
 private:
  double started_ = -1;
};
}  // namespace
#endif

#if defined(MGR_RENUT_RENDERER) && !defined(MGR_NATIVE_RENDERER) && REX_PLATFORM_SWITCH
// mgr-nx-deko (2026-10-22): the startup preparation of the deko3d build. Before the guest starts, every game shader is
// loaded and those the DKSH cache next to the NRO lacks are compiled (renut::gpu::PrewarmShaders), behind this screen,
// so no draw compiles a shader while playing.
#include <atomic>
#include <imgui.h>
#include <rex/ui/imgui_dialog.h>

REXCVAR_DEFINE_BOOL(me2_startup_prewarm, true, "ME2 cache",
                    "Show the shader preparation screen and load or compile every game shader before the game starts")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// ME2 (2026-10-27): the preparation without the screen. The game starts at once and every shader is loaded by a
// background thread (low priority, banjo_background_compile_core); a draw that needs one first loads it itself, as
// without any preparation (plume's variant and code loaders take their locks). Only with me2_startup_prewarm.
REXCVAR_DEFINE_BOOL(me2_startup_prewarm_background, true, "ME2 cache",
                    "Prepare the shaders on a background thread while the game runs, without the preparation screen")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace {
struct ShaderPrewarmState {
  std::atomic<uint32_t> done{0}, total{0}, compiled{0}, failed{0};
  std::atomic<bool> finished{false};
};
ShaderPrewarmState g_shader_prewarm;

class Me2ShaderPrewarmDialog final : public rex::ui::ImGuiDialog {
 public:
  explicit Me2ShaderPrewarmDialog(rex::ui::ImGuiDrawer* drawer) : ImGuiDialog(drawer) {}
  void OnDraw(ImGuiIO& io) override {
    const uint32_t done = g_shader_prewarm.done.load(), total = g_shader_prewarm.total.load();
    const uint32_t compiled = g_shader_prewarm.compiled.load(), failed = g_shader_prewarm.failed.load();
    const bool finished = g_shader_prewarm.finished.load();
    const double now = ImGui::GetTime();
    if (started_ < 0) started_ = now;
    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(io.DisplaySize);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.025f, 0.045f, 0.065f, 1));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0);
    ImGui::Begin("##me2-shader-prewarm", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                 ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoInputs);
    const float width = io.DisplaySize.x * 0.76f;
    ImGui::SetCursorPos(ImVec2(io.DisplaySize.x * 0.12f, io.DisplaySize.y * 0.34f));
    ImGui::BeginGroup();
    ImGui::TextColored(ImVec4(0.2f, 0.85f, 0.95f, 1), "MASS EFFECT 2");
    ImGui::Spacing();
    ImGui::TextUnformatted("PREPARING SHADERS");
    ImGui::Spacing();
    if (total) {
      ImGui::Text("Shaders: %u / %u   (compiled now: %u)", done, total, compiled);
      ImGui::ProgressBar(float(done) / float(total), ImVec2(width, 22));
    } else {
      ImGui::TextUnformatted("Loading shader cache...");
    }
    ImGui::Spacing();
    ImGui::TextUnformatted("The first launch may take longer. Please wait.");
    ImGui::Text("Elapsed: %.0f s", now - started_);
    if (finished)
      ImGui::TextUnformatted(failed ? "Some shaders could not be prepared. Starting game..." : "Ready. Starting game...");
    ImGui::EndGroup();
    ImGui::End();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
  }

 private:
  double started_ = -1;
};
}  // namespace
#endif

class Me2App : public rex::ReXApp {
 public:
  using rex::ReXApp::ReXApp;

  static std::unique_ptr<rex::ui::WindowedApp> Create(rex::ui::WindowedAppContext& ctx) {
#if defined(PORT_ME3)
    // ME3 (2026-12-10): me3.toml / me3.log; the class keeps ME2's name.
    return std::unique_ptr<Me2App>(new Me2App(ctx, "me3", PPCImageConfig));
#else
    return std::unique_ptr<Me2App>(new Me2App(ctx, "me2", PPCImageConfig));
#endif
  }

  std::string_view BuiltInConfig() const override {
#if defined(MGR_RENUT_RENDERER)
    return "sa2_renderer = \"renut\"\n"
#if defined(MGR_NATIVE_RENDERER)
           "sa2_renderer_native = false\n"
#endif
#if REX_PLATFORM_SWITCH
           "renut_gpu_backend = \"deko3d\"\n"
           // ME2 (2026-10-27): no depth lean on deko3d. The game's vertex shaders now compute gl_Position invariantly
           // (tools/deko3d_glsl.py), so a character's passes agree in depth; the lean that hid the old ~1e-5 mismatch
           // pushed the eyes through the eyelids in close-up cutscenes (Ryujinx: both fixed with 0 + invariant).
           "mgr_renut_color_depth_bias = 0\n"
           // ME2 streams packages and Textures.tfc in 128 KB reads. The inherited 256 KB
           // admission floor excluded almost all of them (12,953 reads in the recent run).
           // Retain the existing 64 MB cache cap and the read-only file restrictions.
           "sa2_io_ranges_min_kb = 128\n"
#else
           "renut_gpu_backend = \"vulkan\"\n"
#if defined(PORT_ME3)
#if defined(ME3_MEMORY_TRACE)
           "me3_memory_trace = false\n"
#endif
           // ME3 (2026-12-10, user-tested with run_me3_ab_eyes.bat): the colour draws' depth lean clamped to 1e-6 of
           // depth on the PC (default 1e-4, test-only passes twice that). The lean keeps a face's own shadow pass from
           // failing its depth by ~1e-9 (stripes); at 1e-4 it pulled eyes in front of their eyelids in close-ups
           // (Lazarus's PC build too; its Switch build sets the lean to 0 instead, above).
           "me2_renut_color_depth_bias_clamp = 0.000001\n"
#endif
#endif
#if defined(PORT_ME3)
           // ME3 (2026-12-10): ME2's Wwise / XAudio2 thread entries (82E22A90, 82FE7F48) are ME2's addresses: left
           // out until ME3's are found (they only set Switch thread priorities / cores).
           // ME3 (2026-12-13, ultimate port 552): this comment used to list me2_shared_input here too, but leaving the
           // key out kept its default (true), so ME3 always ran shared input ("[me2-input] Shared player 1" in every
           // ME3 log). The policy is now the SDK's input_single_player (MakeDeviceAssignment, the one place; the
           // me2_shared_input override in OnPreSetup below is ME2-only): every controller is guest user 0, the
           // signed-in profile, so after docking / undocking or with any single controller the pad in hand is
           // player 1 (ME3 is single-player). A me3.toml can set input_single_player = false for one player per pad.
           "input_single_player = true\n"
           "me3_prepass_umbra_cut = 0\nme3_occlusion_umbra_skip = false\n"
           // 2026-12-18: live A/B reproduced missing models; CPU answers off pending repro audit.
           "me3_occlusion_cpu = 0\nme3_occlusion_probe = false\n"
           // ME3 (2026-12-22): Lazarus's latent Umbra answers (me3_occlusion_queries.cpp), off until the PC / console A/B
           // (run_me3_umbra_latent.bat: 2 with banjo_renut_ab_target = 208). Lazarus's shipped tuning is the cvar default.
           "me3_umbra_latent = 0\nme3_umbra_retest_frames = 1\nme3_umbra_retest_occluded = 1\nme3_umbra_cpu = 0\n"
           // ME3 (2026-12-22): static prepass meshes in groups (me3_prepass_batch.cpp), off until the PC / console A/B (211).
           "me3_prepass_batch = false\n"
           // ME3 (2026-12-23): the static prepass by our own code (me3_static_prepass.cpp), PC only so far (A/B 240).
           "me3_static_prepass = false\n"
           // ME3 (2026-12-23): the main colour pass's static meshes too (me3_static_base.cpp), PC only so far (A/B 241).
           "me3_static_base = false\n"
           // ME3 (2026-12-23): the sunlight on static meshes (me3_static_light.cpp), PC only so far (A/B 242).
           "me3_static_light = false\n"
           // ME3 (2026-12-23): those lists made by a helper thread (me3_static_helper.cpp), PC only so far (A/B 247).
           "me3_static_helper = false\n"
           // ME3 (2026-12-24): that helper rests while UE3's render thread has this many ms to spare (A/B 281). 0 = never.
           "me3_static_helper_rest_ms = 0.0\n"
           // ME3 (2026-12-23): only live particles copied for the renderer (me3_particles.cpp), PC only so far (A/B 243).
           "me3_particles_live_copy = false\n"
           // ME3 (2026-12-23): effects updated on two cores (me3_particles_parallel.cpp), PC only so far (A/B 244).
           "me3_particles_parallel = false\n"
           // ... and packed for the renderer on two cores (A/B 245).
           "me3_particles_parallel_pack = false\n"
           // ME3 (2026-12-23): sprite vertices by our own code (me3_particle_verts.cpp), PC only so far (A/B 249).
           "me3_particle_verts = false\n"
           // ME3 (2026-12-23): the texture streaming update without its wait (me3_texture_update.cpp), PC only so far (A/B 250).
           "me3_texture_update = false\n"
           // ME3 (2026-12-24): fewer cache misses in the loops over actors and textures (me3_actor_updates.cpp; A/B 269, 270).
           "me3_actor_updates = false\n"
           "me3_loop_prefetch = false\n"
           // ME3 (2026-12-24): no calls for actors whose tick does nothing (me3_actor_ticks.cpp; A/B 273).
           "me3_actor_ticks = false\n"
           // ME3 (2026-12-24): removing a streamed level, references by a list per class (me3_level_unload.cpp; A/B 285).
           "me3_level_unload = false\n"
           // ME3 (2026-12-24): garbage collection, own marking (me3_gc_mark.cpp; A/B 286).
           "me3_gc_mark = false\n"
           // The walks after it from a list, and no wait for the GPU at the end (me3_gc_delete.cpp; A/B 287, 288).
           "me3_gc_list = false\nme3_gc_no_wait = false\n"
           // Collections in a row become one: seconds between two, 0 = off (me3_gc_delay.cpp; A/B 289).
           "me3_gc_min_gap_s = 0.0\nme3_gc_delay_free_mb = 64\nme3_gc_unhash = false\nme3_gc_first_pass = false\n"
           // ME3 (2026-12-24): animations decoded by our own code, pose jobs keep their memory (me3_pose_native.cpp, me3_pose_buffers.cpp; A/B 282, 283).
           "me3_pose_native = false\nme3_pose_buffers = false\n"
           // ME3 (2026-12-24): our draw thread (work/me3_perf_map/draw_thread_1224.md; A/B 274, 275, 276).
           "me3_zero_level_cards = false\nme3_kick_clean_direct = false\nme3_card_blocks = false\n"
           // ME3 (2026-12-24): waking the particle helper and setting events without losing the core or sleeping (A/B 278-280).
           "me3_particles_second_helper = false\nme3_particles_alone_us = 0\nthread_event_set_lockfree = false\n"
           // ME3 (2026-12-23): the game's occlusion reads never wait for the GPU (me3_occlusion_queries.cpp), PC only so far (A/B 255).
           "me3_occlusion_no_wait = false\n"
           // ME3 (2026-12-23): UE3's one-colour vertex stream reaches every vertex (render/draw.cpp; London rocks flickered).
           "me3_renut_one_vertex_streams = true\n"
           // ... and the main colour pass's (me3_base_batch.cpp), off until the PC / console A/B (219).
           "me3_base_batch = false\n"
           "me3_base_batch_textures = false\n"
           "me3_base_batch_textures2 = false\n"  // the third list, 829D5278 (235)
           // ... and copies of one mesh in a prepass group in one draw call (backend/queued.cpp), off until the A/B (222).
           "me3_object_table = false\n"  // ME3 (2026-12-23): me3_object_table.cpp, off until the console A/B (238)
           "me3_instancing = false\n"
           "me3_instancing_base = false\n"
           "me3_occlusion_worker = true\nme3_occlusion_strict = true\n"
           "me3_occlusion_cell_conservative = true\n"
           "me3_occlusion_geometry_guard = true\n"
           "me3_occlusion_economy = true\nme3_occlusion_audit = false\n"
           "me3_occlusion_early = true\nme3_occlusion_late_lod = true\n"
           "me3_occlusion_raster_w = 160\nme3_occlusion_raster_h = 90\n"
           "me3_occlusion_raster_tris = 3000\nme3_occlusion_raster_min_px = 64.0\n"
           "me3_occlusion_raster_min_px_per_tri = 2.0\nme3_occlusion_raster_bias = 0.05\n"
           "me3_ring_short_draw = false\n"
           "me3_ring_relaxed_wake = false\nme3_native_setters = false\nme3_native_mesh_params = false\nme3_native_umbra_tests = false\nme3_native_material = false\nme3_constants_skip_same = false\nme3_blocks_skip_same = false\n"
           "me3_register_cache = false\nme3_register_cache_verify = true\n"
           "me3_validate_root = true\nme3_module_errors = true\nme3_stfs_eof = true\n"
           "audio_output_gain = 2.0\n"  // 2026-12-24, port 933: +6 dB, the tester found the sound too quiet
           "me3_physical_one_lock = true\n"
           "me3_snan_copies = false\n"
           "me3_commit_first_touch = true\n"      // 2026-12-19, port 960
           "input_lr_dpad_menus = false\n"        // 2026-12-19, port 715: L+R+D-pad is ME3's squad orders
           "me3_deko3d_command_slack = true\n"
           "me3_ring_wait_inflight = true\n"
           "xma_frame_guard = true\n"
           "me3_offline_ui_cancel = false\n"
           "me3_connection_ready_timeout_ms = 10000\n"
           // ME3 (2026-12-24): name searches of a start, the texture wait of a load (me3_loading.cpp, me3_perf_map/loading_1224.md).
           "me3_export_index = true\nme3_native_index = true\n"
           "me3_texture_wait_ms = 2\nme3_texture_wait_frame_ms = 100\n"
           "me3_hide_communicating = false\n"
           "me3_offline_menu = false\n"
           "me3_motion_blur_shader_disable = true\n"
           "me3_hold_nongame_draws = 1\n"  // 2026-12-18: relay / other Bink movies were held as empty frames (3 s freeze)
#if REX_PLATFORM_SWITCH
           "me3_pause_hide_online = true\n"
#else
           "me3_pause_hide_online = false\n"
#endif
#if REX_PLATFORM_SWITCH
           "banjo_renut_heap_walk_every = 0\n"
           // ME3 (2026-12-23, hitches in the B83 play session; work/me3_perf_map/hitches_1223.md): new textures spread
           // over frames (4 MB, ~11 ms of our draw thread, a frame), compiled shaders packed in RAM, the PC's
           // pipelines built ahead.
           "me2_renut_upload_budget_kb = 4096\nme2_renut_upload_stream_min_kb = 64\nme3_upload_stream_always_kb = 16\n"
           "me3_dksh_ram = true\nme3_pipeline_seed = \"pipeline_seed.bin\"\n"
           "me3_title_hd = true\nme3_title_hd_height = 480\n"  // 2026-12-18: main-menu scene at 480p at least (sa2_render_height_* is 360)
           "me3_switch_button_icons = true\n"
           "input_rumble_async = true\n"  // 2026-12-24: the vibration request off the game thread (0.18 ms in B89's fights)
           "me3_interrupt_paragon_colour = true\n"  // 2026-12-22: ZL keeps letters + glow (was one flat cyan)
           "me3_switch_start_prompt = true\n"
           "me3_switch_controller_label = true\n"
           "switch_map_fallback = true\n"        // 2026-12-23, port 56: B86's black screen (a refused memory map)
           "me3_thread_retry = true\nme3_ring_stalls = true\n"
           // ME3 (2026-12-14, B41 combined build): the perf items that passed their checks are on by default on the
           // Switch: #754 native constants (PC 38/40), native LZX (PC 39), compare8 (14,066 ARM64 cases), the six-channel
           // audio peak (B37: Wwise CPU 44.5 -> 35.2 %), the light-head prefetch (a prefetch only). The early-submit
           // kick stays off (B35: neutral).
           "me3_native_constants = true\nme3_native_lzx = true\nme3_lzx_fast = true\n"
           // ME3 (2026-12-24): the console's slow startup opens and the many small reads (work/me3_perf_map/reads_1224.md).
           "filesystem_pack_window_kb = 256\nfilesystem_name_index = true\n"
           "me3_shader_prep_direct = true\nme3_shader_prep_priority = 62\n"
           // The next 256 KB of a file read on and on, fetched while the game works on the current ones (same note).
           "sa2_io_readahead = true\nsa2_io_readahead_start = 2\n"
           "sa2_io_readahead_kb = 256\nsa2_io_readahead_max_kb = 256\n"
           "me3_delta_fold40 = false\n"
           "me3_delta_multiload = false\n"
           "me3_delta_compare8 = true\nme3_occlusion_queries_kick = false\n"
           "me3_audio_peak_neon = true\nme3_light_head_prefetch = true\n"
#else
           "me3_native_constants = false\nme3_native_lzx = false\nme3_lzx_fast = true\n"
           "me3_switch_start_prompt = false\n"
#endif
           "input_xbox_layout = true\nlicense_mask = 0xFFFFFFFF\n"
           "sa2_renut_msaa = 0\nswitch_profile_report = true\nswitch_profile_stacks = false\n"
           // B45: selective comparison and the independent B43 shadow test are both opt-in.
           "me3_delta_selective = false\n"
           // B46 (2026-12-14): the interlocked loops as one exclusive pair (Switch only; A/B 193) and the capture pool's
           // batch lists in separate lines (A/B 194): opt-in until the console A/B.
           "me3_interlocked = false\nme3_capture_pool_split = false\n"
           "me3_copy_locals = false\n"
           "me3_stack_vectors = false\n"
#if defined(ME3_MEMORY_TRAIL)
           "me3_memory_trail = false\nme3_memory_trail_judge = true\n"
           "me3_memory_trail_ahead = 1500\nme3_memory_trail_budget = 256\n"
#endif
           "me2_renut_watch_chunks = false\n"
           "me2_renut_watch_verify = false\nme2_renut_watch_raw = false\n"
           // ME3 (2026-12-12, user-tested with run_me3_renderdoc_nofixed16.bat): no -32...32 range (+5 bias) on
           // resolves of 16-bit fixed targets. Capture me3_frame1319: the 320x180 motion-blur chain resolves with bias
           // 0 and reads back with fetch adjust 0, so the +5 (Dishonored's chain used bias -5) made every copy x32 and
           // the SNORM image clamped to white: white haze over the scene while the camera turned.
           "me2_renut_fixed16_resolve_range = false\n"
           // UE3's colour-grading LUT target (Dunwall: 32x16) must not be scaled with the scene.
           "renut_unscaled_max_size = 32\n"
           // ME3 (2026-12-22, from the Dunwall port; work/ui_sharpness_1222.md): the HUD / menus stay at 720p over a
           // lower scene. A final-pass starter that was dropped (its pass went on to another target) is learned again
           // after 1 frame (16 at most after many drops), not 60 (960): the UI was at the scene's resolution meanwhile.
           "me2_renut_ui_starter_relearn_frames = 1\n"
           // ME3's Bink pixel shader is Dunwall's (82C1EB5CB44C4911: Y, Cr, Cb textures): movies start the final pass
           // at its own resolution instead of the scene's + upscale. ME2's (6056A9EA495B443E) is not in ME3.
           "me2_renut_ui_native_starters = \"82C1EB5CB44C4911\"\n"
           // ME3 (2026-12-12, ultimate base port 59, the base's rumble default): the game's vibration reaches the
           // controllers. The SDK's input_rumble is off (ME2 turns it on in its profile tomls; ME3 has none), so ME3
           // sent only zero vibration; the Switch driver already plays the two motors as HD rumble, and SDL / XInput
           // pass it on, on the PC. A sa2.toml can still set input_rumble = false.
           "input_rumble = true\n"
           "input_p1_a = \"A\"\ninput_p1_b = \"B\"\ninput_p2_a = \"A\"\ninput_p2_b = \"B\"\n"
           "sa2_render_height_handheld = 360\nsa2_render_height_docked = 360\n";
#else
           "input_xbox_layout = true\nme2_shared_input = true\nlicense_mask = 0xFFFFFFFF\n"
           "sa2_renut_msaa = 0\nswitch_profile_report = true\nswitch_profile_stacks = false\n"
           // ME2 (2026-10-26): Wwise's audio thread (entry 82E22A90; the game asks for it above normal, which the
           // Switch dropped) one step above the other guest threads (0x3B), so loads and the game thread no longer
           // starve it (audio cut-outs = frames without data in rex_profile.log). It blocks between audio frames.
           // 2026-11-07 (console-tested): Wwise (82E22A90) and the XAudio2 mixer thread (82FE7F48) at 0x2B, above
           // Renut's render thread (0x2C) on the audio cores 1-2: in a fight up to a death Wwise kept 1.9 buffers
           // queued (was 1.35, 69 whole-mix dropouts at 0x3A/0x39). Both block between audio frames.
           "switch_guest_thread_priority = \"82E22A90:2B,82FE7F48:2B\"\n"
           // 2026-10-26: Wwise's sound engine thread onto core 3 when the NSP forwarder allows it
           // (switch_audio_core_mask, sdk system/xthread.cpp); without the forwarder nothing changes.
           "switch_audio_guest_entries = \"82E22A90,82FE7F48\"\n"
           // 2026-10-26 (the user's choice): A and B as the Switch names them in the game (the Switch's A acts as
           // the 360's A: confirm / use), X and Y stay by position. Only the game's input; the port's own menu keeps
           // input_xbox_layout. The on-screen legend still shows the 360's letters.
           "input_p1_a = \"A\"\ninput_p1_b = \"B\"\ninput_p2_a = \"A\"\ninput_p2_b = \"B\"\n"
           "sa2_render_height_handheld = 360\nsa2_render_height_docked = 360\n";
#endif  // PORT_ME3
#elif REX_PLATFORM_SWITCH
    // Performance baseline; explicit mgr.toml values still override these.
    return "sa2_renderer_native = true\ninput_xbox_layout = true\n"
           "sa2_render_height_handheld = 360\nsa2_render_height_docked = 360\n";
#else
    return {};
#endif
  }

  // The runtime defaults to no GPU plugin: select ReXGlue's Xenos implementation (emulated GPU, the reference of
  // porting-guide.md section 4), keeping an explicit command-line or config-file choice.
  void OnPostInitLogging() override {
#if defined(MGR_NATIVE_RENDERER) || defined(MGR_RENUT_RENDERER)
    sa2::enh::Resolve();
#endif
#if defined(MGR_RENUT_RENDERER)
    REXLOG_INFO("[me2-deko] ME2 reNut D3D renderer (from mgr-nx-deko v0.2.2); built {} {}",
                __DATE__, __TIME__);
    // me2-nx-deko (2026-11-04): __DATE__ / __TIME__ above are this file's compile time, which an incremental build keeps
    // (two NROs of 11-04 both said 21:28:58). The Switch build script writes me2_build_stamp.h before every build.
#if __has_include("me2_build_stamp.h")
#include "me2_build_stamp.h"
    REXLOG_INFO("[me2-deko] build stamp {}", ME2_BUILD_STAMP);
#else
    REXLOG_INFO("[me2-deko] build stamp: none (not a Switch script build)");
#endif
#endif
#if !REX_PLATFORM_SWITCH
    if (!rex::cvar::HasNonDefaultValue("gpu_plugin")) {
      rex::cvar::SetFlagByName("gpu_plugin", "xenos");
    }
#endif
#if defined(MGR_NATIVE_RENDERER)
    // Which of the renderer's switchable enhancements run (own key + group master), before any guest thread exists.
    REXLOG_INFO("[mgr-full] full-codegen-20261016 built {} {} scratch={} wwise_dsp={}",
                __DATE__, __TIME__, REXCVAR_GET(mgr_native_reuse_scratch),
                REXCVAR_GET(mgr_wwise_native_dsp));
    REXLOG_INFO("[mgr-fix] branch-renderer-20261016: verified dispatcher repair, restart16 and constant history");
    REXLOG_INFO("[mgr-direct] hotpaths-mgr-20261017: wide indices, fused vertex repack, bounded EDRAM scratch; direct-mgr-20261016 retained");
    REXLOG_INFO("[mgr-shadow] shadows-mgr-20261017: guarded MGR shadow geometry toggle; default off");
    REXLOG_INFO("[mgr-full] render heights handheld={} docked={} (explicit mgr.toml values override defaults)",
                rex::cvar::Query<int32_t>("sa2_render_height_handheld"),
                rex::cvar::Query<int32_t>("sa2_render_height_docked"));
#endif
  }

#if defined(MGR_NATIVE_RENDERER)
  void OnCreateDialogs(rex::ui::ImGuiDrawer* drawer) override {
#if defined(MGR_RENUT_RENDERER)
    if (banjo::renut_gpu::Active()) return;
#endif
    if (me::native::Enabled() && REXCVAR_GET(mgr_startup_prewarm) &&
        rex::cvar::Query<bool>("sa2_native_pipelines_prewarm")) {
      prewarm_dialog_ = std::make_unique<MgrPrewarmDialog>(drawer);
    }
  }

  void LaunchModule() override {
    if (prewarm_dialog_) {
      REXLOG_INFO("[mgr-prewarm] Preparing graphics before guest launch");
      me::native::startup::Request();
      window()->RequestPresenterUIPaintFromUIThread();
      // Completion must not depend on drawing: a minimized window does not
      // paint, but still needs to launch the game after preparation finishes.
      prewarm_monitor_ = std::thread([this] {
        while (!prewarm_stop_.load(std::memory_order_acquire)) {
          const auto progress = me::native::startup::Read();
          if (!progress.finished) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            continue;
          }
          const int ticks = (progress.failed || progress.missing) ? 60 : 10;
          for (int i = 0; i < ticks; ++i) {
            if (prewarm_stop_.load(std::memory_order_acquire)) return;
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
          }
          app_context().CallInUIThreadDeferred([this, progress] {
            if (closing_) return;
            REXLOG_INFO("[mgr-prewarm] Startup ready: {}/{} visited, {} prepared, {} missing, {} other settings, {} failed; launching game",
                        progress.visited, progress.total, progress.prepared, progress.missing,
                        progress.other, progress.failed);
            prewarm_dialog_.reset();
            ReXApp::LaunchModule();
          });
          return;
        }
      });
      return;
    }
    ReXApp::LaunchModule();
  }

  bool OnWindowCloseRequested() override {
    closing_ = true;
    prewarm_stop_.store(true, std::memory_order_release);
    return true;
  }
#endif

  // Stage 4: with sa2_renderer_native = true the graphics system is the app's native Vulkan renderer (src/me), and the
  // emulated Xenos GPU plugin is not loaded (ReXApp only loads it when config.graphics is empty).
  void OnPreSetup(rex::RuntimeConfig& config) override {
#if defined(PORT_ME3)
    rex::ppc::preserve_snan_copies = REXCVAR_GET(me3_snan_copies);
#if defined(__SWITCH__)
    g_rex_commit_first_touch = REXCVAR_GET(me3_commit_first_touch) ? 1u : 0u;  // port 960
#endif
#endif
#if defined(MGR_RENUT_RENDERER) && !defined(MGR_NATIVE_RENDERER)
    // Handheld: the official GPU 460.8 MHz profile (+ memory 1600 with sa2_switch_ram_1600); sa2_gpu_boost.cpp.
    // Before 2026-10-26 the ME2 build never asked for it and the console ran its GPU at 307.2 MHz.
    sa2::enh::ApplyGpuBoost();
#endif
#if REX_PLATFORM_SWITCH
    RexSwitchPerfExclusiveCore(REXCVAR_GET(me2_exclusive_core));
    REXLOG_INFO("[me2] exclusive core setting {} (applied by the profiler report)", REXCVAR_GET(me2_exclusive_core));
#endif
    // MGR is single-player and only guest user 0 has a signed-in profile.
    // With slot assignment an attached Joy-Con reserves user 0, and Start on
    // a Bluetooth pad selects a user that cannot finish the sign-in flow.
    config.input_factory = [](bool tool_mode) -> std::unique_ptr<rex::system::IInputSystem> {
      auto input = rex::input::CreateDefaultInputSystem(tool_mode);
#if !defined(PORT_ME3)
      if (REXCVAR_GET(me2_shared_input)) {
        input->SetDeviceAssignment(std::make_unique<rex::input::SharedAssignment>());
        REXLOG_INFO("[me2-input] Shared player 1: all controllers use the signed-in profile");
      }
#else
      // ME3 (2026-12-13, ultimate port 552): no second policy here. CreateDefaultInputSystem already chose it from
      // input_single_player (on in BuiltInConfig above; "[input] input_single_player" in the log), so ME3 sets it in
      // one place and a me3.toml's input_single_player = false is not overridden. me2_shared_input does nothing in ME3.
#endif
      return input;
    };
#if defined(MGR_RENUT_RENDERER)
    if (banjo::renut_gpu::Active()) {
      renut::gpu::ConfigureRuntime(config);
      REXLOG_INFO("graphics: ME2 Direct3D through reNut/plume (no PM4 ring or EDRAM model)");
      return;
    }
#endif
#if defined(MGR_NATIVE_RENDERER)
    if (me::native::Enabled()) {
      config.graphics = me::native::CreateGraphicsSystem();
      REXLOG_INFO("graphics: native Vulkan renderer (PM4 ring)");
    }
#endif
  }

#if defined(MGR_RENUT_RENDERER)
#if defined(MGR_RENUT_RENDERER) && !defined(MGR_NATIVE_RENDERER) && REX_PLATFORM_SWITCH
  void OnCreateDialogs(rex::ui::ImGuiDrawer* drawer) override {
    if (banjo::renut_gpu::Active() && REXCVAR_GET(me2_startup_prewarm) && !REXCVAR_GET(me2_startup_prewarm_background))
      prewarm_dialog_ = std::make_unique<Me2ShaderPrewarmDialog>(drawer);
  }

  // The guest starts once every shader is prepared; the preparation runs on its own thread (the UI thread keeps
  // drawing the screen), and its end does not depend on drawing.
  void LaunchModule() override {
    if (!prewarm_dialog_) {
      if (banjo::renut_gpu::Active() && REXCVAR_GET(me2_startup_prewarm) &&
          REXCVAR_GET(me2_startup_prewarm_background)) {
        prewarm_worker_ = std::thread([] {
          banjo::renut_gpu::OnBackgroundThreadStart("shader preparation (background)");
          const auto t0 = std::chrono::steady_clock::now();
          uint32_t total = 0, compiled = 0, failed = 0, done = 0;
          renut::gpu::PrewarmShaders([&](uint32_t d, uint32_t n, uint32_t c, uint32_t f) {
            done = d, total = n, compiled = c, failed = f;
          });
          REXLOG_INFO("[mgr-prewarm] background preparation: {} of {} shaders in {:.1f} s, {} compiled now, {} failed",
                      done, total,
                      std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(), compiled, failed);
        });
      }
      ReXApp::LaunchModule();
      return;
    }
    REXLOG_INFO("[mgr-prewarm] Preparing shaders before guest launch");
    window()->RequestPresenterUIPaintFromUIThread();
    prewarm_worker_ = std::thread([this] {
      renut::gpu::PrewarmShaders([](uint32_t done, uint32_t total, uint32_t compiled, uint32_t failed) {
        g_shader_prewarm.total.store(total);
        g_shader_prewarm.compiled.store(compiled);
        g_shader_prewarm.failed.store(failed);
        g_shader_prewarm.done.store(done);
      });
      g_shader_prewarm.finished.store(true);
      for (int i = 0; i < 10; ++i) {
        if (prewarm_stop_.load(std::memory_order_acquire)) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
      }
      app_context().CallInUIThreadDeferred([this] {
        if (closing_) return;
        REXLOG_INFO("[mgr-prewarm] Shaders ready: {} of {}, {} compiled now, {} failed; launching game",
                    g_shader_prewarm.done.load(), g_shader_prewarm.total.load(), g_shader_prewarm.compiled.load(),
                    g_shader_prewarm.failed.load());
        prewarm_dialog_.reset();
        ReXApp::LaunchModule();
      });
    });
  }

  bool OnWindowCloseRequested() override {
    closing_ = true;
    prewarm_stop_.store(true, std::memory_order_release);
    return true;
  }
#endif

  std::unique_ptr<rex::ui::ImmediateDrawer> OnCreateImmediateDrawer() override {
    if (banjo::renut_gpu::Active()) return renut::gpu::CreateOverlayDrawer();
    return ReXApp::OnCreateImmediateDrawer();
  }

  void OnWindowPixelSizeChanged(uint32_t width, uint32_t height) override {
    ReXApp::OnWindowPixelSizeChanged(width, height);
    if (banjo::renut_gpu::Active()) renut::gpu::OnWindowResized();
  }

  std::optional<rex::PathConfig> OnFinalizePaths(const rex::PathConfig& defaults,
      std::function<void(rex::PathConfig)> resume) override {
    if (banjo::renut_gpu::Active() &&
        !renut::gpu::StartRenderer(app_context(), [this] { return imgui_drawer(); })) {
      throw std::runtime_error("ME2: failed to start the reNut graphics backend");
    }
    return ReXApp::OnFinalizePaths(defaults, std::move(resume));
  }
#endif

  // Go/no-go measurements (MGR-PORT-PLAN.md, stage 3): --perf_log_csv=<file> writes one CSV row per presented frame
  // (draw_calls, fps, frame_time_us, vertices_processed, ...), counted by the emulated GPU. The SDK defines the cvar
  // and the writer (core/perf/counter.cpp) but nothing opens the file, so the app does. Only in builds with
  // REXGLUE_ENABLE_PERF_COUNTERS (every configuration but Release).
  void OnPostSetup() override {
    // 2026-11-01: saves in the Switch's save data of the user picked at launch (HOME-menu forwarder), before the game
    // first looks for them.
    me2::switch_save::Setup(runtime());
#if defined(PORT_ME3)
    // ME3 (2026-12-18): me3_language sets user_language first (the ME2 import below reads it for the Latin first name).
    me3::language::Apply();
#endif
    // 2026-11-02: a pending ME1 import (prepared before the last exit) becomes this start's launch data.
    me2::me1_import::Startup(runtime());
    // 2026-11-03: gyro aiming choices made in Options -> Controller (me2_gyro_menu.cpp), over the toml's values.
#if !defined(PORT_ME3)  // ME3: me2_gyro_menu.cpp hooks ME2's Options rows; not built for ME3
    me2::gyro_menu::Load();
#elif REX_PLATFORM_SWITCH || REX_PLATFORM_WIN32
    me3::gyro::Load(runtime());
#endif
#if defined(PORT_ME3) && (REX_PLATFORM_SWITCH || REX_PLATFORM_WIN32)
    me3::postprocess::LoadMenuChoices(runtime());
#endif
#if defined(PORT_ME3)
    // ME3 (2026-12-10): DLC packages (STFS: LIVE / PIRS / CON files) from dlc/ next to the executable (or
    // sa2_dlc_dir), installed into the content store before the game enumerates its marketplace content.
    sa2::dlc::InstallPackages(runtime());
#endif
#if defined(MGR_NATIVE_RENDERER) || defined(MGR_RENUT_RENDERER)
    sa2::enh::StartReport();
    sa2::render::RegisterKeys();
#if defined(ME3_MEMORY_TRACE)
    Me3TraceSetup();
#endif
#endif
#if defined(MGR_RENUT_RENDERER)
    if (banjo::renut_gpu::Active()) {
      sa2::capture::StartWithSource([](rex::ui::RawImage& image) {
        return renut::gpu::CaptureFrame(image);
      });
    }
#endif
#if defined(PORT_ME3) && defined(MGR_RENUT_RENDERER)
    // ME3 (2026-12-10, from the Dunwall tree): the debug overlay's (F3 / L+R+up) "Guest: N FPS" line. Nothing gave it a
    // source, so the window opened empty. Renut's frame statistics count one game frame per D3DDevice_Swap; the figure
    // comes from the newest quarter second of the frame history (the snapshot's own fps is renewed once a second).
    SetGuestFrameStats([] {
      const renut::frame_stats::Snapshot snap = renut::frame_stats::Get();
      rex::ui::FrameStats stats;
      stats.fps = snap.fps;
      stats.frame_time_ms = snap.frame_ms;
      if (snap.history_count > 0) {
        double sum_ms = 0.0;
        int frames = 0;
        for (int i = snap.history_count - 1; i >= 0 && sum_ms < 250.0; --i, ++frames)
          sum_ms += snap.history[i];
        if (sum_ms > 0.0) {
          stats.fps = frames * 1000.0 / sum_ms;
          stats.frame_time_ms = sum_ms / frames;
        }
      }
      stats.frame_count = stats.fps > 0.0 ? 1 : 0;
      stats.worst_ms = snap.worst_ms;
      stats.cpu_ms = snap.cpu_ms;
      if (snap.gpu_known)
        stats.gpu_ms = snap.gpu_ms;
      if (snap.render_thread_known)
        stats.render_thread_ms = snap.render_thread_ms;
      stats.frame_history_ms.assign(snap.history, snap.history + snap.history_count);
      return stats;
    });
#endif
#if defined(MGR_NATIVE_RENDERER)
    #if !REX_PLATFORM_SWITCH
    rex::ui::RegisterBind("bind_mgr_fps_test", "F10", "Toggle the MGR 30 FPS speed test", [] {
      const int next = rex::cvar::Query<int32_t>("mgr_fps_limit") == 30 ? 0 : 30;
      rex::cvar::SetFlagByName("mgr_fps_limit", std::to_string(next));
      REXLOG_INFO("[mgr-bench] FPS cap changed to {} (0 = game default; guest clock unchanged)", next);
    });
    #endif
#if defined(MGR_RENUT_RENDERER)
    if (!banjo::renut_gpu::Active())
#endif
    sa2::capture::Start([this]() -> rex::ui::Presenter* {
      const auto* rt = runtime();
      const auto* graphics = rt ? rt->graphics_system() : nullptr;
      return graphics ? graphics->presenter() : nullptr;
    });
#endif
#if REX_PLATFORM_SWITCH
    // ME2 (2026-10-27): the PGO-instrumented build (ME2_PGO=generate) saves its counts to pgo/ every 2 minutes
    // (nothing in other builds).
    sa2::pgo::Start();
#endif
    const auto path = rex::cvar::Query<std::string>("perf_log_csv");
    if (path.empty()) {
      return;
    }
#if defined(REXGLUE_ENABLE_PERF_COUNTERS)
    rex::perf::SetCsvLogPath(path);
    REXLOG_INFO("perf: per-frame counters written to {}", path);
#else
    REXLOG_WARN("perf: perf_log_csv ignored, this build has no perf counters (Release)");
#endif
  }

#if REX_PLATFORM_SWITCH
  // ME2 (2026-10-27): the PGO-instrumented build saves its counts when the game loses focus (HOME menu): it is often
  // closed from there without exiting.
  void OnWindowFocusChanged(bool focused) override {
    if (!focused) sa2::pgo::DumpNow();
    if (!focused) rex::system::xam::FlushProfileSettings();
    if (!focused) me2::switch_save::CommitPending();
  }
#endif

  void OnShutdown() override {
#if defined(ME3_MEMORY_TRAIL)
    me3_trail::Shutdown();
#endif
    rex::system::xam::FlushProfileSettings();
    me2::switch_save::Shutdown();
#if REX_PLATFORM_SWITCH
    sa2::pgo::Stop();
#endif
#if defined(MGR_RENUT_RENDERER) && !defined(MGR_NATIVE_RENDERER) && REX_PLATFORM_SWITCH
    // The background preparation uses the device: it stops (after its current shader) before the renderer goes.
    renut::gpu::CancelShaderPrewarm();
    if (prewarm_worker_.joinable()) prewarm_worker_.join();
#endif
#if defined(MGR_RENUT_RENDERER)
    sa2::capture::Stop();
    if (banjo::renut_gpu::Active()) renut::gpu::ShutdownRenderer();
#endif
#if defined(MGR_RENUT_RENDERER) && !defined(MGR_NATIVE_RENDERER) && REX_PLATFORM_SWITCH
    closing_ = true;
    prewarm_stop_.store(true, std::memory_order_release);
    if (prewarm_worker_.joinable()) prewarm_worker_.join();
    prewarm_dialog_.reset();
#endif
#if defined(MGR_NATIVE_RENDERER)
    closing_ = true;
    prewarm_stop_.store(true, std::memory_order_release);
    if (prewarm_monitor_.joinable()) prewarm_monitor_.join();
    prewarm_dialog_.reset();
    sa2::capture::Stop();
#endif
  }

  // Without --game_data_root, look for game_root/ or assets/game_root/ next to the executable or in a parent folder.
  void OnConfigurePaths(rex::PathConfig& paths) override {
    FindGameRoot(paths);
#if defined(PORT_ME3)
    // ME3 (2026-12-10): without --update_data_root, the title update's folder beside the game data (update/ next to
    // game_root/) is mounted as update:. TU6 reads UPDATE:\BIOGame\DLC\DLC_UPD_Patch02\CookedXenon\Default.sfar at
    // start, and the game closed silently without it (first PC run, 2026-12-10).
    std::error_code ec;
    if (paths.update_data_root.empty() && !paths.game_data_root.empty()) {
      const auto update = paths.game_data_root.parent_path() / "update";
      if (std::filesystem::is_directory(update / "biogame", ec) || std::filesystem::is_directory(update / "BIOGame", ec)) {
        paths.update_data_root = update;
        REXLOG_INFO("[me3] title update folder {} mounted as update: (no update_data_root given)", update.string());
      }
    }
    if (paths.update_data_root.empty())
      REXLOG_WARN("[me3] no title update folder: TU6's Patch02 archive will be missing (set update_data_root)");
#endif
  }

  void FindGameRoot(rex::PathConfig& paths) {
    if (!paths.game_data_root.empty()) {
      return;
    }
    std::error_code ec;
    const auto folder = rex::filesystem::GetExecutableFolder();
    if (folder.empty()) {
      return;
    }
    for (auto candidate = folder; !candidate.empty(); candidate = candidate.parent_path()) {
      for (const auto& sub : {std::filesystem::path("game_root"),
                              std::filesystem::path("assets") / "game_root"}) {
        // ME3 (2026-12-13): or only its asset pack (tools/build_asset_pack.py: game_root.nxpack(.N) + .nxidx next to
        // the folder or inside it), so an SD card can hold the pack without the 4,014 loose files.
        if (std::filesystem::is_regular_file(candidate / sub / "default.xex", ec) ||
            rex::filesystem::PackDevice::Exists(candidate / sub)) {
          paths.game_data_root = candidate / sub;
          return;
        }
      }
      if (candidate == candidate.parent_path()) {
        break;
      }
    }
  }

#if defined(MGR_RENUT_RENDERER) && !defined(MGR_NATIVE_RENDERER) && REX_PLATFORM_SWITCH
 private:
  std::unique_ptr<Me2ShaderPrewarmDialog> prewarm_dialog_;
  std::thread prewarm_worker_;
  std::atomic<bool> prewarm_stop_{false};
  bool closing_ = false;
#endif
#if defined(MGR_NATIVE_RENDERER)
 private:
  std::unique_ptr<MgrPrewarmDialog> prewarm_dialog_;
  std::thread prewarm_monitor_;
  std::atomic<bool> prewarm_stop_{false};
  bool closing_ = false;
#endif
};

REX_DEFINE_APP(me2, Me2App::Create)
