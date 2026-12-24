// ME3 (2026-12-14): native LZX for UE3's appDecompressMemory (TU6 sub_824BC828), COMPRESS_LZX blocks only. Port of
// ME2's me_hot_guest.cpp / n_8279B210.h (2026-10-31), without ME2's me::hot framework (not built for ME3).
//
//   r3 = flags (flags & 15: 1 zlib -> sub_82BD8858.., 2 LZO -> sub_82BDC2D8, 4 LZX), r4 = dst, r5 = dst size,
//   r6 = src, r7 = src size. Returns r3 = 1 when the block decompressed to exactly dst size bytes, else 0.
//
// The original's LZX path (824BC86C..824BC914): XMemCreateDecompressionContext sub_831480B0(1, 0, 0, &ctx) (default
// parameters: window 2^17), then XMemDecompress sub_83148088(ctx, dst, &size, src, src size - 4) (the recompiled LZX
// decoder below it: sub_83157AE0 and friends, 22 % of the loader thread "Job Manager - Job Thread" in the B35 profile,
// ~90 % of its samples while a level loads), XMemDestroyDecompressionContext sub_83147FA0; success = HRESULT >= 0 and
// size == dst size. ME3 differs from ME2 in one place: dst size == src size is a stored block, copied by sub_83147860
// (XMemCopy-like) instead of decoded. The native leaves that case to the original.
//
// Input layout (XMemCompress native format): frames of [0xFF, u16 uncompressed, u16 compressed] (a short frame) or
// [u16 compressed] (a full 32 KB frame), big-endian, each followed by its LZX bits; a frame with compressed size 0 ends
// the data. The frames' bits, concatenated, are one LZX stream (window 2^17, no reset interval), which libmspack's
// lzxd decodes with xmem_no_odd_pad set (XMem writes no pad byte after an odd-length uncompressed block; the SDK's
// lzxd keeps CAB behaviour for the XEX loader unless a caller sets it). me3_native_lzx_odd_pad = true restores the pad.
//
// The native declines (the original runs) for anything else: another codec, a stored block, a frame sum that is not
// the dst size, an lzxd error, a range that is not contiguous host memory. It decodes into a per-thread buffer and
// copies to the guest only on success, so a decline has written nothing. The copy marks the store cards (Renut's
// vertex / index / texture copies are proven by them) as the original's guest stores would.
//
// me3_lzx_fast (2026-12-24): our own decoder (me3_lzx_fast.h) in front of lzxd, 1.7-1.9 times its speed on the PC on real
// blocks (work/me3_perf_map/lzx_fast_1224.md). What it refuses goes to lzxd, then to the original, as before.
//
// Self-check (me3_native_lzx_checks): the first N LZX blocks and every 1024th after decode natively into the buffer,
// then the original runs on the guest; r3 and every byte are compared. A difference logs "[lzx] DIFFERENCE" and turns
// the native off for the rest of the run (with me3_lzx_fast on: only the fast decoder, lzxd goes on). The checked blocks
// also time the decoders on the same input ("[lzx]" line: "same blocks: fast X ms, lzxd Y ms, original Z ms"), so one run
// gives the speed-up without an A/B.
#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/ppc.h>
#include <rex/system/xmemory.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>

#include <fmt/format.h>

#include <mspack.h>
#include <lzx.h>

#include "cpu/sa2_hot_common.h"
#include "me3_lzx_fast.h"

REXCVAR_DEFINE_BOOL(me3_native_lzx, false, "ME3",
                    "Native LZX (libmspack lzxd) for UE3's appDecompressMemory sub_824BC828 (package and texture "
                    "loading), self-checked against the original")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(me3_native_lzx_checks, 64, "ME3",
                     "me3_native_lzx: the first this many LZX blocks (and every 1024th after) run both decoders and "
                     "compare; a difference turns the native off. 0 = no checks")
    .range(0, 1000000)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(me3_native_lzx_ab_s, 0, "ME3",
                     "Measurement: every this many seconds me3_native_lzx alternates between the native and the "
                     "original (the \"[lzx]\" line gives both); 0 = native whenever on")
    .range(0, 3600)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_native_lzx_odd_pad, false, "ME3",
                    "me3_native_lzx: expect a pad byte after odd-length uncompressed LZX blocks (CAB LZX). XMem "
                    "streams have none; only for a DIFFERENCE that points at it")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_lzx_fast, false, "ME3",
                    "me3_native_lzx: our own LZX decoder instead of libmspack's (which stays as the fallback)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REX_EXTERN(__imp__sub_824BC828);

