/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay & Rien Gupta, 2026 - Adapted for ReXGlue runtime (POSIX + macOS)
 */

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include <cerrno>  // ME3 port 203
#include <cstdlib>
#include <cstring>  // ME3 port 203: std::memset
#include <ctime>
#include <iostream>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>  // ME3 port 203

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

#include <rex/assert.h>
#include <rex/cvar.h>
#include <rex/filesystem.h>
#include <rex/logging.h>
#include <rex/platform/env.h>
#include <rex/string.h>

#if defined(__SWITCH__)
#include <algorithm>
#include <atomic>
#include <memory>
#include <new>

#include "guest_memory_switch.h"  // RexGmBase / RexGmSize
#include <switch.h>  // ME3 port 548: fsDirRead (ListFilesQuick)

// ME3 (2026-12-12, ultimate base port 548, fnxf_xiii-2, its save menu: ~185 ms to mount each save's folder of 129 files):
// a writable folder (a save or profile container) and the content enumeration's folders are listed in one directory
// read on the Switch (ListFilesQuick: names, types and sizes from fsDirRead), not a stat per entry; each entry's
// timestamps are read from the disk the first time they are asked for or set (Entry::LoadTimes). The same names,
// types, sizes and times.
REXCVAR_DEFINE_BOOL(filesystem_quick_listing, true, "Filesystem",
                    "Switch: a save or profile folder, and the content enumeration's folders, listed in one directory "
                    "read (names, types and sizes; each file's times read from the disk the first time they are asked "
                    "for). false: a stat per entry, as before")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

// Ultimate base ports 146 + 331 (banjo-nx / peggle1-nx 2026-10-21, tw2de_nx, blur-nx 1.0.2): the Switch's file reads and
// writes into guest memory go through a host buffer (PosixFileHandle below). me3-nx: a guard. Guest memory here is a
// code-memory alias (guest_memory_switch.h), which the base saw the file system refuse as an IPC transfer buffer (Peggle's
// 22 MB DLC read froze the console with no log); this lineage has read into it directly without a seen failure (the
// asset pack's reader falls back to a host buffer if it ever does: pack_storage_switch.cpp).
REXCVAR_DEFINE_BOOL(filesystem_bounce, true, "Filesystem",
                    "Switch: a file read or write into guest memory goes through a host buffer (one copy more) instead "
                    "of handing guest memory to the file system, which can refuse it (ultimate base: a console froze on "
                    "a 22 MB read). false: guest memory directly, as before")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(filesystem_bounce_piece_mb, 4, "Filesystem",
                     "Switch: the host buffer's pieces in MB (1-16; 4, sa2_io_chunk_mb's size, which reads are split "
                     "into anyway). Each reading thread keeps a buffer of this size; when that much cannot be had in one "
                     "piece it halves down to 64 KB, and with none at all a 256 KB reserve serves one transfer at a time")
    .range(1, 16)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// ME3 (2026-12-13, port 203; sims3-nx via the ultimate base): Horizon refuses a write open while another open of the file
// exists (a save the game holds open for reading, then opens to write), so the handles on such a file share one
// descriptor (OpenExisting below).
REXCVAR_DEFINE_BOOL(filesystem_shared_handles, true, "Filesystem",
                    "Switch: every guest handle on a file outside the read-only devices (saves, profiles) shares one "
                    "Horizon descriptor, reopened read-write for the first writer: Horizon refuses a write open while "
                    "another open exists (The Sims 3's saves failed). false = a descriptor per handle, as before")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
#endif

// ME3 (2026-12-13, port 312; deadpool-nx v1.0.1 via the ultimate base): d_type can be DT_UNKNOWN, or DT_LNK for a link to
// a folder, and a failed stat's fields were used as they were.
REXCVAR_DEFINE_BOOL(deadpool_listfiles_stat_type, true, "Filesystem",
                    "deadpool-nx: a folder listing checks stat's result and tells folders by stat's mode (d_type only "
                    "when stat fails: it can be DT_UNKNOWN, or DT_LNK for a link to a folder). false: d_type alone, and "
                    "a failed stat's fields used as they are, as before")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

#include <dirent.h>
#include <ftw.h>
#include <libgen.h>
#include <pwd.h>

