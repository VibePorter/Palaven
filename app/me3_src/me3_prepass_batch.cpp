// ME3 (2026-12-22): the depth prepass's static meshes drawn in groups (me3_prepass_batch; design and numbers:
// work/me3_perf_map/prepass_batch_1222.md).
//
// UE3's prepass list sub_82A11760 (r3 list, r4 view, r5 visibility bitmap) sets up every link once (sub_829C5088) and then
// runs, per visible mesh, the vertex factory's SetMesh, the material parameters (sub_829215A0), the rasterizer
// (sub_829C5A40) and the draw (sub_829C5C10), each draw with a capture of its own. In most links the later meshes differ from
// the first in the world matrix and the index range alone. Here the first mesh of a group runs the game's own code; the
// others go with its queued draw as {index buffer, range, world matrix} (backend/draw_batch.h, BatchFollower), and Renut's
// thread draws each through the usual draw code right after it: the same shader, state and arithmetic, so the same depth.
//
// A mesh follows only when all that makes its state is the first one's: the link (shaders, streams, policy), the flags
// mesh+0xD0 (primitive type, culling side), the depth bias (+0xC4, +0xC8). The first mesh's own draw proves the rest: one
// constant upload, the 64-byte world matrix, equal to mesh+0x30 with view+0x220 (PreViewTranslation) added; the index
// buffer, start and count as computed here. Anything else: the followers run the game's code too.
// The order inside a link changes (groups one after another): depth-only draws, the result does not depend on it.
#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/ppc.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <vector>

#include <fmt/format.h>

#include "renut_engine/gpu/backend/draw_batch.h"

extern std::atomic<uint64_t> g_me2_draws_total;  // renut d3d hooks/draw.cpp: every draw
extern std::atomic<uint64_t> g_sa2_game_frames;
namespace banjo::renut_gpu {
bool Me3PrepassBatchAbOn();  // A/B target 211
}

// The game's own functions (hooked ones through their hooks).
REX_EXTERN(sub_82A2FA60);
REX_EXTERN(sub_8255F9D0);
REX_EXTERN(sub_829215A0);
REX_EXTERN(sub_829C5A40);
REX_EXTERN(sub_829C5C10);
REX_EXTERN(sub_829C5088);
REX_EXTERN(sub_82E86FD8);

