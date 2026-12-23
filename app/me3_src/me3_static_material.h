// ME3 (2026-12-23): what the lists of our static world renderer that draw with materials share (me3_static_base.cpp the main colour
// pass, me3_static_light.cpp the sunlight): UE3's material, vertex factory and primitive parameters, on me3_static_engine.h's model.
#pragma once

#include <rex/hook.h>

#include "me3_static_engine.h"

REX_EXTERN(__imp__sub_82921FC8);
REX_EXTERN(sub_82923400);
REX_EXTERN(sub_82597280);

namespace ME3_STATIC_NS {

constexpr uint32_t kTime = 0x83AF31B8u;  // double, stamped into the textures in use
constexpr uint32_t kFadeTime = 0x83AFDB30u, kFadeOn = 0x839B60E0u;
constexpr uint32_t kUsesTimeScale = 0x825878D8u;  // the materials' virtual +0x80: a flag of the material resource

// ---- the game's queries: no device in them ----
#ifndef ME3_STATIC_HELPER
inline uint32_t Call(PPCContext& ctx, uint8_t* base, uint32_t function, uint32_t r3, uint32_t r4) {
  ctx.r3.u64 = r3;
  ctx.r4.u64 = r4;
  rex::runtime::ResolveIndirectFunction(function)(ctx, base);
  return ctx.r3.u32;
}
inline uint32_t Material(PPCContext& ctx, uint8_t* base, uint32_t proxy) {  // the material resource (sub_82597280 keeps it per frame)
  if (L32(base, proxy + 4) && L32(base, proxy + 0x58) == L32(base, g.view + 0x54) && L32(base, proxy + 0x58) != 0xFFFFFFFFu)
    return L32(base, proxy + 0x5C);
  ctx.r3.u64 = proxy;
  ctx.r4.u64 = g.view;
  sub_82597280(ctx, base);
  return ctx.r3.u32;
}
inline uint32_t Virtual(PPCContext& ctx, uint8_t* base, uint32_t object, uint32_t at) {
  return Call(ctx, base, L32(base, L32(base, object) + at), object, 0);
}

// True: it had to run them. ctx.r1: a frame of 0x240 bytes. The proxy's values of this frame, for the pixel (+8) or vertex shader (+0xC): the game's functions with no parameters to set.
inline bool Evaluate(PPCContext& ctx, uint8_t* base, uint32_t proxy, uint32_t shader, bool pixel) {
  const uint32_t frame = L32(base, g.view + 0x54);
  if (L32(base, proxy + 4) && L32(base, proxy + (pixel ? 8 : 0xC)) == frame && frame != 0xFFFFFFFFu) return false;
  const auto start = g_ahead.early ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
  if (g_ahead.early) AheadKeep(proxy + (pixel ? 8 : 0xC), L32(base, proxy + (pixel ? 8 : 0xC)));
  const uint32_t params = ctx.r1.u32 + 0x100, context = ctx.r1.u32 + 0xA0, family = L32(base, g.view);
  std::memset(base + params, 0, 0xA0);
  S32(base, context, proxy);
  S32(base, context + 4, L32(base, family + 0x20));
  S32(base, context + 8, L32(base, family + 0x28));
  S32(base, context + 0xC, g.view);
  ctx.r3.u64 = params;
  ctx.r4.u64 = shader;
  ctx.r5.u64 = context;
  if (pixel) __imp__sub_82921FC8(ctx, base);
  else sub_82923400(ctx, base);
  if (g_ahead.early) {
    g_ahead.evaluate_ns += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
    ++g_ahead.evaluated;
  }
  return true;
}

#else
// The helper runs none of the game's material code: it is not safe on two threads. UE3's render thread has asked for the material and
// evaluated it before (me3_static_helper.cpp); the queries are four small readers of the material resource.
inline uint32_t Call(PPCContext& ctx, uint8_t* base, uint32_t function, uint32_t r3, uint32_t r4) {  // the directional light's fade only
  ctx.r3.u64 = r3;
  ctx.r4.u64 = r4;
  rex::runtime::ResolveIndirectFunction(function)(ctx, base);
  return ctx.r3.u32;
}
inline uint32_t Material(PPCContext&, uint8_t* base, uint32_t proxy) {
  const uint32_t frame = L32(g_in.view, 0x54), material = L32(base, proxy + 0x5C);
  if (L32(base, proxy + 4) && L32(base, proxy + 0x58) == frame && frame != 0xFFFFFFFFu && material) return material;
  g_in.unknown = true;
  return 0;
}
inline uint32_t Virtual(PPCContext&, uint8_t* base, uint32_t object, uint32_t at) {
  if (!object) return 0;
  const uint32_t function = L32(base, L32(base, object) + at);
  if (function == 0x825275A0u) return 1;
  if (function == 0x8266B7E0u) return 0;
  const uint32_t from = L32(base, object + 0x94), flags = from ? L32(base, from + 0x2FC) : 0;
  if (from && function == 0x825876B0u) return flags >> 28 & 1;
  if (from && function == 0x82587918u) return flags >> 4 & 1;
  if (from && function == 0x825876C0u) return (flags >> 26 & 1) && base[from + 0x304] != 0 && base[from + 0x304] != 1 && base[from + 0x304] != 5;
  g_in.unknown = true;
  return 0;
}
#endif

// ---- what we know ----
inline bool KnownShared(uint32_t f) { return f == 0x82BC9D08u || f == 0x8255EE98u || f == 0x825D2560u; }  // the vertex factories' SetSharedState
inline bool KnownSetMesh(uint32_t f) { return f == 0x82B004A8u || f == 0x8255F9D0u || f == 0x825D2AD0u || f == 0x82A2FA60u; }
// Parameters the game fills through virtual calls: where, 0: none.
inline uint32_t VirtualParameters(const uint8_t* base, uint32_t vertex, uint32_t pixel) {
  for (const uint32_t at : {vertex, pixel})
    if (L16(base, at + 0xE) || L16(base, at + 0x12) || L16(base, at + 0x16)) return at;
  return L16(base, pixel + 0x7A) || L16(base, pixel + 0x82) || L16(base, pixel + 0x86) ? pixel : 0;
}
// 'bytes' of the time scale constant (0: not wanted); returns the material's query when we do not know it.
inline uint32_t ReadTimeScale(PPCContext& ctx, uint8_t* base, uint32_t pixel, uint32_t proxy, uint32_t& bytes) {
  bytes = L16(base, pixel + 0x72);
  if (!bytes) return 0;
  const uint32_t material = Material(ctx, base, proxy);
  if (kHelper && !material) return 1;
  const uint32_t query = L32(base, L32(base, material) + 0x80);
  if (query != kUsesTimeScale) return query;
  if (!(L32(base, L32(base, material + 0x94) + 0x2FC) >> 7 & 1)) bytes = 0;
  return 0;
}

// ---- a link's ----
inline bool StreamsFine(const uint8_t* base, uint32_t vf) {
  const uint32_t count = L32(base, vf + 0xD4);
  if (count > 16 || L32(base, vf + 0x1C4) > 1) return false;
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t buffer = L32(base, vf + 0x14 + 12 * i), rhi = buffer ? L32(base, buffer + 0x14) : 0;
    if (!rhi || !L32(base, rhi + 8)) return false;
  }
  return true;
}
inline void PutStreams(uint8_t* base, uint32_t vf) {  // sub_828D6CC8
  const uint32_t count = L32(base, vf + 0xD4);
  for (uint32_t i = 0; i < count; ++i)
    PutStream(base, i, L32(base, L32(base, L32(base, vf + 0x14 + 12 * i) + 0x14) + 8), L32(base, vf + 0x18 + 12 * i));
}

