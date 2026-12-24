// ME3 (2026-12-22): the per-mesh shader parameters of the static and dynamic draws, native
// (work/me3_perf_map/mesh_params_1222.md).
//
//   sub_829215A0  vertex shader: the primitive's bounds and four more, which hardly any shader uses
//                 (r3 params, r4 shader, r5 primitive, r6 mesh)
//   sub_82922908  pixel shader: the same five (sub_829212A0), the mesh's two matrices, its facing sign, an opacity value
//                 (r3 params, r4 shader, r5 primitive or 0, r6 mesh, r7 view, r8 back faces)
//   sub_82B004A8 / sub_8255F9D0  the vertex factories' SetMesh: world matrix, its determinant's sign, inverse
//                 (r3 params, r4 shader, r5 mesh, r6 view)
// A parameter is {u16 first byte, u16 bytes}, 0 bytes = the shader does not use it. The game reads the primitive, the mesh
// and the material before it looks at the sizes (in B68 38 % of sub_829215A0 was that one load); here the size comes first
// and unused data is never touched. The uploads are me3_native_setters.cpp's: the same device bytes.
// Left to the game: shaders that do use the primitive's five, the opacity or the LOD fade, a shader not yet set up, and
// every call while the mesh grouping or the replay records uploads.
// Not done here that the game does: sub_82597280 fills the material proxy's frame cache (+0x58 the frame, +0x5C) also when
// the value is not used. No code was found that reads it without comparing the frame first (what was searched: the note).
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <string>

#include <fmt/format.h>
#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>

#include "../src/cpu/sa2_hot_common.h"
#include "me3_native_setters.h"
#include "me3_watch.h"

REXCVAR_DECLARE(bool, me3_constants_skip_same);
REXCVAR_DEFINE_BOOL(me3_native_mesh_params, false, "ME3/Performance",
                    "Per-mesh shader parameters (matrices, bounds, facing) set by short native functions that read only "
                    "what the shader uses (same device bytes). A/B 232")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_native_mesh_params_check, false, "ME3/Diagnostics",
                    "With me3_native_mesh_params: run the game's own function after each native one on the same device and "
                    "compare all of it. '[me3-mesh-params]' lines every 10 s. Slow")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REX_EXTERN(__imp__sub_829215A0);
REX_EXTERN(__imp__sub_82922908);
REX_EXTERN(__imp__sub_82B004A8);
REX_EXTERN(__imp__sub_8255F9D0);

namespace banjo::renut_gpu {
bool Me3AbTargetOn(int target);  // banjo_renut_tuning.cpp
}
bool Me3StaticReplayRecording();  // me3_static_replay.cpp: a recorder sits in the constant setters