REXCVAR_DEFINE_BOOL(me3_prepass_batch, false, "ME3/Renderer",
                    "Depth prepass: the static meshes of a draw list link that differ only in position and index range go to "
                    "the renderer with the link's first one, without the game's per-mesh code. The same depth. false: the "
                    "game's own list ('[prepass-batch]' lines every 10 s)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_prepass_batch_check, false, "ME3/Diagnostics",
                    "me3_prepass_batch: draw everything with the game's code and compare what the groups would have sent")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace {

using renut::gpu::BatchFollower;
using renut::gpu::BatchFollowers;
using renut::gpu::BatchDraw;

constexpr uint32_t kDevicePtr = 0x83A5F1A8u;
constexpr uint32_t kDeviceIndexBuffer = 0x31F4, kDeviceFenceTag = 0x2B1C, kDeviceModeControl = 0x2948,
                   kDeviceDepthBias = 0x2A50;
constexpr uint32_t kSetMeshA = 0x82A2FA60u, kSetMeshB = 0x82AAD940u, kSetMeshLocal = 0x8255F9D0u,
                   kSetMeshWorld = 0x82B004A8u,  // + the inverse matrix when the shader has it (2 uploads: refused in OnDraw)
                   kDrawMesh = 0x829C5C10u;
constexpr uint32_t kFlagUserData = 0x80000000u, kFlagScissor = 0x00020000u;  // mesh+0xD0

inline uint32_t L32(const uint8_t* b, uint32_t a) {
  uint32_t v;
  std::memcpy(&v, b + a, 4);
  return __builtin_bswap32(v);
}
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

enum Refused { kConstants, kMatrix, kDrawArgs, kNoDraw, kRefusals };
constexpr const char* kRefusedName[kRefusals] = {"other constants", "matrix", "draw arguments", "no plain draw"};

struct Stats {  // UE3's render thread only
  uint64_t frame0 = 0, lists = 0, meshes = 0, leaders = 0, followers = 0, alone = 0, checked = 0, wrong = 0;
  uint64_t refused[kRefusals] = {};
  std::chrono::steady_clock::time_point since{};
} g_stats;

struct Batch {
  const uint8_t* base = nullptr;
  uint32_t view = 0;
  uint32_t mesh = 0;                                  // the mesh now in the game's code
  const uint32_t* follower = nullptr;                 // the group's others
  size_t followers = 0;
  uint32_t uploads = 0, reg = 0;                      // its constant uploads; the world matrix's register
  bool world_ok = false, drawn = false, taken = false;
  uint8_t world[64] = {};
  // the check mode: what the first mesh's draw had
  bool expect = false;
  uint32_t first_reg = 0, first_primitive = 0;
  uint8_t first_raster[20] = {};
};
thread_local Batch* t_batch = nullptr;

void WorldOf(const uint8_t* base, uint32_t mesh, uint32_t view, uint8_t* out) {
  std::memcpy(out, base + mesh + 0x30, 64);
  for (uint32_t i = 0; i < 3; ++i) {
    const float sum = LF(base, view + 0x220 + 4 * i) + LF(base, mesh + 0x60 + 4 * i);
    uint32_t v;
    std::memcpy(&v, &sum, 4);
    v = __builtin_bswap32(v);
    std::memcpy(out + 48 + 4 * i, &v, 4);
  }
}

// The index buffer the mesh draws from (the RHI's, 0: none).
inline uint32_t RhiIndexBuffer(const uint8_t* base, uint32_t mesh) {
  const uint32_t buffer = L32(base, mesh);
  return buffer ? L32(base, buffer + 0x14) : 0;
}

// Indices of n primitives as sub_82B65490 counts them; 0: a type not grouped.
inline uint32_t IndexCount(uint32_t primitive, uint32_t n) {
  if (!n) return 0;
  return primitive == 4 ? n * 3 : primitive == 6 ? n + 2 : 0;
}

void Raster(const uint8_t* base, uint32_t device, uint8_t* out) {
  std::memcpy(out, base + device + kDeviceModeControl, 4);
  std::memcpy(out + 4, base + device + kDeviceDepthBias, 16);
}

// The game's draw of t_batch->mesh is being queued (backend/queued.cpp QueueDraw).
void OnDraw(void* self, const BatchDraw& call, BatchFollowers& out) {
  Batch& b = *static_cast<Batch*>(self);
  const uint8_t* base = b.base;
  const bool first = !b.drawn;
  b.drawn = true;
  const uint32_t device = L32(base, kDevicePtr);
  const uint32_t rhi = RhiIndexBuffer(base, b.mesh);
  const bool args = first && rhi && call.plain &&
                    call.start_index == L32(base, b.mesh + 0xB0) &&
                    call.count == IndexCount(call.primitive, L32(base, b.mesh + 0xB4)) && call.count &&
                    L32(base, device + kDeviceIndexBuffer) == L32(base, rhi + 8);
  if (b.expect) {  // the check: a follower drawn by the game
    uint8_t raster[20];
    Raster(base, device, raster);
    ++g_stats.checked;
    if (!args || b.uploads != 1 || !b.world_ok || b.reg != b.first_reg || call.primitive != b.first_primitive ||
        std::memcmp(raster, b.first_raster, sizeof(raster)) != 0) {
      if (++g_stats.wrong <= 8)
        REXLOG_WARN("[prepass-batch] check: mesh {:08X}: arguments {}, uploads {}, matrix {}, register {} / {}, type {} / {}, "
                    "rasterizer {}",
                    b.mesh, args, b.uploads, b.world_ok, b.reg, b.first_reg, call.primitive, b.first_primitive,
                    std::memcmp(raster, b.first_raster, sizeof(raster)) == 0);
    }
    return;
  }
  if (!b.followers) return;
  if (b.uploads != 1) {
    ++g_stats.refused[kConstants];
    return;
  }
  if (!b.world_ok) {
    ++g_stats.refused[kMatrix];
    return;
  }
  if (!args) {
    ++g_stats.refused[kDrawArgs];
    return;
  }
  b.taken = true;
  static const bool check = REXCVAR_GET(me3_prepass_batch_check);
  if (check) {
    b.first_reg = b.reg;
    b.first_primitive = call.primitive;
    Raster(base, device, b.first_raster);
    return;
  }
  out.patches.push_back({0x780 + 16 * b.reg, 64});
  out.draws.resize(b.followers);
  out.bytes.resize(64 * b.followers);
  for (size_t i = 0; i < b.followers; ++i) {
    const uint32_t mesh = b.follower[i];
    BatchFollower& f = out.draws[i];
    f.index_buffer = L32(base, RhiIndexBuffer(base, mesh) + 8);
    f.start_index = L32(base, mesh + 0xB0);
    f.count = IndexCount(call.primitive, L32(base, mesh + 0xB4));
    WorldOf(base, mesh, b.view, out.bytes.data() + 64 * i);
  }
}

// The game's per-mesh code (82A118C0..82A11938).
void DrawMesh(PPCContext& ctx, uint8_t* base, Batch& b, uint32_t link, uint32_t mesh, uint32_t pass) {
  const uint32_t policy = link + 0x18, shader = L32(base, policy + 0x14);
  const uint32_t factory = L32(base, shader + 0x58), primitive = L32(base, mesh + 0xE8);
  b.mesh = mesh;
  b.uploads = 0;
  b.world_ok = b.drawn = b.taken = false;
  if (factory) {
    ctx.r3.u64 = factory;
    ctx.r4.u64 = shader;
    ctx.r5.u64 = mesh;
    ctx.r6.u64 = b.view;
    const uint32_t set_mesh = L32(base, L32(base, factory) + 0x10);
    if (set_mesh == kSetMeshA) sub_82A2FA60(ctx, base);
    else if (set_mesh == kSetMeshLocal) sub_8255F9D0(ctx, base);
    else rex::runtime::ResolveIndirectFunction(set_mesh)(ctx, base);
  }
  if (primitive) {
    ctx.r3.u64 = shader + 0x60;
    ctx.r4.u64 = shader;
    ctx.r5.u64 = primitive;
    ctx.r6.u64 = mesh;
    sub_829215A0(ctx, base);
  }
  ctx.r3.u64 = policy;
  ctx.r4.u64 = b.view;
  ctx.r5.u64 = mesh;
  ctx.r6.u64 = pass;
  sub_829C5A40(ctx, base);
  ctx.r3.u64 = policy;
  ctx.r4.u64 = mesh;
  const uint32_t draw = L32(base, L32(base, policy));
  if (draw == kDrawMesh) sub_829C5C10(ctx, base);
  else rex::runtime::ResolveIndirectFunction(draw)(ctx, base);
}

// Whether the link's per-mesh code is the one this file knows (no stream, texture or other state per mesh in it).
bool KnownLink(const uint8_t* base, uint32_t link) {
  const uint32_t policy = link + 0x18, shader = L32(base, policy + 0x14);
  const uint32_t factory = shader ? L32(base, shader + 0x58) : 0;
  const uint32_t set_mesh = factory ? L32(base, L32(base, factory) + 0x10) : 0;
  const uint32_t draw = L32(base, L32(base, policy));
  const bool known = draw == kDrawMesh && (set_mesh == kSetMeshA || set_mesh == kSetMeshB || set_mesh == kSetMeshLocal ||
                                              set_mesh == kSetMeshWorld);
  static uint32_t told = 0;
  if (!known && told < 4) {
    ++told;
    REXLOG_INFO("[prepass-batch] a link with other per-mesh code stays with the game: SetMesh {:08X}, DrawMesh {:08X}", set_mesh,
                draw);
  }
  return known;
}

struct Key {
  uint32_t flags, bias, slope, primitive, instances;
  bool operator==(const Key&) const = default;
};
struct Group {
  Key key;
  std::vector<uint32_t> meshes;
};

void Report() {
  const auto now = std::chrono::steady_clock::now();
  Stats& s = g_stats;
  if (s.since == std::chrono::steady_clock::time_point{}) {
    s.since = now;
    s.frame0 = g_sa2_game_frames.load(std::memory_order_relaxed);
    return;
  }
  if (now - s.since < std::chrono::seconds(10)) return;
  const uint64_t frame = g_sa2_game_frames.load(std::memory_order_relaxed);
  const double f = double(std::max<uint64_t>(frame - s.frame0, 1));
  std::string line;
  for (int i = 0; i < kRefusals; ++i)
    if (s.refused[i]) line += fmt::format(", {} {}", s.refused[i], kRefusedName[i]);
  REXLOG_INFO("[prepass-batch] a frame: {:.1f} static prepass meshes, {:.1f} drawn by the game's code with others attached, "
              "{:.1f} attached, {:.1f} alone; groups refused{}; check: {} compared, {} wrong",
              double(s.meshes) / f, double(s.leaders) / f, double(s.followers) / f, double(s.alone) / f,
              line.empty() ? ": 0" : line, s.checked, s.wrong);
  s = {};
  s.since = now;
  s.frame0 = frame;
}

}  // namespace

