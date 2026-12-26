// ME3 (2026-12-23): me3_own_visibility_check, "our own visibility" as a count beside Umbra (work/me3_perf_map/own_visibility_1223.md).
// Nothing here changes what the game draws, except the trial me3_own_visibility_trial_s. In the main view's Umbra call (sub_82FF46B0, UE3's render thread):
//   before: walk the scene's octree (FScene+0x44C0), frustum and distance tests, and decide per object from its own earlier
//           counts whether we would show it (the camera rules and retest rates of me3_umbra_latent);
//   during: note the objects Umbra finds visible (sub_82AC4380);
//   after:  test the box of EVERY object in view on the GPU, drawn as Umbra's own boxes. The decisions use only the counts a
//           real version would have asked for ('due'); all counts together say what was visible that very frame, so both
//           Umbra's and our 'hidden' can be proved wrong.
// The depth is the one Umbra's visible set made: a real version draws its own set. The box of an object counts, not its shape.
//
// me3_own_visibility is that real version: Me3OwnVisLive() takes the place of the whole call. The commander gets what Umbra would send it:
// command 0 (start), every object we show through sub_82AC4380, the depth pass (sub_82AC3D10), then the boxes that are due in ONE batch,
// and command 1 (end). No rounds, nothing read back in the frame. With the check on too, all boxes in view are tested, as a proof.
//
// The search has two halves. The game thread asks for it (sub_82FF3F10: command 1 to Umbra's own two threads, before the frame's render
// command is queued), the render thread collects it (sub_82FF46B0). An answer nobody collects fills Umbra's queues and stops the game, so
// both halves are left out together: a note per camera, in order, says whether Umbra was asked. The game thread leaves out only the camera
// the render thread took over the time before; if our search then cannot run, the render thread asks Umbra itself.
#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "../src/cpu/sa2_hot_common.h"
#include "renut_engine/gpu/backend/draw_batch.h"

REXCVAR_DEFINE_BOOL(me3_own_visibility_check, false, "ME3/Diagnostics",
                    "Count beside Umbra which objects a visibility search of our own would show ('[own-vis]' lines every 10 s). "
                    "The picture stays; slower: a GPU test for every object in view. Needs me3_umbra_latent")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(me3_own_visibility_trial_s, 0, "ME3/Diagnostics",
                     "me3_own_visibility_check: really leave out the objects we would hide, off and on in turn every this many seconds "
                     "(draws a frame of both halves in the log); 0 = only count")
    .range(0, 600)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_own_visibility, false, "ME3/Renderer",
                    "Our own visibility search for the main view instead of Umbra's: one walk of the scene's tree, answers from earlier frames, one "
                    "batch of box tests after the depth pass (A/B target 239). Needs me3_umbra_latent")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(me3_own_visibility_new_max, 0, "ME3/Renderer",
                     "me3_own_visibility: at most this many static objects without an answer yet are drawn at once (after a turn or a cut), the largest "
                     "on the screen first; the others are tested first and drawn as soon as a pixel of theirs counts, a few frames later. "
                     "0 = draw them all (A/B target 248)")
    .range(0, 4000)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_DOUBLE(me3_own_visibility_new_area, 1.0, "ME3/Renderer",
                      "me3_own_visibility_new_max: an object whose box covers more than this part of the screen, in percent, is always drawn at once")
    .range(0.0, 100.0)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_own_visibility_zoom, true, "ME3/Renderer",
                    "me3_own_visibility_new_max: a zoom (aiming) does not make the answer 'visible' of an object worthless, so what was on the screen "
                    "stays there; false = as before 2026-12-25: objects flicker when aim is pressed or released")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_own_visibility_doors, false, "ME3/Renderer",
                    "me3_own_visibility: when an object that stood still begins to move (a door), draw what lies behind it at once instead of after "
                    "the first tests that count it (A/B target 265)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_own_visibility_quick, false, "ME3/Renderer",
                    "me3_own_visibility: when a hidden object turns out visible, test the hidden ones around it at once, and draw them too when "
                    "several turn visible together (A/B target 266; 267 both)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(me3_own_visibility_lead, 0, "ME3/Renderer",
                     "me3_own_visibility: while the camera moves, the boxes tested are larger by the way it goes in this many frames, so that what comes "
                     "out from behind something is found before it does; 0 = off (A/B target 268)")
    .range(0, 30)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(me3_own_visibility_lead_most, 40, "ME3/Renderer",
                     "me3_own_visibility_lead: the most a box grows on each side (units, 100 = 1 m)")
    .range(0, 500)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(me3_own_visibility_quick_moving, 40, "ME3/Renderer",
                     "me3_own_visibility_quick: while the camera moves, draw at most this many objects a frame beside others that turned visible")
    .range(0, 200)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(me3_own_visibility_retest_moving, 4, "ME3/Renderer",
                     "me3_own_visibility: while the camera moves, a hidden object is tested again after this many frames (4 when it stands still)")
    .range(1, 4)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(me3_own_visibility_return_move, 500, "ME3/Renderer",
                     "me3_own_visibility: an object that comes back into view keeps its old answer 'hidden' only while the camera has moved less than this "
                     "since (units, 100 = 1 m)")
    .range(0, 500)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_own_visibility_views_log, false, "ME3/Diagnostics", "Log the views that are searched each frame ('[own-vis-views]')")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DECLARE(int32_t, me3_umbra_latent);
REXCVAR_DECLARE(int32_t, me3_cull_small_factor);
REXCVAR_DECLARE(int32_t, me3_cull_small_max_radius);
REXCVAR_DECLARE(int32_t, me3_cull_small_min_distance);

extern std::atomic<uint64_t> g_sa2_game_frames;
extern std::atomic<uint64_t> g_me2_draws_total;

#if SA2_RENUT_RENDERER
// me3_occlusion_queries.cpp
bool Me3OwnVisMainView(const uint8_t* base, uint32_t view);
bool Me3OwnVisCamera(uint64_t then, uint64_t now, float& rot, float& move);  // false: a cut between, or not kept
bool Me3OwnVisSameShot(uint64_t then, uint64_t now, float& rot, float& move);  // the same, but a zoom between does not matter
bool Me3OwnVisOnScreen(const float lo[3], const float hi[3], uint64_t frame);
uint64_t Me3OwnVisIssue();
bool Me3QueryCount(uint64_t seq, uint32_t& count);
// me3_native_umbra_tests.cpp
bool Me3OwnVisQueue(PPCContext& ctx, uint8_t* base, uint32_t commander, renut::gpu::BoxDraws* boxes, bool keep_state);
namespace banjo::renut_gpu {
bool Me3AbTargetOn(int target);  // banjo_renut_tuning.cpp
}
REX_EXTERN(sub_82AC4AF0);
REX_EXTERN(sub_82AC4380);
REX_EXTERN(sub_82AC3D10);
REX_EXTERN(sub_82FF87B0);  // enter / leave a critical section
REX_EXTERN(sub_830E5F88);
REX_EXTERN(sub_82FF8D60);  // send what a command writer holds
REX_EXTERN(__imp__sub_82FF3F10);

namespace me3_static {  // me3_static_ahead.cpp
void AheadMake(PPCContext& ctx, uint8_t* base, uint32_t view, uint32_t scene);
void AheadMark(int point);
void HelperKick(PPCContext& ctx, uint8_t* base, uint32_t view, uint32_t scene);  // me3_static_helper.cpp
}  // namespace me3_static

