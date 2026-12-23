// ME3 (2026-12-23): stage 4 of our own renderer for the static world: the sunlight (me3_static_light; design and results:
// work/me3_perf_map/static_renderer_design_1223.md, the shared parts: me3_static_engine.h, me3_static_material.h).
//
// A light's four static mesh lists (r3 list, r4 view, r5 visibility bitmap; links of 0x60 bytes), of the light kind whose lists
// sub_82534BC8 draws (the directional light, 93 % of the light draws at the Earth spot):
//   k 0  sub_82538D58  no shadow map            setup sub_8253B120, per mesh sub_8253B918, elements 0xC,  mesh +4
//   k 1  sub_82538F28  shadow map in a texture  setup sub_8253B408, per mesh sub_8253B348, elements 0x18, mesh +0x10
//   k 2  sub_825390F8  the same, with a scale   setup sub_8253B6B0, per mesh sub_8253B5C0, elements 0x24, mesh +0x1C
//   k 3  sub_825395C0  shadow map in vertices   setup sub_8253B9B0, per mesh sub_8253B918, elements 0xC,  mesh +4
// Policy: +4 vertex factory, +8 material proxy, +0xC flags, +0x10 depth bias, +0x14 light, +0x18 "has a shadow mask",
// +0x1C vertex shader S, +0x20 pixel shader P, +0x24 the shadow map (texture object or vertex buffer).
// A link's setup, in the game's order: the material's pixel values (M = P+0x68, +0x6C, +0x70 by list) and the shadow mask
// (bool M+0x9C, texture M+0x98) sub_8253BD70 / BB30 / BC50; the light's colour, two bools and a distance fade sub_825280E8
// (P+0x58); streams; the shadow map's texture sub_82527AC0 or stream sub_82527EA0; the vertex factory's shared values; the
// material's vertex values; the light's direction sub_82527F78 (S+0x58); the shaders. Blend state and targets are set before the lists.
//
// The small-light cut (me3_light_small_*) is made in this loop: me3_perf_hooks.cpp does not walk these lists then.
//
// me3_static_light_check: the game draws everything; at each of its draws the model is compared with the real device.
#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/ppc.h>

#include <chrono>
#include <string>

#include <fmt/format.h>

#include "me3_small_lights.h"
#include "me3_static_check.h"
#include "me3_static_helper.h"
#include "me3_static_material.h"

extern std::atomic<uint64_t> g_sa2_game_frames;
namespace banjo::renut_gpu {
bool Me3AbTargetOn(int target);  // 242
}

REX_EXTERN(sub_8253B120);
REX_EXTERN(sub_8253B408);
REX_EXTERN(sub_8253B6B0);
REX_EXTERN(sub_8253B9B0);
REX_EXTERN(sub_8253B918);
REX_EXTERN(sub_8253B348);
REX_EXTERN(sub_8253B5C0);

REXCVAR_DEFINE_BOOL(me3_static_light, false, "ME3/Renderer",
                    "Sunlight: static meshes drawn by our own code, without the game's per link and per mesh code (the same device "
                    "bytes), with the small-light cut in the same loop. A/B 242. '[static-light]' lines every 10 s")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_static_light_check, false, "ME3/Diagnostics",
                    "me3_static_light: the game draws everything and our device bytes are compared with its own at each draw")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_static_light_game_setups, false, "ME3/Diagnostics",
                    "me3_static_light: every link's setup by the game's code, the meshes by ours (tests the hand-over between the two)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace {

using namespace me3_static;
using renut::gpu::BatchDraw;
using renut::gpu::BatchFollowers;
using Clock = std::chrono::steady_clock;

struct {
  int kind = 0;
  bool checking = false;
  uint8_t* base = nullptr;
  uint32_t link = 0, mesh = 0, model_link = 0, element_at = 0;
  int link_reason = kFine, setup_reason = kFine;
  PPCContext ctx;  // the check's own, for the game's queries
} c;

#include "me3_static_light.inc"

struct Stats : Checked {
  uint64_t frame0 = 0, lists = 0, links = 0, meshes = 0, small = 0, evaluated = 0;
  Counts out;
  uint64_t game_links[kReasons] = {}, game_setups[kReasons] = {}, game_meshes[kReasons] = {};
  uint64_t ns = 0, other_draws = 0, other_ns = 0;
  Clock::time_point since{};
} g_stats[4];
uint64_t g_filter_ns = 0, g_filter_walks = 0;

