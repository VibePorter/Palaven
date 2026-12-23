// ME3 (2026-12-22): Umbra's box tests drawn as one queue item (work/me3_perf_map/umbra_box_tests_1222.md).
//
//   sub_82AC4760  command 5 (r3 commander): per test record a query BEGIN, a BeginIndexedVertices draw of the box, a query
//                 END. impl = [commander+4]: count +0x1B4, first +0x1B8, records +0x118C, 0x15 bytes each and unaligned:
//                 +1 query holder, +5 triangles, +9 vertices, +0xD vertex data (12 bytes each), +0x11 indices (32 bits)
// Every box is drawn with the same device state, yet each cost a comparison of the device, a queue item and three locks.
// Here the state is captured once a command and the boxes go with it (queued.cpp QueueBoxDraws). The state setup, D3D's
// Issue with its bookkeeping, the serials and the counts are the game's and me3_occlusion_queries.cpp's, in the same order.
// The kicks between the boxes (one in ten) are dropped: nothing is queued yet that they could send.
// Left to the game: a command with anything unusual in it, decided before the first write.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <deque>
#include <string>
#include <utility>
#include <vector>

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>

#include "../src/cpu/sa2_hot_common.h"
#include "me3_watch.h"
#include "renut_engine/gpu/backend/draw_batch.h"

REXCVAR_DEFINE_BOOL(me3_native_umbra_tests, false, "ME3/Performance",
                    "Umbra's occlusion test boxes: the device state captured once for all boxes of a command and one queue item "
                    "for them, instead of one each. A/B 233")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_native_umbra_tests_check, false, "ME3/Diagnostics",
                    "With me3_native_umbra_tests: run the game's own command after each native one (its answers are used) and "
                    "compare each box's GPU count, the device and the query objects. '[me3-umbra-boxes]' lines every 10 s. Slow")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

#if SA2_RENUT_RENDERER
REX_EXTERN(__imp__sub_82AC4760);
REX_EXTERN(__imp__sub_82E81F80);
REX_EXTERN(sub_82A06298);
REX_EXTERN(sub_82B64610);
REX_EXTERN(sub_82E8D770);

namespace renut::gpu {
bool IsRecordingCommandBuffer(uint32_t device_va);
}
extern std::atomic<uint64_t> g_me2_begin_draws_total;  // hooks/draw.cpp
extern void (*g_me2_draw_prepare)(uint8_t* base, uint32_t device);
namespace banjo::renut_gpu {
bool Me3AbTargetOn(int target);  // banjo_renut_tuning.cpp
}
bool Me3StaticReplayRecording();  // me3_static_replay.cpp
using Me3QueryOp = void (*)(uint64_t end_seq, uint64_t begin_seq);
Me3QueryOp Me3QueryRenderOp();  // me3_occlusion_queries.cpp
uint64_t Me3QueryIssue(uint32_t query);
bool Me3QueryCount(uint64_t seq, uint32_t& count);