inline void PutValueArray(const uint8_t* base, bool pixel, uint32_t array, uint32_t values) {
  const uint32_t entries = L32(base, array);
  const int32_t n = int32_t(L32(base, array + 4));
  for (int32_t i = 0; i < n; ++i) {
    const uint32_t e = entries + uint32_t(i) * 8;
    if (L16(base, e + 6)) PutConstant(base, pixel, e + 4, base + values + L32(base, e) * 16, 16);
  }
}
inline float FadeBias(const uint8_t* base, uint32_t texture) {  // as me3_native_material.cpp
  if (!(LF(base, kFadeOn) >= 0.0f)) return 0.0f;
  const float t = (LF(base, kFadeTime) - LF(base, texture + 0x2C)) * LF(base, texture + 0x30);
  const float done = t - 1.0f >= 0.0f ? 1.0f : t;
  return float(-std::fma(double(done), double(LF(base, texture + 0x28)), -double(LF(base, texture + 0x34))));
}
inline void Stamp(uint8_t* base, uint32_t texture) {
  if (g.live && !g_ahead.early) std::memcpy(base + texture + 0x1C, base + kTime, 8);
}
inline void PutTextures(uint8_t* base, uint32_t array, uint32_t list, bool cube) {
  const int32_t n = int32_t(L32(base, array + 4));
  if (n <= 0) return;
  const uint32_t entries = L32(base, array), from = L32(base, list);
  for (int32_t i = 0; i < n; ++i) {
    const uint32_t e = entries + uint32_t(i) * 8;
    const bool used = L16(base, e + 6) != 0;
    if (!used && !cube) continue;
    const uint32_t texture = L32(base, from + L32(base, e) * 4);
    Stamp(base, texture);
    if (used) PutTexture(base, L16(base, e + 4), L32(base, texture + 0x18), L32(base, texture + 0x14), cube ? 0.0f : FadeBias(base, texture));
  }
}