namespace {
using sa2::hot::Ld32;
using sa2::hot::Raw;
using Clock = std::chrono::steady_clock;

constexpr uint64_t kConfirm = 2, kMaxAge = 10, kTurnAge = 150, kRetestVisible = 8, kRetestHidden = 4,
                   kLongestHold = 10;  // me3_own_visibility_new_max: drawn without an answer after so many frames
constexpr float kRot = 0.5f, kMove = 500.0f;
constexpr uint32_t kSeen = 100;     // counts from here on are 'clearly' visible
constexpr size_t kMaxTests = 1600;  // a frame: the query records are 16,384

inline float LdF(const uint8_t* base, uint32_t a) {
  const uint32_t v = Ld32(base, a);
  float f;
  std::memcpy(&f, &v, 4);
  return f;
}
inline bool Plausible(uint32_t va) { return va >= 0x10000u && va < 0xFFFF0000u; }

struct Box {
  float lo[3], hi[3];
};
struct Object {
  uint32_t id = 0;
  uint64_t frame = 0, entered = 0;  // last frame in view; the frame it came into view
  uint64_t umbra = 0;               // last frame Umbra showed it
  bool ever = false;                // Umbra has shown it since we know it
  // the simulated state: due counts only
  bool any = false, zero = false;
  uint32_t against = 0;
  uint64_t counted = 0, issued = 0;
  Box box{};
  uint32_t wrong_ours = 0, wrong_umbra = 0;  // frames in a row
  bool told = false, hidden = false;
  uint64_t unsure = 0;   // me3_own_visibility_new_max: the frame since which there is no usable answer; 0: there is one
  bool let = false, held = false;  // drawn all the same; left out until its test counts
  Box last{};              // me3_own_visibility_doors: its box the frame before
  uint64_t rests = 0;      // it has not moved since this frame
  bool ahead = false;      // me3_own_visibility_lead: it was hidden, and its larger box turned out visible
  uint64_t early = 0;      // drawn before its tests count, since this frame; 0: no
};
std::unordered_map<uint32_t, Object> g_objects;

struct Seen {  // an object in view this frame
  uint32_t primitive, record;
  Box box;
  Object* o;
  bool is_static, shown, due, inside, child;
  uint32_t bits;  // Umbra's own word about it (UmbraBits)
};
std::vector<Seen> g_view;

struct Test {
  uint64_t seq;
  uint32_t primitive, id;
  Box box;
  bool ours, umbra, due, ever;
  bool grown = false;
  bool probe = false;  // with the check: the larger box of me3_own_visibility_lead, for the decision only
  uint8_t why = 0;  // left out because of: 0 a fresh count, 1 an old one (it came back into view), 2 me3_own_visibility_new_max
};
struct Batch {
  uint64_t frame;
  std::vector<Test> tests;
};
std::deque<Batch> g_batches;

struct Side {
  uint64_t shown = 0, shown_static = 0, empty = 0, wrong = 0, wrong_clear = 0, runs[4] = {};
};
struct Stats {
  uint64_t frames = 0, scene = 0, nodes = 0, in_view = 0, near_enough = 0, both = 0, ours_only = 0, never = 0, no_object = 0, outside = 0,
           outside_near = 0, inside = 0, due_visible = 0, due_hidden = 0, due_new = 0, tests = 0, counted = 0, lost = 0, not_queued = 0,
           pending = 0, over = 0, off_screen = 0, never_px = 0, walk_us = 0, decide_us = 0, worst = 0;
  uint64_t why[3] = {}, why_px[3] = {};
  uint64_t flags[4][2] = {}, depth_bit = 0, depth_component = 0, children = 0, parents_near = 0, bits[2][2][2] = {}, culled_wrong = 0;
  Side ours, umbra;
} g_s;
bool g_check = false, g_live = false;
// Umbra's object table (the tree at 0x8398A070, 82FFFAD8 / 82FF4F28 / 83000068): the word with its three properties.
constexpr uint32_t kTree = 0x8398A070u, kEnabled = 0x00040000u, kProperty1 = 0x04000000u, kOccluder = 0x08000000u;
uint32_t UmbraBits(const uint8_t* base, uint32_t primitive) {  // 0: unknown
  const uint32_t component = Ld32(base, primitive + 8), object = Plausible(component) ? Ld32(base, component + 0x1C0) : 0;
  if (!Plausible(object)) return 0;
  const uint32_t id = Ld32(base, object + 0xC), holder = Ld32(base, kTree + 8), pages = Plausible(holder) ? Ld32(base, holder) : 0;
  if (id >= 1u << 20 || !Plausible(pages)) return 0;
  const uint32_t page = Ld32(base, pages + 4 * (id >> 8));
  return Plausible(page) ? Ld32(base, page + (id & 255) * 0x50 + 4) : 0;
}
Clock::time_point g_since{};
uint64_t g_frame = 0;
uint32_t g_commander = 0;
bool g_active = false;
int g_samples = 0, g_outside_samples = 0;
float g_planes[5][4];
// The trial: what the frames of each half drew. The 30 frames after a switch are left out.
struct Half {
  uint64_t frames = 0, draws = 0;
} g_half[2];
uint64_t g_left_out = 0;
bool g_apply = false;
void Trial() {
  static const int32_t period = REXCVAR_GET(me3_own_visibility_trial_s);
  if (!period) return;
  static const Clock::time_point start = Clock::now();
  static uint64_t switched = 0, last_frame = 0, last_draws = 0;
  const uint64_t draws = g_me2_draws_total.load(std::memory_order_relaxed);
  if (g_frame == last_frame + 1 && g_frame > switched + 30) ++g_half[g_apply].frames, g_half[g_apply].draws += draws - last_draws;
  last_frame = g_frame;
  last_draws = draws;
  const bool on = std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - start).count() / period & 1;
  if (on == g_apply) return;
  const double f = double(std::max<uint64_t>(1, g_half[g_apply].frames));
  REXLOG_INFO("[own-vis] trial {} ends: {:.1f} draws a frame over {} frames, {:.1f} objects left out a frame; now {}", g_apply ? "ON" : "OFF",
              g_half[g_apply].draws / f, g_half[g_apply].frames, g_left_out / double(std::max<uint64_t>(1, g_frame - switched)), on ? "ON" : "OFF");
  g_half[g_apply] = {};
  g_left_out = 0;
  g_apply = on;
  switched = g_frame;
}

float Distance2(const float eye[3], const Box& b) {
  float d = 0;
  for (int c = 0; c < 3; ++c) {
    const float v = eye[c] < b.lo[c] ? b.lo[c] - eye[c] : eye[c] > b.hi[c] ? eye[c] - b.hi[c] : 0.0f;
    d += v * v;
  }
  return d;
}
// The game's draw distance (82AC3E90) with the size rule of me3_perf_hooks.cpp.
bool NearEnough(const uint8_t* base, uint32_t rec, bool is_static, float d2) {
  static const float factor = float(REXCVAR_GET(me3_cull_small_factor)), max_radius = float(REXCVAR_GET(me3_cull_small_max_radius)),
                     least = float(REXCVAR_GET(me3_cull_small_min_distance));
  float max2 = LdF(base, rec + 0x30);
  const float r = LdF(base, rec + 0x28);
  if (is_static && factor > 0 && r > 0 && r <= max_radius) {
    const float reach = std::max(r * factor, least);
    max2 = std::min(max2, reach * reach);
  }
  return !(d2 > max2) && !(d2 < LdF(base, rec + 0x2C));
}
bool Holds(const Box& counted, const Box& now) {  // as NearlyContains
  for (int c = 0; c < 3; ++c) {
    const float slack = 1.0f + 0.01f * (counted.hi[c] - counted.lo[c]);
    if (now.lo[c] < counted.lo[c] - slack || now.hi[c] > counted.hi[c] + slack) return false;
  }
  return true;
}
bool Hidden(const Object& o, const Box& box) {
  if (!o.any || !o.zero || !Holds(o.box, box)) return false;
  float rot, move;
  if (!Me3OwnVisCamera(o.counted, g_frame, rot, move) || move > kMove) return false;
  const uint64_t age = g_frame - o.counted;
  if (age <= kMaxAge) return rot <= kRot || Me3OwnVisOnScreen(o.box.lo, o.box.hi, o.counted);
  static const float back = float(REXCVAR_GET(me3_own_visibility_return_move));
  return age <= kTurnAge && move <= back && o.entered > o.counted && Me3OwnVisOnScreen(o.box.lo, o.box.hi, o.counted);
}
struct Held {  // me3_own_visibility_new_max, since the last report
  uint64_t held = 0, most = 0, unsure_most = 0, frames = 0, late = 0, late_clear = 0, late_frames = 0, longest = 0, given_up = 0, large = 0, big = 0, sizes[4] = {};
} g_h;
struct Flip {  // a hidden object that a test found visible
  Box box;
  uint64_t frame;
};
std::vector<Flip> g_flips;
struct React {  // me3_own_visibility_doors, _quick, since the last report
  uint64_t doors = 0, door_frames = 0, door_shown = 0, flips = 0, bursts = 0, burst_shown = 0, tests = 0, shown = 0, useful = 0, saved = 0, nothing = 0, most = 0, over = 0;
} g_r;
void EndRun(uint32_t& run, Side& side) {
  if (run) ++side.runs[run <= 2 ? 0 : run <= 5 ? 1 : run <= 10 ? 2 : 3];
  run = 0;
}

