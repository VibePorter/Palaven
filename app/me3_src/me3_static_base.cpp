// ME3 (2026-12-23): stage 3 of our own renderer for the static world: the main colour pass (me3_static_base; design and results:
// work/me3_perf_map/static_renderer_design_1223.md, the shared part: me3_static_engine.h).
//
// UE3's three static mesh lists of the base pass (r3 list, r4 view, r5 visibility bitmap; links of 0x60 bytes, elements of 0x90):
//   kind 0  sub_829D5448  light maps in vertices     setup sub_829DEFF8, per mesh sub_829DF3E8
//   kind 1  sub_829D4ED8  light maps in textures     setup sub_829DE248, per mesh sub_829DE640
//   kind 2  sub_829D5278  the same, a second scale   setup sub_829DEA28, per mesh sub_829DEE20
// What a mesh sends: me3_base_batch.cpp's note. What a link's setup sends, in the game's order (S = [policy+0x14] the vertex
// shader, P = [policy+0x18] the pixel shader, the material proxy [policy+8]):
//   the vertex factory's shared values ([S+0x5C], virtual +0xC); the material's vertex values sub_82923400 (S+0x64); fog
//   sub_829C6CD0 (S+0x94); sub_8252AAE0 (S+0xAE); the material's pixel values, textures and view matrices sub_82921FC8 (as
//   me3_native_material.cpp); an unlit colour's constant; the blend state sub_82B64AB0; streams sub_828D6CC8; the shaders.
// A material whose expressions are not evaluated this frame is evaluated by the game's own functions with an empty parameter
// list: they fill the proxy and touch no device.
// A link's setup and its meshes are judged apart: a setup we do not know runs the game's code and its meshes are still ours.
//
// me3_static_base_check: the game draws everything; at each of its draws the model is compared with the real device.
#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/ppc.h>

#include <chrono>
#include <string>

#include <fmt/format.h>

#include "me3_static_check.h"
#include "me3_static_helper.h"
#include "me3_static_material.h"

extern std::atomic<uint64_t> g_sa2_game_frames;
namespace banjo::renut_gpu {
bool Me3AbTargetOn(int target);  // 241
}

REX_EXTERN(sub_829DEFF8);
REX_EXTERN(sub_829DF3E8);
REX_EXTERN(sub_829DE248);
REX_EXTERN(sub_829DE640);
REX_EXTERN(sub_829DEA28);
REX_EXTERN(sub_829DEE20);

