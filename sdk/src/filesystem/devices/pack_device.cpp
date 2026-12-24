/**
 * @file        rex/filesystem/devices/pack_device.cpp
 * @brief       Read-only game data served from one pack file (see pack_device.h)
 *
 * Ported from Fruit Ninja NX's asset_pack.c (format version 2, byte for byte the same files): the index loading and
 * its checks, the 64 KB read window per open file, and the first-boot builder with its read-back verification. What
 * differs is the plumbing: there the pack sat behind fake file descriptors in a libc shim; here it is a ReXGlue VFS
 * device, so the game's NtCreateFile / NtReadFile reach it through the normal entry tree.
 */

#include <rex/filesystem/devices/pack_device.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <system_error>
#include <unordered_map>

#include <rex/filesystem.h>
#include <rex/logging.h>

#include "readahead.h"
#include <rex/cvar.h>
#include <rex/math.h>
#include <rex/string.h>

REXCVAR_DEFINE_INT32(filesystem_pack_window_kb, 64, "Filesystem",
                     "Asset pack: each open file's read window in KB (64-1024). 64: as asset_pack.c, reads of up to "
                     "32 KB come from it. Larger: reads under 128 KB come from it, and the part of any read it already "
                     "holds is not read from the card again. The same bytes for the game")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(filesystem_name_index, false, "Filesystem",
                    "Asset pack: file names are found through a sorted index and each thread remembers its last "
                    "folder, so an open takes no global lock and does not compare thousands of names")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace rex::filesystem {

namespace {

constexpr uint32_t kPackVersion = 2;
// me2-nx-deko (2026-11-07): version 3 = the same logical pack split into parts for FAT32 SD cards (one file must stay
// under 4 GB, and an MTP upload pays per file): PackHeader.reserved = part size in MB; <folder>.nxpack holds logical
// bytes [0, part), <folder>.nxpack.1 [part, 2 part), ... (tools/build_asset_pack.py --split-mb). Offsets in the index
// stay logical; a read crossing a part boundary is split by PackStorageParts.
constexpr uint32_t kPackVersionSplit = 3;
constexpr uint32_t kMaxParts = 64;
constexpr uint32_t kMaxEntries = 100000;
constexpr uint64_t kMaxPathsSize = 64ull << 20;
constexpr size_t kCacheSize = 64 * 1024;       // asset_pack.c PACK_CACHE_SIZE
constexpr size_t kChunk = 1 << 20;             // big reads go in 1 MB pieces, so other readers interleave
constexpr uint64_t kFnvBasis = 1469598103934665603ULL;

struct PackHeader {
  char magic[8];
  uint32_t version;
  uint32_t reserved;
  uint64_t pack_id;
  uint64_t file_size;
  uint64_t data_checksum;
};
struct IndexHeader {
  char magic[8];
  uint32_t version;
  uint32_t count;
  uint64_t pack_id;
  uint64_t pack_size;
  uint64_t paths_size;
  uint64_t checksum;
  uint64_t data_checksum;
};
struct DiskEntry {
  uint64_t offset;
  uint64_t size;
  uint32_t path_offset;
  uint32_t path_length;
};
static_assert(sizeof(PackHeader) == 40, "asset_pack.c PackHeader layout");
static_assert(sizeof(IndexHeader) == 56, "asset_pack.c IndexHeader layout");
static_assert(sizeof(DiskEntry) == 24, "asset_pack.c DiskEntry layout");

uint64_t Fnv(uint64_t hash, const void* data, size_t size) {
  const auto* bytes = static_cast<const uint8_t*>(data);
  for (size_t i = 0; i < size; ++i) {
    hash ^= bytes[i];
    hash *= 1099511628211ULL;
  }
  return hash;
}

// asset_pack.c valid_relative: no empty, "." or ".." component, no backslash or colon, no leading/trailing '/'.
bool ValidRelative(const char* path, size_t length) {
  if (!path || !length || path[0] == '/' || path[length - 1] == '/') return false;
  size_t part = 0;
  for (size_t i = 0; i <= length; ++i) {
    if (i == length || path[i] == '/') {
      if (!part || (part == 1 && path[i - 1] == '.') ||
          (part == 2 && path[i - 2] == '.' && path[i - 1] == '.')) return false;
      part = 0;
    } else {
      if (path[i] == '\\' || path[i] == ':') return false;
      ++part;
    }
  }
  return true;
}

// Portable storage: one FILE* and a lock, each 1 MB piece seeked and read under it.
class PackStorageFile final : public PackStorage {
 public:
  explicit PackStorageFile(FILE* file) : file_(file) {}
  ~PackStorageFile() override {
    if (file_) std::fclose(file_);
  }
  bool ReadAt(uint64_t offset, void* buffer, size_t size) override {
    auto* out = static_cast<uint8_t*>(buffer);
    while (size) {
      const size_t piece = std::min(size, kChunk);
      size_t read = 0;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!rex::filesystem::Seek(file_, int64_t(offset), SEEK_SET)) return false;
        read = std::fread(out, 1, piece, file_);
      }
      if (read == 0) return false;  // a short read continues from where it stopped (see pack_storage_switch.cpp)
      out += read;
      offset += read;
      size -= read;
    }
    return true;
  }

 private:
  FILE* file_;
  std::mutex mutex_;
};

