#pragma once

// Bounded, per-thread PC trace writer. The on-disk Access record deliberately
// matches renut's miss census trace: three little-endian uint32 values
// {effective_address, value, site/kind/thread}.

#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace me3trace {

class Writer {
 public:
  Writer() : writer_id_(NextId()) {}
  Writer(const Writer&) = delete;
  Writer& operator=(const Writer&) = delete;

  ~Writer() {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    if (State* state = current_.load(std::memory_order_relaxed)) StopState(*state);
    CloseMetadata();
  }

  // Starts a fresh numbered trace in session_dir. The directory is created if
  // necessary. A stopped Writer may be started again; metadata IDs continue
  // when the same directory is reused.
  bool start(const std::filesystem::path& session_dir, uint32_t blocks = 18432) {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    if (State* old = current_.load(std::memory_order_relaxed)) {
      StopState(*old);
      last_status_ = StatusFor(*old);
    }
    current_.store(nullptr, std::memory_order_release);
    last_start_error_.clear();

    if (blocks == 0) {
      last_start_error_ = "block limit must be greater than zero";
      return false;
    }

    std::error_code ec;
    std::filesystem::path normalized;
    try {
      std::filesystem::create_directories(session_dir, ec);
      if (ec || !std::filesystem::is_directory(session_dir, ec) || ec) {
        last_start_error_ = "cannot create or access session directory";
        return false;
      }
      normalized = std::filesystem::absolute(session_dir, ec);
      if (ec) normalized = session_dir;
      normalized = normalized.lexically_normal();
      if (!PrepareMetadata(normalized)) return false;
    } catch (...) {
      CloseMetadata();
      last_start_error_ = "cannot prepare trace session metadata";
      return false;
    }

    std::filesystem::path trace_path;
    std::FILE* trace = OpenNextTrace(normalized, trace_path);
    if (!trace) {
      last_start_error_ = "cannot create a new miss_trace_N.bin file";
      return false;
    }

    try {
      auto state = std::make_unique<State>(NextId(), normalized, trace_path, trace, blocks);
      State* raw = state.get();
      states_.push_back(std::move(state));
      current_.store(raw, std::memory_order_release);
      last_status_ = "active: " + trace_path.string();
      return true;
    } catch (...) {
      std::fclose(trace);
      std::filesystem::remove(trace_path, ec);
      last_start_error_ = "cannot allocate trace state";
      return false;
    }
  }

  // Stops capture, drains each thread's partial block, and closes the binary.
  // The current path and counters remain queryable until the next start().
  void stop() {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    if (State* state = current_.load(std::memory_order_relaxed)) {
      StopState(*state);
      last_status_ = StatusFor(*state);
    }
  }

  bool active() const {
    State* state = current_.load(std::memory_order_acquire);
    return state && state->IsActive();
  }

  bool failed() const {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    State* state = current_.load(std::memory_order_acquire);
    return state ? state->error.load(std::memory_order_relaxed) != Error::None : !last_start_error_.empty();
  }

  bool capacity_reached() const {
    State* state = current_.load(std::memory_order_acquire);
    return state && state->capacity_reached.load(std::memory_order_relaxed);
  }

  uint32_t blocks_written() const {
    State* state = current_.load(std::memory_order_acquire);
    return state ? state->blocks_written.load(std::memory_order_relaxed) : 0;
  }

  std::filesystem::path current_path() const {
    State* state = current_.load(std::memory_order_acquire);
    return state ? state->trace_path : std::filesystem::path{};
  }

  std::string status() const {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    if (State* state = current_.load(std::memory_order_relaxed)) return StatusFor(*state);
    if (!last_start_error_.empty()) return "start failed: " + last_start_error_;
    return last_status_.empty() ? "inactive" : last_status_;
  }