namespace {

using sa2::hot::Ld32;
using sa2::hot::Raw;
constexpr uint32_t kDevicePtr = 0x83A5F1A8u;
constexpr uint32_t kFloats = 0x8220CEA0u;  // -1.0; +0x5C 1.0

enum Slot { kVsMesh, kPsMesh, kSetMeshA, kSetMeshB, kSlots };
constexpr const char* kSlotName[kSlots] = {"VS 829215A0", "PS 82922908", "SetMesh 82B004A8", "SetMesh 8255F9D0"};
enum Left { kNative, kRecording, kShader, kPrimitive, kFade, kOpacity, kUpload, kLefts };
constexpr const char* kLeftName[kLefts] = {"native", "recording", "shader", "primitive data", "fade", "opacity", "upload"};

struct Counts {  // UE3's render thread
  uint64_t by[kLefts] = {}, checked = 0, wrong = 0;
};
Counts g_counts[kSlots];
uint64_t g_uploads = 0;
uint8_t g_mode = 0xFF;  // 0 the game's own, 1 native, 2 native and checked; 0xFF not read yet

inline uint32_t Ld16(const uint8_t* base, uint32_t a) {
  uint16_t v;
  std::memcpy(&v, Raw(base, a), 2);
  return __builtin_bswap16(v);
}
inline float LdF(const uint8_t* base, uint32_t a) { return std::bit_cast<float>(Ld32(base, a)); }
inline void PutF(uint8_t* to, float f) {
  const uint32_t v = __builtin_bswap32(std::bit_cast<uint32_t>(f));
  std::memcpy(to, &v, 4);
}

// One parameter, at most 'have' bytes of 'from'. False: an upload the native setter does not take.
inline bool Put(uint8_t* base, uint32_t device, bool pixel, uint32_t param, uint32_t bytes, const uint8_t* from, uint32_t have) {
  ++g_uploads;
  return Me3NativeUpload(base, device, pixel, Ld16(base, param), bytes < have ? bytes : have, from);
}

// sub_829215A0 / sub_829212A0: whether the shader uses any of the five. (Not once in 1.2 M checked calls on Mars.)
inline bool UsesPrimitive(const uint8_t* base, uint32_t params) {
  return Ld16(base, params + 6) | Ld16(base, params + 0xA) | Ld16(base, params + 0xE) | Ld16(base, params + 0x12) |
         Ld16(base, params + 0x16);
}
inline bool ShaderReady(const uint8_t* base, uint32_t shader) { return Ld32(base, shader + 0x10) >> 31; }

Left VsMesh(PPCContext& ctx, uint8_t* base) {
  const uint32_t params = ctx.r3.u32;
  if (Me3StaticReplayRecording()) return kRecording;
  if (!ShaderReady(base, ctx.r4.u32)) return kShader;
  return UsesPrimitive(base, params) ? kPrimitive : kNative;  // native: nothing to set
}

Left PsMesh(PPCContext& ctx, uint8_t* base) {
  const uint32_t params = ctx.r3.u32, primitive = ctx.r5.u32, mesh = ctx.r6.u32, view = ctx.r7.u32;
  if (Me3StaticReplayRecording()) return kRecording;
  if (!ShaderReady(base, ctx.r4.u32)) return kShader;
  if (Ld16(base, params + 0x8A)) return kFade;
  if (Ld16(base, params + 0x76)) return kOpacity;
  if (primitive && (UsesPrimitive(base, params) || (Ld16(base, params + 0x7A) | Ld16(base, params + 0x82) | Ld16(base, params + 0x86))))
    return kPrimitive;
  const uint32_t device = Ld32(base, kDevicePtr);
  if (const uint32_t n = Ld16(base, params + 0x4A))
    if (!Put(base, device, true, params + 0x48, n, Raw(base, mesh + 0x30), 64)) return kUpload;
  if (const uint32_t n = Ld16(base, params + 0x4E))
    if (!Put(base, device, true, params + 0x4C, n, Raw(base, mesh + 0x70), 64)) return kUpload;
  uint8_t v[4];
  if (const uint32_t n = Ld16(base, params + 0x6E)) {
    const bool mirrored = (Ld32(base, view + 0x444) != 0) != ((Ld32(base, mesh + 0xD0) >> 30 & 1) != 0);
    std::memcpy(v, Raw(base, (ctx.r8.u32 != 0) == mirrored ? kFloats + 0x5C : kFloats), 4);
    if (!Put(base, device, true, params + 0x6C, n, v, 4)) return kUpload;
  }
  return kNative;
}

// The sign of the determinant of the 3x3 at m, in the game's order of operations.
float DeterminantSign(const uint8_t* base, uint32_t m) {
  const auto f = [&](uint32_t o) { return LdF(base, m + o); };
  const float a = std::fma(f(4), f(0x28), -(f(8) * f(0x24)));
  const float b = std::fma(f(0x14), f(0x28), -(f(0x18) * f(0x24)));
  const float c = std::fma(f(4), f(0x18), -(f(8) * f(0x14)));
  const float d = std::fma(c, f(0x20), std::fma(b, f(0), -(a * f(0x10))));
  return d >= 0.0f ? 1.0f : -1.0f;
}

Left SetMesh(PPCContext& ctx, uint8_t* base) {
  const uint32_t params = ctx.r3.u32, mesh = ctx.r5.u32, view = ctx.r6.u32;
  if (Me3StaticReplayRecording()) return kRecording;
  if (!ShaderReady(base, ctx.r4.u32)) return kShader;
  const uint32_t device = Ld32(base, kDevicePtr);
  const uint32_t world_bytes = Ld16(base, params + 6), sign_bytes = Ld16(base, params + 0xA);
  if (world_bytes | sign_bytes) ctx.fpscr.disableFlushMode();
  if (world_bytes) {
    uint8_t world[64];
    std::memcpy(world, Raw(base, mesh + 0x30), 64);
    for (uint32_t i = 0; i < 12; i += 4) PutF(world + 48 + i, LdF(base, view + 0x220 + i) + LdF(base, mesh + 0x60 + i));
    if (!Put(base, device, false, params + 4, world_bytes, world, 64)) return kUpload;
  }
  if (sign_bytes) {
    uint8_t sign[4];
    PutF(sign, DeterminantSign(base, mesh + 0x30));
    if (!Put(base, device, false, params + 8, sign_bytes, sign, 4)) return kUpload;
  }
  if (const uint32_t n = Ld16(base, params + 0xE))
    if (!Put(base, device, false, params + 0xC, n, Raw(base, mesh + 0x70), 64)) return kUpload;
  return kNative;
}

[[gnu::noinline, gnu::cold]] void Report() {
  using Clock = std::chrono::steady_clock;
  static Clock::time_point since = Clock::now();
  const auto now = Clock::now();
  if (now - since < std::chrono::seconds(10)) return;
  since = now;
  std::string line;
  for (int i = 0; i < kSlots; ++i) {
    const Counts& c = g_counts[i];
    line += fmt::format("{}{}:", i ? "; " : "", kSlotName[i]);
    for (int k = 0; k < kLefts; ++k)
      if (c.by[k] || !k) line += fmt::format(" {} {}", c.by[k], kLeftName[k]);
    if (c.checked) line += fmt::format(", {} compared, {} WRONG", c.checked, c.wrong);
    g_counts[i] = {};
  }
  REXLOG_INFO("[me3-mesh-params] {}; {} parameters set", line, g_uploads);
  g_uploads = 0;
}

// The checks: with me3_constants_skip_same ours marks no constants that stay the same (device +0 vertex, +8 pixel), the game's code marks
// them all. Marks only the game set are taken over into 'ours'; one that only ours set stays a difference.
inline void ForgiveSkippedMarks(uint8_t* ours, const uint8_t* game) {
  static const bool skip = REXCVAR_GET(me3_constants_skip_same);
  for (int i = 0; skip && i < 16; ++i)
    if (!(ours[i] & ~game[i])) ours[i] = game[i];
}

// As me3_native_setters_check: native, then the game's own on the same start. The setters it calls keep their own buffers.
constexpr uint32_t kDeviceBytes = 0x3680, kPrivateFrom = 0x2B00, kPrivateTo = 0x2F80;  // other threads write the gap
[[gnu::noinline, gnu::cold]] void Check(PPCContext& ctx, uint8_t* base, Slot slot, Left (*native)(PPCContext&, uint8_t*),
                                        PPCFunc* original) {
  static thread_local uint8_t before[kDeviceBytes], after[kDeviceBytes];
  uint8_t* const at = Raw(base, Ld32(base, kDevicePtr));
  const auto copy = [](uint8_t* to, const uint8_t* from) {
    std::memcpy(to, from, kPrivateFrom);
    std::memcpy(to + kPrivateTo, from + kPrivateTo, kDeviceBytes - kPrivateTo);
  };
  const uint32_t args[6] = {ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32, ctx.r8.u32};
  Counts& c = g_counts[slot];
  copy(before, at);
  const Left left = native(ctx, base);
  copy(after, at);
  copy(at, before);
  original(ctx, base);
  ++c.by[left];
  if (left == kNative) {
    ++c.checked;
    ForgiveSkippedMarks(after, at);
    uint32_t k = 0;
    while (k < kDeviceBytes && (at[k] == after[k] || (k >= kPrivateFrom && k < kPrivateTo))) ++k;
    if (k < kDeviceBytes) {
      ++c.wrong;
      static std::atomic<int> told{0};
      if (told.fetch_add(1) < 20)
        REXLOG_WARN("[me3-mesh-params] {} WRONG: first at device +0x{:X}, args {:08X} {:08X} {:08X} {:08X} {:08X} {:08X}",
                    kSlotName[slot], k, args[0], args[1], args[2], args[3], args[4], args[5]);
    }
  }
  Report();
}

template <Slot slot, Left (*native)(PPCContext&, uint8_t*)>
inline void Run(PPCContext& ctx, uint8_t* base, PPCFunc* original) {
  if (g_mode == 0xFF) [[unlikely]]
    g_mode = !REXCVAR_GET(me3_native_mesh_params) ? 0 : REXCVAR_GET(me3_native_mesh_params_check) ? 2 : 1;
  if (!g_mode || !banjo::renut_gpu::Me3AbTargetOn(232) || me3_watch::range.load(std::memory_order_relaxed))
    return original(ctx, base);
  if (g_mode == 2) [[unlikely]]
    return Check(ctx, base, slot, native, original);
  const Left left = native(ctx, base);
  if (!(++g_counts[slot].by[left] & 0x3FFF)) [[unlikely]] Report();
  if (left != kNative) original(ctx, base);  // (all of it again: the same bytes)
}

}  // namespace

REX_HOOK_RAW(sub_829215A0) { Run<kVsMesh, VsMesh>(ctx, base, __imp__sub_829215A0); }
REX_HOOK_RAW(sub_82922908) { Run<kPsMesh, PsMesh>(ctx, base, __imp__sub_82922908); }
REX_HOOK_RAW(sub_82B004A8) { Run<kSetMeshA, SetMesh>(ctx, base, __imp__sub_82B004A8); }
REX_HOOK_RAW(sub_8255F9D0) { Run<kSetMeshB, SetMesh>(ctx, base, __imp__sub_8255F9D0); }
