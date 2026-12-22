// ME3 (2026-12-22): the draw's small state setters, native (work/me3_perf_map/draw_cost_1222.md).
//
// Console profile B68 (61 ms a frame): the rasterizer state of a draw is three translated functions, 1.8 ms; streams
// 1.0 ms; the index buffer, set and cleared around every draw, 0.6 ms; the two constant wrappers 0.8 ms. The time is
// their code, not cache misses. The same device writes in one function each:
//   sub_82B6CB50  RHISetRasterizerState(r3 = {fill, cull, bias, slope bias}), with sub_82E85620 / sub_82E85558
//   sub_82B63CC8  RHISetStreamSource(r3 stream, r4 buffer, r5 stride, r6, r8 instances), with sub_82E86EB8
//   sub_82E86FD8  D3DDevice_SetIndices(r3 device, r4 buffer)
//   sub_82B64390 / sub_82B644D0  RHISet{Vertex,Pixel}ShaderParameter(r3 byte offset, r4 bytes, r5 data)
// The natives write no register (the originals only leave scratch) and nothing on the guest stack. They mark no store
// cards, as the native constants: the device and a resource's fence word (+8) are never GPU data.
// me3_native_setters_check runs both forms on the same device and compares it.
#include "me3_native_setters.h"

#include <atomic>
#include <bit>
#include <chrono>
#include <cstring>
#include <string>

#include <fmt/format.h>
#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>

#include "../src/cpu/sa2_hot_common.h"
#include "me3_watch.h"

REXCVAR_DEFINE_BOOL(me3_native_setters, false, "ME3/Performance",
                    "Rasterizer state, vertex streams, index buffer and shader constants of every draw set by short "
                    "native functions instead of the game's translated ones (same device bytes). A/B 227")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_native_setters_check, false, "ME3/Diagnostics",
                    "With me3_native_setters: run the game's own function after each native one on the same device and "
                    "compare all of it; also count calls that change nothing. '[me3-setters]' lines every 10 s. Slow")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_BOOL(me3_constants_skip_same, false, "ME3/Performance",
                    "With me3_native_setters: a shader constant upload that repeats what the device holds does not mark its "
                    "registers changed, so the draw does not copy and upload them again. A/B 229")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REX_EXTERN(__imp__sub_82B6CB50);
REX_EXTERN(__imp__sub_82B63CC8);
REX_EXTERN(__imp__sub_82E86FD8);
REX_EXTERN(__imp__sub_82B64390);
REX_EXTERN(__imp__sub_82B644D0);

namespace banjo::renut_gpu {
bool Me3AbTargetOn(int target);  // banjo_renut_tuning.cpp
}
bool Me3StaticReplayRecording();  // me3_static_replay.cpp: the recorder sits in the constant setters

bool g_me3_setter_check = false;