// macOS off_t is 64-bit with no *64 large-file variants; Linux keeps the
// explicit *64 forms for legacy 32-bit off_t distributions.
#if defined(__APPLE__) || defined(__SWITCH__)
using rex_off64_t = off_t;
#define rex_fseeko64 fseeko
#define rex_ftello64 ftello
#define rex_ftruncate64 ftruncate
#else
using rex_off64_t = off64_t;
#define rex_fseeko64 fseeko64
#define rex_ftello64 ftello64
#define rex_ftruncate64 ftruncate64
#endif

namespace rex {

std::string path_to_utf8(const std::filesystem::path& path) {
  return path.string();
}

std::u16string path_to_utf16(const std::filesystem::path& path) {
  return rex::string::to_utf16(path.string());
}

std::filesystem::path to_path(const std::string_view source) {
  return source;
}

std::filesystem::path to_path(const std::u16string_view source) {
  return rex::string::to_utf8(source);
}

namespace filesystem {

#if defined(__SWITCH__)
// libnx stores the arguments hbloader passes here. They are not declared in its
// headers, but they are libnx.a symbols. C linkage: the namespace does not matter.
extern "C" int __system_argc;
extern "C" char** __system_argv;
#endif

std::filesystem::path GetExecutablePath() {
#if defined(__APPLE__)
  // Darwin has no /proc; query the executable path via the dyld API. The first
  // call reports the required buffer size.
  uint32_t executable_path_size = 0;
  _NSGetExecutablePath(nullptr, &executable_path_size);
  if (!executable_path_size) {
    return {};
  }

  std::string executable_path(executable_path_size, '\0');
  if (_NSGetExecutablePath(executable_path.data(), &executable_path_size) != 0) {
    return {};
  }

  if (!executable_path.empty() && executable_path.back() == '\0') {
    executable_path.pop_back();
  }

  std::error_code ec;
  std::filesystem::path canonical_path = std::filesystem::weakly_canonical(executable_path, ec);
  return ec ? std::filesystem::path(executable_path) : canonical_path;
#elif defined(__SWITCH__)
  // Horizon has no /proc. The Linux branch would compile anyway and silently return
  // empty. hbloader passes the NRO path as argv[0], for example
  // sdmc:/switch/masseffect-nx/masseffect-nx.nro, and libnx stores it in __system_argv.
  //
  // It is returned without the "sdmc:". libstdc++ does not know newlib's devices:
  // to it, "sdmc:/switch/masseffect-nx" has no root, so it is relative, and
  // std::filesystem::absolute prepends the current directory. The result is
  // "sdmc:/switch/masseffect-nx/sdmc:/switch/masseffect-nx/game_root", stat fails with an error
  // other than "does not exist" and exists() throws filesystem_error. That is how
  // A first boot died, in Runtime::SetupVfs, with nothing in the log.
  // "/switch/..." does have a root, and newlib resolves it on the default device,
  // which is the SD. It is only stripped if that form can be queried.
  if (__system_argc > 0 && __system_argv && __system_argv[0] && __system_argv[0][0]) {
    std::string path = __system_argv[0];
    constexpr std::string_view kSdmc = "sdmc:/";
    if (std::string_view(path).starts_with(kSdmc)) {
      std::string rooted = path.substr(kSdmc.size() - 1);
      struct stat st;
      if (stat(rooted.c_str(), &st) == 0) {
        return std::filesystem::path(rooted);
      }
    }
    return std::filesystem::path(path);
  }
  // me2-nx-deko (2026-10-25): an NRO started by an emulator directly (Eden) gets no argv at all: the SD card folder
  // the package is laid out in (as masseffect-nx's main.cpp defaults to it).
  // ME3 (2026-12-12): ME3's SD folder (Ryujinx also passes no argv; with ME2's folder here the ME3 build read
  // /switch/me2-deko/me3.toml and looked for its game data in ME2's folder).
  return std::filesystem::path("/switch/me3-nx/me3.nro");
#else
  char buff[FILENAME_MAX] = "";
  readlink("/proc/self/exe", buff, FILENAME_MAX);
  std::string s(buff);
  return s;
#endif
}

std::filesystem::path GetExecutableFolder() {
  return GetExecutablePath().parent_path();
}

std::filesystem::path GetUserFolder() {
#if defined(__SWITCH__)
  // Horizon has no XDG_DATA_HOME, no HOME and no user database. The branch below
  // would end up in pw->pw_dir with pw NULL and kill the process at startup:
  // rex_app.cpp calls it to decide the data folder. On Switch the data goes next
  // to the NRO, as in the portable PC version.
  auto exe_dir = GetExecutableFolder();
  return exe_dir.empty() ? std::filesystem::path("/switch") : exe_dir;
#else
  // get preferred data home
  if (auto xdg = rex::platform::env::get("XDG_DATA_HOME")) {
    return std::filesystem::path(*xdg);
  }

  // if XDG_DATA_HOME not set, fallback to HOME directory
  if (auto home = rex::platform::env::get("HOME")) {
    return std::filesystem::path(*home) / ".local" / "share";
  }

  // if HOME not set, fall back to passwd entry
  struct passwd pw1;
  struct passwd* pw;
  char buf[4096];  // could potentionally lower this
  getpwuid_r(getuid(), &pw1, buf, sizeof(buf), &pw);
  assert(&pw1 == pw);  // sanity check
  return std::filesystem::path(pw->pw_dir) / ".local" / "share";
#endif
}

FILE* OpenFile(const std::filesystem::path& path, const std::string_view mode) {
  return fopen(path.c_str(), std::string(mode).c_str());
}

bool Seek(FILE* file, int64_t offset, int origin) {
  return rex_fseeko64(file, rex_off64_t(offset), origin) == 0;
}

int64_t Tell(FILE* file) {
  return int64_t(rex_ftello64(file));
}

bool TruncateStdioFile(FILE* file, uint64_t length) {
  if (fflush(file)) {
    return false;
  }
  int64_t position = Tell(file);
  if (position < 0) {
    return false;
  }
  if (rex_ftruncate64(fileno(file), rex_off64_t(length))) {
    return false;
  }
  if (uint64_t(position) > length) {
    if (!Seek(file, 0, SEEK_END)) {
      return false;
    }
  }
  return true;
}

static int removeCallback(const char* fpath, const struct stat* sb, int typeflag,
                          struct FTW* ftwbuf) {
  int rv = remove(fpath);
  return rv;
}

static uint64_t convertUnixtimeToWinFiletime(time_t unixtime) {
  // Linux uses number of seconds since 1/1/1970, and Windows uses
  // number of nanoseconds since 1/1/1601
  // so we convert linux time to nanoseconds and then add the number of
  // nanoseconds from 1601 to 1970
  // see https://msdn.microsoft.com/en-us/library/ms724228
  uint64_t filetime = filetime = (unixtime * 10000000) + 116444736000000000;
  return filetime;
}

bool CreateEmptyFile(const std::filesystem::path& path) {
  int file = creat(path.c_str(), 0774);
  if (file >= 0) {
    close(file);
    return true;
  }
  return false;
}

// dunwall-nx (2026-11-10, SetTimestampStore): the times of the files under a root whose file system keeps none.
// The store is text, one "<FILETIME> <path under the root>" line a file, rewritten whole after each write (a few
// dozen lines: the saves and their folders).
namespace {
struct TimeStore {
  std::mutex mutex;
  std::string root;   // e.g. "me2save:/" (empty: off)
  std::string store;  // e.g. "me2save:/.rex_times"
  std::string store_name;
  std::unordered_map<std::string, uint64_t> times;  // path under the root -> FILETIME
};
TimeStore& Times() {
  static TimeStore t;
  return t;
}

uint64_t UnixToFiletime(time_t unixtime) { return convertUnixtimeToWinFiletime(unixtime); }

// The path under the root, or empty when it is not under it.
std::string UnderRoot(const TimeStore& t, const std::filesystem::path& path) {
  if (t.root.empty()) return {};
  std::string s = path.lexically_normal().generic_string();
  while (s.size() > 1 && s.back() == '/') s.pop_back();
  if (s.size() <= t.root.size() || s.compare(0, t.root.size(), t.root) != 0) return {};
  return s.substr(t.root.size());
}

void SaveLocked(const TimeStore& t) {
  std::string text;
  for (const auto& [rel, ft] : t.times) {
    text += std::to_string(ft);
    text += ' ';
    text += rel;
    text += '\n';
  }
  if (FILE* f = fopen(t.store.c_str(), "wb")) {
    fwrite(text.data(), 1, text.size(), f);
    fclose(f);
  }
}

// A file under the root was written: it and its folders up to the root get the time now (the console's clock).
void RecordWrite(const std::filesystem::path& path) {
  TimeStore& t = Times();
  std::lock_guard<std::mutex> lock(t.mutex);
  std::string rel = UnderRoot(t, path);
  if (rel.empty() || rel == t.store_name) return;
  const uint64_t now = UnixToFiletime(time(nullptr));
  for (;;) {
    t.times[rel] = now;
    const size_t slash = rel.rfind('/');
    if (slash == std::string::npos) break;
    rel.resize(slash);
  }
  SaveLocked(t);
}

// The stored time of a path with no time of its own (0 when there is none).
uint64_t StoredTime(const std::filesystem::path& path) {
  TimeStore& t = Times();
  std::lock_guard<std::mutex> lock(t.mutex);
  const std::string rel = UnderRoot(t, path);
  if (rel.empty()) return 0;
  auto it = t.times.find(rel);
  return it == t.times.end() ? 0 : it->second;
}

void FillTimes(const std::filesystem::path& path, const struct stat& st, FileInfo& info) {
  info.create_timestamp = UnixToFiletime(st.st_ctime);
  info.access_timestamp = UnixToFiletime(st.st_atime);
  info.write_timestamp = UnixToFiletime(st.st_mtime);
  if (st.st_mtime == 0) {
    if (const uint64_t stored = StoredTime(path)) {
      info.create_timestamp = info.access_timestamp = info.write_timestamp = stored;
    }
  }
}

bool IsStoreFile(const std::filesystem::path& path) {
  TimeStore& t = Times();
  std::lock_guard<std::mutex> lock(t.mutex);
  return !t.root.empty() && UnderRoot(t, path) == t.store_name;
}
}  // namespace

void SetTimestampStore(const std::string& root, const std::string& store) {
  TimeStore& t = Times();
  std::lock_guard<std::mutex> lock(t.mutex);
  t.root = root;
  t.store = store;
  t.times.clear();
  t.store_name = UnderRoot(t, store);
  size_t lines = 0;
  if (FILE* f = fopen(store.c_str(), "rb")) {
    std::string text;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) text.append(buf, n);
    fclose(f);
    size_t at = 0;
    while (at < text.size()) {
      size_t end = text.find('\n', at);
      if (end == std::string::npos) end = text.size();
      const std::string line = text.substr(at, end - at);
      at = end + 1;
      const size_t space = line.find(' ');
      if (space == std::string::npos || space + 1 >= line.size()) continue;
      const uint64_t ft = std::strtoull(line.c_str(), nullptr, 10);
      if (ft) t.times[line.substr(space + 1)] = ft, ++lines;
    }
  }
  REXLOG_INFO("[fs] file times under {} kept in {} (its file system has none): {} known", root, store, lines);
}

void RenameTimestamp(const std::filesystem::path& from, const std::filesystem::path& to) {
  TimeStore& t = Times();
  std::lock_guard<std::mutex> lock(t.mutex);
  const std::string a = UnderRoot(t, from), b = UnderRoot(t, to);
  if (a.empty() || b.empty()) return;
  // The entry and everything under it (a renamed folder).
  std::unordered_map<std::string, uint64_t> moved;
  for (auto it = t.times.begin(); it != t.times.end();) {
    if (it->first == a || (it->first.size() > a.size() && it->first.compare(0, a.size(), a) == 0 &&
                           it->first[a.size()] == '/')) {
      moved[b + it->first.substr(a.size())] = it->second;
      it = t.times.erase(it);
    } else {
      ++it;
    }
  }
  if (moved.empty()) return;
  for (auto& [k, v] : moved) t.times[k] = v;
  SaveLocked(t);
}

#if defined(__SWITCH__)
/*
 * ME3 (2026-12-13, port 203; sims3-nx's, by way of the ultimate base): one Horizon file per path, however many guest
 * handles it has. On the Xbox 360 a game can hold a file open several times. Horizon refuses a write open while any
 * other open of the file exists, and any open while a write open exists: The Sims 3 created its save, kept two read
 * handles on it and then opened it for writing, which failed, and the game said saving failed. So every handle on such
 * a path shares one descriptor, reopened read-write when the first writer comes, with a lock per file over each transfer
 * (newlib's pread and pwrite move the shared position). stat also opens the file on Horizon and fails while a writer
 * holds it, so GetInfo asks the shared descriptor first. The files of read-only devices (the game data, the update,
 * DLC: SetReadOnlyGameRoot, called by HostPathDevice::Initialize) keep a descriptor per handle and no lock.
 * filesystem_shared_handles (on): false, a descriptor per handle as before.
 */
struct SharedHostFile {
  std::string key;
  int fd = -1;
  bool writable = false;
  uint32_t references = 0;
  std::mutex mutex;  // taken after g_shared_files_mutex, never before it
};

static std::mutex g_shared_files_mutex;
static std::unordered_map<std::string, std::unique_ptr<SharedHostFile>> g_shared_files;
// The read-only roots: set as read-only devices are made (DLC packages are mounted while the game runs, hence the lock).
static std::mutex g_read_only_roots_mutex;
static std::vector<std::string> g_read_only_roots;

void SetReadOnlyGameRoot(const std::filesystem::path& root) {
  std::string text = root.string();
  if (text.empty())
    return;
  if (text.back() != '/')
    text += '/';
  std::lock_guard<std::mutex> lock(g_read_only_roots_mutex);
  if (std::find(g_read_only_roots.begin(), g_read_only_roots.end(), text) == g_read_only_roots.end())
    g_read_only_roots.push_back(std::move(text));
}

static bool UnderReadOnlyRoot(const std::string& key) {
  std::lock_guard<std::mutex> lock(g_read_only_roots_mutex);
  for (const std::string& root : g_read_only_roots)
    if (key.rfind(root, 0) == 0)
      return true;
  return false;
}

static bool MakeSharedFileWritable(SharedHostFile& shared) {
  std::lock_guard<std::mutex> lock(shared.mutex);
  if (shared.writable) return true;
  close(shared.fd);
  shared.fd = open(shared.key.c_str(), O_RDWR);
  if (shared.fd == -1) {
    REXFS_ERROR("Could not reopen '{}' for writing: errno {}", shared.key, errno);
    shared.fd = open(shared.key.c_str(), O_RDONLY);
    return false;
  }
  shared.writable = true;
  return true;
}

static bool StatSharedFile(const std::filesystem::path& path, struct stat* st) {
  std::lock_guard<std::mutex> registry(g_shared_files_mutex);
  const auto it = g_shared_files.find(path.string());
  if (it == g_shared_files.end()) return false;
  std::lock_guard<std::mutex> lock(it->second->mutex);
  std::memset(st, 0, sizeof(*st));
  if (fstat(it->second->fd, st) != 0) return false;
  st->st_mode = (st->st_mode & ~S_IFMT) | S_IFREG;
  return true;
}
#endif

class PosixFileHandle : public FileHandle {
 public:
  PosixFileHandle(std::filesystem::path path, int handle)
      : FileHandle(std::move(path)), handle_(handle) {}
#if defined(__SWITCH__)
  // ME3 port 203: a handle on a shared Horizon file (its descriptor, and its lock over each transfer).
  PosixFileHandle(std::filesystem::path path, SharedHostFile* shared)
      : FileHandle(std::move(path)), handle_(-1), shared_(shared) {}
#endif
  ~PosixFileHandle() override {
#if defined(__SWITCH__)
    if (shared_) {
      {
        std::lock_guard<std::mutex> registry(g_shared_files_mutex);
        if (--shared_->references == 0) {
          close(shared_->fd);
          g_shared_files.erase(shared_->key);
        }
      }
      shared_ = nullptr;
      if (written_) RecordWrite(path());  // SetTimestampStore
      return;
    }
#endif
    close(handle_);
    handle_ = -1;
    if (written_) RecordWrite(path());  // SetTimestampStore
  }
#if defined(__SWITCH__)
  /*
   * Ultimate base ports 146 + 331. Each piece is one pread / pwrite into the host buffer and one memcpy: the same
   * results as one call (a short piece ends the transfer with what was moved; an error before the first byte is an
   * error). Port 331 (blur-nx 1.0.2, its GitHub issue #9: a game closed as it saved, newlib unable to give 4 MB in one
   * piece and make_unique's throw ending it): the buffer is asked for without a throw, halving down to 64 KB, and with
   * none at all a 256 KB reserve serves one transfer at a time (BounceLease).
   */
  static size_t PieceBytes() {
    static const size_t piece = size_t(std::clamp(REXCVAR_GET(filesystem_bounce_piece_mb), 1, 16)) << 20;
    return piece;
  }
  static constexpr size_t kBounceMin = size_t(64) << 10;
  static constexpr size_t kReserveBytes = size_t(256) << 10;
  static uint8_t* Reserve() {
    alignas(64) static uint8_t reserve[kReserveBytes];
    return reserve;
  }
  static std::mutex& ReserveMutex() {
    static std::mutex m;
    return m;
  }
  struct BounceLease {
    uint8_t* data = nullptr;
    size_t size = 0;
    std::unique_lock<std::mutex> reserve_lock;  // held while the reserve is in use
  };
  static BounceLease Bounce() {
    static thread_local std::unique_ptr<uint8_t[]> bounce;
    static thread_local size_t bounce_size = 0;
    if (!bounce) {
      for (size_t n = PieceBytes(); n >= kBounceMin; n >>= 1) {
        bounce.reset(new (std::nothrow) uint8_t[n]);
        if (bounce) {
          bounce_size = n;
          if (n != PieceBytes())
            REXLOG_WARN("filesystem: a thread's host buffer is {} KB ({} MB could not be had in one piece)", n >> 10,
                        PieceBytes() >> 20);
          break;
        }
      }
    }
    BounceLease lease;
    if (bounce) {
      lease.data = bounce.get();
      lease.size = bounce_size;
    } else {
      static std::atomic<uint32_t> reserve_uses{0};
      if (reserve_uses.fetch_add(1, std::memory_order_relaxed) < 8)
        REXLOG_WARN("filesystem: no host buffer could be had (not even {} KB): the {} KB reserve serves this transfer",
                    kBounceMin >> 10, kReserveBytes >> 10);
      lease.reserve_lock = std::unique_lock<std::mutex>(ReserveMutex());
      lease.data = Reserve();
      lease.size = kReserveBytes;
    }
    return lease;
  }
  // Whether [p, p + n) touches guest memory (filesystem_bounce): only that goes through the host buffer.
  static bool Bounced(const void* p, size_t n) {
    static const bool on = REXCVAR_GET(filesystem_bounce);
    if (!on || !n)
      return false;
    const uint8_t* base = RexGmBase();
    const uint8_t* q = static_cast<const uint8_t*>(p);
    return base && q + n > base && q < base + RexGmSize();
  }
#endif
  bool Read(size_t file_offset, void* buffer, size_t buffer_length,
            size_t* out_bytes_read) override {
#if defined(__SWITCH__)
    if (Bounced(buffer, buffer_length)) {
      BounceLease lease = Bounce();
      uint8_t* const bounce = lease.data;
      auto* out = static_cast<uint8_t*>(buffer);
      size_t total = 0;
      while (total < buffer_length) {
        const size_t piece = std::min(lease.size, buffer_length - total);
        const ssize_t got = PRead(bounce, piece, off_t(file_offset + total));
        if (got < 0) {
          if (!total) {
            *out_bytes_read = 0;
            return false;
          }
          break;
        }
        std::memcpy(out + total, bounce, size_t(got));
        total += size_t(got);
        if (size_t(got) < piece) break;
      }
      *out_bytes_read = total;
      return true;
    }
#endif
    ssize_t out = PRead(buffer, buffer_length, off_t(file_offset));
    if (out < 0) {
      *out_bytes_read = 0;
      return false;
    }
    *out_bytes_read = static_cast<size_t>(out);
    return true;
  }
  bool Write(size_t file_offset, const void* buffer, size_t buffer_length,
             size_t* out_bytes_written) override {
#if defined(__SWITCH__)
    if (Bounced(buffer, buffer_length)) {
      BounceLease lease = Bounce();
      uint8_t* const bounce = lease.data;
      const auto* in = static_cast<const uint8_t*>(buffer);
      size_t total = 0;
      while (total < buffer_length) {
        const size_t piece = std::min(lease.size, buffer_length - total);
        std::memcpy(bounce, in + total, piece);
        const ssize_t put = PWrite(bounce, piece, off_t(file_offset + total));
        if (put < 0) {
          if (!total) {
            *out_bytes_written = 0;
            return false;
          }
          break;
        }
        total += size_t(put);
        if (size_t(put) < piece) break;
      }
      *out_bytes_written = total;
      written_ = true;
      return true;
    }
#endif
    ssize_t out = PWrite(buffer, buffer_length, off_t(file_offset));
    if (out < 0) {
      *out_bytes_written = 0;
      return false;
    }
    *out_bytes_written = static_cast<size_t>(out);
    written_ = true;
    return true;
  }
  bool SetLength(size_t length) override {
    written_ = true;
#if defined(__SWITCH__)
    if (shared_) {  // ME3 port 203
      std::lock_guard<std::mutex> lock(shared_->mutex);
      return ftruncate(shared_->fd, length) >= 0;
    }
#endif
    return ftruncate(handle_, length) >= 0 ? true : false;
  }
  void Flush() override {
#if defined(__SWITCH__)
    if (shared_) {  // ME3 port 203
      std::lock_guard<std::mutex> lock(shared_->mutex);
      fsync(shared_->fd);
      return;
    }
#endif
    fsync(handle_);
  }

