// ME3 (2026-12-22): where do the shaders come from that no package holds? (work/shader_missing_1222.md)
// Diagnostic, PC only, off by default. me3_shader_origin_dir names a folder (next to the exe) of captured shader
// containers. For each of them, and for every shader the cache lacks:
//   1. every block the game decompresses (appDecompressMemory sub_824BC828) is searched for its microcode; a hit logs
//      the block and dumps the compressed and decompressed bytes, which identify the package offline (SCAN_FIND);
//   2. when the game registers it with Direct3D: the host call stack (module offsets; llvm-symbolizer with this
//      build's sa2.pdb gives the sub_XXXXXXXX names), the thread's last decompressed blocks, and every place in guest
//      memory that holds a part of the microcode, dumped with its surroundings.
// Log tag [shader-origin]; dumps in <dir>_dump. The shaders stay in the shader table, so they draw as normal.
#include <cstdint>

#if defined(_WIN32)
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <fmt/format.h>
#include <rex/cvar.h>
#include <rex/logging.h>

#include "cpu/sa2_hot_common.h"

REXCVAR_DEFINE_STRING(me3_shader_origin_dir, "", "ME3",
                      "Diagnostic (PC): folder next to the exe with captured shader containers whose origin is traced "
                      "([shader-origin] lines, dumps in <dir>_dump); empty = off")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

// Called by the renderer for each shader the game registers (d3d/hooks/shader.cpp); null = no trace.
extern std::atomic<void (*)(const uint8_t* container, size_t size, uint64_t hash, uint32_t shader_va,
                            uint32_t physical_va, bool pixel, bool in_cache)>
    g_shader_origin_trace;

namespace {

struct Wanted {
  std::string name;
  std::vector<uint8_t> micro;            // the container's physical part (constants + microcode)
  std::atomic<uint32_t> block_hits{0};   // decompressed blocks that held it
  std::atomic<uint32_t> registered{0};
};
struct Block {
  uint32_t flags, dst, dst_len, src, src_len, result;
  uint8_t head[16];
  uint64_t serial;
};

std::vector<Wanted*> g_wanted;                               // fixed after Load
std::unordered_map<uint64_t, std::vector<Wanted*>> g_first;  // first 8 bytes of micro
std::vector<uint8_t> g_filter;
std::filesystem::path g_dump;
std::atomic<uint64_t> g_serial{0}, g_searched{0};
std::atomic<uint32_t> g_dumps{0};
std::atomic<uint32_t> g_scans{0};
uint8_t* g_guest = nullptr;
std::mutex g_mutex;
thread_local Block t_blocks[4];
thread_local uint32_t t_next = 0;

inline uint32_t Slot(uint64_t v) { return uint32_t((v * 0x9E3779B97F4A7C15ull) >> 44); }
inline uint64_t U64(const uint8_t* p) { uint64_t v; std::memcpy(&v, p, 8); return v; }
inline uint32_t Be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }

std::string Hex(const uint8_t* p, size_t n) {
  std::string s;
  for (size_t i = 0; i < n; ++i) s += fmt::format("{:02x}", p[i]);
  return s;
}

std::filesystem::path ExeDir() {
  wchar_t path[MAX_PATH] = {};
  GetModuleFileNameW(nullptr, path, MAX_PATH);
  return std::filesystem::path(path).parent_path();
}

void Dump(const std::string& name, const uint8_t* p, size_t n) {
  if (g_dumps.fetch_add(1) >= 1500) return;
  std::ofstream o(g_dump / name, std::ios::binary);
  o.write(reinterpret_cast<const char*>(p), std::streamsize(n));
}

void Registered(const uint8_t*, size_t, uint64_t, uint32_t, uint32_t, bool, bool);

bool Load() {
  const std::string dir = REXCVAR_GET(me3_shader_origin_dir);
  if (dir.empty()) return false;
  const std::filesystem::path root = ExeDir() / dir;
  std::error_code ec;
  g_filter.assign(1u << 20, 0);
  for (const auto& e : std::filesystem::directory_iterator(root, ec)) {
    if (e.path().extension() != ".bin") continue;
    std::ifstream f(e.path(), std::ios::binary);
    std::vector<uint8_t> d((std::istreambuf_iterator<char>(f)), {});
    if (d.size() < 32 || (Be32(d.data()) & 0xFFFFFF00u) != 0x102A1100u) continue;
    const size_t at = Be32(&d[4]);
    if (at + 16 > d.size()) continue;
    auto* w = new Wanted;
    w->name = e.path().stem().string();
    w->micro.assign(d.begin() + std::ptrdiff_t(at), d.end());
    g_wanted.push_back(w);
    const uint64_t key = U64(w->micro.data());
    g_first[key].push_back(w);
    g_filter[Slot(key)] = 1;
  }
  g_dump = ExeDir() / (dir + "_dump");
  std::filesystem::create_directories(g_dump, ec);
  g_shader_origin_trace.store(&Registered, std::memory_order_release);
  REXLOG_INFO("[shader-origin] tracing {} shaders of {} (dumps in {}); decompressed blocks are searched as they load",
              g_wanted.size(), root.string(), g_dump.string());
  return true;
}
// Function-local, so the cvars are parsed by the first use (the first decompressed block).
bool On() {
  static const bool on = Load();
  return on;
}

