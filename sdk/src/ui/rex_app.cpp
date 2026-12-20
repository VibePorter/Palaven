/**
 * @file        ui/rex_app.cpp
 * @brief       ReXApp implementation - compiled as part of the consumer executable
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/rex_app.h>

#include <cstdlib>

#include <rex/assert.h>
#include <rex/cvar.h>
#include <rex/ui/flags.h>
#include <rex/kernel/crt/heap.h>
#include <rex/filesystem.h>
#include <rex/filesystem/devices/pack_device.h>
#include <rex/filesystem/vfs.h>
#include <rex/logging/sink.h>
#include <rex/logging.h>
#include <rex/ui/overlay/achievement_toast.h>
#include <rex/ui/overlay/achievements_overlay.h>
#include <rex/ui/overlay/console_overlay.h>
#include <rex/ui/overlay/debug_overlay.h>
#include <rex/ui/overlay/settings_overlay.h>
#include <rex/audio/audio_system.h>
#if REX_PLATFORM_SWITCH
#include <rex/audio/switch/switch_audio_system.h>
#else
#include <rex/audio/sdl/sdl_audio_system.h>
#endif
#include <rex/input/input_system.h>
#include <rex/kernel/init.h>
#include <rex/string/numeric.h>
#include <rex/system.h>
#include <rex/system/achievement_manager.h>
#include <rex/system/gpu_plugin.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xthread.h>
#include <rex/ui/graphics_provider.h>
#include <rex/ui/keybinds.h>
#include <rex/version.h>

#if REX_PLATFORM_SWITCH
#include <cstdio>
#include <rex/ui/switch_imgui_input.h>
// Only the syscall header: switch.h drags typedefs that collide with rex.
extern "C" {
#include <switch/types.h>
// libnx runtime internals used by the Switch exit in OnClosing.
extern u32 __nx_applet_exit_mode;
NX_NORETURN void __libnx_exit(int rc);
void RexSwitchNeonProbe(void);
void RexSwitchRedirectStderr(void);  // switch_crash_hooks.c
// port 159: the HOME menu's close is held (appletLockExit) until the app's shutdown has run.
Result appletLockExit(void);
Result appletUnlockExit(void);
}
#endif

#include <fmt/format.h>
#include <imgui.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string_view>
#include <thread>

// 2026-10-27 (ME2 port, user): the developer overlays off for players: the debug overlay (F3), the settings menu (F4),
// the log console (`) and the achievements overlay (F7) and toasts. On the Switch L+R + d-pad up / right / down / left
// sends those keys (switch_input_driver.cpp DispatchMenuShortcuts): the binds check the flag at each press.
// Dunwall (2026-12-04): the achievement toasts are no longer part of it (ui_achievement_toasts below).
// ME3 (2026-12-12, ultimate base port 159, fnxf_xiii): closing from the HOME menu runs the app's own shutdown
// (OnShutdown: the renderer stops its threads, waits for the GPU's queued work and saves its caches' last batch) on a
// thread of its own, waited for at most 3 s, before the hard exit. The close is held until then (appletLockExit after
// the config is read; Horizon still ends the process 15 s after the request). Off: the hard exit at once, as before.
REXCVAR_DEFINE_BOOL(banjo_switch_close_shutdown, false, "GPU",
                    "Switch: closing from HOME runs the app's shutdown (at most 3 s: GPU work finished, caches "
                    "saved) before the process ends")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_BOOL(ui_dev_overlays, true, "UI",
                    "Debug overlay (F3), settings menu (F4), log console and achievements overlay "
                    "(Switch: L+R + d-pad); false = none of them")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

// Dunwall (2026-12-04, user): the "Achievement Unlocked" pop-up on its own, also when ui_dev_overlays is off (the
// players' settings). The dialog exists only while a pop-up is shown (created at the unlock, deleted ~1.5 s after the
// last one has faded), so nothing is drawn through ImGui the rest of the time.
REXCVAR_DEFINE_BOOL(ui_achievement_toasts, true, "UI",
                    "Achievement unlock pop-ups (independent of ui_dev_overlays)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(ui_achievement_toast_test, 0, "UI",
                     "Test: show the pop-up of this achievement id once at start-up, without unlocking it (0 = off)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_STRING(gpu_plugin, "", "GPU",
                      "GPU emulation plugin to load at startup (e.g. 'xenos'); empty disables "
                      "GPU emulation")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

// ME3 (2026-12-12, ultimate base port 193): sdk/src/core/cvar.cpp, the config parse failures (file and built-in
// defaults). Declared here, not in rex/cvar.h: that header is in every generated file's include chain.
namespace rex::cvar {
const std::string& LastConfigError();
}  // namespace rex::cvar

namespace rex {

// --- ReXApp ---

ReXApp::~ReXApp() = default;

ReXApp::ReXApp(ui::WindowedAppContext& ctx, std::string_view name, PPCImageInfo ppc_info,
               std::string_view usage)
    : WindowedApp(ctx, name, usage), ppc_info_(ppc_info) {}

std::unique_ptr<ui::ImGuiDialog> ReXApp::CreateAchievementsOverlay() {
  if (!runtime_ || !runtime_->kernel_state() || !imgui_drawer_ || !immediate_drawer_) {
    return nullptr;
  }
  return std::make_unique<ui::AchievementsOverlayDialog>(
      imgui_drawer_.get(), immediate_drawer_.get(), runtime_.get(), &achievements());
}

std::unique_ptr<ui::AchievementNotificationDialog> ReXApp::CreateAchievementNotificationDialog() {
  if (!imgui_drawer_ || !immediate_drawer_ || !runtime_) {
    return nullptr;
  }
  return std::make_unique<ui::AchievementToastDialog>(imgui_drawer_.get(), immediate_drawer_.get(),
                                                      runtime_.get());
}

system::AchievementManager& ReXApp::achievements() const {
  assert_not_null(runtime_);
  assert_not_null(runtime_->kernel_state());
  return runtime_->kernel_state()->achievements();
}

bool ReXApp::OnInitialize() {
  if (!SetupEnvironment())
    return false;
  if (!SetupPresentation())
    return false;

  auto paths = OnFinalizePaths(resolved_defaults_, MakeResumeCallback());
  if (!paths) {
    // Async: consumer will invoke resume when ready. OnInitialize returns
    // true so the event loop keeps pumping (wizard dialogs render).
    return true;
  }

  if (!ConstructRuntime(*paths))
    return false;
  LaunchModule();
  return true;
}

bool ReXApp::SetupEnvironment() {
  auto exe_dir = rex::filesystem::GetExecutableFolder();

  std::filesystem::path game_dir;
  std::string game_data_cvar = REXCVAR_GET(game_data_root);
  if (!game_data_cvar.empty()) {
    game_dir = game_data_cvar;
  }

  // User data: cvar override, or platform user directory
  std::filesystem::path user_dir;
  std::string user_data_cvar = REXCVAR_GET(user_data_root);
  if (!user_data_cvar.empty()) {
    user_dir = user_data_cvar;
  } else {
    user_dir = rex::filesystem::GetUserFolder() / GetName();
  }

  // Update data: cvar override, or empty (opt-in)
  std::filesystem::path update_dir;
  std::string update_data_cvar = REXCVAR_GET(update_data_root);
  if (!update_data_cvar.empty()) {
    update_dir = update_data_cvar;
  }

  // Cache: cvar override, or user_dir/cache
  std::filesystem::path cache_dir;
  std::string cache_root_cvar = REXCVAR_GET(cache_root);
  if (!cache_root_cvar.empty()) {
    cache_dir = cache_root_cvar;
  } else {
    cache_dir = user_dir / "cache";
  }

  std::filesystem::path metadata_dir;
  std::string metadata_root_cvar = REXCVAR_GET(metadata_root);
  if (!metadata_root_cvar.empty()) {
    metadata_dir = metadata_root_cvar;
  }

  PathConfig path_config{game_dir,  user_dir,     update_dir,
                         cache_dir, metadata_dir, exe_dir / (std::string(GetName()) + ".toml")};
  OnConfigurePaths(path_config);
  game_data_root_ = path_config.game_data_root;
  user_data_root_ = path_config.user_data_root;
  update_data_root_ = path_config.update_data_root;
  cache_root_ = path_config.cache_root;
  metadata_root_ = path_config.metadata_root;
  config_path_ = path_config.config_path;
  resolved_defaults_ = std::move(path_config);

  // Load config FIRST so log cvars have final values. The application's built-in defaults go first; the config
  // file overrides them key by key. sa2-nx: without a config file, the application's default one is written first,
  // so the player has a file to edit.
  if (const std::string_view default_file = DefaultConfigFile();
      !default_file.empty() && !config_path_.empty() && !std::filesystem::exists(config_path_)) {
    std::ofstream out(config_path_, std::ios::binary);
    out.write(default_file.data(), std::streamsize(default_file.size()));
  }
  if (const std::string_view built_in = BuiltInConfig(); !built_in.empty())
    rex::cvar::LoadConfigString(built_in, "built-in defaults");
  if (std::filesystem::exists(config_path_))
    rex::cvar::LoadConfig(config_path_);
  // me2-nx-deko: the paths above were taken from the cvars before the config file was read, so a path set only in
  // the .toml (no command line on the Switch) was lost and the game exited with "--game_data_root was not
  // provided". A path from the config wins over the default the application worked out.
  {
    const auto reapply = [](const std::string& value, std::filesystem::path& resolved, std::filesystem::path& member) {
      if (!value.empty() && std::filesystem::path(value) != resolved) resolved = member = value;
    };
    reapply(REXCVAR_GET(game_data_root), resolved_defaults_.game_data_root, game_data_root_);
    reapply(REXCVAR_GET(user_data_root), resolved_defaults_.user_data_root, user_data_root_);
    reapply(REXCVAR_GET(update_data_root), resolved_defaults_.update_data_root, update_data_root_);
    if (const std::string cache = REXCVAR_GET(cache_root); !cache.empty())
      reapply(cache, resolved_defaults_.cache_root, cache_root_);
    else if (!REXCVAR_GET(user_data_root).empty())
      resolved_defaults_.cache_root = cache_root_ = user_data_root_ / "cache";
  }
#if defined(__SWITCH__)
  // sa2-nx: stderr (Mesa's and the SDK's warnings) to logs/rex/rex_stderr.log only with the file log on.
  if (REXCVAR_GET(log_to_file)) RexSwitchRedirectStderr();
  // port 159: HOME's close held until OnClosing has run the shutdown (banjo_switch_close_shutdown).
  if (REXCVAR_GET(banjo_switch_close_shutdown) && appletLockExit() != 0) {
    REXLOG_WARN("Switch: appletLockExit failed: closing from HOME ends the process without its shutdown");
  }
#endif

  // Late-phase logging
  std::string log_file_cvar = REXCVAR_GET(log_file);
  std::string log_level_str = REXCVAR_GET(log_level);
  if (REXCVAR_GET(log_verbose) && log_level_str == "info")
    log_level_str = "trace";

  auto category_levels = rex::ParseCategoryLevelsFromConfig(config_path_);
  auto log_config = rex::BuildLogConfig(log_file_cvar.empty() ? nullptr : log_file_cvar.c_str(),
                                        log_level_str, category_levels);
  // sa2-nx: log_to_file = false writes no log file at all (no logs/ folder).
  if (log_file_cvar.empty() && REXCVAR_GET(log_to_file)) {
    log_config.app_name = std::string(GetName());
    log_config.log_dir = (exe_dir / "logs").string();
  }

  rex::InitLogging(log_config);
  rex::RegisterLogLevelCallback();

  log_sink_ = std::make_shared<rex::LogCaptureSink>();
  rex::AddSink(log_sink_);

  OnPostInitLogging();

  // Port 193: at info level, and a parse failure as an error, so a log always shows which settings ran.
  if (!rex::cvar::LastConfigError().empty())
    REXLOG_ERROR("CONFIG NOT LOADED (every setting in it ignored): {}", rex::cvar::LastConfigError());
  else if (std::filesystem::exists(config_path_))
    REXLOG_INFO("Loaded config: {}", config_path_.string());
  else
    REXLOG_INFO("No config file at {}: built-in defaults", config_path_.string());

  REXLOG_DEBUG("{} starting", GetName());
  if (!game_data_root_.empty()) {
    REXLOG_DEBUG("  Game directory: {}", game_data_root_.string());
  }
  if (!user_data_root_.empty()) {
    REXLOG_DEBUG("  User data:      {}", user_data_root_.string());
  }
  if (!update_data_root_.empty()) {
    REXLOG_DEBUG("  Update data:    {}", update_data_root_.string());
  }
  REXLOG_DEBUG("  Cache root:     {}", cache_root_.string());
  if (!metadata_root_.empty()) {
    REXLOG_DEBUG("  Metadata root:  {}", metadata_root_.string());
  }

  return true;
}

bool ReXApp::ConstructRuntime(const PathConfig& paths) {
  if (paths.game_data_root.empty()) {
    auto msg = std::string("--game_data_root was not provided.");
    REXLOG_ERROR("{}", msg);
    rex::ShowSimpleMessageBox(rex::SimpleMessageBoxType::Error, msg);
    return false;
  }
  // The game data is the folder, or only its asset cache (<folder>.nxpack + .nxidx, see pack_device.h): on the Switch
  // the folder is usually not on the card at all once the pack is there.
  if (!std::filesystem::is_directory(paths.game_data_root) &&
      !rex::filesystem::PackDevice::Exists(std::filesystem::absolute(paths.game_data_root))) {
    auto msg = fmt::format("--game_data_root does not exist: {}", paths.game_data_root.string());
    REXLOG_ERROR("{}", msg);
    rex::ShowSimpleMessageBox(rex::SimpleMessageBoxType::Error, msg);
    return false;
  }

  game_data_root_ = paths.game_data_root;
  user_data_root_ = paths.user_data_root;
  update_data_root_ = paths.update_data_root;
  cache_root_ = paths.cache_root;
  metadata_root_ = paths.metadata_root;

  runtime_ =
      std::make_unique<rex::Runtime>(paths.game_data_root, paths.user_data_root,
                                     paths.update_data_root, paths.cache_root, paths.metadata_root);
  runtime_->set_app_context(&app_context());

  // Window and ImGui drawer already exist from SetupPresentation; publish them
  // to the runtime before Setup so hooks and native rendering see them.
  if (window_) {
    runtime_->set_display_window(window_.get());
  }
  if (imgui_drawer_) {
    runtime_->set_imgui_drawer(imgui_drawer_.get());
  }

  auto status = runtime_->Setup(ppc_info_, std::move(config_));
  if (XFAILED(status)) {
    REXLOG_ERROR("Runtime setup failed: {:08X}", status);
    return false;
  }

  if (window_ && runtime_->input_system()) {
    static_cast<rex::input::InputSystem*>(runtime_->input_system())->AttachWindow(window_.get());
  }

  if (ppc_info_.register_modules) {
    ppc_info_.register_modules(runtime_->kernel_state());
  }

  if (imgui_drawer_) {
    auto* input_sys = static_cast<rex::input::InputSystem*>(runtime_->input_system());
    if (input_sys) {
      input_sys->SetActiveCallback([this]() {
        if (!debug_overlay_ && !console_overlay_ && !settings_overlay_ && !achievements_overlay_)
          return true;
#if REX_PLATFORM_SWITCH
        // The menu and the game share the controller: while a menu window
        // has navigation focus, the buttons belong to the menu.
        return rex::ui::nx::GameReceivesGamepad(imgui_drawer_->GetIO());
#else
        return !imgui_drawer_->GetIO().WantCaptureMouse;
#endif
      });
    }
  }

  std::string xex_image = "game:\\default.xex";
  OnLoadXexImage(xex_image);

  // Mirrors the game:\ / d:\ -> game_data_root mapping in Runtime::SetupVfs.
  {
    constexpr std::string_view kGameDevice = "game:\\";
    constexpr std::string_view kDDevice = "d:\\";
    std::string_view tail = xex_image;
    if (tail.starts_with(kGameDevice)) {
      tail.remove_prefix(kGameDevice.size());
    } else if (tail.starts_with(kDDevice)) {
      tail.remove_prefix(kDDevice.size());
    }
    std::string host_tail{tail};
    std::replace(host_tail.begin(), host_tail.end(), '\\', '/');
    auto xex_host = paths.game_data_root / host_tail;
    // Through the mounted file system, not the host folder: with the asset cache the XEX is inside the pack.
    if (!std::filesystem::is_regular_file(xex_host) &&
        !(runtime_->file_system() && runtime_->file_system()->ResolvePath(xex_image))) {
      auto msg = fmt::format("Entrypoint XEX not found: {}", xex_host.string());
      REXLOG_ERROR("{}", msg);
      rex::ShowSimpleMessageBox(rex::SimpleMessageBoxType::Error, msg);
      return false;
    }
  }

  status = runtime_->LoadXexImage(xex_image);
  if (XFAILED(status)) {
    auto msg = fmt::format("Failed to load XEX ({}): {:08X}", xex_image, status);
    REXLOG_ERROR("{}", msg);
    rex::ShowSimpleMessageBox(rex::SimpleMessageBoxType::Error, msg);
    return false;
  }

  OnPostLoadXexImage();

  if (ppc_info_.rexcrt_heap) {
    if (!rex::kernel::crt::InitHeap(REXCVAR_GET(rexcrt_heap_size_mb), runtime_->memory())) {
      REXLOG_ERROR("Failed to initialize rexcrt heap");
      return false;
    }
  }

  OnPostSetup();

#if REX_PLATFORM_SWITCH
  // Diagnostic only; does nothing unless neon_probe.flag is in the log folder.
  RexSwitchNeonProbe();
#endif

  return true;
}

bool ReXApp::SetupPresentation() {
  config_.gpu_plugin = REXCVAR_GET(gpu_plugin);
#if REX_PLATFORM_SWITCH
  config_.audio_factory = REX_AUDIO_BACKEND(rex::audio::nx::SwitchAudioSystem);
#else
  config_.audio_factory = REX_AUDIO_BACKEND(rex::audio::sdl::SDLAudioSystem);
#endif
  config_.input_factory = REX_INPUT_BACKEND(rex::input::CreateDefaultInputSystem);
  config_.kernel_init = rex::kernel::InitializeKernel;

  OnPreSetup(config_);

  if (!config_.graphics && !config_.gpu_plugin.empty()) {
    config_.graphics = rex::system::LoadGpuPlugin(config_.gpu_plugin);
    if (!config_.graphics) {
      // Fatal by design: no silent headless fallback.
      auto msg =
          fmt::format("Failed to load GPU plugin '{}'. See log for details.", config_.gpu_plugin);
      REXLOG_ERROR("{}", msg);
      rex::ShowSimpleMessageBox(rex::SimpleMessageBoxType::Error, msg);
      return false;
    }
  }

  if (config_.graphics) {
    X_STATUS status = config_.graphics->SetupPresentation(&app_context());
    if (XFAILED(status)) {
      REXLOG_ERROR("Graphics presentation setup failed: {:08X}", status);
      return false;
    }
  }

  // Create window
  window_ = rex::ui::Window::Create(app_context(), GetName(), 1280, 720);
  if (!window_) {
    REXLOG_ERROR("Failed to create window");
    return false;
  }

  // Set window title with SDK build stamp
  std::string title = std::string(GetName()) + " " + REXGLUE_BUILD_TITLE;
  window_->SetTitle(title);

  window_->AddListener(this);
  window_->AddInputListener(this, 0);

  if (REXCVAR_GET(fullscreen)) {
    window_->SetFullscreen(true);
  }
  rex::cvar::RegisterChangeCallback("fullscreen", [this](std::string_view, std::string_view value) {
    if (window_) {
      window_->SetFullscreen(rex::string::from_string<bool>(value, false));
    }
  });
  window_->Open();

  auto* graphics_system = config_.graphics.get();
  if (graphics_system && graphics_system->presenter()) {
    // SDK mode: the emulated-Xenos presenter drives the overlays.
    auto* presenter = graphics_system->presenter();
    auto* provider = graphics_system->provider();
    if (provider) {
      immediate_drawer_ = provider->CreateImmediateDrawer();
      if (immediate_drawer_) {
        immediate_drawer_->SetPresenter(presenter);
        SetupOverlays(presenter, immediate_drawer_.get());
      }
    }
    window_->SetPresenter(presenter);
  } else if (!graphics_system) {
    // Detached mode: the app brings its own renderer and drives its own paint
    // loop. ReXApp owns the returned drawer via immediate_drawer_.
    immediate_drawer_ = OnCreateImmediateDrawer();
    if (immediate_drawer_) {
      SetupOverlays(/*presenter=*/nullptr, immediate_drawer_.get());
      // No window_->SetPresenter, no drawer SetPresenter: the app owns the
      // surface and the present cadence.
    }
  }

  return true;
}

