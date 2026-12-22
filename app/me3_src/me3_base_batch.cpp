// ME3 (2026-12-22): the main colour pass's static meshes with vertex light maps drawn in groups (me3_base_batch; design and
// numbers: work/me3_perf_map/base_batch_1222.md). The depth prepass's twin: me3_prepass_batch.cpp.
//
// UE3's list sub_829D5448 (r3 list, r4 view, r5 visibility bitmap; links of 0x60 bytes, elements of 0x90) sets up every link
// once (sub_829DEFF8) and runs, per visible mesh, sub_829DF3E8 and the policy's DrawMesh. All that part sends is known (the
// shaders' parameter words are {first byte, bytes} pairs of 16 bits, each into the 256 constant registers):
//   vertex shader S = [policy+0x14]
//     factory F = [S+0x5C], SetMesh sub_82B004A8 / sub_8255F9D0: F+4 the world matrix (mesh+0x30, view+0x220 added), F+8 the sign of its
//       determinant, F+0xC mesh+0x70; sub_82A2FA60: F+0x14 the world matrix
//     sub_829215A0 (S+0x64): +4 the primitive's bounds, +8 the mesh's direction (+0xC, +0x10, +0x14: virtual calls)
//     sub_829BBA50 (S+0x58): +0 the light map's scales (the element's first bytes)
//   pixel shader P = [policy+0x18], sub_82922908 (P+0x58): sub_829212A0 (as sub_829215A0), +0x48 mesh+0x30, +0x4C mesh+0x70,
//     +0x6C the side's sign, +0x74 a constant of the link here, +0x78..+0x84 virtual calls, +0x88 the LOD fade
//     sub_829DFB78: P+0xF4, +0xF8 the primitive's light (+0x84, +0x94); sub_829DFC48: P+0xFC a flag of the primitive
// The twin list sub_829D4ED8 (me3_base_batch_textures; light maps in textures; setup sub_829DE248, per mesh sub_829DE640):
//   no stream; sub_8255BB28 with S+0x58 and P+0x58 (no P when policy+0xC has 0x10000000): S +0 four floats of the element
//   (+0x5C, +0x60, +0x68, +0x64), P +0 the textures [element+0x40], [+0x44] (a group has the same two), P +4 the scales;
//   sub_82922908 at P+0x60; the primitive's light at P+0xFC, +0x100 (sub_829E54D8); the flag at P+0x104 (sub_829DFCE0).
// The third list sub_829D5278 (me3_base_batch_textures2; setup sub_829DEA28, per mesh sub_829DEE20) is the second with
//   sub_829BBFC0 for sub_8255BB28: the same, and before it P +8 as many vectors as P +4 from the element's +0x20 (from address 0
//   without [element+0x4C]: such a mesh stays with the game); sub_82922908 at P+0x64; the light at P+0x100, +0x104 (sub_829E5768);
//   the flag at P+0x108 (sub_829E00F8). 518 draws a frame in the Earth prologue (draw_census_1222.md).
//   the light map's stream: number [factory object policy+4, +0xD4], buffer [element+0x58]
//   the rasterizer (sub_829C5A40) and the draw (sub_829C5C10)
// The first mesh of a group runs the game's code; the others go with its queued draw as device bytes (draw_batch.h) computed
// here. The same bytes are computed for the first mesh too and must be what the game's code left in the device, and every
// constant upload it made must be a known one: otherwise the whole group runs the game's code. A link whose shaders take one
// of the virtual calls or the fade is left to the game. The order inside a link changes: opaque draws tested against the
// prepass depth.
#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/ppc.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include <fmt/format.h>

#include "renut_engine/gpu/backend/draw_batch.h"

extern std::atomic<uint64_t> g_me2_draws_total;  // renut d3d hooks/draw.cpp: every draw
extern std::atomic<uint64_t> g_sa2_game_frames;
namespace banjo::renut_gpu {
bool Me3AbTargetOn(int target);
}

REX_EXTERN(sub_829DEFF8);
REX_EXTERN(sub_829DF3E8);
REX_EXTERN(sub_829DE248);
REX_EXTERN(sub_829DE640);
REX_EXTERN(sub_829DEA28);
REX_EXTERN(sub_829DEE20);
REX_EXTERN(sub_829C5C10);