std::string HostStack() {
  void* frames[48];
  const USHORT n = CaptureStackBackTrace(2, 48, frames, nullptr);
  const auto exe = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
  std::string s;
  for (USHORT i = 0; i < n; ++i) s += fmt::format(" 0x{:X}", reinterpret_cast<uintptr_t>(frames[i]) - exe);
  return s;
}

// A copy that survives a page the game frees meanwhile.
bool SafeCopy(void* to, const void* from, size_t n) {
  SIZE_T got = 0;
  return ReadProcessMemory(GetCurrentProcess(), from, to, n, &got) && got == n;
}

// Every place in guest memory (0x40000000..0xBFFFFFFF; A0/C0/E0 mirror the physical range) with 48+ bytes of the
// microcode, longest first.
void ScanMemory(const Wanted& w, uint32_t own_va) {
  std::unordered_map<uint64_t, size_t> wins;
  std::vector<uint8_t> filter(1u << 20, 0);
  const auto& m = w.micro;
  for (size_t at = 0; at + 8 <= m.size(); at += 4) {
    int nz = 0;
    for (int k = 0; k < 8; ++k) nz += m[at + k] != 0;
    if (nz < 6) continue;
    wins.emplace(U64(&m[at]), at);
    filter[Slot(U64(&m[at]))] = 1;
  }
  struct Hit { uint32_t va; size_t len, at; };
  std::vector<Hit> hits;
  std::vector<uint8_t> buf(1u << 20);
  uint8_t* p = g_guest + 0x40000000ull;
  uint8_t* const end = g_guest + 0xC0000000ull;
  size_t bytes = 0;
  while (p < end) {
    MEMORY_BASIC_INFORMATION info{};
    if (!VirtualQuery(p, &info, sizeof info)) break;
    uint8_t* const region_end = std::min(end, static_cast<uint8_t*>(info.BaseAddress) + info.RegionSize);
    const bool readable = info.State == MEM_COMMIT && !(info.Protect & (PAGE_NOACCESS | PAGE_GUARD));
    if (readable) {
      for (uint8_t* c = p; c < region_end;) {
        const size_t n = std::min<size_t>(buf.size(), size_t(region_end - c));
        if (SafeCopy(buf.data(), c, n)) {
          bytes += n;
          for (size_t i = 0; i + 8 <= n;) {
            const uint64_t v = U64(&buf[i]);
            if (!filter[Slot(v)]) { ++i; continue; }
            const auto it = wins.find(v);
            if (it == wins.end()) { ++i; continue; }
            size_t len = 8, at = it->second, back = 0;
            while (i + len < n && at + len < m.size() && buf[i + len] == m[at + len]) ++len;
            while (back < i && back < at && buf[i - back - 1] == m[at - back - 1]) ++back;
            if (len + back >= 48)
              hits.push_back({uint32_t(c - g_guest + i - back), len + back, at - back});
            i += len;
          }
        }
        // An overlap, so a copy across two buffers is still found.
        c += n < buf.size() || c + n >= region_end ? n : n - 4096;
      }
    }
    p = region_end;
  }
  std::sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) { return a.len > b.len; });
  REXLOG_INFO("[shader-origin]   {}: {} MB of guest memory searched, {} places with 48+ bytes of its {}", w.name,
              bytes >> 20, hits.size(), m.size());
  std::vector<uint8_t> around(0x3000);
  int shown = 0;
  for (const Hit& h : hits) {
    if (shown == 8) break;
    ++shown;
    const uint32_t from = std::max<uint32_t>(0x40000000u, (h.va & ~15u) - 0x1000);
    const bool ok = SafeCopy(around.data(), g_guest + from, around.size());
    REXLOG_INFO("[shader-origin]     {:08X}: {} bytes from +{}{}{}", h.va, h.len, h.at,
                h.va >= own_va && h.va < own_va + m.size() ? " (the shader object's own copy)" : "",
                ok ? fmt::format("; dump {}_mem{}_{:08X}.bin", w.name, shown, from) : "; surroundings not readable");
    if (ok) Dump(fmt::format("{}_mem{}_{:08X}.bin", w.name, shown, from), around.data(), around.size());
  }
}