void ReXApp::SetupOverlays(rex::ui::Presenter* presenter, rex::ui::ImmediateDrawer* drawer) {
  imgui_drawer_ = std::make_unique<rex::ui::ImGuiDrawer>(
      window_.get(), 64, [this](ImFontAtlas* atlas) { OnConfigureFonts(atlas); },
      [this](ImGuiStyle& imgui_style, rex::ui::Style& ui_style) {
        OnConfigureStyle(imgui_style, ui_style);
      });
  // presenter is nullptr in detached mode; ImGuiDrawer tolerates that and the
  // gated eager font upload in SetImmediateDrawer is skipped (font uploads
  // lazily on the first Draw instead).
  imgui_drawer_->SetPresenterAndImmediateDrawer(presenter, drawer);
  // ui_dev_overlays is read at each press (the settings file may be applied after this runs).
  rex::ui::RegisterBind("bind_debug_overlay", "F3", "Toggle debug overlay", [this] {
    if (!REXCVAR_GET(ui_dev_overlays)) return;
    if (debug_overlay_) {
      debug_overlay_.reset();
    } else {
      debug_overlay_ =
          std::make_unique<ui::DebugOverlayDialog>(imgui_drawer_.get(), frame_stats_provider_);
#if REX_PLATFORM_SWITCH
      // The position set with L+R and the right stick, stored next to the configuration file.
      debug_overlay_->SetPositionFile(config_path_.parent_path() / "overlay_debug.txt");
#endif
    }
  });
  rex::ui::RegisterBind("bind_console", "Backtick", "Toggle console overlay", [this] {
    if (!REXCVAR_GET(ui_dev_overlays)) return;
    if (console_overlay_) {
      console_overlay_.reset();
    } else {
      console_overlay_ = std::make_unique<ui::ConsoleDialog>(imgui_drawer_.get(), log_sink_);
    }
  });
  rex::ui::RegisterBind("bind_settings", "F4", "Toggle settings overlay", [this] {
    if (!REXCVAR_GET(ui_dev_overlays)) return;
    if (settings_overlay_) {
      settings_overlay_.reset();
    } else {
      settings_overlay_ = std::make_unique<ui::SettingsDialog>(imgui_drawer_.get(), config_path_);
    }
  });
  rex::ui::RegisterBind("bind_achievements", "F7", "Toggle achievements overlay", [this] {
    if (!REXCVAR_GET(ui_dev_overlays)) return;
    if (achievements_overlay_) {
      achievements_overlay_.reset();
    } else {
      achievements_overlay_ = CreateAchievementsOverlay();
    }
  });

  OnCreateDialogs(imgui_drawer_.get());
}