// ---- the check ----
uint32_t FindElement(const uint8_t* base, uint32_t link, uint32_t mesh) {
  const uint32_t n = L32(base, link + 4), elements = L32(base, link + 0xC), size = kElement[c.kind];
  for (uint32_t i = 0; i < n; ++i, ++c.element_at) {  // on from the last one
    if (c.element_at >= n) c.element_at = 0;
    if (L32(base, elements + size * c.element_at + kMeshAt[c.kind]) == mesh) return elements + size * c.element_at++;
  }
  return 0;
}

void OnDraw(void*, const BatchDraw& call, BatchFollowers&) {
  uint8_t* const base = c.base;
  static Link k;
  Stats& s = g_stats[c.kind];
  if (c.link != c.model_link) {
    c.model_link = c.link;
    c.element_at = 0;
    c.link_reason = ReadLink(c.ctx, base, c.link, k);
    c.setup_reason = kFine;
    ++s.links;
    if (c.link_reason != kFine) {
      ++s.game_links[c.link_reason];
    } else {
      c.setup_reason = ReadSetup(c.ctx, base, k);
      if (c.setup_reason == kFine) Setup(base, k);
      else ++s.game_setups[c.setup_reason];
    }
  }
  ++s.meshes;
  const uint32_t element = FindElement(base, c.link, c.mesh);
  const int reason = c.link_reason != kFine ? c.link_reason : !element ? kNoElement : ReadMesh(base, c.mesh);
  if (reason != kFine || c.setup_reason != kFine) {  // the first mesh of a setup we leave to the game stands for the rest
    if (reason != kFine) ++s.game_meshes[reason];
    Resync(base);
    S32(g.model, kIndices, 0);
    if (reason != kFine) return;
    c.setup_reason = kFine;
  }
  PutMesh(base, k, c.mesh, element);
  CompareDraw("static-light", base, c.kind, c.link, c.mesh, call, DrawArgs(base, c.mesh), s);
}

void Report(int kind) {
  Stats& s = g_stats[kind];
  const auto now = Clock::now();
  if (s.since == Clock::time_point{}) {
    s = {};
    s.since = now;
    s.frame0 = g_sa2_game_frames.load(std::memory_order_relaxed);
    return;
  }
  if (now - s.since < std::chrono::seconds(10)) return;
  const uint64_t frame = g_sa2_game_frames.load(std::memory_order_relaxed);
  const double f = double(std::max<uint64_t>(frame - s.frame0, 1));
  std::string links, setups, meshes;
  for (int i = 0; i < kReasons; ++i) {
    if (s.game_links[i]) links += fmt::format(" {} {:.1f}", kReasonName[i], double(s.game_links[i]) / f);
    if (s.game_setups[i]) setups += fmt::format(" {} {:.1f}", kReasonName[i], double(s.game_setups[i]) / f);
    if (s.game_meshes[i]) meshes += fmt::format(" {} {:.1f}", kReasonName[i], double(s.game_meshes[i]) / f);
  }
  REXLOG_INFO("[static-light] {}{}: a frame {:.1f} lists, {:.1f} links, {:.1f} meshes, {:.1f} small ones left out, {:.1f} evaluated, {:.1f} queue "
              "items, {:.1f} patches of {:.0f} bytes, {:.1f} us = {:.3f} us a mesh (without it {:.3f} us, {} meshes); left to the game: "
              "links{}; setups{}; meshes{}", c.checking ? "check, " : "", kKindName[kind], double(s.lists) / f, double(s.links) / f,
              double(s.meshes) / f, double(s.small) / f, double(s.evaluated) / f, double(s.out.items) / f, double(s.out.patches) / f,
              double(s.out.bytes) / f, double(s.ns) / 1000.0 / f, double(s.ns) / 1000.0 / double(std::max<uint64_t>(s.meshes, 1)),
              double(s.other_ns) / 1000.0 / double(std::max<uint64_t>(s.other_draws, 1)), s.other_draws, links.empty() ? " 0" : links,
              setups.empty() ? " 0" : setups, meshes.empty() ? " 0" : meshes);
  if (c.checking) ReportChecked("static-light", kKindName[kind], s);
  if (g_filter_walks) {
    REXLOG_INFO("[static-light] the small-light cut's own walk over these lists: {:.1f} us a light pass, {} passes",
                double(g_filter_ns) / 1000.0 / double(g_filter_walks), g_filter_walks);
    g_filter_ns = g_filter_walks = 0;
  }
  s = {};
  s.since = now;
  s.frame0 = frame;
}

