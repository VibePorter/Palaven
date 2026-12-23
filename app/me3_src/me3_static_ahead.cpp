// See me3_static_ahead.h.
#include "me3_static_ahead.h"

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>

#include <algorithm>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include <fmt/format.h>

#include "me3_static_engine.h"

extern std::atomic<uint64_t> g_sa2_game_frames;
namespace banjo::renut_gpu {
bool Me3AbTargetOn(int target);  // 246
}

REXCVAR_DEFINE_BOOL(me3_static_ahead_check, false, "ME3/Diagnostics",
                    "Make our static lists early, right after the visible objects are known, and compare them with the ones the passes make "
                    "('[static-ahead]' lines every 10 s). Needs me3_own_visibility, me3_static_base, me3_static_light")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_static_ahead_no_state, false, "ME3/Diagnostics",
                    "Our static lists leave the game's device as if they were empty (A/B target 246): what a list on another core would do")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

bool Me3StaticBaseList(PPCContext& ctx, uint8_t* base, int kind, PPCFunc* original);
bool Me3StaticLightList(PPCContext& ctx, uint8_t* base, int kind, PPCFunc* original);

namespace me3_static {
namespace {
using renut::gpu::LinkDraws;
using Clock = std::chrono::steady_clock;

// What a pass sets only when it starts: its depth offset, reversed depth, the shadow mask in use and its texture. An early list takes the
// values this list had a frame ago.
constexpr uint32_t kLate[4] = {0x83AFB810u, 0x83AFCC6Cu, 0x83B18CE0u, 0x83B189F4u};

struct List {
  int which, kind;
  uint32_t list, visible;  // 'visible' from the view's start
  uint32_t shape[3];  // its order, count and links: a list that was freed or changed since is not made early
  uint32_t late[4];   // kLate when the pass drew it
  auto Key() const { return std::tuple(which, kind, list); }
};
struct Made {
  LinkDraws draws;
  bool broken = false, used = false;
  uint32_t visible = 0;
  uint32_t late[4] = {};
};
using Key = std::tuple<int, int, uint32_t>;

constexpr const char* kName[2][4] = {{"main 0", "main 1", "main 2", ""}, {"sun 0", "sun 1", "sun 2", "sun 3"}};

struct Sum {
  uint64_t lists = 0, draws = 0, not_foreseen = 0, broken = 0, pieces = 0, other_count = 0, exact = 0, draws_other = 0, early_ns = 0, not_drawn = 0, late[4] = {};  // late: lists whose value was not last frame's
  std::map<uint32_t, uint64_t> places;  // device offset -> draws that differ there
};
Sum g_sum[2][4];
std::vector<List> g_last, g_now;
std::map<Key, std::unique_ptr<Made>> g_made;
std::vector<std::pair<uint32_t, uint32_t>> g_keep;
uint32_t g_view = 0;
uint64_t g_frame = 0, g_frame0 = 0, g_views = 0;
uint8_t* g_base = nullptr;
Clock::time_point g_since{};
List g_real{};
bool g_in_real = false;

// The frame, us from the moment the visible objects are known (the early lists' own time left out).
struct Line {
  Clock::time_point search{}, known{};
  double sum[8] = {};
  uint64_t n[8] = {};
  bool seen[8] = {};
} g_line;
enum Point { kSearch, kDepthDone, kMainFirst, kMainEnd, kSunFirst, kSunEnd };
constexpr const char* kPoint[6] = {"search began", "depth pass done", "main colour starts", "main colour lists done", "sunlight starts", "sunlight lists done"};
double g_last_at[8] = {};

void At(int point, bool last) {
  const double us = double(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - g_line.known).count()) / 1000.0;
  if (!last && g_line.seen[point]) return;
  g_line.seen[point] = true;
  g_last_at[point] = us;
}

struct Image {
  uint8_t bytes[kTo];
  uint8_t set[kTo];
  void Apply(const LinkDraws& d, size_t& patch, size_t& at, uint32_t n) {
    for (uint32_t i = 0; i < n; ++i, ++patch) {
      const auto& p = d.patches[patch];
      std::memcpy(bytes + p.at, d.bytes.data() + at, p.size);
      std::memset(set + p.at, 1, p.size);
      at += p.size;
    }
  }
};

void Report() {
  const auto now = Clock::now();
  const uint64_t frame = g_sa2_game_frames.load(std::memory_order_relaxed);
  if (g_since == Clock::time_point{}) {
    g_since = now;
    g_frame0 = frame;
    return;
  }
  if (now - g_since < std::chrono::seconds(10)) return;
  const double f = double(std::max<uint64_t>(g_views, 1));
  uint64_t early_ns = 0;
  for (int w = 0; w < 2; ++w)
    for (int k = 0; k < 4; ++k) {
      Sum& s = g_sum[w][k];
      early_ns += s.early_ns;
      if (!s.draws && !s.not_drawn) {
        s = {};
        continue;
      }
      std::vector<std::pair<uint64_t, uint32_t>> worst;
      for (const auto& [at, n] : s.places) worst.push_back({n, at});
      std::sort(worst.rbegin(), worst.rend());
      std::string places;
      for (size_t i = 0; i < worst.size() && i < 12; ++i) places += fmt::format(" +{:04X}:{}", worst[i].second, worst[i].first);
      REXLOG_INFO("[static-ahead] {}: {} lists, {} draws; the same {} lists; {} draws differ in {} lists of the same length; other length {}, not foreseen {}, "
                  "for the game {}, real in pieces {}, made but not drawn {}; {:.1f} us a frame early; late values not as a frame ago: depth offset {}, reversed {}, mask in use {}, mask texture {}; places{}", kName[w][k], s.lists, s.draws, s.exact, s.draws_other,
                  s.lists - s.exact - s.other_count - s.not_foreseen - s.broken - s.pieces, s.other_count, s.not_foreseen, s.broken, s.pieces, s.not_drawn,
                  double(s.early_ns) / 1000.0 / f, s.late[0], s.late[1], s.late[2], s.late[3], places.empty() ? " -" : places);
      s = {};
    }
  std::string line;
  for (int i = 0; i < 6; ++i) line += fmt::format(", {} {:.0f}", kPoint[i], g_line.n[i] ? g_line.sum[i] / double(g_line.n[i]) : 0.0);
  REXLOG_INFO("[static-ahead] {} views; early lists {:.1f} us a frame, of it the game's material code {:.1f} us ({:.1f} times); us after the visible objects are known{}",
              g_views, double(early_ns) / 1000.0 / f, double(g_ahead.evaluate_ns) / 1000.0 / f, double(g_ahead.evaluated) / f, line);
  g_ahead.evaluate_ns = g_ahead.evaluated = 0;
  g_views = 0;
  std::fill(std::begin(g_line.sum), std::end(g_line.sum), 0.0);
  std::fill(std::begin(g_line.n), std::end(g_line.n), 0);
  g_since = now;
}
}  // namespace

