// ME3 (2026-12-22): static base-pass draws from a worker, step 1 = COMPARE MODE (nothing changes in the picture).
// Design and gate: work/me3_perf_map/static_worker_1222.md.
//
// UE3 draws the static meshes of the base pass from TStaticMeshDrawLists: per visible link a shared setup (sub_829DE248 /
// sub_829DEFF8), then per visible mesh SetMeshRenderState + DrawMesh. Two lists carry most of the cost:
//   sub_829D4ED8 (texture light maps)  -> per mesh sub_829DE640
//   sub_829D5448 (vertex light maps)   -> per mesh sub_829DF3E8
// The worker is to repeat the per-mesh part from host-side records: device bytes, the camera fix-up, the draw. This file
// measures whether that is sound. Per mesh it notes every low-level setter from the start of its setup to its draw:
//   sub_82E89FD0 / sub_82E8A0A8  VS / PS float constants (r4 register, r5 data, r6 count): device +0x780 / +0x1780
//   sub_82B64170                 texture + sampler r4: fetch constant device +0x480 + 24 i, texture pointer +0x3260 + 4 i
//   sub_82B63CC8                 stream r3: fetch +0x6F0 + 8 (17 - n), pointer +0x320C + 4 n, stride byte +0x3250 + n
//   sub_82B6CB50                 rasterizer: mode control +0x2948, depth bias +0x2A50..0x2A5F
//   sub_82B65490                 the indexed draw (r3 index buffer, r4 type, r5 start, r6 count)
// The vertex factories (sub_82A2FA60, sub_82AAD940, sub_8255F9D0) add view+0x220 (PreViewTranslation) to the mesh's
// LocalToWorld (mesh+0x30): that upload is stored without it, and the fix-up is checked bit for bit.
// Not replayable, counted by reason: a scissor (sub_82B63FD8), the LOD fade (sub_825CC958), instanced streams, no plain draw.
// Batching (work/me3_perf_map/prepass_batch_1222.md): the depth prepass lists are noted too: sub_82A11760 (links of 0x50
// bytes, setup sub_829C5088) and sub_82A11980 (0x58, sub_829C4D10). Their per-mesh part has no function of its own: the
// list is walked here first (visible meshes in the game's order), and a mesh runs from the previous draw, or its link's
// setup, to its draw. The mesh handed to sub_829C5A40 / sub_829C4F48 checks the walk. In every list, each later mesh of a
// link is compared with the link's first one: what differs says whether one batch could carry it.
// Every 16th mesh the device before and after is compared: a byte that changed outside the notes is a missed setter.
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
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include <fmt/format.h>

#include "me3_native_setters.h"

extern std::atomic<uint64_t> g_sa2_game_frames;

// me3_static_links.cpp (stage 0 of the static world renderer, a count): fed by the hooks below.
extern bool g_me3_static_links_open;
bool Me3StaticLinksOn();
void Me3StaticLinksConstants(bool pixel, const PPCContext& ctx, const uint8_t* base);
void Me3StaticLinksReason(int reason);
void Me3StaticLinksMesh(uint32_t mesh);
void Me3StaticLinksDraw(const uint8_t* base, bool before, uint32_t start, uint32_t count);
void Me3StaticLinksList(PPCContext& ctx, uint8_t* base, int list, PPCFunc* original);
void Me3StaticLinksSetup(PPCContext& ctx, uint8_t* base, PPCFunc* original);
static inline bool Links() { return g_me3_static_links_open && Me3StaticLinksOn(); }