// ---- the game's code ----
void GameSetup(PPCContext& ctx, uint8_t* base, uint32_t link) {
  static constexpr PPCFunc* kSetups[4] = {sub_8253B120, sub_8253B408, sub_8253B6B0, sub_8253B9B0};
  ctx.r3.u64 = link + 0x18;
  ctx.r4.u64 = g.view;
  ctx.r5.u64 = link + 0x40;
  kSetups[c.kind](ctx, base);
}
void GameMesh(PPCContext& ctx, uint8_t* base, uint32_t link, uint32_t mesh, uint32_t element, uint32_t pass) {
  static constexpr PPCFunc* kMeshes[4] = {sub_8253B918, sub_8253B348, sub_8253B5C0, sub_8253B918};
  const uint32_t policy = link + 0x18;
  ctx.r3.u64 = policy;
  ctx.r4.u64 = g.view;
  ctx.r5.u64 = L32(base, mesh + 0xE8);
  ctx.r6.u64 = mesh;
  ctx.r7.u64 = pass;
  ctx.r8.u64 = element;
  kMeshes[c.kind](ctx, base);
  ctx.r3.u64 = policy;
  ctx.r4.u64 = mesh;
  rex::runtime::ResolveIndirectFunction(L32(base, L32(base, policy)))(ctx, base);
}

bool Checking() {
  static const bool check = REXCVAR_GET(me3_static_light_check);
  return check;
}
bool Wanted() {
  static const bool on = REXCVAR_GET(me3_static_light) || Checking();
  return on;
}

}  // namespace

bool g_me3_static_light_checking = false;  // the plain test for sub_829C5A40's hook
void Me3StaticLightMesh(uint32_t policy, uint32_t mesh) {
  c.link = policy - 0x18;
  c.mesh = mesh;
}
// Whether the lists of the light pass that starts now are ours, so that nobody has to mask them.
bool Me3StaticLightLive() {
  return Wanted() && !Checking() && renut::gpu::DrawBatchesPossible() && banjo::renut_gpu::Me3AbTargetOn(242);
}
void Me3StaticLightFilterTime(int64_t ns) {
  if (!Wanted()) return;
  g_filter_ns += uint64_t(ns);
  ++g_filter_walks;
}