REXCVAR_DEFINE_BOOL(me3_static_base, false, "ME3/Renderer",
                    "Main colour pass: static meshes drawn by our own code, without the game's per link and per mesh code (the "
                    "same device bytes). Takes the place of me3_base_batch*. A/B 241. '[static-base]' lines every 10 s")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_static_base_check, false, "ME3/Diagnostics",
                    "me3_static_base: the game draws everything and our device bytes are compared with its own at each draw")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_BOOL(me3_static_base_game_setups, false, "ME3/Diagnostics",
                    "me3_static_base: every link's setup by the game's code, the meshes by ours (tests the hand-over between the two)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace {

using namespace me3_static;
using renut::gpu::BatchDraw;
using renut::gpu::BatchFollowers;
using Clock = std::chrono::steady_clock;

struct {
  int kind = 0;
  bool checking = false;
  uint32_t blend = 0;  // the state the model has; 0: not known
  uint8_t* base = nullptr;
  uint32_t link = 0, mesh = 0, model_link = 0, element_at = 0;
  int link_reason = kFine, setup_reason = kFine;
  PPCContext ctx;  // the check's own, for the game's queries
} c;

#include "me3_static_base.inc"

struct Stats : Checked {
  uint64_t frame0 = 0, links = 0, meshes = 0, evaluated = 0;
  Counts out;
  uint64_t game_links[kReasons] = {}, game_setups[kReasons] = {}, game_meshes[kReasons] = {};
  uint64_t ns = 0, other_draws = 0, other_ns = 0;
  Clock::time_point since{};
} g_stats[3];

// ---- the check ----
uint32_t FindElement(const uint8_t* base, uint32_t link, uint32_t mesh) {
  const uint32_t n = L32(base, link + 4), elements = L32(base, link + 0xC);
  for (uint32_t i = 0; i < n; ++i, ++c.element_at) {  // on from the last one
    if (c.element_at >= n) c.element_at = 0;
    if (L32(base, elements + 0x90 * c.element_at + 0x80) == mesh) return elements + 0x90 * c.element_at++;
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
    k.streams = false;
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
  const int reason = c.link_reason != kFine ? c.link_reason : !element ? kNoLightMap : ReadMesh(base, k, c.mesh, element);
  if (reason != kFine || c.setup_reason != kFine) {  // the first mesh of a setup we leave to the game stands for the rest
    if (reason != kFine) ++s.game_meshes[reason];
    Resync(base);
    c.blend = 0;
    S32(g.model, kIndices, 0);
    if (reason != kFine) return;
    c.setup_reason = kFine;
  }
  PutMesh(base, k, c.mesh, element);
  if (CompareDraw("static-base", base, c.kind, c.link, c.mesh, call, DrawArgs(base, c.mesh), s)) c.blend = 0;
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
  REXLOG_INFO("[static-base] {}{}: a frame {:.1f} links, {:.1f} meshes, {:.1f} evaluated, {:.1f} queue items, {:.1f} patches of {:.0f} bytes, {:.3f} us a "
              "mesh (without it {:.3f} us, {} meshes); left to the game: links{}; setups{}; meshes{}", c.checking ? "check, " : "", kKindName[kind],
              double(s.links) / f, double(s.meshes) / f, double(s.evaluated) / f, double(s.out.items) / f, double(s.out.patches) / f,
              double(s.out.bytes) / f, double(s.ns) / 1000.0 / double(std::max<uint64_t>(s.meshes, 1)),
              double(s.other_ns) / 1000.0 / double(std::max<uint64_t>(s.other_draws, 1)), s.other_draws, links.empty() ? " 0" : links,
              setups.empty() ? " 0" : setups, meshes.empty() ? " 0" : meshes);
  if (c.checking) ReportChecked("static-base", kKindName[kind], s);
  s = {};
  s.since = now;
  s.frame0 = frame;
}

// ---- the game's code ----
void GameSetup(PPCContext& ctx, uint8_t* base, uint32_t link) {
  ctx.r3.u64 = link + 0x18;
  ctx.r4.u64 = g.view;
  ctx.r5.u64 = link + 0x40;
  (c.kind == 2 ? sub_829DEA28 : c.kind ? sub_829DE248 : sub_829DEFF8)(ctx, base);
}
void GameMesh(PPCContext& ctx, uint8_t* base, uint32_t link, uint32_t mesh, uint32_t element, uint32_t pass) {
  const uint32_t policy = link + 0x18;
  ctx.r3.u64 = policy;
  ctx.r4.u64 = g.view;
  ctx.r5.u64 = L32(base, mesh + 0xE8);
  ctx.r6.u64 = mesh;
  ctx.r7.u64 = pass;
  ctx.r8.u64 = element;
  (c.kind == 2 ? sub_829DEE20 : c.kind ? sub_829DE640 : sub_829DF3E8)(ctx, base);
  ctx.r3.u64 = policy;
  ctx.r4.u64 = mesh;
  rex::runtime::ResolveIndirectFunction(L32(base, L32(base, policy)))(ctx, base);
}

}  // namespace

bool g_me3_static_base_checking = false;  // the plain test for sub_829C5A40's hook
void Me3StaticBaseMesh(uint32_t policy, uint32_t mesh) {
  c.link = policy - 0x18;
  c.mesh = mesh;
}
void Me3StaticBaseOtherTime(int kind, int64_t ns, uint64_t draws) {
  g_stats[kind].other_draws += draws;
  g_stats[kind].other_ns += uint64_t(ns);
}

// The list of this kind; false: off, nothing done.
bool Me3StaticBaseList(PPCContext& ctx, uint8_t* base, int kind, PPCFunc* original) {
  static const bool check = REXCVAR_GET(me3_static_base_check), on = REXCVAR_GET(me3_static_base) || check;
  if (!on || g_me3_static_base_checking || !renut::gpu::DrawBatchesPossible() || !banjo::renut_gpu::Me3AbTargetOn(241)) return false;
  const uint32_t list = ctx.r3.u32, view = ctx.r4.u32, visible = ctx.r5.u32;
  const uint32_t device = L32(base, kDevicePtr);
  if (!device || L32(base, kInstances) > 1) return false;
  const uint32_t fence = L32(base, device + kFenceTag);
  if (!fence) return false;
  const uint32_t samplers = L32(base, kSamplersPtr);
  static Stats early;
  Stats& s = g_ahead.early ? early : g_stats[kind];
  AheadList(0, kind, list, view, visible);
  c.kind = kind;
  c.checking = check;
  c.blend = 0;
  c.base = base;
  g.device = device;
  g.view = view;
  g.fence = fence;
  g.samplers = samplers ? L32(base, samplers) : 0;
  g.sampler_bytes = g.samplers ? std::min(L32(base, samplers + 4), kSamplers) * 12 : 0;
  g.counts = &s.out;
  ctx.fpscr.disableFlushMode();
  const auto start = Clock::now();
  if (check) {
    g.live = false;
    c.model_link = 0;
    c.ctx = ctx;
    c.ctx.r1.u32 = (ctx.r1.u32 - 0x3000) & ~15u;
    Resync(base);
    S32(g.model, kIndices, 0);
    renut::gpu::DrawBatchHook hook{OnDraw, nullptr};
    renut::gpu::SetDrawBatchHook(&hook);
    g_me3_static_base_checking = true;
    original(ctx, base);
    g_me3_static_base_checking = false;
    renut::gpu::SetDrawBatchHook(nullptr);
    Report(kind);
    return true;
  }
  const uint32_t order = L32(base, list), count = L32(base, list + 4), links = L32(base, list + 0xC);
  const uint32_t words = L32(base, visible + 0x10) ? L32(base, visible + 0x10) : visible;
  bool drawn;
  if (!g_ahead.early && HelperTake(ctx, base, kMainList, kind, list, view, visible, {GameSetup, GameMesh, 0x240}, drawn)) {
    ctx.r3.u64 = drawn;
    return true;
  }
  Begin(base);
  Resync(base);
  if (g_ahead.early) S32(g.model, kIndices, 0);
  const uint32_t sp = ctx.r1.u32;  // the original's stack frame, and Evaluate's
  ctx.r1.u32 = sp - 0x240;
  S32(base, ctx.r1.u32, sp);
  bool any = false;
  Link k;
  for (uint32_t i = 0; int32_t(i) < int32_t(count); ++i) {
    const uint32_t link = links + L32(base, order + 4 * i) * 0x60;
    const uint32_t compact = L32(base, link), n = L32(base, link + 4), elements = L32(base, link + 0xC);
    bool open = false;
    int link_reason = kFine;
    for (uint32_t e = 0; int32_t(e) < int32_t(n); ++e) {
      if (!(L32(base, words + 4 * L32(base, compact + 8 * e)) & L32(base, compact + 8 * e + 4))) continue;
      const uint32_t element = elements + 0x90 * e, mesh = L32(base, element + 0x80);
      if (!open) {
        open = any = true;
        ++s.links;
        HelperOpened(L32(base, order + 4 * i));
        k.streams = false;
        link_reason = ReadLink(ctx, base, link, k);
        const int setup_reason = link_reason != kFine ? link_reason : ReadSetup(ctx, base, k);
        if (setup_reason == kFine) {
          s.evaluated += Evaluate(ctx, base, k.proxy, k.s, false);
          s.evaluated += Evaluate(ctx, base, k.proxy, k.p, true);
          Setup(base, k);
        } else if (g_ahead.early) {
          g_ahead.broken = true;
          return true;
        } else {
          ++(link_reason != kFine ? s.game_links : s.game_setups)[setup_reason];
          Flush(base);
          GameSetup(ctx, base, link);
          if (link_reason == kFine) Resync(base);
          c.blend = 0;
        }
      }
      ++s.meshes;
      const int reason = link_reason != kFine ? link_reason : ReadMesh(base, k, mesh, element);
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
  Flush(base, true);
  AheadListEnd();
  ctx.r1.u32 = sp;
  ctx.r3.u64 = any ? 1 : 0;
  s.ns += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count());
  Report(kind);
  return true;
}
