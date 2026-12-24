// ME3 (2026-12-22): the material's pixel shader parameters, native (work/me3_perf_map/material_1222.md).
//
//   sub_82921FC8  r3 params, r4 shader, r5 context {+0 material proxy, +0xC view}
// A parameter is {u16 first byte or sampler, u16 bytes or 0 = not used}. The params, in the game's order:
//   +0           the view's 16 bytes +0x2F0
//   +0x18 / +0x24 / +0x30 / +0x3C  arrays (pointer, count) of {u32 index, param}: vectors and scalars from the proxy's
//                values (+0x10, +0x1C), 2D and cube textures from its texture lists (+0x40, +0x4C)
//   +0x50 / +0x54 / +0x58  view matrices +0x60, +0x2B0, +0x1A0;   +0x70  1 / the view family's time scale, some materials
//   +0x5C        the scene textures (sub_82A17BF0)
// A texture in use gets the current time (+0x1C, for the streaming) and, while it fades in, a mip bias (+0x28 .. +0x34).
// Here the unused parameters touch no data, the uploads are me3_native_setters.cpp's, and a sampler that already has its
// texture, state and bias is seen in the game's own table without the call to sub_82B64170.
// Left to the game: a proxy whose values are not this frame's (it computes them), an unready shader, recording.
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

#include <fmt/format.h>
#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>

#include "../src/cpu/sa2_hot_common.h"
#include "me3_native_setters.h"
#include "me3_watch.h"

REXCVAR_DECLARE(bool, me3_constants_skip_same);
REXCVAR_DEFINE_BOOL(me3_native_material, false, "ME3/Performance",
                    "Material shader parameters (values, textures, view matrices) set by one native function that reads only "
                    "what the shader uses (same device bytes). A/B 234")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_native_material_check, false, "ME3/Diagnostics",
                    "With me3_native_material: run the game's own function after each native one on the same start and compare "
                    "the device, the sampler table and the textures' time stamps. '[me3-material]' lines every 10 s. Slow")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REX_EXTERN(__imp__sub_82921FC8);
REX_EXTERN(__imp__sub_82B64170);
REX_EXTERN(sub_82597280);
REX_EXTERN(sub_82A17BF0);

namespace banjo::renut_gpu {
bool Me3AbTargetOn(int target);  // banjo_renut_tuning.cpp
}
bool Me3StaticReplayRecording();  // me3_static_replay.cpp: a recorder sits in the setters