// Version 3: logical bytes spread over several part files of part_size bytes each (the last one shorter).
class PackStorageParts final : public PackStorage {
 public:
  PackStorageParts(std::vector<std::unique_ptr<PackStorage>> parts, uint64_t part_size)
      : parts_(std::move(parts)), part_size_(part_size) {}
  bool ReadAt(uint64_t offset, void* buffer, size_t size) override {
    auto* out = static_cast<uint8_t*>(buffer);
    while (size) {
      const uint64_t part = offset / part_size_;
      if (part >= parts_.size()) return false;
      const uint64_t local = offset - part * part_size_;
      const size_t piece = size_t(std::min<uint64_t>(size, part_size_ - local));
      if (!parts_[size_t(part)]->ReadAt(local, out, piece)) return false;
      out += piece;
      offset += piece;
      size -= piece;
    }
    return true;
  }

 private:
  std::vector<std::unique_ptr<PackStorage>> parts_;
  uint64_t part_size_;
};

struct LoadedIndex {
  IndexHeader header{};
  std::vector<DiskEntry> entries;
  std::vector<char> paths;
  std::vector<std::filesystem::path> parts;  // the pack's files, part 0 first (one for version 2)
  uint64_t part_size = 0;                    // version 3 only
};

std::filesystem::path PartPath(const std::filesystem::path& pack_path, uint32_t part) {
  if (!part) return pack_path;
  auto path = pack_path;
  path += "." + std::to_string(part);
  return path;
}

// asset_pack.c load_pair: the pack header and the index must come from one run of the packer, the index checksum
// must match, and every entry must be in bounds, valid and in strictly increasing path order.
bool LoadIndex(const std::filesystem::path& pack_path, const std::filesystem::path& index_path, LoadedIndex* out,
               std::string* error) {
  std::error_code ec;
  const uint64_t first_size = std::filesystem::file_size(pack_path, ec);
  if (ec) return *error = "no asset pack", false;
  const uint64_t index_size = std::filesystem::file_size(index_path, ec);
  if (ec) return *error = "no asset index", false;
  PackHeader pack{};
  FILE* f = rex::filesystem::OpenFile(pack_path, "rb");
  if (!f) return *error = "the asset pack cannot be opened", false;
  const bool pack_read = std::fread(&pack, sizeof(pack), 1, f) == 1;
  std::fclose(f);
  // The logical size: the one file, or (version 3) every part, each but the last exactly the part size.
  uint64_t pack_size = first_size;
  out->parts.assign(1, pack_path);
  if (pack_read && pack.version == kPackVersionSplit) {
    const uint64_t part_size = uint64_t(pack.reserved) << 20;
    if (!part_size || part_size >= (4ull << 30) || !pack.file_size) {
      return *error = "the split asset pack header is invalid", false;
    }
    const uint64_t count = (pack.file_size + part_size - 1) / part_size;
    if (count > kMaxParts) return *error = "the split asset pack has too many parts", false;
    pack_size = 0;
    out->parts.clear();
    for (uint32_t i = 0; i < count; ++i) {
      const auto path = PartPath(pack_path, i);
      const uint64_t size = std::filesystem::file_size(path, ec);
      const uint64_t expected = i + 1 < count ? part_size : pack.file_size - part_size * (count - 1);
      if (ec) return *error = "part " + std::to_string(i) + " of the asset pack is missing", false;
      if (size != expected) {
        return *error = "part " + std::to_string(i) + " of the asset pack has the wrong size (" +
                        std::to_string(size) + " bytes, expected " + std::to_string(expected) + ")", false;
      }
      out->parts.push_back(path);
      pack_size += size;
    }
    out->part_size = part_size;
  }
  f = rex::filesystem::OpenFile(index_path, "rb");
  if (!f) return *error = "the asset index cannot be opened", false;
  IndexHeader& h = out->header;
  bool ok = pack_read && std::fread(&h, sizeof(h), 1, f) == 1 && !std::memcmp(pack.magic, "SSNXPAK1", 8) &&
            !std::memcmp(h.magic, "SSNXIDX1", 8) &&
            (pack.version == kPackVersion || pack.version == kPackVersionSplit) && h.version == pack.version &&
            pack.pack_id == h.pack_id && pack.file_size == pack_size && pack.data_checksum == h.data_checksum &&
            h.pack_size == pack_size && h.count && h.count <= kMaxEntries && h.paths_size &&
            h.paths_size <= kMaxPathsSize;
  if (!ok) {
    std::fclose(f);
    return *error = "the asset pack header is invalid", false;
  }
  const uint64_t entries_size = uint64_t(h.count) * sizeof(DiskEntry);
  if (sizeof(IndexHeader) + entries_size + h.paths_size != index_size) {
    std::fclose(f);
    return *error = "the asset index size is invalid", false;
  }
  out->entries.resize(h.count);
  out->paths.resize(size_t(h.paths_size));
  ok = std::fread(out->entries.data(), 1, size_t(entries_size), f) == entries_size &&
       std::fread(out->paths.data(), 1, out->paths.size(), f) == out->paths.size();
  std::fclose(f);
  if (!ok) return *error = "the asset index cannot be read", false;
  uint64_t checksum = Fnv(kFnvBasis, out->entries.data(), size_t(entries_size));
  checksum = Fnv(checksum, out->paths.data(), out->paths.size());
  if (checksum != h.checksum) return *error = "the asset index checksum is invalid", false;
  for (uint32_t i = 0; i < h.count; ++i) {
    const DiskEntry& e = out->entries[i];
    const uint64_t path_end = uint64_t(e.path_offset) + e.path_length + 1;
    if (!e.path_length || path_end > h.paths_size || out->paths[e.path_offset + e.path_length] != 0 ||
        !ValidRelative(out->paths.data() + e.path_offset, e.path_length) || e.offset < sizeof(PackHeader) ||
        e.offset > h.pack_size || e.size > h.pack_size - e.offset ||
        (i && std::strcmp(out->paths.data() + out->entries[i - 1].path_offset,
                          out->paths.data() + e.path_offset) >= 0)) {
      return *error = "the asset index contains an invalid entry", false;
    }
  }
  return true;
}

}  // namespace