  // `guest_id` and `name` identify the guest thread represented by this host
  // thread; the first record writes its row to miss_trace_threads.tsv. A
  // nonzero guest ID is reused across captures in this session directory.
  // Kinds 0, 1, and 2 are encoded in bits 20..23 of the reference `what` word.
  void record(const char* file, uint32_t line, uint32_t ea, uint32_t value, uint32_t kind, uint32_t guest_id,
              const char* name) noexcept {
    State* state = current_.load(std::memory_order_acquire);
    if (!state || !state->TryEnter()) return;
    struct Exit {
      State& state;
      ~Exit() { state.Leave(); }
    } exit{*state};

    if (state->error.load(std::memory_order_relaxed) != Error::None) return;
    try {
      Local* local = GetLocal(*state, guest_id, name);
      if (!local || !local->block || state->error.load(std::memory_order_relaxed) != Error::None) return;

      Block& block = *local->block;
      uint32_t site = CachedSite(block, file, line);
      if (!site) {
        site = RegisterSite(*state, file, line);
        if (!site) return;
        CacheSite(block, file, line, site);
      }

      const uint32_t what = (site & kSiteMask) | ((kind & 0xFu) << 20) | (block.trace_thread << 24);
      block.accesses[block.count++] = {ToLittle(ea), ToLittle(value), ToLittle(what)};
      if (block.count == kAccessesPerBlock) FlushBlock(*state, block);
    } catch (...) {
      state->Fail(Error::AllocationFailure);
    }
  }

 private:
  static constexpr uint32_t kAccessesPerBlock = 2048;
  static constexpr uint32_t kSiteMask = (1u << 20) - 1;
  static constexpr uint32_t kMaxTraceThreads = 255;
  static constexpr uint64_t kActiveBit = uint64_t(1) << 63;
  static constexpr uint64_t kEntryMask = ~kActiveBit;
  static constexpr size_t kSiteCacheSize = 512;

  enum class Error : uint8_t { None, Io, SiteLimit, ThreadLimit, ThreadBlockLimit, AllocationFailure };

  struct Access {
    uint32_t ea;
    uint32_t value;
    uint32_t what;
  };
  static_assert(sizeof(Access) == 12, "TraceAccess records must remain 12 bytes");

  struct SiteCacheEntry {
    const char* file = nullptr;
    uint32_t line = 0;
    uint32_t id = 0;
  };

  struct SitePointerKey {
    const char* file = nullptr;
    uint32_t line = 0;
    bool operator==(const SitePointerKey& other) const { return file == other.file && line == other.line; }
  };

  struct SitePointerHash {
    size_t operator()(const SitePointerKey& key) const noexcept {
      const uintptr_t pointer = reinterpret_cast<uintptr_t>(key.file);
      return static_cast<size_t>((pointer >> 4) ^ (pointer >> 13) ^ (uintptr_t(key.line) * 0x9E3779B1u));
    }
  };

  struct Block {
    std::array<Access, kAccessesPerBlock> accesses{};
    std::array<SiteCacheEntry, kSiteCacheSize> sites{};
    std::unordered_map<SitePointerKey, uint32_t, SitePointerHash> overflow_sites;
    uint32_t count = 0;
    uint32_t trace_thread = 0;
  };

  struct State {
    State(uint64_t state_id, std::filesystem::path dir, std::filesystem::path file_path, std::FILE* file, uint32_t limit)
        : id(state_id), session_dir(std::move(dir)), trace_path(std::move(file_path)), trace_file(file), max_blocks(limit) {}

    bool IsActive() const {
      return (control.load(std::memory_order_relaxed) & kActiveBit) && error.load(std::memory_order_relaxed) == Error::None &&
             !capacity_reached.load(std::memory_order_relaxed);
    }

    bool TryEnter() {
      uint64_t old = control.load(std::memory_order_relaxed);
      while (old & kActiveBit) {
        if ((old & kEntryMask) == kEntryMask) return false;
        if (control.compare_exchange_weak(old, old + 1, std::memory_order_acquire, std::memory_order_relaxed)) return true;
      }
      return false;
    }

    void Leave() { control.fetch_sub(1, std::memory_order_release); }

    void Deactivate() { control.fetch_and(kEntryMask, std::memory_order_acq_rel); }

    void Fail(Error why) {
      Error expected = Error::None;
      error.compare_exchange_strong(expected, why, std::memory_order_relaxed);
      Deactivate();
    }

    const uint64_t id;
    const std::filesystem::path session_dir;
    const std::filesystem::path trace_path;
    std::FILE* trace_file = nullptr;
    const uint32_t max_blocks;
    std::atomic<uint64_t> control{kActiveBit};
    std::atomic<Error> error{Error::None};
    std::atomic<bool> capacity_reached{false};
    std::atomic<bool> stopped{false};
    std::atomic<uint32_t> blocks_written{0};
    std::mutex blocks_mutex;
    std::vector<std::unique_ptr<Block>> blocks;
    std::mutex io_mutex;
  };

  struct Local {
    uint64_t writer_id = 0;
    uint64_t state_id = 0;
    Block* block = nullptr;
  };