REXCVAR_DECLARE(bool, me3_static_links_count);
REXCVAR_DECLARE(bool, me3_static_prepass);
REXCVAR_DECLARE(bool, me3_static_base);
REXCVAR_DEFINE_BOOL(me3_static_replay_compare, false, "ME3/Diagnostics",
                    "Static base-pass worker, step 1: record each static mesh's setter calls and compare them with its "
                    "previous frame's ('[static-replay]' lines every 10 s). Changes nothing")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace {

using Clock = std::chrono::steady_clock;
constexpr uint32_t kDevicePtr = 0x83A5F1A8u;
constexpr uint32_t kImageFrom = 0x480, kImageTo = 0x3308;                 // the fetch constants .. the last pointer
constexpr uint32_t kPrivateFrom = 0x2B00, kPrivateTo = 0x2F80;            // fences and flags (kDeltaPrivateUnread*)
enum Kind : uint8_t { kVs = 1, kPs, kWorld, kTexture, kStream, kRaster, kDraw, kKinds };
constexpr const char* kKindName[kKinds] = {"?", "VS constants", "PS constants", "world matrix", "texture", "stream",
                                           "rasterizer", "draw"};
enum Reason { kScissor, kFade, kInstanced, kNoDraw, kReasons };
constexpr const char* kReasonName[kReasons] = {"scissor", "LOD fade", "instanced", "no plain draw"};
constexpr int kVariants = 4;  // 0-1 the base pass (family 0), 2-3 the depth prepass (family 1)
constexpr const char* kVariantName[kVariants] = {"base, texture light map", "base, vertex light map", "prepass, position only",
                                                 "prepass, other"};
enum Fit { kFitConstants, kFitStreams, kFitTextures, kFitRaster, kFitNo, kFits };  // what a link's later mesh needs beyond its first

uint32_t L32(const uint8_t* base, uint32_t a) {
  uint32_t v;
  std::memcpy(&v, base + a, 4);
  return __builtin_bswap32(v);
}
float LF(const uint8_t* base, uint32_t a) {
  const uint32_t v = L32(base, a);
  float f;
  std::memcpy(&f, &v, 4);
  return f;
}
bool GuestOk(uint32_t a) { return a >= 0x10000u && a < 0xE0000000u; }

struct Entry {
  uint8_t kind;
  uint16_t at;    // register, texture or stream index
  uint32_t size;  // bytes in Record::bytes
};
struct Record {
  std::vector<Entry> entries;
  std::vector<uint8_t> bytes;
  uint32_t reasons = 0;
  void Clear() {
    entries.clear();
    bytes.clear();
    reasons = 0;
  }
  void Begin(Kind k, uint32_t at) { entries.push_back({k, uint16_t(at), 0}); }
  void Put(const void* p, size_t n) {
    const auto* b = static_cast<const uint8_t*>(p);
    bytes.insert(bytes.end(), b, b + n);
    entries.back().size += uint32_t(n);
  }
};
struct Kept {
  Record rec;
  float view[3] = {};
  uint32_t stable = 0;
  uint64_t frame = 0;
};
struct Window {
  Clock::time_point start{};
  uint64_t frames0 = 0;
  uint64_t lists[kVariants] = {}, list_ns[kVariants] = {}, mesh_ns[kVariants] = {}, timed[kVariants] = {},
           meshes[kVariants] = {}, links[kVariants] = {}, single[kVariants] = {};
  uint64_t fit[kVariants][kFits] = {}, repeats[kVariants] = {};  // repeats: the same index range as the link's first mesh
  uint64_t follower_checked[kVariants] = {}, follower_missed[kVariants] = {};
  uint64_t walked = 0, walk_bad = 0;
  uint64_t first = 0, same = 0, same_moved = 0, moved = 0, diff = 0, ready = 0, bytes = 0, entries = 0;
  uint64_t diff_kind[kKinds] = {}, reasons[kReasons] = {}, unreplayable = 0;
  uint64_t worlds = 0, world_bad = 0, no_world = 0;
  uint64_t images = 0, image_holes = 0;
  std::map<uint32_t, uint32_t> holes, diff_at;  // first unexplained device offset; kind << 16 | index of a difference
  std::string example;
};
// The list being drawn by this thread, and the mesh in it.
struct State {
  bool in_list = false, in_mesh = false, imaged = false;
  int variant = 0;
  uint32_t policy = 0, link_draws = 0, mesh = 0, view = 0, device = 0;
  uint64_t key = 0, outside_ns = 0;
  Clock::time_point start{};
  Record rec;
  std::vector<Record> leaders;  // of this link: the first mesh, and the first of each further culling side / depth bias
  std::vector<uint8_t> image, mask;
  struct Visible {
    uint32_t link, mesh, element, pass;
  };
  std::vector<Visible> walk;  // the prepass lists
  size_t next = 0;
};

std::mutex g_mutex;
Window g_windows[2];
std::unordered_map<uint64_t, Kept> g_kept;
thread_local State* t_state = nullptr;

uint64_t Ns(Clock::duration d) { return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(d).count()); }

bool On() {
  static const bool on = [] {
    const bool v = REXCVAR_GET(me3_static_replay_compare);
    if (v) REXLOG_INFO("[static-replay] compare mode on: static base-pass setups are recorded, nothing is replaced");
    return v;
  }();
  return on;
}
bool Counting() {  // me3_static_links.cpp takes the lists
  static const bool on = REXCVAR_GET(me3_static_links_count);
  return on;
}
State* Recording() {
  State* s = t_state;
  return s && s->in_mesh ? s : nullptr;
}

void Explain(State& s, uint32_t at, uint32_t n) {
  if (!s.imaged || at < kImageFrom || at + n > kImageTo) return;
  std::memset(s.mask.data() + (at - kImageFrom), 1, n);
}
// n device bytes at 'at', as the setter left them.
void PutDevice(State& s, const uint8_t* base, uint32_t at, uint32_t n) {
  s.rec.Put(base + s.device + at, n);
  Explain(s, at, n);
}

