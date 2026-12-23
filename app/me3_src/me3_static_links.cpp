// ME3 (2026-12-23): stage 0 of our own renderer for the static world (work/me3_perf_map/static_renderer_design_1223.md): a count,
// nothing is drawn differently (me3_static_links_count, PC diagnostic).
//
// Question: what does the shared setup of a static mesh list's link send, and is it the same as the frame before? If so, a kept
// record could replace the game's code. Nine lists: depth prepass (2), main colour (3), sunlight (4, the light kind 82534BC8).
// A "unit" is one link setup, or one mesh of a link (from the draw or setup before it to its own draw). Per unit:
//   mask = every device byte the unit was seen to write: noted constant uploads (me3_static_replay.cpp's hooks; the native short
//          forms step aside while this runs) and all bytes that changed over it, collected over the frames
//   compare the masked bytes with the unit's state one frame earlier
// Each changed constant register is then explained at the end of the frame:
//   shared   the same old -> new value in 8 units or more, or the new value stands in the view: one value per frame serves all
//   few      the same in 2-7 units (a material's own animation, used by several links)
//   own      in this unit only
// The world matrix of a mesh is recognised (mesh+0x30 plus the view's offset) and only its exactness is checked.
// Link address + the link's own bytes + the how-manieth setup of it this frame = the key (a light list runs once per light).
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
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include <fmt/format.h>

extern std::atomic<uint64_t> g_sa2_game_frames;

