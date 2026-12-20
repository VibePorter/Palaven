/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <queue>
#include <string>

#include <fmt/format.h>

#include <rex/cvar.h>
#include <rex/filesystem.h>
#include <rex/filesystem/devices/host_path_device.h>
#include <rex/filesystem/devices/overlay_device.h>
#include <rex/filesystem/devices/pack_device.h>
#include <rex/filesystem/devices/stfs_container_device.h>
#include <rex/logging.h>
#include <rex/string.h>
#include <rex/string/utf8.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xam/content_device.h>
#include <rex/system/xam/content_manager.h>
#include <rex/system/xfile.h>
#include <rex/system/xobject.h>

/*
 * Readable copy of the saves and a trace of what happens to them.
 *
 * All of the game's saves go through here: XamContentCreate opens a container, the game writes inside it
 * as if it were a drive (SAV:, for example) and XamContentClose closes it. Where they end up is opaque
 * (content_root/xuid/title/type/name), so the player cannot see the saves and, when one comes out
 * "damaged", there is no way to tell whether the failure was in writing or in reading.
 *
 * Two additions:
 *   - A "[save]" trace in the log: every create, open and close, with the real path and the files
 *     inside with their sizes. A 0-byte save, or one that never gets written, shows at a glance.
 *   - content_backup_root: if it is not empty, when a container is closed it is copied whole to
 *     <content_backup_root>/<profile>/current, and whatever was there before moves to <profile>/previous.
 *     Besides giving readable copies of the saves, sorted by profile, it always keeps a previous
 *     version to recover a profile that got corrupted.
 */
// me2-nx-deko (2026-11-06): marketplace content (DLC, content type 2) mounted read-only, as the 360 mounts a downloaded
// package, so its folder tree comes from a cached index instead of one SD stat per file (HostPathDevice, backlog U2).
// Console 11-06: ME2 mounts its 23 DLC packages (~1,400 files) one after another behind the Press Start screen; the
// scans were ~85 ms a package on average (up to ~400 ms for the 220-file ones). The index of package <name> is
// <content root>/../cache/vfs_index_dlc_<name>.bin (not inside the content folders: the game lists those).
REXCVAR_DEFINE_BOOL(content_marketplace_read_only, true, "Kernel",
                    "Marketplace content (DLC) packages are mounted read-only, with a cached index of their files "
                    "(faster mounts). false = read-write and a full folder scan at every mount, as before")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_STRING(content_backup_root, "", "Kernel",
                      "Folder where a copy of each save is left, with one subfolder per profile. "
                      "Empty = nothing is copied");
// me2-nx-deko (2026-11-19): game_overlay_root for DLC. <content_overlay_root>/<package folder name>/... is laid over
// that marketplace package's files (pack or loose), the same OverlayDevice as the game's overlay. Used by the Russian
// voice-over (its DLC LOC packages and afc files); a package without a folder there mounts as before.
REXCVAR_DEFINE_STRING(content_overlay_root, "", "Kernel",
                      "Folder of per-package overlays for marketplace content (DLC): <root>/<package folder name>/"
                      "... replaces or adds files of that package. Empty = off")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// system/runtime.cpp: the Russian voice-over's DLC half is <me2_russian_voiceover_root>/dlc (root resolved there).
REXCVAR_DECLARE(bool, me2_russian_voiceover);
REXCVAR_DECLARE(std::string, me2_russian_voiceover_root);
// ME3 (2026-12-12, ultimate base port 313, deadpool-nx v1.0.1): the content manager's remaining I/O in error_code forms
// (Horizon's file system throws on an I/O error: a save list or DLC header read could end the game), a folder that is
// already there taken as made, a failed header write reported (it returned SUCCESS while its line said FAILED), and the
// DLC unpack's paths stripped of separators with every read and write checked. Off: the forms and results as before.
REXCVAR_DEFINE_BOOL(deadpool_content_robust_io, true, "Kernel",
                    "The content manager (saves, DLC headers, a DLC unpack) uses the error_code forms of exists / "
                    "file_size / create_directories, takes a folder that is already there as made, and reports a "
                    "failed header write or a failed unpack read or write (they returned SUCCESS). false: as before")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace {
bool ContentRobustIo() {
  static const bool on = REXCVAR_GET(deadpool_content_robust_io);
  return on;
}
// std::filesystem::exists: the error_code form (an I/O error is "not there") or the throwing one.
bool ContentPathExists(const std::filesystem::path& path) {
  if (ContentRobustIo()) {
    std::error_code ec;
    return std::filesystem::exists(path, ec) && !ec;
  }
  return std::filesystem::exists(path);
}
// std::filesystem::file_size: ok false on an error (the error_code form) or the throwing one (ok always true).
uintmax_t ContentFileSize(const std::filesystem::path& path, bool& ok) {
  if (ContentRobustIo()) {
    std::error_code ec;
    const uintmax_t size = std::filesystem::file_size(path, ec);
    ok = !ec;
    return size;
  }
  ok = true;
  return std::filesystem::file_size(path);
}
// create_directories that takes a folder already there (or made meanwhile) as made.
bool ContentMakeFolder(const std::filesystem::path& path, std::error_code& ec) {
  ec.clear();
  if (std::filesystem::is_directory(path, ec)) {
    return true;
  }
  ec.clear();
  std::filesystem::create_directories(path, ec);
  std::error_code check_ec;
  return !ec || std::filesystem::is_directory(path, check_ec);
}
}  // namespace