void ReXApp::LaunchModule() {
  app_context().CallInUIThreadDeferred([this]() {
    // Register the achievement notification callback now that the runtime and
    // KernelState are guaranteed to exist. Done here (not OnCreateDialogs)
    // because KernelState is null during SetupPresentation.
    /*
     * The achievements notification is created when needed, not at startup.
     *
     * An ImGuiDialog registers itself in the ImGuiDrawer in its constructor and stays there for its
     * whole life. And as soon as the Presenter sees one UI drawer registered, it stops presenting from
     * the game thread and asks the UI thread to paint, which coalesces the requests: the mailbox ends
     * up discarding half of the frames with their GPU work already done.
     *
     * Measured on the console: this dialog (which draws nothing until an achievement pops) was created
     * 0.7 s after startup and dragged presentation down from ~18 to ~9 images per second for the whole
     * session. By creating it only when the first event arrives, the game presents every frame it
     * renders.
     */
    if (achievement_notification_listener_ == 0 && runtime_ && runtime_->kernel_state()) {
      achievement_notification_listener_ = achievements().RegisterNotificationCallback(
          [this](const rex::system::AchievementEvent& event) {
            rex::system::AchievementEvent copy = event;
            app_context().CallInUIThreadDeferred([this, copy]() {
              if (!REXCVAR_GET(ui_achievement_toasts)) return;
              if (!achievement_notification_) {
                achievement_notification_ = std::shared_ptr<ui::AchievementNotificationDialog>(
                    CreateAchievementNotificationDialog());
                // Dunwall (2026-12-04): deleted again once it has shown everything (see ui_achievement_toasts).
                // Called from its OnDraw, so the deletion is deferred out of the ImGui frame.
                if (auto* dialog = achievement_notification_.get()) {
                  dialog->SetIdleCallback([this, dialog]() {
                    app_context().CallInUIThreadDeferred([this, dialog]() {
                      if (achievement_notification_.get() == dialog && dialog->IsIdle())
                        achievement_notification_.reset();
                    });
                  });
                }
              }
              if (achievement_notification_) {
                achievement_notification_->Push(copy);
              }
            });
          });
    }
    // Dunwall (2026-12-04): ui_achievement_toast_test shows one pop-up through the normal path.
    if (const int32_t test_id = REXCVAR_GET(ui_achievement_toast_test); test_id > 0 && runtime_ &&
        runtime_->kernel_state()) {
      if (!achievements().ShowAchievementNotification(static_cast<uint32_t>(test_id)))
        REXLOG_WARN("ui_achievement_toast_test: no achievement with id {}", test_id);
    }

    OnPreLaunchModule();

    auto main_thread = runtime_->PrepareModuleLaunch();
    if (!main_thread) {
      REXLOG_ERROR("Failed to launch module");
      app_context().QuitFromUIThread();
      return;
    }

    auto* graphics_system = runtime_->graphics_system();
    if (graphics_system && !runtime_->cache_root().empty()) {
      uint32_t title_id = runtime_->kernel_state()->title_id();
      if (title_id != 0) {
        REXLOG_INFO("Initializing shader storage for title {:08X}...", title_id);
        graphics_system->InitializeShaderStorage(runtime_->cache_root(), title_id, true);
      }
    }

    OnPostLaunchModule(main_thread.get());
    main_thread->Resume();

    module_thread_ = std::thread([this, main_thread = std::move(main_thread)]() mutable {
      main_thread->Wait(0, 0, 0, nullptr);
      OnGuestThreadExit(main_thread.get());
      REXLOG_INFO("Execution complete");
      if (!shutting_down_.load(std::memory_order_acquire)) {
        app_context().CallInUIThread([this]() { app_context().QuitFromUIThread(); });
      }
    });
  });
}