// The vertex factory's shared values.
inline void PutShared(const uint8_t* base, uint32_t shared, uint32_t factory, uint32_t vf) {
  if (shared == 0x8255EE98u) {  // the factory's own values
    static constexpr struct { uint32_t param, from, bytes; } kShared[7] = {{0x10, 0x260, 64}, {0x14, 0x2A0, 12}, {0x18, 0x2AC, 8}, {0x1C, 0x2B4, 12},
                                                                           {0x20, 0x2C0, 12}, {0x24, 0x2CC, 12}, {0x28, 0x2D8, 8}};
    for (const auto& v : kShared) PutConstant(base, false, factory + v.param, base + vf + v.from, v.bytes);
  }
  if (shared == 0x825D2560u) {
    const uint32_t from = L32(base, vf + 0x248) + 0xF0;
    static constexpr struct { uint32_t param, from; int kind; } kValues[] = {{0x10, 0, 0}, {0x14, 0xC, 0}, {0x18, 0x50, 1}, {0x1C, 0x30, 2}, {0x20, 0x38, 2},
                                                                             {0x24, 0x18, 0}, {0x28, 0x24, 0}, {0x2C, 0x54, 1}, {0x30, 0x40, 2}, {0x34, 0x48, 2}, {0x38, 0x58, 0}};
    for (const auto& v : kValues) {
      if (v.kind == 2) {
        PutConstant(base, false, factory + v.param, base + from + v.from, 8);
        continue;
      }
      uint8_t x[16] = {};  // three numbers and 0, or one and 0, 0, 1
      std::memcpy(x, base + from + v.from, v.kind ? 4 : 12);
      if (v.kind) SF(x + 12, 1.0f);
      PutConstant(base, false, factory + v.param, x, 16);
    }
    uint8_t flag[4];
    SF(flag, L32(base, from + 0x64) ? 1.0f : 0.0f);
    PutConstant(base, false, factory + 0x3C, flag, 4);
    PutConstant(base, false, factory + 0x40, base + from + 0x68, 4);
    PutConstant(base, false, factory + 0x44, base + from + 0x6C, 4);
  }
}
inline void PutVertexMaterial(const uint8_t* base, uint32_t params, uint32_t proxy) {  // sub_82923400
  PutConstant(base, false, params, View(base) + 0x2F0, 16);
  PutValueArray(base, false, params + 0x18, L32(base, proxy + 0x28));
  PutValueArray(base, false, params + 0x24, L32(base, proxy + 0x34));
}
inline void PutPixelMaterial(uint8_t* base, uint32_t m, uint32_t proxy, uint32_t time_scale) {  // sub_82921FC8
  const uint8_t* const view = View(base);
  PutConstant(base, true, m, view + 0x2F0, 16);
  PutValueArray(base, true, m + 0x18, L32(base, proxy + 0x10));
  PutValueArray(base, true, m + 0x24, L32(base, proxy + 0x1C));
  PutTextures(base, m + 0x30, proxy + 0x40, false);
  PutTextures(base, m + 0x3C, proxy + 0x4C, true);
  PutConstant(base, true, m + 0x50, view + 0x60, 64);
  PutConstant(base, true, m + 0x54, view + 0x2B0, 64);
  PutConstant(base, true, m + 0x58, view + 0x1A0, 64);
  if (time_scale) {
    uint8_t v[4];
    SF(v, 1.0f / LF(base, L32(view, 0) + 0x44));
    PutConstant(base, true, m + 0x70, v, 4);
  }
}

