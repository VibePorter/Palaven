// Mass Effect 3 - UE3 render-thread speed hooks ported from ME2 (2026-12-13; mapping in work/me3_perf_map, render.md
// and cull.md; every offset below was re-read from the TU6 disassembly).
//
// 1. Relink (port of me2_relink.cpp). UpdateTransformCommand::Execute sub_829F1650 (vtable 0x823055B0 +8; the enqueue
//    sub_829F13F0 also calls it directly): RemoveFromScene sub_829EF8A8, sub_829F3908(prim, 0), LocalToWorld (64 B, lvx
//    from cmd+0x10) -> proxy+0x20, determinant cmd+0x6C -> proxy+0x60, proxy vtable +0x44, bounds (7 words) cmd+0x50 ->
//    prim+0x34, AddToScene sub_829EF1B8 (every light of the scene tested again), returns 0x80 (the command's size).
//    prim = [cmd+0x70], proxy = [prim+4]. An update that would write exactly the values already there is skipped
//    (ME2 console: 78 % of updates were such no-ops, re-link 2.88 -> 0.43 ms a frame).
//
// 2. Small-light cut (port of me2_cull_distance.cpp's me2_light_small_factor). sub_829EA728(renderer r3, light r4, DPG
//    r5) draws one light for every view (renderer +0x50 data / +0x54 count, stride 0xFE0):
//    - dynamic primitives: view+0x788 VisibleLightInfos, + light Id ([light+0x128]) * 0x9C + DPG * 0x1C, TArrays at +4
//      and +0x10 of FPrimitiveSceneInfo* (proxy [PSI+4] vtable +0xC / +0x20). Small ones are taken out of the arrays
//      for the call and put back after it (as in ME2).
//    - static meshes: light vtable +0x38 (light, DPG) returns the light's draw-list info, light + K + DPG * 0x244
//      (getters sub_825A87A0 K 0x340, sub_82528968 K 0x324: mulli r11,r4,0x244 / add r11,r11,r3 / addi r3,r11,K /
//      blr; decoded at run time, other getters leave the light alone). Info vtable [0] (sub_82534BC8 / 825D95B8 /
//      825D5EC0 / 825A89B0) draws lists info + 4 + 144 * k + 72 * set, k = 0..3, set 0 with the view's map +0x4F0 and
//      set 1 with +0x598. A list (TStaticMeshDrawList): +0 / +4 the draw order (int32 link indices), +12 the links,
//      96 bytes each: +0 / +4 elements {word index, bit mask} (8 bytes), +12 mesh refs parallel to them (list 0 and 3:
//      12 bytes, FStaticMesh* at +4; list 1: 24 bytes, +16; list 2: 36 bytes, +28 - the same in all 16 DrawVisible
//      functions of the four info types), FStaticMesh +0xE8 the PSI.
//      A map: words at [map+0x10], or inline at map+0 when that is 0. The bits of small visible meshes are cleared for
//      the call and set back after it: no other pass sees a change.
//    "Small": bounds radius (PSI+0x4C, origin +0x34) up to me3_light_small_max_radius and radius x factor below the
//    distance from the view's ViewOrigin (view+0x2F0). ME2 (2026-11-01, A/B): factor 25 = +6.6 % fps, +9.5 % in heavy
//    scenes; nearly all of it from the static light draws.
//
// 3. Size rule at Umbra's draw-distance test (ME2's me2_cull_small_factor / umbra_size, merged: ME3 has one test).
//    sub_82AC3E90(r4 compact, f1 squared box distance) is called per object Umbra finds visible; it compares f1 with
//    min(compact+0x30 MaxDrawDistanceSquared, renderer+0xC4) first. For a static primitive ([[compact+0] + 0x14]
//    StaticMeshes.Num > 0) with radius (compact+0x28) up to me3_cull_small_max_radius, +0x30 is lowered to
//    max((radius x factor)^2, min_distance^2) for the call and restored after it, so the game's own draw-distance path
//    (its fade gate included) does the cut. Dynamic primitives are never cut (ME2: NPCs vanished).
//
// The light / primitive test sub_829EBFB8 (ME2's me2_light_test) is not ported: it is below 0.3 % of the render thread
// in the stage 2a profile (work/console_runs/s2a_1213), and the relink skip removes most of its calls.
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
#include <iterator>
#include <string>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "me3_small_lights.h"