void Report(int family) {  // under g_mutex
  Window& g_w = g_windows[family];
  const auto now = Clock::now();
  const uint64_t frames = g_sa2_game_frames.load(std::memory_order_relaxed);
  if (g_w.start == Clock::time_point{}) {
    g_w.start = now;
    g_w.frames0 = frames;
    return;
  }
  if (now - g_w.start < std::chrono::seconds(10)) return;
  const double f = double(std::max<uint64_t>(1, frames - g_w.frames0));
  const int first_variant = family * 2;
  const uint64_t n = g_w.meshes[first_variant] + g_w.meshes[first_variant + 1];
  if (n) {
    const auto pct = [](uint64_t a, uint64_t b) { return b ? 100.0 * double(a) / double(b) : 0.0; };
    for (int v = first_variant; v < first_variant + 2; ++v) {
      const double mesh_ms = g_w.timed[v] ? double(g_w.mesh_ns[v]) / double(g_w.timed[v]) * double(g_w.meshes[v]) / f / 1e6
                                          : 0.0;
      REXLOG_INFO("[static-replay] {}: {:.1f} meshes in {:.1f} links a frame ({:.0f} % of the links draw one mesh); list "
                  "{:.3f} ms a frame, of it per mesh (could move) {:.3f} ms",
                  kVariantName[v], double(g_w.meshes[v]) / f, double(g_w.links[v]) / f, pct(g_w.single[v], g_w.links[v]),
                  double(g_w.list_ns[v]) / f / 1e6, mesh_ms);
      const uint64_t* fit = g_w.fit[v];
      REXLOG_INFO("[static-batch] {}: a frame {:.1f} meshes, {:.1f} follow a leader of their link: {:.1f} need constants "
                  "only, {:.1f} also streams, {:.1f} also textures, {:.1f} cannot follow; {:.1f} repeat the leader's mesh",
                  kVariantName[v], double(g_w.meshes[v]) / f, double(fit[0] + fit[1] + fit[2]) / f, double(fit[0]) / f,
                  double(fit[1]) / f, double(fit[2]) / f, double(fit[kFitRaster] + fit[kFitNo]) / f,
                  double(g_w.repeats[v]) / f);
      REXLOG_INFO("[static-batch-why] {}: a frame {:.1f} further leaders for another culling side or depth bias, {:.1f} for "
                  "another reason; followers with a missed setter: {} of {} checked",
                  kVariantName[v], double(fit[kFitRaster]) / f, double(fit[kFitNo]) / f, g_w.follower_missed[v],
                  g_w.follower_checked[v]);
    }
    const uint64_t again = g_w.same + g_w.diff;
    if (family == 1)
      REXLOG_INFO("[static-batch] prepass walk: {} draws matched our own walk of the list, {} did NOT", g_w.walked,
                  g_w.walk_bad);
    REXLOG_INFO("[static-replay] {} meshes: {} first seen, {} seen again: {:.3f} % the same, {} different; camera moved for "
                "{}, of those {:.3f} % the same; ready (twice the same in a row) {:.1f} %; not replayable {:.1f} %; "
                "{:.0f} bytes and {:.1f} setters a mesh; {} meshes kept",
                n, g_w.first, again, pct(g_w.same, again), g_w.diff, g_w.moved, pct(g_w.same_moved, g_w.moved),
                pct(g_w.ready, n), pct(g_w.unreplayable, n), double(g_w.bytes) / double(n),
                double(g_w.entries) / double(n), g_kept.size());
    std::string why;
    for (int r = 0; r < kReasons; ++r)
      if (g_w.reasons[r]) why += fmt::format(" {} {}", kReasonName[r], g_w.reasons[r]);
    for (int k = 1; k < kKinds; ++k)
      if (g_w.diff_kind[k]) why += fmt::format(" | differs in {}: {}", kKindName[k], g_w.diff_kind[k]);
    int shown = 0;
    for (const auto& [at, count] : g_w.diff_at)
      if (shown++ < 12) why += fmt::format(" [{} {}: {}]", kKindName[at >> 16], at & 0xFFFF, count);
    REXLOG_INFO("[static-replay] world matrix + camera offset: {} exact, {} NOT exact, {} meshes without one;{}", g_w.worlds,
                g_w.world_bad, g_w.no_world, why.empty() ? " nothing else" : why);
    std::string holes;
    shown = 0;
    for (const auto& [at, count] : g_w.holes)
      if (shown++ < 12) holes += fmt::format(" +{:X}: {}", at, count);
    REXLOG_INFO("[static-replay] missed setters: {} of {} checked meshes changed a device byte nobody noted{}{}",
                g_w.image_holes, g_w.images, holes.empty() ? "" : "; first offsets", holes);
    if (!g_w.example.empty()) REXLOG_INFO("[static-replay] example: {}", g_w.example);
  } else {
    REXLOG_INFO("[static-replay] no static mesh recorded in {} + {} lists", g_w.lists[first_variant],
                g_w.lists[first_variant + 1]);
  }
  g_w = Window{};
  g_w.start = now;
  g_w.frames0 = frames;
}

