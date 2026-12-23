// ME3 (2026-12-23): stage 2 of our own renderer for the static world: the depth prepass (me3_static_prepass; design and results:
// work/me3_perf_map/static_renderer_design_1223.md).
//
// UE3's prepass list sub_82A11760 (r3 list, r4 view, r5 visibility bitmap) runs, per visible link, the shared setup sub_829C5088
// (vertex factory, material parameters, streams, shaders) and per visible mesh SetMesh, sub_829215A0, the rasterizer
// sub_829C5A40 and the draw. Here none of that game code runs: every byte it would write to the D3D device is computed from the
// link and the mesh, read fresh every frame, so nothing can be out of date (me3_static_engine.h: the model, Put, Flush).
// Left to the game (Flush, the game's code, a new model): everything Reason names.
//
// me3_static_prepass_check: the game draws everything; at each of its draws the model is compared with the real device.
#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/ppc.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include <fmt/format.h>

#include "me3_static_engine.h"
#include "me3_static_helper.h"

extern std::atomic<uint64_t> g_sa2_game_frames;
namespace banjo::renut_gpu {
bool Me3AbTargetOn(int target);  // 240
}

REX_EXTERN(sub_829215A0);
REX_EXTERN(sub_829C5A40);
REX_EXTERN(sub_829C5C10);
REX_EXTERN(sub_829C5088);