 private:
  // ME3 port 203: every transfer through these (the shared descriptor under its lock on the Switch).
  ssize_t PRead(void* to, size_t n, off_t at) {
#if defined(__SWITCH__)
    if (shared_) {
      std::lock_guard<std::mutex> lock(shared_->mutex);
      return pread(shared_->fd, to, n, at);
    }
#endif
    return pread(handle_, to, n, at);
  }
  ssize_t PWrite(const void* from, size_t n, off_t at) {
#if defined(__SWITCH__)
    if (shared_) {
      std::lock_guard<std::mutex> lock(shared_->mutex);
      return pwrite(shared_->fd, from, n, at);
    }
#endif
    return pwrite(handle_, from, n, at);
  }

  int handle_ = -1;
  bool written_ = false;
#if defined(__SWITCH__)
  SharedHostFile* shared_ = nullptr;
#endif
};

std::unique_ptr<FileHandle> FileHandle::OpenExisting(const std::filesystem::path& path,
                                                     uint32_t desired_access,
                                                     bool /*allow_share_delete*/) {
  // POSIX allows unlinking/replacing an open file, so there is no share-delete
  // analog to thread through here.
  // O_RDONLY/O_WRONLY/O_RDWR are an enumeration in the O_ACCMODE bits, not
  // independent flags. kGenericExecute grants neither right, matching
  // GENERIC_EXECUTE on the Windows path.
  constexpr uint32_t kReadRights =
      FileAccess::kGenericRead | FileAccess::kGenericAll | FileAccess::kFileReadData;
  constexpr uint32_t kWriteRights = FileAccess::kGenericWrite | FileAccess::kGenericAll |
                                    FileAccess::kFileWriteData | FileAccess::kFileAppendData;

  const bool want_read = (desired_access & kReadRights) != 0;
  const bool want_write = (desired_access & kWriteRights) != 0;

  int open_access = O_RDONLY;
  if (want_read && want_write) {
    open_access = O_RDWR;
  } else if (want_write) {
    open_access = O_WRONLY;
  }

#if defined(__SWITCH__)
  // ME3 port 203 (filesystem_shared_handles): a file outside the read-only devices shares one Horizon descriptor.
  static const bool shared_handles = REXCVAR_GET(filesystem_shared_handles);
  const std::string key = path.string();
  const bool game_file = !want_write && UnderReadOnlyRoot(key);
  if (shared_handles && !game_file) {
    std::lock_guard<std::mutex> registry(g_shared_files_mutex);
    auto found = g_shared_files.find(key);
    if (found != g_shared_files.end()) {
      if (want_write && !MakeSharedFileWritable(*found->second)) return nullptr;
    } else {
      // A writer always reads as well: a later reader on the same path shares this descriptor.
      const int fd = open(key.c_str(), want_write ? O_RDWR : O_RDONLY);
      if (fd == -1) {
        if (errno != ENOENT) REXFS_ERROR("Could not open '{}' (write {}): errno {}", key, want_write, errno);
        return nullptr;
      }
      auto shared = std::make_unique<SharedHostFile>();
      shared->key = key;
      shared->fd = fd;
      shared->writable = want_write;
      found = g_shared_files.emplace(key, std::move(shared)).first;
    }
    ++found->second->references;
    return std::make_unique<PosixFileHandle>(path, found->second.get());
  }
#endif

  // No O_APPEND for kFileAppendData: writes go through pwrite with an explicit
  // offset, which O_APPEND would override.
  int handle = open(path.c_str(), open_access);
  if (handle == -1) {
    // TODO(benvanik): pick correct response.
    return nullptr;
  }
  return std::make_unique<PosixFileHandle>(path, handle);
}

bool GetInfo(const std::filesystem::path& path, FileInfo* out_info) {
  struct stat st;
#if defined(__SWITCH__)
  const bool have_info = StatSharedFile(path, &st) || stat(path.c_str(), &st) == 0;  // ME3 port 203
#else
  const bool have_info = stat(path.c_str(), &st) == 0;
#endif
  if (have_info) {
    if (S_ISDIR(st.st_mode)) {
      out_info->type = FileInfo::Type::kDirectory;
      out_info->total_size = 0;
    } else {
      out_info->type = FileInfo::Type::kFile;
      out_info->total_size = st.st_size;
    }
    out_info->path = path.parent_path();
    out_info->name = path.filename();
    FillTimes(path, st, *out_info);
    return true;
  }
  return false;
}

std::vector<FileInfo> ListFiles(const std::filesystem::path& path) {
  std::vector<FileInfo> result;

  DIR* dir = opendir(path.c_str());
  if (!dir) {
    return result;
  }

  while (auto ent = readdir(dir)) {
    if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
      continue;
    }

    FileInfo info;

    info.name = ent->d_name;
    if (IsStoreFile(path / info.name)) continue;  // SetTimestampStore's file is not the game's
    // ME3 port 312 (deadpool_listfiles_stat_type): stat's result checked, a folder told by its mode.
    static const bool stat_type = REXCVAR_GET(deadpool_listfiles_stat_type);
    struct stat st = {};
    bool is_dir;
    if (stat_type) {
      const bool stat_ok = stat((path / info.name).c_str(), &st) == 0;
      if (!stat_ok) st = {};
      is_dir = stat_ok ? S_ISDIR(st.st_mode) : (ent->d_type == DT_DIR);
    } else {
      stat((path / info.name).c_str(), &st);
      is_dir = ent->d_type == DT_DIR;
    }
    FillTimes(path / info.name, st, info);
    info.path = path;
    if (is_dir) {
      info.type = FileInfo::Type::kDirectory;
      info.total_size = 0;
    } else {
      info.type = FileInfo::Type::kFile;
      info.total_size = st.st_size;
    }
    result.push_back(info);
  }
  closedir(dir);
  return result;
}