// What 'b' needs to follow 'a' in one batch (the same link, so the same shaders and shared state).
Fit FitOf(const Record& a, const Record& b, bool& repeats) {
  repeats = true;
  if (a.reasons || b.reasons || a.entries.size() != b.entries.size()) return repeats = false, kFitNo;
  Fit fit = kFitConstants;
  size_t at_a = 0, at_b = 0;
  for (size_t i = 0; i < a.entries.size(); ++i) {
    const Entry &x = a.entries[i], &y = b.entries[i];
    if (x.kind != y.kind || x.at != y.at || x.size != y.size) return repeats = false, kFitNo;
    if (std::memcmp(&a.bytes[at_a], &b.bytes[at_b], x.size) != 0) {
      if (x.kind == kStream) fit = std::max(fit, kFitStreams);
      if (x.kind == kTexture) fit = std::max(fit, kFitTextures);
      if (x.kind == kRaster) fit = kFitRaster;  // the highest so far, and it stays
      if (x.kind == kDraw) repeats = false;
    }
    at_a += x.size;
    at_b += y.size;
  }
  return fit;
}

// Index of the first differing entry, or -1.
int FirstDifference(const Record& a, const Record& b) {
  size_t at = 0;
  const size_t n = std::max(a.entries.size(), b.entries.size());
  for (size_t i = 0; i < n; ++i) {
    if (i >= a.entries.size() || i >= b.entries.size()) return int(i);
    const Entry &x = a.entries[i], &y = b.entries[i];
    if (x.kind != y.kind || x.at != y.at || x.size != y.size || std::memcmp(&a.bytes[at], &b.bytes[at], x.size) != 0)
      return int(i);
    at += x.size;
  }
  return -1;
}

void FinishMesh(State& s, const uint8_t* base, bool drawn, uint64_t ns) {
  s.in_mesh = false;
  if (!drawn) s.rec.reasons |= 1u << kNoDraw;
  bool world = false;
  for (const Entry& e : s.rec.entries) world |= e.kind == kWorld;
  uint32_t hole = 0;
  if (s.imaged) {
    const uint8_t* now = base + s.device + kImageFrom;
    for (uint32_t i = 0; i < kImageTo - kImageFrom; ++i) {
      const uint32_t at = kImageFrom + i;
      if (at == kPrivateFrom) i += kPrivateTo - kPrivateFrom;
      if (now[i] != s.image[i] && !s.mask[i]) {
        hole = kImageFrom + i;
        break;
      }
    }
  }
  const float view[3] = {LF(base, s.view + 0x220), LF(base, s.view + 0x224), LF(base, s.view + 0x228)};
  const uint64_t frame = g_sa2_game_frames.load(std::memory_order_relaxed);
  std::lock_guard lock(g_mutex);
  Window& w = g_windows[s.variant / 2];
  ++w.meshes[s.variant];
  if (s.link_draws <= 1) s.leaders.clear();
  Fit fit = kFitNo;
  bool repeats = false;
  for (const Record& leader : s.leaders) {
    bool same = false;
    const Fit f = FitOf(leader, s.rec, same);
    if (f < fit) fit = f, repeats = same;
  }
  if (fit >= kFitRaster) {  // the first mesh, another culling side / depth bias, or another shape of record
    if (s.link_draws > 1) ++w.fit[s.variant][fit];
    s.leaders.push_back(s.rec);
  } else {
    ++w.fit[s.variant][fit];
    w.repeats[s.variant] += repeats;
    if (s.imaged) ++w.follower_checked[s.variant], w.follower_missed[s.variant] += hole != 0;
  }
  if (!s.imaged && drawn) {  // the image checks' own cost stays out of the times
    ++w.timed[s.variant];
    w.mesh_ns[s.variant] += ns;
  }
  w.bytes += s.rec.bytes.size();
  w.entries += s.rec.entries.size();
  if (!world) ++w.no_world;
  if (s.imaged) {
    ++w.images;
    if (hole) {
      ++w.image_holes;
      ++w.holes[hole & ~3u];
    }
  }
  if (s.rec.reasons) {
    ++w.unreplayable;
    for (int r = 0; r < kReasons; ++r) w.reasons[r] += s.rec.reasons >> r & 1;
  }
  if (g_kept.size() > 60000) g_kept.clear();
  auto [it, fresh] = g_kept.try_emplace(s.key);
  Kept& k = it->second;
  if (fresh) {
    ++w.first;
  } else {
    const bool moved = std::memcmp(view, k.view, sizeof view) != 0;
    const int d = FirstDifference(k.rec, s.rec);
    w.moved += moved;
    if (d < 0) {
      ++w.same;
      w.same_moved += moved;
      ++k.stable;
      if (k.stable >= 2 && !s.rec.reasons) ++w.ready;
    } else {
      ++w.diff;
      k.stable = 0;
      const Entry& e = size_t(d) < s.rec.entries.size() ? s.rec.entries[size_t(d)] : k.rec.entries[size_t(d)];
      ++w.diff_kind[e.kind];
      ++w.diff_at[uint32_t(e.kind) << 16 | e.at];
      if (w.example.empty())
        w.example = fmt::format("mesh {:08X} ({}), entry {} of {}: {} {} differs from {} frames ago (then {} entries)",
                                s.mesh, kVariantName[s.variant], d, s.rec.entries.size(), kKindName[e.kind], e.at,
                                frame - k.frame, k.rec.entries.size());
    }
  }
  std::swap(k.rec, s.rec);
  std::memcpy(k.view, view, sizeof view);
  k.frame = frame;
}