namespace {

using sa2::hot::Ld32;
using sa2::hot::Raw;
constexpr uint32_t kDevicePtr = 0x83A5F1A8u;
constexpr uint32_t kDrawState = 0x83AFCC00u;                          // +0 a Begin*Vertices draw is open, +0x10 recording
constexpr uint32_t kMaxVertexBytes = 0x839BB2F4u, kMaxIndexBytes = 0x839BB2F8u;  // sub_82B65B10 / sub_82B65BB0
constexpr uint32_t kScratchVertices = 4u << 20, kScratchIndices = 1u << 20;      // draw.cpp's, the hook's limits
constexpr uint32_t kRecord = 0x15u, kStride = 12u, kTriangles = 4u;

enum Left { kNative, kState, kQueries, kEmpty, kQuery, kSize, kQueue, kLefts };
constexpr const char* kLeftName[kLefts] = {"native", "recording", "queries off", "empty", "odd query", "size", "not queued"};

struct Box {
  uint32_t query, vertices, vertex_bytes, indices, index_bytes;
};
std::vector<Box> g_boxes;  // UE3's render thread, as all below
uint64_t g_by[kLefts] = {}, g_drawn = 0, g_commands = 0;
uint8_t g_mode = 0xFF;  // 0 the game's own, 1 native, 2 native and checked; 0xFF not read yet

inline void St32(uint8_t* base, uint32_t a, uint32_t v) {
  v = __builtin_bswap32(v);
  std::memcpy(Raw(base, a), &v, 4);
}
inline bool Plausible(uint32_t va, uint32_t len) { return va >= 0x10000u && uint64_t(va) + len <= 0xFFFF0000ull; }

// The command's boxes into g_boxes. Reads only.
Left Collect(const uint8_t* base, uint32_t commander) {
  if (Me3StaticReplayRecording() || me3_watch::range.load(std::memory_order_relaxed) || Ld32(base, kDrawState + 0x10) ||
      renut::gpu::IsRecordingCommandBuffer(Ld32(base, kDevicePtr)) || !renut::gpu::DrawBatchesPossible())
    return kState;
  const uint32_t impl = Ld32(base, commander + 4);
  const int32_t n = int32_t(Ld32(base, impl + 0x1B4));
  if (n <= 0) return kEmpty;
  const uint32_t records = Ld32(base, impl + 0x118C) + Ld32(base, impl + 0x1B8) * kRecord;
  const uint32_t max_vertices = std::min(Ld32(base, kMaxVertexBytes), kScratchVertices);
  const uint32_t max_indices = std::min(Ld32(base, kMaxIndexBytes), kScratchIndices);
  g_boxes.clear();
  for (uint32_t i = 0; i < uint32_t(n); ++i) {
    const uint32_t rec = records + i * kRecord;
    const uint32_t holder = Ld32(base, rec + 1), triangles = Ld32(base, rec + 5), vertices = Ld32(base, rec + 9);
    Box b;
    b.query = Plausible(holder, 4) ? Ld32(base, holder) : 0;
    if (!Plausible(b.query, 0x9C) || Ld32(base, b.query + 4) != 9 || Ld32(base, b.query) != Ld32(base, kDevicePtr)) return kQuery;
    if (!triangles || !vertices || vertices > max_vertices / kStride || triangles > max_indices / 12) return kSize;
    b.vertices = Ld32(base, rec + 0xD);
    b.vertex_bytes = vertices * kStride;
    b.indices = Ld32(base, rec + 0x11);
    b.index_bytes = triangles * 12;
    if (!Plausible(b.vertices, b.vertex_bytes) || !Plausible(b.indices, b.index_bytes)) return kSize;
    g_boxes.push_back(b);
  }
  return kNative;
}

void Kick(PPCContext& ctx, uint8_t* base, uint32_t device) {
  St32(base, device + 0x2B30, Ld32(base, device + 0x2B1C));
  ctx.r3.u64 = device;
  sub_82E8D770(ctx, base);
}
// D3D's own Issue behind the hook: the query object, the pending bits, the ring words nobody reads.
void Issue(PPCContext& ctx, uint8_t* base, uint32_t query, uint32_t flags) {
  ctx.r3.u64 = query;
  ctx.r4.u64 = flags;
  __imp__sub_82E81F80(ctx, base);
}

// 'serials' (the check): the boxes' issues in order.
Left Tests(PPCContext& ctx, uint8_t* base, uint32_t commander, std::vector<uint64_t>* serials) {
  const Me3QueryOp op = Me3QueryRenderOp();
  if (!op) return kQueries;
  if (const Left left = Collect(base, commander); left != kNative) return left;
  const uint32_t device = Ld32(base, kDevicePtr), view = Ld32(base, commander + 0x50);
  Kick(ctx, base, device);
  if (!Ld32(base, commander + 0x44)) {
    ctx.r3.u64 = view;
    sub_82A06298(ctx, base);
    ctx.r3.u64 = view;
    ctx.r4.u64 = view + 0x230;
    ctx.r5.u64 = view + 0x2F0;
    sub_82B64610(ctx, base);
    St32(base, commander + 0x44, 1);
  }
  renut::gpu::BoxDraws* const out = renut::gpu::TakeBoxDraws();
  out->query_op = op;
  uint32_t bytes = 0;
  const auto room = [&](uint32_t n) { return std::exchange(bytes, (bytes + n + 15) & ~15u); };
  for (const Box& b : g_boxes) {
    renut::gpu::BoxDraw d;
    d.vertices = room(b.vertex_bytes);
    d.vertex_count = b.vertex_bytes / kStride;
    d.indices = room(b.index_bytes);
    d.index_count = b.index_bytes / 4;
    out->draws.push_back(d);
  }
  out->bytes.resize(bytes);
  bool queued = false;
  for (size_t i = 0; i < g_boxes.size(); ++i) {
    const Box& b = g_boxes[i];
    renut::gpu::BoxDraw& d = out->draws[i];
    d.query = Me3QueryIssue(b.query);
    if (serials) serials->push_back(d.query);
    std::memcpy(out->bytes.data() + d.vertices, Raw(base, b.vertices), b.vertex_bytes);
    std::memcpy(out->bytes.data() + d.indices, Raw(base, b.indices), b.index_bytes);
    Issue(ctx, base, b.query, 2);
    if (i + 1 == g_boxes.size()) {  // between the last BEGIN and its END, as the game's last draw
      if (g_me2_draw_prepare) g_me2_draw_prepare(base, device);
      St32(base, device + 0x3604, Ld32(base, device + 0x30));
      queued = renut::gpu::QueueBoxDraws(device, kTriangles, kStride, out);
    }
    Issue(ctx, base, b.query, 1);
  }
  const uint32_t n = uint32_t(g_boxes.size());
  g_me2_begin_draws_total.fetch_add(n, std::memory_order_relaxed);
  St32(base, kDrawState, 0);
  St32(base, commander + 0x6C, Ld32(base, commander + 0x6C) + n);
  Kick(ctx, base, device);
  if (!queued) return kQueue;  // never expected (Collect asked); the game's own then issues the queries again
  g_drawn += n;
  return kNative;
}

// ---- the check ------------------------------------------------------------------------------------------------------
struct Pair {
  uint64_t native, game;
};
std::deque<Pair> g_pairs;
struct Checked {
  uint64_t same = 0, zero = 0, count_differs = 0, hidden_differs = 0, lost = 0, commands = 0, state = 0;
} g_checked;

void ComparePairs() {
  while (!g_pairs.empty()) {
    uint32_t a = 0, b = 0;
    const Pair p = g_pairs.front();
    const bool ha = Me3QueryCount(p.native, a), hb = Me3QueryCount(p.game, b);
    if (!ha || !hb) {
      if (g_pairs.size() < 4000) return;  // not on the GPU yet
      ++g_checked.lost;
    } else {
      ++(a == b ? g_checked.same : g_checked.count_differs);
      g_checked.zero += a == b && !a;
      if (!a != !b) {
        ++g_checked.hidden_differs;
        static int told = 0;
        if (told++ < 20) REXLOG_WARN("[me3-umbra-boxes] WRONG: count {} native, {} the game's (issues {} {})", a, b, p.native, p.game);
      }
    }
    g_pairs.pop_front();
  }
}

constexpr uint32_t kDeviceBytes = 0x3680, kPrivateFrom = 0x2B00, kPrivateTo = 0x2F80;  // fences and other threads' words
bool DeviceByteCompared(uint32_t k) {
  return !(k >= kPrivateFrom && k < kPrivateTo) && !(k >= 0x30 && k < 0x3C) && !(k >= 0x3604 && k < 0x3608);  // the ring
}
// The game's own reads the queries' latest issue only through me3_occlusion_queries.cpp, which its later run gives.
Left Check(PPCContext& ctx, uint8_t* base, uint32_t commander) {
  ComparePairs();
  static std::vector<uint64_t> serials;
  static uint8_t device_after[kDeviceBytes];
  static std::vector<uint8_t> queries;
  serials.clear();
  const PPCContext start = ctx;
  const uint32_t tests = Ld32(base, commander + 0x6C);
  const Left left = Tests(ctx, base, commander, &serials);
  if (left != kNative) return left;
  const uint32_t device = Ld32(base, kDevicePtr), tests_after = Ld32(base, commander + 0x6C);
  std::memcpy(device_after, Raw(base, device), kDeviceBytes);
  queries.clear();
  for (const Box& b : g_boxes) queries.insert(queries.end(), Raw(base, b.query), Raw(base, b.query) + 0x9C);
  St32(base, commander + 0x6C, tests);
  ctx = start;
  const uint64_t before = serials.back();
  __imp__sub_82AC4760(ctx, base);
  ++g_checked.commands;
  for (size_t i = 0; i < serials.size(); ++i) g_pairs.push_back({serials[i], before + 1 + i});
  std::string why;
  if (Ld32(base, commander + 0x6C) != tests_after) why += " tests";
  for (uint32_t k = 0; k < kDeviceBytes; ++k)
    if (DeviceByteCompared(k) && *Raw(base, device + k) != device_after[k]) {
      why += " device +0x" + std::to_string(k);
      break;
    }
  for (size_t i = 0; i < g_boxes.size(); ++i)
    for (uint32_t k = 0; k < 0x9C; ++k)  // +0x18 the fence of the END, a later one
      if (!(k >= 0x18 && k < 0x1C) && *Raw(base, g_boxes[i].query + k) != queries[i * 0x9C + k]) {
        why += " query +" + std::to_string(k);
        i = g_boxes.size() - 1;
        break;
      }
  if (!why.empty()) {
    ++g_checked.state;
    static int told = 0;
    if (told++ < 20) REXLOG_WARN("[me3-umbra-boxes] WRONG after {} boxes:{} (decimal offsets)", g_boxes.size(), why);
  }
  return kNative;
}

[[gnu::noinline, gnu::cold]] void Report() {
  using Clock = std::chrono::steady_clock;
  static Clock::time_point since = Clock::now();
  const auto now = Clock::now();
  if (now - since < std::chrono::seconds(10)) return;
  since = now;
  std::string line;
  for (int k = 0; k < kLefts; ++k) {
    if (g_by[k] || !k) line += (k ? ", " : "") + std::to_string(g_by[k]) + " " + kLeftName[k];
    g_by[k] = 0;
  }
  REXLOG_INFO("[me3-umbra-boxes] commands: {}; {} boxes", line, g_drawn);
  g_drawn = 0;
  if (g_mode != 2) return;
  REXLOG_INFO("[me3-umbra-boxes] check: {} commands, {} with other device or query bytes; GPU counts: {} equal ({} of them zero), "
              "{} differ, {} hidden in one only; {} without a count, {} waiting",
              g_checked.commands, g_checked.state, g_checked.same, g_checked.zero, g_checked.count_differs, g_checked.hidden_differs,
              g_checked.lost, g_pairs.size());
  g_checked = {};
}

}  // namespace