void Collect() {
  while (!g_batches.empty()) {
    Batch& b = g_batches.front();
    const bool late = g_frame > b.frame + 6;
    size_t left = 0;
    for (Test& t : b.tests) {
      uint32_t count = 0;
      if (!Me3QueryCount(t.seq, count)) {
        if (late) ++g_s.lost;
        else b.tests[left++] = t;
        continue;
      }
      ++g_s.counted;
      if (t.probe) {
      } else if (t.ever) {
        const auto judge = [&](bool shown, Side& side) {
          if (shown) side.empty += !count;
          else side.wrong += count != 0, side.wrong_clear += count >= kSeen;
        };
        judge(t.ours, g_s.ours);
        if (!t.ours && count >= kSeen) ++g_s.why[t.why], g_s.why_px[t.why] += count;
        judge(t.umbra, g_s.umbra);
      } else {
        g_s.never_px += count >= kSeen;
      }
      const auto it = g_objects.find(t.primitive);
      if (it == g_objects.end() || it->second.id != t.id) continue;
      Object& o = it->second;
      if (t.ever && !t.probe) {
        if (!t.ours && count >= kSeen) ++o.wrong_ours;
        else EndRun(o.wrong_ours, g_s.ours);
        if (!t.umbra && count >= kSeen) ++o.wrong_umbra;
        else EndRun(o.wrong_umbra, g_s.umbra);
      }
      if (!t.due || (o.any && o.counted > b.frame)) continue;
      if (count) {
        if (o.held && b.frame >= o.unsure) {
          const uint64_t late = g_frame - o.unsure;
          ++g_h.late, ++g_h.sizes[count < 1000 ? 0 : count < 5000 ? 1 : count < 20000 ? 2 : 3], g_h.big = std::max<uint64_t>(g_h.big, count), g_h.late_clear += count >= kSeen, g_h.late_frames += late, g_h.longest = std::max(g_h.longest, late);
          o.held = false;
        }
        if (g_live && o.zero && o.hidden && o.frame + 1 >= g_frame) g_flips.push_back({t.box, b.frame});
        if (o.early && b.frame >= o.early) ++g_r.useful, g_r.saved += g_frame - o.early, o.early = 0;
        o.ahead = t.grown && (o.ahead || o.zero);
        o.any = true;
        o.zero = false;
        o.against = 0;
      } else if (!o.zero) {  // hidden needs two counts of zero
        if (o.any && ++o.against < kConfirm) continue;
        if (!o.any && ++o.against < kConfirm) continue;
        o.any = o.zero = true;
      }
      o.counted = b.frame;
      o.box = t.box;
    }
    b.tests.resize(left);
    if (left) break;  // the later frames are not there yet either
    g_batches.pop_front();
  }
}

// The objects in view into g_view.
bool Walk(const uint8_t* base, uint32_t scene, uint32_t view) {
  float vp[16], eye[3], planes[5][4], size[5][3];
  for (int i = 0; i < 16; ++i) vp[i] = LdF(base, view + 0x230 + 4 * i);
  for (int c = 0; c < 3; ++c) eye[c] = LdF(base, view + 0x2F0 + 4 * c);
  for (int p = 0; p < 5; ++p)
    for (int r = 0; r < 4; ++r) {
      planes[p][r] = vp[r * 4 + 3] + (p == 4 ? 0.0f : (p & 1 ? -1.0f : 1.0f) * vp[r * 4 + p / 2]);
      if (r < 3) size[p][r] = std::fabs(planes[p][r]);
    }
  std::memcpy(g_planes, planes, sizeof planes);
  const float root[5] = {LdF(base, scene + 0x4A00), LdF(base, scene + 0x4A04), LdF(base, scene + 0x4A08), LdF(base, scene + 0x4A10), 0};
  // A child's half size and its middle's offset, as parts of its parent's half size (829FF1F0): the same at every level.
  const float child_half = LdF(base, scene + 0x4A20) / root[3], child_off = LdF(base, scene + 0x4A24) / root[3];
  const bool cull = std::isfinite(child_half) && child_half > 0.4f && child_half < 1.0f && std::isfinite(child_off) && child_off > 0;
  struct Node {
    uint32_t va;
    float mid[3], half;
    bool out;  // only with the check: below a node off the screen
  };
  static std::vector<Node> stack;
  stack.assign(1, Node{scene + 0x44C0, {root[0], root[1], root[2]}, root[3], false});
  uint32_t nodes = 0;
  bool good = true;
  const auto outside = [&](const float mid[3], const float half[3]) {
    for (int p = 0; p < 5; ++p)
      if (planes[p][0] * mid[0] + planes[p][1] * mid[1] + planes[p][2] * mid[2] + planes[p][3] + size[p][0] * half[0] + size[p][1] * half[1] +
              size[p][2] * half[2] < 0)
        return true;
    return false;
  };
  const auto object = [&](uint32_t rec, bool child, bool out) {
    float mid[3], half[3];
    for (int c = 0; c < 3; ++c) mid[c] = LdF(base, rec + 0x10 + 4 * c), half[c] = LdF(base, rec + 0x1C + 4 * c);
    if (outside(mid, half)) return;
    g_s.culled_wrong += out;
    ++g_s.in_view;
    Seen s{};
    s.primitive = Ld32(base, rec);
    s.record = rec;
    s.child = child;
    if (!Plausible(s.primitive)) {
      good = false;
      return;
    }
    for (int c = 0; c < 3; ++c) s.box.lo[c] = mid[c] - half[c] - 1.0f, s.box.hi[c] = mid[c] + half[c] + 1.0f;
    s.is_static = int32_t(Ld32(base, s.primitive + 0x14)) > 0;
    const float d2 = Distance2(eye, s.box);
    if (!NearEnough(base, rec, s.is_static, d2)) return;
    s.inside = d2 < 25.0f * 25.0f;  // the near plane would cut the box
    g_view.push_back(s);
  };
  while (!stack.empty() && good) {
    const Node node = stack.back();
    stack.pop_back();
    if (++nodes > 20000) return false;
    const uint32_t heap = Ld32(base, node.va + 0x500), n = Ld32(base, node.va + 0x504);
    if (n > 20000) return false;
    const uint32_t first = heap ? heap : node.va;
    g_s.scene += n;
    for (uint32_t i = 0; i < n && good; ++i) {
      const uint32_t rec = first + i * 0x50;
      // Near enough, an object with children is replaced by them (82AC4380: +0x3C the distance, +0x44 / +0x48 their records).
      const uint32_t children = Ld32(base, rec + 0x48);
      if (children - 1 < 4096u) [[unlikely]] {
        Box box;
        for (int c = 0; c < 3; ++c) {
          const float mid = LdF(base, rec + 0x10 + 4 * c), half = LdF(base, rec + 0x1C + 4 * c);
          box.lo[c] = mid - half, box.hi[c] = mid + half;
        }
        if (Distance2(eye, box) < LdF(base, rec + 0x3C)) {
          ++g_s.parents_near;
          const uint32_t list = Ld32(base, rec + 0x44);
          for (uint32_t k = 0; k < children && good; ++k)
            if (const uint32_t entry = Ld32(base, list + 4 * k); Plausible(entry)) object(entry, true, false);
          continue;
        }
      }
      object(rec, false, node.out);
    }
    for (int c = 0; c < 8; ++c)
      if (const uint32_t child = Ld32(base, node.va + 0x510 + 4 * c); Plausible(child & ~1u)) {
        Node next{child, {node.mid[0] + (c & 4 ? 1 : -1) * child_off * node.half, node.mid[1] + (c & 2 ? 1 : -1) * child_off * node.half,
                          node.mid[2] + (c & 1 ? 1 : -1) * child_off * node.half}, child_half * node.half, node.out};
        if (cull && !next.out) {
          const float half[3] = {next.half, next.half, next.half};
          next.out = outside(next.mid, half);
        }
        if (next.out && !g_check) continue;
        stack.push_back(next);
      }
  }
  if (!good) return false;
  g_s.nodes += nodes;
  return true;
}