bool AheadLeaveState() {
  static const bool on = REXCVAR_GET(me3_static_ahead_no_state);
  return on && banjo::renut_gpu::Me3AbTargetOn(246);
}

void AheadKeep(uint32_t address, uint32_t value) { g_keep.push_back({address, value}); }

void AheadMark(int point) {
  static const bool on = REXCVAR_GET(me3_static_ahead_check);
  if (!on) return;
  if (point == 0) {
    g_line.search = Clock::now();
  } else if (g_line.known != Clock::time_point{}) {
    At(kDepthDone, false);
  }
}

void AheadMake(PPCContext& ctx, uint8_t* base, uint32_t view, uint32_t scene) {
  static const bool on = g_ahead.check = REXCVAR_GET(me3_static_ahead_check);
  if (!on) return;
  g_ahead.whole = true;
  const auto entered = Clock::now();
  // the frame before
  if (g_line.known != Clock::time_point{}) {
    for (int i = 0; i < 6; ++i)
      if (g_line.seen[i]) g_line.sum[i] += g_last_at[i], ++g_line.n[i];
  }
  for (const auto& [key, m] : g_made)
    if (!m->used && !m->broken && !m->draws.draws.empty()) ++g_sum[std::get<0>(key)][std::get<1>(key)].not_drawn;
  Report();
  g_made.clear();
  g_last.swap(g_now);
  g_now.clear();
  static uint32_t last_scene = 0;
  if (last_scene != scene) g_last.clear();  // the lists of a scene that is gone
  last_scene = scene;
  g_view = view;
  g_base = base;
  ++g_views;
  const PPCContext saved = ctx;
  const Work kept = g;
  uint32_t late[4];
  for (int i = 0; i < 4; ++i) late[i] = L32(base, kLate[i]);
  g_ahead.early = true;
  for (const List& l : g_last) {
    if (L32(base, l.list) != l.shape[0] || L32(base, l.list + 4) != l.shape[1] || L32(base, l.list + 0xC) != l.shape[2]) continue;
    auto made = std::make_unique<Made>();
    g_ahead.broken = false;
    g.out = &made->draws;
    ctx = saved;
    ctx.r1.u32 = (saved.r1.u32 - 0x4000) & ~15u;
    ctx.r3.u64 = l.list;
    ctx.r4.u64 = view;
    ctx.r5.u64 = view + l.visible;
    for (int i = 0; i < 4; ++i) S32(base, kLate[i], l.late[i]);
    const auto start = Clock::now();
    const bool done = l.which ? Me3StaticLightList(ctx, base, l.kind, nullptr) : Me3StaticBaseList(ctx, base, l.kind, nullptr);
    g_sum[l.which][l.kind].early_ns += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count());
    made->broken = g_ahead.broken || !done;
    made->visible = l.visible;
    std::copy(std::begin(l.late), std::end(l.late), made->late);
    g_made[l.Key()] = std::move(made);
  }
  for (int i = 0; i < 4; ++i) S32(base, kLate[i], late[i]);
  for (const auto& [address, value] : g_keep) S32(base, address, value);
  g_keep.clear();
  g_ahead.early = false;
  g = kept;
  ctx = saved;
  g_line.known = Clock::now();
  std::fill(std::begin(g_line.seen), std::end(g_line.seen), false);
  g_line.seen[kSearch] = true;
  g_last_at[kSearch] = -double(std::chrono::duration_cast<std::chrono::nanoseconds>(entered - g_line.search).count()) / 1000.0;
}