namespace {

uint8_t g_mode = 0xFF;  // Latch: 0 the game's own, 1 native, 2 native and checked; 0xFF not read yet
bool g_skip_same = false;

using sa2::hot::Ld32;
using sa2::hot::Raw;
constexpr uint32_t kDevicePtr = 0x83A5F1A8u;
constexpr uint32_t kDeviceBytes = 0x3680;  // past the command buffer pointers +0x3658 / +0x365C
enum Slot { kRaster, kStream, kIndices, kVs, kPs, kSlots };
constexpr const char* kSlotName[kSlots] = {"rasterizer", "stream", "index buffer", "VS constants", "PS constants"};

inline void St32(uint8_t* base, uint32_t a, uint32_t v) {
  v = __builtin_bswap32(v);
  std::memcpy(Raw(base, a), &v, 4);
}
inline float LdF(const uint8_t* base, uint32_t a) { return std::bit_cast<float>(Ld32(base, a)); }
inline void Or64(uint8_t* base, uint32_t a, uint64_t bits) {
  uint64_t v;
  std::memcpy(&v, Raw(base, a), 8);
  v |= __builtin_bswap64(bits);
  std::memcpy(Raw(base, a), &v, 8);
}

bool Raster(PPCContext& ctx, uint8_t* base) {
  ctx.fpscr.disableFlushMode();
  const uint32_t state = ctx.r3.u32, device = Ld32(base, kDevicePtr);
  const uint32_t fill = Ld32(base, state), cull = Ld32(base, state + 4);
  double bias = double(float(double(LdF(base, state + 8)) + double(LdF(base, 0x83AFB810u))));
  double slope = double(LdF(base, state + 12));
  if (Ld32(base, 0x83AFCC6Cu)) {  // reversed depth
    bias = -bias;
    slope = -slope;
  }
  const float bias32 = float(bias), slope32 = float(slope * 16.0);
  const bool any = !(bias32 == 0.0f) || !(slope32 == 0.0f);  // (a NaN counts, as fcmpu)
  const uint32_t fill_mode = fill == 0 ? 1u : fill == 1 ? 0x25u : 0u;
  const uint32_t cull_mode = cull == 1 ? 2u : cull == 2 ? 6u : 0u;
  const uint32_t mode = Ld32(base, device + 0x2948);
  St32(base, device + 0x2948, (mode & ~0x1FFFu) | fill_mode << 3 | cull_mode | (any ? 0x1800u : 0u));
  const uint32_t words[4] = {__builtin_bswap32(std::bit_cast<uint32_t>(slope32)),
                             __builtin_bswap32(std::bit_cast<uint32_t>(bias32)),
                             __builtin_bswap32(std::bit_cast<uint32_t>(slope32)),
                             __builtin_bswap32(std::bit_cast<uint32_t>(bias32))};
  std::memcpy(Raw(base, device + 0x2A50), words, 16);
  Or64(base, device + 0x10, 0x40);
  Or64(base, device + 0x20, uint64_t(15) << 42);
  return true;
}

// The buffer that was bound is stamped with the current fence (+8), so that a lock of it waits. False: the stamp goes
// through the device's fence ring (sub_82E8E188), left to the game; nothing written.
bool StampOld(uint8_t* base, uint32_t device, uint32_t old, bool write) {
  if (!old) return true;
  if (const uint32_t fence = Ld32(base, device + 0x2B1C)) {
    if (write) St32(base, old + 8, fence);
    return true;
  }
  return !(Ld32(base, device + 0x2B20) & Ld32(base, old));
}

bool Stream(PPCContext& ctx, uint8_t* base) {
  const uint32_t stream = ctx.r3.u32, buffer = ctx.r4.u32, stride = ctx.r5.u32;
  // No buffer, an instanced stream, or the first plain one after it: the game's.
  if (!buffer || stream >= 16 || ctx.r8.u32 > 1 || Ld32(base, 0x839B4A34u) > 1) return false;
  const uint32_t vb = Ld32(base, buffer + 8), device = Ld32(base, kDevicePtr);
  const uint32_t slot = device + 0x320C + 4 * stream, old = Ld32(base, slot);
  if (!StampOld(base, device, old, false)) return false;
  if (vb) {
    const uint32_t address = Ld32(base, vb + 0x18), size = Ld32(base, vb + 0x1C);
    const uint32_t fetch = device + 0x6F0 + 8 * (17 - stream);
    St32(base, fetch, (((address >> 20) + 0x200) & 0x1000u) + (address & 0x1FFFFFFFu));
    St32(base, fetch + 4, size);
    Or64(base, device + 0x18, (uint64_t(1) << 63) >> ((((0x5F - stream) * 0x5556u) >> 16) + 0x20));
  }
  StampOld(base, device, old, true);
  St32(base, slot, vb);
  const uint32_t words = stride >> 2;
  *Raw(base, device + stream + 0x3250) = uint8_t(words);
  if (words && words != *Raw(base, device + stream + 0x2FD0)) Or64(base, device + 0x10, 0x80000);
  return true;
}

bool Indices(PPCContext& ctx, uint8_t* base) {
  const uint32_t device = ctx.r3.u32, old = Ld32(base, device + 0x31F4);
  if (!StampOld(base, device, old, false)) return false;
  StampOld(base, device, old, true);
  St32(base, device + 0x31F4, ctx.r4.u32);
  return true;
}

bool SameRegisters(const uint8_t* a, const uint8_t* b, uint32_t size) {
  uint64_t diff = 0;
  for (uint32_t i = 0; i < size && !diff; i += 16) {
    uint64_t x[2], y[2];
    std::memcpy(x, a + i, 16);
    std::memcpy(y, b + i, 16);
    diff = (x[0] ^ y[0]) | (x[1] ^ y[1]);
  }
  return !diff;
}

// An upload that ends inside a register is copied to the end of the game's 64-byte block 0x83AFB848 and read from there
// (what follows the block pads it), as the original does. Longer ones of that kind are the game's.
bool Constants(PPCContext& ctx, uint8_t* base, bool pixel) {
  const uint32_t at = ctx.r3.u32, bytes = ctx.r4.u32;
  if ((bytes & 15 ? (bytes & 3) || bytes > 64 : !bytes) || at >= 4096 || bytes > 4096 - at || Me3StaticReplayRecording()) return false;
  const uint32_t device = Ld32(base, kDevicePtr), first = at >> 4, count = (bytes + 15) >> 4;
  const uint32_t block = 0x83AFB848u + 64 - bytes, size = count * 16;
  const uint32_t data = ctx.r5.u32, from = bytes & 15 ? block : data;
  const uint32_t to = device + (pixel ? 0x1780 : 0x780) + first * 16;
  // As the native upload's bounds (n_d3d_constants.h): no wrap, no crossing of the physical view, no overlap.
  if ((device & 15) || uint64_t(from) + size > 0xE0000000ull || uint64_t(to) + size > 0xE0000000ull ||
      (from < to + size && to < from + size))
    return false;
  if (from != data) {
    if (uint64_t(data) + bytes > 0xE0000000ull || (data < block + bytes && block < data + bytes)) return false;
    std::memcpy(Raw(base, block), Raw(base, data), bytes);
  }
  // me3_constants_skip_same: the bytes are the device's already, so they reached the renderer when they were written (or
  // their group is still marked): no mark, and the draw neither copies nor uploads the group again.
  if (g_skip_same && banjo::renut_gpu::Me3AbTargetOn(229) && SameRegisters(Raw(base, to), Raw(base, from), size))
    return true;
  std::memcpy(Raw(base, to), Raw(base, from), size);
  const uint32_t group = first >> 2, last = (first + count - 1) >> 2;
  Or64(base, device + (pixel ? 8 : 0), uint64_t(int64_t(uint64_t(1) << 63) >> (last - group)) >> group);
  return true;
}

struct Counts {
  uint64_t calls = 0, native = 0, same = 0, wrong = 0;
};
Counts g_counts[kSlots];
Counts g_census[kMe3CensusSlots];
uint64_t g_census_bytes[kMe3CensusSlots] = {};

// One byte for the switches: a frame asks about 30,000 times. (Init-only cvars, read at the first call.)
bool Latch() {
  g_me3_setter_check = REXCVAR_GET(me3_native_setters) && REXCVAR_GET(me3_native_setters_check);
  g_skip_same = REXCVAR_GET(me3_constants_skip_same);
  g_mode = !REXCVAR_GET(me3_native_setters) ? 0 : g_me3_setter_check ? 2 : 1;
  return g_mode != 0;
}
inline bool On() {
  if (!g_mode) return false;
  if (g_mode == 0xFF) [[unlikely]]
    if (!Latch()) return false;
  return banjo::renut_gpu::Me3AbTargetOn(227) && !me3_watch::range.load(std::memory_order_relaxed);
}
inline bool CheckOn() { return g_mode == 2; }

void Report() {
  using Clock = std::chrono::steady_clock;
  static Clock::time_point since = Clock::now();
  const auto now = Clock::now();
  if (now - since < std::chrono::seconds(10)) return;
  since = now;
  std::string line;
  for (int i = 0; i < kSlots; ++i) {
    line += fmt::format("{}{} {} calls, {} native, {} unchanged, {} WRONG", i ? "; " : "", kSlotName[i],
                        g_counts[i].calls, g_counts[i].native, g_counts[i].same, g_counts[i].wrong);
    g_counts[i] = {};
  }
  REXLOG_INFO("[me3-setters] {}", line);
  constexpr const char* names[kMe3CensusSlots] = {"texture", "VS upload", "PS upload"};
  line.clear();
  for (int i = 0; i < kMe3CensusSlots; ++i) {
    line += fmt::format("{}{} {} calls ({} bytes each), {} unchanged", i ? "; " : "", names[i], g_census[i].calls,
                        g_census[i].calls ? g_census_bytes[i] / g_census[i].calls : 0, g_census[i].same);
    g_census[i] = {};
    g_census_bytes[i] = 0;
  }
  REXLOG_INFO("[me3-setters] the game's: {}", line);
}

// The device without its fences and flags (+0x2B00 .. +0x2F7F): other threads write there at any time (+0x2B74), and no
// setter here does.
constexpr uint32_t kPrivateFrom = 0x2B00, kPrivateTo = 0x2F80;
void CopyDevice(uint8_t* to, const uint8_t* from) {
  std::memcpy(to, from, kPrivateFrom);
  std::memcpy(to + kPrivateTo, from + kPrivateTo, kDeviceBytes - kPrivateTo);
}
bool SameDevice(const uint8_t* a, const uint8_t* b, uint32_t from = 0) {
  return !std::memcmp(a + from, b + from, kPrivateFrom - from) &&
         !std::memcmp(a + kPrivateTo, b + kPrivateTo, kDeviceBytes - kPrivateTo);
}

// Native, then the game's own on the same start; the device and the old buffer's fence word must agree. The dirty bits
// (+0 .. +0x2F) count for "wrong", not for "unchanged".
[[gnu::noinline, gnu::cold]] void Check(PPCContext& ctx, uint8_t* base, Slot slot, uint32_t device, uint32_t old,
                                        bool (*native)(PPCContext&, uint8_t*), PPCFunc* original) {
  static thread_local uint8_t before[kDeviceBytes], after[kDeviceBytes];
  uint8_t* const at = Raw(base, device);
  Counts& c = g_counts[slot];
  ++c.calls;
  const uint32_t arg = ctx.r3.u32;
  uint32_t fence = 0, native_fence = 0;
  CopyDevice(before, at);
  if (old) fence = Ld32(base, old + 8);
  const bool ran = native(ctx, base);
  CopyDevice(after, at);
  if (old) native_fence = Ld32(base, old + 8);
  CopyDevice(at, before);
  if (old) St32(base, old + 8, fence);
  original(ctx, base);
  c.native += ran;
  c.same += SameDevice(at, before, 0x30);
  const uint32_t skip = g_skip_same && (slot == kVs || slot == kPs) ? 0x10 : 0;  // the constants' marks may differ
  if (ran ? !SameDevice(at, after, skip) || (old && Ld32(base, old + 8) != native_fence)
          : !SameDevice(after, before)) {
    ++c.wrong;
    static std::atomic<int> told{0};
    if (told.fetch_add(1) < 20) {
      uint32_t k = 0;
      while (k < kDeviceBytes && (at[k] == after[k] || (k >= kPrivateFrom && k < kPrivateTo))) ++k;
      REXLOG_WARN("[me3-setters] {} WRONG: first at device +0x{:X}, r3 {:08X}, ran {}", kSlotName[slot], k,
                  arg, ran);
    }
  }
  Report();
}

}  // namespace

