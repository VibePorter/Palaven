// ME3 (2026-12-23): our own renderer for the static world, the part its passes share (me3_static_prepass.cpp, me3_static_base.cpp;
// work/me3_perf_map/static_renderer_design_1223.md). UE3's render thread only.
//   g.model   = the D3D device as the game's code would have left it at this point (host copy)
//   Put()     = a write into it; bytes that change are kept as patches for the next draw
//   Flush()   = the draws so far go to Renut's thread as ONE queue item (backend/draw_batch.h, LinkDraws), which applies the
//               patches to its own device copy, draws, and restores it; then the guest device gets the model's bytes, with the
//               marks of the constants, and it stands where the game's code would have left it
//   Resync()  = a new model, after the game's own code ran
//
// Compiled a second time for the helper thread (me3_static_helper.cpp, ME3_STATIC_HELPER): a namespace, and so a state, of its own.
// There nothing is written to the game's device, what a pass sets late and the view come from copies (Late, View), and every place a
// list touches is put at least once: the device it will be drawn on is not known.
#pragma once

#include <rex/hook.h>
#include <rex/ppc.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

#include "me3_static_ahead.h"
#include "me3_watch.h"
#include "renut_engine/gpu/backend/draw_batch.h"

extern std::atomic<uint64_t> g_me2_draws_total;  // renut d3d hooks/draw.cpp: every draw

#ifdef ME3_STATIC_HELPER
#define ME3_STATIC_NS me3_static_helper
#else
#define ME3_STATIC_NS me3_static
#endif