  struct SiteNameKey {
    std::string file;
    uint32_t line = 0;
    bool operator==(const SiteNameKey& other) const { return line == other.line && file == other.file; }
  };

  struct SiteNameHash {
    size_t operator()(const SiteNameKey& key) const noexcept {
      return std::hash<std::string>{}(key.file) ^ (size_t(key.line) * size_t(0x9E3779B1u));
    }
  };

  static uint64_t NextId() { return next_id_.fetch_add(1, std::memory_order_relaxed); }

  static uint32_t ToLittle(uint32_t value) {
    if constexpr (std::endian::native == std::endian::little)
      return value;
    else
      return std::byteswap(value);
  }

  static std::FILE* OpenFile(const std::filesystem::path& path, const char* mode) {
#ifdef _WIN32
    std::wstring wide_mode;
    while (*mode) wide_mode.push_back(static_cast<wchar_t>(*mode++));
    return _wfopen(path.c_str(), wide_mode.c_str());
#else
    return std::fopen(path.c_str(), mode);
#endif
  }

  static std::string Basename(const char* file) {
    if (!file || !*file) return "unknown";
    const char* base = file;
    for (const char* p = file; *p; ++p)
      if (*p == '/' || *p == '\\') base = p + 1;
    std::string result(base);
    for (char& ch : result)
      if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') ch = '_';
    return result.empty() ? "unknown" : result;
  }

  static std::string CleanThreadName(const char* name) {
    std::string result = name ? name : "unknown";
    for (char& ch : result)
      if (ch == '\t' || ch == '\r' || ch == '\n') ch = ' ';
    return result;
  }

  static const char* ErrorText(Error error) {
    switch (error) {
      case Error::None: return "";
      case Error::Io: return "trace or metadata write failed";
      case Error::SiteLimit: return "20-bit site id limit reached";
      case Error::ThreadLimit: return "8-bit trace thread id limit reached";
      case Error::ThreadBlockLimit: return "recording thread block limit reached";
      case Error::AllocationFailure: return "allocation failed while recording";
    }
    return "unknown trace error";
  }

  static std::string StatusFor(const State& state) {
    const Error error = state.error.load(std::memory_order_relaxed);
    std::string result;
    if (error != Error::None) {
      result = std::string("failed: ") + ErrorText(error);
    } else if (state.IsActive()) {
      result = "active";
    } else if (state.capacity_reached.load(std::memory_order_relaxed)) {
      result = "complete: block limit reached";
    } else {
      result = "stopped";
    }
    result += " (" + std::to_string(state.blocks_written.load(std::memory_order_relaxed)) + "/" +
              std::to_string(state.max_blocks) + " blocks): " + state.trace_path.string();
    return result;
  }

  bool PrepareMetadata(const std::filesystem::path& dir) {
    if (metadata_dir_ == dir && sites_file_ && threads_file_) return true;
    CloseMetadata();
    metadata_dir_ = dir;
    site_ids_.clear();
    guest_thread_ids_.clear();
    next_site_id_ = 0;
    next_thread_id_ = 0;

    const auto sites_path = dir / "miss_trace_sites.txt";
    {
      std::ifstream input(sites_path);
      uint32_t id = 0, line = 0;
      std::string file;
      while (input >> id >> file >> line) {
        if (id <= kSiteMask) {
          site_ids_[SiteNameKey{file, line}] = id;
          if (id > next_site_id_) next_site_id_ = id;
        }
      }
    }
    {
      std::ifstream input(dir / "miss_trace_threads.tsv");
      std::string row;
      while (std::getline(input, row)) {
        const size_t tab = row.find('\t');
        if (tab == std::string::npos || row.substr(0, tab) == "thread") continue;
        try {
          const uint32_t id = static_cast<uint32_t>(std::stoul(row.substr(0, tab)));
          if (id > next_thread_id_) next_thread_id_ = id;
          const size_t guest_start = tab + 1;
          const size_t guest_end = row.find('\t', guest_start);
          if (guest_end != std::string::npos) {
            const uint32_t guest_id = static_cast<uint32_t>(std::stoul(row.substr(guest_start, guest_end - guest_start)));
            if (guest_id != 0) guest_thread_ids_[guest_id] = id;
          }
        } catch (...) {
        }
      }
    }

    sites_file_ = OpenFile(sites_path, "ab");
    if (!sites_file_) {
      last_start_error_ = "cannot open miss_trace_sites.txt";
      return false;
    }
    const auto threads_path = dir / "miss_trace_threads.tsv";
    const bool needs_header = !std::filesystem::exists(threads_path) || std::filesystem::file_size(threads_path) == 0;
    threads_file_ = OpenFile(threads_path, "ab");
    if (!threads_file_) {
      last_start_error_ = "cannot open miss_trace_threads.tsv";
      CloseMetadata();
      return false;
    }
    if (needs_header) {
      if (std::fputs("thread\tguest_id\tname\n", threads_file_) < 0 || std::fflush(threads_file_) != 0) {
        last_start_error_ = "cannot write miss_trace_threads.tsv header";
        CloseMetadata();
        return false;
      }
    }
    return true;
  }

