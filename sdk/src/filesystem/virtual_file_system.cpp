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

#include <atomic>
#include <cctype>

#include <rex/filesystem/vfs.h>
#include <rex/logging.h>
#include <rex/string.h>

#include <rex/filesystem/devices/host_path_entry.h>

REXCVAR_DEFINE_BOOL(allow_game_relative_writes, false, "Filesystem",
                    "Not useful to non-developers. Allows code to write to paths "
                    "relative to game://. Used for "
                    "generating test data to compare with original hardware.");

namespace rex::filesystem {

namespace {
// ME3 (2026-12-24): never the same for two file systems nor for two states of one.
uint64_t NextTreeVersion() {
  static std::atomic<uint64_t> next{1};
  return next.fetch_add(1, std::memory_order_relaxed);
}
std::atomic<OpenObserver> g_open_observer{nullptr};
}  // namespace
void SetOpenObserver(OpenObserver observer) { g_open_observer.store(observer, std::memory_order_release); }

VirtualFileSystem::VirtualFileSystem() : tree_version_(NextTreeVersion()) {}

VirtualFileSystem::~VirtualFileSystem() {
  // Delete all devices.
  // This will explode if anyone is still using data from them.
  devices_.clear();
  symlinks_.clear();
}

bool VirtualFileSystem::RegisterDevice(std::unique_ptr<Device> device) {
  auto global_lock = global_critical_region_.Acquire();
  devices_.emplace_back(std::move(device));
  tree_version_.store(NextTreeVersion(), std::memory_order_release);
  return true;
}

bool VirtualFileSystem::UnregisterDevice(const std::string_view path) {
  auto global_lock = global_critical_region_.Acquire();
  for (auto it = devices_.begin(); it != devices_.end(); ++it) {
    if ((*it)->mount_path() == path) {
      REXFS_DEBUG("Unregistered device: {}", (*it)->mount_path());
      tree_version_.store(NextTreeVersion(), std::memory_order_release);
      devices_.erase(it);
      return true;
    }
  }
  return false;
}

bool VirtualFileSystem::RegisterSymbolicLink(const std::string_view path,
                                             const std::string_view target) {
  auto global_lock = global_critical_region_.Acquire();
  symlinks_.insert({std::string(path), std::string(target)});
  tree_version_.store(NextTreeVersion(), std::memory_order_release);
  REXFS_DEBUG("Registered symbolic link: {} => {}", path, target);

  return true;
}

bool VirtualFileSystem::UnregisterSymbolicLink(const std::string_view path) {
  auto global_lock = global_critical_region_.Acquire();
  auto it = std::find_if(symlinks_.cbegin(), symlinks_.cend(), [&](const auto& s) {
    return rex::string::utf8_equal_case(path, s.first);
  });
  if (it == symlinks_.end()) {
    return false;
  }
  REXFS_DEBUG("Unregistered symbolic link: {} => {}", it->first, it->second);

  symlinks_.erase(it);
  tree_version_.store(NextTreeVersion(), std::memory_order_release);
  return true;
}

bool VirtualFileSystem::FindSymbolicLink(const std::string_view path, std::string& target) {
  auto it = std::find_if(symlinks_.cbegin(), symlinks_.cend(), [&](const auto& s) {
    return rex::string::utf8_starts_with_case(path, s.first);
  });
  if (it == symlinks_.cend()) {
    return false;
  }
  target = (*it).second;
  return true;
}

bool VirtualFileSystem::ResolveSymbolicLink(const std::string_view path, std::string& result) {
  result = path;
  bool was_resolved = false;
  while (true) {
    auto it = std::find_if(symlinks_.cbegin(), symlinks_.cend(), [&](const auto& s) {
      return rex::string::utf8_starts_with_case(result, s.first);
    });
    if (it == symlinks_.cend()) {
      break;
    }
    // Found symlink!
    auto target_path = (*it).second;
    auto relative_path = result.substr((*it).first.size());
    result = target_path + relative_path;
    was_resolved = true;
  }
  return was_resolved;
}

Entry* VirtualFileSystem::ResolvePath(const std::string_view path) {
  // ME3 (2026-12-24, filesystem_name_index): the game opens file after file of one folder. Each thread remembers the
  // last folder it resolved on a frozen device (Entry::FreezeChildren: it never changes), so the next open of that
  // folder takes no lock and allocates nothing. A new or removed device or link changes tree_version_.
  struct Last {
    uint64_t version = 0;
    std::string path;
    Entry* entry = nullptr;
  };
  static thread_local Last last;
  const uint64_t version = tree_version_.load(std::memory_order_acquire);
  if (last.version == version && last.path == path) return last.entry;

  auto global_lock = global_critical_region_.Acquire();

  // Resolve relative paths
  auto normalized_path(rex::string::utf8_canonicalize_guest_path(path));

  // Resolve symlinks.
  std::string resolved_path;
  bool had_symlink = ResolveSymbolicLink(normalized_path, resolved_path);
  if (had_symlink) {
    normalized_path = resolved_path;
  }

  // Find the device.
  auto it = std::find_if(devices_.cbegin(), devices_.cend(), [&](const auto& d) {
    return rex::string::utf8_starts_with_case(normalized_path, d->mount_path());
  });
  if (it == devices_.cend()) {
    REXFS_WARN("VFS: '{}' -> [no device]", path);
    // Supress logging the error for ShaderDumpxe:\CompareBackEnds as this is
    // not an actual problem nor something we care about.
    if (path != "ShaderDumpxe:\\CompareBackEnds") {
      REXFS_ERROR("ResolvePath({}) failed - device not found", path);
    }
    return nullptr;
  }

  const auto& device = *it;
  auto relative_path = normalized_path.substr(device->mount_path().size());
  auto* entry = device->ResolvePath(relative_path);

  if (entry) {
    if (had_symlink) {
      REXFS_TRACE("VFS resolved '{}' via symlink '{}' on device '{}' -> '{}'", path,
                  normalized_path, device->mount_path(), entry->absolute_path());
    } else {
      REXFS_TRACE("VFS resolved '{}' on device '{}' -> '{}'", path, device->mount_path(),
                  entry->absolute_path());
    }
  } else {
    if (had_symlink) {
      REXFS_DEBUG("VFS: entry not found for '{}' (via symlink '{}') on device '{}'", path,
                  normalized_path, device->mount_path());
    } else {
      REXFS_DEBUG("VFS: entry not found for '{}' on device '{}'", path, device->mount_path());
    }
  }

  if (entry && entry->frozen()) {
    last.version = version;
    last.path.assign(path);
    last.entry = entry;
  }
  return entry;
}

Entry* VirtualFileSystem::CreatePath(const std::string_view path, uint32_t attributes) {
  // Create all required directories recursively.
  auto path_parts = rex::string::utf8_split_path(path);
  if (path_parts.empty()) {
    return nullptr;
  }
  auto partial_path = std::string(path_parts[0]);
  auto partial_entry = ResolvePath(partial_path);
  if (!partial_entry) {
    return nullptr;
  }
  auto parent_entry = partial_entry;
  for (size_t i = 1; i < path_parts.size() - 1; ++i) {
    partial_path = rex::string::utf8_join_guest_paths(partial_path, path_parts[i]);
    auto child_entry = ResolvePath(partial_path);
    if (!child_entry) {
      child_entry = parent_entry->CreateEntry(path_parts[i], kFileAttributeDirectory);
    }
    if (!child_entry) {
      return nullptr;
    }
    parent_entry = child_entry;
  }
  return parent_entry->CreateEntry(path_parts[path_parts.size() - 1], attributes);
}

bool VirtualFileSystem::DeletePath(const std::string_view path) {
  auto entry = ResolvePath(path);
  if (!entry) {
    return false;
  }
  auto parent = entry->parent();
  if (!parent) {
    // Can't delete root.
    return false;
  }
  return parent->Delete(entry);
}

void VirtualFileSystem::SetExtensionFallback(const std::string& from, const std::string& to) {
  fallback_from_ = from;
  fallback_to_ = to;
  fallback_set_.store(!from.empty() && !to.empty(), std::memory_order_release);
  REXFS_INFO("VFS: missing *.{} files open as *.{}", from, to);
}

void VirtualFileSystem::AddFileAlias(const std::string& from, const std::string& to) {
  if (from.empty() || to.empty()) return;
  std::string key = from;
  for (char& c : key) c = char(std::tolower(static_cast<unsigned char>(c)));
  aliases_.emplace_back(std::move(key), to);
  aliases_set_.store(true, std::memory_order_release);
  REXFS_INFO("VFS: {} opens as {}", from, to);
}

std::string VirtualFileSystem::AliasName(const std::string_view file_name) const {
  for (const auto& [from, to] : aliases_) {
    if (from.size() != file_name.size()) continue;
    bool same = true;
    for (size_t i = 0; i < from.size() && same; ++i)
      same = std::tolower(static_cast<unsigned char>(file_name[i])) == static_cast<unsigned char>(from[i]);
    if (same) return to;
  }
  return {};
}

std::string VirtualFileSystem::FallbackName(const std::string_view file_name) const {
  const size_t dot = file_name.rfind('.');
  if (dot == std::string_view::npos || file_name.size() - dot - 1 != fallback_from_.size()) return {};
  for (size_t i = 0; i < fallback_from_.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(file_name[dot + 1 + i])) !=
        std::tolower(static_cast<unsigned char>(fallback_from_[i]))) {
      return {};
    }
  }
  return std::string(file_name.substr(0, dot + 1)) + fallback_to_;
}