std::function<void(PathConfig)> ReXApp::MakeResumeCallback() {
  return [this](PathConfig paths) {
    if (shutting_down_.load(std::memory_order_acquire))
      return;
    if (!ConstructRuntime(std::move(paths))) {
      app_context().QuitFromUIThread();
      return;
    }
    LaunchModule();
  };
}

void ReXApp::OnKeyDown(ui::KeyEvent& e) {
  rex::ui::ProcessKeyEvent(e);
}

void ReXApp::OnClosing(ui::UIEvent& e) {
  (void)e;
  REXLOG_INFO("Window closing, shutting down...");
  shutting_down_.store(true, std::memory_order_release);
  if (runtime_ && runtime_->kernel_state()) {
    runtime_->kernel_state()->TerminateTitle();
  }
  // port 159 (banjo_switch_close_shutdown): the app's own shutdown first, which the hard exit below skips (the process
  // ended with GPU work in flight and the shader cache's last batch unwritten). On a thread of its own, waited for at
  // most 3 s: a shutdown that runs into the deadlock below is left behind.
  if (REXCVAR_GET(banjo_switch_close_shutdown)) {
    static std::atomic<bool> app_shutdown_done{false};
    auto* worker = new std::thread([this]() {
      OnShutdown();
      app_shutdown_done.store(true, std::memory_order_release);
    });
    const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!app_shutdown_done.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < give_up)
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    if (app_shutdown_done.load(std::memory_order_acquire)) {
      worker->join();
      delete worker;
      REXLOG_INFO("App shutdown done.");
    } else {
      REXLOG_WARN("App shutdown still running after 3 s: exiting without it.");  // the thread is left (never joined)
    }
  }
  // Hard-exit rather than run subsystem teardown, which can deadlock on a host
  // lock still held by a straggler TerminateTitle left running. Flush (not
  // ShutdownLogging, which frees loggers a straggler may still use); the OS
  // reclaims the rest.
  REXLOG_INFO("Title terminated; hard-exiting process.");
  rex::FlushLogging();