namespace ME3_STATIC_NS {

#ifdef ME3_STATIC_HELPER
inline constexpr bool kHelper = true;
using me3_static::g_ahead;
#else
inline constexpr bool kHelper = false;
#endif
using renut::gpu::LinkDraws;

constexpr uint32_t kDevicePtr = 0x83A5F1A8u;
constexpr uint32_t kFrom = 0x480, kTo = 0x3308;                 // the fetch constants .. the shader pointers
constexpr uint32_t kPrivateFrom = 0x2B00, kPrivateTo = 0x2F80;  // fences and flags no draw reads
constexpr uint32_t kVs = 0x780, kPs = 0x1780, kPsEnd = 0x2780;
constexpr uint32_t kModeControl = 0x2948, kDepthBias = 0x2A50, kFenceTag = 0x2B1C, kDeclaration = 0x2FB8, kIndices = 0x31F4,
                   kStreams = 0x320C, kStrides = 0x3250, kTextures = 0x3260, kPixelShader = 0x32F4, kVertexShader = 0x32F8;
constexpr uint32_t kInstances = 0x839B4A34u;     // instanced streams in use (> 1)
constexpr uint32_t kSamplersPtr = 0x83B1CD4Cu;   // sub_82B67BE0's object: +0 the table {state, texture, bias} by sampler
constexpr uint32_t kSamplers = 26;
constexpr uint32_t kFloats = 0x8220CEA0u;        // -1.0; +0x5C 1.0; +0x68 0.0
constexpr uint32_t kViewBytes = 0xFE0;
// What a pass sets only when it starts: its depth offset, reversed depth, the shadow mask in use and its texture.
constexpr uint32_t kLateAt[4] = {0x83AFB810u, 0x83AFCC6Cu, 0x83B18CE0u, 0x83B189F4u};
constexpr int kFine = -1;

inline uint32_t L32(const uint8_t* b, uint32_t a) {
  uint32_t v;
  std::memcpy(&v, b + a, 4);
  return __builtin_bswap32(v);
}
inline uint32_t L16(const uint8_t* b, uint32_t a) {
  uint16_t v;
  std::memcpy(&v, b + a, 2);
  return __builtin_bswap16(v);
}
inline float LF(const uint8_t* b, uint32_t a) { return std::bit_cast<float>(L32(b, a)); }
inline void S32(uint8_t* b, uint32_t a, uint32_t v) {
  v = __builtin_bswap32(v);
  std::memcpy(b + a, &v, 4);
}
inline void SF(uint8_t* to, float f) {
  const uint32_t v = __builtin_bswap32(std::bit_cast<uint32_t>(f));
  std::memcpy(to, &v, 4);
}

struct Counts {
  uint64_t items = 0, patches = 0, bytes = 0;
};

struct Work {
  alignas(64) uint8_t model[kTo];
  alignas(8) uint8_t sampler_table[kSamplers * 12];  // the game's table, as the model
  uint32_t device = 0, view = 0, fence = 0;
  uint32_t samplers = 0, sampler_bytes = 0;  // the table's address; 0: this pass sets no textures
  bool samplers_changed = false;
  bool live = false;               // stamps and patches are wanted
  LinkDraws* out = nullptr;
  Counts* counts = nullptr;
  uint32_t patches = 0;            // since the last draw
  uint64_t vs = 0, ps = 0, chunks[4] = {};  // touched since the last flush
};
inline Work g;
#ifdef ME3_STATIC_HELPER
// What the helper reads instead of the game's memory, and what it leaves for UE3's render thread to do.
struct HelperInput {
  const uint8_t* view = nullptr;   // a copy of g.view's kViewBytes
  const uint32_t* late = nullptr;  // kLateAt's values, a frame old
  std::vector<uint32_t>* stamps = nullptr;  // resources in use up to this frame's fence
  bool unknown = false;            // met a query it may not run
};
inline HelperInput g_in;
#endif
inline const uint8_t* View([[maybe_unused]] const uint8_t* base) {
#ifdef ME3_STATIC_HELPER
  return g_in.view;
#else
  return base + g.view;
#endif
}
inline uint32_t Late([[maybe_unused]] const uint8_t* base, int which) {
#ifdef ME3_STATIC_HELPER
  return g_in.late[which];
#else
  return L32(base, kLateAt[which]);
#endif
}
inline void InUse([[maybe_unused]] uint8_t* base, uint32_t resource) {  // up to this fence, as the game's setters note
#ifdef ME3_STATIC_HELPER
  if (g_in.stamps->empty() || g_in.stamps->back() != resource) g_in.stamps->push_back(resource);
#else
  if (!g_ahead.early) S32(base, resource + 8, g.fence);
#endif
}
// The helper and the checks (g_ahead.whole): what this list has put so far, by byte; the first time a place is put even if it holds the value.
struct Whole {
  uint8_t seen[kTo];
  uint32_t slots;
};
inline Whole g_whole;

inline void Touch(uint32_t at, uint32_t size) {
  const uint32_t last = at + size - 1;
  if (at >= kVs && last < kPsEnd) {
    for (uint32_t c = (at - kVs) >> 6; c <= (last - kVs) >> 6; ++c) (c < 64 ? g.vs : g.ps) |= 1ull << (63 - (c & 63));
    return;
  }
  for (uint32_t c = at >> 6; c <= last >> 6; ++c) g.chunks[c >> 6] |= 1ull << (c & 63);
}
inline void Put(uint32_t at, const void* from, uint32_t size) {
  bool fresh = false;
  if ((kHelper || g_ahead.whole) && g.live && std::memchr(g_whole.seen + at, 0, size)) {
    fresh = true;
    std::memset(g_whole.seen + at, 1, size);
  }
  if (!fresh && std::memcmp(g.model + at, from, size) == 0) return;
  std::memcpy(g.model + at, from, size);
  if (!g.live) return;
  Touch(at, size);
  g.out->patches.push_back({at, size});
  const auto* b = static_cast<const uint8_t*>(from);
  g.out->bytes.insert(g.out->bytes.end(), b, b + size);
  ++g.patches;
}
inline void Put32(uint32_t at, uint32_t v) {
  v = __builtin_bswap32(v);
  Put(at, &v, 4);
}
// A resource pointer: the one it replaces is in use up to this fence, as the game's setters note.
inline void PutResource(uint8_t* base, uint32_t at, uint32_t v) {
  const uint32_t old = L32(g.model, at);
  if (kHelper ? v != 0 : old && g.live) InUse(base, kHelper ? v : old);
  Put32(at, v);
}

inline void Resync(const uint8_t* base) {
  std::memcpy(g.model + kFrom, base + g.device + kFrom, kTo - kFrom);
  if (g.samplers) std::memcpy(g.sampler_table, base + g.samplers, g.sampler_bytes);
  g.samplers_changed = false;
  g.vs = g.ps = 0;
  std::memset(g.chunks, 0, sizeof g.chunks);
}

// The game's draws leave no index buffer behind.
inline void DropIndices(uint8_t* base) {
  if (const uint32_t indices = L32(base, g.device + kIndices)) {
    S32(base, indices + 8, g.fence);
    S32(base, g.device + kIndices, 0);
    RexWatchN(g.device + kIndices, 4);
  }
}
// Before a pass's first Put.
inline void Begin(uint8_t* base) {
  g.live = true;
  g.patches = 0;
  if (!g.out) g.out = renut::gpu::TakeLinkDraws();
  if (kHelper || g_ahead.whole) std::memset(&g_whole, 0, sizeof g_whole);
  if (kHelper || g_ahead.early) return;
  DropIndices(base);
}

#ifndef ME3_STATIC_HELPER
// The draws and the bytes so far. 'last': the end of the list.
inline void Flush(uint8_t* base, bool last = false) {
  if (g_ahead.early) return;
  if (g_ahead.check) {
    if (last) AheadCompare(*g.out);
    else if (!g.out->draws.empty()) g_ahead.flushed = true;
  }
  if (g_ahead.compare) g_ahead.compare(*g.out, last);
  if (!g.out->draws.empty()) {
    const size_t n = g.out->draws.size();
    ++g.counts->items;
    g.counts->patches += g.out->patches.size();
    g.counts->bytes += g.out->bytes.size();
    g_me2_draws_total.fetch_add(n, std::memory_order_relaxed);
    renut::gpu::QueueLinkDraws(g.device, g.out);
    g.out = renut::gpu::TakeLinkDraws();
  } else {
    g.out->Clear();
  }
  g.patches = 0;
  if (last && AheadLeaveState()) return;
  for (uint32_t w = 0; w < 4; ++w)
    for (uint64_t bits = g.chunks[w]; bits; bits &= bits - 1) {
      const uint32_t at = (w * 64 + uint32_t(std::countr_zero(bits))) << 6, size = std::min(64u, kTo - at);
      std::memcpy(base + g.device + at, g.model + at, size);
      RexWatchN(g.device + at, size);
    }
  for (uint32_t stage = 0; stage < 2; ++stage) {
    const uint64_t marks = stage ? g.ps : g.vs;
    if (!marks) continue;
    for (uint64_t bits = marks; bits; bits &= bits - 1) {
      const uint32_t at = (stage ? kPs : kVs) + (63 - uint32_t(std::countr_zero(bits))) * 64;
      std::memcpy(base + g.device + at, g.model + at, 64);
    }
    uint64_t pending;
    std::memcpy(&pending, base + g.device + 8 * stage, 8);
    pending |= __builtin_bswap64(marks);
    std::memcpy(base + g.device + 8 * stage, &pending, 8);
  }
  renut::gpu::KeepChainConstants(g.device, g.vs, g.ps);
  g.vs = g.ps = 0;
  std::memset(g.chunks, 0, sizeof g.chunks);
  if (g.samplers_changed) std::memcpy(base + g.samplers, g.sampler_table, g.sampler_bytes);
  g.samplers_changed = false;
}
#endif

// ---- constants ----
// RHISet{Vertex,Pixel}ShaderParameter with a parameter {u16 first byte, u16 bytes}, at most 'have' bytes of 'from'. An upload that
// ends inside a register goes through the end of the game's 64-byte block 0x83AFB848: what follows the block pads the register.
inline void PutConstant(const uint8_t* base, bool pixel, uint32_t param, const uint8_t* from, uint32_t have) {
  const uint32_t n = std::min(L16(base, param + 2), have);
  if (!n) return;
  const uint32_t at = (pixel ? kPs : kVs) + (L16(base, param) & ~15u);
  if (!(n & 15)) return Put(at, from, n);
  uint8_t padded[80];
  const uint32_t size = (n + 15) & ~15u;
  std::memcpy(padded, from, n);
  std::memcpy(padded + n, base + 0x83AFB888u, size - n);
  Put(at, padded, size);
}
// Whether PutConstant can take it: a register's start or any byte, whole floats, inside the file.
inline bool ConstantFits(const uint8_t* base, uint32_t param, uint32_t have) {
  const uint32_t at = L16(base, param), n = std::min(L16(base, param + 2), have);
  return !n || ((n & 15 ? !(n & 3) && n <= 64 : true) && (at & ~15u) + ((n + 15) & ~15u) <= 4096);
}

// A shader's own constants, a list at T = shader + 'table' ([T+0x14]: its header, +0x10 bytes, +0x14 the list):
//   float blocks {u16 register, u16 dwords, u32 offset}   from 'physical', loaded at the draw (me2_constant_blocks.cpp)
//   others       {u16 byte offset from +0x480, u16 dwords, data}
//   masked ones  {u16 offset, u16 count, {and, or}..}     left to the game
struct Literals {
  uint32_t blocks = 0, values = 0, end = 0, physical = 0;
};
inline uint32_t GpuToGuest(uint32_t a) { return 0xC0000000u + (a & 0x1FFFFFFFu) + (a >= 0xE0000000u ? 0x1000u : 0u); }
inline bool FindLiterals(const uint8_t* base, uint32_t table, uint32_t physical, Literals& out) {
  out = {};
  const uint32_t rel = L32(base, table + 0x14);
  if (!rel) return true;
  uint32_t p = table + rel + 0x14;
  out.end = p + L32(base, table + rel + 0x10);
  out.blocks = p;
  out.physical = physical;
  while (p < out.end) {
    const uint32_t reg = L16(base, p), count = L16(base, p + 2);
    p += 4;
    if (!count) break;
    if (!physical || reg + (count + 3) / 4 > 512) return false;
    p += 4;
  }
  out.values = p;
  while (p < out.end) {
    const uint32_t at = L16(base, p), count = L16(base, p + 2);
    p += 4;
    if (!count) break;
    if (0x480 + at + 4 * count > kPrivateFrom) return false;
    p += 4 * count;
  }
  while (p < out.end) {
    if (L16(base, p + 2)) return false;
    p += 4;
  }
  return true;
}
inline void PutValues(const uint8_t* base, const Literals& l) {
  for (uint32_t p = l.values; p < l.end;) {
    const uint32_t at = L16(base, p), count = L16(base, p + 2);
    p += 4;
    if (!count) break;
    Put(0x480 + at, base + p, 4 * count);
    p += 4 * count;
  }
}
inline void PutBlocks(const uint8_t* base, const Literals& l) {
  for (uint32_t p = l.blocks; p < l.end; p += 8) {
    const uint32_t count = L16(base, p + 2);
    if (!count) break;
    Put(kVs + 16 * L16(base, p), base + GpuToGuest(l.physical + L32(base, p + 4)), 4 * count);
  }
}

// ---- streams, shaders ----
inline void PutStream(uint8_t* base, uint32_t stream, uint32_t vb, uint32_t stride) {
  const uint32_t address = L32(base, vb + 0x18);
  const uint32_t fetch[2] = {__builtin_bswap32((((address >> 20) + 0x200) & 0x1000u) + (address & 0x1FFFFFFFu)),
                             __builtin_bswap32(L32(base, vb + 0x1C))};
  const uint8_t words = uint8_t(stride >> 2);
  Put(0x6F0 + 8 * (17 - stream), fetch, 8);
  PutResource(base, kStreams + 4 * stream, vb);
  Put(kStrides + stream, &words, 1);
}

struct Shaders {
  uint32_t vs = 0, ps = 0;
  Literals vs_literals, ps_literals;
};
// The bound state's (sub_82B64088). 0: fine, 1: no vertex shader, 2: literals left to the game.
inline int ReadShaders(const uint8_t* base, uint32_t bound, Shaders& s) {
  const uint32_t vertex = L32(base, bound + 4), vs = vertex ? L32(base, vertex) : 0, pixel = L32(base, bound + 0xC);
  s.vs = vs ? L32(base, vs + 8) : 0;
  s.ps = pixel ? L32(base, pixel + 8) : 0;
  if (!s.vs) return 1;
  if (!FindLiterals(base, s.vs + 0x368, L32(base, s.vs + 32), s.vs_literals) ||
      (s.ps && !FindLiterals(base, s.ps + 40, L32(base, s.ps + 24), s.ps_literals)))
    return 2;
  return 0;
}
inline void PutShaders(uint8_t* base, const Shaders& s) {
  Put32(kDeclaration, 0);
  PutResource(base, kVertexShader, s.vs);
  PutValues(base, s.vs_literals);
  PutResource(base, kPixelShader, s.ps);
  if (s.ps) PutValues(base, s.ps_literals);
}
inline void PutShaderBlocks(const uint8_t* base, const Shaders& s) {
  PutBlocks(base, s.ps_literals);
  PutBlocks(base, s.vs_literals);
}

// ---- textures: sub_82B64170 and the D3D calls in it (sub_82E899C0, 82E864B8, 82E86310, 82E86878) ----
constexpr uint32_t Bits(uint32_t first, uint32_t last) { return (0xFFFFFFFFu >> first) & (0xFFFFFFFFu << (31 - last)); }  // PPC numbering
inline uint32_t Insert(uint32_t into, uint32_t from, uint32_t rotate, uint32_t first, uint32_t last) {  // rlwimi, first <= last
  const uint32_t m = Bits(first, last);
  return (into & ~m) | (std::rotl(from, int(rotate)) & m);
}
inline void SetFilter(const uint8_t* base, uint32_t slot, uint32_t (&f)[6], uint32_t value, bool mag) {
  const uint32_t half = value >> 2, table = L32(base, 0x823DA2D0u + 4 * g.model[0x2A70 + slot]);
  const uint32_t other = (mag ? f[4] >> 11 : f[4] >> 10) & 1;
  f[4] = mag ? Insert(f[4], half, 10, 21, 21) : Insert(f[4], half, 11, 20, 20);
  const uint32_t v = ((table & ~((other | half) - 1)) << (mag ? 6 : 4)) | half | value;
  f[3] = mag ? Insert(f[3], v, 19, 11, 12) : Insert(f[3], v, 21, 9, 10);
  f[3] = Insert(f[3], v, mag ? 19 : 21, 4, 6);
  const uint32_t limit = g.model[0x2A8A + slot], low = (limit >> 2) - 1;
  uint32_t x = f[3];
  x = Insert(x, f[3], 31, 13, 31);
  x = Insert(x, f[3], 31, 1, 11);
  const uint32_t sum = ((std::rotl(x, 13) & 0xFFFu) & low) + (limit & ~low);
  f[4] = (f[4] & ~3u) | (sum & 3u);
}
inline void PutTexture(uint8_t* base, uint32_t slot, uint32_t state, uint32_t data, float bias) {
  uint8_t* const entry = g.sampler_table + 12 * slot;
  const uint32_t at = kFrom + 24 * slot;
  bool new_data = L32(entry, 4) != data, new_state = L32(entry, 0) != state,
       new_bias = !(std::fabs(LF(entry, 8) - bias) < LF(base, kFloats + 0x1E8));
  if ((kHelper || g_ahead.whole) && g.live && !(g_whole.slots >> slot & 1)) {
    g_whole.slots |= 1u << slot;
    new_data = new_state = new_bias = true;
  }
  if (!new_data && !new_state && !new_bias) return;
  g.samplers_changed = true;
  uint32_t f[6];
  for (uint32_t i = 0; i < 6; ++i) f[i] = L32(g.model, at + 4 * i);
  if (new_data) {
    const uint32_t texture = L32(base, data + 8);
    if (texture) {
      uint32_t t[6];
      for (uint32_t i = 0; i < 6; ++i) t[i] = L32(base, texture + 0x1C + 4 * i);
      const uint32_t max_level = g.model[0x3046 + slot], min_level = g.model[0x302C + slot];
      f[0] = (t[0] & ~Bits(10, 21)) | (f[0] & Bits(10, 21));
      f[1] = ((((((t[1] >> 20) + 0x200) & 0x1000u) + (t[1] & 0x1FFFFFFFu))) & ~0x800u) | (f[1] & 0x800u);
      f[2] = t[2];
      f[3] = (t[3] & ~Bits(1, 12)) | (f[3] & Bits(1, 12));
      f[4] = (t[4] & Bits(22, 29)) | (f[4] & ~Bits(22, 29));
      f[4] = Insert(f[4], std::max(t[4] >> 2 & 15, min_level), 2, 26, 29);
      f[4] = Insert(f[4], std::min(t[4] >> 6 & 15, max_level), 6, 22, 25);
      f[5] = ((((t[5] >> 20) + 0x200) & 0x1000u) + (t[5] & 0x1FFFFE00u)) & ~0x1FFu | (f[5] & 0x1FFu);
    } else {
      f[0] &= ~3u;
    }
    PutResource(base, kTextures + 4 * slot, texture);
    S32(entry, 4, data);
  }
  if (new_state) {
    SetFilter(base, slot, f, L32(base, state + 4), true);
    SetFilter(base, slot, f, L32(base, state + 8), false);
    f[0] = Insert(f[0], L32(base, state + 0x10), 10, 19, 21);
    f[0] = Insert(f[0], L32(base, state + 0x14), 13, 16, 18);
    f[0] = Insert(f[0], L32(base, state + 0x18), 16, 13, 15);
    f[5] |= 0x18;
    S32(entry, 0, state);
  }
  if (new_bias) {
    f[4] = Insert(f[4], uint32_t(int64_t(double(bias * LF(base, kFloats + 0x24)))), 12, 10, 19);
    SF(entry + 8, bias);
  }
  if (new_state || new_bias) {
    const bool whole = std::fabs(float(double(int64_t(double(bias)))) - bias) < LF(base, kFloats + 0x1E8);
    f[3] = Insert(f[3], whole ? L32(base, state + 0xC) : 1u, 23, 7, 8);
  }
  for (uint32_t& v : f) v = __builtin_bswap32(v);
  Put(at, f, 24);
}

// ---- a mesh ----
struct Args {
  uint32_t index_buffer, primitive, start, count;
};
struct Primitive {
  uint32_t type, per, more;  // the D3D type, its indices = n * per + more
};
constexpr Primitive kPrimitives[4] = {{4, 3, 0}, {6, 1, 2}, {2, 2, 0}, {0, 0, 0}};
inline uint32_t IndexBuffer(const uint8_t* base, uint32_t mesh) {  // the D3D buffer; 0: none
  const uint32_t buffer = L32(base, mesh), rhi = buffer ? L32(base, buffer + 0x14) : 0;
  return rhi ? L32(base, rhi + 8) : 0;
}
inline bool Drawable(const uint8_t* base, uint32_t mesh) {
  return (L32(base, mesh + 0xD0) >> 25 & 7) <= 2 && IndexBuffer(base, mesh) && L32(base, mesh + 0xB4);
}
inline Args DrawArgs(const uint8_t* base, uint32_t mesh) {
  const Primitive& p = kPrimitives[L32(base, mesh + 0xD0) >> 25 & 3];
  return {IndexBuffer(base, mesh), p.type, L32(base, mesh + 0xB0), L32(base, mesh + 0xB4) * p.per + p.more};
}
inline void QueueArgs(uint8_t* base, const Args& a) {
  g.out->draws.push_back({a.index_buffer, a.primitive, a.start, a.count, g.patches});
  g.patches = 0;
  InUse(base, a.index_buffer);
}
inline void WorldMatrix(const uint8_t* base, uint32_t mesh, uint8_t (&world)[64]) {  // the camera's offset added
  std::memcpy(world, base + mesh + 0x30, 64);
  for (uint32_t i = 0; i < 12; i += 4) SF(world + 48 + i, LF(View(base), 0x220 + i) + LF(base, mesh + 0x60 + i));
}
// sub_829C5A40 (pass 0) and sub_82B6CB50. 'mask' = policy+0xC, 'policy_bias' = policy+0x10.
inline void PutRaster(const uint8_t* base, uint32_t mask, float policy_bias, uint32_t mesh) {
  const uint32_t flags = L32(base, mesh + 0xD0);
  const uint32_t fill = (flags & 0x10000000u) || (mask & 0x40000000u) ? 0x25u : 0u;
  uint32_t cull = 0;
  if (!(mask & 0x80000000u) || (mask & 0x20000000u))
    cull = (L32(View(base), 0x444) != 0) != ((flags >> 30 & 1) != 0) ? 6u : 2u;
  float bias = LF(base, mesh + 0xC4) + policy_bias, slope = LF(base, mesh + 0xC8);
  bias += std::bit_cast<float>(Late(base, 0));
  if (Late(base, 1)) bias = -bias, slope = -slope;  // reversed depth
  slope *= 16.0f;
  const bool any = !(bias == 0.0f) || !(slope == 0.0f);
  Put32(kModeControl, (L32(g.model, kModeControl) & ~0x1FFFu) | fill << 3 | cull | (any ? 0x1800u : 0u));
  uint8_t words[16];
  SF(words, slope);
  SF(words + 4, bias);
  std::memcpy(words + 8, words, 8);
  Put(kDepthBias, words, 16);
}

// The bytes a draw may read, ours against the device's. -1: the same.
inline int FirstDifference(const uint8_t* real, uint32_t from = kFrom) {
  for (uint32_t at = from; at < kTo; at += 4) {
    if (at >= kPrivateFrom && at < kPrivateTo) at = kPrivateTo;
    if (std::memcmp(real + at, g.model + at, 4) != 0) return int(at);
  }
  return -1;
}
inline bool SameDevice(const uint8_t* real) {
  return !std::memcmp(real + kFrom, g.model + kFrom, kPrivateFrom - kFrom) &&
         !std::memcmp(real + kPrivateTo, g.model + kPrivateTo, kTo - kPrivateTo);
}

}  // namespace ME3_STATIC_NS
