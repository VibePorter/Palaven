// ME3 (2026-12-22): me3_light_lists (work/me3_perf_map/base_batch_1222.md, "Light lookup").
//
// sub_82A0D038 walks, for every visible primitive, its list of FLightPrimitiveInteraction nodes (head primitive+0x80, next
// node+0x34). B68: 2.3 ms a frame, three quarters of it the first read of each node. A node does something only when
//   its light's type (light+0x164) is not 0 and its flag 0x40000000 (+0x14) is clear, or
//   its type is 2 or 3 and the view has its flag 0x1000.
// For any other the walk only clears the flag 0x08000000. Which nodes can ever do something is fixed when a node is made:
//   0x40000000 is written by the node's constructor sub_829F4E70 alone, the type by the light's (829EB3F4) alone;
//   0x08000000 is clear after the constructor and set by this walk alone, for a node that does something: on the others it
//   stays clear, the skipped store changes nothing;
//   the links +0x30 / +0x34 change in the constructor (in at the head) and the destructor sub_829F53E0 (out) alone.
// (scans: work/re_tools/me3_light_links.py, me3_light_writers.py)
// So a table keeps each primitive's nodes of a type other than 0 without the flag, and all of types 2, 3, in the list's order; the constructor
// and the destructor drop the primitive's entry. The game's own code runs for every kept node.
#include "me3_light_lists.h"

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/ppc.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <thread>

extern std::atomic<uint64_t> g_sa2_game_frames;
namespace banjo::renut_gpu {
bool Me3AbTargetOn(int target);
}

REXCVAR_DEFINE_BOOL(me3_light_lists, false, "ME3/Performance",
                    "Per visible object, walk only the lights that can have an effect on it instead of all linked to it. The "
                    "same result. A/B 221 ('[light-walk]' lines every 10 s)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_light_lists_check, false, "ME3/Diagnostics",
                    "me3_light_lists: walk everything as the game does, compare with the short lists and count the nodes")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace me3 {
LightWalk g_light_walk;
bool g_light_lists = false, g_light_lists_check = false;
}  // namespace me3

namespace {

using me3::g_light_walk;

inline uint32_t L32(const uint8_t* b, uint32_t a) {
  uint32_t v;
  std::memcpy(&v, b + a, 4);
  return __builtin_bswap32(v);
}

constexpr uint32_t kMax = 13, kFull = 0xFFFFFFFFu, kEntries = 8192;
struct alignas(64) Entry {
  uint32_t primitive = 0, head = 0, count = 0;  // kFull: more than kMax, the game walks its own list
  uint32_t nodes[kMax];
};
static_assert(sizeof(Entry) == 64);
Entry g_table[kEntries];

inline Entry& At(uint32_t primitive) { return g_table[(primitive >> 4) * 0x9E3779B1u >> 19]; }

struct Stats {
  uint64_t frame0 = 0, walks = 0, built = 0, full = 0, dropped = 0;
  // The check only.
  uint64_t nodes = 0, kept = 0, by_view = 0, longest = 0, wrong = 0, threads = 0;
  uint64_t length[5] = {};  // walks by list length: 1-4, 5-8, 9-16, 17-32, more
  std::chrono::steady_clock::time_point since{};
} g_stats;

// The check's walk in progress.
const uint32_t* g_want = nullptr;
uint32_t g_want_left = 0, g_length = 0;
std::thread::id g_owner;

void Drop(uint32_t primitive) {
  if (me3::g_light_lists_check && g_owner != std::thread::id{} && g_owner != std::this_thread::get_id()) ++g_stats.threads;
  Entry& e = At(primitive);
  if (e.primitive != primitive) return;
  e.primitive = 0;
  ++g_stats.dropped;
}

void Wrong(const char* what, uint32_t node) {
  if (++g_stats.wrong <= 12) REXLOG_WARN("[light-walk] check: {} (node {:08X})", what, node);
}

void EndCheckedWalk() {
  if (g_want && g_want_left) Wrong("a kept node is not in the game's list any more", *g_want);
  g_want = nullptr;
  if (!g_length) return;
  ++g_stats.length[g_length <= 4 ? 0 : g_length <= 8 ? 1 : g_length <= 16 ? 2 : g_length <= 32 ? 3 : 4];
  g_stats.longest = std::max<uint64_t>(g_stats.longest, g_length);
  g_length = 0;
}

void Report() {
  const auto now = std::chrono::steady_clock::now();
  Stats& s = g_stats;
  const uint64_t frame = g_sa2_game_frames.load(std::memory_order_relaxed);
  if (s.since != std::chrono::steady_clock::time_point{}) {
    if (now - s.since < std::chrono::seconds(10)) return;
    const double f = double(std::max<uint64_t>(frame - s.frame0, 1));
    REXLOG_INFO("[light-walk] a frame: {:.1f} objects with lights, {:.1f} lists built, {:.1f} dropped, {:.1f} too long to keep",
                double(s.walks) / f, double(s.built) / f, double(s.dropped) / f, double(s.full) / f);
    if (me3::g_light_lists_check)
      REXLOG_INFO("[light-walk] check, a frame: {:.1f} nodes, {:.1f} kept ({:.1f} of light types 2 / 3), {:.1f} % skipped; longest "
                  "{}; objects by length 1-4: {:.1f}, 5-8: {:.1f}, 9-16: {:.1f}, 17-32: {:.1f}, more: {:.1f}; {} nodes compared, {} "
                  "wrong, {} from another thread",
                  double(s.nodes) / f, double(s.kept) / f, double(s.by_view) / f,
                  100.0 * double(s.nodes - s.kept) / double(std::max<uint64_t>(s.nodes, 1)), s.longest, double(s.length[0]) / f,
                  double(s.length[1]) / f, double(s.length[2]) / f, double(s.length[3]) / f, double(s.length[4]) / f, s.nodes,
                  s.wrong, s.threads);
  }
  s = {};
  s.since = now;
  s.frame0 = frame;
}

[[gnu::noinline]] void Build(const uint8_t* base, uint32_t primitive, uint32_t head, Entry& e) {
  ++g_stats.built;
  uint32_t n = 0;
  for (uint32_t node = head; node; node = L32(base, node + 0x34)) {
    const uint32_t type = base[L32(base, node + 0xC) + 0x164];
    if (type != 2 && type != 3 && (type == 0 || (L32(base, node + 0x14) & 0x40000000u))) continue;
    if (n == kMax) {
      n = kFull;
      break;
    }
    e.nodes[n++] = node;
  }
  e.primitive = primitive;
  e.head = head;
  e.count = n;
}

// At the first node made, so before any walk.
void LightListsInit() {
  static const bool once = [] {
    me3::g_light_lists_check = REXCVAR_GET(me3_light_lists_check);
    me3::g_light_lists = me3::g_light_lists_check || REXCVAR_GET(me3_light_lists);
    return true;
  }();
  (void)once;
}

}  // namespace