void Report() {
  const auto now = Clock::now();
  if (g_since == Clock::time_point{}) g_since = now;
  if (now - g_since < std::chrono::seconds(10)) return;
  g_since = now;
  const Stats& s = g_s;
  const double f = double(std::max<uint64_t>(1, s.frames));
  REXLOG_INFO("[own-vis] {} frames: {:.0f} objects in {:.0f} nodes, {:.0f} in view, {:.0f} near enough; shown a frame: Umbra {:.1f} "
              "({:.1f} static), ours {:.1f} ({:.1f} static) = {:.1f} %; both {:.1f}, only ours {:.1f}, only Umbra {:.1f}; worst frame ours {} ; "
              "frames over 110 %: {}",
              s.frames, s.scene / f, s.nodes / f, s.in_view / f, s.near_enough / f, s.umbra.shown / f, s.umbra.shown_static / f,
              s.ours.shown / f, s.ours.shown_static / f, 100.0 * s.ours.shown / std::max<uint64_t>(1, s.umbra.shown), s.both / f,
              s.ours_only / f, (s.umbra.shown - s.both) / f, s.worst, s.over);
  REXLOG_INFO("[own-vis] never shown by Umbra (left out of ours): {:.1f} in view, {:.1f} of them clearly visible by their box, {:.1f} without an "
              "Umbra object; shown by Umbra but not in our view list: {:.2f} ({:.2f} off the screen, {:.2f} on it and within its distance)",
              s.never / f, s.never_px / f, s.no_object / f, s.outside / f, s.off_screen / f, s.outside_near / f);
  REXLOG_INFO("[own-vis] tests a real version needs: {:.1f} a frame ({:.1f} visible, {:.1f} hidden, {:.1f} undecided), camera inside {:.1f}; "
              "truth: {:.0f} tests, {} counted, {} lost, {} batches not queued, {} with depth still pending",
              (s.due_visible + s.due_hidden + s.due_new) / f, s.due_visible / f, s.due_hidden / f, s.due_new / f, s.inside / f, s.tests / f,
              s.counted, s.lost, s.not_queued, s.pending);
  const auto side = [&](const char* name, const Side& x) {
    REXLOG_INFO("[own-vis] {}: shown without a pixel {:.1f} a frame; hidden though visible {:.2f} a frame, {:.2f} clearly ({}+ pixels); "
                "how long, in frames: 1-2 {} / 3-5 {} / 6-10 {} / more {}",
                name, x.empty / f, x.wrong / f, x.wrong_clear / f, kSeen, x.runs[0], x.runs[1], x.runs[2], x.runs[3]);
  };
  side("Umbra", s.umbra);
  side("ours", s.ours);
  REXLOG_INFO("[own-vis] ours, clearly visible but left out, objects x frames (thousands of samples): fresh count {} ({}), old count, back in view {} ({}), held back {} ({})",
              s.why[0], s.why_px[0] / 1000, s.why[1], s.why_px[1] / 1000, s.why[2], s.why_px[2] / 1000);
  REXLOG_INFO("[own-vis] CPU here: walk {:.0f} us, decisions {:.0f} us a frame; Umbra's flags (list / depth 0, 1): 0 {} {}, 1 {} {}, 2 {} {}, 3 {} {}",
              s.walk_us / f, s.decide_us / f, s.flags[0][0], s.flags[0][1], s.flags[1][0], s.flags[1][1], s.flags[2][0], s.flags[2][1],
              s.flags[3][0], s.flags[3][1]);
  REXLOG_INFO("[own-vis] depth flag not Umbra's bit {}, not the component's {}; {:.1f} children in the list, {:.1f} parents replaced; objects "
              "(property 1 off / on): shown before, enabled {} {}, disabled {} {}; never shown, enabled {} {}, disabled {} {}; in view below a node off the "
              "screen {}",
              s.depth_bit, s.depth_component, s.children / f, s.parents_near / f, s.bits[0][1][0], s.bits[0][1][1], s.bits[0][0][0], s.bits[0][0][1],
              s.bits[1][1][0], s.bits[1][1][1], s.bits[1][0][0], s.bits[1][0][1], s.culled_wrong);
  g_s = {};
}

uint64_t Us(Clock::time_point from) {
  return uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - from).count());
}

float g_grow = 0;           // me3_own_visibility_lead: how much larger the boxes are this frame, units
bool g_moving = false;
uint64_t g_grown = 0, g_moving_frames = 0;
void Decide(const uint8_t* base) {
  static const int32_t lead = REXCVAR_GET(me3_own_visibility_lead);
  static const uint64_t retest = uint64_t(REXCVAR_GET(me3_own_visibility_retest_moving));
  float turned = 0, went = 0;
  g_moving = Me3OwnVisCamera(g_frame - 1, g_frame, turned, went) && (went > 0.5f || turned > 0.002f);
  g_moving_frames += g_moving;
  g_grow = lead && g_moving && banjo::renut_gpu::Me3AbTargetOn(268) ? std::min(went * float(lead), float(REXCVAR_GET(me3_own_visibility_lead_most))) : 0.0f;
  const uint64_t retest_hidden = g_moving ? retest : kRetestHidden;
  static uint64_t purge = 0;
  if (g_frame > purge + 600) {
    purge = g_frame;
    std::erase_if(g_objects, [](const auto& e) { return e.second.frame + 600 < g_frame; });
  }
  for (Seen& s : g_view) {
    Object& o = g_objects[s.primitive];
    const uint32_t id = Ld32(base, s.primitive + 0x1C);
    if (!o.frame || o.id != id) {
      o = Object{};
      o.id = id;
    }
    if (o.frame + 1 != g_frame) {
      o.entered = g_frame;
      o.against = 0;
      EndRun(o.wrong_ours, g_s.ours);
      EndRun(o.wrong_umbra, g_s.umbra);
    }
    o.frame = g_frame;
    s.o = &o;  // nodes of an unordered_map stay where they are
    s.bits = UmbraBits(base, s.primitive);
    const bool hidden = !s.inside && !(g_live && s.bits & kProperty1) && Hidden(o, s.box);
    s.shown = !hidden;
    o.hidden = hidden;
    float rot, move;
    const bool known = o.any && g_frame - o.counted <= kRetestVisible + 4 && Me3OwnVisCamera(o.counted, g_frame, rot, move);
    if (s.inside) {
      s.due = false;
    } else if (hidden) {
      s.due = g_frame - o.issued >= retest_hidden;
      g_s.due_hidden += s.due;
    } else if (known && !o.zero && !o.against) {
      s.due = g_frame - o.issued >= kRetestVisible || (g_frame + ((id * 0x9E3779B1u) >> 24)) % kRetestVisible == 0;
      g_s.due_visible += s.due;
    } else {
      s.due = true;
      ++g_s.due_new;
    }
    if (s.due) o.issued = g_frame;
  }
}
// Is there an answer of this object that still counts? (Hidden() said no.)
bool Answered(const Object& o) {
  if (!o.any || o.zero) return false;
  // Aiming zooms for 3-5 frames. Each of them made every answer worthless, and all but the largest objects were gone until counted anew.
  static const bool zoom = REXCVAR_GET(me3_own_visibility_zoom);
  float rot, move;
  if (!(zoom ? Me3OwnVisSameShot : Me3OwnVisCamera)(o.counted, g_frame, rot, move) || move > kMove) return false;
  return g_frame - o.counted <= kTurnAge;  // visible a moment ago
}
// The rectangle on the screen (-1 to 1) around a box, and its depths. A box that reaches behind the camera: the whole screen.
struct Rect {
  float lo[2] = {1, 1}, hi[2] = {-1, -1}, front = 1e30f, back = -1e30f;
  float Part() const { return std::max(0.0f, hi[0] - lo[0]) * std::max(0.0f, hi[1] - lo[1]) * 0.25f; }
  bool Meets(const Rect& o) const { return lo[0] < o.hi[0] && o.lo[0] < hi[0] && lo[1] < o.hi[1] && o.lo[1] < hi[1]; }
};
Rect ScreenRect(const float vp[16], const Box& b) {
  Rect r;
  bool behind = false;
  for (int k = 0; k < 8; ++k) {
    const float p[3] = {k & 1 ? b.hi[0] : b.lo[0], k & 2 ? b.hi[1] : b.lo[1], k & 4 ? b.hi[2] : b.lo[2]};
    const auto row = [&](int c) { return p[0] * vp[c] + p[1] * vp[4 + c] + p[2] * vp[8 + c] + vp[12 + c]; };
    const float w = row(3);
    r.front = std::min(r.front, w), r.back = std::max(r.back, w);
    if (!(w > 1.0f)) {
      behind = true;
      continue;
    }
    for (int c = 0; c < 2; ++c) {
      const float at = std::clamp(row(c) / w, -1.0f, 1.0f);
      r.lo[c] = std::min(r.lo[c], at), r.hi[c] = std::max(r.hi[c], at);
    }
  }
  if (behind) r.lo[0] = r.lo[1] = -1, r.hi[0] = r.hi[1] = 1;
  return r;
}
float ScreenPart(const float vp[16], const Box& b) { return ScreenRect(vp, b).Part(); }