REXCVAR_DECLARE(bool, me3_light_shadow_count);
REXCVAR_DEFINE_BOOL(me3_relink_skip_same, true, "ME3",
                    "Skip a primitive transform update (remove from and add to the scene, every light tested again) "
                    "whose transform, determinant and bounds equal the primitive's current ones")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_relink_diag, false, "ME3/Diagnostics",
                    "'[relink]' lines every 10 s: transform updates a frame, their time, how many change nothing")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_INT32(me3_light_small_factor, 25, "ME3",
                     "UE3's dynamic-light passes leave out primitives smaller on screen than 1/factor of their distance "
                     "(radius x factor < distance), dynamic and static alike; 0 = off")
    .range(0, 1000)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(me3_light_small_max_radius, 512, "ME3",
                     "me3_light_small_factor: only primitives with a bounds radius up to this (Unreal units)")
    .range(1, 100000)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_light_small_static, true, "ME3",
                    "me3_light_small_factor also leaves small static meshes out of the light's draw lists (where "
                    "nearly all of ME2's gain came from)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_light_small_dynamic, false, "ME3",
                    "me3_light_small_factor also leaves small moving primitives out. Off since 2026-12-24: it saved 1.4-3.6 draws a "
                    "frame and took the only light from the galaxy map's planets (black)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(me3_light_small_ab_s, 0, "ME3",
                     "A/B: me3_light_small_factor on and off in turn every this many seconds; 0 = always on")
    .range(0, 3600)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_INT32(me3_cull_small_factor, 100, "ME3",
                     "Static primitives are not drawn beyond radius x factor (and beyond me3_cull_small_min_distance), "
                     "through the game's own draw-distance test; 0 = off")
    .range(0, 100000)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(me3_cull_small_max_radius, 256, "ME3",
                     "me3_cull_small_factor: only primitives with a bounds radius up to this (Unreal units)")
    .range(1, 100000)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(me3_cull_small_min_distance, 2000, "ME3",
                     "me3_cull_small_factor: nothing is cut nearer than this (Unreal units)")
    .range(0, 1000000)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(me3_cull_small_ab_s, 0, "ME3",
                     "A/B: me3_cull_small_factor on and off in turn every this many seconds; 0 = always on")
    .range(0, 3600)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

extern std::atomic<uint64_t> g_sa2_game_frames;  // me3_hooks.cpp: counted at each Swap

REX_EXTERN(__imp__sub_829F1650);
REX_EXTERN(__imp__sub_829EA728);
REX_EXTERN(__imp__sub_82AC3E90);

namespace {

inline bool GuestOk(uint32_t va) { return va >= 0x10000u && va < 0xF0000000u; }
inline uint32_t L32(const uint8_t* base, uint32_t va) {
  uint32_t v;
  std::memcpy(&v, base + va, 4);
  return __builtin_bswap32(v);
}
inline void S32(uint8_t* base, uint32_t va, uint32_t v) {
  v = __builtin_bswap32(v);
  std::memcpy(base + va, &v, 4);
}
inline float LF(const uint8_t* base, uint32_t va) {
  const uint32_t b = L32(base, va);
  float f;
  std::memcpy(&f, &b, 4);
  return f;
}
inline uint32_t FBits(float f) {
  uint32_t b;
  std::memcpy(&b, &f, 4);
  return b;
}

// On in this second of an A/B cycle (ab_s 0: always).
bool AbOn(int32_t ab_s, std::chrono::steady_clock::time_point start) {
  if (ab_s <= 0) return true;
  const auto s = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - start).count();
  return ((s / ab_s) & 1) == 0;
}

uint64_t Frames() { return g_sa2_game_frames.load(std::memory_order_relaxed); }