REXCVAR_DEFINE_BOOL(me3_static_links_count, false, "ME3/Diagnostics",
                    "Static world renderer, stage 0: compare every static list link's setup and every mesh with the frame before "
                    "('[static-links]' lines every 10 s). Changes nothing; slow. Run with the me3_*_batch switches off")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace {

using Clock = std::chrono::steady_clock;
constexpr uint32_t kDevicePtr = 0x83A5F1A8u;
constexpr uint32_t kFrom = 0x480, kTo = 0x3308, kSize = kTo - kFrom;     // the fetch constants .. the last pointer
constexpr uint32_t kPrivateFrom = 0x2B00, kPrivateTo = 0x2F80;           // fences and flags no draw reads
constexpr uint32_t kVs = 0x780, kPs = 0x1780, kPsEnd = 0x2780;
constexpr int kLists = 9;
constexpr const char* kListName[kLists] = {"prepass 1", "prepass 2", "main, texture light maps", "main, vertex light maps",
                                           "main, texture light maps 2", "sunlight 1", "sunlight 2", "sunlight 3", "sunlight 4"};
enum Verdict : uint8_t { kSame, kShared, kFew, kOwn, kTexture, kState, kStream, kNew, kRefused, kVerdicts };
constexpr const char* kVerdictName[kVerdicts] = {"same", "shared value", "few share it", "own value", "texture", "state or shader",
                                                 "stream", "new", "refused"};

uint32_t L32(const uint8_t* b, uint32_t a) {
  uint32_t v;
  std::memcpy(&v, b + a, 4);
  return __builtin_bswap32(v);
}
float LF(const uint8_t* b, uint32_t a) {
  const uint32_t v = L32(b, a);
  float f;
  std::memcpy(&f, &v, 4);
  return f;
}
bool GuestOk(uint32_t a) { return a >= 0x10000u && a < 0xE0000000u; }
uint64_t Hash(const void* p, size_t n, uint64_t h = 0xCBF29CE484222325ull) {
  const auto* b = static_cast<const uint8_t*>(p);
  for (size_t i = 0; i < n; ++i) h = (h ^ b[i]) * 0x100000001B3ull;
  return h ^ h >> 29;
}

struct Unit {
  uint8_t image[kSize], mask[kSize];
  uint8_t link[0x48];  // a link: its policy bytes
  uint64_t frame = 0;
};
struct Change {
  uint64_t values;  // hash of old + new
  uint32_t unit;    // this frame's
  uint16_t at;
  bool in_view;
};
struct Seen {  // a unit of this frame
  uint8_t list, verdict;
  bool mesh;
  uint32_t link;  // a mesh: its link's index
};
struct Count {
  uint64_t setups = 0, meshes = 0;
  uint64_t link[kVerdicts] = {}, mesh[kVerdicts] = {}, both[kVerdicts] = {};  // both: per mesh, the worse of the two
};
struct Window {
  Clock::time_point start{};
  uint64_t frames = 0, moved = 0;
  Count list[kLists];
  uint64_t distinct_shared = 0, distinct_few = 0, distinct_own = 0, changes = 0;
  uint64_t back = 0, back_same = 0;     // units drawn again after a pause; their old record still right
  uint64_t outside_bones = 0;
  std::map<uint32_t, uint64_t> outside;  // device offset (constants: the register) -> draws
  uint64_t worlds = 0, world_bad = 0, refused[4] = {};
  std::map<uint32_t, uint64_t> at[2][kVerdicts];  // links, meshes: device offset -> count
  std::string example[kVerdicts];
};

struct State {
  bool open = false;           // inside a list
  bool setting = false;        // inside a link's setup
  int list = 0;
  uint32_t device = 0, view = 0, link = 0, mesh = 0, last_mesh = 0, link_turn = 0, link_index = 0, passes = 0;
  bool have_link = false, in_draw = false, drew = false;
  uint32_t reasons = 0;
  const Unit* link_unit = nullptr;
  alignas(64) uint8_t before[kSize];
  alignas(64) uint8_t noted[kSize];
  uint32_t world_at = 0;       // the mesh's world matrix registers (device offset), 0 = none
  struct Matrix { uint32_t at; uint8_t bytes[64]; } matrix[4];  // uploads of four registers since the unit began
  int matrices = 0;
  uint64_t frame = 0;
  float view_at[3] = {};
  std::unordered_map<uint64_t, std::unique_ptr<Unit>> units;
  std::unordered_map<uint64_t, uint32_t> turns;  // this frame: setups per link
  std::vector<Seen> seen;
  std::vector<Change> changes;
  std::vector<uint8_t> view_bytes;
  Window w;
} * g_s = nullptr;  // UE3's render thread only
thread_local bool t_mine = false;
}  // namespace
bool g_me3_static_links_open = false;  // the plain test in front of the thread's own
namespace {

bool On() {
  static const bool on = REXCVAR_GET(me3_static_links_count);
  return on;
}

void Report() {
  Window& w = g_s->w;
  const auto now = Clock::now();
  if (w.start == Clock::time_point{}) {
    w = {};
    w.start = now;
    return;
  }
  if (now - w.start < std::chrono::seconds(10)) return;
  const double f = double(std::max<uint64_t>(w.frames, 1));
  const auto row = [](const uint64_t* v, uint64_t all) {
    std::string s;
    for (int i = 0; i < kVerdicts; ++i)
      if (v[i]) s += fmt::format(" {} {:.1f}%", kVerdictName[i], 100.0 * double(v[i]) / double(std::max<uint64_t>(all, 1)));
    return s;
  };
  Count sum;
  for (int i = 0; i <= kLists; ++i) {
    const Count& c = i < kLists ? w.list[i] : sum;
    if (!c.setups) continue;
    REXLOG_INFO("[static-links] {}: a frame {:.1f} link setups, {:.1f} meshes | links:{} | meshes alone:{} | mesh with its link:{}",
                i < kLists ? kListName[i] : "ALL", double(c.setups) / f, double(c.meshes) / f, row(c.link, c.setups),
                row(c.mesh, c.meshes), row(c.both, c.meshes));
    if (i == kLists) break;
    sum.setups += c.setups;
    sum.meshes += c.meshes;
    for (int v = 0; v < kVerdicts; ++v) sum.link[v] += c.link[v], sum.mesh[v] += c.mesh[v], sum.both[v] += c.both[v];
  }
  REXLOG_INFO("[static-links] {} frames, view offset moved in {}; a frame {:.1f} changed registers = {:.1f} different shared values, "
              "{:.1f} of few, {:.1f} own; world matrices {} exact, {} NOT; refused: scissor {}, LOD fade {}, instanced {}, no plain "
              "draw {}; {} units kept",
              w.frames, w.moved, double(w.changes) / f, double(w.distinct_shared) / f, double(w.distinct_few) / f,
              double(w.distinct_own) / f, w.worlds, w.world_bad, w.refused[0], w.refused[1], w.refused[2], w.refused[3],
              g_s->units.size());
  {
    std::vector<std::pair<uint64_t, uint32_t>> top;
    for (const auto& [at, n] : w.outside) top.push_back({n, at});
    std::sort(top.rbegin(), top.rend());
    std::string s;
    for (size_t i = 0; i < top.size() && i < 60; ++i) {
      const uint32_t at = top[i].second;
      if (at >= kVs && at < kPsEnd) s += fmt::format(" {}{}: {:.1f}", at < kPs ? "v" : "p", (at - (at < kPs ? kVs : kPs)) / 16, double(top[i].first) / f);
      else s += fmt::format(" +{:X}: {:.1f}", at, double(top[i].first) / f);
    }
    REXLOG_INFO("[static-links] drawn again after a pause {:.1f} units a frame, {:.1f} % with the old record still right; changed at a draw "
                "but written by neither link nor mesh, {} places (and {:.0f} times a frame v40-v255), draws a frame:{}", double(w.back) / f,
                100.0 * double(w.back_same) / double(std::max<uint64_t>(w.back, 1)), top.size(), double(w.outside_bones) / f, s);
  }
  for (int m = 0; m < 2; ++m)
    for (int v = kShared; v < kNew; ++v) {
      if (w.at[m][v].empty()) continue;
      std::vector<std::pair<uint64_t, uint32_t>> top;
      for (const auto& [at, n] : w.at[m][v]) top.push_back({n, at});
      std::sort(top.rbegin(), top.rend());
      std::string s;
      for (size_t i = 0; i < top.size() && i < 14; ++i) {
        const uint32_t at = top[i].second;
        if (at >= kVs && at < kPsEnd) s += fmt::format(" {}{}: {:.1f}", at < kPs ? "v" : "p", (at - (at < kPs ? kVs : kPs)) / 16, double(top[i].first) / f);
        else s += fmt::format(" +{:X}: {:.1f}", at, double(top[i].first) / f);
      }
      REXLOG_INFO("[static-links] {} {}, where, a frame:{}{}", m ? "meshes," : "links,", kVerdictName[v], s,
                  !m && !w.example[v].empty() ? " | example " + w.example[v] : "");
    }
  w = {};
  w.start = now;
}

void EndFrame() {
  State& s = *g_s;
  Window& w = s.w;
  if (!s.seen.empty()) {
    std::unordered_map<uint64_t, uint32_t> users;
    std::unordered_map<uint64_t, bool> viewed;
    for (const Change& c : s.changes) {
      ++users[c.values];
      viewed[c.values] |= c.in_view;
    }
    for (const auto& [v, n] : users) ++(n >= 8 || viewed[v] ? w.distinct_shared : n > 1 ? w.distinct_few : w.distinct_own);
    for (const Change& c : s.changes) {
      const uint32_t n = users[c.values];
      const Verdict v = n >= 8 || viewed[c.values] ? kShared : n > 1 ? kFew : kOwn;
      Seen& u = s.seen[c.unit];
      u.verdict = std::max<uint8_t>(u.verdict, v);
      ++w.at[u.mesh][v][c.at];
    }
    w.changes += s.changes.size();
    for (const Seen& u : s.seen) {
      Count& c = w.list[u.list];
      if (!u.mesh) {
        ++c.setups;
        ++c.link[u.verdict];
      } else {
        ++c.meshes;
        ++c.mesh[u.verdict];
        ++c.both[std::max(u.verdict, s.seen[u.link].verdict)];
      }
    }
    ++w.frames;
    Report();
  }
  s.seen.clear();
  s.changes.clear();
  s.turns.clear();
  s.link_unit = nullptr;
  if (s.units.size() > 60000) s.units.clear();
}

void Snapshot(State& s, const uint8_t* base) {
  std::memcpy(s.before, base + s.device + kFrom, kSize);
  std::memset(s.noted, 0, kSize);
  s.reasons = 0;
  s.world_at = 0;
  s.matrices = 0;
}

bool InView(const State& s, const uint8_t* value) {
  if (s.view_bytes.size() < 16) return false;
  for (size_t i = 0; i + 16 <= s.view_bytes.size(); i += 4)
    if (std::memcmp(s.view_bytes.data() + i, value, 16) == 0) return true;
  return false;
}

// The unit's end: the device now against its state a frame ago. Returns its index in this frame's list.
uint32_t Finish(State& s, const uint8_t* base, uint64_t key, bool mesh) {
  const uint8_t* now = base + s.device + kFrom;
  const uint32_t index = uint32_t(s.seen.size());
  Seen seen{uint8_t(s.list), kSame, mesh, s.link_index};
  auto& slot = s.units[key];
  const bool fresh = !slot;
  if (fresh) {
    slot = std::make_unique<Unit>();
    std::memset(slot->mask, 0, kSize);
  }
  Unit& u = *slot;
  bool other = fresh;
  const bool gap = !fresh && u.frame + 1 != s.frame;  // not drawn a frame ago: its record is older
  if (!mesh) {
    if (std::memcmp(u.link, base + s.link + 0x18, sizeof u.link) != 0) {  // another link at this address
      other = true;
      std::memset(u.mask, 0, kSize);
      std::memcpy(u.link, base + s.link + 0x18, sizeof u.link);
    }
  }
  for (uint32_t i = 0; i < kSize; ++i) u.mask[i] |= uint8_t(s.noted[i] | uint8_t(now[i] != s.before[i]));
  std::memset(u.mask + (kPrivateFrom - kFrom), 0, kPrivateTo - kPrivateFrom);
  if (s.world_at) std::memset(u.mask + (s.world_at - kFrom), 0, 64);
  bool differs = false;
  if (!other && gap)
    for (uint32_t i = 0; i < kSize && !differs; ++i) differs = u.mask[i] && now[i] != u.image[i];
  s.w.back += !other && gap;
  s.w.back_same += !other && gap && !differs;
  if (mesh && !other && !gap && s.link_unit) {  // what the draw sees changed that neither its link nor itself wrote
    uint32_t last = 0;
    for (uint32_t i = 0; i < kSize; i += 4) {
      if (std::memcmp(now + i, u.image + i, 4) == 0 || (kFrom + i >= kPrivateFrom && kFrom + i < kPrivateTo)) continue;
      if (s.world_at && kFrom + i >= s.world_at && kFrom + i < s.world_at + 64) continue;
      bool known = false;
      for (uint32_t k = 0; k < 4; ++k) known |= now[i + k] != u.image[i + k] && (u.mask[i + k] || s.link_unit->mask[i + k]);
      const uint32_t at = kFrom + i, place = at >= kVs && at < kPsEnd ? at & ~15u : at;
      if (known || place == last) continue;
      last = place;
      if (at >= kVs + 40 * 16 && at < kPs) ++s.w.outside_bones;  // left by characters and effects
      else ++s.w.outside[place];
    }
  }
  if (other || differs) {
    seen.verdict = kNew;
  } else if (!gap) {
    const auto told = [&](Verdict v, uint32_t at) {
      seen.verdict = std::max<uint8_t>(seen.verdict, v);
      ++s.w.at[mesh][v][at];
      if (!mesh && s.w.example[v].empty())
        s.w.example[v] = fmt::format("{} link {:08X} +{:X}: {:08X} -> {:08X}", kListName[s.list], s.link, at,
                                     L32(u.image, (at - kFrom) & ~3u), L32(now, (at - kFrom) & ~3u));
    };
    for (uint32_t i = 0; i < kSize; i += 16) {
      uint8_t any = 0;
      for (uint32_t k = 0; k < 16 && i + k < kSize; ++k) any |= uint8_t((now[i + k] ^ u.image[i + k]) & (u.mask[i + k] ? 0xFF : 0));
      if (!any) continue;
      const uint32_t at = kFrom + i;
      if (at >= kVs && at < kPsEnd) {
        // Only the bytes this unit writes count: a leftover of another unit in the same register is not its value.
        uint8_t pair[32] = {}, value[16];
        for (uint32_t k = 0; k < 16; ++k)
          if (u.mask[i + k]) pair[k] = u.image[i + k], pair[16 + k] = now[i + k];
        std::memcpy(value, now + i, 16);
        s.changes.push_back({Hash(pair, 32), index, uint16_t(at), InView(s, value)});
        if (s.w.example[kOwn].size() < 200 && !mesh)
          s.w.example[kOwn] += fmt::format(" {:08X} {}{} ({:.4g} {:.4g} {:.4g} {:.4g})->({:.4g} {:.4g} {:.4g} {:.4g})", s.link,
                                           at < kPs ? "v" : "p", (at - (at < kPs ? kVs : kPs)) / 16, LF(u.image, i), LF(u.image, i + 4),
                                           LF(u.image, i + 8), LF(u.image, i + 12), LF(now, i), LF(now, i + 4), LF(now, i + 8), LF(now, i + 12));
        continue;
      }
      uint32_t first = 0;
      while (!(u.mask[i + first] && now[i + first] != u.image[i + first])) ++first;
      const uint32_t byte = at + first;
      const bool texture = byte < 0x6F0 || (byte >= 0x3260 && byte < 0x32C8);
      const bool stream = (byte >= 0x6F0 && byte < 0x780) || (byte >= 0x320C && byte < 0x3260);
      told(texture ? kTexture : stream ? kStream : kState, byte & ~3u);
    }
  }
  if (!mesh) s.link_unit = &u;
  if (s.reasons && mesh) {  // in a link's setup the calls only write device bytes, compared above
    seen.verdict = kRefused;
    for (int r = 0; r < 4; ++r) s.w.refused[r] += s.reasons >> r & 1;
  }
  std::memcpy(u.image, now, kSize);
  u.frame = s.frame;
  s.seen.push_back(seen);
  return index;
}

// A list. On: the units inside it are taken.
template <typename Original>
void List(PPCContext& ctx, uint8_t* base, int list, Original original) {
  if (!On() || t_mine) return original(ctx, base);
  if (!g_s) {
    g_s = new State;
    REXLOG_INFO("[static-links] counting: nothing is drawn differently, but the game is slower");
  }
  State& s = *g_s;
  const uint64_t frame = g_sa2_game_frames.load(std::memory_order_relaxed);
  const uint32_t view = ctx.r4.u32;
  if (frame != s.frame) {
    EndFrame();
    s.frame = frame;
    if (GuestOk(view)) {
      const float at[3] = {LF(base, view + 0x220), LF(base, view + 0x224), LF(base, view + 0x228)};
      s.w.moved += std::memcmp(at, s.view_at, sizeof at) != 0;
      std::memcpy(s.view_at, at, sizeof at);
    }
  }
  s.device = L32(base, kDevicePtr);
  s.view = view;
  if (!GuestOk(s.device) || !GuestOk(view)) return original(ctx, base);
  s.view_bytes.assign(base + view, base + view + 0x800);
  s.list = list;
  s.have_link = false;
  s.last_mesh = 0;
  t_mine = s.open = g_me3_static_links_open = true;
  original(ctx, base);
  t_mine = s.open = g_me3_static_links_open = false;
}

template <typename Original>
void Setup(PPCContext& ctx, uint8_t* base, Original original) {
  if (!g_me3_static_links_open || !t_mine) return original(ctx, base);
  State& s = *g_s;
  s.link = ctx.r3.u32 - 0x18;
  Snapshot(s, base);
  s.setting = true;
  original(ctx, base);
  s.setting = false;
  const uint64_t link = Hash(&s.link, 4, uint64_t(s.list + 1) * 0x9E3779B97F4A7C15ull);
  s.link_turn = s.turns[link]++;
  s.link_index = Finish(s, base, Hash(&s.link_turn, 4, link), false);
  s.have_link = true;
  s.last_mesh = 0;
  Snapshot(s, base);  // the first mesh starts
}

}  // namespace

