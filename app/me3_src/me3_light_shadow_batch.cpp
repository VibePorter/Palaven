// ME3 (2026-12-22): the static mesh lists of the light passes and of the shadow depth maps (study and numbers:
// work/me3_perf_map/light_shadow_batch_1222.md). The main pass's twins: me3_base_batch.cpp, me3_prepass_batch.cpp.
//
//   lights: sub_825DCCF8 (from sub_825D95B8, one call per light and view), links of 0x60 bytes, setup sub_825DEC78(link+0x18,
//           view, link+0x40), per mesh sub_825DEBE0 and the policy's DrawMesh
//   shadow: sub_82A23DA8 (from sub_82A19CF8, one call per shadow map), links of 0x58 bytes, setup sub_82A19870(link+0x18,
//           view, link+0x38), per mesh sub_82A19A80 and the policy's DrawMesh
// Both: r3 list, r4 view, r5 visibility bitmap; elements of 0xC bytes with the mesh at +4.
//
// me3_light_shadow_count: counts how many of their meshes could go with another one of the same link (the rules of the main
// pass's groups); the game's own code draws everything.
#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/ppc.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include <fmt/format.h>

extern std::atomic<uint64_t> g_sa2_game_frames;

REXCVAR_DEFINE_BOOL(me3_light_shadow_count, false, "ME3/Diagnostics",
                    "Light passes and shadow depth maps: count the static meshes that could be drawn with another one of their "
                    "link ('[light-shadow]' lines every 10 s); nothing drawn differently")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace {

constexpr uint32_t kDrawMesh = 0x829C5C10u;
constexpr uint32_t kFlagUserData = 0x80000000u, kFlagScissor = 0x00020000u;  // mesh+0xD0

inline uint32_t L32(const uint8_t* b, uint32_t a) {
  uint32_t v;
  std::memcpy(&v, b + a, 4);
  return __builtin_bswap32(v);
}
inline uint32_t RhiIndexBuffer(const uint8_t* base, uint32_t mesh) {
  const uint32_t buffer = L32(base, mesh);
  return buffer ? L32(base, buffer + 0x14) : 0;
}

struct Key {
  uint32_t flags, bias, slope, primitive, instances;
  bool operator==(const Key&) const = default;
};
struct Count {  // UE3's render thread only
  uint64_t frame0 = 0, lists = 0, links = 0, meshes = 0, leaders = 0, followers = 0, single_links = 0;
  uint64_t filled = 0, held = 0;     // lists with links; the meshes in them, visible or not
  uint64_t drew = 0, disagree = 0;   // lists the game says it drew something of; its answer is not ours
  uint64_t two_pass = 0, own_state = 0, other_draw = 0;  // meshes that cannot be grouped, by reason
  std::map<uint32_t, uint64_t> set_mesh;                 // the vertex factories' SetMesh -> meshes
  std::chrono::steady_clock::time_point since{};
} g_count[2];

bool Tally(const uint8_t* base, uint32_t list, uint32_t bits, bool shadow) {
  Count& c = g_count[shadow];
  ++c.lists;
  const uint32_t order = L32(base, list), links = L32(base, list + 0xC), stride = shadow ? 0x58 : 0x60;
  const int32_t count = int32_t(L32(base, list + 4));
  const uint32_t words = L32(base, bits + 0x10) ? L32(base, bits + 0x10) : bits;
  static thread_local std::vector<std::pair<Key, uint32_t>> groups;
  bool any = false;
  c.filled += count > 0;
  for (int32_t i = 0; i < count; ++i) {
    const uint32_t link = links + L32(base, order + 4 * i) * stride, policy = link + 0x18;
    const uint32_t compact = L32(base, link), elements = L32(base, link + 0xC);
    const int32_t n = int32_t(L32(base, link + 4));
    const bool two_pass = (L32(base, link + 0x24) & 0x20000000u) != 0;
    const bool other = L32(base, L32(base, policy)) != kDrawMesh;
    const uint32_t shader = L32(base, policy + 0x14);  // lights: policy+0x1C (checked below)
    const uint32_t vs = shadow ? shader : L32(base, policy + 0x1C);
    const uint32_t factory = vs ? L32(base, vs + (shadow ? 0x58 : 0x5C)) : 0;
    const uint32_t set_mesh = factory ? L32(base, L32(base, factory) + 0x10) : 0;
    groups.clear();
    c.held += n > 0 ? n : 0;
    uint64_t seen = 0;
    for (int32_t k = 0; k < n; ++k) {
      if (!(L32(base, words + 4 * L32(base, compact + 8 * k)) & L32(base, compact + 8 * k + 4))) continue;
      const uint32_t mesh = L32(base, elements + 0xC * k + 4), rhi = RhiIndexBuffer(base, mesh);
      const uint32_t flags = L32(base, mesh + 0xD0), primitive = L32(base, mesh + 0xE8);
      ++seen;
      ++c.set_mesh[set_mesh];
      if (two_pass) { ++c.two_pass; continue; }
      if (other) { ++c.other_draw; continue; }
      if (!rhi || (flags & (kFlagUserData | kFlagScissor)) || !L32(base, mesh + 0xB4)) { ++c.own_state; continue; }
      const Key key{flags, L32(base, mesh + 0xC4), L32(base, mesh + 0xC8),
                    primitive ? 1u | (L32(base, primitive + 0x30) & 0x800u) : 0u, L32(base, rhi + 0x1C)};
      auto g = std::find_if(groups.begin(), groups.end(), [&](const auto& x) { return x.first == key; });
      if (g == groups.end()) groups.push_back({key, 1});
      else ++g->second;
    }
    if (!seen) continue;
    any = true;
    ++c.links;
    c.meshes += seen;
    c.single_links += seen == 1;
    for (const auto& g : groups)
      if (g.second > 1) {
        ++c.leaders;
        c.followers += g.second - 1;
      }
  }
  return any;
}

void Report(bool shadow) {
  const auto now = std::chrono::steady_clock::now();
  Count& c = g_count[shadow];
  const uint64_t frame = g_sa2_game_frames.load(std::memory_order_relaxed);
  if (c.since == std::chrono::steady_clock::time_point{}) {
    c = {};
    c.since = now;
    c.frame0 = frame;
    return;
  }
  if (now - c.since < std::chrono::seconds(10)) return;
  const double f = double(std::max<uint64_t>(frame - c.frame0, 1));
  std::string kinds;
  for (const auto& [address, meshes] : c.set_mesh) kinds += fmt::format(" {:08X} {:.1f}", address, double(meshes) / f);
  REXLOG_INFO("[light-shadow] {} a frame: {:.1f} lists ({:.1f} not empty, holding {:.1f} meshes; {:.1f} drew something, {} times not as counted), {:.1f} links ({:.1f} with one mesh), {:.1f} static meshes; {:.1f} could go "
              "with {:.1f} others = {:.1f} %; cannot: {:.1f} two passes, {:.1f} own state, {:.1f} other draw; SetMesh{}",
              shadow ? "shadow maps," : "lights,", double(c.lists) / f, double(c.filled) / f, double(c.held) / f, double(c.drew) / f, c.disagree,
              double(c.links) / f, double(c.single_links) / f,
              double(c.meshes) / f, double(c.followers) / f, double(c.leaders) / f,
              100.0 * double(c.followers) / double(std::max<uint64_t>(c.meshes, 1)), double(c.two_pass) / f,
              double(c.own_state) / f, double(c.other_draw) / f, kinds);
  c = {};
  c.since = now;
  c.frame0 = frame;
}

void List(PPCContext& ctx, uint8_t* base, bool shadow, PPCFunc* original) {
  static const bool on = REXCVAR_GET(me3_light_shadow_count);
  if (!on) return original(ctx, base);
  const bool any = Tally(base, ctx.r3.u32, ctx.r5.u32, shadow);
  original(ctx, base);
  const bool drew = ctx.r3.u32 != 0;
  g_count[shadow].drew += drew;
  g_count[shadow].disagree += drew != any;
  Report(shadow);
}

}  // namespace

REX_EXTERN(__imp__sub_825DCCF8);
REX_HOOK_RAW(sub_825DCCF8) {  // the light passes' static meshes
  List(ctx, base, false, __imp__sub_825DCCF8);
}
REX_EXTERN(__imp__sub_82A23DA8);
REX_HOOK_RAW(sub_82A23DA8) {  // the shadow depth maps' static meshes
  List(ctx, base, true, __imp__sub_82A23DA8);
}