namespace {

using sa2::hot::PhysOff;
using sa2::hot::Raw;

constexpr uint32_t kMaxBlock = 1u << 20;  // UE3 blocks are 128 KB; larger ones are left to the original

// lzxd's allocations (its state, the window, the input buffer) from per-thread slots reused call after call.
struct Arena {
  void* slot[4] = {};
  size_t cap[4] = {};
  int next = 0;
};
Arena& ThreadArena() {
  static thread_local Arena a;
  return a;
}
void* ArenaAlloc(::mspack_system*, size_t n) {
  Arena& a = ThreadArena();
  if (a.next >= 4) return nullptr;
  const int i = a.next++;
  if (a.cap[i] < n) {
    std::free(a.slot[i]);
    a.slot[i] = std::malloc(n);
    a.cap[i] = a.slot[i] ? n : 0;
    if (!a.slot[i]) return nullptr;
  }
  std::memset(a.slot[i], 0, n);  // calloc semantics, as the SDK's mspack_memory_alloc
  return a.slot[i];
}
void ArenaFree(void*) {}
void ArenaCopy(void* src, void* dst, size_t n) { std::memcpy(dst, src, n); }

struct MemFile {
  ::mspack_system sys;  // first member: lzxd hands the file back as an mspack_file *
  const uint8_t* in = nullptr;
  uint8_t* out = nullptr;
  size_t size = 0, off = 0;
};
int FileRead(::mspack_file* f, void* buf, int n) {
  auto* m = reinterpret_cast<MemFile*>(f);
  const size_t t = std::min<size_t>(size_t(n), m->size - m->off);
  std::memcpy(buf, m->in + m->off, t);
  m->off += t;
  return int(t);
}
int FileWrite(::mspack_file* f, void* buf, int n) {
  auto* m = reinterpret_cast<MemFile*>(f);
  const size_t t = std::min<size_t>(size_t(n), m->size - m->off);
  std::memcpy(m->out + m->off, buf, t);
  m->off += t;
  return int(t);
}

struct Buffers {
  uint8_t* stream = nullptr;  // the frames' LZX bits, concatenated
  size_t stream_cap = 0;
  uint8_t* out = nullptr;  // the decoded block (copied to the guest on success)
  size_t out_cap = 0;
  uint8_t* tables = nullptr;  // me3::lzx::Decoder
  size_t tables_cap = 0;
};
Buffers& ThreadBuffers() {
  static thread_local Buffers b;
  return b;
}
bool Reserve(uint8_t*& p, size_t& cap, size_t n) {
  if (cap >= n) return true;
  std::free(p);
  p = static_cast<uint8_t*>(std::malloc(n));
  cap = p ? n : 0;
  return p != nullptr;
}

// XMemCompress frames -> one LZX stream in b.stream; returns its length and the frames' uncompressed total.
bool StripFrames(const uint8_t* src, uint32_t len, Buffers& b, size_t& stream_len, uint64_t& total) {
  if (!Reserve(b.stream, b.stream_cap, size_t(len) + me3::lzx::kInputSlack)) return false;
  stream_len = 0;
  total = 0;
  uint32_t i = 0;
  while (i + 2 <= len) {
    uint32_t u = 32768, c;
    if (src[i] == 0xFF) {
      if (i + 5 > len) return false;
      u = (uint32_t(src[i + 1]) << 8) | src[i + 2];
      c = (uint32_t(src[i + 3]) << 8) | src[i + 4];
      i += 5;
    } else {
      c = (uint32_t(src[i]) << 8) | src[i + 1];
      i += 2;
    }
    if (c == 0) break;  // the end marker
    if (uint64_t(i) + c > len) return false;
    std::memcpy(b.stream + stream_len, src + i, c);
    stream_len += c;
    i += c;
    total += u;
  }
  return stream_len != 0;
}

bool DecodeLzxd(const uint8_t* stream, size_t stream_len, uint8_t* out, size_t out_len) {
  static const bool odd_pad = REXCVAR_GET(me3_native_lzx_odd_pad);
  ::mspack_system sys{};
  sys.read = &FileRead;
  sys.write = &FileWrite;
  sys.alloc = &ArenaAlloc;
  sys.free = &ArenaFree;
  sys.copy = &ArenaCopy;
  MemFile in, dst;
  in.sys = sys;
  in.in = stream;
  in.size = stream_len;
  dst.sys = sys;
  dst.out = out;
  dst.size = out_len;
  ThreadArena().next = 0;
  ::lzxd_stream* s = ::lzxd_init(&sys, reinterpret_cast<::mspack_file*>(&in), reinterpret_cast<::mspack_file*>(&dst),
                                 17, 0, 0x8000, ::off_t(out_len), 0);
  if (!s) return false;
  s->xmem_no_odd_pad = odd_pad ? 0 : 1;
  const int rc = ::lzxd_decompress(s, ::off_t(out_len));
  ::lzxd_free(s);
  return rc == MSPACK_ERR_OK && dst.off == out_len;
}

std::atomic<bool> g_fast_off{false};         // a DIFFERENCE of the fast decoder: lzxd for the rest of the run
std::atomic<uint64_t> g_fast_refused{0};     // blocks it left to lzxd

bool FastOn() {
  static const bool on = REXCVAR_GET(me3_lzx_fast) && !REXCVAR_GET(me3_native_lzx_odd_pad);
  return on && !g_fast_off.load(std::memory_order_relaxed);
}

// Decodes the block of ctx into the thread buffer (nothing written to the guest). nullptr: declined. 'by_fast': which one.
const uint8_t* DecodeBlock(const PPCContext& ctx, uint8_t* base, bool fast, bool* by_fast = nullptr) {
  if ((ctx.r3.u32 & 15) != 4) return nullptr;
  const uint32_t dst = ctx.r4.u32, dst_len = ctx.r5.u32, src = ctx.r6.u32, src_len = ctx.r7.u32;
  if (!src || !dst || !dst_len || dst_len > kMaxBlock || src_len < 4 + 2 || dst_len == src_len) return nullptr;
  const uint32_t len = src_len - 4;  // as the original passes to XMemDecompress
  if (uint64_t(src) + len > 0x100000000ull || uint64_t(dst) + dst_len > 0x100000000ull) return nullptr;
  if (PhysOff(src) != PhysOff(src + len - 1) || PhysOff(dst) != PhysOff(dst + dst_len - 1)) return nullptr;
  Buffers& b = ThreadBuffers();
  size_t stream_len = 0;
  uint64_t total = 0;
  if (!StripFrames(Raw(base, src), len, b, stream_len, total) || total != dst_len) return nullptr;
  if (!Reserve(b.out, b.out_cap, size_t(dst_len) + me3::lzx::kOutputSlack)) return nullptr;
  if (fast && Reserve(b.tables, b.tables_cap, sizeof(me3::lzx::Decoder))) {
    if (me3::lzx::Decode(*reinterpret_cast<me3::lzx::Decoder*>(b.tables), b.stream, stream_len, b.out, dst_len)) {
      if (by_fast) *by_fast = true;
      return b.out;
    }
    g_fast_refused.fetch_add(1, std::memory_order_relaxed);
  }
  return DecodeLzxd(b.stream, stream_len, b.out, dst_len) ? b.out : nullptr;
}

void Store(uint8_t* base, uint32_t dst, const uint8_t* data, uint32_t len) {
  std::memcpy(Raw(base, dst), data, len);
  // The store cards, as the original's guest stores (REX_CARD: base + (ea >> 12)); the cards live at the guest window's
  // base, so this needs no runtime variable (rex::memory::g_store_cards is not reachable from the app on Windows).
  // The D3D device's watched range is not marked: ME3 runs with me2_renut_watch_chunks = false, and a package block
  // never lands in the device.
  rex::memory::MarkStoreCardsAt(base, dst, len);
}

enum Path { kNative, kOriginal, kChecked, kDeclined, kPaths };
constexpr const char* kPathNames[kPaths] = {"native", "original", "checked (both)", "declined -> original"};
struct Stats {
  std::atomic<uint64_t> blocks[kPaths]{};
  std::atomic<uint64_t> out_bytes[kPaths]{};
  std::atomic<uint64_t> us[kPaths]{};
  std::atomic<uint64_t> max_us[kPaths]{};
  std::atomic<uint64_t> check_native_us{0}, check_original_us{0};  // the checked blocks, each decoder
  std::atomic<uint64_t> check_lzxd_us{0};                           // the same blocks by lzxd, when the native is the fast one
  std::atomic<uint64_t> failed{0};                                  // blocks the game saw fail (r3 = 0)
};
Stats g_stats;
std::atomic<int64_t> g_report_s{0};
std::atomic<bool> g_off{false};       // a DIFFERENCE: the native is off for the rest of the run
std::atomic<uint32_t> g_calls{0};     // LZX blocks seen (the check schedule)
std::atomic<uint64_t> g_total_us{0};  // every LZX block since the start (the session line at each report)
std::atomic<uint64_t> g_total_blocks{0};

uint64_t NowUs() {
  return uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count());
}