#if !defined(__SWITCH__)
std::unique_ptr<PackStorage> PackStorage::Open(const std::filesystem::path& path) {
  FILE* file = rex::filesystem::OpenFile(path, "rb");
  if (!file) return nullptr;
  return std::make_unique<PackStorageFile>(file);
}
#endif

// ---------------------------------------------------------------------------------------------------------------
// Entry and file

namespace {
constexpr size_t kWideDirect = 128 * 1024;  // with a window above 64 KB: reads from this size on go straight to the card

size_t PackWindow() {
  static const size_t bytes = size_t(std::clamp(REXCVAR_GET(filesystem_pack_window_kb), 64, 1024)) << 10;
  return bytes;
}

std::atomic<uint64_t> g_pack_reads{0}, g_pack_bytes{0}, g_pack_from_window{0}, g_pack_card_calls{0},
    g_pack_card_bytes{0}, g_pack_card_us{0};

bool CardRead(PackStorage* storage, uint64_t offset, void* buffer, size_t size) {
  const auto t0 = std::chrono::steady_clock::now();
  const bool ok = storage->ReadAt(offset, buffer, size);
  g_pack_card_us.fetch_add(uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                               std::chrono::steady_clock::now() - t0).count()),
                           std::memory_order_relaxed);
  g_pack_card_calls.fetch_add(1, std::memory_order_relaxed);
  g_pack_card_bytes.fetch_add(size, std::memory_order_relaxed);
  return ok;
}
}  // namespace

PackReadStats TakePackReadStats() {
  const auto take = [](std::atomic<uint64_t>& a) { return a.exchange(0, std::memory_order_relaxed); };
  return {take(g_pack_reads), take(g_pack_bytes), take(g_pack_from_window), take(g_pack_card_calls),
          take(g_pack_card_bytes), take(g_pack_card_us)};
}

PackEntry::PackEntry(Device* device, Entry* parent, const std::string_view path) : Entry(device, parent, path) {}
PackEntry::~PackEntry() = default;

X_STATUS PackEntry::Open(uint32_t desired_access, File** out_file) {
  if (desired_access & (FileAccess::kFileWriteData | FileAccess::kFileAppendData)) {
    REXFS_ERROR("Attempting to open {} for write access on the read-only asset pack", path());
    return X_STATUS_ACCESS_DENIED;
  }
  // A folder opens too (games open directories to enumerate them); reads on it are rejected in ReadSync.
  *out_file = new PackFile(desired_access, this);
  return X_STATUS_SUCCESS;
}