void Me3SetterCensus::Before(const uint8_t* base, uint32_t offset) {
  if (!bytes || bytes > sizeof(before)) return;
  at = Raw(base, Ld32(base, kDevicePtr) + offset);
  std::memcpy(before, at, bytes);
}
void Me3SetterCensus::After() {
  ++g_census[slot].calls;
  g_census_bytes[slot] += bytes;
  g_census[slot].same += std::memcmp(before, at, bytes) == 0;
}

// Constants above for a source the caller vouches for: mesh data or its own buffer, never the device or the game's block.
bool Me3NativeUpload(uint8_t* base, uint32_t device, bool pixel, uint32_t at, uint32_t bytes, const uint8_t* from) {
  if ((bytes & 15 ? (bytes & 3) || bytes > 64 : !bytes) || at >= 4096 || bytes > 4096 - at || (device & 15)) return false;
  if (g_mode == 0xFF) [[unlikely]] Latch();
  const uint32_t first = at >> 4, count = (bytes + 15) >> 4, size = count * 16;
  if (bytes & 15) {  // through the game's block, whose follower pads the last register
    uint8_t* const block = Raw(base, 0x83AFB848u + 64 - bytes);
    std::memcpy(block, from, bytes);
    from = block;
  }
  uint8_t* const to = Raw(base, device + (pixel ? 0x1780 : 0x780) + first * 16);
  if (g_mode && g_skip_same && banjo::renut_gpu::Me3AbTargetOn(229) && SameRegisters(to, from, size)) return true;
  std::memcpy(to, from, size);
  const uint32_t group = first >> 2, last = (first + count - 1) >> 2;
  Or64(base, device + (pixel ? 8 : 0), uint64_t(int64_t(uint64_t(1) << 63) >> (last - group)) >> group);
  return true;
}