void Report(uint64_t now_us) {
  const int64_t now_s = int64_t(now_us / 1000000);
  int64_t last = g_report_s.load(std::memory_order_relaxed);
  if (last == 0) {
    g_report_s.compare_exchange_strong(last, now_s);
    return;
  }
  if (now_s - last < 10 || !g_report_s.compare_exchange_strong(last, now_s)) return;
  std::string paths;
  for (int p = 0; p < kPaths; ++p) {
    const uint64_t n = g_stats.blocks[p].exchange(0, std::memory_order_relaxed);
    const uint64_t out = g_stats.out_bytes[p].exchange(0, std::memory_order_relaxed);
    const uint64_t us = g_stats.us[p].exchange(0, std::memory_order_relaxed);
    const uint64_t mx = g_stats.max_us[p].exchange(0, std::memory_order_relaxed);
    if (!n) continue;
    paths += fmt::format("; {} {} blocks, {:.1f} MB out in {:.1f} ms ({:.1f} MB/s, {:.0f} us a block, longest {:.1f} ms)",
                         kPathNames[p], n, double(out) / 1e6, double(us) / 1000.0, us ? double(out) / double(us) : 0.0,
                         double(us) / double(n), double(mx) / 1000.0);
    if (p == kChecked) {
      const uint64_t cn = g_stats.check_native_us.exchange(0, std::memory_order_relaxed);
      const uint64_t co = g_stats.check_original_us.exchange(0, std::memory_order_relaxed);
      const uint64_t cl = g_stats.check_lzxd_us.exchange(0, std::memory_order_relaxed);
      if (cl) {
        paths += fmt::format(" [same blocks: fast {:.1f} ms, lzxd {:.1f} ms (x{:.2f}), original {:.1f} ms (x{:.1f})]",
                             double(cn) / 1000.0, double(cl) / 1000.0, cn ? double(cl) / double(cn) : 0.0,
                             double(co) / 1000.0, cn ? double(co) / double(cn) : 0.0);
      } else {
        paths += fmt::format(" [same blocks: native {:.1f} ms vs original {:.1f} ms, x{:.1f}]", double(cn) / 1000.0,
                             double(co) / 1000.0, cn ? double(co) / double(cn) : 0.0);
      }
    }
  }
  if (paths.empty()) return;
  REXLOG_INFO("[lzx] {} s: LZX blocks of appDecompressMemory by path{}; {} failed; session {} blocks {:.1f} s "
              "(me3_native_lzx {}{}, ab_s {}, {}, refused by the fast one {})",
              now_s - last, paths, g_stats.failed.exchange(0, std::memory_order_relaxed),
              g_total_blocks.load(std::memory_order_relaxed),
              double(g_total_us.load(std::memory_order_relaxed)) / 1e6, REXCVAR_GET(me3_native_lzx),
              g_off.load(std::memory_order_relaxed) ? " but OFF after a DIFFERENCE" : "",
              REXCVAR_GET(me3_native_lzx_ab_s),
              FastOn()                                               ? "fast decoder"
              : g_fast_off.load(std::memory_order_relaxed) ? "lzxd, the fast decoder OFF after a DIFFERENCE"
                                                                     : "lzxd",
              g_fast_refused.load(std::memory_order_relaxed));
}