void BeginMesh(State& s, const uint8_t* base, uint32_t mesh, uint32_t view, uint64_t key) {
  s.mesh = mesh;
  s.view = view;
  s.device = L32(base, kDevicePtr);
  s.key = key;
  s.rec.Clear();
  s.imaged = false;
  s.start = Clock::now();
  if (!GuestOk(s.device) || !GuestOk(s.view) || !GuestOk(mesh)) {
    static std::atomic<bool> told{false};
    if (!told.exchange(true))
      REXLOG_WARN("[static-replay] not recorded: device {:08X}, view {:08X}, mesh {:08X}", s.device, s.view, mesh);
    return;
  }
  static thread_local uint32_t turn = 0;
  if ((++turn & 15) == 0) {
    s.imaged = true;
    const uint8_t* from = base + s.device + kImageFrom;
    s.image.assign(from, from + (kImageTo - kImageFrom));
    s.mask.assign(kImageTo - kImageFrom, 0);
  }
  s.in_mesh = true;
  s.start = Clock::now();
}

void EndLink(State& s) {
  if (!s.policy) return;
  std::lock_guard lock(g_mutex);
  ++g_windows[s.variant / 2].links[s.variant];
  g_windows[s.variant / 2].single[s.variant] += s.link_draws == 1;
  s.policy = 0;
  s.link_draws = 0;
}

// The visible meshes of a prepass list, in the order the game draws them (r3 list, r5 visibility bitmap).
void WalkPrepass(State& s, const uint8_t* base, uint32_t list, uint32_t bits, uint32_t link_bytes) {
  s.walk.clear();
  s.next = 0;
  const uint32_t order = L32(base, list), count = L32(base, list + 4), links = L32(base, list + 0xC);
  const uint32_t words = L32(base, bits + 0x10) ? L32(base, bits + 0x10) : bits;
  if (count > 0x10000 || !count || !GuestOk(order) || !GuestOk(links)) return;
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t link = links + L32(base, order + 4 * i) * link_bytes;
    const uint32_t compact = L32(base, link), n = L32(base, link + 4), elements = L32(base, link + 0xC);
    const uint32_t passes = L32(base, link + 0x24) & 0x20000000u ? 2 : 1;
    if (n > 0x100000) return;
    for (uint32_t k = 0; k < n; ++k)
      if (L32(base, words + 4 * L32(base, compact + 8 * k)) & L32(base, compact + 8 * k + 4))
        for (uint32_t pass = 0; pass < passes; ++pass)
          s.walk.push_back({link, L32(base, elements + 12 * k + 4), k, pass});
  }
}
// The prepass: the next mesh of the walk starts here (list entry, after a link's setup, after a draw).
void BeginWalked(State& s, const uint8_t* base) {
  s.in_mesh = false;
  if (s.next >= s.walk.size()) return;
  const State::Visible& v = s.walk[s.next];
  if (v.link != s.policy) {
    EndLink(s);
    s.policy = v.link;
  }
  BeginMesh(s, base, v.mesh, s.view, (uint64_t(v.mesh) << 32 | v.link) * 8 + 4 + (v.pass & 1) + (s.variant - 2) * 2);
}

template <typename Original>
void DrawList(PPCContext& ctx, uint8_t* base, int variant, Original original, uint32_t link_bytes = 0) {
  if (!On() || t_state) {
    original(ctx, base);
    return;
  }
  static thread_local State state;
  State& s = state;
  s.in_list = true;
  s.in_mesh = false;
  s.variant = variant;
  s.policy = s.link_draws = 0;
  s.outside_ns = 0;
  t_state = &s;
  if (link_bytes) {
    WalkPrepass(s, base, ctx.r3.u32, ctx.r5.u32, link_bytes);
    s.view = ctx.r4.u32;
    BeginWalked(s, base);
  }
  const auto start = Clock::now();
  original(ctx, base);
  const auto end = Clock::now();
  if (s.in_mesh) {
    ++s.link_draws;
    FinishMesh(s, base, false, 0);
  }
  EndLink(s);
  t_state = nullptr;
  s.in_list = false;
  std::lock_guard lock(g_mutex);
  Window& w = g_windows[variant / 2];
  ++w.lists[variant];
  const uint64_t all = Ns(end - start);
  w.list_ns[variant] += all > s.outside_ns ? all - s.outside_ns : 0;
  Report(variant / 2);
}