// host_path_file.cpp's exact-range cache (sa2_io_ranges_mb), shared with the host folder's files.
uint32_t RangeCacheFileId(const std::string& path);

PackFile::PackFile(uint32_t file_access, PackEntry* entry) : File(file_access, entry), pack_entry_(entry) {
}
uint32_t PackFile::CacheId() {
  uint32_t id = cache_id_.load(std::memory_order_relaxed);
  if (!id && !(pack_entry_->attributes() & kFileAttributeDirectory)) {
    id = RangeCacheFileId(pack_entry_->pack()->cache_prefix() + pack_entry_->path());
    cache_id_.store(id, std::memory_order_relaxed);
  }
  return id;
}
PackFile::~PackFile() = default;

void PackFile::Destroy() {
  delete this;
}
bool RangeCacheEligible(size_t request);
bool RangeCacheLookup(uint32_t id, uint64_t offset, uint8_t* out, size_t request, size_t* out_bytes);
void RangeCacheStore(uint32_t id, uint64_t offset, uint32_t request, const uint8_t* data, size_t bytes);

// me2-nx-deko (2026-11-03): the asynchronous read-ahead (readahead.cpp, sa2_io_readahead), as for game-folder files
// (HostPathFile::ReadSync): what it already has is copied, the rest is read the usual way, and every read is noted.
X_STATUS PackFile::ReadSync(std::span<uint8_t> buffer, size_t byte_offset, size_t* out_bytes_read) {
  // With a window above 64 KB the read-ahead sits under the window (Fetch): on top of it, it fetched what the window
  // already held (ME3, 2026-12-24).
  if (buffer.empty() || PackWindow() > kCacheSize || !readahead::Enabled() || (pack_entry_->attributes() & kFileAttributeDirectory) ||
      byte_offset >= pack_entry_->size()) {
    return ReadSyncPack(buffer, byte_offset, out_bytes_read);
  }
  readahead::Source source;
  source.storage = pack_entry_->pack()->shared_storage();
  source.base = pack_entry_->data_offset();
  source.size = pack_entry_->size();
  const size_t head = readahead::Take(CacheId(), byte_offset, buffer.data(), buffer.size());
  size_t rest = 0;
  X_STATUS state = X_STATUS_SUCCESS;
  if (head < buffer.size() && byte_offset + head < pack_entry_->size()) {
    state = ReadSyncPack(buffer.subspan(head), byte_offset + head, &rest);
    if (state != X_STATUS_SUCCESS) {
      if (!head) return state;
      rest = 0;
      state = X_STATUS_SUCCESS;
    }
  }
  *out_bytes_read = head + rest;
  if (head && readahead::VerifyEnabled()) {
    std::vector<uint8_t> check(head);
    readahead::ReportVerify(source.storage->ReadAt(source.base + byte_offset, check.data(), head) &&
                            std::memcmp(check.data(), buffer.data(), head) == 0);
  }
  readahead::Note(CacheId(), byte_offset, *out_bytes_read, source);
  return state;
}

// `least`..`most` bytes at `offset`: what the read-ahead has or is just reading, the rest from the card (all of `most`
// then, unless the read-ahead gave `least` already). The read-ahead may give up to `room`. Returns how many, 0 = the
// card failed.
size_t PackFile::Fetch(uint64_t offset, uint8_t* out, size_t least, size_t most, size_t room) {
  PackStorage* storage = pack_entry_->pack()->storage();
  const uint64_t base = pack_entry_->data_offset();
  if (PackWindow() <= kCacheSize || !readahead::Enabled()) {
    return CardRead(storage, base + offset, out, most) ? most : 0;
  }
  size_t n = readahead::Take(CacheId(), offset, out, room);
  if (n && readahead::VerifyEnabled()) {
    std::vector<uint8_t> check(n);
    readahead::ReportVerify(storage->ReadAt(base + offset, check.data(), n) && !std::memcmp(check.data(), out, n));
  }
  if (n < least) {
    if (!CardRead(storage, base + offset + n, out + n, most - n)) return 0;
    n = most;
  }
  readahead::Source source;
  source.storage = pack_entry_->pack()->shared_storage();
  source.base = base;
  source.size = pack_entry_->size();
  readahead::Note(CacheId(), offset, n, source);
  return n;
}