#if REX_PLATFORM_SWITCH
  // std::_Exit returns the NRO to hbloader with every guest, GPU and audio
  // thread still alive, and hbmenu then crashes on heap pages those threads'
  // stacks keep aliased. The process must end, and an application has to ask
  // the system for it (svcExitProcess is reported as "closed because an error
  // occurred"): with __nx_applet_exit_mode = 1, libnx closes the services and
  // sends ISelfController::Exit. See windowed_app_main_switch.cpp.
  std::fflush(nullptr);
  if (REXCVAR_GET(banjo_switch_close_shutdown)) {
    appletUnlockExit();  // port 159: locked after the config was read
  }
  __nx_applet_exit_mode = 1;
  __libnx_exit(0);
#else
  std::_Exit(0);
#endif
}

bool ReXApp::OnCloseRequested(ui::UIEvent& e) {
  (void)e;
  return OnWindowCloseRequested();
}

void ReXApp::OnResize(ui::UISetupEvent& e) {
  (void)e;
  if (!window_) {
    return;
  }
  OnWindowPixelSizeChanged(window_->GetActualPhysicalWidth(), window_->GetActualPhysicalHeight());
  OnWindowResized(window_->GetActualLogicalWidth(), window_->GetActualLogicalHeight());
}

void ReXApp::OnDpiChanged(ui::UISetupEvent& e) {
  (void)e;
  if (!window_) {
    return;
  }
  OnDpiScaleChanged(float(window_->GetDpi()) / float(window_->GetMediumDpi()));
}