template <typename Original>
void SetupMesh(PPCContext& ctx, uint8_t* base, int variant, Original original) {
  State* const s = t_state;
  if (!s || s->variant != variant) {
    original(ctx, base);
    return;
  }
  const auto before = Clock::now();
  if (s->in_mesh) FinishMesh(*s, base, false, 0);  // the previous mesh's draw was not the plain one
  const uint32_t policy = ctx.r3.u32, mesh = ctx.r6.u32, pass = ctx.r7.u32, element = ctx.r8.u32;
  if (policy != s->policy) EndLink(*s);
  s->policy = policy;
  ++s->link_draws;
  BeginMesh(*s, base, mesh, ctx.r4.u32, (uint64_t(mesh) << 32 | element) * 8 + (pass & 1));
  s->outside_ns += Ns(s->start - before);
  original(ctx, base);
}

}  // namespace

// From me3_perf_hooks.cpp's hooks of the two XDK constant setters (r4 register, r5 data, r6 count), before the upload.
bool Me3PrepassBatchArmed();  // me3_prepass_batch.cpp: the same uploads, for its groups
void Me3PrepassBatchConstants(bool pixel, const PPCContext& ctx, const uint8_t* base);
bool Me3BaseBatchArmed();  // me3_base_batch.cpp: the same for the main colour pass
void Me3BaseBatchConstants(bool pixel, const PPCContext& ctx);
bool Me3BaseBatchList(PPCContext& ctx, uint8_t* base, int kind);
bool Me3StaticBaseList(PPCContext& ctx, uint8_t* base, int kind, PPCFunc* original);  // me3_static_base.cpp
void Me3StaticBaseOtherTime(int kind, int64_t ns, uint64_t draws);
void Me3StaticBaseMesh(uint32_t policy, uint32_t mesh);
extern bool g_me3_static_base_checking;
extern bool g_me3_static_light_checking;  // me3_static_light.cpp
void Me3StaticLightMesh(uint32_t policy, uint32_t mesh);
extern std::atomic<uint64_t> g_me2_draws_total;
struct Me3StaticBaseOther {  // times a list as it is without me3_static_base
  static bool On() {
    static const bool on = REXCVAR_GET(me3_static_base);
    return on;
  }
  int kind;
  uint64_t draws = g_me2_draws_total.load(std::memory_order_relaxed);
  Clock::time_point start = On() ? Clock::now() : Clock::time_point{};
  explicit Me3StaticBaseOther(int kind) : kind(kind) {}
  ~Me3StaticBaseOther() {
    if (On()) Me3StaticBaseOtherTime(kind, std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count(),
                                     g_me2_draws_total.load(std::memory_order_relaxed) - draws);
  }
};
void Me3StaticReplayConstants(bool pixel, const PPCContext& ctx, const uint8_t* base) {
  if (Links()) return Me3StaticLinksConstants(pixel, ctx, base);
  if (Me3PrepassBatchArmed()) {
    Me3PrepassBatchConstants(pixel, ctx, base);
    return;
  }
  if (Me3BaseBatchArmed()) {
    Me3BaseBatchConstants(pixel, ctx);
    return;
  }
  State* const s = Recording();
  if (!s) return;
  const uint32_t reg = ctx.r4.u32, src = ctx.r5.u32, count = ctx.r6.u32, bytes = count * 16;
  if (reg + count > 256 || !count) return;
  Explain(*s, (pixel ? 0x1780u : 0x780u) + reg * 16, bytes);
  if (!pixel && count == 4 && std::memcmp(base + src, base + s->mesh + 0x30, 48) == 0 &&
      std::memcmp(base + src + 60, base + s->mesh + 0x6C, 4) == 0) {
    bool exact = true, plain = true;
    for (uint32_t i = 0; i < 3; ++i) {
      const float mesh = LF(base, s->mesh + 0x60 + 4 * i);
      const float sum = LF(base, s->view + 0x220 + 4 * i) + mesh;
      const float got = LF(base, src + 48 + 4 * i);
      exact &= std::memcmp(&sum, &got, 4) == 0;
      plain &= std::memcmp(&mesh, &got, 4) == 0;
    }
    if (exact || !plain) {
      s->rec.Begin(kWorld, reg);
      s->rec.Put(base + s->mesh + 0x30, 64);
      std::lock_guard lock(g_mutex);
      Window& w = g_windows[s->variant / 2];
      ++(exact ? w.worlds : w.world_bad);
      return;
    }
  }
  s->rec.Begin(pixel ? kPs : kVs, reg);
  s->rec.Put(base + src, bytes);
}
// A bound shader's own constant block, loaded before the draw (me2_constant_blocks.cpp): the shaders alone decide it, so a
// replay loads it the same way and does not record it.
void Me3StaticReplayBlock(uint32_t device, uint32_t at, uint32_t bytes) {
  if (State* const s = Recording(); s && device == s->device) Explain(*s, at, bytes);
}
// The atomic-free test for the hooks of hot setters.
bool Me3StaticReplayRecording() { return Links() || Recording() != nullptr || Me3PrepassBatchArmed() || Me3BaseBatchArmed(); }