X_STATUS PackFile::ReadSyncPack(std::span<uint8_t> buffer, size_t byte_offset, size_t* out_bytes_read) {
  *out_bytes_read = 0;
  if (pack_entry_->attributes() & kFileAttributeDirectory) {
    return X_STATUS_FILE_IS_A_DIRECTORY;
  }
  const size_t size = pack_entry_->size();
  if (byte_offset >= size) {
    return X_STATUS_END_OF_FILE;
  }
  const size_t n = std::min(buffer.size(), size - byte_offset);
  g_pack_reads.fetch_add(1, std::memory_order_relaxed);
  g_pack_bytes.fetch_add(n, std::memory_order_relaxed);
  // ME3 (2026-12-24, filesystem_pack_window_kb): 64 is asset_pack.c's window. Above that, reads up to 128 KB come from
  // the window too, and what the window already holds of a read is copied instead of read from the card again: UE3 reads
  // a chunk's 8-byte header, its table, then its 35-130 KB of data, one right after the other.
  const size_t window = PackWindow();
  const bool wide = window > kCacheSize;
  if (n > kCacheSize / 2 && (!wide || n >= std::min(window, kWideDirect))) {
    // me2-nx-deko (2026-11-01): exact repeats come from RAM (UE3's texture streaming rereads 128 KB blocks). The id is
    // per pack entry (CacheId: "pack:<pack file>|" + its path, never the same as a host file's).
    const bool eligible = RangeCacheEligible(n);
    uint32_t id = 0;
    if (eligible) {
      id = CacheId();
      size_t got = 0;
      if (id && RangeCacheLookup(id, byte_offset, buffer.data(), n, &got)) {
        *out_bytes_read = got;
        return X_STATUS_SUCCESS;
      }
    }
    size_t head = 0;
    if (wide) {
      std::lock_guard<std::mutex> lock(cache_mutex_);
      if (byte_offset >= cache_offset_ && byte_offset < cache_offset_ + cache_size_) {
        head = std::min(n, size_t(cache_offset_ + cache_size_ - byte_offset));
        std::memcpy(buffer.data(), cache_.data() + (byte_offset - cache_offset_), head);
      }
    }
    if (head < n && !Fetch(byte_offset + head, buffer.data() + head, n - head, n - head, n - head)) {
      return X_STATUS_UNSUCCESSFUL;
    }
    *out_bytes_read = n;
    if (eligible && id) RangeCacheStore(id, byte_offset, uint32_t(n), buffer.data(), n);
    return X_STATUS_SUCCESS;
  }
  // asset_pack.c asset_pack_read_fd: small reads come out of a window of this file, refilled from the read position on a
  // miss.
  std::lock_guard<std::mutex> lock(cache_mutex_);
  if (byte_offset < cache_offset_ || byte_offset + n > cache_offset_ + cache_size_) {
    if (cache_.empty()) cache_.resize(std::min(window, size));
    // A file read on and on gets room for the rest of this window and a whole read-ahead block after it.
    if (wide && cache_size_ && readahead::Enabled() && cache_.size() < std::min(2 * window, size)) {
      cache_.resize(std::min(2 * window, size));
    }
    const size_t room = std::min(cache_.size(), size - byte_offset);
    const size_t fill = std::min(room, window);
    size_t keep = 0;
    if (wide && byte_offset >= cache_offset_ && byte_offset < cache_offset_ + cache_size_) {
      keep = size_t(cache_offset_ + cache_size_ - byte_offset);
      std::memmove(cache_.data(), cache_.data() + (byte_offset - cache_offset_), keep);
    }
    cache_offset_ = byte_offset;
    cache_size_ = fill;
    const size_t got = Fetch(byte_offset + keep, cache_.data() + keep, n - keep, std::max(fill, keep) - keep, room - keep);
    cache_size_ = got ? keep + got : 0;
    if (!got) return X_STATUS_UNSUCCESSFUL;
  } else {
    g_pack_from_window.fetch_add(1, std::memory_order_relaxed);
  }
  std::memcpy(buffer.data(), cache_.data() + (byte_offset - cache_offset_), n);
  *out_bytes_read = n;
  return X_STATUS_SUCCESS;
}

// ---------------------------------------------------------------------------------------------------------------
// Device

PackDevice::PackDevice(const std::string_view mount_path, const std::filesystem::path& folder)
    : Device(mount_path), folder_(folder) {}
PackDevice::~PackDevice() = default;

// me2-nx-deko (2026-11-07): the pack may also live INSIDE the data folder, named after it (game/game.nxpack,
// game/game.nxpack.1 ..., game/game.nxidx), so an SD card's game/ folder can hold just the pack files. That place
// wins when both of its files are there; otherwise <folder>.nxpack/.nxidx next to the folder (the console builder
// writes there).
namespace {
std::filesystem::path InsidePath(const std::filesystem::path& folder, const char* extension) {
  auto name = folder.filename();
  if (name.empty()) name = folder.parent_path().filename();  // "game/" with a trailing separator
  name += extension;
  return folder / name;
}
std::filesystem::path BesidePath(const std::filesystem::path& folder, const char* extension) {
  auto path = folder;
  if (!path.has_filename()) path = path.parent_path();
  path += extension;
  return path;
}
bool InsideExists(const std::filesystem::path& folder) {
  std::error_code ec;
  return std::filesystem::is_regular_file(InsidePath(folder, ".nxpack"), ec) &&
         std::filesystem::is_regular_file(InsidePath(folder, ".nxidx"), ec);
}
}  // namespace