// The light list k; false: off, nothing done.
bool Me3StaticLightList(PPCContext& ctx, uint8_t* base, int kind, PPCFunc* original) {
  if (!Wanted() || g_me3_static_light_checking) return false;
  const uint32_t list = ctx.r3.u32, view = ctx.r4.u32, visible = ctx.r5.u32;
  if (int32_t(L32(base, list + 4)) <= 0) {
    ctx.r3.u64 = 0;
    return true;
  }
  static Stats early;
  Stats& s = g_ahead.early ? early : g_stats[kind];
  const uint32_t device = L32(base, kDevicePtr), fence = device ? L32(base, device + kFenceTag) : 0;
  const bool check = Checking();
  const auto start = Clock::now();
  if (!fence || L32(base, kInstances) > 1 || !(check ? renut::gpu::DrawBatchesPossible() : Me3StaticLightLive())) {
    if (g_ahead.early) return false;
    const uint64_t draws = g_me2_draws_total.load(std::memory_order_relaxed);
    original(ctx, base);
    s.other_draws += g_me2_draws_total.load(std::memory_order_relaxed) - draws;
    s.other_ns += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count());
    Report(kind);
    return true;
  }
  AheadList(1, kind, list, view, visible);
  const uint32_t samplers = L32(base, kSamplersPtr);
  c.kind = kind;
  c.checking = check;
  c.base = base;
  g.device = device;
  g.view = view;
  g.fence = fence;
  g.samplers = samplers ? L32(base, samplers) : 0;
  g.sampler_bytes = g.samplers ? std::min(L32(base, samplers + 4), kSamplers) * 12 : 0;
  g.counts = &s.out;
  ++s.lists;
  ctx.fpscr.disableFlushMode();
  if (check) {
    g.live = false;
    c.model_link = 0;
    c.ctx = ctx;
    c.ctx.r1.u32 = (ctx.r1.u32 - 0x3000) & ~15u;
    Resync(base);
    S32(g.model, kIndices, 0);
    renut::gpu::DrawBatchHook hook{OnDraw, nullptr};
    renut::gpu::SetDrawBatchHook(&hook);
    g_me3_static_light_checking = true;
    original(ctx, base);
    g_me3_static_light_checking = false;
    renut::gpu::SetDrawBatchHook(nullptr);
    Report(kind);
    return true;
  }
  bool drawn;
  if (!g_ahead.early && HelperTake(ctx, base, kSunList, kind, list, view, visible, {GameSetup, GameMesh, 0x240}, drawn)) {
    ctx.r3.u64 = drawn;
    return true;
  }
  const uint32_t order = L32(base, list), count = L32(base, list + 4), links = L32(base, list + 0xC);
  const uint32_t words = L32(base, visible + 0x10) ? L32(base, visible + 0x10) : visible;
  const uint32_t size = kElement[kind], mesh_at = kMeshAt[kind];
  static me3::SmallLights before;  // an early list: the cut of the last light pass, its own counts
  me3::SmallLights& small = g_ahead.early ? before : me3::g_small_lights;
  if (!g_ahead.early) before = small;
  const bool cut = small.ours;
  const float cam[3] = {LF(base, view + 0x2F0), LF(base, view + 0x2F4), LF(base, view + 0x2F8)};
  const uint32_t sp = ctx.r1.u32;  // the original's stack frame, and Evaluate's
  bool any = false;
  Link k;
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t link = links + L32(base, order + 4 * i) * 0x60;
    const uint32_t compact = L32(base, link), n = L32(base, link + 4), elements = L32(base, link + 0xC);
    bool open = false;
    int link_reason = kFine;
    for (uint32_t e = 0; int32_t(e) < int32_t(n); ++e) {
      if (!(L32(base, words + 4 * L32(base, compact + 8 * e)) & L32(base, compact + 8 * e + 4))) continue;
      const uint32_t element = elements + size * e, mesh = L32(base, element + mesh_at);
      if (cut) {
        ++small.visible;
        if (me3::SmallForLight(base, L32(base, mesh + 0xE8), cam, small.factor, small.max_radius)) {
          ++small.left;
          ++s.small;
          continue;
        }
      }
      if (!any) {  // the list's first draw: most lists have none
        any = true;
        Begin(base);
        Resync(base);
        if (g_ahead.early) S32(g.model, kIndices, 0);
        ctx.r1.u32 = sp - 0x240;
        S32(base, ctx.r1.u32, sp);
      }
      if (!open) {
        open = true;
        ++s.links;
        HelperOpened(L32(base, order + 4 * i));
        link_reason = ReadLink(ctx, base, link, k);
        const int setup_reason = link_reason != kFine ? link_reason : ReadSetup(ctx, base, k);
        if (setup_reason == kFine) {
          s.evaluated += Evaluate(ctx, base, k.proxy, k.p, true);
          s.evaluated += Evaluate(ctx, base, k.proxy, k.s, false);
          Setup(base, k);
        } else if (g_ahead.early) {
          g_ahead.broken = true;
          return true;
        } else {
          ++(link_reason != kFine ? s.game_links : s.game_setups)[setup_reason];
          Flush(base);
          GameSetup(ctx, base, link);
          if (link_reason == kFine) Resync(base);
        }
      }
      ++s.meshes;
      const int reason = link_reason != kFine ? link_reason : ReadMesh(base, mesh);
      if (reason != kFine) {
        ++s.game_meshes[reason];
        if (g_ahead.early) {
          g_ahead.broken = true;
          return true;
        }
        if (link_reason == kFine) Flush(base);
        GameMesh(ctx, base, link, mesh, element, 0);
        if (link_reason == kTwoPass) GameMesh(ctx, base, link, mesh, element, 1);
        if (link_reason == kFine) Resync(base);
        continue;
      }
      PutMesh(base, k, mesh, element);
      QueueArgs(base, DrawArgs(base, mesh));
    }
    if (open && link_reason != kFine) Resync(base);
  }
  if (g_ahead.early) return true;
  if (any) Flush(base, true);
  AheadListEnd();
  ctx.r1.u32 = sp;
  ctx.r3.u64 = any ? 1 : 0;
  s.ns += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count());
  Report(kind);
  return true;
}