REXCVAR_DEFINE_BOOL(me3_static_prepass, false, "ME3/Renderer",
                    "Depth prepass: static meshes drawn by our own code, without the game's per link and per mesh code (the same "
                    "device bytes). Takes the place of me3_prepass_batch. A/B 240. '[static-prepass]' lines every 10 s")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_static_prepass_check, false, "ME3/Diagnostics",
                    "me3_static_prepass: the game draws everything and our device bytes are compared with its own at each draw")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace {

using namespace me3_static;
using renut::gpu::BatchDraw;
using renut::gpu::BatchFollowers;

#include "me3_static_prepass.inc"

struct Stats {
  uint64_t frame0 = 0, lists = 0, links = 0, meshes = 0, checked = 0, wrong = 0, wrong_args = 0;
  uint64_t game_links[kReasons] = {}, game_meshes[kReasons] = {};
  Counts out;
  uint64_t ns = 0, other_draws = 0, other_ns = 0;
  std::map<uint32_t, uint64_t> at;  // device offset (constants: the register) -> draws that differ
  std::chrono::steady_clock::time_point since{};
} g_stats;
struct {
  bool checking = false;
  uint32_t link = 0, mesh = 0, pass = 0, model_link = 0;
  int model_reason = kFine;
} c;
bool g_checking = false;  // the plain test for sub_829C5A40's hook
uint8_t* g_base = nullptr;

// ---- the check ----
void OnDraw(void*, const BatchDraw& call, BatchFollowers&) {
  uint8_t* const base = g_base;
  static Link k;
  Stats& s = g_stats;
  if (c.link != c.model_link) {
    c.model_link = c.link;
    c.model_reason = Read(base, c.link, k);
    ++s.links;
    if (c.model_reason == kFine) Setup(base, k);
    else ++s.game_links[c.model_reason];
  }
  ++s.meshes;
  const int reason = c.model_reason != kFine ? c.model_reason : ReadMesh(base, k, c.mesh);
  if (reason != kFine) {
    ++s.game_meshes[reason];
    Resync(base);
    S32(g.model, kIndices, 0);
    return;
  }
  PutMesh(base, k, c.mesh);
  const Args a = DrawArgs(base, c.mesh);
  S32(g.model, kIndices, a.index_buffer);
  ++s.checked;
  if (!call.plain || call.primitive != a.primitive || call.start_index != a.start || call.count != a.count) ++s.wrong_args;
  const uint8_t* real = base + g.device;
  if (std::memcmp(real + kFrom, g.model + kFrom, kPrivateFrom - kFrom) || std::memcmp(real + kPrivateTo, g.model + kPrivateTo, kTo - kPrivateTo)) {
    ++s.wrong;
    uint32_t last = 0;
    for (uint32_t at = kFrom; at < kTo; at += 4) {
      if (at == kPrivateFrom) at = kPrivateTo;
      if (std::memcmp(real + at, g.model + at, 4) == 0) continue;
      const uint32_t place = at >= kVs && at < kPsEnd ? at & ~15u : at;
      if (place != last) ++s.at[place];
      last = place;
      static uint32_t told = 0;
      if (told < 24) {
        ++told;
        REXLOG_WARN("[static-prepass] check: link {:08X} mesh {:08X} device +{:X}: the game {:08X}, ours {:08X}", c.link, c.mesh, at,
                    L32(real, at), L32(g.model, at));
      }
    }
    Resync(base);
  }
  S32(g.model, kIndices, 0);
}

void Report() {
  Stats& s = g_stats;
  const auto now = std::chrono::steady_clock::now();
  if (s.since == std::chrono::steady_clock::time_point{}) {
    s = {};
    s.since = now;
    s.frame0 = g_sa2_game_frames.load(std::memory_order_relaxed);
    return;
  }
  if (now - s.since < std::chrono::seconds(10)) return;
  const uint64_t frame = g_sa2_game_frames.load(std::memory_order_relaxed);
  const double f = double(std::max<uint64_t>(frame - s.frame0, 1));
  std::string links, meshes, at;
  for (int i = 0; i < kReasons; ++i) {
    if (s.game_links[i]) links += fmt::format(" {} {:.1f}", kReasonName[i], double(s.game_links[i]) / f);
    if (s.game_meshes[i]) meshes += fmt::format(" {} {:.1f}", kReasonName[i], double(s.game_meshes[i]) / f);
  }
  REXLOG_INFO("[static-prepass] {}a frame: {:.1f} links, {:.1f} meshes, {:.1f} queue items, {:.1f} patches of {:.0f} bytes, {:.3f} us a mesh (without it {:.3f} us, {} meshes); left to the "
              "game: links{}; meshes{}", c.checking ? "check, " : "", double(s.links) / f, double(s.meshes) / f, double(s.out.items) / f,
              double(s.out.patches) / f, double(s.out.bytes) / f, double(s.ns) / 1000.0 / double(std::max<uint64_t>(s.meshes, 1)),
              double(s.other_ns) / 1000.0 / double(std::max<uint64_t>(s.other_draws, 1)), s.other_draws, links.empty() ? " 0" : links, meshes.empty() ? " 0" : meshes);
  if (c.checking) {
    std::vector<std::pair<uint64_t, uint32_t>> top;
    for (const auto& [where, n] : s.at) top.push_back({n, where});
    std::sort(top.rbegin(), top.rend());
    for (size_t i = 0; i < top.size() && i < 24; ++i) {
      const uint32_t w = top[i].second;
      at += w >= kVs && w < kPsEnd ? fmt::format(" {}{}: {}", w < kPs ? "v" : "p", (w - (w < kPs ? kVs : kPs)) / 16, top[i].first)
                                   : fmt::format(" +{:X}: {}", w, top[i].first);
    }
    REXLOG_INFO("[static-prepass] check: {} draws compared, {} with other bytes, {} with other arguments;{}", s.checked, s.wrong, s.wrong_args, at);
  }
  s = {};
  s.since = now;
  s.frame0 = frame;
}

// The game's per-mesh code (82A118C0..82A11938).
void GameMesh(PPCContext& ctx, uint8_t* base, uint32_t link, uint32_t mesh, uint32_t pass) {
  const uint32_t policy = link + 0x18, shader = L32(base, policy + 0x14);
  const uint32_t factory = L32(base, shader + 0x58), primitive = L32(base, mesh + 0xE8);
  if (factory) {
    ctx.r3.u64 = factory;
    ctx.r4.u64 = shader;
    ctx.r5.u64 = mesh;
    ctx.r6.u64 = g.view;
    rex::runtime::ResolveIndirectFunction(L32(base, L32(base, factory) + 0x10))(ctx, base);
  }
  if (primitive) {
    ctx.r3.u64 = shader + 0x60;
    ctx.r4.u64 = shader;
    ctx.r5.u64 = primitive;
    ctx.r6.u64 = mesh;
    sub_829215A0(ctx, base);
  }
  ctx.r3.u64 = policy;
  ctx.r4.u64 = g.view;
  ctx.r5.u64 = mesh;
  ctx.r6.u64 = pass;
  sub_829C5A40(ctx, base);
  ctx.r3.u64 = policy;
  ctx.r4.u64 = mesh;
  rex::runtime::ResolveIndirectFunction(L32(base, L32(base, policy)))(ctx, base);
}

void GameSetup(PPCContext& ctx, uint8_t* base, uint32_t link) {
  ctx.r3.u64 = link + 0x18;
  ctx.r4.u64 = g.view;
  ctx.r5.u64 = link + 0x30;
  sub_829C5088(ctx, base);
}
void GameElement(PPCContext& ctx, uint8_t* base, uint32_t link, uint32_t mesh, uint32_t, uint32_t pass) { GameMesh(ctx, base, link, mesh, pass); }

}  // namespace

