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

#include <rex/filesystem/devices/host_path_entry.h>
#include <rex/filesystem/devices/host_path_file.h>
#include "startup_trace.h"

#include <rex/filesystem.h>
#include <rex/filesystem/device.h>
#include <rex/filesystem/devices/host_path_device.h>
#include <rex/logging.h>
#include <rex/math.h>
#include <rex/memory/mapped_memory.h>
#include <rex/string.h>
#include <rex/cvar.h>

#include <algorithm>
#include <atomic>
#include <list>
#include <mutex>

/*
 * ME3 (2026-12-13, port 218; culdcept-nx's of 2026-11-20 via the ultimate base): keep the game's data files open
 * (HostPathEntry::Park). Each open on Horizon is _fsFsOpenCommon plus fsFsGetFileTimeStampRaw (inside fsdev_open) and
 * each close _fsObjectClose, 4-5 ms an open on average on the console, the worst over 100 ms (culdcept-nx's measure), paid again at every reopen.
 * Only read-only opens of a read-only device are kept (the game data, update and DLC, never a save). A handle is just a
 * descriptor read with pread at an offset, so a reused one returns the same bytes as a fresh one.
 */
REXCVAR_DEFINE_BOOL(filesystem_keep_open, true, "Filesystem",
                    "Keep the host handles of read-only game files open after the guest closes them and reuse "
                    "them on the next open (no open, timestamp or close request to the file system).");
REXCVAR_DEFINE_INT32(filesystem_keep_open_max, 32, "Filesystem",
                     "How many closed read-only handles stay open at most (the oldest is closed beyond it).");