REX_EXTERN(__imp__sub_829D4ED8);
REX_HOOK_RAW(sub_829D4ED8) {
  if (Counting()) return Me3StaticLinksList(ctx, base, 2, __imp__sub_829D4ED8);
  if (!On() && Me3StaticBaseList(ctx, base, 1, __imp__sub_829D4ED8)) return;
  Me3StaticBaseOther other(1);
  if (!On() && Me3BaseBatchList(ctx, base, 1)) return;
  DrawList(ctx, base, 0, __imp__sub_829D4ED8);
}
REX_EXTERN(__imp__sub_829D5448);
REX_HOOK_RAW(sub_829D5448) {
  if (Counting()) return Me3StaticLinksList(ctx, base, 3, __imp__sub_829D5448);
  if (!On() && Me3StaticBaseList(ctx, base, 0, __imp__sub_829D5448)) return;
  Me3StaticBaseOther other(0);
  if (!On() && Me3BaseBatchList(ctx, base, 0)) return;
  DrawList(ctx, base, 1, __imp__sub_829D5448);
}

// The third list has no static replay: only the groups. Its two callers' generated code calls sub_829D5278 (2026-12-22).
REX_EXTERN(__imp__sub_829D5278);
REX_HOOK_RAW(sub_829D5278) {
  if (Counting()) return Me3StaticLinksList(ctx, base, 4, __imp__sub_829D5278);
  if (!On() && Me3StaticBaseList(ctx, base, 2, __imp__sub_829D5278)) return;
  Me3StaticBaseOther other(2);
  if (!On() && Me3BaseBatchList(ctx, base, 2)) return;
  __imp__sub_829D5278(ctx, base);
}

REX_EXTERN(__imp__sub_829DE640);
REX_HOOK_RAW(sub_829DE640) { SetupMesh(ctx, base, 0, __imp__sub_829DE640); }
REX_EXTERN(__imp__sub_829DF3E8);
REX_HOOK_RAW(sub_829DF3E8) { SetupMesh(ctx, base, 1, __imp__sub_829DF3E8); }

REX_EXTERN(__imp__sub_82B64170);
REX_HOOK_RAW(sub_82B64170) {  // texture and sampler
  const uint32_t index = ctx.r4.u32;
  {
    Me3SetterCensus census(kMe3CensusTexture, base, 0x480 + 24 * (index & 31), 24);
    __imp__sub_82B64170(ctx, base);
  }
  if (State* const s = Recording()) {
    if (index >= 26) return;
    s->rec.Begin(kTexture, index);
    PutDevice(*s, base, 0x480 + 24 * index, 24);
    PutDevice(*s, base, 0x3260 + 4 * index, 4);
  }
}

REX_EXTERN(__imp__sub_82B63CC8);
REX_HOOK_RAW(sub_82B63CC8) {  // stream source
  const uint32_t stream = ctx.r3.u32, instances = ctx.r8.u32;
  if (!Me3NativeStream(ctx, base)) __imp__sub_82B63CC8(ctx, base);
  if (instances > 1 && Links()) Me3StaticLinksReason(2);
  if (State* const s = Recording()) {
    if (stream >= 16) return;
    if (instances > 1) s->rec.reasons |= 1u << kInstanced;
    s->rec.Begin(kStream, stream);
    PutDevice(*s, base, 0x6F0 + 8 * (17 - stream), 8);
    PutDevice(*s, base, 0x320C + 4 * stream, 4);
    PutDevice(*s, base, 0x3250 + stream, 1);
  }
}

REX_EXTERN(__imp__sub_82B6CB50);
REX_HOOK_RAW(sub_82B6CB50) {  // rasterizer state
  if (!Me3NativeRaster(ctx, base)) __imp__sub_82B6CB50(ctx, base);
  if (State* const s = Recording()) {
    s->rec.Begin(kRaster, 0);
    PutDevice(*s, base, 0x2948, 4);
    PutDevice(*s, base, 0x2A50, 16);
  }
}

REX_EXTERN(__imp__sub_82B63FD8);
REX_HOOK_RAW(sub_82B63FD8) {  // scissor
  if (Links()) Me3StaticLinksReason(0);
  if (State* const s = Recording()) s->rec.reasons |= 1u << kScissor;
  __imp__sub_82B63FD8(ctx, base);
}

REX_EXTERN(__imp__sub_825CC958);
REX_HOOK_RAW(sub_825CC958) {  // PS bool constant: the LOD fade
  if (Links()) Me3StaticLinksReason(1);
  if (State* const s = Recording()) s->rec.reasons |= 1u << kFade;
  __imp__sub_825CC958(ctx, base);
}

REX_EXTERN(__imp__sub_82B65490);
REX_HOOK_RAW(sub_82B65490) {  // RHIDrawIndexedPrimitive
  if (Links()) {
    Me3StaticLinksDraw(base, true, ctx.r5.u32, ctx.r6.u32);
    __imp__sub_82B65490(ctx, base);
    Me3StaticLinksDraw(base, false, 0, 0);
    return;
  }
  State* const s = Recording();
  if (!s) {
    __imp__sub_82B65490(ctx, base);
    return;
  }
  const uint32_t args[4] = {GuestOk(ctx.r3.u32) ? L32(base, ctx.r3.u32 + 8) : 0, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32};
  s->rec.Begin(kDraw, 0);
  s->rec.Put(args, sizeof args);
  Explain(*s, 0x31F4, 4);  // the index buffer: set by the draw, cleared after it
  __imp__sub_82B65490(ctx, base);
  const auto end = Clock::now();
  if (s->variant >= 2) ++s->link_draws;
  FinishMesh(*s, base, true, Ns(end - s->start));
  if (s->variant >= 2) {
    ++s->next;
    BeginWalked(*s, base);
  }
  s->outside_ns += Ns(Clock::now() - end);
}

