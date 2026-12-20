/**
 * @file        runtime/runtime.cpp
 * @brief       Runtime subsystem implementation
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <algorithm>

#include <rex/sys_counters.h>
#include <rex/chrono/clock.h>
#include <rex/cvar.h>
#include <rex/filesystem.h>
#include <rex/platform.h>
#include <rex/filesystem/devices/host_path_device.h>
#include <rex/filesystem/devices/overlay_device.h>
#include <rex/filesystem/devices/null_device.h>
#include <rex/filesystem/devices/pack_device.h>
#include <rex/filesystem/entry.h>
#include <rex/filesystem/vfs.h>
#include <rex/logging.h>
#include <rex/perf/counter.h>
#include <rex/ppc/context.h>          // PPCFuncMapping
#include <rex/platform/exceptions.h>  // SEH exception support
#include <rex/kernel/crt/heap.h>
#include <rex/runtime.h>
#include <rex/system/export_resolver.h>
#include <rex/system/kernel_state.h>
#include <rex/system/function_dispatcher.h>
#include <rex/system/user_module.h>
#include <rex/system/xmemory.h>
#include <rex/system/xthread.h>
#include <rex/thread.h>

REXCVAR_DEFINE_STRING(game_data_root, "", "Runtime", "Override game data path");
REXCVAR_DEFINE_STRING(user_data_root, "", "Runtime", "Override user data path");
REXCVAR_DEFINE_STRING(update_data_root, "", "Runtime", "Override update data path");
// me2-nx-deko (2026-11-01): a folder laid over the game data (filesystem/devices/overlay_device.h): a file it has is
// read from it, everything else from the game folder or its asset pack. ME2: the Russian edition's five files that
// differ (default.xex included: its resources are the edition's) over the English pack.
REXCVAR_DEFINE_STRING(game_overlay_root, "", "Runtime",
                      "Folder laid over the game data: its files replace the game's (e.g. another edition's); empty = "
                      "none");
// me2-nx-deko-tu2 (2026-11-03): update: as a folder of the game data (pack and overlay included) instead of a
// folder of its own, so a title update's files live in the asset pack and an edition's overlay (game_overlay_root)
// can add its own to the same folder. ME2 Title Update 2: game/update/BioGame_Update_INT.tlk + _ESN in the pack,
// game_ru/update/BioGame_Update_RUS.tlk in the Russian overlay.
REXCVAR_DEFINE_STRING(update_game_dir, "", "Runtime",
                      "Folder of the game data mounted as update: when update_data_root is empty (e.g. \"update\"); "
                      "empty = none");
// me2-nx-deko (2026-11-19): the Russian voice-over (SynthVoiceRu's LE2 lines converted to the 360's Wwise Vorbis, built
// by tools/ru_vo/build_ru_vo.py). <root>/game is laid over the game data AFTER game_overlay_root (so it
// works with Russian or English text), <root>/dlc is the DLC overlay (content_manager.cpp, unless content_overlay_root
// is set). Both halves belong together: DLC lines also live in the game's afc files. SetupVfs stores the resolved root
// back into me2_russian_voiceover_root, and turns the flag off when <root>/game is missing.
REXCVAR_DEFINE_BOOL(me2_russian_voiceover, false, "Runtime",
                    "Russian voice-over: the folder of me2_russian_voiceover_root (game/ and dlc/) over the game data "
                    "and the DLC. false = the original voices")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_STRING(me2_russian_voiceover_root, "", "Runtime",
                      "Folder of the Russian voice-over (game/, dlc/); empty = ru_vo beside the game data folder")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_STRING(cache_root, "", "Runtime", "Override shader cache path");
#if !defined(__SWITCH__)
REXCVAR_DEFINE_BOOL(trace_xam_calls, false, "Runtime",
                    "PC: log the game's XAM / online calls (Xam*, XNet*, XMsg*, XContent*, XUser*) with time and "
                    "thread, the first 40 of each, then every 1000th (rex/sys_counters.h TraceExport)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
#endif
REXCVAR_DEFINE_STRING(vfs_file_aliases, "", "Runtime",
                      "Files opened under another name, \"from=to,...\" (names alone, from the same folder, for "
                      "reading; e.g. a notice movie as a short black one); empty = none")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(vfs_cache_drive, false, "Runtime",
                    "cache: (the 360's utility drive) as a writable folder <user_data_root>/utility_drive, emptied at "
                    "start; off = no cache: device (games see no hard drive)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_STRING(metadata_root, "", "Runtime", "Override metadata path");
// The asset cache (filesystem/devices/pack_device.h, ported from Fruit Ninja NX): the game data folder as one pack
// file, <game_data_root>.nxpack + .nxidx next to it. On the Switch every file open on the SD card is costly and the
// pack turns thousands of them into one.
REXCVAR_DEFINE_BOOL(asset_pack, true, "Runtime",
                    "Mount the game data from <game_data_root>.nxpack/.nxidx (the asset cache) when they exist");
// ME3 (2026-12-13): off on the Switch too. The first console boot spent its time packing the whole game folder on
// the SD card (the system stopped responding); the pack is made on the PC (tools/build_asset_pack.py) when wanted.
#define REX_ASSET_PACK_BUILD_DEFAULT false
REXCVAR_DEFINE_BOOL(asset_pack_build, REX_ASSET_PACK_BUILD_DEFAULT, "Runtime",
                    "With no asset pack but a game data folder, build the pack from the folder at startup (first "
                    "boot; minutes on the Switch) and use it. The folder is left as it is");

namespace rex {

// Static instance for global access
Runtime* Runtime::instance_ = nullptr;

Runtime* Runtime::instance() {
  return instance_;
}

Runtime::Runtime(const std::filesystem::path& game_data_root,
                 const std::filesystem::path& user_data_root,
                 const std::filesystem::path& update_data_root,
                 const std::filesystem::path& cache_root,
                 const std::filesystem::path& metadata_root)
    : game_data_root_(game_data_root),
      user_data_root_(user_data_root.empty() ? game_data_root : user_data_root),
      update_data_root_(update_data_root),
      cache_root_(cache_root),
      metadata_root_(metadata_root) {}

Runtime::~Runtime() {
  Shutdown();
}

std::optional<std::filesystem::path> Runtime::FindMetadataPath(
    const std::filesystem::path& relative_path) const {
  if (!metadata_root_.empty()) {
    std::filesystem::path candidate = metadata_root_ / relative_path;
    std::error_code ec;
    if (std::filesystem::exists(candidate, ec)) {
      return candidate;
    }
    return std::nullopt;
  }

  const std::filesystem::path candidates[] = {
      game_data_root_ / "metadata" / relative_path,
      game_data_root_.parent_path() / "metadata" / relative_path,
      game_data_root_ / relative_path,
  };
  for (const auto& candidate : candidates) {
    std::error_code ec;
    if (std::filesystem::exists(candidate, ec)) {
      return candidate;
    }
  }
  return std::nullopt;
}

std::optional<EmbeddedMetadataAsset> Runtime::FindEmbeddedMetadata(
    const std::filesystem::path& relative_path) const {
  return FindEmbeddedMetadataAsset(relative_path);
}

X_STATUS Runtime::Setup(RuntimeConfig config) {
  if (instance_ != nullptr) {
    REXSYS_ERROR("Runtime::Setup() called but global instance already exists");
    return X_STATUS_UNSUCCESSFUL;
  }
  instance_ = this;

  auto fail = [this](X_STATUS status, std::string_view reason) {
    REXSYS_ERROR("Runtime::Setup failed: {}", reason);
    Shutdown();
    return status;
  };

  // Initialize SEH exception support for hardware exception handling
  rex::initialize_seh();

  // Initialize clock
  chrono::Clock::set_guest_tick_frequency(50000000);
  chrono::Clock::set_guest_system_time_base(chrono::Clock::QueryHostSystemTime());
  chrono::Clock::set_guest_time_scalar(1.0);

  // Enable threading affinity configuration
  thread::EnableAffinityConfiguration();

  tool_mode_ = config.tool_mode;

  // Create memory system first
  memory_ = std::make_unique<memory::Memory>();
  if (!memory_->Initialize()) {
    return fail(X_STATUS_UNSUCCESSFUL, "memory init failed");
  }

  export_resolver_ = std::make_unique<runtime::ExportResolver>();

  function_dispatcher_ =
      std::make_unique<runtime::FunctionDispatcher>(memory_.get(), export_resolver_.get());

  // Create virtual file system
  file_system_ = std::make_unique<rex::filesystem::VirtualFileSystem>();

  // Create kernel state - this sets the global singleton
  kernel_state_ = std::make_unique<system::KernelState>(this);

  // Initialize input from injected config
  if (config.input_factory) {
    input_system_ = config.input_factory(tool_mode_);
    if (input_system_) {
      X_STATUS input_status = input_system_->Setup();
      if (XFAILED(input_status)) {
        REXSYS_WARN("Failed to initialize input system (status {:08X}) - input disabled",
                    input_status);
        input_system_.reset();
      } else {
        REXSYS_DEBUG("Input system initialized");
      }
    }
  }

  // HLE kernel modules and apps.
  if (config.kernel_init) {
    config.kernel_init(this, kernel_state_.get());
  }

  // Initialize the APU (Audio Processing Unit) from injected config
  if (config.audio_factory) {
    audio_system_ = config.audio_factory(function_dispatcher_.get());
    if (audio_system_) {
      X_STATUS audio_status = audio_system_->Setup(kernel_state_.get());
      if (XFAILED(audio_status)) {
        REXSYS_WARN("Failed to initialize audio system (status {:08X}) - audio disabled",
                    audio_status);
        audio_system_.reset();
      } else {
        REXSYS_DEBUG("Audio system initialized");
      }
    }
  }

  // Set up VFS: game_data_root as game:/d:, update_data_root as update:
  if (!SetupVfs()) {
    return fail(X_STATUS_UNSUCCESSFUL, "VFS setup failed");
  }

  // Skip GPU initialization in tool mode (for analysis tools like codegen)
  if (tool_mode_) {
    REXSYS_DEBUG("Runtime initialized in tool mode (no GPU)");
    setup_complete_ = true;
    return X_STATUS_SUCCESS;
  }

  // Initialize GPU from injected config
  if (config.graphics) {
    graphics_system_ = std::move(config.graphics);
    bool with_presentation = (app_context_ != nullptr);
    X_STATUS gpu_status = graphics_system_->Setup(function_dispatcher_.get(), kernel_state_.get(),
                                                  app_context_, with_presentation);
    if (XFAILED(gpu_status)) {
      return fail(gpu_status, "GPU setup failed");
    }
    REXSYS_DEBUG("GPU system initialized (presentation={})", with_presentation);
  } else {
    REXSYS_DEBUG("Runtime initialized without graphics system (native rendering mode)");
  }

  REXSYS_DEBUG("Runtime initialized successfully");
  setup_complete_ = true;
  return X_STATUS_SUCCESS;
}

X_STATUS Runtime::Setup(const rex::PPCImageInfo& image_info, RuntimeConfig config) {
  X_STATUS status = Setup(std::move(config));
  if (status != X_STATUS_SUCCESS) {
    return status;
  }

  codegen_flags_ = image_info.codegen_flags;

  if (!function_dispatcher_->InitializeFunctionTable(image_info.code_base, image_info.code_size,
                                                     image_info.image_base, image_info.image_size,
                                                     /*is_entrypoint=*/true)) {
    REXSYS_ERROR("Failed to initialize function table");
    Shutdown();
    return X_STATUS_UNSUCCESSFUL;
  }

  if (image_info.func_mappings) {
    int count = 0;
    int duplicates = 0;
    int rejected = 0;
    for (int i = 0; image_info.func_mappings[i].guest != 0; ++i) {
      uint32_t guest = static_cast<uint32_t>(image_info.func_mappings[i].guest);
      auto* host = image_info.func_mappings[i].host;
      if (!host) {
        continue;
      }
      if (function_dispatcher_->GetFunction(guest)) {
        REXSYS_WARN("func_mappings: duplicate guest address {:08X}", guest);
        ++duplicates;
      }
      if (!function_dispatcher_->SetFunction(guest, host)) {
        ++rejected;
      } else {
        ++count;
      }
    }
    REXSYS_DEBUG("Registered {} recompiled functions ({} duplicates, {} rejected)", count,
                 duplicates, rejected);
    if (rejected > 0) {
      REXSYS_ERROR("PPCImageInfo registration: {} func_mappings entries rejected", rejected);
      Shutdown();
      return X_STATUS_UNSUCCESSFUL;
    }
  }

  REXSYS_DEBUG("Runtime setup complete (code: {:08X}-{:08X}, image: {:08X}-{:08X})",
               image_info.code_base, image_info.code_base + image_info.code_size,
               image_info.image_base, image_info.image_base + image_info.image_size);

  const auto& flags = image_info.codegen_flags;
  REXSYS_DEBUG(
      "Codegen config: skip_lr={} skip_msr={} ctr={} xer={} cr={} reserved={} "
      "non_argument={} non_volatile={}",
      flags.skip_lr, flags.skip_msr, flags.ctr_as_local, flags.xer_as_local, flags.cr_as_local,
      flags.reserved_as_local, flags.non_argument_as_local, flags.non_volatile_as_local);

  return X_STATUS_SUCCESS;
}