// ME3 port 548 (filesystem_quick_listing): filesystem.h ListFilesQuick. On the Switch: an SD folder ("sdmc:/..." or
// "/...") read as one directory (fsDirRead gives each entry's name, type and size), no request per entry; the
// SetTimestampStore file is left out as ListFiles leaves it out. Any other path, a path too long, the key off or any
// failure: ListFiles.
std::vector<FileInfo> ListFilesQuick(const std::filesystem::path& path) {
#if defined(__SWITCH__)
  static const bool on = REXCVAR_GET(filesystem_quick_listing);
  std::string p = path.string();
  if (p.rfind("sdmc:", 0) == 0) p.erase(0, 5);
  FsFileSystem* fs = !on || p.empty() || p[0] != '/' ? nullptr : fsdevGetDeviceFileSystem("sdmc");
  FsDir dir;
  if (fs && p.size() < FS_MAX_PATH &&
      R_SUCCEEDED(fsFsOpenDirectory(fs, p.c_str(), FsDirOpenMode_ReadDirs | FsDirOpenMode_ReadFiles, &dir))) {
    std::vector<FileInfo> result;
    std::vector<FsDirectoryEntry> entries(64);
    bool ok = true;
    for (;;) {
      s64 got = 0;
      if (R_FAILED(fsDirRead(&dir, &got, entries.size(), entries.data()))) {
        ok = false;
        break;
      }
      if (got <= 0) break;
      for (s64 i = 0; i < got && size_t(i) < entries.size(); ++i) {
        const FsDirectoryEntry& e = entries[size_t(i)];
        if (!strcmp(e.name, ".") || !strcmp(e.name, "..")) continue;
        FileInfo info{};
        info.name = e.name;
        if (IsStoreFile(path / info.name)) continue;  // SetTimestampStore's file is not the game's
        info.path = path;
        info.type = e.type == FsDirEntryType_Dir ? FileInfo::Type::kDirectory : FileInfo::Type::kFile;
        info.total_size = info.type == FileInfo::Type::kFile && e.file_size > 0 ? size_t(e.file_size) : 0;
        result.push_back(std::move(info));
      }
    }
    fsDirClose(&dir);
    if (ok) return result;
  }
#endif
  return ListFiles(path);
}

}  // namespace filesystem
}  // namespace rex