namespace rex {
namespace system {
namespace xam {

static const char* kThumbnailFileName = "__thumbnail.png";

static const char* kGameUserContentDirName = "profile";

static const char* kGameContentHeaderDirName = "Headers";

static int content_device_id_ = 0;

namespace {

// A folder name the SD accepts, derived from the one the player sees.
std::string SafeName(const std::string_view original) {
  std::string clean;
  for (const char c : original) {
    const unsigned char u = static_cast<unsigned char>(c);
    if (u < 0x20 || u == 0x7F) {
      continue;
    }
    // 0x5C is the backslash.
    if (c == '/' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' ||
        c == '|' || u == 0x5C) {
      continue;
    }
    clean.push_back(c);
  }
  while (!clean.empty() && (clean.back() == ' ' || clean.back() == '.')) {
    clean.pop_back();
  }
  return clean.empty() ? std::string("no_name") : clean;
}

// What is inside a container, for the log. It is the line that says whether the save has data or not.
std::string ThatHasInside(const std::filesystem::path& folder) {
  std::string text;
  uint64_t total = 0;
  uint32_t how_many = 0;
  // ME3 (2026-12-12, ultimate base port 548): names and sizes only, so the quick listing (one directory read).
  for (const auto& f : rex::filesystem::ListFilesQuick(folder)) {
    if (f.type != rex::filesystem::FileInfo::Type::kFile) {
      continue;
    }
    if (!text.empty()) {
      text += ", ";
    }
    text += fmt::format("{} ({} B)", rex::path_to_utf8(f.name), f.total_size);
    total += f.total_size;
    ++how_many;
  }
  if (how_many == 0) {
    return "EMPTY";
  }
  return fmt::format("{} file(s), {} B: {}", how_many, total, text);
}

bool CopyFile(const std::filesystem::path& source, const std::filesystem::path& target) {
  FILE* entry = rex::filesystem::OpenFile(source, "rb");
  if (!entry) {
    return false;
  }
  FILE* output = rex::filesystem::OpenFile(target, "wb");
  if (!output) {
    fclose(entry);
    return false;
  }
  std::vector<uint8_t> buffer(64 * 1024);
  bool ok = true;
  while (true) {
    const size_t read = fread(buffer.data(), 1, buffer.size(), entry);
    if (read == 0) {
      break;
    }
    if (fwrite(buffer.data(), 1, read, output) != read) {
      ok = false;
      break;
    }
  }
  if (ferror(entry)) {
    ok = false;
  }
  fclose(entry);
  if (fclose(output) != 0) {
    ok = false;
  }
  return ok;
}

// Saves are small, so copying them by hand is cheaper than fighting std::filesystem on Horizon.
bool CopyFolder(const std::filesystem::path& source, const std::filesystem::path& target,
                   uint32_t& files) {
  std::error_code ec;
  std::filesystem::create_directories(target, ec);
  bool ok = true;
  for (const auto& f : rex::filesystem::ListFiles(source)) {
    if (f.type == rex::filesystem::FileInfo::Type::kDirectory) {
      ok = CopyFolder(source / f.name, target / f.name, files) && ok;
      continue;
    }
    if (CopyFile(source / f.name, target / f.name)) {
      ++files;
    } else {
      ok = false;
    }
  }
  return ok;
}

// The readable copy: <content_backup_root>/<profile>/current, and the previous one to <profile>/previous.
void CopyForTheUser(const std::string_view name, const std::filesystem::path& source) {
  const std::string root = REXCVAR_GET(content_backup_root);
  if (root.empty()) {
    return;
  }
  const std::string profile = SafeName(name);
  const std::filesystem::path base = std::filesystem::path(root) / profile;
  const std::filesystem::path actual = base / "current";
  const std::filesystem::path previous = base / "previous";

  std::error_code ec;
  if (std::filesystem::exists(actual, ec)) {
    std::filesystem::remove_all(previous, ec);
    ec.clear();
    std::filesystem::rename(actual, previous, ec);
    if (ec) {
      // If renaming is not allowed, copy and delete: what matters is not losing the previous version.
      uint32_t n = 0;
      CopyFolder(actual, previous, n);
      std::filesystem::remove_all(actual, ec);
      ec.clear();
    }
  }

  uint32_t files = 0;
  const bool ok = CopyFolder(source, actual, files);
  if (ok) {
    REXSYS_INFO("[save] copy of '{}': {} file(s) in {}", profile, files,
                rex::path_to_utf8(actual));
  } else {
    REXSYS_WARN("[save] the copy of '{}' failed halfway ({} file(s) in {})", profile,
                files, rex::path_to_utf8(actual));
  }
}

}  // namespace

ContentPackage::ContentPackage(KernelState* kernel_state, const std::string_view root_name,
                               const XCONTENT_AGGREGATE_DATA& data,
                               const std::filesystem::path& package_path)
    : kernel_state_(kernel_state), root_name_(root_name), package_path_(package_path), license_(0) {
  device_path_ = fmt::format("\\Device\\Content\\{0}\\", ++content_device_id_);
  content_data_ = data;

  auto fs = kernel_state_->file_system();
  // me2-nx-deko (2026-11-06, content_marketplace_read_only): DLC read-only, with its own tree index.
  const bool marketplace = static_cast<uint32_t>(data.content_type.get()) == 2u;
  const bool read_only = marketplace && REXCVAR_GET(content_marketplace_read_only);
  // me2-nx-deko (2026-11-07): a DLC package folder may hold just its asset pack, <name>/<name>.nxpack + .nxidx
  // (tools/build_dlc_packs.py), the same format as the game's pack: 23 packages are then ~70 files on the SD card
  // instead of ~1,400 (MTP uploads) and a mount reads one index instead of walking the folder.
  std::unique_ptr<rex::filesystem::Device> mounted;
  if (read_only && rex::filesystem::PackDevice::Exists(package_path)) {
    auto pack = std::make_unique<rex::filesystem::PackDevice>(device_path_, package_path);
    if (pack->Initialize()) {
      mounted = std::move(pack);
    } else {
      REXSYS_ERROR("[pack] DLC '{}': its pack could not be mounted, using the loose files of {}", data.file_name(),
                   rex::path_to_utf8(package_path));
    }
  }
  if (!mounted) {
    auto device = std::make_unique<rex::filesystem::HostPathDevice>(device_path_, package_path, read_only,
                                                                    /*allow_share_delete=*/true);
    if (read_only) {
      // package_path = <content root>/<xuid>/<title>/<type>/<name>
      std::filesystem::path root = package_path;
      if (!root.has_filename()) root = root.parent_path();
      const std::string name = rex::path_to_utf8(root.filename());
      const auto& extracted = kernel_state_->content_manager()->extracted_marketplace_dir();
      if (!extracted.empty() && root.parent_path() == extracted) {
        // ME3 (2026-12-10): <base>/dlc/<name>: the index goes to <base>/cache like the store's.
        root = extracted;
      } else {
        for (int i = 0; i < 4 && root.has_parent_path(); ++i) root = root.parent_path();
      }
      device->SetIndexPath(root.parent_path() / "cache" / rex::to_path("vfs_index_dlc_" + name + ".bin"));
    }
    device->Initialize();
    mounted = std::move(device);
  }
  if (marketplace) {
    mounted = WrapContentOverlay(std::move(mounted), data);
  }
  fs->RegisterDevice(std::move(mounted));
  fs->RegisterSymbolicLink(root_name_ + ":", device_path_);
}

// content_overlay_root: <root>/<package folder name>/ over the package's own device (see the cvar).
std::unique_ptr<rex::filesystem::Device> ContentPackage::WrapContentOverlay(
    std::unique_ptr<rex::filesystem::Device> device, const XCONTENT_AGGREGATE_DATA& data) {
  std::string overlay_root = REXCVAR_GET(content_overlay_root);
  std::erase(overlay_root, '"');  // string cvars can come back quoted
  if (overlay_root.empty() && REXCVAR_GET(me2_russian_voiceover)) {
    overlay_root = rex::path_to_utf8(rex::to_path(REXCVAR_GET(me2_russian_voiceover_root)) / "dlc");
  }
  if (overlay_root.empty()) return device;
  std::filesystem::path name = package_path_;
  if (!name.has_filename()) name = name.parent_path();
  std::error_code ec;
  const auto dir = std::filesystem::absolute(rex::to_path(overlay_root), ec) / name.filename();
  if (ec) return device;
  // 2026-11-21: the overlay folder may hold just its pack, <name>/<name>.nxpack + .nxidx (the DLC packs' layout,
  // build_dlc_packs.py); the pack wins over loose files.
  std::unique_ptr<rex::filesystem::Device> overlay;
  const char* kind = "folder";
  if (rex::filesystem::PackDevice::Exists(dir)) {
    auto pack = std::make_unique<rex::filesystem::PackDevice>(device_path_, dir);
    if (pack->Initialize()) {
      overlay = std::move(pack);
      kind = "pack";
    } else {
      REXSYS_ERROR("[overlay] DLC '{}': the pack of {} could not be mounted, trying the loose files",
                   data.file_name(), rex::path_to_utf8(dir));
    }
  }
  if (!overlay) {
    if (!std::filesystem::is_directory(dir, ec)) return device;
    auto loose = std::make_unique<rex::filesystem::HostPathDevice>(device_path_, dir, /*read_only=*/true);
    if (!loose->Initialize()) {
      REXSYS_ERROR("[overlay] DLC '{}': {} could not be read, the package alone", data.file_name(),
                   rex::path_to_utf8(dir));
      return device;
    }
    overlay = std::move(loose);
  }
  auto merged = std::make_unique<rex::filesystem::OverlayDevice>(std::move(device), std::move(overlay));
  merged->Initialize();  // the overlay's files into the package's directories (listings too)
  REXSYS_INFO("[overlay] DLC '{}': {} ({}) over its files", data.file_name(), rex::path_to_utf8(dir), kind);
  return merged;
}

ContentPackage::~ContentPackage() {
  auto fs = kernel_state_->file_system();
  fs->UnregisterSymbolicLink(root_name_ + ":");
  fs->UnregisterDevice(device_path_);
}

void ContentPackage::LoadPackageLicenseMask(const std::filesystem::path header_path) {
  if (!ContentPathExists(header_path)) {  // port 313
    return;
  }

  auto file = rex::filesystem::OpenFile(header_path, "rb");
  if (!file) {
    return;
  }

  bool size_ok = true;
  auto file_size = ContentFileSize(header_path, size_ok);
  if (!size_ok || file_size < sizeof(XCONTENT_AGGREGATE_DATA) + sizeof(license_)) {
    fclose(file);
    return;
  }

  fseek(file, sizeof(XCONTENT_AGGREGATE_DATA), SEEK_SET);
  fread(&license_, 1, sizeof(license_), file);
  fclose(file);
}

ContentManager::ContentManager(KernelState* kernel_state, const std::filesystem::path& root_path)
    : kernel_state_(kernel_state), root_path_(root_path) {}

ContentManager::~ContentManager() = default;

void ContentManager::SetSavedGameRoot(const std::filesystem::path& root,
                                      std::function<void(const char*)> written) {
  saved_game_root_ = root;
  saved_game_written_ = std::move(written);
  REXSYS_INFO("[save] saved games and profile settings in {} (everything else in {})",
              rex::path_to_utf8(root), rex::path_to_utf8(root_path_));
}

void ContentManager::NotifySavedGameWritten(const char* what) const {
  if (saved_game_written_) {
    saved_game_written_(what);
  }
}

std::filesystem::path ContentManager::ResolvePackageRoot(uint64_t xuid, XContentType content_type,
                                                         uint32_t title_id) {
  if (title_id == kCurrentlyRunningTitleId) {
    title_id = kernel_state_->title_id();
  }
  auto xuid_str = fmt::format("{:016X}", xuid);
  auto title_id_str = fmt::format("{:08X}", title_id);
  auto content_type_str = fmt::format("{:08X}", uint32_t(content_type));

  // Package root path:
  // content_root/xuid/title_id/content_type/
  return RootFor(content_type) / xuid_str / title_id_str / content_type_str;
}

std::filesystem::path ContentManager::ResolvePackagePath(uint64_t xuid,
                                                         const XCONTENT_AGGREGATE_DATA& data) {
  uint64_t used_xuid = (data.xuid != uint64_t(-1) && data.xuid != 0) ? uint64_t(data.xuid) : xuid;

  // DLCs are stored in common directory
  if (data.content_type == XContentType::kMarketplaceContent) {
    used_xuid = 0;
  }

  // Content path:
  // content_root/xuid/title_id/content_type/data_file_name/
  auto package_root = ResolvePackageRoot(used_xuid, data.content_type, data.title_id);
  auto path = package_root / rex::to_path(data.file_name());
  // ME3 (2026-12-10): a DLC not in the store, extracted in place (SetExtractedMarketplaceDir).
  if (data.content_type == XContentType::kMarketplaceContent && !extracted_marketplace_dir_.empty()) {
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
      auto extracted = extracted_marketplace_dir_ / rex::to_path(data.file_name());
      if (std::filesystem::is_directory(extracted, ec)) {
        return extracted;
      }
    }
  }
  return path;
}

std::filesystem::path ContentManager::ResolvePackageHeaderPath(const std::string_view file_name,
                                                               uint64_t xuid, uint32_t title_id,
                                                               XContentType content_type) const {
  if (title_id == kCurrentlyRunningTitleId) {
    title_id = kernel_state_->title_id();
  }

  if (content_type == XContentType::kMarketplaceContent) {
    xuid = 0;
  }

  auto xuid_str = fmt::format("{:016X}", xuid);
  auto title_id_str = fmt::format("{:08X}", title_id);
  auto content_type_str = fmt::format("{:08X}", uint32_t(content_type));
  std::string final_name = std::string(file_name) + ".header";

  // Header root path:
  // content_root/xuid/title_id/Headers/content_type/filename.header
  return RootFor(content_type) / xuid_str / title_id_str / kGameContentHeaderDirName /
         content_type_str / final_name;
}

std::vector<XCONTENT_AGGREGATE_DATA> ContentManager::ListContent(uint32_t device_id, uint64_t xuid,
                                                                 XContentType content_type,
                                                                 uint32_t title_id) {
  std::vector<XCONTENT_AGGREGATE_DATA> result;

  if (title_id == kCurrentlyRunningTitleId) {
    title_id = kernel_state_->title_id();
  }

  // Search path:
  // content_root/xuid/title_id/type_name/*
  auto package_root = ResolvePackageRoot(xuid, content_type, title_id);
  // ME3 (2026-12-12, ultimate base port 548): names and types only, so the quick listing (one directory read).
  auto file_infos = rex::filesystem::ListFilesQuick(package_root);
  for (const auto& file_info : file_infos) {
    if (file_info.type != rex::filesystem::FileInfo::Type::kDirectory) {
      // Directories only.
      continue;
    }

    // ME3 (2026-12-12, ultimate base port 396, Fable 2 NX / the himdo fork): zeroed records (here, for the extracted
    // DLC below and in InstallContent): the fields not set below were the stack's bytes, and InstallContent's went into
    // the header file.
    XCONTENT_AGGREGATE_DATA content_data{};
    if (XSUCCEEDED(ReadContentHeaderFile(rex::path_to_utf8(file_info.name), xuid, title_id,
                                         content_type, content_data))) {
      result.emplace_back(std::move(content_data));
    } else {
      content_data.device_id = device_id;
      content_data.content_type = content_type;
      content_data.set_display_name(rex::path_to_utf16(file_info.name));
      content_data.set_file_name(rex::path_to_utf8(file_info.name));
      content_data.title_id = title_id;
      content_data.xuid = xuid;
      result.emplace_back(std::move(content_data));
    }
  }

  // What the game sees when it asks for the list of saves. If a profile that exists on disk does not show
  // up here, the problem is the enumeration; if it shows up and is then reported as damaged, the problem
  // is its contents.
  // ME3 (2026-12-10): extracted DLC beside the store (SetExtractedMarketplaceDir), common content of the running title.
  if (content_type == XContentType::kMarketplaceContent && xuid == 0 && !extracted_marketplace_dir_.empty() &&
      title_id == kernel_state_->title_id()) {
    for (const auto& file_info : rex::filesystem::ListFiles(extracted_marketplace_dir_)) {
      if (file_info.type != rex::filesystem::FileInfo::Type::kDirectory) {
        continue;
      }
      const std::string name = rex::path_to_utf8(file_info.name);
      bool listed = false;
      for (const auto& entry : result) {
        listed = listed || entry.file_name() == name;
      }
      if (listed) {
        continue;
      }
      XCONTENT_AGGREGATE_DATA content_data{};  // port 396
      content_data.device_id = device_id;
      content_data.content_type = content_type;
      content_data.set_display_name(rex::path_to_utf16(file_info.name));
      content_data.set_file_name(name);
      content_data.title_id = title_id;
      content_data.xuid = 0;
      result.emplace_back(std::move(content_data));
    }
    REXSYS_INFO("[dlc] list also searched the extracted DLC folder {}", rex::path_to_utf8(extracted_marketplace_dir_));
  }

  REXSYS_INFO("[save] list type {:08X} in {}: {} entry(ies)", uint32_t(content_type),
              rex::path_to_utf8(package_root), result.size());
  for (const auto& entry : result) {
    REXSYS_INFO("[save]   '{}' (displayed as '{}')", entry.file_name(),
                rex::string::to_utf8(entry.display_name()));
  }

  return result;
}

std::unique_ptr<ContentPackage> ContentManager::ResolvePackage(
    const std::string_view root_name, uint64_t xuid, const XCONTENT_AGGREGATE_DATA& data) {
  auto package_path = ResolvePackagePath(xuid, data);
  std::error_code ec;
  if (!std::filesystem::exists(package_path, ec)) {
    return nullptr;
  }
  auto package = std::make_unique<ContentPackage>(kernel_state_, root_name, data, package_path);
  return package;
}

bool ContentManager::ContentExists(uint64_t xuid, const XCONTENT_AGGREGATE_DATA& data) {
  auto path = ResolvePackagePath(xuid, data);
  // Failed guest probes must not unwind through the deferred completion thread.
  std::error_code ec;
  return std::filesystem::exists(path, ec);
}

X_RESULT ContentManager::WriteContentHeaderFile(uint64_t xuid, XCONTENT_AGGREGATE_DATA data,
                                                uint32_t license_mask) {
  if (data.title_id == uint32_t(-1)) {
    data.title_id = kernel_state_->title_id();
  }
  if (data.xuid == uint64_t(-1)) {
    data.xuid = xuid;
  }
  uint64_t used_xuid = (data.xuid != uint64_t(-1) && data.xuid != 0) ? uint64_t(data.xuid) : xuid;

  auto header_path =
      ResolvePackageHeaderPath(data.file_name(), used_xuid, data.title_id, data.content_type);
  auto parent_path = header_path.parent_path();

  if (ContentRobustIo()) {  // port 313
    std::error_code ec;
    if (!ContentMakeFolder(parent_path, ec)) {
      REXSYS_ERROR("[save] header of '{}': could NOT create {} ({})", data.file_name(),
                   rex::path_to_utf8(parent_path), ec.value());
      return X_ERROR_ACCESS_DENIED;
    }
  } else if (!std::filesystem::exists(parent_path)) {
    if (!std::filesystem::create_directories(parent_path)) {
      return X_ERROR_ACCESS_DENIED;
    }
  }

  rex::filesystem::CreateEmptyFile(header_path);

  auto file = rex::filesystem::OpenFile(header_path, "wb");
  if (!file) {
    return X_ERROR_FILE_NOT_FOUND;
  }
  if (ContentRobustIo()) {  // port 313: a short write or a failed close is an error (it was SUCCESS)
    bool written = fwrite(&data, 1, sizeof(XCONTENT_AGGREGATE_DATA), file) == sizeof(XCONTENT_AGGREGATE_DATA);
    if (written && license_mask != 0) {
      written = fwrite(&license_mask, 1, sizeof(license_mask), file) == sizeof(license_mask);
    }
    if (fclose(file) != 0) {
      written = false;
    }
    REXSYS_INFO("[save] header of '{}' {} in {}", data.file_name(), written ? "written" : "FAILED",
                rex::path_to_utf8(header_path));
    if (!written) {
      return X_ERROR_ACCESS_DENIED;
    }
    if (IsSavedGame(data.content_type)) {
      NotifySavedGameWritten("header");
    }
    return X_ERROR_SUCCESS;
  }
  fwrite(&data, 1, sizeof(XCONTENT_AGGREGATE_DATA), file);
  if (license_mask != 0) {
    fwrite(&license_mask, 1, sizeof(license_mask), file);
  }
  const bool ok = fclose(file) == 0;
  REXSYS_INFO("[save] header of '{}' {} in {}", data.file_name(),
              ok ? "written" : "FAILED on close", rex::path_to_utf8(header_path));
  if (IsSavedGame(data.content_type)) {
    NotifySavedGameWritten("header");
  }
  return X_ERROR_SUCCESS;
}

X_RESULT ContentManager::ReadContentHeaderFile(const std::string_view file_name, uint64_t xuid,
                                               uint32_t title_id, XContentType content_type,
                                               XCONTENT_AGGREGATE_DATA& data) const {
  auto header_file_path = ResolvePackageHeaderPath(file_name, xuid, title_id, content_type);
  constexpr uint32_t header_size = sizeof(XCONTENT_AGGREGATE_DATA);

  if (!ContentPathExists(header_file_path)) {  // port 313
    return X_ERROR_FILE_NOT_FOUND;
  }

  auto file = rex::filesystem::OpenFile(header_file_path, "rb");
  if (!file) {
    return X_ERROR_FILE_NOT_FOUND;
  }

  bool size_ok = true;
  auto file_size = ContentFileSize(header_file_path, size_ok);
  if (!size_ok || file_size < header_size) {
    fclose(file);
    return X_ERROR_FILE_NOT_FOUND;
  }

  std::array<uint8_t, header_size> buffer;
  size_t result = fread(buffer.data(), 1, header_size, file);
  fclose(file);

  if (result != header_size) {
    return X_ERROR_FILE_NOT_FOUND;
  }

  std::memcpy(&data, buffer.data(), buffer.size());
  return X_ERROR_SUCCESS;
}

X_RESULT ContentManager::CreateContent(const std::string_view root_name, uint64_t xuid,
                                       const XCONTENT_AGGREGATE_DATA& data) {
  {
    auto global_lock = global_critical_region_.Acquire();
    if (open_packages_.count(string::string_key_case(root_name))) {
      return X_ERROR_ALREADY_EXISTS;
    }
  }

  auto package_path = ResolvePackagePath(xuid, data);
  REXSYS_INFO("[save] create '{}' (root {}) in {}", data.file_name(), root_name,
              rex::path_to_utf8(package_path));
  std::error_code ec;
  if (std::filesystem::exists(package_path, ec)) {
    REXSYS_WARN("[save] create '{}': it already existed, returning ALREADY_EXISTS", data.file_name());
    return X_ERROR_ALREADY_EXISTS;
  }
  // port 313: a folder made meanwhile (create_directories says false) is made.
  if (ContentRobustIo() ? !ContentMakeFolder(package_path, ec)
                        : !std::filesystem::create_directories(package_path, ec)) {
    REXSYS_ERROR("[save] create '{}': could NOT create {}", data.file_name(),
                 rex::path_to_utf8(package_path));
    return X_ERROR_ACCESS_DENIED;
  }
  auto package = ResolvePackage(root_name, xuid, data);
  assert_not_null(package);

  {
    auto global_lock = global_critical_region_.Acquire();
    if (open_packages_.count(string::string_key_case(root_name))) {
      return X_ERROR_ALREADY_EXISTS;
    }
    open_packages_.insert({string::string_key_case::create(root_name), package.release()});
  }
  return X_ERROR_SUCCESS;
}

X_RESULT ContentManager::OpenContent(const std::string_view root_name, uint64_t xuid,
                                     const XCONTENT_AGGREGATE_DATA& data,
                                     uint32_t& content_license) {
  {
    auto global_lock = global_critical_region_.Acquire();
    if (open_packages_.count(string::string_key_case(root_name))) {
      return X_ERROR_ALREADY_EXISTS;
    }
  }

  auto package_path = ResolvePackagePath(xuid, data);
  std::error_code ec;
  if (!std::filesystem::exists(package_path, ec)) {
    REXSYS_WARN("[save] open '{}': {} does not exist", data.file_name(),
                rex::path_to_utf8(package_path));
    return X_ERROR_FILE_NOT_FOUND;
  }
  // What the game will find inside. If this says EMPTY and the profile is then reported as damaged, the
  // failure was in saving; if it lists the files with their sizes, the failure is in reading them or in
  // the contents themselves.
  REXSYS_INFO("[save] open '{}' (root {}) in {} -> {}", data.file_name(), root_name,
              rex::path_to_utf8(package_path), ThatHasInside(package_path));
  auto package = ResolvePackage(root_name, xuid, data);
  assert_not_null(package);
  const auto header_path =
      ResolvePackageHeaderPath(data.file_name(), xuid, kernel_state_->title_id(), data.content_type);
  package->LoadPackageLicenseMask(header_path);
  if (data.content_type == XContentType::kMarketplaceContent && !std::filesystem::exists(header_path, ec)) {
    // ME3 (2026-12-10, as the Watch Dogs tree): extracted DLC (no .header with the STFS licenses): fully licensed.
    package->SetPackageLicense(0xFFFFFFFFu);
  }
  content_license = package->GetPackageLicense();

  {
    auto global_lock = global_critical_region_.Acquire();
    if (open_packages_.count(string::string_key_case(root_name))) {
      return X_ERROR_ALREADY_EXISTS;
    }
    open_packages_.insert({string::string_key_case::create(root_name), package.release()});
  }
  return X_ERROR_SUCCESS;
}

X_RESULT ContentManager::CloseContent(const std::string_view root_name) {
  ContentPackage* package = nullptr;
  {
    auto global_lock = global_critical_region_.Acquire();
    // Some games use different casing between Create and Close (e.g. "save" vs "SAVE")
    auto it = open_packages_.find(string::string_key_case(root_name));
    if (it == open_packages_.end()) {
      return X_ERROR_FILE_NOT_FOUND;
    }
    package = DetachPackage(it);
  }
  // The path and name are recorded before destroying the package, which is what holds them.
  const std::filesystem::path path = package->package_path();
  const std::string name = package->GetPackageContentData().file_name();
  const XContentType content_type = package->GetPackageContentData().content_type;
  delete package;  // unmounts the guest drive: from here on the files are in place

  REXSYS_INFO("[save] close '{}' (root {}) in {} -> {}", name, root_name,
              rex::path_to_utf8(path), ThatHasInside(path));
  CopyForTheUser(name, path);
  if (IsSavedGame(content_type)) {
    NotifySavedGameWritten("close");
  }
  return X_ERROR_SUCCESS;
}

X_RESULT ContentManager::GetContentThumbnail(uint64_t xuid, const XCONTENT_AGGREGATE_DATA& data,
                                             std::vector<uint8_t>* buffer) {
  auto global_lock = global_critical_region_.Acquire();
  auto package_path = ResolvePackagePath(xuid, data);
  auto thumb_path = package_path / kThumbnailFileName;
  if (std::filesystem::exists(thumb_path)) {
    auto file = rex::filesystem::OpenFile(thumb_path, "rb");
    fseek(file, 0, SEEK_END);
    size_t file_len = ftell(file);
    fseek(file, 0, SEEK_SET);
    buffer->resize(file_len);
    fread(const_cast<uint8_t*>(buffer->data()), 1, buffer->size(), file);
    fclose(file);
    return X_ERROR_SUCCESS;
  } else {
    return X_ERROR_FILE_NOT_FOUND;
  }
}

X_RESULT ContentManager::SetContentThumbnail(uint64_t xuid, const XCONTENT_AGGREGATE_DATA& data,
                                             std::vector<uint8_t> buffer) {
  auto global_lock = global_critical_region_.Acquire();
  auto package_path = ResolvePackagePath(xuid, data);
  std::filesystem::create_directories(package_path);
  if (std::filesystem::exists(package_path)) {
    auto thumb_path = package_path / kThumbnailFileName;
    auto file = rex::filesystem::OpenFile(thumb_path, "wb");
    if (!file) {
      return X_ERROR_ACCESS_DENIED;
    }
    fwrite(buffer.data(), 1, buffer.size(), file);
    fclose(file);
    if (IsSavedGame(data.content_type)) {
      NotifySavedGameWritten("thumbnail");
    }
    return X_ERROR_SUCCESS;
  } else {
    return X_ERROR_FILE_NOT_FOUND;
  }
}

X_RESULT ContentManager::DeleteContent(uint64_t xuid, const XCONTENT_AGGREGATE_DATA& data) {
  auto global_lock = global_critical_region_.Acquire();

  if (IsContentOpen(data)) {
    // TODO(Gliniak): Get real error code for this case.
    return X_ERROR_ACCESS_DENIED;
  }

  auto package_path = ResolvePackagePath(xuid, data);
  std::error_code ec;
  auto dir_removed = std::filesystem::remove_all(package_path, ec);
  // ME3 (2026-12-12, ultimate base port 396, Fable 2 NX / the himdo fork): the delete counts only when the folder is
  // gone (a file held open elsewhere left it, and SUCCESS was returned); the same in UnmountAndDeleteContent.
  if (ec ||
      std::filesystem::status(package_path, ec).type() != std::filesystem::file_type::not_found) {
    return X_ERROR_ACCESS_DENIED;
  }

  uint64_t used_xuid = (data.xuid != uint64_t(-1) && data.xuid != 0) ? uint64_t(data.xuid) : xuid;
  auto header_path =
      ResolvePackageHeaderPath(data.file_name(), used_xuid, data.title_id, data.content_type);
  std::error_code ec2;
  bool header_removed = std::filesystem::remove(header_path, ec2);

  if (dir_removed > 0 || header_removed) {
    if (IsSavedGame(data.content_type)) {
      NotifySavedGameWritten("delete");
    }
    return X_ERROR_SUCCESS;
  }
  return X_ERROR_FILE_NOT_FOUND;
}

X_RESULT ContentManager::UnmountContent(uint64_t xuid, const XCONTENT_AGGREGATE_DATA& data) {
  ContentPackage* package = nullptr;
  {
    auto global_lock = global_critical_region_.Acquire();
    auto it = FindOpenPackageByData(data);
    if (it == open_packages_.end()) {
      return X_ERROR_FILE_NOT_FOUND;
    }
    package = DetachPackage(it);
  }
  delete package;
  return X_ERROR_SUCCESS;
}

X_RESULT ContentManager::UnmountAndDeleteContent(uint64_t xuid,
                                                 const XCONTENT_AGGREGATE_DATA& data) {
  // Unmount phase: tolerant of not-mounted state
  ContentPackage* package = nullptr;
  {
    auto global_lock = global_critical_region_.Acquire();
    auto it = FindOpenPackageByData(data);
    if (it != open_packages_.end()) {
      package = DetachPackage(it);
    }
  }
  delete package;

  // Delete phase: remove package directory and .header file
  auto package_path = ResolvePackagePath(xuid, data);

  uint64_t used_xuid = (data.xuid != uint64_t(-1) && data.xuid != 0) ? uint64_t(data.xuid) : xuid;
  auto header_path =
      ResolvePackageHeaderPath(data.file_name(), used_xuid, data.title_id, data.content_type);

  std::error_code ec;
  auto dir_removed = std::filesystem::remove_all(package_path, ec);
  if (ec ||
      std::filesystem::status(package_path, ec).type() != std::filesystem::file_type::not_found) {  // port 396
    return X_ERROR_ACCESS_DENIED;
  }

  std::error_code ec2;
  bool header_removed = std::filesystem::remove(header_path, ec2);

  if (dir_removed > 0 || header_removed) {
    if (IsSavedGame(data.content_type)) {
      NotifySavedGameWritten("delete");
    }
    return X_ERROR_SUCCESS;
  }
  return X_ERROR_FILE_NOT_FOUND;
}

std::filesystem::path ContentManager::ResolveGameUserContentPath() {
  auto title_id = fmt::format("{:08X}", kernel_state_->title_id());
  auto user_name = rex::to_path(kernel_state_->user_profile()->name());

  // Per-game per-profile data location:
  // content_root/title_id/profile/user_name (with a saved-game root: there, next to the saves)
  return (saved_game_root_.empty() ? root_path_ : saved_game_root_) / title_id /
         kGameUserContentDirName / user_name;
}

std::unordered_map<string::string_key_case, ContentPackage*,
                   string::string_key_case::Hash>::iterator
ContentManager::FindOpenPackageByData(const XCONTENT_AGGREGATE_DATA& data) {
  // Resolve kCurrentlyRunningTitleId so both sides compare actual title IDs.
  uint32_t query_title = data.title_id;
  if (query_title == kCurrentlyRunningTitleId) {
    query_title = kernel_state_->title_id();
  }

  for (auto it = open_packages_.begin(); it != open_packages_.end(); ++it) {
    const auto& pkg = it->second->GetPackageContentData();

    uint32_t pkg_title = pkg.title_id;
    if (pkg_title == kCurrentlyRunningTitleId) {
      pkg_title = kernel_state_->title_id();
    }

    // Match on content_type + file_name + resolved title_id.
    // device_id is a virtual storage selector, not a content identifier.
    if (data.content_type == pkg.content_type && data.file_name() == pkg.file_name() &&
        query_title == pkg_title) {
      return it;
    }
  }
  return open_packages_.end();
}

ContentPackage* ContentManager::DetachPackage(
    std::unordered_map<string::string_key_case, ContentPackage*,
                       string::string_key_case::Hash>::iterator it) {
  CloseOpenedFilesFromContent(it->first.view());
  ContentPackage* package = it->second;
  open_packages_.erase(it);
  return package;
}

bool ContentManager::IsContentOpen(const XCONTENT_AGGREGATE_DATA& data) const {
  return std::any_of(open_packages_.cbegin(), open_packages_.cend(), [&data](const auto& content) {
    return data == content.second->GetPackageContentData();
  });
}

std::filesystem::path ContentManager::GetOpenPackagePath(const std::string_view root_name) const {
  auto it = open_packages_.find(string::string_key_case(root_name));
  if (it == open_packages_.end()) {
    return {};
  }
  return it->second->package_path();
}

void ContentManager::CloseOpenedFilesFromContent(const std::string_view root_name) {
  // TODO(Gliniak): Cleanup this code to care only about handles
  // related to provided content
  const std::vector<object_ref<XFile>> all_files_handles =
      kernel_state_->object_table()->GetObjectsByType<XFile>(XObject::Type::File);

  std::string resolved_path = "";
  kernel_state_->file_system()->FindSymbolicLink(std::string(root_name) + ':', resolved_path);

  for (const object_ref<XFile>& file : all_files_handles) {
    std::string file_path = file->entry()->absolute_path();
    bool is_file_inside_content = rex::string::utf8_starts_with(file_path, resolved_path);

    if (is_file_inside_content) {
      file->ReleaseHandle();
    }
  }
}

static X_RESULT ExtractEntryBase(rex::filesystem::Entry* entry,
                                 const std::filesystem::path& base_path) {
  auto dest_path = base_path / rex::to_path(rex::string::utf8_fix_path_separators(entry->path()));

  if (entry->attributes() & rex::filesystem::kFileAttributeDirectory) {
    std::error_code ec;
    std::filesystem::create_directories(dest_path, ec);
    if (ec) {
      return X_ERROR_ACCESS_DENIED;
    }
    return X_ERROR_SUCCESS;
  }

  // Ensure parent directory exists
  std::error_code ec;
  std::filesystem::create_directories(dest_path.parent_path(), ec);

  rex::filesystem::File* in_file = nullptr;
  X_STATUS status = entry->Open(rex::filesystem::FileAccess::kFileReadData, &in_file);
  if (status != X_STATUS_SUCCESS) {
    return X_ERROR_ACCESS_DENIED;
  }

  auto out_file = rex::filesystem::OpenFile(dest_path, "wb");
  if (!out_file) {
    in_file->Destroy();
    return X_ERROR_ACCESS_DENIED;
  }

  constexpr size_t kBufferSize = 4 * 1024 * 1024;  // 4 MiB
  auto buffer = std::make_unique<uint8_t[]>(kBufferSize);
  size_t remaining = entry->size();
  size_t offset = 0;

  while (remaining > 0) {
    size_t bytes_read = 0;
    size_t to_read = std::min(remaining, kBufferSize);
    in_file->ReadSync(std::span<uint8_t>(buffer.get(), to_read), offset, &bytes_read);
    if (bytes_read == 0) {
      break;
    }
    fwrite(buffer.get(), 1, bytes_read, out_file);
    offset += bytes_read;
    remaining -= bytes_read;
  }

  fclose(out_file);
  in_file->Destroy();
  return X_ERROR_SUCCESS;
}

// ME3 (2026-12-12, ultimate base port 313, deadpool-nx v1.0.1; deadpool_content_robust_io): the entry's path without
// leading or trailing separators (base_path / "/x" is "/x", outside the install folder), folders already there
// accepted, and every read, write and close checked (a failed read stopped the copy and still returned SUCCESS).
static X_RESULT ExtractEntryRobust(rex::filesystem::Entry* entry,
                                   const std::filesystem::path& base_path) {
  std::string rel = rex::string::utf8_fix_path_separators(entry->path());
  while (!rel.empty() && (rel.front() == '/' || rel.front() == '\\')) {
    rel.erase(rel.begin());
  }
  while (!rel.empty() && (rel.back() == '/' || rel.back() == '\\')) {
    rel.pop_back();
  }

  if (entry->attributes() & rex::filesystem::kFileAttributeDirectory) {
    if (rel.empty()) {
      return X_ERROR_SUCCESS;
    }
    std::error_code ec;
    return ContentMakeFolder(base_path / rex::to_path(rel), ec) ? X_ERROR_SUCCESS : X_ERROR_ACCESS_DENIED;
  }

  if (rel.empty()) {
    return X_ERROR_ACCESS_DENIED;
  }
  auto dest_path = base_path / rex::to_path(rel);

  // Ensure parent directory exists
  auto parent_path = dest_path.parent_path();
  if (!parent_path.empty()) {
    std::error_code ec;
    if (!ContentMakeFolder(parent_path, ec)) {
      return X_ERROR_ACCESS_DENIED;
    }
  }

  rex::filesystem::File* in_file = nullptr;
  X_STATUS status = entry->Open(rex::filesystem::FileAccess::kFileReadData, &in_file);
  if (status != X_STATUS_SUCCESS || !in_file) {
    return X_ERROR_ACCESS_DENIED;
  }

  auto out_file = rex::filesystem::OpenFile(dest_path, "wb");
  if (!out_file) {
    in_file->Destroy();
    return X_ERROR_ACCESS_DENIED;
  }

  constexpr size_t kBufferSize = 1 * 1024 * 1024;  // 1 MiB (deadpool-nx: was 4, and for every file)
  size_t remaining = entry->size();
  std::unique_ptr<uint8_t[]> buffer;
  if (remaining > 0) {
    buffer = std::make_unique<uint8_t[]>(std::min<size_t>(remaining, kBufferSize));
  }
  size_t offset = 0;
  bool io_ok = true;

  while (remaining > 0) {
    size_t bytes_read = 0;
    size_t to_read = std::min(remaining, kBufferSize);
    X_STATUS read_status =
        in_file->ReadSync(std::span<uint8_t>(buffer.get(), to_read), offset, &bytes_read);
    if (read_status != X_STATUS_SUCCESS || bytes_read == 0) {
      REXSYS_ERROR("[dlc] unpack: read of '{}' failed at {} ({:08X})", rel, offset, uint32_t(read_status));
      io_ok = false;
      break;
    }
    if (fwrite(buffer.get(), 1, bytes_read, out_file) != bytes_read) {
      REXSYS_ERROR("[dlc] unpack: write of {} failed at {}", rex::path_to_utf8(dest_path), offset);
      io_ok = false;
      break;
    }
    offset += bytes_read;
    remaining -= bytes_read;
  }

  if (fclose(out_file) != 0) {
    io_ok = false;
  }
  in_file->Destroy();
  return io_ok ? X_ERROR_SUCCESS : X_ERROR_ACCESS_DENIED;
}

static X_RESULT ExtractEntry(rex::filesystem::Entry* entry,
                             const std::filesystem::path& base_path) {
  return ContentRobustIo() ? ExtractEntryRobust(entry, base_path) : ExtractEntryBase(entry, base_path);
}

X_RESULT ContentManager::InstallContent(const std::filesystem::path& package_path) {
  if (!ContentPathExists(package_path)) {  // port 313
    return X_ERROR_FILE_NOT_FOUND;
  }

  // Mount the STFS package as a virtual filesystem device
  auto device = std::make_unique<rex::filesystem::StfsContainerDevice>("", package_path);
  if (!device->Initialize()) {
    return X_ERROR_ACCESS_DENIED;
  }

  // Derive install destination:
  // root_path_/0000000000000000/{title_id}/00000002/{filename}/
  auto file_name = rex::path_to_utf8(package_path.filename());

  XCONTENT_AGGREGATE_DATA content_data{};  // port 396
  content_data.device_id = static_cast<uint32_t>(DummyDeviceId::HDD);
  content_data.content_type = XContentType::kMarketplaceContent;
  content_data.title_id = kernel_state_->title_id();
  content_data.xuid = 0;
  content_data.set_file_name(file_name);

  // Read display name from STFS metadata
  auto display_name = device->header().metadata.display_name(rex::system::XLanguage::kEnglish);
  if (!display_name.empty()) {
    content_data.set_display_name(display_name);
  } else {
    content_data.set_display_name(rex::path_to_utf16(package_path.filename()));
  }

  auto install_path = ResolvePackagePath(0, content_data);

  // Create destination directory
  std::error_code ec;
  std::filesystem::create_directories(install_path, ec);
  std::error_code check_ec;
  if (ec && (!ContentRobustIo() || !std::filesystem::is_directory(install_path, check_ec))) {  // port 313
    return X_ERROR_ACCESS_DENIED;
  }

  // Extract all files breadth-first
  auto* root = device->ResolvePath("");
  if (!root) {
    return X_ERROR_ACCESS_DENIED;
  }

  std::queue<rex::filesystem::Entry*> queue;
  queue.push(root);

  while (!queue.empty()) {
    auto* entry = queue.front();
    queue.pop();

    for (auto& child : entry->children()) {
      queue.push(child.get());
    }

    auto result = ExtractEntry(entry, install_path);
    if (result != X_ERROR_SUCCESS) {
      return result;
    }
  }

  // Compute license mask from STFS header licenses
  uint32_t license_mask = 0;
  for (size_t i = 0; i < 0x10; i++) {
    if (device->header().header.licenses[i].license_flags) {
      license_mask |= device->header().header.licenses[i].license_bits;
    }
  }

  // Write .header file
  return WriteContentHeaderFile(0, content_data, license_mask);
}

}  // namespace xam
}  // namespace system
}  // namespace rex