// The prepass lists (me3-nx: RenderPrePass sub_82A0C5C8 calls them with (list, view, view+0x544)).
REX_EXTERN(__imp__sub_82A11760);
bool Me3PrepassBatchList(PPCContext& ctx, uint8_t* base);  // me3_prepass_batch.cpp
bool Me3StaticPrepassList(PPCContext& ctx, uint8_t* base, PPCFunc* original);  // me3_static_prepass.cpp
bool Me3StaticPrepassChecking();
void Me3StaticPrepassOtherTime(int64_t ns, uint64_t draws);
extern std::atomic<uint64_t> g_me2_draws_total;
struct Me3StaticPrepassOther {
  static bool On() {
    static const bool on = REXCVAR_GET(me3_static_prepass);
    return on;
  }
  uint64_t draws = g_me2_draws_total.load(std::memory_order_relaxed);
  Clock::time_point start = On() ? Clock::now() : Clock::time_point{};
  ~Me3StaticPrepassOther() {
    if (On()) Me3StaticPrepassOtherTime(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count(),
                                       g_me2_draws_total.load(std::memory_order_relaxed) - draws);
  }
};
void Me3StaticPrepassMesh(uint32_t policy, uint32_t mesh, uint32_t pass);
REX_HOOK_RAW(sub_82A11760) {
  if (Counting()) return Me3StaticLinksList(ctx, base, 0, __imp__sub_82A11760);
  if (!On() && Me3StaticPrepassList(ctx, base, __imp__sub_82A11760)) return;
  Me3StaticPrepassOther other;  // times the list as it is without it
  if (!On() && Me3PrepassBatchList(ctx, base)) return;
  DrawList(ctx, base, 2, __imp__sub_82A11760, 0x50);
}
REX_EXTERN(__imp__sub_82A11980);
REX_HOOK_RAW(sub_82A11980) {
  if (Counting()) return Me3StaticLinksList(ctx, base, 1, __imp__sub_82A11980);
  DrawList(ctx, base, 3, __imp__sub_82A11980, 0x58);
}

namespace {
// A link's shared setup: its setter calls are not the first mesh's.
template <typename Original>
void SetupLink(PPCContext& ctx, uint8_t* base, int variant, Original original) {
  State* const s = Recording();
  const bool mine = s && s->variant == variant;
  if (mine) s->in_mesh = false;
  original(ctx, base);
  if (mine) BeginWalked(*s, base);
}
void CheckWalk(int variant, uint32_t mesh) {
  State* const s = Recording();
  if (!s || s->variant != variant) return;
  std::lock_guard lock(g_mutex);
  ++(mesh == s->mesh ? g_windows[1].walked : g_windows[1].walk_bad);
}
}  // namespace
REX_EXTERN(__imp__sub_829C5088);
REX_HOOK_RAW(sub_829C5088) {
  if (Links()) return Me3StaticLinksSetup(ctx, base, __imp__sub_829C5088);
  SetupLink(ctx, base, 2, __imp__sub_829C5088); }
REX_EXTERN(__imp__sub_829C4D10);
REX_HOOK_RAW(sub_829C4D10) {
  if (Links()) return Me3StaticLinksSetup(ctx, base, __imp__sub_829C4D10);
  SetupLink(ctx, base, 3, __imp__sub_829C4D10); }
REX_EXTERN(__imp__sub_829C5A40);
REX_HOOK_RAW(sub_829C5A40) {  // (policy, view, mesh, pass)
  if (Links()) Me3StaticLinksMesh(ctx.r5.u32);
  if (Me3StaticPrepassChecking()) [[unlikely]] Me3StaticPrepassMesh(ctx.r3.u32, ctx.r5.u32, ctx.r6.u32);
  if (g_me3_static_base_checking) [[unlikely]] Me3StaticBaseMesh(ctx.r3.u32, ctx.r5.u32);
  if (g_me3_static_light_checking) [[unlikely]] Me3StaticLightMesh(ctx.r3.u32, ctx.r5.u32);
  CheckWalk(2, ctx.r5.u32);
  __imp__sub_829C5A40(ctx, base);
}
REX_EXTERN(__imp__sub_829C4F48);
REX_HOOK_RAW(sub_829C4F48) {  // (policy, view, primitive, mesh, pass)
  if (Links()) Me3StaticLinksMesh(ctx.r6.u32);
  CheckWalk(3, ctx.r6.u32);
  __imp__sub_829C4F48(ctx, base);
}