// ---------------------------------------------------------------------------------------------------------------------
// 1. Relink
struct RelinkWindow {
  uint64_t n = 0, same = 0, skipped = 0, ns = 0, same_xform_only = 0, frames0 = 0;
  std::chrono::steady_clock::time_point start{};
} g_rl;
bool g_rl_logged_layout = false;

void RelinkReport(std::chrono::steady_clock::time_point now) {
  const double f = double(std::max<uint64_t>(1, Frames() - g_rl.frames0));
  const double n = double(std::max<uint64_t>(1, g_rl.n));
  const uint64_t run = g_rl.n - g_rl.skipped;
  REXLOG_INFO("[relink] 10 s: {:.1f} primitive transform updates a frame, {:.1f} % change nothing (transform + bounds "
              "the same), {:.1f} % only the bounds changed; {:.1f} a frame skipped; the {:.1f} run a frame took "
              "{:.1f} us each = {:.2f} ms a frame",
              g_rl.n / f, 100.0 * g_rl.same / n, 100.0 * g_rl.same_xform_only / n, g_rl.skipped / f, run / f,
              run ? double(g_rl.ns) / 1e3 / double(run) : 0.0, double(g_rl.ns) / 1e6 / f);
  g_rl = RelinkWindow{};
  g_rl.start = now;
  g_rl.frames0 = Frames();
}

}  // namespace