void Runtime::Shutdown() {
  if (!instance_ && !setup_complete_ && !memory_) {
    return;
  }

  if (instance_ == this) {
    instance_ = nullptr;
  }

  if (graphics_system_) {
    graphics_system_->Shutdown();
    graphics_system_.reset();
  }
  if (audio_system_) {
    audio_system_->Shutdown();
    audio_system_.reset();
  }
  if (input_system_) {
    input_system_->Shutdown();
    input_system_.reset();
  }
  kernel_state_.reset();
  function_dispatcher_.reset();
  export_resolver_.reset();
  file_system_.reset();
  memory_.reset();

  rex::perf::Profiler::Shutdown();
  setup_complete_ = false;
}

uint8_t* Runtime::virtual_membase() const {
  return memory_ ? memory_->virtual_membase() : nullptr;
}

bool Runtime::SetupVfs() {
  if (game_data_root_.empty()) {
    REXSYS_WARN("Runtime::SetupVfs: No game_data_root specified, skipping VFS setup");
    return true;
  }

  auto abs_game_root = std::filesystem::absolute(game_data_root_);
  // The asset cache: the pack is read-only, so not with game-relative writes allowed.
  bool use_pack = REXCVAR_GET(asset_pack) && !REXCVAR_GET(allow_game_relative_writes);
  if (use_pack && !rex::filesystem::PackDevice::Exists(abs_game_root) && REXCVAR_GET(asset_pack_build) &&
      std::filesystem::is_directory(abs_game_root)) {
    REXSYS_INFO("[pack] no asset pack yet: building {} from the game folder (first boot, this takes a while)",
                rex::filesystem::PackDevice::PackPath(abs_game_root).string());
    std::string error;
    const bool built = rex::filesystem::PackDevice::Build(
        abs_game_root, &error, [](const char* stage, uint32_t percent) {
          if (percent % 10 == 0) REXSYS_INFO("[pack] {} {} %", stage, percent);
        });
    if (built) {
      REXSYS_INFO("[pack] asset pack built; the game_root folder is no longer read and can be deleted");
    } else {
      REXSYS_WARN("[pack] asset pack not built ({}): using the game folder", error);
    }
  }
  use_pack = use_pack && rex::filesystem::PackDevice::Exists(abs_game_root);
  if (!use_pack && !std::filesystem::exists(abs_game_root)) {
    REXSYS_ERROR("Runtime::SetupVfs: game_data_root does not exist: {}", abs_game_root.string());
    return false;
  }

  // Mount game_data_root as \Device\Harddisk0\Partition1
  auto mount_path = "\\Device\\Harddisk0\\Partition1";
  std::unique_ptr<rex::filesystem::Device> device;
  if (use_pack) {
    device = std::make_unique<rex::filesystem::PackDevice>(mount_path, abs_game_root);
    if (!device->Initialize()) {
      REXSYS_WARN("Runtime::SetupVfs: the asset pack is unusable, using the game folder");
      device.reset();
    }
  }
  if (!device) {
    device = std::make_unique<rex::filesystem::HostPathDevice>(mount_path, abs_game_root,
                                                               !REXCVAR_GET(allow_game_relative_writes));
    if (!device->Initialize()) {
      REXSYS_ERROR("Runtime::SetupVfs: Failed to initialize host path device");
      return false;
    }
  }
  // game_overlay_root: its files over the device above.
  if (std::string overlay_root = REXCVAR_GET(game_overlay_root); !overlay_root.empty()) {
    std::erase(overlay_root, '"');  // string cvars can come back quoted
    const auto abs_overlay = std::filesystem::absolute(overlay_root);
    if (!std::filesystem::is_directory(abs_overlay)) {
      REXSYS_ERROR("Runtime::SetupVfs: game_overlay_root {} is not a folder: the game data alone",
                   abs_overlay.string());
    } else {
      auto overlay = std::make_unique<rex::filesystem::HostPathDevice>(mount_path, abs_overlay, true);
      if (overlay->Initialize()) {
        device = std::make_unique<rex::filesystem::OverlayDevice>(std::move(device), std::move(overlay));
        device->Initialize();  // the overlay's files into the game's directories (listings too)
        REXSYS_INFO("[overlay] game data: {} over {}", abs_overlay.string(), abs_game_root.string());
      } else {
        REXSYS_ERROR("Runtime::SetupVfs: game_overlay_root {} could not be read: the game data alone",
                     abs_overlay.string());
      }
    }
  }
  // me2_russian_voiceover: <root>/game over everything above (the DLC half: content_manager.cpp).
  if (REXCVAR_GET(me2_russian_voiceover)) {
    std::string vo = REXCVAR_GET(me2_russian_voiceover_root);
    std::erase(vo, '"');
    std::filesystem::path vo_root;
    if (vo.empty()) {
      std::filesystem::path game = abs_game_root;
      if (!game.has_filename()) game = game.parent_path();  // ".../game/"
      vo_root = game.parent_path() / "ru_vo";
    } else {
      vo_root = std::filesystem::absolute(rex::to_path(vo));
    }
    REXCVAR_SET(me2_russian_voiceover_root, rex::path_to_utf8(vo_root));
    const auto vo_game = vo_root / "game";
    std::error_code ec;
    // 2026-11-21: <root>/game may hold just its pack, game/game.nxpack + .nxidx (build_asset_pack.py --inside, or
    // ru_vo/game.nxpack beside it): 2 files on the SD card instead of ~1,400. The pack wins over loose files.
    std::unique_ptr<rex::filesystem::Device> overlay;
    const char* kind = "folder";
    if (rex::filesystem::PackDevice::Exists(vo_game)) {
      auto pack = std::make_unique<rex::filesystem::PackDevice>(mount_path, vo_game);
      if (pack->Initialize()) {
        overlay = std::move(pack);
        kind = "pack";
      } else {
        REXSYS_ERROR("Runtime::SetupVfs: me2_russian_voiceover: the pack of {} could not be mounted, trying the "
                     "loose files", rex::path_to_utf8(vo_game));
      }
    }
    if (!overlay && std::filesystem::is_directory(vo_game, ec)) {
      auto loose = std::make_unique<rex::filesystem::HostPathDevice>(mount_path, vo_game, true);
      if (loose->Initialize()) overlay = std::move(loose);
    }
    if (!overlay) {
      REXSYS_ERROR("Runtime::SetupVfs: me2_russian_voiceover: {} is missing or unreadable: the original voices",
                   rex::path_to_utf8(vo_game));
      REXCVAR_SET(me2_russian_voiceover, false);  // the DLC half stays off too
    } else {
      device = std::make_unique<rex::filesystem::OverlayDevice>(std::move(device), std::move(overlay));
      device->Initialize();
      REXSYS_INFO("[overlay] Russian voice-over: {} ({}) over the game data", rex::path_to_utf8(vo_game), kind);
    }
  }
  if (!file_system_->RegisterDevice(std::move(device))) {
    REXSYS_ERROR("Runtime::SetupVfs: Failed to register host path device");
    return false;
  }
  REXSYS_DEBUG("  Mounted {} at {}", abs_game_root.string(), mount_path);

  // Register symbolic links for game: and D:
  file_system_->RegisterSymbolicLink("game:", mount_path);
  file_system_->RegisterSymbolicLink("d:", mount_path);
  REXSYS_DEBUG("  Registered symbolic links: game:, d:");

  // Mount update_data_root as update:\ if provided
  if (!update_data_root_.empty()) {
    auto abs_update_root = std::filesystem::absolute(update_data_root_);
    if (std::filesystem::exists(abs_update_root)) {
      auto update_mount = "\\Device\\Harddisk0\\PartitionUpdate";
      auto update_device =
          std::make_unique<rex::filesystem::HostPathDevice>(update_mount, abs_update_root, true);
      if (update_device->Initialize() && file_system_->RegisterDevice(std::move(update_device))) {
        file_system_->RegisterSymbolicLink("update:", update_mount);
        REXSYS_DEBUG("  Mounted {} at update:", abs_update_root.string());
      }
    }
  } else if (std::string update_dir = REXCVAR_GET(update_game_dir); !update_dir.empty()) {
    // update_game_dir: a folder of the game data (with the overlay's files) as update:.
    std::erase(update_dir, '"');
    std::replace(update_dir.begin(), update_dir.end(), '/', '\\');
    while (!update_dir.empty() && update_dir.back() == '\\') update_dir.pop_back();
    const std::string target = std::string(mount_path) + "\\" + update_dir;
    if (rex::filesystem::Entry* dir = file_system_->ResolvePath(target);
        !dir || !(dir->attributes() & rex::filesystem::kFileAttributeDirectory)) {
      REXSYS_ERROR("Runtime::SetupVfs: update_game_dir {} is not a folder of the game data: no update:", update_dir);
    } else {
      file_system_->RegisterSymbolicLink("update:", target);
      REXSYS_INFO("[update] update: = game data folder {} ({} files)", update_dir, dir->children().size());
    }
  }

  // Setup NullDevice for raw HDD partition accesses
  // Cache/STFC code baked into games tries reading/writing to these
  // Using a NullDevice returns success to all IO requests, allowing games
  // to believe cache/raw disk was accessed successfully.
  // NOTE: Must be registered AFTER Partition1 so Partition1 requests don't
  // go to NullDevice (VFS resolves devices in registration order)
  auto null_paths = {std::string("\\Partition0"), std::string("\\Cache0"), std::string("\\Cache1")};
  auto null_device =
      std::make_unique<rex::filesystem::NullDevice>("\\Device\\Harddisk0", null_paths);
  if (null_device->Initialize()) {
    file_system_->RegisterDevice(std::move(null_device));
    REXSYS_DEBUG("  Registered NullDevice for \\Device\\Harddisk0\\{{Partition0,Cache0,Cache1}}");
  }

#if !defined(__SWITCH__)
  rex::syscount::g_trace_exports.store(REXCVAR_GET(trace_xam_calls), std::memory_order_relaxed);
#endif
  // vfs_file_aliases: "from=to,..." (VirtualFileSystem::AddFileAlias).
  {
    const std::string list = REXCVAR_GET(vfs_file_aliases);
    size_t at = 0;
    while (at < list.size()) {
      size_t end = list.find(',', at);
      if (end == std::string::npos) end = list.size();
      const std::string item = list.substr(at, end - at);
      const size_t eq = item.find('=');
      if (eq != std::string::npos && eq > 0 && eq + 1 < item.size())
        file_system_->AddFileAlias(item.substr(0, eq), item.substr(eq + 1));
      at = end + 1;
    }
  }

  // NOTE: Do NOT register a device for cache: paths
  // Games handle "device not found" gracefully but don't handle actual device
  // errors (like NAME_COLLISION) well. Let cache: fail cleanly.
  // Dunwall (2026-11-09, vfs_cache_drive): a game that tests the utility drive (cache:\$cache$\dummy.txt) takes
  // "not found" as "no hard drive": Dunwall then plays its NOHD notices and refreshes its content (DLC, saves) only
  // seconds after the main menu is up, so a Continue before that says "Required content unavailable". With the option
  // on, cache: is a writable host folder (as Xenia's), emptied at every start like a utility drive formatted at boot
  // (no stale files, no name collisions with the last run's).
  if (REXCVAR_GET(vfs_cache_drive) && !user_data_root_.empty()) {
    const auto cache_dir = std::filesystem::absolute(user_data_root_) / "utility_drive";
    std::error_code ec;
    std::filesystem::remove_all(cache_dir, ec);
    // $cache$: the folder a formatted utility drive has, where XMountUtilityDrive's check writes dummy.txt (without
    // it: 0xC000000F, the same "no hard drive").
    std::filesystem::create_directories(cache_dir / "$cache$", ec);
    auto cache_device = std::make_unique<rex::filesystem::HostPathDevice>("\\CACHE", cache_dir, false);
    if (!ec && cache_device->Initialize() && file_system_->RegisterDevice(std::move(cache_device))) {
      file_system_->RegisterSymbolicLink("cache:", "\\CACHE");
      REXSYS_INFO("[vfs] cache: (the utility drive) = {} (emptied at start, vfs_cache_drive)", cache_dir.string());
    } else {
      REXSYS_ERROR("Runtime::SetupVfs: the utility drive {} could not be made: no cache:", cache_dir.string());
    }
  }

  return true;
}