REXCVAR_DEFINE_BOOL(me3_base_batch, false, "ME3/Renderer",
                    "Main colour pass: the static meshes (vertex light maps) of a draw list link that differ only in their own "
                    "constants, light map stream and index range go to the renderer with the link's first one, without the "
                    "game's per-mesh code. false: the game's own list ('[base-batch]' lines every 10 s). A/B 219")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_base_batch_textures, false, "ME3/Renderer",
                    "me3_base_batch for the static meshes with light maps in textures (their own list): the meshes of a link with "
                    "the same light map textures. A/B 220")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_base_batch_textures2, false, "ME3/Renderer",
                    "me3_base_batch_textures for the third static mesh list (sub_829D5278: light map textures with a second set of "
                    "scales). A/B 235")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_base_batch_check, false, "ME3/Diagnostics",
                    "me3_base_batch, me3_base_batch_textures, me3_base_batch_textures2: draw everything with the game's code and compare the whole device of each draw with what "
                    "its group would have sent")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace {

using renut::gpu::BatchDraw;
using renut::gpu::BatchFollower;
using renut::gpu::BatchFollowers;
using renut::gpu::BatchPatch;

constexpr uint32_t kDevicePtr = 0x83A5F1A8u;
constexpr uint32_t kDeviceVs = 0x780, kDevicePs = 0x1780, kDeviceIndexBuffer = 0x31F4, kDeviceFenceTag = 0x2B1C;
constexpr uint32_t kImageFrom = 0x480, kImageTo = 0x3308;        // the fetch constants .. the last pointer
constexpr uint32_t kPrivateFrom = 0x2B00, kPrivateTo = 0x2F80;   // fences and flags no draw reads
constexpr uint32_t kSetMeshWorld = 0x82B004A8u, kSetMeshLocal = 0x8255F9D0u, kSetMeshJump = 0x825D2AD0u /* a branch to 8255F9D0 */, kSetMeshA = 0x82A2FA60u, kDrawMesh = 0x829C5C10u;
constexpr uint32_t kFlagUserData = 0x80000000u, kFlagScissor = 0x00020000u;  // mesh+0xD0

inline uint32_t L32(const uint8_t* b, uint32_t a) {
  uint32_t v;
  std::memcpy(&v, b + a, 4);
  return __builtin_bswap32(v);
}
inline uint32_t L16(const uint8_t* b, uint32_t a) { return uint32_t(b[a]) << 8 | b[a + 1]; }
inline float LF(const uint8_t* b, uint32_t a) {
  const uint32_t v = L32(b, a);
  float f;
  std::memcpy(&f, &v, 4);
  return f;
}
inline void S32(uint8_t* b, uint32_t a, uint32_t v) {
  v = __builtin_bswap32(v);
  std::memcpy(b + a, &v, 4);
}
inline void Put32(uint8_t* to, uint32_t v) {
  v = __builtin_bswap32(v);
  std::memcpy(to, &v, 4);
}
inline void PutF(uint8_t* to, float f) {
  uint32_t v;
  std::memcpy(&v, &f, 4);
  Put32(to, v);
}

enum Refused { kUpload, kBytes, kDrawArgs, kNoDraw, kRefusals };
constexpr const char* kRefusedName[kRefusals] = {"unknown constant upload", "other bytes than computed", "draw arguments",
                                                 "no plain draw"};
enum Unknown { kFactory, kDrawPolicy, kTwoPass, kVirtual, kFade, kUnknowns };
constexpr const char* kUnknownName[kUnknowns] = {"vertex factory", "draw policy", "two passes", "virtual parameters", "LOD fade"};

struct Stats {  // UE3's render thread only
  uint64_t frame0 = 0, meshes = 0, leaders = 0, followers = 0, alone = 0, checked = 0, wrong = 0;
  uint64_t refused[kRefusals] = {}, unknown[kUnknowns] = {};  // groups; meshes in links left to the game
  // The check only: the light lists of the drawn meshes' primitives, as sub_82A0D038's loop 82A0DEB4 walks them.
  uint64_t owners = 0, nodes = 0, dead = 0, dead_marked = 0, by_view = 0, longest = 0;
  std::chrono::steady_clock::time_point since{};
  std::chrono::steady_clock::duration list_time{}, setup_time{}, mesh_time{};  // the lists; of it link setups; the game's per-mesh code
} g_lists[3];
constexpr const char* kListName[3] = {"vertex light maps,", "texture light maps,", "texture light maps 2,"};
Stats* g_stats = g_lists;  // the list being drawn

struct Mesh {
  uint32_t mesh, element;
};
struct Link {
  uint32_t policy = 0, view = 0;
  uint32_t vs = 0, ps = 0, factory = 0, set_mesh = 0, vf = 0;
  bool sh = false;
  bool textures = false;          // a list with light map textures
  bool second = false;            // ... the third list: a second set of scales
  uint32_t light = 0;             // its pixel shader's light map parameters, 0: none
  uint32_t mesh_ps = 0;           // sub_82922908's parameters
  uint32_t sh_ps = 0, flag = 0;   // sub_829DFB78's / sub_829E54D8's, sub_829DFC48's / sub_829DFCE0's
};
// A mesh's own device bytes. 'patches' is written while 'layout' is set (the first mesh), else only the bytes.
struct Sink {
  std::vector<BatchPatch>* layout;
  std::vector<uint8_t>* bytes;
  void Put(uint32_t at, const uint8_t* from, uint32_t n) {
    if (layout) layout->push_back({at, n});
    bytes->insert(bytes->end(), from, from + n);
  }
};

struct Batch {
  const uint8_t* base = nullptr;
  Link link;
  const Mesh* meshes = nullptr;  // the group; [0] runs the game's code
  size_t count = 0;
  size_t now = 0;  // the mesh now in the game's code
  bool drawn = false, taken = false, bad_upload = false;
  std::vector<BatchPatch> patches;
  std::vector<uint8_t> bytes, first;  // first: the check's image of the first mesh's device
  uint32_t first_primitive = 0;
};
thread_local Batch* t_batch = nullptr;

// A constant parameter {first byte, bytes} at 'param': at most 'have' bytes.
inline void Constant(Sink& s, const uint8_t* base, uint32_t device, uint32_t param, const uint8_t* from, uint32_t have) {
  const uint32_t n = std::min(L16(base, param + 2), have);
  if (n) s.Put(device + (L16(base, param) & ~15u), from, n);
}

// sub_829215A0 / sub_829212A0 without their virtual calls.
void Primitive(Sink& s, const uint8_t* base, uint32_t device, uint32_t params, uint32_t primitive, uint32_t mesh) {
  uint8_t v[16];
  std::memcpy(v, base + primitive + 0x34, 12);
  std::memcpy(v + 12, base + primitive + 0x4C, 4);
  Constant(s, base, device, params + 4, v, 16);
  if (!L16(base, params + 0xA)) return;
  const float x = LF(base, mesh + 0x50), y = LF(base, mesh + 0x54), z = LF(base, mesh + 0x58);
  const float square = std::fma(x, x, std::fma(z, z, y * y));
  if (square == 1.0f) {
    std::memcpy(v, base + mesh + 0x50, 12);
  } else if (square < LF(base, 0x8220CEA0u + 0x1E8)) {
    std::memset(v, 0, 12);
  } else {
    const float scale = float(1.0 / std::sqrt(double(square)));
    PutF(v, scale * x);
    PutF(v + 4, y * scale);
    PutF(v + 8, z * scale);
  }
  Constant(s, base, device, params + 8, v, 12);
}

// The sign sub_82B004A8 sends (the determinant of mesh+0x30's 3x3, in its order of operations).
float DeterminantSign(const uint8_t* base, uint32_t m) {
  const auto f = [&](uint32_t o) { return LF(base, m + o); };
  const float a = std::fma(f(4), f(0x28), -(f(8) * f(0x24)));
  const float b = std::fma(f(0x14), f(0x28), -(f(0x18) * f(0x24)));
  const float c = std::fma(f(4), f(0x18), -(f(8) * f(0x14)));
  const float d = std::fma(c, f(0x20), std::fma(b, f(0), -(a * f(0x10))));
  return d >= 0.0f ? 1.0f : -1.0f;
}

inline uint32_t LightMapBuffer(const uint8_t* base, uint32_t element) {  // the D3D vertex buffer, 0: none
  const uint32_t buffer = L32(base, element + 0x58), rhi = buffer ? L32(base, buffer + 0x14) : 0;
  return rhi ? L32(base, rhi + 8) : 0;
}
inline uint32_t LightMapVectors(const uint8_t* base, uint32_t element) {
  return L32(base, element + 0x4C) ? L32(base, element + 0x48) : 2;
}
inline uint32_t RhiIndexBuffer(const uint8_t* base, uint32_t mesh) {
  const uint32_t buffer = L32(base, mesh);
  return buffer ? L32(base, buffer + 0x14) : 0;
}
inline uint32_t IndexCount(uint32_t primitive, uint32_t n) {  // as sub_82B65490 counts; 0: a type not grouped
  if (!n) return 0;
  return primitive == 4 ? n * 3 : primitive == 6 ? n + 2 : 0;
}

// Everything the per-mesh code leaves in the device for this mesh that another mesh of the group may have differently.
void MeshBytes(Sink& s, const uint8_t* base, const Link& l, const Mesh& m) {
  const uint32_t mesh = m.mesh, primitive = L32(base, mesh + 0xE8);
  uint8_t world[64];
  std::memcpy(world, base + mesh + 0x30, 64);
  for (uint32_t i = 0; i < 3; ++i) PutF(world + 48 + 4 * i, LF(base, l.view + 0x220 + 4 * i) + LF(base, mesh + 0x60 + 4 * i));
  if (l.set_mesh != kSetMeshA) {
    Constant(s, base, kDeviceVs, l.factory + 4, world, 64);
    if (L16(base, l.factory + 0xA)) {
      uint8_t sign[4];
      PutF(sign, DeterminantSign(base, mesh + 0x30));
      Constant(s, base, kDeviceVs, l.factory + 8, sign, 4);
    }
    Constant(s, base, kDeviceVs, l.factory + 0xC, base + mesh + 0x70, 64);
  } else {
    Constant(s, base, kDeviceVs, l.factory + 0x14, world, 64);
  }
  if (primitive) Primitive(s, base, kDeviceVs, l.vs + 0x64, primitive, mesh);
  if (l.textures) {
    uint8_t place[16];
    std::memcpy(place, base + m.element + 0x5C, 8);
    std::memcpy(place + 8, base + m.element + 0x68, 4);
    std::memcpy(place + 12, base + m.element + 0x64, 4);
    Constant(s, base, kDeviceVs, l.vs + 0x58, place, 16);
    if (l.light) Constant(s, base, kDevicePs, l.light + 4, base + m.element, LightMapVectors(base, m.element) * 16);
    if (l.light && l.second) Constant(s, base, kDevicePs, l.light + 8, base + m.element + 0x20, LightMapVectors(base, m.element) * 16);
  } else {
    Constant(s, base, kDeviceVs, l.vs + 0x58, base + m.element, LightMapVectors(base, m.element) * 16);
  }
  if (primitive) Primitive(s, base, kDevicePs, l.mesh_ps, primitive, mesh);
  Constant(s, base, kDevicePs, l.mesh_ps + 0x48, base + mesh + 0x30, 64);
  Constant(s, base, kDevicePs, l.mesh_ps + 0x4C, base + mesh + 0x70, 64);
  if (l.sh && primitive) {
    Constant(s, base, kDevicePs, l.sh_ps, base + primitive + 0x84, 16);
    Constant(s, base, kDevicePs, l.sh_ps + 4, base + primitive + 0x94, 16);
  }
  if (l.textures) return;
  // SetStreamSource (sub_82E86EB8) of the light map's buffer at offset 0.
  const uint32_t stream = L32(base, l.vf + 0xD4), buffer = LightMapBuffer(base, m.element);
  const uint32_t address = L32(base, buffer + 0x18);
  uint8_t fetch[8], pointer[4];
  Put32(fetch, (((address >> 20) + 0x200) & 0x1000) + (address & 0x1FFFFFFF));
  Put32(fetch + 4, L32(base, buffer + 0x1C));
  Put32(pointer, buffer);
  s.Put(0x6F0 + 8 * (17 - stream), fetch, 8);
  s.Put(0x320C + 4 * stream, pointer, 4);
}

// Whether every constant upload is one MeshBytes makes, or the same for the whole group.
bool KnownUpload(const Batch& b, bool pixel, uint32_t reg) {
  const uint32_t at = (pixel ? kDevicePs : kDeviceVs) + 16 * reg;
  for (const BatchPatch& p : b.patches)
    if (p.at == at) return true;
  if (!pixel) return false;
  // The side's sign (the flags are the group's), +0x74 (the scissor flag is off: a constant), the default light, the flag.
  const uint8_t* base = b.base;
  const Link& l = b.link;
  for (const uint32_t param : {l.mesh_ps + 0x6C, l.mesh_ps + 0x74, l.sh_ps, l.sh_ps + 4, l.flag})
    if (L16(base, param + 2) && L16(base, param) >> 4 == reg) return true;
  return false;
}

// The check: the device at this follower's draw against the first one's with the follower's bytes in it. -1: the same.
int FirstWrong(Batch& b, uint32_t device, const Mesh& m) {
  const uint8_t* base = b.base;
  static thread_local std::vector<uint8_t> want, skip;
  want = b.first;
  skip.assign(want.size(), 0);
  static thread_local std::vector<uint8_t> bytes;
  bytes.clear();
  Sink s{nullptr, &bytes};
  MeshBytes(s, base, b.link, m);
  size_t from = 0;
  for (const BatchPatch& p : b.patches) {
    if (from + p.size > bytes.size()) return 0;
    std::memcpy(want.data() + (p.at - kImageFrom), bytes.data() + from, p.size);
    // The setters upload whole registers: past a short parameter's bytes is what an earlier call left in their buffer.
    for (uint32_t at = p.at + p.size; p.at >= kDeviceVs && at < kPrivateFrom && (at & 15); ++at) skip[at - kImageFrom] = 1;
    from += p.size;
  }
  if (from != bytes.size()) return 0;
  // The same for the group's shared short parameters.
  for (const uint32_t param : {b.link.mesh_ps + 0x6C, b.link.mesh_ps + 0x74, b.link.flag})
    if (const uint32_t n = L16(base, param + 2))
      for (uint32_t at = kDevicePs + (L16(base, param) & ~15u) + std::min(n, 4u); at & 15; ++at) skip[at - kImageFrom] = 1;
  uint8_t index[4];
  Put32(index, L32(base, RhiIndexBuffer(base, m.mesh) + 8));
  std::memcpy(want.data() + (kDeviceIndexBuffer - kImageFrom), index, 4);
  const uint8_t* now = base + device + kImageFrom;
  for (uint32_t i = 0; i < kImageTo - kImageFrom; ++i) {
    if (kImageFrom + i == kPrivateFrom) i += kPrivateTo - kPrivateFrom;
    if (now[i] != want[i] && !skip[i]) return int(kImageFrom + i);
  }
  return -1;
}

// The game's draw of the group's mesh 'now' is being queued.
void OnDraw(void* self, const BatchDraw& call, BatchFollowers& out) {
  Batch& b = *static_cast<Batch*>(self);
  const uint8_t* base = b.base;
  const bool first = !b.drawn;
  b.drawn = true;
  const Mesh& m = b.meshes[b.now];
  const uint32_t device = L32(base, kDevicePtr), rhi = RhiIndexBuffer(base, m.mesh);
  const bool args = first && call.plain && call.start_index == L32(base, m.mesh + 0xB0) && call.count &&
                    call.count == IndexCount(call.primitive, L32(base, m.mesh + 0xB4)) &&
                    L32(base, device + kDeviceIndexBuffer) == L32(base, rhi + 8);
  if (b.now) {  // the check: a follower drawn by the game
    const int wrong = FirstWrong(b, device, m);
    ++g_stats->checked;
    if (!args || wrong >= 0 || b.bad_upload || call.primitive != b.first_primitive) {
      static uint32_t told = 0;
      ++g_stats->wrong;
      if (++told <= 12)
        REXLOG_WARN("[base-batch] check: mesh {:08X} (first {:08X}): arguments {}, first wrong device byte {:X}, unknown upload "
                    "{}, type {} / {}, SetMesh {:08X}",
                    m.mesh, b.meshes[0].mesh, args, wrong, b.bad_upload, call.primitive, b.first_primitive, b.link.set_mesh);
    }
    return;
  }
  const auto refuse = [&](Refused why) { ++g_stats->refused[why]; };
  if (!args) return refuse(kDrawArgs);
  if (b.bad_upload) return refuse(kUpload);
  size_t from = 0;
  for (const BatchPatch& p : b.patches) {
    if (std::memcmp(base + device + p.at, b.bytes.data() + from, p.size) != 0) {
      static uint32_t told = 0;
      if (++told <= 12)
        REXLOG_WARN("[base-batch] mesh {:08X}: the device's bytes at {:X} ({}) are not the computed ones, SetMesh {:08X}", m.mesh,
                    p.at, p.size, b.link.set_mesh);
      return refuse(kBytes);
    }
    from += p.size;
  }
  static const bool check = REXCVAR_GET(me3_base_batch_check);
  if (check) {
    b.taken = true;
    b.first_primitive = call.primitive;
    b.first.assign(base + device + kImageFrom, base + device + kImageTo);
    return;
  }
  out.patches = b.patches;
  Sink s{nullptr, &out.bytes};
  for (size_t i = 1; i < b.count; ++i) {
    const uint32_t mesh = b.meshes[i].mesh;
    out.draws.push_back({L32(base, RhiIndexBuffer(base, mesh) + 8), L32(base, mesh + 0xB0),
                         IndexCount(call.primitive, L32(base, mesh + 0xB4))});
    MeshBytes(s, base, b.link, b.meshes[i]);
  }
  if (out.bytes.size() != from * out.draws.size()) {  // another shape of bytes: not the group's (never expected)
    out.Clear();
    return refuse(kBytes);
  }
  b.taken = true;
}

// me3_base_batch_check: how much of the per-primitive light loop finds nothing to do. Dead: flag 0x40000000 or a light type
// (+0x164) other than 0: the loop only clears 0x08000000 ('marked': it is set). Types 2 and 3 are not, for views with a flag.
void CountLights(const uint8_t* base, uint32_t primitive) {
  Stats& s = *g_stats;
  uint64_t n = 0;
  for (uint32_t node = L32(base, primitive + 0x80); node && n < 4096; node = L32(base, node + 0x34), ++n) {
    const uint32_t flags = L32(base, node + 0x14), type = base[L32(base, node + 0xC) + 0x164];
    if (!(flags & 0x40000000u) && type == 0) continue;
    if (type == 2 || type == 3) ++s.by_view;
    else ++s.dead;
    if (flags & 0x08000000u) ++s.dead_marked;
  }
  ++s.owners;
  s.nodes += n;
  s.longest = std::max(s.longest, n);
}

// The game's per-mesh code (829D55A0..829D55D4, 829D5030..829D5064).
void DrawMesh(PPCContext& ctx, uint8_t* base, uint32_t policy, uint32_t view, const Mesh& m, uint32_t pass, int kind) {
  const auto start = std::chrono::steady_clock::now();
  ctx.r3.u64 = policy;
  ctx.r4.u64 = view;
  ctx.r5.u64 = L32(base, m.mesh + 0xE8);
  ctx.r6.u64 = m.mesh;
  ctx.r7.u64 = pass;
  ctx.r8.u64 = m.element;
  if (kind == 2) sub_829DEE20(ctx, base);
  else if (kind == 1) sub_829DE640(ctx, base);
  else sub_829DF3E8(ctx, base);
  ctx.r3.u64 = policy;
  ctx.r4.u64 = m.mesh;
  const uint32_t draw = L32(base, L32(base, policy));
  if (draw == kDrawMesh) sub_829C5C10(ctx, base);
  else rex::runtime::ResolveIndirectFunction(draw)(ctx, base);
  g_stats->mesh_time += std::chrono::steady_clock::now() - start;
}

// Reads the link; kUnknowns: its per-mesh code is all known.
Unknown ReadLink(const uint8_t* base, uint32_t policy, uint32_t view, int kind, Link& l) {
  const bool textures = kind != 0;
  l = {};
  l.second = kind == 2;
  l.textures = textures;
  l.policy = policy;
  l.view = view;
  const uint32_t flags = L32(base, policy + 0xC);  // link+0x24
  if (flags & 0x20000000u) return kTwoPass;
  l.sh = (L32(base, policy + 0x24) & 0x80000000u) != 0;
  l.vs = L32(base, policy + 0x14);
  l.ps = L32(base, policy + 0x18);
  l.vf = L32(base, policy + 4);
  if (L32(base, L32(base, policy)) != kDrawMesh) return kDrawPolicy;
  if (!l.vs || !l.ps || !l.vf) return kFactory;
  if (!textures && (L32(base, l.vf + 0xD4) > 15 || L32(base, l.vf + 0x1C4) > 1)) return kFactory;
  l.light = textures && !(flags & 0x10000000u) ? l.ps + 0x58 : 0;
  l.mesh_ps = l.ps + (kind == 2 ? 0x64 : textures ? 0x60 : 0x58);
  l.sh_ps = l.ps + (kind == 2 ? 0x100 : textures ? 0xFC : 0xF4);
  l.flag = l.ps + (kind == 2 ? 0x108 : textures ? 0x104 : 0xFC);
  l.factory = L32(base, l.vs + 0x5C);
  l.set_mesh = l.factory ? L32(base, L32(base, l.factory) + 0x10) : 0;
  if (l.set_mesh != kSetMeshWorld && l.set_mesh != kSetMeshLocal && l.set_mesh != kSetMeshJump &&
      l.set_mesh != kSetMeshA) {
    static uint32_t told = 0;
    if (++told <= 4) REXLOG_INFO("[base-batch] a link with another SetMesh stays with the game: {:08X}", l.set_mesh);
    return kFactory;
  }
  for (const uint32_t params : {l.vs + 0x64, l.mesh_ps})
    if (L16(base, params + 0xE) || L16(base, params + 0x12) || L16(base, params + 0x16)) return kVirtual;
  const uint32_t p = l.mesh_ps;
  if (L16(base, p + 0x7A) || L16(base, p + 0x82) || L16(base, p + 0x86)) return kVirtual;
  if (L16(base, p + 0x8A)) return kFade;
  return kUnknowns;
}

struct Key {
  uint32_t flags, bias, slope, primitive, instances, vectors, texture[2];
  bool operator==(const Key&) const = default;
};
struct Group {
  Key key;
  std::vector<Mesh> meshes;
};

void Report(int kind) {
  const auto now = std::chrono::steady_clock::now();
  Stats& s = *g_stats;
  if (s.since == std::chrono::steady_clock::time_point{}) {
    s.since = now;
    s.frame0 = g_sa2_game_frames.load(std::memory_order_relaxed);
    return;
  }
  if (now - s.since < std::chrono::seconds(10)) return;
  const uint64_t frame = g_sa2_game_frames.load(std::memory_order_relaxed);
  const double f = double(std::max<uint64_t>(frame - s.frame0, 1));
  std::string refused, unknown;
  for (int i = 0; i < kRefusals; ++i)
    if (s.refused[i]) refused += fmt::format(", {} {}", s.refused[i], kRefusedName[i]);
  for (int i = 0; i < kUnknowns; ++i)
    if (s.unknown[i]) unknown += fmt::format(", {:.1f} {}", double(s.unknown[i]) / f, kUnknownName[i]);
  REXLOG_INFO("[base-batch] {} a frame: {:.1f} static meshes, {:.1f} drawn by the game's code with others attached, {:.1f} "
              "attached, {:.1f} alone (in links not known{}); groups refused{}; check: {} compared, {} wrong",
              kListName[kind], double(s.meshes) / f, double(s.leaders) / f, double(s.followers) / f, double(s.alone) / f,
              unknown.empty() ? ": 0" : unknown, refused.empty() ? ": 0" : refused, s.checked, s.wrong);
  // What a worker thread could take at most is the per-mesh part (static_worker_1222.md, gate 3).
  const auto ms = [&](std::chrono::steady_clock::duration d) { return std::chrono::duration<double, std::milli>(d).count() / f; };
  REXLOG_INFO("[base-batch] {} ms a frame on the render thread: lists {:.3f}, of it link setups {:.3f}, the game's per-mesh code "
              "and draws {:.3f}", kListName[kind], ms(s.list_time), ms(s.setup_time),
              ms(s.mesh_time));
  if (s.owners)
    REXLOG_INFO("[light-lists] {} {:.1f} meshes a frame, {:.2f} lights each (longest {}): {:.1f} % nothing to do, {:.1f} % only for "
                "some views, {:.1f} % of all still marked", kListName[kind],
                double(s.owners) / f, double(s.nodes) / double(s.owners), s.longest,
                100.0 * double(s.dead) / double(std::max<uint64_t>(s.nodes, 1)),
                100.0 * double(s.by_view) / double(std::max<uint64_t>(s.nodes, 1)),
                100.0 * double(s.dead_marked) / double(std::max<uint64_t>(s.nodes, 1)));
  s = {};
  s.since = now;
  s.frame0 = frame;
}

}  // namespace