X_STATUS VirtualFileSystem::OpenFile(Entry* root_entry, const std::string_view path,
                                     FileDisposition creation_disposition, uint32_t desired_access,
                                     bool is_directory, bool is_non_directory, File** out_file,
                                     FileAction* out_action) {
  // TODO(gibbed): should 'is_directory' remain as a bool or should it be
  // flipped to a generic FileAttributeFlags?

  // Cleanup access.
  if (desired_access & FileAccess::kGenericRead) {
    desired_access |= FileAccess::kFileReadData;
  }
  if (desired_access & FileAccess::kGenericWrite) {
    desired_access |= FileAccess::kFileWriteData;
  }
  if (desired_access & FileAccess::kGenericAll) {
    desired_access |= FileAccess::kFileReadData | FileAccess::kFileWriteData;
  }

  // Lookup host device/parent path.
  // If no device or parent, fail.
  Entry* parent_entry = nullptr;
  Entry* entry = nullptr;

  auto base_path = rex::string::utf8_find_base_guest_path(path);
  if (!base_path.empty()) {
    parent_entry = !root_entry ? ResolvePath(base_path) : root_entry->ResolvePath(base_path);
    if (!parent_entry) {
      // ME3 (2026-12-12, ultimate base port 396, Fable 2 NX, diagnostic): a folder that does not resolve (a device not
      // mounted, a stale link) said nothing; the first 32 a run are logged.
      static std::atomic<uint32_t> logged{0};
      if (logged.fetch_add(1, std::memory_order_relaxed) < 32)
        REXFS_WARN("[io] open '{}': its folder '{}' does not resolve (no device or link for it)", path, base_path);
      *out_action = FileAction::kDoesNotExist;
      return X_STATUS_NO_SUCH_FILE;
    }

    auto file_name = rex::string::utf8_find_name_from_guest_path(path);
    entry = nullptr;
    // Dunwall (2026-11-09, AddFileAlias): a read of an aliased name opens its replacement when that exists.
    if (aliases_set_.load(std::memory_order_acquire) &&
        !(desired_access & (FileAccess::kFileWriteData | FileAccess::kFileAppendData)) &&
        (creation_disposition == FileDisposition::kOpen || creation_disposition == FileDisposition::kOpenIf)) {
      const std::string alias = AliasName(file_name);
      if (!alias.empty() && (entry = parent_entry->GetChild(alias)) != nullptr) {
        REXFS_DEBUG("VFS: '{}' opens '{}' (alias)", path, alias);
      }
    }
    if (!entry) entry = parent_entry->GetChild(file_name);
    if (!entry && fallback_set_.load(std::memory_order_acquire) &&
        !(desired_access & (FileAccess::kFileWriteData | FileAccess::kFileAppendData)) &&
        (creation_disposition == FileDisposition::kOpen || creation_disposition == FileDisposition::kOpenIf)) {
      const std::string fallback = FallbackName(file_name);
      if (!fallback.empty() && (entry = parent_entry->GetChild(fallback)) != nullptr) {
        REXFS_DEBUG("VFS: '{}' does not exist, opening '{}'", path, fallback);
      }
    }
  } else {
    entry = !root_entry ? ResolvePath(path) : root_entry->GetChild(path);
  }

  if (entry) {
    if (entry->attributes() & kFileAttributeDirectory && is_non_directory) {
      return X_STATUS_FILE_IS_A_DIRECTORY;
    }
    if (const OpenObserver observer = g_open_observer.load(std::memory_order_acquire))
      observer(rex::string::utf8_find_name_from_guest_path(path));

    /*
     * If the cached entry does not exist on host anymore, invalidate it.
     *
     * Only on writable devices. This was a stat to the SD on every successful open, and on a
     * read-only device (the game data) it can never say no: the file was there at mount time and
     * nobody deletes it during play. On writable devices (saves and profiles) it is needed, because
     * the game itself deletes and recreates files and the in-memory entry goes stale; that case is
     * unchanged.
     */
    if (parent_entry && !parent_entry->is_read_only()) {
      const auto* host_path_entry = dynamic_cast<const HostPathEntry*>(parent_entry);
      if (host_path_entry) {
        const auto file_path = host_path_entry->host_path() / rex::to_path(entry->name());
        // ME3 (2026-12-13, port 203; sims3-nx via the ultimate base): a file held open for writing can fail its status
        // check with an I/O error on Horizon; only a real "not found" clears the entry (the throw ended the game).
        std::error_code exists_error;
        if (!std::filesystem::exists(file_path, exists_error) && !exists_error) {
          entry->Delete();
          entry = nullptr;
        }
      }
    }
  }

  // Check if exists (if we need it to), or that it doesn't (if it shouldn't).
  switch (creation_disposition) {
    case FileDisposition::kOpen:
    case FileDisposition::kOverwrite:
      // Must exist.
      if (!entry) {
        *out_action = FileAction::kDoesNotExist;
        return X_STATUS_NO_SUCH_FILE;
      }
      break;
    case FileDisposition::kCreate:
      // Must not exist.
      if (entry) {
        *out_action = FileAction::kExists;
        return X_STATUS_OBJECT_NAME_COLLISION;
      }
      break;
    default:
      // Either way, ok.
      break;
  }

  // Verify permissions.
  bool wants_write =
      desired_access & FileAccess::kFileWriteData || desired_access & FileAccess::kFileAppendData;
  if (wants_write &&
      ((parent_entry && parent_entry->is_read_only()) || (entry && entry->is_read_only()))) {
    // Match Xenia behavior: downgrade to read access instead of failing.
    REXFS_WARN("Attempted to open read-only file/dir for write: {}", path);
    desired_access = FileAccess::kGenericRead | FileAccess::kFileReadData;
  }

  bool created = false;
  if (!entry) {
    // Remember that we are creating this new, instead of replacing.
    created = true;
    *out_action = FileAction::kCreated;
  } else {
    // May need to delete, if it exists.
    switch (creation_disposition) {
      case FileDisposition::kCreate:
        // Shouldn't be possible to hit this.
        assert_always();
        return X_STATUS_ACCESS_DENIED;
      case FileDisposition::kSuperscede:
        // Replace (by delete + recreate). ME3 (2026-12-13, port 203; sims3-nx via the ultimate base): Horizon cannot
        // delete an open file, so an open one is truncated instead, as kOverwrite does.
        if (entry->Delete()) {
          entry = nullptr;
        } else if (!entry->Truncate()) {
          return X_STATUS_ACCESS_DENIED;
        }
        *out_action = FileAction::kSuperseded;
        break;
      case FileDisposition::kOpen:
      case FileDisposition::kOpenIf:
        // Normal open.
        *out_action = FileAction::kOpened;
        break;
      case FileDisposition::kOverwrite:
      case FileDisposition::kOverwriteIf:
        // Overwrite by delete + recreate, or truncate if delete fails
        // (host file may be briefly locked by cloud sync, AV, etc.).
        if (entry->Delete()) {
          entry = nullptr;
        } else if (!entry->Truncate()) {
          return X_STATUS_ACCESS_DENIED;
        }
        *out_action = FileAction::kOverwritten;
        break;
    }
  }
  if (!entry) {
    // Create if needed (either new or as a replacement).
    entry = CreatePath(path, !is_directory ? kFileAttributeNormal : kFileAttributeDirectory);
    if (!entry) {
      return X_STATUS_ACCESS_DENIED;
    }
  }

  // Open.
  auto result = entry->Open(desired_access, out_file);
  if (XFAILED(result)) {
    REXFS_WARN("Open of '{}' failed: access {:#x}, disposition {}", path, desired_access,
               uint32_t(creation_disposition));  // ME3 port 203 (sims3-nx's)
    *out_action = FileAction::kDoesNotExist;
  }
  return result;
}

}  // namespace rex::filesystem
