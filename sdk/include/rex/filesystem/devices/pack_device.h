/**
 * @file        rex/filesystem/devices/pack_device.h
 * @brief       Read-only game data served from one pack file (the asset cache)
 *
 * Ported from Fruit Ninja NX's asset pack (fruitninja_nx/source/asset_pack.c, same on-disk format, version 2):
 * every file of a game data folder is stored back to back (16-byte aligned) in <folder>.nxpack, with a sorted path
 * index in <folder>.nxidx. On the Switch each file open on the SD card is an fs IPC plus a FAT directory walk; a
 * game that opens thousands of small files (SA2: ~1,800 in gd/) spends its loading screens on that. With the pack,
 * the whole folder is one file that stays open and every read is a positional read into it.
 *
 * Format (little endian):
 *   <folder>.nxpack: PackHeader, then the file data, each file at a 16-byte aligned offset.
 *   <folder>.nxidx:  IndexHeader, DiskEntry[count] sorted by path (strcmp), then the NUL-terminated paths
 *                    ('/'-separated, relative to the folder).
 *   Checksums are 64-bit FNV-1a: the index one covers the entries and the paths, the data one every file byte.
 * tools/build_asset_pack.py writes the same files on a PC; PackDevice::Build writes them on the console.
 */

#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <rex/filesystem/device.h>
#include <rex/filesystem/entry.h>
#include <rex/filesystem/file.h>

namespace rex::filesystem {

// Positional reads from the pack file, safe from several threads at once.
class PackStorage {
 public:
  virtual ~PackStorage() = default;
  // Exactly `size` bytes at `offset`, or false.
  virtual bool ReadAt(uint64_t offset, void* buffer, size_t size) = 0;
  static std::unique_ptr<PackStorage> Open(const std::filesystem::path& path);
};

// ME3 (2026-12-24): what the asset packs read since the last call (the [io] report).
struct PackReadStats {
  uint64_t reads, bytes;            // the game's
  uint64_t from_window;             // of them, served without the card
  uint64_t card_calls, card_bytes, card_us;
};
PackReadStats TakePackReadStats();

class PackDevice;

class PackEntry : public Entry {
 public:
  PackEntry(Device* device, Entry* parent, const std::string_view path);
  ~PackEntry() override;

  X_STATUS Open(uint32_t desired_access, File** out_file) override;

  uint64_t data_offset() const { return data_offset_; }
  PackDevice* pack() const { return pack_; }

 private:
  friend class PackDevice;
  PackDevice* pack_ = nullptr;
  uint64_t data_offset_ = 0;
};

class PackFile : public File {
 public:
  PackFile(uint32_t file_access, PackEntry* entry);
  ~PackFile() override;

  void Destroy() override;
  X_STATUS ReadSync(std::span<uint8_t> buffer, size_t byte_offset, size_t* out_bytes_read) override;
  X_STATUS WriteSync(std::span<const uint8_t> /*buffer*/, size_t /*byte_offset*/,
                     size_t* /*out_bytes_written*/) override {
    return X_STATUS_ACCESS_DENIED;
  }
  X_STATUS SetLength(size_t /*length*/) override { return X_STATUS_ACCESS_DENIED; }

 private:
  // The read without the asynchronous read-ahead (readahead.cpp); ReadSync wraps it.
  X_STATUS ReadSyncPack(std::span<uint8_t> buffer, size_t byte_offset, size_t* out_bytes_read);
  size_t Fetch(uint64_t offset, uint8_t* out, size_t least, size_t most, size_t room);

  PackEntry* pack_entry_;
  // The read-ahead's and the range cache's id of this file: cache_prefix() + path, taken at open (2026-11-07; was a
  // thread_local keyed by the entry's address, which a DLC pack's freed and reused entries could fool).
  // ME3 (2026-12-24): taken at the first read that needs it (CacheId), no longer at every open.
  std::atomic<uint32_t> cache_id_{0};
  uint32_t CacheId();
  // Small reads (<= half the window) are served from a window of the file, as asset_pack.c does per handle.
  std::mutex cache_mutex_;
  std::vector<uint8_t> cache_;
  uint64_t cache_offset_ = 0;
  size_t cache_size_ = 0;
};

class PackDevice : public Device {
 public:
  PackDevice(const std::string_view mount_path, const std::filesystem::path& folder);
  ~PackDevice() override;

  // The pack files of a data folder: <folder>/<name>.nxpack + .nxidx inside it when both are there (an SD card's
  // game/ folder holding only the pack; split parts <name>.nxpack.N beside part 0), else <folder>.nxpack and
  // <folder>.nxidx next to it.
  static std::filesystem::path PackPath(const std::filesystem::path& folder);
  static std::filesystem::path IndexPath(const std::filesystem::path& folder);
  static bool Exists(const std::filesystem::path& folder);
  // Builds the pack of `folder` (first boot on the console). Written to temporary files, read back and checked,
  // then renamed into place; the folder itself is left as it is. `progress` gets 0..100.
  static bool Build(const std::filesystem::path& folder, std::string* error,
                    const std::function<void(const char* stage, uint32_t percent)>& progress = {});

  bool Initialize() override;
  void Dump(string::StringBuffer* string_buffer) override;
  Entry* ResolvePath(const std::string_view path) override;
  bool is_read_only() const override { return true; }

  const std::string& name() const override { return name_; }
  uint32_t attributes() const override { return 0; }
  uint32_t component_name_max_length() const override { return 255; }
  uint32_t total_allocation_units() const override { return 128 * 1024; }
  // ME2 backport from the Dunwall port (2026-11-09): free space as HostPathDevice reports it, not 0. A volume with
  // no free space looks like the DVD to a game asking GetDiskFreeSpaceEx on GAME:.
  uint32_t available_allocation_units() const override { return 128 * 1024; }
  uint32_t sectors_per_allocation_unit() const override { return 1; }
  uint32_t bytes_per_sector() const override { return 0x200; }

  PackStorage* storage() const { return storage_.get(); }
  const std::shared_ptr<PackStorage>& shared_storage() const { return storage_; }
  size_t entry_count() const { return entry_count_; }
  // "pack:<pack file>|": what the RAM caches' file ids start with. Several packs are mounted at once since the DLC
  // packs (2026-11-07), and every DLC package has its own CookedXenon/Mount.dlc: the entry path alone is not unique.
  const std::string& cache_prefix() const { return cache_prefix_; }

 private:
  std::string name_ = "PACK";
  std::filesystem::path folder_;
  std::string cache_prefix_;
  std::shared_ptr<PackStorage> storage_;
  std::unique_ptr<PackEntry> root_entry_;
  size_t entry_count_ = 0;
};

}  // namespace rex::filesystem