namespace rex::filesystem {

namespace {

struct ParkedHandle {
  const HostPathEntry* entry;
  std::unique_ptr<FileHandle> handle;
};

// Never destroyed: a device torn down during static destruction at exit still finds them.
struct Parked {
  std::mutex mutex;
  std::list<ParkedHandle> list;  // newest first
};
Parked& P() {
  static Parked* p = new Parked();
  return *p;
}
std::atomic<uint64_t> g_keep_reused{0};
std::atomic<uint64_t> g_keep_parked{0};
std::atomic<uint64_t> g_keep_evicted{0};
std::atomic<uint64_t> g_keep_restats_skipped{0};
std::atomic<uint64_t> g_keep_retries{0};

// Closes every parked handle; how many there were.
size_t DropAllParked() {
  std::list<ParkedHandle> all;  // closed after the lock is let go
  {
    std::lock_guard lock(P().mutex);
    all.swap(P().list);
  }
  return all.size();
}

}  // namespace

StatsKeepOpen ReadStatsKeepOpen() {
  StatsKeepOpen s;
  s.reused = g_keep_reused.load(std::memory_order_relaxed);
  s.parked = g_keep_parked.load(std::memory_order_relaxed);
  s.evicted = g_keep_evicted.load(std::memory_order_relaxed);
  s.restats_skipped = g_keep_restats_skipped.load(std::memory_order_relaxed);
  std::lock_guard lock(P().mutex);
  s.live = P().list.size();
  return s;
}

void NoteRestatSkipped() {
  g_keep_restats_skipped.fetch_add(1, std::memory_order_relaxed);
}

std::unique_ptr<FileHandle> HostPathEntry::TakeParked() {
  std::lock_guard lock(P().mutex);
  for (auto it = P().list.begin(); it != P().list.end(); ++it) {
    if (it->entry == this) {
      auto handle = std::move(it->handle);
      P().list.erase(it);
      g_keep_reused.fetch_add(1, std::memory_order_relaxed);
      return handle;
    }
  }
  return nullptr;
}

void HostPathEntry::Park(std::unique_ptr<FileHandle> handle) {
  static const bool keep = REXCVAR_GET(filesystem_keep_open);
  static const size_t keep_max = size_t(std::max(0, int(REXCVAR_GET(filesystem_keep_open_max))));
  if (!handle || !keep || !keep_max) {
    return;  // closed here
  }
  std::unique_ptr<FileHandle> evicted;  // closed after the lock is let go (declared first, destroyed last)
  std::lock_guard lock(P().mutex);
  P().list.push_front(ParkedHandle{this, std::move(handle)});
  g_keep_parked.fetch_add(1, std::memory_order_relaxed);
  if (P().list.size() > keep_max) {
    evicted = std::move(P().list.back().handle);
    P().list.pop_back();
    g_keep_evicted.fetch_add(1, std::memory_order_relaxed);
  }
}

HostPathEntry::HostPathEntry(Device* device, Entry* parent, const std::string_view path,
                             const std::filesystem::path& host_path)
    : Entry(device, parent, path), host_path_(host_path) {}

// ME3 port 218: this entry's parked handles are closed with it.
HostPathEntry::~HostPathEntry() {
  std::list<ParkedHandle> mine;  // closed after the lock is let go (declared first, destroyed last)
  std::lock_guard lock(P().mutex);
  for (auto it = P().list.begin(); it != P().list.end();) {
    auto next = std::next(it);
    if (it->entry == this) {
      mine.splice(mine.end(), P().list, it);
    }
    it = next;
  }
}

HostPathEntry* HostPathEntry::Create(Device* device, Entry* parent,
                                     const std::filesystem::path& full_path,
                                     rex::filesystem::FileInfo file_info) {
  auto path = rex::string::utf8_join_guest_paths(parent->path(), rex::path_to_utf8(file_info.name));
  auto entry = new HostPathEntry(device, parent, path, full_path);

  entry->create_timestamp_ = file_info.create_timestamp;
  entry->access_timestamp_ = file_info.access_timestamp;
  entry->write_timestamp_ = file_info.write_timestamp;
  if (file_info.type == rex::filesystem::FileInfo::Type::kDirectory) {
    entry->attributes_ = kFileAttributeDirectory;
  } else {
    entry->attributes_ = kFileAttributeNormal;
    if (device->is_read_only()) {
      entry->attributes_ |= kFileAttributeReadOnly;
    }
    entry->size_ = file_info.total_size;
    entry->allocation_size_ = rex::round_up(file_info.total_size, device->bytes_per_sector());
  }
  return entry;
}

X_STATUS HostPathEntry::Open(uint32_t desired_access, File** out_file) {
  if (is_read_only() &&
      (desired_access & (FileAccess::kFileWriteData | FileAccess::kFileAppendData))) {
    REXFS_ERROR("Attempting to open file for write access on read-only device");
    return X_STATUS_ACCESS_DENIED;
  }
  /*
   * A folder is not opened as a file.
   *
   * On the Xbox 360, opening a directory is legal: games do it to enumerate it or just to check that
   * the drive is mounted. The game opens the root of its save container ("rmcsave:\") right after
   * mounting it, and this code used to try to open a FILE* on that folder. That always fails,
   * NO_SUCH_FILE was returned, and the game read it as "this save cannot be used": hence the
   * "damaged profile" on load. Creating a profile did not hit it, because then the game writes a
   * real file inside.
   *
   * A File without a handle is enough: what is done with a directory is enumerating it, and
   * XFile::QueryDirectory walks the entry tree without touching the disk. Reads and writes on it
   * are rejected further down.
   */
  if (attributes_ & kFileAttributeDirectory) {
    *out_file = new HostPathFile(desired_access, this, nullptr);
    return X_STATUS_SUCCESS;
  }

  // A read handle the startup preload thread opened ahead of the guest (read-only access only).
  std::unique_ptr<rex::filesystem::FileHandle> file_handle;
  if (is_read_only() && !(desired_access & (FileAccess::kGenericWrite | FileAccess::kFileWriteData |
                                            FileAccess::kFileAppendData | FileAccess::kGenericAll))) {
    // ME3 port 218 (filesystem_keep_open): or the one a previous open of this file left parked.
    file_handle = TakeParked();
    if (file_handle) {
      *out_file = new HostPathFile(desired_access, this, std::move(file_handle));
      return X_STATUS_SUCCESS;
    }
    file_handle = startup_trace::TakePreopened(static_cast<HostPathDevice*>(device_), path());
  }
  if (!file_handle) {
    file_handle = rex::filesystem::FileHandle::OpenExisting(
        host_path_, desired_access, static_cast<HostPathDevice*>(device_)->allow_share_delete());
  }
  // ME3 port 218: an open that fails while handles are parked gives them all up and is tried once more, on any device
  // (game data or saves): whatever limit the system puts on open files, the parked handles never take a slot a real
  // open needs.
  if (!file_handle) {
    if (const size_t dropped = DropAllParked()) {
      file_handle = rex::filesystem::FileHandle::OpenExisting(
          host_path_, desired_access, static_cast<HostPathDevice*>(device_)->allow_share_delete());
      if (g_keep_retries.fetch_add(1, std::memory_order_relaxed) < 20)
        REXFS_WARN("[io] keep-open: opening '{}' failed with {} handles parked; all closed, opened again: {}",
                   rex::path_to_utf8(host_path_), dropped, file_handle ? "opened" : "failed again");
    }
  }
  if (!file_handle) {
    // TODO(benvanik): pick correct response.
    return X_STATUS_NO_SUCH_FILE;
  }
  *out_file = new HostPathFile(desired_access, this, std::move(file_handle));
  return X_STATUS_SUCCESS;
}

std::unique_ptr<memory::MappedMemory> HostPathEntry::OpenMapped(memory::MappedMemory::Mode mode,
                                                                size_t offset, size_t length) {
  return memory::MappedMemory::Open(host_path_, mode, offset, length);
}

bool HostPathEntry::Truncate() {
  if (is_read_only() || (attributes_ & kFileAttributeDirectory)) {
    return false;
  }
  // ME3 (2026-12-12, ultimate base port 396, Fable 2 NX): truncated through a handle that shares with the guest's open
  // file first (SetLength(0)); fopen("wb") failed on Windows while the guest held the file open. fopen as before when
  // no handle opens.
  auto file_handle = rex::filesystem::FileHandle::OpenExisting(
      host_path_, FileAccess::kGenericWrite,
      static_cast<HostPathDevice*>(device_)->allow_share_delete());
  if (file_handle) {
    if (!file_handle->SetLength(0)) {
      return false;
    }
  } else {
    auto file = rex::filesystem::OpenFile(host_path_, "wb");
    if (!file) {
      return false;
    }
    fclose(file);
  }
  size_ = 0;
  allocation_size_ = 0;
  return true;
}

std::unique_ptr<Entry> HostPathEntry::CreateEntryInternal(const std::string_view name,
                                                          uint32_t attributes) {
  auto full_path = host_path_ / rex::to_path(name);
  if (attributes & kFileAttributeDirectory) {
    // ME3 (2026-12-13, port 203; sasrt-nx via the ultimate base): the overload without an error code throws on an SD
    // error, and nothing above catches it.
    std::error_code ec;
    std::filesystem::create_directories(full_path, ec);
    if (ec || !std::filesystem::is_directory(full_path, ec)) {
      return nullptr;
    }
  } else {
    auto file = rex::filesystem::OpenFile(full_path, "wb");
    if (!file) {
      return nullptr;
    }
    fclose(file);
  }
  rex::filesystem::FileInfo file_info;
  if (!rex::filesystem::GetInfo(full_path, &file_info)) {
    return nullptr;
  }
  return std::unique_ptr<Entry>(HostPathEntry::Create(device_, this, full_path, file_info));
}

bool HostPathEntry::DeleteEntryInternal(Entry* entry) {
  auto full_path = host_path_ / rex::to_path(entry->name());
  std::error_code ec;  // avoid exception on remove/remove_all failure
  if (entry->attributes() & kFileAttributeDirectory) {
    // Delete entire directory and contents.
    auto removed = std::filesystem::remove_all(full_path, ec);
    if (removed < 1 || removed == static_cast<std::uintmax_t>(-1)) {
      return false;
    }
  } else {
    // Delete file.
    if (std::filesystem::is_directory(full_path, ec) || !std::filesystem::remove(full_path, ec)) {
      return false;
    }
  }
  // ME3 (2026-12-12, ultimate base port 396, Fable 2 NX): a delete counts only when the file is gone (a file still
  // open elsewhere on Windows can be marked for deletion and stay); is_directory no longer throws on an error.
  return std::filesystem::status(full_path, ec).type() == std::filesystem::file_type::not_found;
}

X_STATUS HostPathEntry::RenameEntryInternal(const std::vector<std::string_view>& path_parts) {
  auto new_host_path = static_cast<HostPathDevice*>(device_)->host_path();
  for (const auto& path_part : path_parts) {
    new_host_path /= rex::to_path(path_part);
  }

  std::error_code ec;
  std::filesystem::rename(host_path_, new_host_path, ec);
  if (ec) {
    REXFS_ERROR("RenameEntryInternal: failed to rename '{}' to '{}': {} ({})",
                rex::path_to_utf8(host_path_), rex::path_to_utf8(new_host_path), ec.message(),
                ec.value());
    return X_STATUS_ACCESS_DENIED;
  }

  rex::filesystem::RenameTimestamp(host_path_, new_host_path);  // dunwall-nx: SetTimestampStore
  host_path_ = new_host_path;
  return X_STATUS_SUCCESS;
}

void HostPathEntry::update() {
  rex::filesystem::FileInfo file_info;
  if (!rex::filesystem::GetInfo(host_path_, &file_info)) {
    return;
  }
  if (file_info.type == rex::filesystem::FileInfo::Type::kFile) {
    size_ = file_info.total_size;
    allocation_size_ = rex::round_up(file_info.total_size, device()->bytes_per_sector());
  }
}

bool HostPathEntry::SetAttributes(uint64_t attributes) {
  if (device_->is_read_only()) {
    return false;
  }
  attributes_ = static_cast<uint32_t>(attributes);
  return true;
}

// ME3 (2026-12-12, ultimate base port 548, fnxf_xiii-2): the timestamps of an entry made from a quick listing
// (ListFilesQuick), from the disk through GetInfo (which gives the times ListFiles would have given, the
// SetTimestampStore ones included); a stat that fails leaves them 0, as the quick listing gave them.
void HostPathEntry::LoadTimes() {
  times_pending_ = false;
  rex::filesystem::FileInfo info{};
  if (rex::filesystem::GetInfo(host_path_, &info)) {
    create_timestamp_ = info.create_timestamp;
    access_timestamp_ = info.access_timestamp;
    write_timestamp_ = info.write_timestamp;
  }
}

bool HostPathEntry::SetCreateTimestamp(uint64_t timestamp) {
  if (device_->is_read_only()) {
    return false;
  }
  if (times_pending_) LoadTimes();  // ME3 port 548: the others from the disk first
  create_timestamp_ = timestamp;
  return true;
}

bool HostPathEntry::SetAccessTimestamp(uint64_t timestamp) {
  if (device_->is_read_only()) {
    return false;
  }
  if (times_pending_) LoadTimes();  // ME3 port 548
  access_timestamp_ = timestamp;
  return true;
}

bool HostPathEntry::SetWriteTimestamp(uint64_t timestamp) {
  if (device_->is_read_only()) {
    return false;
  }
  if (times_pending_) LoadTimes();  // ME3 port 548
  write_timestamp_ = timestamp;
  return true;
}

}  // namespace rex::filesystem