bool NativeTurn() {
  static const int32_t ab = REXCVAR_GET(me3_native_lzx_ab_s);
  if (ab <= 0) return true;
  return ((NowUs() / 1000000ull) / uint64_t(ab)) % 2 == 0;
}

// Runs both decoders on one block: native into the thread buffer, then the original on the guest; compares.
// With the fast decoder on, lzxd is timed on the block too, before or after it by turns (the first one waits for the data).
void Check(PPCContext& ctx, uint8_t* base, uint32_t turn, uint64_t& native_us, uint64_t& original_us) {
  const uint32_t flags = ctx.r3.u32, dst = ctx.r4.u32, dst_len = ctx.r5.u32, src = ctx.r6.u32, src_len = ctx.r7.u32;
  const bool fast = FastOn();
  bool by_fast = false;
  uint64_t lzxd_us = 0;
  const auto time_lzxd = [&] {
    const uint64_t t = NowUs();
    DecodeBlock(ctx, base, false);
    lzxd_us = NowUs() - t;
  };
  if (fast && (turn & 1)) time_lzxd();
  uint64_t t0 = NowUs();
  const uint8_t* mine = DecodeBlock(ctx, base, fast, &by_fast);
  uint64_t t1 = NowUs();
  if (fast && !(turn & 1)) {
    // The result to compare must be the fast one's, and lzxd writes to the same buffer: keep it aside.
    static thread_local std::string keep;
    if (mine) keep.assign(reinterpret_cast<const char*>(mine), dst_len);
    time_lzxd();
    if (mine) mine = reinterpret_cast<const uint8_t*>(keep.data());
    const uint64_t gap = NowUs() - t1;
    t0 += gap;
    t1 += gap;
  }
  if (by_fast) g_stats.check_lzxd_us.fetch_add(lzxd_us, std::memory_order_relaxed);
  __imp__sub_824BC828(ctx, base);
  const uint64_t t2 = NowUs();
  native_us = t1 - t0;
  original_us = t2 - t1;
  const uint32_t r3 = ctx.r3.u32;
  if (!mine) return;  // the native declines this block: the original's result is the one the native path gives too
  const char* what = nullptr;
  uint32_t at = 0;
  if (r3 != 1) {
    what = "the original failed (r3 0), the native decoded";
  } else {
    const uint8_t* g = Raw(base, dst);
    if (std::memcmp(g, mine, dst_len) != 0) {
      while (at < dst_len && g[at] == mine[at]) ++at;
      what = "bytes differ";
    }
  }
  if (!what) return;
  (by_fast ? g_fast_off : g_off).store(true, std::memory_order_relaxed);
  REXLOG_ERROR("[lzx] DIFFERENCE: {} (flags {:#x}, dst {:08X} size {}, src {:08X} size {}, first differing byte {}); "
               "{} is off for the rest of the run",
               what, flags, dst, dst_len, src, src_len, at, by_fast ? "me3_lzx_fast" : "me3_native_lzx");
}

