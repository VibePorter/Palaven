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

#pragma once

#include <memory>
#include <string>

#include <rex/filesystem.h>
#include <rex/filesystem/entry.h>

namespace rex::filesystem {

class HostPathDevice;

class HostPathEntry : public Entry {
 public:
  HostPathEntry(Device* device, Entry* parent, const std::string_view path,
                const std::filesystem::path& host_path);
  ~HostPathEntry() override;

  static HostPathEntry* Create(Device* device, Entry* parent,
                               const std::filesystem::path& full_path,
                               rex::filesystem::FileInfo file_info);

  const std::filesystem::path& host_path() const { return host_path_; }

  /*
   * "All the children of this directory are already known."
   *
   * HostPathDevice::Initialize walks the game's whole tree and creates an entry for every file. Once
   * that has happened, GetChild failing is the final answer: the file does not exist. Without this flag
   * the device went to the SD to check again (a stat and, if that failed, a full enumeration of the
   * directory with one stat per entry), which cost ~32 ms per failed open. See host_path_device.cpp.
   */
  bool children_complete() const { return children_complete_; }

  // Only for rebuilding the tree from the on-disk index (host_path_index.cpp).
  void AddChildIndex(HostPathEntry* child) { children_.push_back(std::unique_ptr<Entry>(child)); }
  void MarkCompleteIndex(bool complete) { children_complete_ = complete; }
  void DiscardChildrenIndex() {
    children_.clear();
    children_complete_ = false;
  }

  X_STATUS Open(uint32_t desired_access, File** out_file) override;
  bool Truncate() override;

  /*
   * ME3 (2026-12-13, port 218; culdcept-nx via the ultimate base, filesystem_keep_open): the host handle of a read-only
   * file on a read-only device, kept open after the guest closes it so the next open of the same file reuses it (an
   * open on the Switch is three file-system requests, 4-5 ms). The handle is stateless (pread at an offset), so a reused
   * one reads exactly as a fresh one. Park gives the handle up (closed) when the key is off.
   */
  std::unique_ptr<rex::filesystem::FileHandle> TakeParked();
  void Park(std::unique_ptr<rex::filesystem::FileHandle> handle);

  bool can_map() const override { return true; }
  std::unique_ptr<memory::MappedMemory> OpenMapped(memory::MappedMemory::Mode mode, size_t offset,
                                                   size_t length) override;
  void update() override;
  bool SetAttributes(uint64_t attributes) override;
  // ME3 (2026-12-12, ultimate base port 548, fnxf_xiii-2): the timestamps of an entry made from a quick listing, from
  // the disk (once).
  void LoadTimes() override;
  void MarkTimesPending() { times_pending_ = true; }
  bool SetCreateTimestamp(uint64_t timestamp) override;
  bool SetAccessTimestamp(uint64_t timestamp) override;
  bool SetWriteTimestamp(uint64_t timestamp) override;

 private:
  friend class HostPathDevice;

  std::unique_ptr<Entry> CreateEntryInternal(const std::string_view name,
                                             uint32_t attributes) override;
  bool DeleteEntryInternal(Entry* entry) override;
  X_STATUS RenameEntryInternal(const std::vector<std::string_view>& path_parts) override;

  std::filesystem::path host_path_;
  bool children_complete_ = false;
};

}  // namespace rex::filesystem