X_STATUS Runtime::LoadXexImage(const std::string_view module_path) {
  REXSYS_DEBUG("Loading XEX image: {}", std::string(module_path));

  auto module = system::object_ref<system::UserModule>(new system::UserModule(kernel_state_.get()));
  X_STATUS status = module->LoadFromFile(module_path);
  if (XFAILED(status)) {
    REXSYS_ERROR("Runtime::LoadXexImage: Failed to load module, status {:08X}", status);
    return status;
  }

  kernel_state_->SetExecutableModule(module);
  REXSYS_DEBUG("  XEX image loaded successfully");
  return X_STATUS_SUCCESS;
}

system::object_ref<system::XThread> Runtime::PrepareModuleLaunch() {
  auto executable = kernel_state_->GetExecutableModule();
  if (!executable) {
    REXSYS_ERROR("Runtime::PrepareModuleLaunch: No executable module loaded");
    return nullptr;
  }

  auto thread = kernel_state_->PrepareModuleLaunch(executable);
  if (!thread) {
    REXSYS_ERROR("Runtime::PrepareModuleLaunch: Failed to prepare module");
    return nullptr;
  }

  REXSYS_DEBUG("  Module prepared on thread '{}'", thread->name());
  return thread;
}

system::object_ref<system::XThread> Runtime::LaunchModule() {
  auto thread = PrepareModuleLaunch();
  if (thread) {
    thread->Resume();
    REXSYS_DEBUG("  Module launched on thread '{}'", thread->name());
  }
  return thread;
}

}  // namespace rex