// me3_own_visibility.cpp: boxes of its own with Umbra's test state, after the search. Takes 'boxes' either way.
bool Me3OwnVisQueue(PPCContext& ctx, uint8_t* base, uint32_t commander, renut::gpu::BoxDraws* boxes, bool keep_state) {
  boxes->query_op = Me3QueryRenderOp();
  const uint32_t device = Ld32(base, kDevicePtr);
  if (!boxes->query_op || boxes->draws.empty() || Me3StaticReplayRecording() || Ld32(base, kDrawState + 0x10) ||
      renut::gpu::IsRecordingCommandBuffer(device) || !renut::gpu::DrawBatchesPossible()) {
    boxes->draws.clear();  // empty: only given back
    renut::gpu::QueueBoxDraws(device, kTriangles, kStride, boxes);
    return false;
  }
  Kick(ctx, base, device);
  if (!Ld32(base, commander + 0x44)) {  // left at 0 (the check): the game sets the state again when it needs it; kept: it undoes it
    const uint32_t view = Ld32(base, commander + 0x50);
    ctx.r3.u64 = view;
    sub_82A06298(ctx, base);
    ctx.r3.u64 = view;
    ctx.r4.u64 = view + 0x230;
    ctx.r5.u64 = view + 0x2F0;
    sub_82B64610(ctx, base);
    if (keep_state) St32(base, commander + 0x44, 1);
  }
  if (g_me2_draw_prepare) g_me2_draw_prepare(base, device);
  St32(base, device + 0x3604, Ld32(base, device + 0x30));
  const bool queued = renut::gpu::QueueBoxDraws(device, kTriangles, kStride, boxes);
  Kick(ctx, base, device);
  return queued;
}

bool Me3NativeUmbraTests(PPCContext& ctx, uint8_t* base) {
  if (g_mode == 0xFF) [[unlikely]]
    g_mode = !REXCVAR_GET(me3_native_umbra_tests) ? 0 : REXCVAR_GET(me3_native_umbra_tests_check) ? 2 : 1;
  if (!g_mode || !banjo::renut_gpu::Me3AbTargetOn(233)) return false;
  const uint32_t commander = ctx.r3.u32;
  const PPCContext start = ctx;
  const Left left = g_mode == 2 ? Check(ctx, base, commander) : Tests(ctx, base, commander, nullptr);
  ++g_by[left];
  if (!(++g_commands & 0x1F)) Report();
  if (left == kNative) return true;
  ctx = start;
  return false;
}
#else
bool Me3NativeUmbraTests(PPCContext&, uint8_t*) { return false; }
#endif