bool Me3StaticPrepassChecking() { return g_checking; }
void Me3StaticPrepassOtherTime(int64_t ns, uint64_t draws) {
  g_stats.other_draws += draws;
  g_stats.other_ns += uint64_t(ns);
}
void Me3StaticPrepassMesh(uint32_t policy, uint32_t mesh, uint32_t pass) {  // sub_829C5A40's hook
  c.link = policy - 0x18;
  c.mesh = mesh;
  c.pass = pass;
}

// sub_82A11760; false: off, nothing done.
bool Me3StaticPrepassList(PPCContext& ctx, uint8_t* base, PPCFunc* original) {
  static const bool check = REXCVAR_GET(me3_static_prepass_check), on = REXCVAR_GET(me3_static_prepass) || check;
  if (!on || g_checking || !renut::gpu::DrawBatchesPossible() || !banjo::renut_gpu::Me3AbTargetOn(240)) return false;
  const uint32_t list = ctx.r3.u32, view = ctx.r4.u32, visible = ctx.r5.u32;
  const uint32_t device = L32(base, kDevicePtr);
  if (!device || L32(base, kInstances) > 1) return false;
  g.device = device;
  g.view = view;
  g.fence = L32(base, device + kFenceTag);
  g.samplers = g.sampler_bytes = 0;  // this pass sets no textures
  g.counts = &g_stats.out;
  c.checking = check;
  const auto start = std::chrono::steady_clock::now();
  ++g_stats.lists;
  if (check) {
    g.live = false;
    c.model_link = 0;
    Resync(base);
    S32(g.model, kIndices, 0);
    renut::gpu::DrawBatchHook hook{OnDraw, nullptr};
    g_base = base;
    renut::gpu::SetDrawBatchHook(&hook);
    g_checking = true;
    original(ctx, base);
    g_checking = false;
    renut::gpu::SetDrawBatchHook(nullptr);
    Report();
    return true;
  }
  if (!g.fence) return false;
  const uint32_t order = L32(base, list), count = L32(base, list + 4), links = L32(base, list + 0xC);
  const uint32_t words = L32(base, visible + 0x10) ? L32(base, visible + 0x10) : visible;
  bool drawn;
  if (HelperTake(ctx, base, kPrepassList, 0, list, view, visible, {GameSetup, GameElement, 0xF0}, drawn)) {
    ctx.r3.u64 = drawn;
    return true;
  }
  Begin(base);
  Resync(base);
  const uint32_t sp = ctx.r1.u32;  // the original's stack frame
  ctx.r1.u32 = sp - 0xF0;
  S32(base, ctx.r1.u32, sp);
  bool any = false;
  Link k;
  for (uint32_t i = 0; int32_t(i) < int32_t(count); ++i) {
    const uint32_t link = links + L32(base, order + 4 * i) * 0x50;
    const uint32_t compact = L32(base, link), n = L32(base, link + 4), elements = L32(base, link + 0xC);
    bool open = false;
    int link_reason = kFine;
    for (uint32_t e = 0; int32_t(e) < int32_t(n); ++e) {
      if (!(L32(base, words + 4 * L32(base, compact + 8 * e)) & L32(base, compact + 8 * e + 4))) continue;
      const uint32_t mesh = L32(base, elements + 12 * e + 4);
      if (!open) {
        open = any = true;
        ++g_stats.links;
        link_reason = Read(base, link, k);
        if (link_reason == kFine) {
          Setup(base, k);
        } else {
          ++g_stats.game_links[link_reason];
          Flush(base);
          GameSetup(ctx, base, link);
        }
      }
      ++g_stats.meshes;
      const int reason = link_reason != kFine ? link_reason : ReadMesh(base, k, mesh);
      if (reason != kFine) {
        ++g_stats.game_meshes[reason];
        if (link_reason == kFine) Flush(base);
        GameMesh(ctx, base, link, mesh, 0);
        if (link_reason == kTwoPass) GameMesh(ctx, base, link, mesh, 1);
        if (link_reason == kFine) Resync(base);
        continue;
      }
      PutMesh(base, k, mesh);
      QueueArgs(base, DrawArgs(base, mesh));
    }
    if (open && link_reason != kFine) Resync(base);
  }
  Flush(base, true);
  ctx.r1.u32 = sp;
  ctx.r3.u64 = any ? 1 : 0;
  g_stats.ns += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
  Report();
  return true;
}