bool Me3NativeRaster(PPCContext& ctx, uint8_t* base) {
  if (!On()) return false;
  if (CheckOn()) [[unlikely]] {
    Check(ctx, base, kRaster, Ld32(base, kDevicePtr), 0, Raster, __imp__sub_82B6CB50);
    return true;
  }
  return Raster(ctx, base);
}

bool Me3NativeStream(PPCContext& ctx, uint8_t* base) {
  if (!On()) return false;
  if (CheckOn()) [[unlikely]] {
    const uint32_t device = Ld32(base, kDevicePtr);
    Check(ctx, base, kStream, device, ctx.r3.u32 < 16 ? Ld32(base, device + 0x320C + 4 * ctx.r3.u32) : 0, Stream,
          __imp__sub_82B63CC8);
    return true;
  }
  return Stream(ctx, base);
}

REX_HOOK_RAW(sub_82E86FD8) {  // D3DDevice_SetIndices
  if (On()) {
    if (CheckOn()) [[unlikely]] {
      Check(ctx, base, kIndices, ctx.r3.u32, Ld32(base, ctx.r3.u32 + 0x31F4), Indices, __imp__sub_82E86FD8);
      return;
    }
    if (Indices(ctx, base)) return;
  }
  __imp__sub_82E86FD8(ctx, base);
}

REX_HOOK_RAW(sub_82B64390) {  // RHISetVertexShaderParameter
  if (On()) {
    if (CheckOn()) [[unlikely]] {
      Check(ctx, base, kVs, Ld32(base, kDevicePtr), 0,
            [](PPCContext& c, uint8_t* b) { return Constants(c, b, false); }, __imp__sub_82B64390);
      return;
    }
    if (Constants(ctx, base, false)) return;
  }
  __imp__sub_82B64390(ctx, base);
}

REX_HOOK_RAW(sub_82B644D0) {  // RHISetPixelShaderParameter
  if (On()) {
    if (CheckOn()) [[unlikely]] {
      Check(ctx, base, kPs, Ld32(base, kDevicePtr), 0,
            [](PPCContext& c, uint8_t* b) { return Constants(c, b, true); }, __imp__sub_82B644D0);
      return;
    }
    if (Constants(ctx, base, true)) return;
  }
  __imp__sub_82B644D0(ctx, base);
}