// ---- me3_own_visibility_doors, me3_own_visibility_quick ----------------------------------------------------------------
// A hidden object is tested every kRetestHidden frames and its count comes ~2 frames later, each object in its own rhythm: behind an
// opening door the room appeared piece by piece, 2 to 6 frames late.
constexpr uint64_t kRest = 30, kDoorTail = 20, kDoorLongest = 150, kWave = 6;  // frames
constexpr float kDoorLeast = 28000.0f;  // the largest face of what counts as a door, square units: a person is up to 120 x 168
constexpr float kDoorMost = 1000.0f;  // the longest side of one: larger things turn all the time (Mars: 17 m)
constexpr size_t kEarlyMost = 200, kBurst = 3;
struct Door {
  uint32_t primitive, id;
  Box box;  // where it stood
  uint64_t began, until;
};
std::vector<Door> g_doors;
std::vector<Flip> g_wave;  // of the last kWave frames
void NoteMoves() {
  static const bool wanted = REXCVAR_GET(me3_own_visibility_doors);
  if (!wanted) return;
  for (const Seen& s : g_view) {
    if (s.is_static) continue;
    Object& o = *s.o;
    bool moved = false;
    for (int c = 0; c < 3; ++c) moved |= std::fabs(s.box.lo[c] - o.last.lo[c]) > 0.5f || std::fabs(s.box.hi[c] - o.last.hi[c]) > 0.5f;
    if (o.entered == g_frame) {
      o.rests = g_frame;
    } else if (moved) {
      const auto it = std::find_if(g_doors.begin(), g_doors.end(), [&](const Door& d) { return d.primitive == s.primitive && d.id == o.id; });
      if (it != g_doors.end()) {
        it->until = std::min(g_frame + kDoorTail, it->began + kDoorLongest);
      } else if (g_frame - o.rests >= kRest && s.shown && !s.inside && g_doors.size() < 16) {
        const float a = o.last.hi[0] - o.last.lo[0], b = o.last.hi[1] - o.last.lo[1], h = o.last.hi[2] - o.last.lo[2];
        if (std::max({a, b, h}) <= kDoorMost && (std::max(a, b) * h >= kDoorLeast || a * b >= 2 * kDoorLeast)) {  // upright; or a hatch
          g_doors.push_back({s.primitive, o.id, o.last, g_frame, g_frame + kDoorTail});
          ++g_r.doors;
          static int told = 0;
          if (told < 60) {
            ++told;
            REXLOG_INFO("[own-vis-react] frame {}: object {:08X} begins to move after {} frames, {:.0f} x {:.0f} x {:.0f}", g_frame, s.primitive, g_frame - o.rests,
                        o.last.hi[0] - o.last.lo[0], o.last.hi[1] - o.last.lo[1], o.last.hi[2] - o.last.lo[2]);
          }
        }
      }
      o.rests = g_frame;
    }
    o.last = s.box;
  }
  std::erase_if(g_doors, [](const Door& d) { return d.until < g_frame; });
}
void ShowEarly(const uint8_t* base, uint32_t view) {
  static const bool quick_wanted = REXCVAR_GET(me3_own_visibility_quick);
  const bool doors = !g_doors.empty() && banjo::renut_gpu::Me3AbTargetOn(265);
  const bool quick = quick_wanted && banjo::renut_gpu::Me3AbTargetOn(266);
  size_t fresh = 0;
  if (quick) {
    for (const Flip& f : g_flips) {
      float rot, move;  // at the edge of a turning view objects turn up one by one: that is no door
      if (g_wave.size() < 64 && Me3OwnVisCamera(f.frame, g_frame, rot, move) && rot <= 2.0f && move <= 100.0f) g_wave.push_back({f.box, g_frame}), ++fresh;
    }
    g_r.flips += fresh;
    std::erase_if(g_wave, [](const Flip& f) { return f.frame + kWave < g_frame; });
  } else {
    g_wave.clear();
  }
  g_flips.clear();
  const bool burst = g_wave.size() >= kBurst && fresh;
  g_r.bursts += burst;
  g_r.door_frames += doors;
  float vp[16];
  for (int i = 0; i < 16; ++i) vp[i] = LdF(base, view + 0x230 + 4 * i);
  static std::vector<Rect> door_rects, wave_rects;
  door_rects.clear();
  wave_rects.clear();
  if (doors)
    for (const Door& d : g_doors) door_rects.push_back(ScreenRect(vp, d.box));
  for (const Flip& f : g_wave) wave_rects.push_back(ScreenRect(vp, f.box));
  struct Pick {
    float part;
    Seen* seen;
    bool door;
  };
  static std::vector<Pick> picks;
  picks.clear();
  for (Seen& v : g_view) {
    Object& o = *v.o;
    if (v.shown || (door_rects.empty() && wave_rects.empty())) {
      if (o.early && g_frame > o.early + 30) o.early = 0, ++g_r.nothing;
      continue;
    }
    const Rect r = ScreenRect(vp, v.box);
    bool door = false;
    for (const Rect& d : door_rects) door |= r.back > d.front && r.Meets(d);
    size_t near = 0;
    for (const Rect& w : wave_rects) near += r.Meets(w);
    if (near && !v.due) v.due = true, o.issued = g_frame, ++g_r.tests;
    if (door || (burst && near >= kBurst) || (o.early && near)) picks.push_back({r.Part(), &v, door});
    else if (o.early && g_frame > o.early + 30) o.early = 0, ++g_r.nothing;
  }
  static const size_t moving_most = size_t(REXCVAR_GET(me3_own_visibility_quick_moving));
  std::sort(picks.begin(), picks.end(), [](const Pick& a, const Pick& b) { return a.door != b.door ? a.door : a.part > b.part; });
  const size_t behind = size_t(std::count_if(picks.begin(), picks.end(), [](const Pick& a) { return a.door; }));
  const size_t n = std::min({picks.size(), kEarlyMost, g_moving ? behind + moving_most : kEarlyMost});
  g_r.over += picks.size() - n;
  for (size_t i = 0; i < n; ++i) {
    Seen& v = *picks[i].seen;
    v.shown = true;
    v.o->hidden = false;
    if (!v.o->early) v.o->early = g_frame;
    (picks[i].door ? g_r.door_shown : g_r.burst_shown)++;
    if (!v.due && g_frame - v.o->issued >= 2) v.due = true, v.o->issued = g_frame, ++g_r.tests;
  }
  g_r.shown += n;
  g_r.most = std::max<uint64_t>(g_r.most, n);
}
// me3_own_visibility_new_max: of the objects shown only because nothing is known about them, the largest on the screen stay.
void HoldBack(const uint8_t* base, uint32_t view) {
  static const uint32_t most = uint32_t(REXCVAR_GET(me3_own_visibility_new_max));
  if (!most) return;
  const bool on = banjo::renut_gpu::Me3AbTargetOn(248);
  static const float largest = float(REXCVAR_GET(me3_own_visibility_new_area)) * 0.01f;
  float vp[16];
  for (int i = 0; i < 16; ++i) vp[i] = LdF(base, view + 0x230 + 4 * i);
  static std::vector<std::pair<float, Seen*>> waiting;
  waiting.clear();
  uint32_t let = 0;
  for (Seen& v : g_view) {
    Object& o = *v.o;
    if (!v.shown || v.inside || !v.is_static || (v.bits && !(v.bits & kEnabled)) || v.bits & kProperty1 || Answered(o)) {
      o.unsure = 0;
      o.let = o.held = false;
      continue;
    }
    if (!o.unsure || o.entered == g_frame) o.unsure = g_frame, o.let = o.held = false;
    if (!on) o.let = true;
    if (!o.let && g_frame - o.unsure > kLongestHold) o.let = true, ++g_h.given_up;
    if (o.let) {
      o.held = false;
      ++let;
      continue;
    }
    const float part = ScreenPart(vp, v.box);
    if (part > largest) {  // its absence would be seen
      o.let = true;
      ++let, ++g_h.large;
      continue;
    }
    waiting.emplace_back(part, &v);
  }
  g_h.unsure_most = std::max<uint64_t>(g_h.unsure_most, let + waiting.size());
  const size_t room = std::min<size_t>(waiting.size(), most > let ? most - let : 0);
  if (room < waiting.size())
    std::nth_element(waiting.begin(), waiting.begin() + ptrdiff_t(room), waiting.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
  for (size_t i = 0; i < waiting.size(); ++i) {
    Seen& v = *waiting[i].second;
    if (i < room) {
      v.o->let = true;
      v.o->held = false;
    } else {
      v.o->held = v.o->hidden = true;
      v.shown = false;
      v.due = true;
    }
  }
  const uint64_t held = waiting.size() - room;
  g_h.held += held;
  g_h.frames += held != 0;
  g_h.most = std::max(g_h.most, held);
}
// One box into the batch; its issue.
uint64_t AddBox(renut::gpu::BoxDraws* out, const Box& box) {
  // two triangles a side, corner bits x 1, y 2, z 4; both windings, so it does not matter which side the state drops
  static constexpr uint8_t kSides[6][4] = {{0, 1, 3, 2}, {4, 6, 7, 5}, {0, 4, 5, 1}, {2, 3, 7, 6}, {0, 2, 6, 4}, {1, 5, 7, 3}};
  static const std::vector<uint32_t> indices = [] {
    std::vector<uint32_t> v;
    for (const auto& q : kSides)
      for (const uint32_t k : {q[0], q[1], q[2], q[0], q[2], q[3], q[2], q[1], q[0], q[3], q[2], q[0]}) v.push_back(__builtin_bswap32(k));
    return v;
  }();
  const uint32_t index_bytes = uint32_t(indices.size() * 4);
  renut::gpu::BoxDraw d;
  d.query = Me3OwnVisIssue();
  d.vertices = uint32_t(out->bytes.size());
  d.vertex_count = 8;
  d.indices = d.vertices + 96;
  d.index_count = uint32_t(indices.size());
  out->bytes.resize(d.indices + index_bytes);
  for (uint32_t k = 0; k < 8; ++k)
    for (uint32_t c = 0; c < 3; ++c) {
      uint32_t w;
      const float x = k >> c & 1 ? box.hi[c] : box.lo[c];
      std::memcpy(&w, &x, 4);
      w = __builtin_bswap32(w);
      std::memcpy(out->bytes.data() + d.vertices + 12 * k + 4 * c, &w, 4);
    }
  std::memcpy(out->bytes.data() + d.indices, indices.data(), index_bytes);
  out->draws.push_back(d);
  return d.query;
}

// ---- the live version ------------------------------------------------------------------------------------------------
struct Live {  // per half: [0] Umbra's search, [1] ours
  uint64_t frames = 0, search_us = 0, draws = 0, counted_frames = 0;
};
std::mutex g_asked_mutex;
std::unordered_map<uint32_t, std::deque<bool>> g_asked;  // per camera, oldest first: was Umbra asked?
std::atomic<uint32_t> g_taken{0};                        // the camera whose view we search

uint64_t g_wait = 0;  // render thread: Umbra until this frame (a tree that does not read, or boxes that could not be queued)

bool LiveWanted() { return banjo::renut_gpu::Me3AbTargetOn(239); }

struct LiveStats {
  Live half[2];
  uint64_t asked_late = 0, shown = 0, hidden = 0, disabled = 0, always = 0, children = 0, tests = 0, not_queued = 0, walk_us = 0, decide_us = 0, show_us = 0, depth_us = 0,
           box_us = 0;
} g_l;

void LiveFrame(bool ours, uint64_t us) {
  static uint64_t last_frame = 0, last_draws = 0, switched = 0;
  static bool last = false;
  static Clock::time_point since = Clock::now();
  const uint64_t frame = g_sa2_game_frames.load(std::memory_order_relaxed), draws = g_me2_draws_total.load(std::memory_order_relaxed);
  if (ours != std::exchange(last, ours)) switched = frame;
  Live& h = g_l.half[ours];
  ++h.frames;
  h.search_us += us;
  // The draws since the search of the frame before belong to that frame: only counted away from a switch.
  if (frame == last_frame + 1 && frame > switched + 20) ++h.counted_frames, h.draws += draws - last_draws;
  last_frame = frame;
  last_draws = draws;
  const auto now = Clock::now();
  if (now - since < std::chrono::seconds(10)) return;
  since = now;
  const LiveStats& l = g_l;
  const double f = double(std::max<uint64_t>(1, l.half[1].frames));
  const auto per = [](uint64_t v, uint64_t n) { return double(v) / double(std::max<uint64_t>(1, n)); };
  REXLOG_INFO("[own-vis-live] ours: {} frames, {:.1f} draws a frame, search {:.0f} us; Umbra: {} frames, {:.1f} draws a frame, search {:.0f} us",
              l.half[1].frames, per(l.half[1].draws, l.half[1].counted_frames), per(l.half[1].search_us, l.half[1].frames), l.half[0].frames,
              per(l.half[0].draws, l.half[0].counted_frames), per(l.half[0].search_us, l.half[0].frames));
  REXLOG_INFO("[own-vis-live] ours a frame: {:.1f} shown, {:.1f} hidden, {:.1f} switched off, {:.1f} never tested, {:.1f} children, {:.1f} box tests, "
              "{} batches not queued, {} frames given back to Umbra; us: walk {:.0f}, decisions {:.0f}, objects {:.0f}, depth pass {:.0f}, boxes {:.0f}",
              l.shown / f, l.hidden / f, l.disabled / f, l.always / f, l.children / f, l.tests / f, l.not_queued, l.asked_late, l.walk_us / f, l.decide_us / f,
              l.show_us / f, l.depth_us / f, l.box_us / f);
  if (REXCVAR_GET(me3_own_visibility_new_max)) {
    REXLOG_INFO("[own-vis-live] without an answer: at most {} objects in a frame; held back {} (at most {}) in {} frames; {} of them were visible ({} with {}+ "
                "pixels), drawn {:.1f} frames late, at most {}; {} drawn after {} frames without an answer; pixels of the late ones: under 1,000 {} / 5,000 {} / 20,000 {} / more {}, most {}; {} too large to hold back",
                g_h.unsure_most, g_h.held, g_h.most, g_h.frames, g_h.late, g_h.late_clear, kSeen, per(g_h.late_frames, g_h.late), g_h.longest, g_h.given_up,
                kLongestHold, g_h.sizes[0], g_h.sizes[1], g_h.sizes[2], g_h.sizes[3], g_h.big, g_h.large);
    g_h = {};
  }
  if (g_r.doors + g_r.flips + g_r.shown)
    REXLOG_INFO("[own-vis-react] {} things began to move ({} frames); {} hidden objects turned visible, {} times several together; drawn early a frame: {:.2f} "
                "behind doors, {:.2f} beside others, at most {} ({} over the limit); {} of these objects counted later, {:.1f} frames after they were drawn, {} did "
                "not; {} more tests",
                g_r.doors, g_r.door_frames, g_r.flips, g_r.bursts, g_r.door_shown / f, g_r.burst_shown / f, g_r.most, g_r.over, g_r.useful, per(g_r.saved, g_r.useful),
                g_r.nothing, g_r.tests);
  if (g_moving_frames) REXLOG_INFO("[own-vis-react] camera moving in {} frames, {:.1f} larger boxes in each", g_moving_frames, double(g_grown) / double(g_moving_frames));
  g_grown = g_moving_frames = 0;
  g_r = {};
  g_l = {};
}
}  // namespace