// ---- a mesh's ----
inline float DeterminantSign(const uint8_t* base, uint32_t m) {  // in the game's order of operations
  const auto f = [&](uint32_t o) { return LF(base, m + o); };
  const float x = std::fma(f(4), f(0x28), -(f(8) * f(0x24)));
  const float y = std::fma(f(0x14), f(0x28), -(f(0x18) * f(0x24)));
  const float z = std::fma(f(4), f(0x18), -(f(8) * f(0x14)));
  const float d = std::fma(z, f(0x20), std::fma(y, f(0), -(x * f(0x10))));
  return d >= 0.0f ? 1.0f : -1.0f;
}

// sub_829215A0 / sub_829212A0 without their virtual calls: the primitive's bounds, the mesh's direction.
inline void PutPrimitive(const uint8_t* base, bool pixel, uint32_t params, uint32_t primitive, uint32_t mesh) {
  uint8_t v[16];
  if (L16(base, params + 6)) {
    std::memcpy(v, base + primitive + 0x34, 12);
    std::memcpy(v + 12, base + primitive + 0x4C, 4);
    PutConstant(base, pixel, params + 4, v, 16);
  }
  if (!L16(base, params + 0xA)) return;
  const float x = LF(base, mesh + 0x50), y = LF(base, mesh + 0x54), z = LF(base, mesh + 0x58);
  const float square = std::fma(x, x, std::fma(z, z, y * y));
  if (square == 1.0f) {
    std::memcpy(v, base + mesh + 0x50, 12);
  } else if (square < LF(base, kFloats + 0x1E8)) {
    std::memset(v, 0, 12);
  } else {
    const float scale = float(1.0 / std::sqrt(double(square)));
    SF(v, scale * x);
    SF(v + 4, y * scale);
    SF(v + 8, z * scale);
  }
  PutConstant(base, pixel, params + 8, v, 12);
}

inline void PutFactoryMesh(const uint8_t* base, uint32_t set_mesh, uint32_t f, uint32_t mesh) {  // the vertex factory's SetMesh
  uint8_t world[64], v[4];
  WorldMatrix(base, mesh, world);
  if (set_mesh == 0x82A2FA60u) return PutConstant(base, false, f + 0x14, world, 64);
  PutConstant(base, false, f + 4, world, 64);
  if (L16(base, f + 0xA)) {
    SF(v, DeterminantSign(base, mesh + 0x30));
    PutConstant(base, false, f + 8, v, 4);
  }
  PutConstant(base, false, f + 0xC, base + mesh + 0x70, 64);
}
inline void PutPixelMesh(const uint8_t* base, uint32_t m, uint32_t primitive, uint32_t mesh, bool opacity) {  // sub_82922908
  if (primitive) PutPrimitive(base, true, m, primitive, mesh);
  PutConstant(base, true, m + 0x48, base + mesh + 0x30, 64);
  PutConstant(base, true, m + 0x4C, base + mesh + 0x70, 64);
  if (L16(base, m + 0x6E)) {
    uint8_t v[4];
    const bool mirrored = (L32(View(base), 0x444) != 0) != ((L32(base, mesh + 0xD0) >> 30 & 1) != 0);
    SF(v, mirrored ? -1.0f : 1.0f);
    PutConstant(base, true, m + 0x6C, v, 4);
  }
  if (opacity) PutConstant(base, true, m + 0x74, base + kFloats + 0x288, 4);
}

}  // namespace ME3_STATIC_NS