  void CloseMetadata() {
    if (sites_file_) {
      std::fflush(sites_file_);
      std::fclose(sites_file_);
      sites_file_ = nullptr;
    }
    if (threads_file_) {
      std::fflush(threads_file_);
      std::fclose(threads_file_);
      threads_file_ = nullptr;
    }
  }

  static std::FILE* OpenNextTrace(const std::filesystem::path& dir, std::filesystem::path& output) {
    for (uint32_t number = 1; number != 0; ++number) {
      auto candidate = dir / ("miss_trace_" + std::to_string(number) + ".bin");
      errno = 0;
      if (std::FILE* file = OpenFile(candidate, "wbx")) {
        output = std::move(candidate);
        return file;
      }
      if (errno != EEXIST) return nullptr;
    }
    return nullptr;
  }

  uint32_t RegisterThread(State& state, uint32_t guest_id, const char* name) {
    std::lock_guard<std::mutex> lock(metadata_mutex_);
    if (guest_id != 0) {
      const auto found = guest_thread_ids_.find(guest_id);
      if (found != guest_thread_ids_.end()) return found->second;
    }
    if (next_thread_id_ >= kMaxTraceThreads) {
      state.Fail(Error::ThreadLimit);
      return 0;
    }
    const uint32_t id = ++next_thread_id_;
    const std::string safe_name = CleanThreadName(name);
    if (!threads_file_ || std::fprintf(threads_file_, "%u\t%u\t%s\n", id, guest_id, safe_name.c_str()) < 0) {
      state.Fail(Error::Io);
      return 0;
    }
    if (guest_id != 0) guest_thread_ids_[guest_id] = id;
    return id;
  }

  uint32_t RegisterSite(State& state, const char* file, uint32_t line) {
    const std::string safe_file = Basename(file);
    std::lock_guard<std::mutex> lock(metadata_mutex_);
    const SiteNameKey key{safe_file, line};
    const auto found = site_ids_.find(key);
    if (found != site_ids_.end()) return found->second;
    if (next_site_id_ >= kSiteMask) {
      state.Fail(Error::SiteLimit);
      return 0;
    }
    const uint32_t id = ++next_site_id_;
    if (!sites_file_ || std::fprintf(sites_file_, "%u %s %u\n", id, safe_file.c_str(), line) < 0) {
      state.Fail(Error::Io);
      return 0;
    }
    site_ids_.emplace(key, id);
    return id;
  }

  Local* GetLocal(State& state, uint32_t guest_id, const char* name) {
    static thread_local std::vector<Local> locals;
    for (Local& local : locals)
      if (local.state_id == state.id) return &local;

    Local* local = nullptr;
    for (Local& candidate : locals) {
      if (candidate.writer_id == writer_id_) {
        local = &candidate;
        break;
      }
    }
    if (!local) {
      locals.push_back(Local{});
      local = &locals.back();
    } else {
      *local = Local{};
    }

    auto block = std::make_unique<Block>();
    std::lock_guard<std::mutex> lock(state.blocks_mutex);
    if (state.blocks.size() >= state.max_blocks) {
      state.Fail(Error::ThreadBlockLimit);
      return nullptr;
    }
    const uint32_t thread_id = RegisterThread(state, guest_id, name);
    if (!thread_id) return nullptr;
    block->trace_thread = thread_id;
    local->writer_id = writer_id_;
    local->state_id = state.id;
    local->block = block.get();
    state.blocks.push_back(std::move(block));
    return local;
  }

  static uint32_t SiteCacheIndex(const char* file, uint32_t line) {
    const uintptr_t pointer = reinterpret_cast<uintptr_t>(file);
    const uint32_t hash = static_cast<uint32_t>((pointer >> 4) ^ (pointer >> 13) ^ (uintptr_t(line) * 0x9E3779B1u));
    return hash & (kSiteCacheSize - 1);
  }