REX_HOOK_RAW(sub_829F1650) {
  static const bool diag = REXCVAR_GET(me3_relink_diag);
  static const bool skip = REXCVAR_GET(me3_relink_skip_same);
  if (!diag && !skip) {
    __imp__sub_829F1650(ctx, base);
    return;
  }
  const uint32_t cmd = ctx.r3.u32;
  const uint32_t prim = GuestOk(cmd) ? L32(base, cmd + 0x70) : 0;
  const uint32_t proxy = GuestOk(prim) ? L32(base, prim + 4) : 0;
  if (!GuestOk(prim) || !GuestOk(proxy)) {
    __imp__sub_829F1650(ctx, base);
    return;
  }
  // The matrix is read with lvx128 (the low 4 bits of the address ignored) and stored with stvx128: compare what the
  // game itself would copy.
  const uint32_t src = (cmd + 0x10) & ~15u, dst = (proxy + 0x20) & ~15u;
  const bool xform_same = std::memcmp(base + src, base + dst, 64) == 0 &&
                          std::memcmp(base + cmd + 0x6C, base + proxy + 0x60, 4) == 0;
  const bool same = xform_same && std::memcmp(base + cmd + 0x50, base + prim + 0x34, 28) == 0;
  if (diag && !g_rl_logged_layout) {
    g_rl_logged_layout = true;
    REXLOG_INFO("[relink] first update: command {:08X} (16-aligned: {}), primitive {:08X}, proxy {:08X} vtable {:08X}, "
                "same {}", cmd, (cmd & 15) == 0 ? "yes" : "NO", prim, proxy, L32(base, proxy), same ? "yes" : "no");
  }
  if (same && skip) {
    ctx.r3.u64 = 0x80;  // the command's size, as the original returns (829F16F8 li r3,0x80)
    if (diag) ++g_rl.skipped;
  } else {
    const auto t0 = diag ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    __imp__sub_829F1650(ctx, base);
    if (diag)
      g_rl.ns += uint64_t(
          std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
  }
  if (!diag) return;
  ++g_rl.n;
  if (same) ++g_rl.same;
  else if (xform_same) ++g_rl.same_xform_only;
  const auto now = std::chrono::steady_clock::now();
  if (g_rl.start == std::chrono::steady_clock::time_point{}) {
    g_rl.start = now;
    g_rl.frames0 = Frames();
  } else if (now - g_rl.start >= std::chrono::seconds(10)) {
    RelinkReport(now);
  }
}

// ---------------------------------------------------------------------------------------------------------------------
// 2. Small-light cut
me3::SmallLights me3::g_small_lights;
namespace me3_static {
void HelperReadsDone();  // me3_static_helper.cpp
}
bool Me3StaticLightLive();                    // me3_static_light.cpp: our own sunlight pass makes the test itself
void Me3StaticLightFilterTime(int64_t ns);  // what the walk below costs that pass's lists

namespace {

struct LightSettings {
  int32_t factor = 0;
  float max_radius = 0;
  bool statics = false;
  bool dynamics = false;
  int32_t ab_s = 0;
  std::chrono::steady_clock::time_point start{};
};
const LightSettings& LightCfg() {
  static const LightSettings s = [] {
    LightSettings v;
    v.factor = REXCVAR_GET(me3_light_small_factor);
    v.max_radius = float(REXCVAR_GET(me3_light_small_max_radius));
    v.statics = REXCVAR_GET(me3_light_small_static);
    v.dynamics = REXCVAR_GET(me3_light_small_dynamic);
    v.ab_s = REXCVAR_GET(me3_light_small_ab_s);
    v.start = std::chrono::steady_clock::now();
    REXLOG_INFO("[light-cull] me3_light_small_factor {} (max radius {:.0f}, static meshes {}, A/B {} s)", v.factor,
                v.max_radius, v.statics ? "on" : "off", v.ab_s);
    return v;
  }();
  return s;
}

// ME3 (2026-12-22), me3_light_shadow_count: what grouping (as me3_base_batch) could win at most, by info kind and list.
struct LinkCount {
  uint64_t links = 0, meshes = 0, followers = 0;  // links with a visible mesh; followers: all but the first of a link
};
LinkCount g_link_count[4][4];

struct LightStats {
  uint64_t passes = 0, dyn_kept = 0, dyn_left = 0, st_visible = 0, st_left = 0, st_elements = 0;
  uint64_t no_getter = 0, bad_info = 0, frames0 = 0;
  std::chrono::steady_clock::time_point start{};
} g_ls;

// Light vtable -> the K of its draw-list info getter (light + K + DPG * 0x244), or -1 (not that getter).
std::vector<std::pair<uint32_t, int32_t>> g_getters;
const uint32_t kInfoDispatch[] = {0x82534BC8u, 0x825D95B8u, 0x825D5EC0u, 0x825A89B0u};

int32_t GetterK(const uint8_t* base, uint32_t vtbl) {
  for (const auto& g : g_getters)
    if (g.first == vtbl) return g.second;
  int32_t k = -1;
  const uint32_t fn = GuestOk(vtbl) ? L32(base, vtbl + 0x38) : 0;
  if (GuestOk(fn) && L32(base, fn) == 0x1D640244u && L32(base, fn + 4) == 0x7D6B1A14u &&
      (L32(base, fn + 8) & 0xFFFF0000u) == 0x386B0000u && L32(base, fn + 12) == 0x4E800020u)
    k = int32_t(int16_t(L32(base, fn + 8) & 0xFFFFu));
  g_getters.emplace_back(vtbl, k);
  REXLOG_INFO("[light-cull] light vtable {:08X}: draw-list getter {:08X} {}", vtbl, fn,
              k >= 0 ? fmt::format("= light + 0x{:X} + DPG * 0x244", k)
                     : std::string("not recognised (its static meshes are left alone)"));
  return k;
}

using me3::SmallForLight;

struct ListSave {
  uint32_t array_va = 0;
  std::vector<uint32_t> items;
};
struct BitSave {
  uint32_t word_va, mask;
};
thread_local std::vector<ListSave> t_lists;
thread_local std::vector<BitSave> t_bits;

void LightReport(bool on) {
  const auto now = std::chrono::steady_clock::now();
  if (g_ls.start == std::chrono::steady_clock::time_point{}) {
    g_ls.start = now;
    g_ls.frames0 = Frames();
    return;
  }
  if (now - g_ls.start < std::chrono::seconds(10)) return;
  const double f = double(std::max<uint64_t>(1, Frames() - g_ls.frames0));
  const auto pct = [](uint64_t a, uint64_t b) { return b ? 100.0 * double(a) / double(b) : 0.0; };
  REXLOG_INFO("[light-cull] 10 s: {:.1f} light passes a frame; dynamic primitives {:.1f} lit / {:.1f} left out a frame "
              "({:.0f} %); static meshes {:.1f} visible in the lights' lists / {:.1f} left out a frame ({:.0f} %), "
              "{:.0f} list elements walked a frame; {} passes of lights with an unknown getter, {} unreadable infos; "
              "cut {}",
              g_ls.passes / f, g_ls.dyn_kept / f, g_ls.dyn_left / f, pct(g_ls.dyn_left, g_ls.dyn_kept + g_ls.dyn_left),
              g_ls.st_visible / f, g_ls.st_left / f, pct(g_ls.st_left, g_ls.st_visible), g_ls.st_elements / f,
              g_ls.no_getter, g_ls.bad_info, on ? "on" : "off (A/B)");
  for (int kind = 0; REXCVAR_GET(me3_light_shadow_count) && kind < 4; ++kind)
    for (int k = 0; k < 4; ++k) {
      const LinkCount& c = g_link_count[kind][k];
      if (c.links)
        REXLOG_INFO("[light-links] kind {:08X} list {}: a frame {:.1f} links, {:.1f} meshes, {:.1f} could follow another at "
                    "most = {:.1f} %",
                    kInfoDispatch[kind], k, double(c.links) / f, double(c.meshes) / f, double(c.followers) / f,
                    pct(c.followers, c.meshes));
      g_link_count[kind][k] = {};
    }
  g_ls = LightStats{};
  g_ls.start = now;
  g_ls.frames0 = Frames();
}

// Clears the bits of the small visible static meshes of one light's draw lists in one view's two maps.
void MaskStatic(uint8_t* base, uint32_t info, uint32_t view, const float cam[3], float factor, float max_radius,
                size_t kind) {
  for (uint32_t set = 0; set < 2; ++set) {
    const uint32_t map = view + (set ? 0x598u : 0x4F0u);
    const uint32_t heap = L32(base, map + 0x10);
    const uint32_t words = heap ? heap : map;
    if (!GuestOk(words)) continue;
    for (uint32_t k = 0; k < 4; ++k) {
      const uint32_t list = info + 4 + 144 * k + 72 * set;
      // Mesh ref stride / FStaticMesh* offset by list (all 16 DrawVisible functions read, 2026-12-13: list 2 is 36 / 28;
      // build 30 used 24 / 16 for it and faulted on the console reading a "mesh" at 0x3EF00000).
      static constexpr uint32_t kRefStride[4] = {12, 24, 36, 12}, kRefMesh[4] = {4, 16, 28, 4};
      const uint32_t ref_stride = kRefStride[k], ref_mesh = kRefMesh[k];
      const uint32_t order = L32(base, list), links = L32(base, list + 12);
      const int32_t n = int32_t(L32(base, list + 4));
      if (n <= 0) continue;
      if (n > 65536 || !GuestOk(order) || !GuestOk(links)) {
        ++g_ls.bad_info;
        continue;
      }
      for (int32_t o = 0; o < n; ++o) {
        const uint32_t link = links + L32(base, order + 4 * uint32_t(o)) * 96u;
        const uint32_t els = L32(base, link), refs = L32(base, link + 12);
        const int32_t ne = int32_t(L32(base, link + 4));
        if (ne <= 0) continue;
        if (ne > 65536 || !GuestOk(els) || !GuestOk(refs)) {
          ++g_ls.bad_info;
          continue;
        }
        g_ls.st_elements += uint64_t(ne);
        uint32_t drawn = 0;
        for (int32_t i = 0; i < ne; ++i) {
          const uint32_t e = els + 8 * uint32_t(i);
          const uint32_t wva = words + L32(base, e) * 4u, mask = L32(base, e + 4);
          if (!GuestOk(wva) || !(L32(base, wva) & mask)) continue;
          ++g_ls.st_visible;
          const uint32_t mesh = L32(base, refs + ref_stride * uint32_t(i) + ref_mesh);
          if (!GuestOk(mesh) || !SmallForLight(base, L32(base, mesh + 0xE8), cam, factor, max_radius)) {
            ++drawn;
            continue;
          }
          S32(base, wva, L32(base, wva) & ~mask);
          t_bits.push_back({wva, mask});
          ++g_ls.st_left;
        }
        if (drawn) {
          LinkCount& c = g_link_count[kind][k];
          ++c.links;
          c.meshes += drawn;
          c.followers += drawn - 1;
        }
      }
    }
  }
}

}  // namespace

REX_HOOK_RAW(sub_829EA728) {
  me3::g_small_lights.light = ctx.r4.u32;
  const LightSettings& cfg = LightCfg();
  if (cfg.factor <= 0) {
    __imp__sub_829EA728(ctx, base);
    return;
  }
  const bool on = AbOn(cfg.ab_s, cfg.start);
  LightReport(on);
  const uint32_t renderer = ctx.r3.u32, light = ctx.r4.u32, dpg = ctx.r5.u32;
  if (!on || !GuestOk(renderer) || !GuestOk(light) || dpg > 4) {
    __imp__sub_829EA728(ctx, base);
    return;
  }
  ++g_ls.passes;
  const float factor = float(cfg.factor);
  const int32_t views = int32_t(L32(base, renderer + 0x54));
  const uint32_t view_data = L32(base, renderer + 0x50);
  const uint32_t id = L32(base, light + 0x128);
  int32_t getter_k = -1;
  if (cfg.statics) {
    getter_k = GetterK(base, L32(base, light));
    if (getter_k < 0) ++g_ls.no_getter;
  }
  uint32_t info = 0;
  size_t kind = 0;
  if (getter_k >= 0) {
    info = light + uint32_t(getter_k) + dpg * 0x244u;
    const uint32_t ivt = L32(base, info);
    const uint32_t disp = GuestOk(ivt) ? L32(base, ivt) : 0;
    kind = size_t(std::find(std::begin(kInfoDispatch), std::end(kInfoDispatch), disp) - std::begin(kInfoDispatch));
    if (kind == std::size(kInfoDispatch)) {
      ++g_ls.bad_info;
      info = 0;
    }
  }
  t_lists.clear();
  t_bits.clear();
  const bool sun = info && kind == 0, ours = sun && Me3StaticLightLive();
  if (!ours) me3_static::HelperReadsDone();  // the visibility bits are masked below
  for (int32_t v = 0; v < views && v < 4 && GuestOk(view_data); ++v) {
    const uint32_t view = view_data + uint32_t(v) * 0xFE0u;
    const float cam[3] = {LF(base, view + 0x2F0), LF(base, view + 0x2F4), LF(base, view + 0x2F8)};
    // Dynamic primitives.
    const uint32_t infos = L32(base, view + 0x788);
    if (cfg.dynamics && GuestOk(infos) && id < 4096) {
      const uint32_t block = infos + id * 0x9Cu + dpg * 0x1Cu;
      for (const uint32_t list : {block + 4u, block + 0x10u}) {
        const uint32_t data = L32(base, list);
        const int32_t count = int32_t(L32(base, list + 4));
        if (!GuestOk(data) || count <= 0 || count > 8192) continue;
        ListSave save;
        save.array_va = list;
        save.items.resize(size_t(count));
        for (int32_t i = 0; i < count; ++i) save.items[size_t(i)] = L32(base, data + 4 * uint32_t(i));
        uint32_t kept = 0;
        for (int32_t i = 0; i < count; ++i) {
          const uint32_t psi = save.items[size_t(i)];
          if (SmallForLight(base, psi, cam, factor, cfg.max_radius)) {
            ++g_ls.dyn_left;
          } else {
            S32(base, data + 4 * kept, psi);
            ++kept;
            ++g_ls.dyn_kept;
          }
        }
        if (kept != uint32_t(count)) {
          S32(base, list + 4, kept);
          t_lists.push_back(std::move(save));
        }
      }
    }
    // Static meshes.
    if (info && !ours) {
      const auto start = sun ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
      MaskStatic(base, info, view, cam, factor, cfg.max_radius, kind);
      if (sun) Me3StaticLightFilterTime(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
    }
  }
  me3::SmallLights& small = me3::g_small_lights;
  small = {ours, factor, cfg.max_radius, 0, 0, light};
  __imp__sub_829EA728(ctx, base);
  small.ours = false;
  g_ls.st_visible += small.visible;
  g_ls.st_left += small.left;
  for (const ListSave& s : t_lists) {
    const uint32_t data = L32(base, s.array_va);
    for (size_t i = 0; i < s.items.size(); ++i) S32(base, data + 4 * uint32_t(i), s.items[i]);
    S32(base, s.array_va + 4, uint32_t(s.items.size()));
  }
  for (const BitSave& b : t_bits) S32(base, b.word_va, L32(base, b.word_va) | b.mask);
  t_lists.clear();
  t_bits.clear();
}

// ---------------------------------------------------------------------------------------------------------------------
// 3. Size rule at Umbra's draw-distance test
namespace {
struct CullSettings {
  int32_t factor = 0;
  float max_radius = 0, min_distance = 0;
  int32_t ab_s = 0;
  std::chrono::steady_clock::time_point start{};
};
const CullSettings& CullCfg() {
  static const CullSettings s = [] {
    CullSettings v;
    v.factor = REXCVAR_GET(me3_cull_small_factor);
    v.max_radius = float(REXCVAR_GET(me3_cull_small_max_radius));
    v.min_distance = float(REXCVAR_GET(me3_cull_small_min_distance));
    v.ab_s = REXCVAR_GET(me3_cull_small_ab_s);
    v.start = std::chrono::steady_clock::now();
    REXLOG_INFO("[size-cull] me3_cull_small_factor {} (static primitives, max radius {:.0f}, min distance {:.0f}, "
                "A/B {} s)", v.factor, v.max_radius, v.min_distance, v.ab_s);
    return v;
  }();
  return s;
}
struct CullStats {
  uint64_t tests = 0, statics = 0, lowered = 0, cut = 0, already_far = 0, frames0 = 0;
  std::chrono::steady_clock::time_point start{};
} g_cs;

void CullReport(bool on) {
  const auto now = std::chrono::steady_clock::now();
  if (g_cs.start == std::chrono::steady_clock::time_point{}) {
    g_cs.start = now;
    g_cs.frames0 = Frames();
    return;
  }
  if (now - g_cs.start < std::chrono::seconds(10)) return;
  const double f = double(std::max<uint64_t>(1, Frames() - g_cs.frames0));
  REXLOG_INFO("[size-cull] 10 s: {:.0f} objects Umbra found visible a frame ({:.0f} static); {:.0f} a frame cut by "
              "the size rule, {:.0f} beyond their own draw distance already; distance lowered for {:.0f} a frame; "
              "cut {}",
              g_cs.tests / f, g_cs.statics / f, g_cs.cut / f, g_cs.already_far / f, g_cs.lowered / f,
              on ? "on" : "off (A/B)");
  g_cs = CullStats{};
  g_cs.start = now;
  g_cs.frames0 = Frames();
}
}  // namespace

void Me3ObjectTableSee(const uint8_t* base, uint32_t compact, double dist);  // me3_object_table.cpp
static void RunCull(PPCContext& ctx, uint8_t* base) {
  Me3ObjectTableSee(base, ctx.r4.u32, ctx.f1.f64);
  __imp__sub_82AC3E90(ctx, base);
}
REX_HOOK_RAW(sub_82AC3E90) {
  const CullSettings& cfg = CullCfg();
  if (cfg.factor <= 0) {
    RunCull(ctx, base);
    return;
  }
  const bool on = AbOn(cfg.ab_s, cfg.start);
  CullReport(on);
  ++g_cs.tests;
  const uint32_t compact = ctx.r4.u32;
  const uint32_t psi = GuestOk(compact) ? L32(base, compact) : 0;
  if (!GuestOk(psi) || int32_t(L32(base, psi + 0x14)) <= 0) {
    RunCull(ctx, base);
    return;
  }
  ++g_cs.statics;
  const float r = LF(base, compact + 0x28);
  const uint32_t max_va = compact + 0x30;
  const uint32_t orig_bits = L32(base, max_va);
  float orig;
  std::memcpy(&orig, &orig_bits, 4);
  const double dist_sq = ctx.f1.f64;
  if (dist_sq > double(orig)) ++g_cs.already_far;
  if (!(r > 0.0f) || r > cfg.max_radius) {
    RunCull(ctx, base);
    return;
  }
  const float reach = std::max(r * float(cfg.factor), cfg.min_distance);
  const float lim = reach * reach;
  if (!(lim < orig)) {  // the primitive's own distance is already shorter (or NaN)
    RunCull(ctx, base);
    return;
  }
  ++g_cs.lowered;
  if (dist_sq > double(lim) && !(dist_sq > double(orig)) && on) ++g_cs.cut;
  if (!on) {
    RunCull(ctx, base);
    return;
  }
  S32(base, max_va, FBits(lim));
  RunCull(ctx, base);
  S32(base, max_va, orig_bits);
}

// TU6: addi r10,r4,0x78 / 0x178 and final ld/or/std at device +0 / +8.
#include "../src/cpu/hot/n_d3d_constants.h"

REXCVAR_DEFINE_BOOL(me3_native_constants, false, "ME3", "Use native TU6 vertex and pixel float constant uploads")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);


REX_EXTERN(__imp__sub_82E89FD0);
REX_EXTERN(__imp__sub_82E8A0A8);

// ME3 (2026-12-14): the in-run A/B gate of #754 at the hooks' dispatch (banjo_renut_ab_target = 187; its off half runs
// the guest originals). Upload is stateless (a bounded copy + the dirty-mask OR), so switching per call is exact.
namespace banjo::renut_gpu {
bool Me3NativeConstantsAbOn();  // banjo_renut_tuning.cpp
}

// ME3 (2026-12-22): me3_static_replay.cpp's compare mode notes the uploads of a static mesh's setup (off: one TLS load).
void Me3StaticReplayConstants(bool pixel, const PPCContext& ctx, const uint8_t* base);
bool Me3StaticReplayRecording();
#include "me3_native_setters.h"  // Me3SetterCensus

REX_HOOK_RAW(sub_82E89FD0) {
  if (Me3StaticReplayRecording()) [[unlikely]] Me3StaticReplayConstants(false, ctx, base);
  Me3SetterCensus census(kMe3CensusVs, base, 0x780 + 16 * (ctx.r4.u32 & 0xFF), 16 * ctx.r6.u32);
  static const bool enabled = REXCVAR_GET(me3_native_constants);
  if (!enabled || !banjo::renut_gpu::Me3NativeConstantsAbOn() || !sa2::hot::d3d_constants::Upload(ctx, base, 120, 0)) {
    __imp__sub_82E89FD0(ctx, base);
    return;
  }
  static const bool logged = [] { REXLOG_INFO("[me3-constants] native VS active"); return true; }();
}

REX_HOOK_RAW(sub_82E8A0A8) {
  if (Me3StaticReplayRecording()) [[unlikely]] Me3StaticReplayConstants(true, ctx, base);
  Me3SetterCensus census(kMe3CensusPs, base, 0x1780 + 16 * (ctx.r4.u32 & 0xFF), 16 * ctx.r6.u32);
  static const bool enabled = REXCVAR_GET(me3_native_constants);
  if (!enabled || !banjo::renut_gpu::Me3NativeConstantsAbOn() || !sa2::hot::d3d_constants::Upload(ctx, base, 376, 8)) {
    __imp__sub_82E8A0A8(ctx, base);
    return;
  }
  static const bool logged = [] { REXLOG_INFO("[me3-constants] native PS active"); return true; }();
}