void Registered(const uint8_t* container, size_t size, uint64_t hash, uint32_t shader_va, uint32_t physical_va,
                bool pixel, bool in_cache) {
  if (size < 32) return;
  const size_t at = Be32(container + 4);
  if (at + 16 > size) return;
  Wanted* w = nullptr;
  if (const auto it = g_first.find(U64(container + at)); it != g_first.end()) {
    for (Wanted* c : it->second)
      if (c->micro.size() == size - at && !std::memcmp(c->micro.data(), container + at, size - at)) w = c;
  }
  if (!w && in_cache) return;
  Wanted fresh;
  if (!w) {  // a new one the cache lacks: traced here, but its block has already gone by
    static std::unordered_set<uint64_t> seen;
    std::lock_guard lock(g_mutex);
    if (!seen.insert(hash).second) return;
    fresh.name = fmt::format("{}_{:016x}", pixel ? "ps" : "vs", hash);
    fresh.micro.assign(container + at, container + size);
  }
  Wanted& t = w ? *w : fresh;
  if (t.registered.fetch_add(1) != 0) return;
  const DWORD error = GetLastError();
  REXLOG_INFO("[shader-origin] {} registered (hash {:016X}, object {:08X}, microcode {:08X}, {} bytes, {}); {} "
              "decompressed blocks held it so far ({} MB searched); thread {}; sa2.exe stack:{}",
              t.name, hash, shader_va, physical_va, size - at, in_cache ? "in the shader table" : "NOT in the table",
              w ? fmt::format("{}", t.block_hits.load()) : std::string("unknown number of"),
              g_searched.load() >> 20, GetCurrentThreadId(), HostStack());
  for (uint32_t i = 0; i < 4; ++i) {
    const Block& b = t_blocks[(t_next + 3 - i) & 3];
    if (!b.serial) continue;
    REXLOG_INFO("[shader-origin]   this thread's block #{} (now #{}): flags {:X}, {:08X}+{} -> {:08X}+{}, result {}, "
                "source starts {}",
                b.serial, g_serial.load(), b.flags, b.src, b.src_len, b.dst, b.dst_len, b.result, Hex(b.head, 16));
  }
  if (g_guest && g_scans.fetch_add(1) < 24) {
    std::lock_guard lock(g_mutex);
    ScanMemory(t, physical_va);
  }
  SetLastError(error);
}

}  // namespace

// me3_lzx.cpp's appDecompressMemory hook, before and after the block.
bool Me3ShaderOriginOn() { return On(); }

void Me3ShaderOriginBlock(uint8_t* base, uint32_t flags, uint32_t dst, uint32_t dst_len, const uint8_t* src_copy,
                          uint32_t src, uint32_t src_len, uint32_t result) {
  g_guest = base;
  Block& b = t_blocks[t_next];
  t_next = (t_next + 1) & 3;
  b = {flags, dst, dst_len, src, src_len, result, {}, g_serial.fetch_add(1) + 1};
  std::memcpy(b.head, src_copy, std::min<uint32_t>(16, src_len));
  if (!result || dst_len < 16) return;
  g_searched.fetch_add(dst_len, std::memory_order_relaxed);
  const uint8_t* const d = sa2::hot::Raw(base, dst);
  for (uint32_t i = 0; i + 8 <= dst_len; ++i) {
    const uint64_t v = U64(d + i);
    if (!g_filter[Slot(v)]) continue;
    const auto it = g_first.find(v);
    if (it == g_first.end()) continue;
    for (Wanted* w : it->second) {
      if (i + w->micro.size() > dst_len || std::memcmp(d + i, w->micro.data(), w->micro.size())) continue;
      const uint32_t n = w->block_hits.fetch_add(1) + 1;
      if (n > 3) continue;
      const std::string stem = fmt::format("{}_block{}", w->name, n);
      REXLOG_INFO("[shader-origin] {} FOUND in decompressed block #{}: at {} of {} bytes (flags {:X}, {} compressed "
                  "bytes, source starts {}); dumps {}_src.bin / _out.bin; sa2.exe stack:{}",
                  w->name, b.serial, i, dst_len, flags, src_len, Hex(b.head, 16), stem, HostStack());
      Dump(stem + "_src.bin", src_copy, src_len);
      Dump(stem + "_out.bin", d, dst_len);
    }
  }
}

#else  // the Switch: no trace

bool Me3ShaderOriginOn() { return false; }
void Me3ShaderOriginBlock(uint8_t*, uint32_t, uint32_t, uint32_t, const uint8_t*, uint32_t, uint32_t, uint32_t) {}

#endif