uint32_t me3::LightFirstSlow(const uint8_t* base, uint32_t primitive, uint32_t head) {
  LightWalk& w = g_light_walk;
  Stats& s = g_stats;
  if (!(++s.walks & 1023)) Report();
  w.active = false;
  if (!g_light_lists_check && !banjo::renut_gpu::Me3AbTargetOn(221)) return head;
  Entry& e = At(primitive);
  if (e.primitive != primitive || e.head != head) Build(base, primitive, head, e);
  if (g_light_lists_check) {
    EndCheckedWalk();
    if (g_owner == std::thread::id{}) g_owner = std::this_thread::get_id();
    else if (g_owner != std::this_thread::get_id()) ++s.threads;
    if (e.count == kFull) {
      ++s.full;
    } else {
      g_want = e.nodes;
      g_want_left = e.count;
    }
    return head;
  }
  if (e.count == kFull) {
    ++s.full;
    return head;
  }
  if (!e.count) return 0;
  w.active = true;
  w.left = e.count - 1;
  w.next = e.nodes + 1;
  if (w.left) {
    __builtin_prefetch(base + *w.next);
    __builtin_prefetch(base + *w.next + 0x34);
  }
  return e.nodes[0];
}

void me3::LightCheckSlow(const uint8_t* base, uint32_t node, uint32_t live) {
  Stats& s = g_stats;
  ++s.nodes;
  ++g_length;
  const uint32_t type = base[L32(base, node + 0xC) + 0x164];
  if (type == 2 || type == 3) ++s.by_view;
  if (!g_want) {  // a list too long to keep: nothing is skipped
    ++s.kept;
    return;
  }
  if (g_want_left && *g_want == node) {
    ++g_want;
    --g_want_left;
    ++s.kept;
    return;
  }
  if (live) Wrong("the game uses a node the short list leaves out", node);
  if (L32(base, node + 0x14) & 0x08000000u) Wrong("a left out node has the flag 0x08000000", node);
}

// Both change the primitive's list.
void Me3ObjectTableDrop(uint32_t primitive);  // me3_object_table.cpp
REX_EXTERN(__imp__sub_829F4E70);
REX_HOOK_RAW(sub_829F4E70) {  // r3 node, r4 light, r5 primitive
  LightListsInit();
  const uint32_t primitive = ctx.r5.u32;
  __imp__sub_829F4E70(ctx, base);
  if (me3::g_light_lists) Drop(primitive);
  Me3ObjectTableDrop(primitive);
}
REX_EXTERN(__imp__sub_829F53E0);
REX_HOOK_RAW(sub_829F53E0) {  // r3 node
  const uint32_t primitive = L32(base, ctx.r3.u32 + 0x10);
  __imp__sub_829F53E0(ctx, base);
  if (me3::g_light_lists) Drop(primitive);
  Me3ObjectTableDrop(primitive);
}