std::filesystem::path PackDevice::PackPath(const std::filesystem::path& folder) {
  return InsideExists(folder) ? InsidePath(folder, ".nxpack") : BesidePath(folder, ".nxpack");
}
std::filesystem::path PackDevice::IndexPath(const std::filesystem::path& folder) {
  return InsideExists(folder) ? InsidePath(folder, ".nxidx") : BesidePath(folder, ".nxidx");
}
bool PackDevice::Exists(const std::filesystem::path& folder) {
  std::error_code ec;
  return std::filesystem::is_regular_file(PackPath(folder), ec) &&
         std::filesystem::is_regular_file(IndexPath(folder), ec);
}

bool PackDevice::Initialize() {
  const auto start = std::chrono::steady_clock::now();
  LoadedIndex index;
  std::string error;
  if (!LoadIndex(PackPath(folder_), IndexPath(folder_), &index, &error)) {
    REXFS_ERROR("[pack] {}: {}", rex::path_to_utf8(PackPath(folder_)), error);
    return false;
  }
  if (index.parts.size() == 1) {
    storage_ = PackStorage::Open(PackPath(folder_));
    if (!storage_) {
      REXFS_ERROR("[pack] cannot open {}", rex::path_to_utf8(PackPath(folder_)));
      return false;
    }
  } else {
    std::vector<std::unique_ptr<PackStorage>> parts;
    for (const auto& path : index.parts) {
      parts.push_back(PackStorage::Open(path));
      if (!parts.back()) {
        REXFS_ERROR("[pack] cannot open {}", rex::path_to_utf8(path));
        return false;
      }
    }
    storage_ = std::make_unique<PackStorageParts>(std::move(parts), index.part_size);
    REXFS_INFO("[pack] split pack: {} parts of {} MB", index.parts.size(), index.part_size >> 20);
  }
  cache_prefix_ = "pack:" + rex::path_to_utf8(PackPath(folder_)) + "|";
  // Every entry gets the pack's own timestamps (the format keeps none per file).
  rex::filesystem::FileInfo info{};
  rex::filesystem::GetInfo(PackPath(folder_), &info);

  root_entry_ = std::make_unique<PackEntry>(this, nullptr, "");
  root_entry_->pack_ = this;
  root_entry_->attributes_ = kFileAttributeDirectory;
  std::unordered_map<std::string, PackEntry*> directories;
  directories.emplace(std::string(), root_entry_.get());
  const auto make = [&](PackEntry* parent, const std::string& name, bool directory) {
    auto* entry = new PackEntry(this, parent, rex::string::utf8_join_guest_paths(parent->path(), name));
    entry->pack_ = this;
    entry->create_timestamp_ = info.create_timestamp;
    entry->access_timestamp_ = info.access_timestamp;
    entry->write_timestamp_ = info.write_timestamp;
    entry->attributes_ = directory ? kFileAttributeDirectory : (kFileAttributeNormal | kFileAttributeReadOnly);
    parent->children_.push_back(std::unique_ptr<Entry>(entry));
    return entry;
  };
  for (const DiskEntry& disk : index.entries) {
    const std::string path(index.paths.data() + disk.path_offset, disk.path_length);
    PackEntry* parent = root_entry_.get();
    size_t start_part = 0;
    for (size_t slash = path.find('/'); slash != std::string::npos; slash = path.find('/', start_part)) {
      const std::string directory = path.substr(0, slash);
      auto it = directories.find(directory);
      if (it == directories.end()) {
        it = directories.emplace(directory, make(parent, path.substr(start_part, slash - start_part), true)).first;
      }
      parent = it->second;
      start_part = slash + 1;
    }
    PackEntry* file = make(parent, path.substr(start_part), false);
    file->data_offset_ = disk.offset;
    file->size_ = size_t(disk.size);
    file->allocation_size_ = rex::round_up(size_t(disk.size), size_t(bytes_per_sector()));
  }
  entry_count_ = index.entries.size();
  if (REXCVAR_GET(filesystem_name_index)) root_entry_->FreezeChildren();
  REXFS_INFO("[pack] mounted '{}' at {}: {} files, {} directories, {:.1f} MB in {:.1f} ms",
             rex::path_to_utf8(PackPath(folder_)), mount_path(), entry_count_, directories.size() - 1,
             double(index.header.pack_size) / (1024.0 * 1024.0),
             std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
  return true;
}

void PackDevice::Dump(string::StringBuffer* string_buffer) {
  auto global_lock = global_critical_region_.Acquire();
  root_entry_->Dump(string_buffer, 0);
}

Entry* PackDevice::ResolvePath(const std::string_view path) {
  REXFS_DEBUG("PackDevice::ResolvePath({})", path);
  return root_entry_->ResolvePath(path);
}

// ---------------------------------------------------------------------------------------------------------------
// Builder (asset_pack.c asset_pack_build)

bool PackDevice::Build(const std::filesystem::path& folder, std::string* error,
                       const std::function<void(const char* stage, uint32_t percent)>& progress) {
  struct Item {
    std::string path;
    std::filesystem::path source;
    uint64_t size = 0, offset = 0;
  };
  std::vector<Item> items;
  std::error_code ec;
  for (auto it = std::filesystem::recursive_directory_iterator(folder, ec);
       !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
    if (!it->is_regular_file(ec)) continue;
    Item item;
    item.source = it->path();
    item.path = rex::path_to_utf8(std::filesystem::relative(it->path(), folder, ec));
    std::replace(item.path.begin(), item.path.end(), '\\', '/');
    item.size = it->file_size(ec);
    if (ec || !ValidRelative(item.path.c_str(), item.path.size())) {
      return *error = "the game folder cannot be enumerated (" + item.path + ")", false;
    }
    // A pack kept inside the folder (game/game.nxpack, .nxpack.N, .nxidx, and their .tmp) is not game data.
    if (item.path.find('/') == std::string::npos &&
        (item.path.find(".nxpack") != std::string::npos || item.path.find(".nxidx") != std::string::npos)) {
      continue;
    }
    items.push_back(std::move(item));
  }
  if (ec || items.empty() || items.size() > kMaxEntries) {
    return *error = "the game folder cannot be enumerated", false;
  }
  std::sort(items.begin(), items.end(), [](const Item& a, const Item& b) { return a.path < b.path; });

  uint64_t paths_size = 0, total = 0, pack_size = sizeof(PackHeader);
  uint64_t pack_id = kFnvBasis;
  for (Item& item : items) {
    pack_size = rex::round_up(pack_size, uint64_t(16));
    item.offset = pack_size;
    pack_size += item.size;
    paths_size += item.path.size() + 1;
    total += item.size;
    pack_id = Fnv(pack_id, item.path.data(), item.path.size());
    pack_id = Fnv(pack_id, &item.size, sizeof(item.size));
  }
  if (paths_size > kMaxPathsSize) return *error = "the game folder's paths are too long", false;
  // One plain file: FAT32 (the usual Switch SD format) cannot hold 4 GB or more. The console builder only writes
  // single-file packs; a bigger game gets a split pack (version 3) from tools/build_asset_pack.py --split-mb on a PC.
  if (pack_size >= (4ull << 30)) {
    return *error = "the game data is " + std::to_string(pack_size >> 20) +
                    " MB, over FAT32's 4 GB file limit: no asset pack (build a split pack on a PC: "
                    "tools/build_asset_pack.py --split-mb 3072)", false;
  }
  const uint64_t nonce = (uint64_t(std::time(nullptr)) << 32) ^
                         uint64_t(std::chrono::steady_clock::now().time_since_epoch().count());
  pack_id = Fnv(pack_id, &nonce, sizeof(nonce));
  if (!pack_id) pack_id = 1;
  const auto space = std::filesystem::space(folder.parent_path(), ec);
  if (!ec && space.available < pack_size + (64ull << 20)) {
    return *error = "not enough free space for the asset pack (" + std::to_string(pack_size >> 20) + " MB)", false;
  }

  auto temp_pack = PackPath(folder);
  temp_pack += ".tmp";
  auto temp_index = IndexPath(folder);
  temp_index += ".tmp";
  std::filesystem::remove(temp_pack, ec);
  std::filesystem::remove(temp_index, ec);
  const auto fail = [&](const std::string& message) {
    std::filesystem::remove(temp_pack, ec);
    std::filesystem::remove(temp_index, ec);
    *error = message;
    return false;
  };

  PackHeader header{};
  std::memcpy(header.magic, "SSNXPAK1", 8);
  header.version = kPackVersion;
  header.pack_id = pack_id;
  header.file_size = pack_size;
  FILE* out = rex::filesystem::OpenFile(temp_pack, "wb");
  if (!out || std::fwrite(&header, sizeof(header), 1, out) != 1) {
    if (out) std::fclose(out);
    return fail("the asset pack cannot be created");
  }
  std::vector<uint8_t> buffer(kChunk);
  static const uint8_t kPadding[16] = {};
  uint64_t position = sizeof(PackHeader), written = 0, data_checksum = kFnvBasis;
  uint32_t last_percent = 101;
  for (const Item& item : items) {
    if (item.offset > position && std::fwrite(kPadding, 1, size_t(item.offset - position), out) !=
                                      size_t(item.offset - position)) {
      std::fclose(out);
      return fail("the asset pack cannot be written");
    }
    position = item.offset;
    FILE* in = rex::filesystem::OpenFile(item.source, "rb");
    if (!in) {
      std::fclose(out);
      return fail("a game file disappeared while packing: " + item.path);
    }
    for (uint64_t remaining = item.size; remaining;) {
      const size_t piece = size_t(std::min<uint64_t>(remaining, kChunk));
      if (std::fread(buffer.data(), 1, piece, in) != piece || std::fwrite(buffer.data(), 1, piece, out) != piece) {
        std::fclose(in);
        std::fclose(out);
        return fail("a game file could not be packed: " + item.path);
      }
      data_checksum = Fnv(data_checksum, buffer.data(), piece);
      remaining -= piece;
      position += piece;
      written += piece;
      const uint32_t percent = total ? uint32_t(written * 100 / total) : 100;
      if (progress && percent != last_percent) progress("packing", last_percent = percent);
    }
    std::fclose(in);
  }
  header.data_checksum = data_checksum;
  const bool header_ok = rex::filesystem::Seek(out, 0, SEEK_SET) && std::fwrite(&header, sizeof(header), 1, out) == 1;
  if (std::fclose(out) != 0 || !header_ok) return fail("the asset pack cannot be finalized");

  std::vector<DiskEntry> entries(items.size());
  std::vector<char> paths;
  paths.reserve(size_t(paths_size));
  for (size_t i = 0; i < items.size(); ++i) {
    entries[i] = {items[i].offset, items[i].size, uint32_t(paths.size()), uint32_t(items[i].path.size())};
    paths.insert(paths.end(), items[i].path.begin(), items[i].path.end());
    paths.push_back(0);
  }
  IndexHeader index{};
  std::memcpy(index.magic, "SSNXIDX1", 8);
  index.version = kPackVersion;
  index.count = uint32_t(items.size());
  index.pack_id = pack_id;
  index.pack_size = pack_size;
  index.paths_size = paths.size();
  index.checksum = Fnv(Fnv(kFnvBasis, entries.data(), entries.size() * sizeof(DiskEntry)), paths.data(), paths.size());
  index.data_checksum = data_checksum;
  out = rex::filesystem::OpenFile(temp_index, "wb");
  const bool index_ok = out && std::fwrite(&index, sizeof(index), 1, out) == 1 &&
                        std::fwrite(entries.data(), sizeof(DiskEntry), entries.size(), out) == entries.size() &&
                        std::fwrite(paths.data(), 1, paths.size(), out) == paths.size();
  if (!out || std::fclose(out) != 0 || !index_ok) return fail("the asset index cannot be written");

  // asset_pack.c verify_pack_data: read every byte back through the new index before installing it.
  LoadedIndex check;
  std::string load_error;
  if (!LoadIndex(temp_pack, temp_index, &check, &load_error)) return fail("the new asset pack: " + load_error);
  auto storage = PackStorage::Open(temp_pack);
  if (!storage) return fail("the new asset pack cannot be reopened");
  uint64_t verify = kFnvBasis, checked = 0;
  last_percent = 101;
  for (const DiskEntry& e : check.entries) {
    for (uint64_t done = 0; done < e.size;) {
      const size_t piece = size_t(std::min<uint64_t>(e.size - done, kChunk));
      if (!storage->ReadAt(e.offset + done, buffer.data(), piece)) return fail("the new asset pack cannot be read");
      verify = Fnv(verify, buffer.data(), piece);
      done += piece;
      checked += piece;
      const uint32_t percent = total ? uint32_t(checked * 100 / total) : 100;
      if (progress && percent != last_percent) progress("verifying", last_percent = percent);
    }
  }
  storage.reset();
  if (verify != data_checksum) return fail("the written asset pack did not pass verification");

  std::filesystem::remove(PackPath(folder), ec);
  std::filesystem::remove(IndexPath(folder), ec);
  std::filesystem::rename(temp_pack, PackPath(folder), ec);
  if (!ec) std::filesystem::rename(temp_index, IndexPath(folder), ec);
  if (ec) return fail("the asset pack cannot be installed: " + ec.message());
  return true;
}

}  // namespace rex::filesystem