bool Me3BaseBatchArmed() { return t_batch != nullptr; }

// A constant upload of the mesh in the game's code (me3_perf_hooks.cpp's hooks; r4 register).
void Me3BaseBatchConstants(bool pixel, const PPCContext& ctx) {
  Batch& b = *t_batch;
  if (!KnownUpload(b, pixel, ctx.r4.u32)) {
    static uint32_t told = 0;
    if (!b.bad_upload && ++told <= 8)
      REXLOG_INFO("[base-batch] an upload not known: {} register {}, {} registers, SetMesh {:08X}", pixel ? "PS" : "VS",
                  ctx.r4.u32, ctx.r6.u32, b.link.set_mesh);
    b.bad_upload = true;
  }
}

// sub_829D5448 (kind 1: sub_829D4ED8, 2: sub_829D5278) with groups; false: off, nothing done (the caller runs the original).
bool Me3BaseBatchList(PPCContext& ctx, uint8_t* base, int kind) {
  const bool textures = kind != 0;
  static const bool on[3] = {REXCVAR_GET(me3_base_batch) || REXCVAR_GET(me3_base_batch_check),
                             REXCVAR_GET(me3_base_batch_textures) || REXCVAR_GET(me3_base_batch_check),
                             REXCVAR_GET(me3_base_batch_textures2) || REXCVAR_GET(me3_base_batch_check)};
  static constexpr int kAb[3] = {219, 220, 235};
  if (!on[kind] || t_batch || !renut::gpu::DrawBatchesPossible() || !banjo::renut_gpu::Me3AbTargetOn(kAb[kind])) return false;
  // Without a fence tag the setters take another path for the buffers they replace.
  const uint32_t device = L32(base, kDevicePtr), fence = L32(base, device + kDeviceFenceTag);
  if (!fence) return false;
  static const bool check = REXCVAR_GET(me3_base_batch_check);
  g_stats = &g_lists[kind];
  const auto list_start = std::chrono::steady_clock::now();
  const uint32_t list = ctx.r3.u32, view = ctx.r4.u32, bits = ctx.r5.u32;
  const uint32_t order = L32(base, list), count = L32(base, list + 4), links = L32(base, list + 0xC);
  if (int32_t(count) <= 0) {
    ctx.r3.u64 = 0;
    return true;
  }
  const uint32_t words = L32(base, bits + 0x10) ? L32(base, bits + 0x10) : bits;
  static thread_local std::vector<Group> groups;  // kept for their storage
  static thread_local Batch b;
  b.base = base;
  renut::gpu::DrawBatchHook hook{OnDraw, &b};
  // The original's stack frame.
  const uint32_t sp = ctx.r1.u32;
  ctx.r1.u32 = sp - 0xE0;
  S32(base, ctx.r1.u32, sp);
  bool any = false;
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t link = links + L32(base, order + 4 * i) * 0x60, policy = link + 0x18;
    const uint32_t compact = L32(base, link), n = L32(base, link + 4), elements = L32(base, link + 0xC);
    size_t used = 0;
    bool setup = false;
    Unknown unknown = kFactory;
    for (uint32_t k = 0; int32_t(k) < int32_t(n); ++k) {
      if (!(L32(base, words + 4 * L32(base, compact + 8 * k)) & L32(base, compact + 8 * k + 4))) continue;
      const uint32_t element = elements + 0x90 * k;
      const Mesh m{L32(base, element + 0x80), element};
      if (!setup) {
        setup = any = true;
        ctx.r3.u64 = policy;
        ctx.r4.u64 = view;
        ctx.r5.u64 = link + 0x40;
        const auto start = std::chrono::steady_clock::now();
        if (kind == 2) sub_829DEA28(ctx, base);
        else if (kind == 1) sub_829DE248(ctx, base);
        else sub_829DEFF8(ctx, base);
        g_stats->setup_time += std::chrono::steady_clock::now() - start;
        unknown = ReadLink(base, policy, view, kind, b.link);
      }
      ++g_stats->meshes;
      const uint32_t flags = L32(base, m.mesh + 0xD0), rhi = RhiIndexBuffer(base, m.mesh);
      if (unknown != kUnknowns || !rhi || (flags & (kFlagUserData | kFlagScissor)) || !L32(base, m.mesh + 0xB4) ||
          (!textures && !LightMapBuffer(base, element)) ||
          (kind == 2 && !L32(base, element + 0x4C))) {
        ++g_stats->alone;
        if (unknown != kUnknowns) ++g_stats->unknown[unknown];
        DrawMesh(ctx, base, policy, view, m, 0, kind);
        if (unknown == kTwoPass) DrawMesh(ctx, base, policy, view, m, 1, kind);
        continue;
      }
      const uint32_t primitive = L32(base, m.mesh + 0xE8);
      if (check && primitive) CountLights(base, primitive);
      const Key key{flags, L32(base, m.mesh + 0xC4), L32(base, m.mesh + 0xC8),
                    primitive ? 1u | (L32(base, primitive + 0x30) & 0x800u) : 0u, L32(base, rhi + 0x1C),
                    LightMapVectors(base, element),
                    {textures ? L32(base, element + 0x40) : 0, textures ? L32(base, element + 0x44) : 0}};
      size_t g = 0;
      while (g < used && !(groups[g].key == key)) ++g;
      if (g == used) {
        if (used == groups.size()) groups.emplace_back();
        groups[used].key = key;
        groups[used].meshes.clear();
        ++used;
      }
      groups[g].meshes.push_back(m);
    }
    for (size_t g = 0; g < used; ++g) {
      const std::vector<Mesh>& m = groups[g].meshes;
      if (m.size() == 1) {
        ++g_stats->alone;
        DrawMesh(ctx, base, policy, view, m[0], 0, kind);
        continue;
      }
      b.meshes = m.data();
      b.count = m.size();
      b.now = 0;
      b.drawn = b.taken = b.bad_upload = false;
      b.patches.clear();
      b.bytes.clear();
      Sink s{&b.patches, &b.bytes};
      MeshBytes(s, base, b.link, m[0]);
      t_batch = &b;
      renut::gpu::SetDrawBatchHook(&hook);
      DrawMesh(ctx, base, policy, view, m[0], 0, kind);
      const bool taken = b.taken;
      if (!b.drawn) ++g_stats->refused[kNoDraw];
      if (check && taken)
        for (size_t k = 1; k < m.size(); ++k) {
          b.now = k;
          b.drawn = b.bad_upload = false;
          DrawMesh(ctx, base, policy, view, m[k], 0, kind);
        }
      renut::gpu::SetDrawBatchHook(nullptr);
      t_batch = nullptr;
      if (!taken) {
        g_stats->alone += m.size();
        for (size_t k = 1; k < m.size(); ++k) DrawMesh(ctx, base, policy, view, m[k], 0, kind);
        continue;
      }
      ++g_stats->leaders;
      g_stats->followers += m.size() - 1;
      if (check) continue;
      g_me2_draws_total.fetch_add(m.size() - 1, std::memory_order_relaxed);
      // What the followers' SetIndices and SetStreamSource calls would have left: their buffers in use up to this fence.
      for (size_t k = 1; k < m.size(); ++k) {
        S32(base, L32(base, RhiIndexBuffer(base, m[k].mesh) + 8) + 8, fence);
        if (!textures) S32(base, LightMapBuffer(base, m[k].element) + 8, fence);
      }
    }
  }
  ctx.r1.u32 = sp;
  ctx.r3.u64 = any ? 1 : 0;
  g_stats->list_time += std::chrono::steady_clock::now() - list_start;
  Report(kind);
  return true;
}