void AheadList(int which, int kind, uint32_t list, uint32_t view, uint32_t visible) {
  if (!g_ahead.check || g_ahead.early) return;
  At(which ? kSunFirst : kMainFirst, false);
  g_in_real = view == g_view;
  g_ahead.flushed = false;
  if (!g_in_real) return;
  g_real = {which, kind, list, visible - view, {L32(g_base, list), L32(g_base, list + 4), L32(g_base, list + 0xC)}, {}};
  for (int i = 0; i < 4; ++i) g_real.late[i] = L32(g_base, kLate[i]);
  g_now.push_back(g_real);
}

void AheadCompare(const LinkDraws& real) {
  if (!g_in_real) return;
  Sum& s = g_sum[g_real.which][g_real.kind];
  ++s.lists;
  s.draws += real.draws.size();
  const auto it = g_made.find(g_real.Key());
  if (it == g_made.end() || it->second->visible != g_real.visible) {
    ++s.not_foreseen;
    return;
  }
  Made& m = *it->second;
  m.used = true;
  if (m.broken) {
    ++s.broken;
    return;
  }
  if (g_ahead.flushed) {
    ++s.pieces;
    return;
  }
  const LinkDraws& e = m.draws;
  if (e.draws.size() != real.draws.size()) {
    ++s.other_count;
    return;
  }
  if (real.draws.empty()) {
    ++s.exact;
    return;
  }
  for (int i = 0; i < 4; ++i) s.late[i] += m.late[i] != g_real.late[i];
  const uint64_t other = AheadDifferent(e, real, s.places);
  s.draws_other += other;
  s.exact += !other;
}

uint64_t AheadDifferent(const LinkDraws& e, const LinkDraws& real, std::map<uint32_t, uint64_t>& places) {
  static Image a, b;
  std::memset(&a, 0, sizeof a);
  std::memset(&b, 0, sizeof b);
  size_t pa = 0, aa = 0, pb = 0, ab = 0;
  uint64_t other = 0;
  for (size_t i = 0; i < real.draws.size(); ++i) {
    const auto &x = e.draws[i], &y = real.draws[i];
    a.Apply(e, pa, aa, x.patches);
    b.Apply(real, pb, ab, y.patches);
    bool same = x.index_buffer == y.index_buffer && x.primitive == y.primitive && x.start_index == y.start_index && x.count == y.count;
    if (!same) ++places[0];
    if (std::memcmp(&a, &b, sizeof a) != 0) {
      same = false;
      for (uint32_t at = 0; at < kTo; at += 4)
        if (std::memcmp(a.bytes + at, b.bytes + at, 4) != 0 || std::memcmp(a.set + at, b.set + at, 4) != 0) ++places[at];
    }
    other += !same;
  }
  return other;
}

void AheadListEnd() {
  if (!g_ahead.check || g_ahead.early) return;
  if (g_in_real) At(g_real.which ? kSunEnd : kMainEnd, true);
  g_in_real = false;
}

}  // namespace me3_static