bool Me3PrepassBatchArmed() { return t_batch != nullptr; }

// A constant upload of the mesh in the game's code (me3_perf_hooks.cpp's hooks; r4 register, r5 data, r6 registers).
void Me3PrepassBatchConstants(bool pixel, const PPCContext& ctx, const uint8_t* base) {
  Batch& b = *t_batch;
  ++b.uploads;
  if (pixel || ctx.r6.u32 != 4 || ctx.r4.u32 > 252) return;
  WorldOf(base, b.mesh, b.view, b.world);
  b.reg = ctx.r4.u32;
  b.world_ok = std::memcmp(b.world, base + ctx.r5.u32, 64) == 0;
}

// sub_82A11760 with groups; false: off, nothing done (the caller runs the original).
bool Me3PrepassBatchList(PPCContext& ctx, uint8_t* base) {
  static const bool on = REXCVAR_GET(me3_prepass_batch) || REXCVAR_GET(me3_prepass_batch_check);
  if (!on || t_batch || !renut::gpu::DrawBatchesPossible() || !banjo::renut_gpu::Me3PrepassBatchAbOn()) return false;
  static const bool check = REXCVAR_GET(me3_prepass_batch_check);
  const uint32_t list = ctx.r3.u32, view = ctx.r4.u32, bits = ctx.r5.u32;
  const uint32_t order = L32(base, list), count = L32(base, list + 4), links = L32(base, list + 0xC);
  if (int32_t(count) <= 0) {
    ctx.r3.u64 = 0;
    return true;
  }
  const uint32_t words = L32(base, bits + 0x10) ? L32(base, bits + 0x10) : bits;
  static thread_local std::vector<Group> groups;  // kept for its storage
  Batch b;
  b.base = base;
  b.view = view;
  renut::gpu::DrawBatchHook hook{OnDraw, &b};
  // The original's stack frame.
  const uint32_t sp = ctx.r1.u32;
  ctx.r1.u32 = sp - 0xF0;
  S32(base, ctx.r1.u32, sp);
  bool any = false;
  ++g_stats.lists;
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t link = links + L32(base, order + 4 * i) * 0x50;
    const uint32_t compact = L32(base, link), n = L32(base, link + 4), elements = L32(base, link + 0xC);
    size_t used = 0;
    const bool two_pass = (L32(base, link + 0x24) & 0x20000000u) != 0;
    bool setup = false, group = false;
    for (uint32_t k = 0; int32_t(k) < int32_t(n); ++k) {
      if (!(L32(base, words + 4 * L32(base, compact + 8 * k)) & L32(base, compact + 8 * k + 4))) continue;
      const uint32_t mesh = L32(base, elements + 12 * k + 4);
      if (!setup) {
        setup = any = true;
        ctx.r3.u64 = link + 0x18;
        ctx.r4.u64 = view;
        ctx.r5.u64 = link + 0x30;
        sub_829C5088(ctx, base);
        group = !two_pass && KnownLink(base, link);
      }
      ++g_stats.meshes;
      const uint32_t flags = L32(base, mesh + 0xD0), rhi = RhiIndexBuffer(base, mesh);
      if (!group || !rhi || (flags & (kFlagUserData | kFlagScissor)) || !L32(base, mesh + 0xB4)) {
        ++g_stats.alone;
        DrawMesh(ctx, base, b, link, mesh, 0);
        if (two_pass) DrawMesh(ctx, base, b, link, mesh, 1);
        continue;
      }
      const Key key{flags, L32(base, mesh + 0xC4), L32(base, mesh + 0xC8), L32(base, mesh + 0xE8) ? 1u : 0u,
                    L32(base, rhi + 0x1C)};
      size_t g = 0;
      while (g < used && !(groups[g].key == key)) ++g;
      if (g == used) {
        if (used == groups.size()) groups.emplace_back();
        groups[used].key = key;
        groups[used].meshes.clear();
        ++used;
      }
      groups[g].meshes.push_back(mesh);
    }
    for (size_t g = 0; g < used; ++g) {
      const std::vector<uint32_t>& m = groups[g].meshes;
      if (m.size() == 1) {
        ++g_stats.alone;
        DrawMesh(ctx, base, b, link, m[0], 0);
        continue;
      }
      b.follower = m.data() + 1;
      b.followers = m.size() - 1;
      b.expect = false;
      t_batch = &b;
      renut::gpu::SetDrawBatchHook(&hook);
      DrawMesh(ctx, base, b, link, m[0], 0);
      const bool taken = b.taken;
      if (!b.drawn) ++g_stats.refused[kNoDraw];
      if (check && taken) {
        b.expect = true;
        for (size_t k = 1; k < m.size(); ++k) DrawMesh(ctx, base, b, link, m[k], 0);
        b.expect = false;
      }
      renut::gpu::SetDrawBatchHook(nullptr);
      t_batch = nullptr;
      b.follower = nullptr;
      b.followers = 0;
      if (!taken) {
        g_stats.alone += m.size();
        for (size_t k = 1; k < m.size(); ++k) DrawMesh(ctx, base, b, link, m[k], 0);
        continue;
      }
      ++g_stats.leaders;
      g_stats.followers += m.size() - 1;
      if (check) continue;
      g_me2_draws_total.fetch_add(m.size() - 1, std::memory_order_relaxed);
      // What the followers' SetIndices calls (sub_82E86FD8) would have left: each index buffer in use up to this fence.
      const uint32_t device = L32(base, kDevicePtr), fence = L32(base, device + kDeviceFenceTag);
      for (size_t k = 1; k < m.size(); ++k) {
        const uint32_t buffer = L32(base, RhiIndexBuffer(base, m[k]) + 8);
        if (fence) {
          S32(base, buffer + 8, fence);
        } else {
          for (const uint32_t set : {buffer, 0u}) {
            ctx.r3.u64 = device;
            ctx.r4.u64 = set;
            sub_82E86FD8(ctx, base);
          }
        }
      }
    }
  }
  ctx.r1.u32 = sp;
  ctx.r3.u64 = any ? 1 : 0;
  Report();
  return true;
}