bool Me3OwnVisOn() {
  static const bool on = g_check = REXCVAR_GET(me3_own_visibility_check);
  return on;
}

// Before Umbra's search of a view. False: not the main view, or off.
bool Me3OwnVisBegin(const uint8_t* base, uint32_t commander) {
  g_active = false;
  const uint32_t view = Ld32(base, commander + 0x50), scene = Ld32(base, commander + 0x58);
  const uint64_t frame = g_sa2_game_frames.load(std::memory_order_relaxed);
  if (!Plausible(view) || !Plausible(scene) || frame == g_frame || !Me3OwnVisMainView(base, view)) return false;
  g_frame = frame;
  g_commander = commander;
  Trial();
  Collect();
  g_view.clear();
  auto t = Clock::now();
  if (!Walk(base, scene, view)) {
    REXLOG_WARN("[own-vis] the scene's tree does not read as expected (scene {:08X})", scene);
    return false;
  }
  g_s.walk_us += Us(t);
  t = Clock::now();
  Decide(base);
  g_s.decide_us += Us(t);
  return g_active = true;
}

// Umbra shows this object (sub_82AC4380). True: leave it out (the trial).
bool Me3OwnVisSee(const uint8_t* base, uint32_t primitive, uint32_t list, uint32_t depth) {
  if (!g_active) return false;
  ++g_s.flags[list & 3][depth & 1];
  g_s.depth_bit += !(UmbraBits(base, primitive) & kOccluder) != !(depth & 1);
  if (const uint32_t component = Ld32(base, primitive + 8); Plausible(component)) g_s.depth_component += (*Raw(base, component + 0x11C) ^ depth) & 1;
  const auto it = g_objects.find(primitive);
  if (it != g_objects.end() && it->second.frame == g_frame) {
    it->second.umbra = g_frame;
    it->second.ever = true;
    if (!g_apply || !it->second.hidden) return false;
    ++g_left_out;
    return true;
  }
  ++g_s.outside;
  // Not in our list: too far away is expected (the game drops it after this call), anything else is not.
  const uint32_t view = Ld32(base, g_commander + 0x50);
  float eye[3], mid[3];
  for (int c = 0; c < 3; ++c) eye[c] = LdF(base, view + 0x2F0 + 4 * c), mid[c] = LdF(base, primitive + 0x34 + 4 * c);
  const float r = LdF(base, primitive + 0x4C);
  const float d = std::sqrt((eye[0] - mid[0]) * (eye[0] - mid[0]) + (eye[1] - mid[1]) * (eye[1] - mid[1]) + (eye[2] - mid[2]) * (eye[2] - mid[2]));
  bool on_screen = true;
  for (const auto& p : g_planes)
    on_screen &= p[0] * mid[0] + p[1] * mid[1] + p[2] * mid[2] + p[3] + r * std::sqrt(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]) >= 0;
  if (!on_screen) ++g_s.off_screen;
  else if (r > 256.0f || d - r < std::max(2000.0f, 100.0f * r)) {  // the size rule does not explain it
    ++g_s.outside_near;
    static uint32_t last = 0;
    if (g_outside_samples < 20 && primitive != std::exchange(last, primitive)) {
      ++g_outside_samples;
      REXLOG_INFO("[own-vis] sample, only in Umbra's list: object {:08X} radius {:.0f} at {:.0f} units, {} static meshes, flags {:08X}", primitive, r, d,
                  Ld32(base, primitive + 0x14), Ld32(base, primitive + 0x30));
    }
  }
  return false;
}