namespace {

using sa2::hot::Ld32;
using sa2::hot::Raw;
constexpr uint32_t kDevicePtr = 0x83A5F1A8u;
constexpr uint32_t kSamplersPtr = 0x83B1CD4Cu;   // sub_82B67BE0's object: +0 the table {state, texture, bias} by sampler
constexpr uint32_t kTime = 0x83AF31B8u;          // double, stamped into the textures
constexpr uint32_t kFadeTime = 0x83AFDB30u, kFadeOn = 0x839B60E0u;
constexpr uint32_t kBiasStep = 0x8220D088u;      // a smaller change of the bias is not set
constexpr uint32_t kSceneTextures = 0x83B187A8u;
constexpr uint32_t kUsesTimeScale = 0x825878D8u;  // the materials' virtual +0x80: a flag of the material resource

enum Left { kNative, kRecording, kShader, kValues, kSamplers, kVirtual, kUpload, kLefts };
constexpr const char* kLeftName[kLefts] = {"native", "recording", "shader", "values not of this frame", "no sampler table",
                                           "other virtual", "upload"};
struct Counts {  // UE3's render thread
  uint64_t by[kLefts] = {}, uploads = 0, textures = 0, texture_calls = 0, scene = 0, checked = 0, clock_moved = 0, wrong = 0;
} g_counts;
uint8_t g_mode = 0xFF;  // 0 the game's own, 1 native, 2 native and checked; 0xFF not read yet

inline uint32_t Ld16(const uint8_t* base, uint32_t a) {
  uint16_t v;
  std::memcpy(&v, Raw(base, a), 2);
  return __builtin_bswap16(v);
}
inline float LdF(const uint8_t* base, uint32_t a) { return std::bit_cast<float>(Ld32(base, a)); }

// One parameter, at most 'have' bytes from guest address 'from' (read only when the shader uses it).
inline bool Put(uint8_t* base, uint32_t device, uint32_t param, uint32_t from, uint32_t have) {
  const uint32_t bytes = Ld16(base, param + 2);
  if (!bytes) return true;
  ++g_counts.uploads;
  return Me3NativeUpload(base, device, true, Ld16(base, param), bytes < have ? bytes : have, Raw(base, from));
}

inline bool PutValues(uint8_t* base, uint32_t device, uint32_t array, uint32_t values) {
  const uint32_t entries = Ld32(base, array);
  const int32_t n = int32_t(Ld32(base, array + 4));
  for (int32_t i = 0; i < n; ++i) {
    const uint32_t e = entries + uint32_t(i) * 8;
    if (!Put(base, device, e + 4, values + Ld32(base, e) * 16, 16)) return false;
  }
  return true;
}

inline void Stamp(uint8_t* base, uint32_t texture) { std::memcpy(Raw(base, texture + 0x1C), Raw(base, kTime), 8); }

// sub_82B64170, called only when it would set something.
inline void Sampler(PPCContext& ctx, uint8_t* base, uint32_t samplers, uint32_t slot, uint32_t texture, float bias) {
  const uint32_t state = Ld32(base, texture + 0x18), data = Ld32(base, texture + 0x14);
  const uint32_t entry = Ld32(base, samplers) + slot * 12;
  ++g_counts.textures;
  if (Ld32(base, entry) == state && Ld32(base, entry + 4) == data &&
      std::fabs(LdF(base, entry + 8) - bias) < LdF(base, kBiasStep))
    return;
  ++g_counts.texture_calls;
  ctx.r3.u64 = samplers;
  ctx.r4.u64 = slot;
  ctx.r5.u64 = state;
  ctx.r6.u64 = data;
  ctx.f1.f64 = double(bias);
  __imp__sub_82B64170(ctx, base);  // (the hook on it only records)
}

float FadeBias(const uint8_t* base, uint32_t texture) {
  if (!(LdF(base, kFadeOn) >= 0.0f)) return 0.0f;
  const float t = (LdF(base, kFadeTime) - LdF(base, texture + 0x2C)) * LdF(base, texture + 0x30);
  const float done = t - 1.0f >= 0.0f ? 1.0f : t;
  return float(-std::fma(double(done), double(LdF(base, texture + 0x28)), -double(LdF(base, texture + 0x34))));  // as the game's code
}

Left Material(PPCContext& ctx, uint8_t* base) {
  const uint32_t params = ctx.r3.u32, shader = ctx.r4.u32, context = ctx.r5.u32;
  if (Me3StaticReplayRecording()) return kRecording;
  if (!(Ld32(base, shader + 0x10) >> 31)) return kShader;
  const uint32_t proxy = Ld32(base, context), view = Ld32(base, context + 0xC);
  const uint32_t frame = Ld32(base, view + 0x54);
  if (!Ld32(base, proxy + 4) || Ld32(base, proxy + 8) != frame || frame == 0xFFFFFFFFu) return kValues;
  const uint32_t samplers = Ld32(base, kSamplersPtr), device = Ld32(base, kDevicePtr);
  if (!samplers) return kSamplers;

  // The material's shader resource: from the proxy's cache, or the game's function fills it (as in the original).
  uint32_t material;
  if (Ld32(base, proxy + 0x58) == frame) {
    material = Ld32(base, proxy + 0x5C);
  } else {
    ctx.r3.u64 = proxy;
    ctx.r4.u64 = view;
    sub_82597280(ctx, base);
    material = ctx.r3.u32;
  }
  const uint32_t scale_bytes = Ld16(base, params + 0x72);
  if (scale_bytes && Ld32(base, Ld32(base, material) + 0x80) != kUsesTimeScale) return kVirtual;
  ctx.fpscr.disableFlushMode();

  if (!Put(base, device, params, view + 0x2F0, 16)) return kUpload;
  if (!PutValues(base, device, params + 0x18, Ld32(base, proxy + 0x10))) return kUpload;
  if (!PutValues(base, device, params + 0x24, Ld32(base, proxy + 0x1C))) return kUpload;

  const auto textures = [&](uint32_t array, uint32_t list, bool cube) {
    const int32_t n = int32_t(Ld32(base, array + 4));
    if (n <= 0) return;
    const uint32_t entries = Ld32(base, array), from = Ld32(base, list);
    for (int32_t i = 0; i < n; ++i) {
      const uint32_t e = entries + uint32_t(i) * 8;
      const bool used = Ld16(base, e + 6) != 0;
      if (!used && !cube) continue;
      const uint32_t texture = Ld32(base, from + Ld32(base, e) * 4);
      Stamp(base, texture);  // (cube textures also when the shader does not use them)
      if (used) Sampler(ctx, base, samplers, Ld16(base, e + 4), texture, cube ? 0.0f : FadeBias(base, texture));
    }
  };
  textures(params + 0x30, proxy + 0x40, false);
  textures(params + 0x3C, proxy + 0x4C, true);

  if (!Put(base, device, params + 0x50, view + 0x60, 64)) return kUpload;
  if (!Put(base, device, params + 0x54, view + 0x2B0, 64)) return kUpload;
  if (!Put(base, device, params + 0x58, view + 0x1A0, 64)) return kUpload;
  if (scale_bytes && (Ld32(base, Ld32(base, material + 0x94) + 0x2FC) >> 7 & 1)) {
    const uint32_t v = __builtin_bswap32(std::bit_cast<uint32_t>(1.0f / LdF(base, Ld32(base, view) + 0x44)));
    ++g_counts.uploads;
    if (!Me3NativeUpload(base, device, true, Ld16(base, params + 0x70), scale_bytes < 4 ? scale_bytes : 4,
                         reinterpret_cast<const uint8_t*>(&v)))
      return kUpload;
  }
  if (Ld16(base, params + 0x5E) | Ld16(base, params + 0x62)) {
    ++g_counts.scene;
    ctx.r3.u64 = params + 0x5C;
    ctx.r4.u64 = view;
    ctx.r5.u64 = shader;
    ctx.r6.u64 = 0;
    ctx.r7.u64 = kSceneTextures + (Ld32(base, kSceneTextures + 0x18) ? 0xBC : 0x94);
    sub_82A17BF0(ctx, base);
  }
  return kNative;
}

[[gnu::noinline, gnu::cold]] void Report() {
  using Clock = std::chrono::steady_clock;
  static Clock::time_point since = Clock::now();
  const auto now = Clock::now();
  if (now - since < std::chrono::seconds(10)) return;
  since = now;
  std::string line;
  const Counts& c = g_counts;
  for (int k = 0; k < kLefts; ++k)
    if (c.by[k] || !k) line += fmt::format("{}{} {}", k ? ", " : "", c.by[k], kLeftName[k]);
  if (c.checked) line += fmt::format(", {} compared, {} WRONG ({} stamps with the clock moving)", c.checked, c.wrong, c.clock_moved);
  REXLOG_INFO("[me3-material] {}; {} uploads, {} samplers ({} changed), {} with scene textures", line, c.uploads, c.textures,
              c.texture_calls, c.scene);
  g_counts = {};
}

// The checks: with me3_constants_skip_same ours marks no constants that stay the same (device +0 vertex, +8 pixel), the game's code marks
// them all. Marks only the game set are taken over into 'ours'; one that only ours set stays a difference.
inline void ForgiveSkippedMarks(uint8_t* ours, const uint8_t* game) {
  static const bool skip = REXCVAR_GET(me3_constants_skip_same);
  for (int i = 0; skip && i < 16; ++i)
    if (!(ours[i] & ~game[i])) ours[i] = game[i];
}

constexpr uint32_t kDeviceBytes = 0x3680, kPrivateFrom = 0x2B00, kPrivateTo = 0x2F80;  // other threads write the gap
[[gnu::noinline, gnu::cold]] void Check(PPCContext& ctx, uint8_t* base) {
  // The device (without the gap), then the sampler table, then each listed texture's stamp.
  struct Part {
    uint32_t at, size;
  };
  static std::vector<Part> parts;
  static std::vector<uint8_t> before, after;
  const uint32_t params = ctx.r3.u32, proxy = Ld32(base, ctx.r5.u32), device = Ld32(base, kDevicePtr);
  parts.assign({{device, kPrivateFrom}, {device + kPrivateTo, kDeviceBytes - kPrivateTo}});
  if (const uint32_t samplers = Ld32(base, kSamplersPtr)) {
    const uint32_t n = Ld32(base, samplers + 4);
    if (n && n <= 64) parts.push_back({Ld32(base, samplers), n * 12});
  }
  const uint32_t view = Ld32(base, ctx.r5.u32 + 0xC);
  if (Ld32(base, proxy + 4) && Ld32(base, proxy + 8) == Ld32(base, view + 0x54))  // else the lists are not filled yet
    for (const uint32_t k : {0u, 1u}) {
      const uint32_t array = params + 0x30 + 12 * k, list = Ld32(base, proxy + 0x40 + 12 * k);
      const int32_t n = int32_t(Ld32(base, array + 4));
      for (int32_t i = 0; i < n && i < 32; ++i) {
        const uint32_t e = Ld32(base, array) + uint32_t(i) * 8;
        parts.push_back({Ld32(base, list + Ld32(base, e) * 4) + 0x1C, 8});
      }
    }
  const auto save = [&](std::vector<uint8_t>& to) {
    to.clear();
    for (const Part& p : parts) to.insert(to.end(), Raw(base, p.at), Raw(base, p.at) + p.size);
  };
  save(before);
  // Stamps of the same frame are equal already: spoil them, so that a missing one shows.
  size_t at = 0;
  const auto spoil = [&] {
    for (const Part& p : parts)
      if (p.size == 8) std::memset(Raw(base, p.at), 0x3A, 8);
  };
  spoil();
  const PPCContext start = ctx;
  const auto word = [&](uint32_t a) { return uint64_t(Ld32(base, a)) << 32 | Ld32(base, a + 4); };
  const uint64_t time0 = word(kTime);
  const Left left = Material(ctx, base);
  save(after);
  const uint64_t time1 = word(kTime);
  at = 0;
  for (const Part& p : parts) {
    std::memcpy(Raw(base, p.at), before.data() + at, p.size);
    at += p.size;
  }
  spoil();
  ctx = start;
  __imp__sub_82921FC8(ctx, base);
  const uint64_t time2 = word(kTime);
  // The clock runs on while the calls do (another thread's): then each stamp must be a time of its own run.
  const auto clock_moved = [&](const Part& p, size_t offset) {
    if (p.size != 8 || time0 == time2) return false;
    uint64_t v;
    std::memcpy(&v, after.data() + offset, 8);
    const auto d = [](uint64_t x) { return std::bit_cast<double>(x); };
    const double native = d(__builtin_bswap64(v)), game = d(word(p.at));
    return native >= d(time0) && native <= d(time1) && game >= d(time1) && game <= d(time2);
  };
  ++g_counts.by[left];
  if (left == kNative) {
    ++g_counts.checked;
    ForgiveSkippedMarks(after.data(), Raw(base, device));
    at = 0;
    for (size_t i = 0; i < parts.size(); ++i) {
      if (std::memcmp(Raw(base, parts[i].at), after.data() + at, parts[i].size) && clock_moved(parts[i], at)) {
        ++g_counts.clock_moved;
      } else if (std::memcmp(Raw(base, parts[i].at), after.data() + at, parts[i].size)) {
        uint32_t k = 0;
        while (*Raw(base, parts[i].at + k) == after[at + k]) ++k;
        ++g_counts.wrong;
        static int told = 0;
        if (told++ < 20) {
          REXLOG_WARN("[me3-material] WRONG: part {} (0, 1 device, 2 samplers, 3.. textures) {:08X} +0x{:X}, params {:08X}", i,
                      parts[i].at, k, params);
          if (parts[i].size == 8) {
            const auto saved = [&](const std::vector<uint8_t>& v) {
              uint64_t x;
              std::memcpy(&x, v.data() + at, 8);
              return __builtin_bswap64(x);
            };
            size_t same = 0;
            for (const Part& p : parts) same += p.at == parts[i].at;
            std::string object;
            for (uint32_t o = 0; o < 0x38; o += 4) object += fmt::format(" {:08X}", Ld32(base, parts[i].at - 0x1C + o));
            REXLOG_WARN("[me3-material]   stamp before {:016X}, native {:016X}, game {:016X}; time {:016X} {:016X} {:016X}; {} + {} "
                        "textures, listed {} times; object{}",
                        saved(before), saved(after), word(parts[i].at), time0, time1, word(kTime), Ld32(base, params + 0x34),
                        Ld32(base, params + 0x40), same, object);
          }
        }
        break;
      }
      at += parts[i].size;
    }
  }
  // A stamp neither wrote goes back to what it was.
  at = 0;
  for (const Part& p : parts) {
    uint8_t spoiled[8];
    std::memset(spoiled, 0x3A, 8);
    if (p.size == 8 && !std::memcmp(Raw(base, p.at), spoiled, 8)) std::memcpy(Raw(base, p.at), before.data() + at, 8);
    at += p.size;
  }
  Report();
}

}  // namespace

REX_HOOK_RAW(sub_82921FC8) {
  if (g_mode == 0xFF) [[unlikely]]
    g_mode = !REXCVAR_GET(me3_native_material) ? 0 : REXCVAR_GET(me3_native_material_check) ? 2 : 1;
  if (!g_mode || !banjo::renut_gpu::Me3AbTargetOn(234) || me3_watch::range.load(std::memory_order_relaxed))
    return __imp__sub_82921FC8(ctx, base);
  if (g_mode == 2) [[unlikely]]
    return Check(ctx, base);
  const PPCRegister r3 = ctx.r3, r4 = ctx.r4, r5 = ctx.r5;
  const Left left = Material(ctx, base);
  if (!(++g_counts.by[left] & 0xFFF)) [[unlikely]] Report();
  if (left == kNative) return;
  ctx.r3 = r3;
  ctx.r4 = r4;
  ctx.r5 = r5;
  __imp__sub_82921FC8(ctx, base);  // all of it: the same bytes again
}