  static uint32_t CachedSite(const Block& block, const char* file, uint32_t line) {
    const uint32_t first = SiteCacheIndex(file, line);
    for (uint32_t probe = 0; probe < 4; ++probe) {
      const SiteCacheEntry& entry = block.sites[(first + probe) & (kSiteCacheSize - 1)];
      if (entry.id && entry.file == file && entry.line == line) return entry.id;
    }
    const auto found = block.overflow_sites.find(SitePointerKey{file, line});
    return found == block.overflow_sites.end() ? 0 : found->second;
  }

  static void CacheSite(Block& block, const char* file, uint32_t line, uint32_t id) {
    const uint32_t index = SiteCacheIndex(file, line);
    for (uint32_t probe = 0; probe < 4; ++probe) {
      SiteCacheEntry& entry = block.sites[(index + probe) & (kSiteCacheSize - 1)];
      if (!entry.id || (entry.file == file && entry.line == line)) {
        entry = {file, line, id};
        return;
      }
    }
    SiteCacheEntry& evicted = block.sites[index];
    if (evicted.id) block.overflow_sites.emplace(SitePointerKey{evicted.file, evicted.line}, evicted.id);
    evicted = {file, line, id};
  }

  static void FlushBlock(State& state, Block& block) {
    if (block.count == 0) return;
    std::lock_guard<std::mutex> lock(state.io_mutex);
    if (state.error.load(std::memory_order_relaxed) != Error::None) {
      block.count = 0;
      return;
    }
    const uint32_t written = state.blocks_written.load(std::memory_order_relaxed);
    if (written >= state.max_blocks) {
      block.count = 0;
      state.capacity_reached.store(true, std::memory_order_relaxed);
      state.Deactivate();
      return;
    }
    const size_t n = std::fwrite(block.accesses.data(), sizeof(Access), block.count, state.trace_file);
    if (n != block.count) {
      block.count = 0;
      state.Fail(Error::Io);
      return;
    }
    block.count = 0;
    state.blocks_written.fetch_add(1, std::memory_order_relaxed);
    if (state.blocks_written.load(std::memory_order_relaxed) >= state.max_blocks) {
      state.capacity_reached.store(true, std::memory_order_relaxed);
      state.Deactivate();
    }
  }

  void StopState(State& state) {
    if (state.stopped.exchange(true, std::memory_order_acq_rel)) return;
    state.Deactivate();
    while ((state.control.load(std::memory_order_acquire) & kEntryMask) != 0) std::this_thread::yield();

    {
      std::lock_guard<std::mutex> lock(state.blocks_mutex);
      for (const auto& block : state.blocks) FlushBlock(state, *block);
      state.blocks.clear();
    }
    {
      std::lock_guard<std::mutex> lock(state.io_mutex);
      if (state.trace_file) {
        if (std::fflush(state.trace_file) != 0) state.Fail(Error::Io);
        if (std::fclose(state.trace_file) != 0) state.Fail(Error::Io);
        state.trace_file = nullptr;
      }
    }
    FlushMetadata(state);
  }

  void FlushMetadata(State& state) {
    std::lock_guard<std::mutex> lock(metadata_mutex_);
    bool failed = false;
    if (sites_file_ && std::fflush(sites_file_) != 0) failed = true;
    if (threads_file_ && std::fflush(threads_file_) != 0) failed = true;
    if (failed) state.Fail(Error::Io);
  }

  mutable std::mutex lifecycle_mutex_;
  std::atomic<State*> current_{nullptr};
  const uint64_t writer_id_;
  std::vector<std::unique_ptr<State>> states_;  // keeps published State pointers valid across stop/start races
  std::string last_start_error_;
  std::string last_status_;

  std::mutex metadata_mutex_;
  std::filesystem::path metadata_dir_;
  std::FILE* sites_file_ = nullptr;
  std::FILE* threads_file_ = nullptr;
  std::unordered_map<SiteNameKey, uint32_t, SiteNameHash> site_ids_;
  std::unordered_map<uint32_t, uint32_t> guest_thread_ids_;
  uint32_t next_site_id_ = 0;
  uint32_t next_thread_id_ = 0;

  inline static std::atomic<uint64_t> next_id_{1};
};

}  // namespace me3trace