// ---- called by me3_static_replay.cpp's hooks ----
bool Me3StaticLinksOn() { return t_mine; }
void Me3StaticLinksConstants(bool pixel, const PPCContext& ctx, const uint8_t* base) {
  State& s = *g_s;
  const uint32_t reg = ctx.r4.u32, src = ctx.r5.u32, count = ctx.r6.u32;
  if (!count || reg + count > 256) return;
  const uint32_t at = (pixel ? kPs : kVs) + reg * 16;
  std::memset(s.noted + (at - kFrom), 1, count * 16);
  if (pixel || count != 4 || s.setting || s.matrices == 4) return;
  s.matrix[s.matrices].at = at;
  std::memcpy(s.matrix[s.matrices++].bytes, base + src, 64);
}
// The upload that was the mesh's world matrix (the prepass names the mesh only after it).
static void FindWorld(State& s, const uint8_t* base) {
  if (!GuestOk(s.mesh)) return;
  for (int m = 0; m < s.matrices; ++m) {
    const uint8_t* got = s.matrix[m].bytes;
    if (std::memcmp(got, base + s.mesh + 0x30, 48) != 0) continue;
    bool exact = true, plain = true;
    for (uint32_t i = 0; i < 3; ++i) {
      const float mesh = LF(base, s.mesh + 0x60 + 4 * i), sum = LF(base, s.view + 0x220 + 4 * i) + mesh, value = LF(got, 48 + 4 * i);
      exact &= std::memcmp(&sum, &value, 4) == 0;
      plain &= std::memcmp(&mesh, &value, 4) == 0;
    }
    if (plain && !exact) continue;  // the plain matrix: compared like any other value
    ++(exact ? s.w.worlds : s.w.world_bad);
    s.world_at = s.matrix[m].at;
    return;
  }
}
void Me3StaticLinksReason(int reason) { g_s->reasons |= 1u << reason; }  // 0 scissor, 1 LOD fade, 2 instanced
void Me3StaticLinksMesh(uint32_t mesh) { g_s->mesh = mesh; }              // the per-mesh setup starts
// The indexed draw. Before it: the mesh is complete. After it: the next one starts.
void Me3StaticLinksDraw(const uint8_t* base, bool before, uint32_t start, uint32_t count) {
  State& s = *g_s;
  if (!s.have_link) return;
  if (!before) {
    Snapshot(s, base);
    return;
  }
  // A mesh = its link's key + what it draws + its matrix (the prepass has no per-mesh function that names the mesh first).
  FindWorld(s, base);
  s.passes = s.mesh == s.last_mesh ? s.passes + 1 : 0;
  s.last_mesh = s.mesh;
  const uint32_t id[7] = {uint32_t(s.list), s.link, s.link_turn, s.mesh, s.passes, start, count};
  Finish(s, base, Hash(id, sizeof id, 0x84222325CBF29CE4ull), true);
}