void ReXApp::OnGotFocus(ui::UISetupEvent& e) {
  (void)e;
  OnWindowFocusChanged(true);
}

void ReXApp::OnLostFocus(ui::UISetupEvent& e) {
  (void)e;
  OnWindowFocusChanged(false);
}

void ReXApp::OnMinimized(ui::UIEvent& e) {
  (void)e;
  OnWindowMinimized();
}

void ReXApp::OnRestored(ui::UIEvent& e) {
  (void)e;
  OnWindowRestored();
}

void ReXApp::OnDestroy() {
  // Notify subclass before cleanup
  OnShutdown();

  // Unregister overlay keybinds before destroying dialogs
  rex::ui::UnregisterBind("bind_debug_overlay");
  rex::ui::UnregisterBind("bind_console");
  rex::ui::UnregisterBind("bind_settings");
  rex::ui::UnregisterBind("bind_achievements");

  // ImGui cleanup (reverse of setup)
  if (achievement_notification_listener_ != 0) {
    if (runtime_ && runtime_->kernel_state()) {
      achievements().UnregisterCallback(achievement_notification_listener_);
    }
    achievement_notification_listener_ = 0;
  }
  achievement_notification_.reset();
  achievements_overlay_.reset();
  settings_overlay_.reset();
  console_overlay_.reset();
  debug_overlay_.reset();
  if (imgui_drawer_) {
    imgui_drawer_->SetPresenterAndImmediateDrawer(nullptr, nullptr);
    imgui_drawer_.reset();
  }
  // immediate_drawer_ was already unlinked from imgui_drawer_ above. Detach it
  // from its presenter so SDK mode runs OnLeavePresenter() before disposal; in
  // detached mode the drawer never had a presenter, so SetPresenter(nullptr) is
  // a no-op.
  if (immediate_drawer_) {
    immediate_drawer_->SetPresenter(nullptr);
    immediate_drawer_.reset();
  }
  if (runtime_) {
    runtime_->set_display_window(nullptr);
    runtime_->set_imgui_drawer(nullptr);
  }
  // Window/runtime cleanup
  if (window_) {
    window_->SetPresenter(nullptr);
  }
  if (module_thread_.joinable()) {
    module_thread_.join();
  }
  if (window_) {
    window_->RemoveInputListener(this);
    window_->RemoveListener(this);
  }
  window_.reset();
  runtime_.reset();
}

void ReXApp::SetGuestFrameStats(ui::DebugOverlayDialog::FrameStatsProvider provider) {
  frame_stats_provider_ = provider;
  if (debug_overlay_) {
    debug_overlay_->SetStatsProvider(provider);
  }
}

}  // namespace rex