// After the search: the comparison, then the boxes of all objects in view.
void Me3OwnVisEnd(PPCContext& ctx, uint8_t* base) {
  if (!g_active) return;
  g_active = false;
  Stats& s = g_s;
  ++s.frames;
  s.near_enough += g_view.size();
  uint32_t ours = 0, umbra = 0;
  renut::gpu::BoxDraws* const out = renut::gpu::TakeBoxDraws();
  out->draws.clear();
  out->bytes.clear();
  Batch batch{g_frame, {}};
  batch.tests.reserve(std::min(g_view.size(), kMaxTests));
  for (Seen& v : g_view) {
    Object& o = *v.o;
    const bool shown_umbra = o.umbra == g_frame;
    s.inside += v.inside;
    s.children += v.child;
    if (g_frame > o.entered + 30) ++s.bits[!o.ever][!!(v.bits & kEnabled)][!!(v.bits & kProperty1)];
    if (o.ever) {
      ours += v.shown;
      umbra += shown_umbra;
      s.ours.shown_static += v.shown && v.is_static;
      s.umbra.shown_static += shown_umbra && v.is_static;
      s.both += v.shown && shown_umbra;
      s.ours_only += v.shown && !shown_umbra;
    } else {
      ++s.never;
      const uint32_t component = Ld32(base, v.primitive + 8);
      const uint32_t umbra_object = Plausible(component) ? Ld32(base, component + 0x1C0) : 0;
      s.no_object += !umbra_object;
      if (o.any && !o.zero && !o.told && g_frame > o.entered + 60 && g_samples < 30) {
        o.told = true;
        ++g_samples;
        REXLOG_INFO("[own-vis] sample, in view and visible for 60 frames, never shown by Umbra ({:08X}): object {:08X}, {} static meshes, flags {:08X}, component "
                    "{:08X}, its Umbra object {:08X}, box {:.0f} x {:.0f} x {:.0f}, parent {:08X}, children {}",
                    v.bits, v.primitive, Ld32(base, v.primitive + 0x14), Ld32(base, v.primitive + 0x30), component, umbra_object, v.box.hi[0] - v.box.lo[0],
                    v.box.hi[1] - v.box.lo[1], v.box.hi[2] - v.box.lo[2], Ld32(base, v.record + 0x38), Ld32(base, v.record + 0x48));
      }
    }
    if (v.inside || batch.tests.size() >= kMaxTests) continue;
    const uint64_t query = AddBox(out, v.box);
    batch.tests.push_back({query, v.primitive, o.id, v.box, v.shown, shown_umbra, v.due, o.ever});
  }
  s.ours.shown += ours;
  s.umbra.shown += umbra;
  s.over += ours * 10 > umbra * 11;
  s.worst = std::max<uint64_t>(s.worst, ours);
  s.tests += batch.tests.size();
  s.pending += *Raw(base, g_commander + 0x3D) || *Raw(base, g_commander + 0x3E);
  const PPCContext start = ctx;
  if (Me3OwnVisQueue(ctx, base, g_commander, out, false)) g_batches.push_back(std::move(batch));
  else ++s.not_queued;
  ctx = start;
  Report();
}

bool Me3OwnVisLiveOn() {
  static const bool on = [] {
    g_live = REXCVAR_GET(me3_own_visibility);
    if (g_live && REXCVAR_GET(me3_umbra_latent) == 0) REXLOG_WARN("[own-vis-live] me3_own_visibility needs me3_umbra_latent: Umbra searches");
    return g_live;
  }();
  return on;
}
// Umbra did this view itself; 'us' its time.
void Me3OwnVisUmbraRan(const uint8_t* base, uint32_t commander, uint64_t us) {
  if (Me3OwnVisMainView(base, Ld32(base, commander + 0x50))) LiveFrame(false, us);
}

// The game thread asks Umbra to search a camera's view (r3).
REX_HOOK_RAW(sub_82FF3F10) {
  if (!Me3OwnVisLiveOn()) {
    __imp__sub_82FF3F10(ctx, base);
    return;
  }
  const uint32_t camera = ctx.r3.u32;
  const bool skip = camera && camera == g_taken.load(std::memory_order_acquire) && LiveWanted();
  {
    const std::lock_guard lock(g_asked_mutex);
    g_asked[camera].push_back(!skip);
  }
  if (!skip) {
    __imp__sub_82FF3F10(ctx, base);
    return;
  }
  // The original also sends the object and camera commands written so far.
  const PPCContext saved = ctx;
  const uint32_t section = Ld32(base, 0x839C9A14), writer = Ld32(base, 0x839C9A04);
  const auto call = [&](auto* fn, uint32_t r3) {
    ctx = saved;
    ctx.r3.u64 = r3;
    fn(ctx, base);
  };
  if (section) call(sub_82FF87B0, section);
  call(sub_82FF8D60, writer);
  if (section) call(sub_830E5F88, section);
  ctx = saved;
}

namespace {
bool Search(PPCContext& ctx, uint8_t* base);
}