// ---- hooks ----
void Me3StaticLinksList(PPCContext& ctx, uint8_t* base, int list, PPCFunc* original) { List(ctx, base, list, original); }
void Me3StaticLinksSetup(PPCContext& ctx, uint8_t* base, PPCFunc* original) { Setup(ctx, base, original); }

#define ME3_LINK_SETUP(address)                   \
  REX_EXTERN(__imp__sub_##address);               \
  REX_HOOK_RAW(sub_##address) { Setup(ctx, base, __imp__sub_##address); }
ME3_LINK_SETUP(829DE248)
ME3_LINK_SETUP(829DEFF8)
ME3_LINK_SETUP(829DEA28)
ME3_LINK_SETUP(8253B120)
ME3_LINK_SETUP(8253B408)
ME3_LINK_SETUP(8253B6B0)
ME3_LINK_SETUP(8253B9B0)
bool Me3StaticLightList(PPCContext& ctx, uint8_t* base, int k, PPCFunc* original);  // me3_static_light.cpp
#define ME3_LIGHT_LIST(address, list)             \
  REX_EXTERN(__imp__sub_##address);               \
  REX_HOOK_RAW(sub_##address) {                   \
    if (!Me3StaticLightList(ctx, base, list - 5, __imp__sub_##address)) List(ctx, base, list, __imp__sub_##address); \
  }
ME3_LIGHT_LIST(82538D58, 5)
ME3_LIGHT_LIST(82538F28, 6)
ME3_LIGHT_LIST(825390F8, 7)
ME3_LIGHT_LIST(825395C0, 8)