void Decompress(PPCContext& ctx, uint8_t* base) {  // the hook's body: sub_824BC828
  static const bool enabled = REXCVAR_GET(me3_native_lzx);
  if (!enabled || (ctx.r3.u32 & 15) != 4) {  // off, or zlib / LZO
    __imp__sub_824BC828(ctx, base);
    return;
  }
  static const uint32_t checks = uint32_t(REXCVAR_GET(me3_native_lzx_checks));
  static std::atomic<bool> announced{false};
  if (!announced.exchange(true, std::memory_order_relaxed))
    REXLOG_INFO("[lzx] native LZX active (me3_native_lzx; {}; {} checked blocks, then every 1024th; ab_s {})",
                FastOn() ? "me3_lzx_fast" : "lzxd", checks, REXCVAR_GET(me3_native_lzx_ab_s));
  const uint32_t out_len = ctx.r5.u32, dst = ctx.r4.u32;
  const uint64_t t0 = NowUs();
  Path path = kOriginal;
  if (g_off.load(std::memory_order_relaxed) || !NativeTurn()) {
    __imp__sub_824BC828(ctx, base);
  } else {
    const uint32_t c = g_calls.fetch_add(1, std::memory_order_relaxed);
    if (checks && (c < checks || (c & 1023) == 0)) [[unlikely]] {
      uint64_t nu = 0, ou = 0;
      Check(ctx, base, c < checks ? c : c >> 10, nu, ou);
      g_stats.check_native_us.fetch_add(nu, std::memory_order_relaxed);
      g_stats.check_original_us.fetch_add(ou, std::memory_order_relaxed);
      path = kChecked;
    } else if (const uint8_t* mine = DecodeBlock(ctx, base, FastOn())) {
      Store(base, dst, mine, out_len);
      ctx.r3.u64 = 1;
      path = kNative;
    } else {
      __imp__sub_824BC828(ctx, base);
      path = kDeclined;
    }
  }
  const uint64_t t1 = NowUs(), us = t1 - t0;
  g_stats.blocks[path].fetch_add(1, std::memory_order_relaxed);
  g_stats.out_bytes[path].fetch_add(out_len, std::memory_order_relaxed);
  g_stats.us[path].fetch_add(us, std::memory_order_relaxed);
  uint64_t mx = g_stats.max_us[path].load(std::memory_order_relaxed);
  while (us > mx && !g_stats.max_us[path].compare_exchange_weak(mx, us, std::memory_order_relaxed)) {
  }
  if (ctx.r3.u32 == 0) g_stats.failed.fetch_add(1, std::memory_order_relaxed);
  g_total_us.fetch_add(us, std::memory_order_relaxed);
  g_total_blocks.fetch_add(1, std::memory_order_relaxed);
  Report(t1);
}

}  // namespace

// ME3 (2026-12-22): me3_shader_origin.cpp (diagnostic, off by default): each block, searched for the traced shaders.
bool Me3ShaderOriginOn();
void Me3ShaderOriginBlock(uint8_t* base, uint32_t flags, uint32_t dst, uint32_t dst_len, const uint8_t* src_copy,
                          uint32_t src, uint32_t src_len, uint32_t result);

REX_HOOK_RAW(sub_824BC828) {  // appDecompressMemory(flags, dst, dst size, src, src size)
  static const bool origin = Me3ShaderOriginOn();
  if (!origin) [[likely]] {
    Decompress(ctx, base);
    return;
  }
  const uint32_t flags = ctx.r3.u32, dst = ctx.r4.u32, dst_len = ctx.r5.u32, src = ctx.r6.u32, src_len = ctx.r7.u32;
  // Copied first: the block may be decompressed over its source.
  static thread_local std::string copy;
  copy.assign(reinterpret_cast<const char*>(Raw(base, src)), src_len);
  Decompress(ctx, base);
  Me3ShaderOriginBlock(base, flags, dst, dst_len, reinterpret_cast<const uint8_t*>(copy.data()), src, src_len,
                       ctx.r3.u32);
}