namespace {
// me3_own_visibility_views_log: every search of a view, in order, for a few frames after the number of views a frame changes.
void LogView(const uint8_t* base, uint32_t camera, uint32_t commander) {
  static uint64_t last = 0, until = 0;
  static uint32_t views = 0, before = 0, lines = 0;
  const uint64_t frame = g_sa2_game_frames.load(std::memory_order_relaxed);
  if (frame != last) {
    if (views != before) until = frame + 6;
    before = views, views = 0, last = frame;
  }
  ++views;
  if ((frame > until && frame % 150) || lines > 600) return;
  ++lines;
  const uint32_t view = Ld32(base, commander + 0x50), scene = Ld32(base, commander + 0x58);
  if (!Plausible(view)) return;
  bool asked = true, known = false;
  size_t queued = 0;
  {
    const std::lock_guard lock(g_asked_mutex);
    if (const auto it = g_asked.find(camera); it != g_asked.end() && !it->second.empty()) asked = it->second.front(), known = true, queued = it->second.size();
  }
  float m[9];
  for (int i = 0; i < 9; ++i) m[i] = LdF(base, view + 0x60 + 4 * (i / 3 * 4 + i % 3));
  const float det = m[0] * (m[4] * m[8] - m[5] * m[7]) - m[1] * (m[3] * m[8] - m[5] * m[6]) + m[2] * (m[3] * m[7] - m[4] * m[6]);
  REXLOG_INFO("[own-vis-views] frame {} view {}: camera {:08X} (taken {:08X}), view {:08X}, scene {:08X}, size {:.0f} x {:.0f}, eye {:.1f} {:.1f} {:.1f}, det {:.2f}, main {}, "
              "Umbra asked {} (known {}, {} notes), our last search in frame {}",
              frame, views, camera, g_taken.load(std::memory_order_relaxed), view, scene, LdF(base, view + 0x3C), LdF(base, view + 0x40), LdF(base, view + 0x2F0),
              LdF(base, view + 0x2F4), LdF(base, view + 0x2F8), det, Me3OwnVisMainView(base, view), asked, known, queued, g_frame);
}
}  // namespace

// In place of sub_82FF46B0 (r3 the camera, r4 the commander). False: Umbra was asked, its answer must be collected.
bool Me3OwnVisLive(PPCContext& ctx, uint8_t* base) {
  const uint32_t camera = ctx.r3.u32, view = Ld32(base, ctx.r4.u32 + 0x50);
  if (REXCVAR_GET(me3_own_visibility_views_log)) LogView(base, camera, ctx.r4.u32);
  bool asked = true;
  {
    const std::lock_guard lock(g_asked_mutex);
    if (const auto it = g_asked.find(camera); it != g_asked.end() && !it->second.empty()) {
      asked = it->second.front();
      it->second.pop_front();
    }
  }
  if (asked) {
    if (LiveWanted() && g_sa2_game_frames.load(std::memory_order_relaxed) >= g_wait && Plausible(view) && Me3OwnVisMainView(base, view)) g_taken.store(camera, std::memory_order_release);
    return false;
  }
  if (Search(ctx, base)) return true;
  g_taken.store(0, std::memory_order_release);
  ++g_l.asked_late;
  const PPCContext saved = ctx;
  __imp__sub_82FF3F10(ctx, base);
  ctx = saved;
  return false;
}

namespace {
// The box to test: larger by g_grow, but never near the eye (the near plane would cut it).
Box Grown(const Box& b, const float eye[3]) {
  float d2 = 0;
  for (int c = 0; c < 3; ++c) {
    const float d = std::max({b.lo[c] - eye[c], eye[c] - b.hi[c], 0.0f});
    d2 += d * d;
  }
  const float by = std::min(g_grow, 0.25f * std::sqrt(d2));
  Box g = b;
  for (int c = 0; c < 3; ++c) g.lo[c] -= by, g.hi[c] += by;
  return g;
}
// False: nothing done.
bool Search(PPCContext& ctx, uint8_t* base) {
  static const bool check = Me3OwnVisOn();
  const uint32_t commander = ctx.r4.u32, view = Ld32(base, commander + 0x50), scene = Ld32(base, commander + 0x58);
  const uint64_t frame = g_sa2_game_frames.load(std::memory_order_relaxed);
  if (frame < g_wait || frame == g_frame || !Plausible(view) || !Plausible(scene) || !Me3OwnVisMainView(base, view)) return false;
  const auto start = Clock::now();
  auto t = start;
  const auto lap = [&](uint64_t& sum) {
    const auto now = Clock::now();
    sum += uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(now - t).count());
    t = now;
  };
  me3_static::AheadMark(0);
  g_active = false;
  g_frame = frame;
  g_commander = commander;
  Collect();
  g_view.clear();
  if (!Walk(base, scene, view)) {
    REXLOG_WARN("[own-vis] the scene's tree does not read as expected (scene {:08X}): Umbra searches", scene);
    g_wait = frame + 600;
    return false;
  }
  lap(g_l.walk_us);
  Decide(base);
  HoldBack(base, view);
  NoteMoves();
  ShowEarly(base, view);
  lap(g_l.decide_us);

  const PPCContext saved = ctx;
  const auto command = [&](uint32_t op) {
    ctx = saved;
    ctx.r3.u64 = commander;
    ctx.r4.u64 = op;
    sub_82AC4AF0(ctx, base);
  };
  command(0);
  LiveStats& l = g_l;
  renut::gpu::BoxDraws* const out = renut::gpu::TakeBoxDraws();
  out->draws.clear();
  out->bytes.clear();
  Batch batch{g_frame, {}};
  float eye[3];
  for (int c = 0; c < 3; ++c) eye[c] = LdF(base, view + 0x2F0 + 4 * c);
  for (Seen& v : g_view) {
    if (v.bits && !(v.bits & kEnabled)) {
      ++l.disabled;
      continue;
    }
    l.always += !!(v.bits & kProperty1);
    l.children += v.child;
    if (v.shown) {
      ++l.shown;
      ctx = saved;
      ctx.r3.u64 = commander;
      ctx.r4.u64 = v.primitive;
      ctx.r5.u64 = 0;
      ctx.r6.u64 = !v.bits || (v.bits & kOccluder) ? 1 : 0;
      sub_82AC4380(ctx, base);
    } else {
      ++l.hidden;
    }
    const bool due = v.due && !(v.bits & kProperty1);
    if (v.inside || !(due || check) || batch.tests.size() >= kMaxTests) continue;
    v.o->ever = true;
    const uint8_t why = v.o->held ? 2 : g_frame - v.o->counted > kMaxAge ? 1 : 0;
    // Only what is known to be hidden: with every object that a turn brings into view, the peaks grew by 800 draws (PC, Mars).
    const bool grow = due && g_grow > 0.0f && (v.o->hidden || v.o->ahead || (v.o->any && v.o->zero));
    g_grown += grow;
    if (check || !grow) batch.tests.push_back({AddBox(out, v.box), v.primitive, v.o->id, v.box, v.shown, false, due && !grow, true, false, false, why});
    if (grow) batch.tests.push_back({AddBox(out, Grown(v.box, eye)), v.primitive, v.o->id, v.box, v.shown, false, true, true, true, check, why});
  }
  lap(l.show_us);
  ctx = saved;
  me3_static::AheadMake(ctx, base, view, scene);
  me3_static::HelperKick(ctx, base, view, scene);
  ctx = saved;
  t = Clock::now();
  ctx.r3.u64 = commander;
  sub_82AC3D10(ctx, base);
  me3_static::AheadMark(1);
  lap(l.depth_us);
  l.tests += batch.tests.size();
  ctx = saved;
  if (Me3OwnVisQueue(ctx, base, commander, out, true)) {  // gives 'out' back when it is empty
    g_batches.push_back(std::move(batch));
  } else if (!batch.tests.empty()) {
    ++l.not_queued;
    g_wait = frame + 60;
  }
  command(1);
  ctx = saved;
  lap(l.box_us);
  if (check) {
    ++g_s.frames;
    g_s.near_enough += g_view.size();
    Report();
  }
  LiveFrame(true, Us(start));
  return true;
}
}  // namespace
#else
bool Me3OwnVisLiveOn() { return false; }
bool Me3OwnVisLive(PPCContext&, uint8_t*) { return false; }
void Me3OwnVisUmbraRan(const uint8_t*, uint32_t, uint64_t) {}
bool Me3OwnVisOn() { return false; }
bool Me3OwnVisBegin(const uint8_t*, uint32_t) { return false; }
bool Me3OwnVisSee(const uint8_t*, uint32_t, uint32_t, uint32_t) { return false; }
void Me3OwnVisEnd(PPCContext&, uint8_t*) {}
#endif
