// Mass Effect 3 - real GPU occlusion queries for UE3's own occlusion reads on Renut's renderer.
// ME3 (2026-12-13, occlusion queries port): a port of the UE3 half of Lazarus's (ME2's) app/me2_src/me2_occlusion.cpp.
//
// WHAT THE ENGINE DOES (ME3 TU6 v0.0.6.14, XDK 2.0.20764; work/me3_umbra_addresses.tsv, me3_umbra_notes.md)
//   IDirect3DQuery9::Issue = sub_82E81F80(query, flags): flags bit 1 = D3DISSUE_BEGIN, bit 0 = D3DISSUE_END. Query: +0
//   device, +4 type (9 = occlusion, 10 = screen extent, 8 = event), +0x18 fence, +0x94 tiles (as ME2's sub_82A90458).
//   GetData = sub_82E82230(query, pData, size, flags) (ME2 sub_82A906E0). UE3's RHIGetOcclusionQueryResult
//   sub_82B69928(query, &count, bWait) calls GetData once and, with bWait, polls it WITHOUT a cap while it answers
//   S_FALSE (ME2's had a 100000-poll cap), and it no longer divides the count by the samples a pixel: GetData's count
//   is the count UE3 uses. Its callers (the readers):
//     sub_82A12140  per-primitive occlusion history read (InitViews visibility loop 82A08D68, Umbra's cmd-3 glue
//                   82AC3E90); ME2 reader tag 2 (sub_82696410)
//     sub_82807130  ME3's second per-primitive reader (vtable method sub_82803390); no ME2 counterpart, tag "2b"
//     sub_82A05438  shadow occlusion read (IsShadowOccluded, also the per-light shadow setup in InitViews); ME2 reader
//                   tags 3 AND 4 (ME3 has no inlined tag-4 read: both go through this one)
//     sub_82AC4970  Umbra's command 6 (it also calls GetData directly first, when [0x839BE0F0] && ![0x83AFC938] &&
//                   the record's wait bit is set). Hooked by me3_occlusion_raster.cpp, so it is not tagged here: GetData
//                   has exactly two callers (82B69928, 82AC4970) and 82B69928 four (the three readers above + 82AC4970),
//                   so a GetData read with no reader tag IS Umbra's (tag "umbra").
//   ME2's reader tag 1 (sub_82695EE0, a list reader) has no ME3 counterpart (complete check of the callers above).
//
// WHY
//   Renut's renderer draws the query boxes but writes no counts, so me3_hooks.cpp answered every occlusion query
//   "visible" (100000): UE3's per-primitive and shadow occlusion culling were off, and UE3 scales each lens flare by its
//   light's count, so the flares shone through characters and walls.
//
// HOW (as ME2)
//   Issue (UE3's render thread) queues BEGIN / END to Renut's render thread in draw order (carried by the next render-
//   queue item: render_thread::CarryBegin / CarryEnd). While a query is open, each guest draw Renut records gets a host
//   occlusion query of its own (plume beginOcclusionQuery / endOcclusionQuery: VK_QUERY_TYPE_OCCLUSION on the PC,
//   deko3d SamplesPassed reports on the Switch), from one ring of kPoolSize; the guest count is the sum of its draws,
//   times guest pixels / host pixels (me3_occlusion_queries_scale). GetData answers from the host results when the GPU
//   has written them (waiting up to me3_occlusion_queries_wait_us for a query of an earlier frame); otherwise, or for a
//   query with no host draw, "visible" as before, so the picture can only lose culling, never objects. GetData never
//   answers S_FALSE: ME3's RHIGetOcclusionQueryResult would spin on it without a cap.
//
// UMBRA (me3_occlusion_cpu, me3_occlusion_raster.cpp)
//   Modes 0 / 1: Umbra's command 5 issues its tests through Issue (they get host queries here like any other) and its
//   command 6 reads them through GetData IN THE SAME resolveVisibility call. Those reads are never waited for (wait 0):
//   a ready GPU count is answered, else "visible" at once. Their queries are in the frame being built, which reaches
//   the GPU only at the Swap (the PC's Vulkan back end has no mid-frame submit: Video::KickLocked returns at once when
//   the back end is not deko3d), so on the PC they are expected to be "not ready, same frame" (answered visible), as
//   with the old stub; the [me3-queries] line counts them under "umbra", and tallies their real GPU counts when they
//   arrive a frame or more later ("umbra same-frame tests counted ... late", diagnostic only: Umbra's answers do not
//   change), the figure to set against me3_occlusion_raster.cpp's "would be occluded". Mode 2: command 5's original
//   is skipped (no Issue) and command 6's too (no GetData): nothing of Umbra reaches this file.
//   Left out of ME2's file on purpose (Umbra-only, and ME3 links UmbraOB 2.3 with a different command set): the latent
//   answers, retest_frames / retest_occluded, the deferred boxes, the forced submits / "not ready" polls (umbra_async),
//   the native visible set, ops 48 / 50 / 128-131 / 144, the CPU depth grid and the reader raster.
//
// me3_occlusion_queries (default on): the above. Off: every occlusion query answers "visible" (me3_hooks.cpp's stub).

#include <algorithm>
#include "me3_occlusion_audit.h"
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/ppc.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

#include <fmt/format.h>

#include "renut_engine/gpu/banjo_renut_select.h"
#include "renut_engine/gpu/banjo_renut_tuning.h"  // ME3 (2026-12-14): EarlySubmitOn (A/B target 183)
#include "renut_engine/gpu/backend/backend.h"
#include "renut_engine/gpu/backend/queued.h"
#include "renut_engine/gpu/backend/render_thread.h"
#include "renut_engine/gpu/backend/video.h"
#include "renut_engine/gpu/guest/command_buffers.h"
#include "renut_engine/gpu/render/draw.h"
#include "renut_engine/gpu/render/surfaces.h"  // ResolutionScale (me3_occlusion_queries_scale 0)
#include "me2_src/me2_occlusion_view.h"         // ME2's camera-cut detector (header only)

// ME3 (2026-12-13, occlusion queries port): the cvars (ME2's me2_occlusion_* of the same role, ME2's defaults).
REXCVAR_DEFINE_BOOL(me3_occlusion_queries, true, "ME3/Occlusion",
                    "Real occlusion queries for UE3's occlusion reads (host queries around the query's draws; lens "
                    "flares, per-primitive and shadow occlusion culling); off = every occlusion query answers visible "
                    "(the old stub)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(me3_occlusion_queries_wait_us, 30000, "ME3/Occlusion",
                     "How long a read of an earlier frame's occlusion query waits for its GPU result before it answers "
                     "visible (us; Umbra's same-frame reads never wait)")
    .range(0, 1000000)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// ME3 (2026-12-13, port of ME2's me2_occlusion_nowait_visible / _nowait_shadows; ME2's release toml has the first
// on). Console run s2a_rastoff_1213: UE3's render thread waited a median 234 ms in 10 s (p90 950, max 1592; GetData
// sub_82E82230 10.3 % of the thread) for GPU results of last frame's per-primitive queries while the GPU was still on
// that frame: the render thread and the GPU took turns. A read that would wait answers at once from the previous
// frame's issue of the same query when that one has its result and found pixels ('visible' can only cost a draw,
// never hide anything); only a query whose previous answer was 'hidden' still waits. ME2's first version
// (me2_occlusion_previous) also reused HIDDEN answers and objects disappeared at random on the PC: not ported.
REXCVAR_DEFINE_BOOL(me3_occlusion_queries_nowait_visible, true, "ME3/Occlusion",
                    "A read that would wait for its GPU result answers 'visible' at once when the previous frame's "
                    "issue of the same query found pixels (no stall; at most a draw more). Off: waits as before")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_occlusion_queries_nowait_shadows, false, "ME3/Occlusion",
                    "A late shadow occlusion read (sub_82A05438) answers 'hidden' at once when the previous frame's "
                    "issue found the shadow hidden (a shadow coming into view can show a frame late). Off: waits")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// ME2 (2026-10-31): the guest's sample count is the host's times guest pixels / host pixels (UE3 scales a lens flare by
// its source's count: a partly hidden flare came out too bright at 480p with a fixed factor).
REXCVAR_DEFINE_INT32(me3_occlusion_queries_scale, 0, "ME3/Occlusion",
                     "Host samples are multiplied by this for the guest count; 0 = automatic: (1 / the scene's "
                     "resolution scale) squared")
    .range(0, 64)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// ME2 (2026-11-01, me2_occlusion_cut_visible_frames): UE3 draws an object or a projected shadow only if the query it
// issued for it in an earlier frame came back with pixels; after a camera cut those counts are from the old camera, so
// for this many frames UE3's own reads (not Umbra's) that say "no pixels" answer visible.
REXCVAR_DEFINE_INT32(me3_occlusion_queries_cut_visible_frames, 3, "ME3/Occlusion",
                     "After a camera cut, this many frames of UE3's own occlusion reads that say 'no pixels' answer "
                     "visible (shadows and objects hidden from the old camera); 0 = off")
    .range(0, 30)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_DOUBLE(me3_occlusion_queries_cut_rot, 1.0, "ME3/Occlusion",
                      "Camera cut detection: a view rotation element changing by more than this in ONE frame is a cut "
                      "(1.0 ~ 60 degrees a frame)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_DOUBLE(me3_occlusion_queries_cut_spike_factor, 4.0, "ME3/Occlusion",
                      "Camera cut detection: a camera change more than this many times the largest of the last 8 frames "
                      "(and over 0.15 rotation / 24 units) is a cut too; 0 = off")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_occlusion_queries_carry, true, "ME3/Occlusion",
                    "Occlusion query BEGIN / END are carried by the next render-queue item instead of items of their own")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// ME3 (2026-12-14, console run b32_1213: UE3's render thread waited 4.7 ms a frame for last frame's per-primitive
// query results, GetData sub_82E82230 30.8 % of its guest samples): the command list holding a batch of query draws is
// ended and handed to the GPU right after the batch (render/draw.cpp DrawStateLocked, as a 619 split: a forced kick, the
// frame keeps its ring slot), instead of at the game's next kick or the present, so the results are there sooner. Same
// commands in the same order. Off in the off half of the in-run A/B target 183 (banjo_renut_ab_target), with the splits.
REXCVAR_DEFINE_BOOL(me3_occlusion_queries_kick, true, "ME3/Occlusion",
                    "deko3d: the command list is submitted right after a batch of occlusion queries (at the first draw "
                    "outside a query once the list has 32 draws), so their GPU results arrive sooner")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(me3_occlusion_queries_report_s, 10, "ME3/Occlusion",
                     "Seconds between the '[me3-queries]' statistics lines; 0 = none")
    .range(0, 3600)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

extern std::atomic<uint64_t> g_sa2_game_frames;  // src/sa2_capture.cpp: counted at each guest Swap (d3d/hooks/device.cpp)

namespace banjo::renut_gpu {
bool Me3UmbraSkipOn();
void Me3UmbraVisible();
}
bool Me3UmbraReadSkipped();
bool Me3BeginEarlyRaster(const uint8_t* base, uint32_t renderer);
void Me3EndEarlyRaster();

namespace {
using namespace renut::gpu;

constexpr uint32_t kPoolSize = 1u << 16;  // host queries, one a draw inside a guest query; reused after a wrap
constexpr uint32_t kRecords = 1u << 14;   // guest query issues kept for GetData
constexpr uint32_t kVisible = 0x100000u;  // the count answered "visible"

uint32_t LoadBE(const uint8_t* base, uint32_t va) {
  return __builtin_bswap32(*reinterpret_cast<const uint32_t*>(base + va));
}
float LoadF(const uint8_t* base, uint32_t va) {
  const uint32_t bits = LoadBE(base, va);
  float f;
  std::memcpy(&f, &bits, 4);
  return f;
}
bool Readable(uint32_t va, uint32_t len) {
  if (va < 0x00010000u || len == 0 || uint64_t(va) + len > 0xFFFF0000ull) return false;
  rex::memory::BaseHeap* heap = REX_KERNEL_MEMORY()->LookupHeap(va);
  return heap && (int(heap->QueryRangeAccess(va, va + len - 1)) & int(rex::memory::PageAccess::kReadOnly)) != 0;
}

// One issue (BEGIN..END) of a guest query. Written by Renut's render thread, read by GetData.
struct Record {
  std::atomic<uint64_t> seq{0};
  std::atomic<uint32_t> first{0}, count{0};
  std::atomic<uint32_t> state{0};  // kOpen, kClosed, kBroken
  std::atomic<uint64_t> frame{0};  // g_sa2_game_frames at BEGIN
  std::atomic<uint64_t> list_gen{0};  // ME3 (2026-12-14): Video::ListGenerationLocked() at END (its last host draw's list)
};
constexpr uint32_t kOpen = 0, kClosed = 1, kBroken = 2;
Record g_records[kRecords];

std::atomic<int> g_enabled{-1};
std::atomic<uint64_t> g_seq{0};
std::atomic<plume::RenderQueryPool*> g_pool{nullptr};
std::atomic<int> g_pool_state{0};  // 0 not tried yet, 1 created, 2 not available

// The latest issue of each guest query (ME2 2026-10-28: open addressing, never removed, the game's query objects are
// pooled; the map under g_map_mutex only when the table is full). 'previous' = the latest issue of an earlier frame
// (me3_occlusion_queries_nowait_*).
struct QuerySlot {
  std::atomic<uint32_t> query{0};
  std::atomic<uint64_t> latest{0}, previous{0};
};
constexpr uint32_t kQuerySlots = 1u << 14;
constexpr uint32_t kQueryProbes = 64;
QuerySlot g_query_slots[kQuerySlots];
std::mutex g_map_mutex;
std::unordered_map<uint32_t, uint64_t> g_latest;
std::unordered_map<uint32_t, uint64_t> g_previous;
std::atomic<bool> g_map_used{false};

QuerySlot* FindQuerySlot(uint32_t query, bool insert) {
  if (!query) return nullptr;
  const uint32_t h = ((query >> 2) * 2654435761u) >> (32 - 14);
  for (uint32_t i = 0; i < kQueryProbes; ++i) {
    QuerySlot& s = g_query_slots[(h + i) & (kQuerySlots - 1)];
    uint32_t q = s.query.load(std::memory_order_acquire);
    if (q == query) return &s;
    if (q == 0) {
      if (!insert) return nullptr;
      if (s.query.compare_exchange_strong(q, query, std::memory_order_acq_rel) || q == query) return &s;
    }
  }
  return nullptr;
}

// The latest issue of 'query' and the latest one of an earlier frame (0 = none).
void QueryIssues(uint32_t query, uint64_t& latest, uint64_t& previous) {
  latest = previous = 0;
  if (const QuerySlot* s = FindQuerySlot(query, false)) {
    previous = s->previous.load(std::memory_order_relaxed);
    latest = s->latest.load(std::memory_order_acquire);
    return;
  }
  if (!g_map_used.load(std::memory_order_acquire)) return;
  std::lock_guard<std::mutex> lock(g_map_mutex);
  auto it = g_latest.find(query);
  if (it != g_latest.end()) latest = it->second;
  auto ip = g_previous.find(query);
  if (ip != g_previous.end()) previous = ip->second;
}
uint64_t LatestIssue(uint32_t query) {
  uint64_t latest, previous;
  QueryIssues(query, latest, previous);
  return latest;
}

// (Issue, UE3's render thread.) The issue being replaced becomes 'previous' when it is of an earlier frame (a query
// issued twice in one frame keeps the older frame's).
void SetLatestIssue(uint32_t query, uint64_t seq) {
  const uint64_t frame = g_records[seq & (kRecords - 1)].frame.load(std::memory_order_relaxed);
  const auto older_frame = [frame](uint64_t latest) {
    const Record& old = g_records[latest & (kRecords - 1)];
    return old.seq.load(std::memory_order_relaxed) == latest && old.frame.load(std::memory_order_relaxed) < frame;
  };
  if (QuerySlot* slot = FindQuerySlot(query, true)) {
    const uint64_t latest = slot->latest.load(std::memory_order_relaxed);
    if (latest && older_frame(latest)) slot->previous.store(latest, std::memory_order_relaxed);
    slot->latest.store(seq, std::memory_order_release);
    return;
  }
  std::lock_guard<std::mutex> lock(g_map_mutex);
  g_map_used.store(true, std::memory_order_release);
  uint64_t& latest = g_latest[query];
  if (latest && older_frame(latest)) g_previous[query] = latest;
  latest = seq;
}

// Renut's render thread only (State().mutex held).
struct RenderSide {
  std::unique_ptr<plume::RenderQueryPool> pool;
  bool pool_failed = false;
  uint32_t next = 0;
  uint64_t open_seq = 0;  // 0 = none
  uint32_t open_first = 0, open_count = 0;
  bool open_broken = false;
  uint64_t last_closed_gen = 0;  // ME3 (2026-12-14, me3_occlusion_queries_kick): the list the last query closed in
} g_rs;

// ---- statistics (the [me3-queries] line) ----------------------------------------------------------------------------
// Readers. kTagUmbra = no reader tag: by elimination Umbra's command 6 (see the header).
constexpr int kTagUmbra = 0, kTagPrim = 1, kTagPrim2 = 2, kTagShadow = 3, kTags = 4;
constexpr const char* kTagNames[kTags] = {"umbra cmd 6 (untagged)", "82A12140 prim (tag 2)",
                                          "82807130 prim (tag 2b)", "82A05438 shadow (tags 3/4)"};
thread_local int t_tag = kTagUmbra;
// Outcomes of a read.
enum Outcome : int {
  kOutUnknown,   // no issue of the query known (never issued since start, or its record was reused)
  kOutNoDraws,   // closed with no host draw (nothing drawn between BEGIN and END)
  kOutBroken,    // BEGIN without END, ring wrap inside it, or no host pool
  kOutLateSame,  // not on the GPU yet, issued in the frame being built (never waited for)
  kOutLate,      // an earlier frame's, not ready within the wait
  kOutNonzero,   // a real GPU count > 0
  kOutZero,      // a real GPU count of 0 (occluded)
  kOutCount
};
std::atomic<uint64_t> st_tag[kTags][kOutCount];
std::atomic<uint64_t> st_tag_waits[kTags], st_tag_wait_us[kTags];
std::atomic<uint64_t> st_nowait_visible{0}, st_nowait_shadow{0};
std::atomic<uint64_t> st_begun{0}, st_ended{0}, st_draws{0}, st_cut_overrides{0}, st_init_views{0}, st_cuts{0};
std::atomic<uint64_t> st_age_ready[4];  // real answers by the query's age in frames (0, 1, 2, 3+)
// ME3 (2026-12-14, query-wait measurement): each wait by where its query was when the wait began: 0 its END not yet
// recorded by Renut's render thread, 1 recorded but its command list not handed to the GPU yet, 2 on the GPU (the GPU has
// not reached it); count and microseconds, by the half of the in-run A/B target 183 (0 off, 1 on: EarlySubmitOn) and
// per half the InitViews frames, for "ms waited a frame".
constexpr int kWaitWhere = 3;
std::atomic<uint64_t> st_wait_where[2][kWaitWhere], st_wait_where_us[2][kWaitWhere], st_half_frames[2];
std::atomic<bool> g_first_logged[kTags][2];  // the first real zero / nonzero count of each reader (one line each)
// ME3 (2026-12-13, occlusion queries port): Umbra's same-call reads cannot have a GPU result (see the header), so
// me3_occlusion_raster.cpp's mode-1 comparison would see only "visible". Diagnostic only (no answer changes): the issues
// of those reads are kept and their GPU counts tallied when they arrive (drained at InitViews, a frame or more later),
// for the [me3-queries] line's "umbra one frame late" figures. Outcomes: zero, nonzero, no host draw, broken or reused,
// still not ready after kUmbraLateFrames frames, dropped (ring full).
constexpr uint32_t kUmbraLateRing = 4096;
constexpr uint64_t kUmbraLateFrames = 8;
enum UmbraLate : int { kULZero, kULNonzero, kULNoDraws, kULBroken, kULNeverReady, kULDropped, kULCount };
std::mutex g_umbra_late_mutex;
std::vector<uint64_t> g_umbra_late;  // seqs waiting for their GPU result
std::atomic<uint64_t> st_umbra_late[kULCount];
// Only populated in shadow audit mode. Keep the issue serial with the bit,
// so a recycled handle or ring slot can never inherit a prediction.
struct Prediction {
  uint64_t serial;
  Me3BoxAudit box;
};
Prediction g_prediction[kUmbraLateRing]{};  // protected by g_umbra_late_mutex
std::atomic<uint64_t> g_border[2][2]{};  // [one pixel interior / extra tile][GPU nonzero]
unsigned g_misses = 0;
std::atomic<uint64_t> g_agreement[2][2]{};  // [CPU hidden][GPU nonzero]

bool Enabled() {
  int e = g_enabled.load(std::memory_order_relaxed);
  if (e < 0) {
    e = REXCVAR_GET(me3_occlusion_queries) ? 1 : 0;
    g_enabled.store(e, std::memory_order_relaxed);
    REXLOG_INFO("[me3-queries] me3_occlusion_queries {}: {}", e ? "on" : "off",
                e ? "UE3's occlusion queries get host GPU counts (wait " +
                        std::to_string(REXCVAR_GET(me3_occlusion_queries_wait_us)) + " us, cut visible frames " +
                        std::to_string(REXCVAR_GET(me3_occlusion_queries_cut_visible_frames)) + ")"
                  : std::string("every occlusion query answers visible (the old stub)"));
  }
  return e != 0;
}

// ---- Renut's render thread (State().mutex held) -----------------------------------------------------------------
void CloseOpenLocked(bool broken) {
  if (!g_rs.open_seq) return;
  Record& r = g_records[g_rs.open_seq & (kRecords - 1)];
  if (r.seq.load(std::memory_order_relaxed) == g_rs.open_seq) {
    r.first.store(g_rs.open_first, std::memory_order_relaxed);
    r.count.store(g_rs.open_count, std::memory_order_relaxed);
    r.list_gen.store(Video::ListGenerationLocked(), std::memory_order_relaxed);
    r.state.store(broken || g_rs.open_broken ? kBroken : kClosed, std::memory_order_release);
  }
  if (!broken && g_rs.open_count) g_rs.last_closed_gen = Video::ListGenerationLocked();
  g_rs.open_seq = 0;
}

// ME3 (2026-12-14, me3_occlusion_queries_kick; render/draw.cpp g_occlusion_kick_wanted): a query with host draws closed
// in the open list and no query is open now. A kick starts a new list (a new generation), so this is true once a batch.
bool KickWanted() {
  static const bool on = REXCVAR_GET(me3_occlusion_queries_kick) && IsDeko3D();
  return on && !g_rs.open_seq && g_rs.last_closed_gen != 0 && g_rs.last_closed_gen == Video::ListGenerationLocked();
}

void BeginLocked(uint64_t seq) {
  CloseOpenLocked(true);  // a BEGIN without END before it: that one is not answered from the GPU
  if (!g_rs.pool && !g_rs.pool_failed) {
    plume::RenderDevice* device = State().device.get();
    g_rs.pool = device ? device->createOcclusionQueryPool(kPoolSize) : nullptr;
    g_rs.pool_failed = !g_rs.pool;
    g_pool.store(g_rs.pool.get(), std::memory_order_release);
    g_pool_state.store(g_rs.pool ? 1 : 2, std::memory_order_relaxed);
    REXLOG_INFO("[me3-queries] host occlusion query pool ({} queries, back end {}): {}", kPoolSize,
                IsDeko3D() ? "deko3d" : "Vulkan/D3D12",
                g_rs.pool ? "created" : "NOT available (every occlusion query answers visible)");
  }
  g_rs.open_seq = seq;
  g_rs.open_first = g_rs.next;
  g_rs.open_count = 0;
  g_rs.open_broken = !g_rs.pool;
}

void EndLocked(uint64_t seq) {
  if (g_rs.open_seq == seq) CloseOpenLocked(false);
}

uint32_t BeforeDraw(plume::RenderCommandList* cmd) {
  if (!g_rs.open_seq || !g_rs.pool || g_rs.open_broken) return UINT32_MAX;
  uint32_t index = g_rs.next;
  if (index >= kPoolSize) {
    index = 0;
    if (g_rs.open_count)  // the issue's queries must be contiguous
      g_rs.open_broken = true;
    else
      g_rs.open_first = 0;
    if (g_rs.open_broken) return UINT32_MAX;
  }
  g_rs.next = index + 1;
  g_rs.pool->resetOcclusion(index, 1);
  cmd->beginOcclusionQuery(g_rs.pool.get(), index);
  ++g_rs.open_count;
  st_draws.fetch_add(1, std::memory_order_relaxed);
  return index;
}

void AfterDraw(plume::RenderCommandList* cmd, uint32_t index) { cmd->endOcclusionQuery(g_rs.pool.get(), index); }

// The render thread's half of a carried END / BEGIN (render_thread::SetCarriedOp; State().mutex held).
void CarriedOcclusion(uint64_t end_seq, uint64_t begin_seq) {
  if (end_seq) EndLocked(end_seq);
  if (begin_seq) BeginLocked(begin_seq);
}

// ---- the readers (UE3's render thread) ----------------------------------------------------------------------------
// A host sample count as the guest's (me3_occlusion_queries_scale): never 0 for a non-zero count (visible stays visible).
uint32_t GuestCount(uint64_t host_samples) {
  if (!host_samples) return 0;
  static const int32_t fixed = REXCVAR_GET(me3_occlusion_queries_scale);
  double k = double(fixed);
  if (fixed <= 0) {
    const double f = double(ResolutionScale().Factor());  // host size / guest size (2/3 at 480p)
    k = f > 0.0 ? 1.0 / (f * f) : 1.0;
  }
  const double guest = std::round(double(host_samples) * k);
  return uint32_t(std::clamp(guest, 1.0, double(0x7FFFFFFFu)));
}

void NoteWait(int tag, uint64_t us) {
  st_tag_waits[tag].fetch_add(1, std::memory_order_relaxed);
  st_tag_wait_us[tag].fetch_add(us, std::memory_order_relaxed);
}

// The GPU count of issue 'seq' if it is there now (no wait).
bool PreviousCount(uint64_t seq, uint32_t& count) {
  if (!seq) return false;
  const Record& r = g_records[seq & (kRecords - 1)];
  if (r.seq.load(std::memory_order_acquire) != seq || r.state.load(std::memory_order_acquire) != kClosed) return false;
  plume::RenderQueryPool* pool = g_pool.load(std::memory_order_acquire);
  const uint32_t first = r.first.load(std::memory_order_relaxed), n_all = r.count.load(std::memory_order_relaxed);
  if (!pool || n_all == 0) return false;
  uint64_t samples[64];
  uint64_t sum = 0;
  for (uint32_t done = 0; done < n_all;) {
    const uint32_t n = std::min<uint32_t>(n_all - done, 64);
    if (!pool->occlusionResults(first + done, n, samples)) return false;
    for (uint32_t i = 0; i < n; ++i) sum += samples[i];
    done += n;
  }
  if (r.seq.load(std::memory_order_acquire) != seq) return false;  // reused while reading (a ring wrap)
  count = GuestCount(sum);
  return true;
}

// The guest count for the latest issue of 'query', or kVisible when it cannot be answered from the GPU. A query of the
// frame being built is never waited for; an earlier frame's up to wait_us (unless me3_occlusion_queries_nowait_*
// answers it from the previous frame's issue first).
uint32_t Answer(uint32_t query, int tag, int32_t wait_us, int& outcome, uint64_t& seq_out) {
  uint64_t seq = 0, previous = 0;
  QueryIssues(query, seq, previous);
  seq_out = seq;
  Record& r = g_records[seq & (kRecords - 1)];
  if (!seq || r.seq.load(std::memory_order_acquire) != seq) {
    outcome = kOutUnknown;
    return kVisible;
  }
  plume::RenderQueryPool* pool = g_pool.load(std::memory_order_acquire);
  const uint64_t age = g_sa2_game_frames.load(std::memory_order_relaxed) - r.frame.load(std::memory_order_relaxed);
  const uint32_t age_slot = uint32_t(std::min<uint64_t>(age, 3));
  std::chrono::steady_clock::time_point start{};
  bool waiting = false;
  int where = 0;  // ME3 (2026-12-14): the query's place when the wait began (st_wait_where)
  const int half = banjo::renut_gpu::EarlySubmitOn() ? 1 : 0;
  const auto note_wait = [&](uint64_t us) {
    NoteWait(tag, us);
    st_wait_where[half][where].fetch_add(1, std::memory_order_relaxed);
    st_wait_where_us[half][where].fetch_add(us, std::memory_order_relaxed);
  };
  uint64_t samples[64];
  for (;;) {
    const uint32_t state = r.state.load(std::memory_order_acquire);
    if (state == kBroken) {
      outcome = kOutBroken;
      return kVisible;
    }
    if (state == kClosed) {
      const uint32_t first = r.first.load(std::memory_order_relaxed), count = r.count.load(std::memory_order_relaxed);
      if (count == 0) {
        outcome = kOutNoDraws;
        return kVisible;
      }
      if (!pool) {
        outcome = kOutBroken;
        return kVisible;
      }
      uint64_t sum = 0;
      bool ready = true;
      for (uint32_t done = 0; ready && done < count;) {
        const uint32_t n = std::min<uint32_t>(count - done, 64);
        ready = pool->occlusionResults(first + done, n, samples);
        for (uint32_t i = 0; ready && i < n; ++i) sum += samples[i];
        done += n;
      }
      // The record may have been reused while reading (a ring wrap): then not trusted.
      if (ready && r.seq.load(std::memory_order_acquire) == seq) {
        st_age_ready[age_slot].fetch_add(1, std::memory_order_relaxed);
        if (waiting)
          note_wait(uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                                 std::chrono::steady_clock::now() - start).count()));
        const uint32_t guest = GuestCount(sum);
        outcome = guest ? kOutNonzero : kOutZero;
        if (!g_first_logged[tag][guest ? 1 : 0].exchange(true, std::memory_order_relaxed))
          REXLOG_INFO("[me3-queries] first real GPU count {} for reader {}: {} (host samples {} in {} host draws, "
                      "query {:08X}, age {} frames)",
                      guest ? "> 0" : "= 0", kTagNames[tag], guest, sum, count, query, age);
        return guest;
      }
    }
    if (wait_us <= 0 || age == 0) {
      outcome = age == 0 ? kOutLateSame : kOutLate;
      return kVisible;
    }
    // ME3 (2026-12-13, me3_occlusion_queries_nowait_*): before the first wait, the previous frame's answer.
    if (!waiting) {
      static const bool nowait_visible = REXCVAR_GET(me3_occlusion_queries_nowait_visible);
      static const bool nowait_shadows = REXCVAR_GET(me3_occlusion_queries_nowait_shadows);
      uint32_t prev_count = 0;
      if ((nowait_visible || (nowait_shadows && tag == kTagShadow)) && PreviousCount(previous, prev_count)) {
        if (nowait_visible && prev_count) {
          st_nowait_visible.fetch_add(1, std::memory_order_relaxed);
          outcome = kOutNonzero;
          return prev_count;
        }
        if (nowait_shadows && tag == kTagShadow && prev_count == 0) {
          st_nowait_shadow.fetch_add(1, std::memory_order_relaxed);
          outcome = kOutZero;
          return 0;
        }
      }
    }
    const auto now = std::chrono::steady_clock::now();
    if (!waiting) {
      waiting = true;
      start = now;
      if (state == kClosed)
        where = Video::SubmittedGeneration() < r.list_gen.load(std::memory_order_relaxed) ? 1 : 2;
    } else if (now - start > std::chrono::microseconds(wait_us)) {
      note_wait(uint64_t(wait_us));
      outcome = kOutLate;
      return kVisible;
    }
    std::this_thread::yield();
  }
}

// ---- Umbra's same-call reads, tallied late (diagnostic; see g_umbra_late) --------------------------------------------
void UmbraLatePush(uint64_t seq) {
  std::lock_guard<std::mutex> lock(g_umbra_late_mutex);
  if (g_umbra_late.size() >= kUmbraLateRing) {
    st_umbra_late[kULDropped].fetch_add(1, std::memory_order_relaxed);
    return;
  }
  g_umbra_late.push_back(seq);
}

// UE3's render thread (InitViews): every kept issue whose GPU result has arrived is counted and dropped.
void UmbraLateDrain() {
  std::lock_guard<std::mutex> lock(g_umbra_late_mutex);
  if (g_umbra_late.empty()) return;
  plume::RenderQueryPool* pool = g_pool.load(std::memory_order_acquire);
  const uint64_t frames = g_sa2_game_frames.load(std::memory_order_relaxed);
  uint64_t samples[64];
  size_t keep = 0;
  for (size_t i = 0; i < g_umbra_late.size(); ++i) {
    const uint64_t seq = g_umbra_late[i];
    Record& r = g_records[seq & (kRecords - 1)];
    uint64_t sum = 0;
    int result = -1;  // -1: keep waiting
    if (r.seq.load(std::memory_order_acquire) != seq) {
      result = kULBroken;  // reused (a ring wrap)
    } else {
      const uint32_t state = r.state.load(std::memory_order_acquire);
      if (state == kBroken || (state == kClosed && !pool)) {
        result = kULBroken;
      } else if (state == kClosed) {
        const uint32_t first = r.first.load(std::memory_order_relaxed), count = r.count.load(std::memory_order_relaxed);
        if (count == 0) {
          result = kULNoDraws;
        } else {
          bool ready = true;
          for (uint32_t done = 0; ready && done < count;) {
            const uint32_t n = std::min<uint32_t>(count - done, 64);
            ready = pool->occlusionResults(first + done, n, samples);
            for (uint32_t k = 0; ready && k < n; ++k) sum += samples[k];
            done += n;
          }
          if (ready && r.seq.load(std::memory_order_acquire) == seq) result = sum ? kULNonzero : kULZero;
        }
      }
      if (result < 0 && frames - r.frame.load(std::memory_order_relaxed) > kUmbraLateFrames) result = kULNeverReady;
    }
    if (result < 0)
      g_umbra_late[keep++] = seq;
    else {
      st_umbra_late[result].fetch_add(1, std::memory_order_relaxed);
      if (result == kULZero || result == kULNonzero) {
        const auto& p = g_prediction[seq % kUmbraLateRing];
        if ((p.serial >> 1) != seq) continue;
        const bool hidden = p.serial & 1, visible = result == kULNonzero;
        g_agreement[hidden][visible].fetch_add(1, std::memory_order_relaxed);
        const auto& b = p.box;
        if (hidden && b.view) {
          if (b.interior) ++g_border[0][visible];
          if (b.ring) ++g_border[1][visible];
          if (visible && g_misses < 32) {
            ++g_misses;
            REXLOG_INFO("[me3-raster-miss] issue {} view {} GPU {} samples {} draws, rect {:.2f},{:.2f}..{:.2f},{:.2f} "
                        "W {:.2f} ratio {:.3f} verts {} tris {} interior {} ring {} worker {} early {}",
                        seq, b.view, sum, r.count.load(), b.left, b.top, b.right, b.bottom,
                        b.nearW, b.ratio, b.verts, b.tris, b.interior, b.ring, b.worker, b.early);
            if (b.owner_known)
              REXLOG_INFO("[me3-raster-miss-owner] issue {} mesh {:08X} id {} psi {:08X} list {} lod {} cull {} tris {} "
                          "world box ({:.1f},{:.1f},{:.1f})-({:.1f},{:.1f},{:.1f})",
                          seq, b.owner_mesh, b.owner_id, b.owner_psi, b.owner_list, int(b.owner_lod), b.owner_cull,
                          b.owner_tris, b.owner_lo[0], b.owner_lo[1], b.owner_lo[2], b.owner_hi[0], b.owner_hi[1],
                          b.owner_hi[2]);
          }
        }
      }
    }
  }
  g_umbra_late.resize(keep);
}

// ---- camera cuts (me3_occlusion_queries_cut_visible_frames; UE3's render thread, InitViews) --------------------------
std::atomic<uint64_t> g_cut_frame{0};  // the game frame of the last camera cut (0: none yet)
Me2OcclusionViewHistory g_view_history;
uint64_t g_observed_frame = ~uint64_t(0);
uint64_t g_half_frame_seen = ~uint64_t(0);  // ME3 (2026-12-14): UE3's render thread only
float g_main_area = 0.0f;
uint64_t g_main_area_frame = 0;

int32_t CutVisibleFrames() {
  static const int32_t n = REXCVAR_GET(me3_occlusion_queries_cut_visible_frames);
  return n;
}

// The renderer's first view (InitViews r3 = FSceneRenderer: views TArray +0x50 / +0x54, 0xFE0 bytes a view; view +0x60
// ViewMatrix, +0xA0 ProjectionMatrix, +0x3C / +0x40 SizeX / SizeY as floats, read so by sub_82A12140). Only the main
// view (the largest seen lately) and once a frame: scene captures (smaller views) would look like a cut every frame.
void ObserveCamera(const uint8_t* base, uint32_t renderer) {
  if (CutVisibleFrames() <= 0 || !Readable(renderer, 0x58)) return;
  const int32_t views = int32_t(LoadBE(base, renderer + 0x54));
  const uint32_t view = LoadBE(base, renderer + 0x50);
  if (views <= 0 || views > 16 || !Readable(view, 0xFE0)) return;
  const uint64_t frame = g_sa2_game_frames.load(std::memory_order_relaxed);
  if (frame == g_observed_frame) return;
  const float sx = LoadF(base, view + 0x3C), sy = LoadF(base, view + 0x40);
  const float area = sx * sy;
  if (!std::isfinite(area) || area <= 0.0f) return;
  if (area >= g_main_area || frame - g_main_area_frame > 120) {
    g_main_area = area;
  } else if (area < 0.5f * g_main_area) {
    return;  // a smaller view (scene capture, portrait): not the camera the player sees
  }
  g_main_area_frame = frame;
  g_observed_frame = frame;
  Me2OcclusionView current;
  for (unsigned i = 0; i < 16; ++i) {
    current.view[i] = LoadF(base, view + 0x60 + 4 * i);
    current.projection[i] = LoadF(base, view + 0xA0 + 4 * i);
  }
  static const float cut_rot = float(REXCVAR_GET(me3_occlusion_queries_cut_rot));
  static const float spike = float(REXCVAR_GET(me3_occlusion_queries_cut_spike_factor));
  g_view_history.rot_cut = cut_rot;
  g_view_history.spike_factor = spike;
  const unsigned reason = g_view_history.Observe(current, frame);
  // A cut is the camera turning or moving at once (or a frame gap), not a projection change alone (ME2 run 6: most
  // detections were zooms / FOV moves with the camera in place).
  if (reason & (Me2OcclusionViewHistory::kRotation | Me2OcclusionViewHistory::kPosition |
                Me2OcclusionViewHistory::kGap | Me2OcclusionViewHistory::kSpike)) {
    g_cut_frame.store(frame, std::memory_order_relaxed);
    st_cuts.fetch_add(1, std::memory_order_relaxed);
    static uint64_t window = 0;
    static unsigned lines = 0;
    if (window != frame / 300) {
      window = frame / 300;
      lines = 0;
    }
    if (lines++ < 10)
      REXLOG_INFO("[me3-queries-camera] frame {} camera cut (reason bits {}: 1 rotation, 2 position, 16 gap, 32 "
                  "spike): UE3's 'no pixels' reads answer visible for {} frames; {} so answered so far",
                  frame, reason, CutVisibleFrames(), st_cut_overrides.load(std::memory_order_relaxed));
  }
}

// ---- the report (every me3_occlusion_queries_report_s seconds) -------------------------------------------------------
void MaybeReport() {
  static const int64_t every = REXCVAR_GET(me3_occlusion_queries_report_s);
  if (every <= 0) return;
  static std::atomic<int64_t> last{0};
  static std::atomic<uint64_t> last_frames{0};
  const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                          std::chrono::steady_clock::now().time_since_epoch()).count();
  int64_t prev = last.load(std::memory_order_relaxed);
  if (prev == 0) {
    last.compare_exchange_strong(prev, now);
    return;
  }
  if (now - prev < every || !last.compare_exchange_strong(prev, now)) return;
  const uint64_t frames = g_sa2_game_frames.load(std::memory_order_relaxed);
  const uint64_t frames_in = frames - last_frames.exchange(frames, std::memory_order_relaxed);
  const int pool = g_pool_state.load(std::memory_order_relaxed);
  std::string readers;
  for (int t = 0; t < kTags; ++t) {
    uint64_t o[kOutCount], all = 0;
    for (int k = 0; k < kOutCount; ++k) all += (o[k] = st_tag[t][k].exchange(0, std::memory_order_relaxed));
    const uint64_t waits = st_tag_waits[t].exchange(0, std::memory_order_relaxed);
    const uint64_t wait_us = st_tag_wait_us[t].exchange(0, std::memory_order_relaxed);
    if (!all) continue;
    readers += fmt::format(" {}: {} reads, zero {} / nonzero {} / not ready same frame {} / not ready timed out {} / "
                           "no host draw {} / broken {} / unknown {}, waited {} times {:.1f} ms;",
                           kTagNames[t], all, o[kOutZero], o[kOutNonzero], o[kOutLateSame], o[kOutLate],
                           o[kOutNoDraws], o[kOutBroken], o[kOutUnknown], waits, double(wait_us) / 1000.0);
  }
  uint64_t ready[4], late[kULCount];
  for (int i = 0; i < 4; ++i) ready[i] = st_age_ready[i].exchange(0, std::memory_order_relaxed);
  for (int i = 0; i < kULCount; ++i) late[i] = st_umbra_late[i].exchange(0, std::memory_order_relaxed);
  const auto vv = g_agreement[0][1].exchange(0), vh = g_agreement[0][0].exchange(0);
  const auto iz = g_border[0][0].exchange(0), iv = g_border[0][1].exchange(0);
  const auto rz = g_border[1][0].exchange(0), rv = g_border[1][1].exchange(0);
  if (iz || iv || rz || rv)
    REXLOG_INFO("[me3-raster-border] interior zero {} nonzero {} ring zero {} nonzero {}", iz, iv, rz, rv);
  const auto hh = g_agreement[1][0].exchange(0), hv = g_agreement[1][1].exchange(0);
  if (vv + vh + hh + hv)
    REXLOG_INFO("[me3-raster-audit] matched {} issues: CPU hidden GPU zero {} nonzero {}; CPU visible GPU zero {} nonzero {}",
                vv + vh + hh + hv, hh, hv, vh, vv);
  REXLOG_INFO("[me3-queries] {} s, {} frames: {} queries begun, {} ended, {} host draws in them (pool {}); reads:{} "
              "real answers by age 0/1/2/3+ frames {}/{}/{}/{}; camera cuts {}, 'no pixels' reads answered visible "
              "after a cut {}; InitViews calls {}; umbra same-frame tests counted a frame or more late (diagnostic, "
              "not answered): zero {} / nonzero {} / no host draw {} / broken or reused {} / never ready {} / "
              "dropped {}; late reads answered without a wait from the previous frame: visible {}, shadow hidden {}",
              now - prev, frames_in, st_begun.exchange(0, std::memory_order_relaxed),
              st_ended.exchange(0, std::memory_order_relaxed), st_draws.exchange(0, std::memory_order_relaxed),
              pool == 1 ? "created" : pool == 2 ? "NOT available" : "not made yet",
              readers.empty() ? std::string(" none;") : readers, ready[0], ready[1], ready[2], ready[3],
              st_cuts.exchange(0, std::memory_order_relaxed), st_cut_overrides.exchange(0, std::memory_order_relaxed),
              st_init_views.exchange(0, std::memory_order_relaxed), late[kULZero], late[kULNonzero], late[kULNoDraws],
              late[kULBroken], late[kULNeverReady], late[kULDropped],
              st_nowait_visible.exchange(0, std::memory_order_relaxed),
              st_nowait_shadow.exchange(0, std::memory_order_relaxed));
  // ME3 (2026-12-14, query-wait measurement): where the waited-for queries were, by A/B half.
  std::string halves;
  for (int h = 1; h >= 0; --h) {
    uint64_t n[kWaitWhere], us[kWaitWhere], all_us = 0;
    for (int w = 0; w < kWaitWhere; ++w) {
      n[w] = st_wait_where[h][w].exchange(0, std::memory_order_relaxed);
      all_us += (us[w] = st_wait_where_us[h][w].exchange(0, std::memory_order_relaxed));
    }
    const uint64_t fr = st_half_frames[h].exchange(0, std::memory_order_relaxed);
    if (!fr && !all_us) continue;
    halves += fmt::format("{} {} frames, {:.2f} ms waited a frame: END not recorded yet {} ({:.1f} ms), list not "
                          "submitted {} ({:.1f} ms), on the GPU {} ({:.1f} ms); ",
                          h ? "early submits on:" : "early submits OFF (A/B target 183):", fr,
                          fr ? double(all_us) / 1000.0 / double(fr) : 0.0, n[0], double(us[0]) / 1000.0, n[1],
                          double(us[1]) / 1000.0, n[2], double(us[2]) / 1000.0);
  }
  REXLOG_INFO("[me3-queries-wait] {} s: {}(the wait's start: where the query was)", now - prev, halves);
}

}  // namespace

// ---- hooks --------------------------------------------------------------------------------------------------------
// ME3 (2026-12-13, occlusion queries port): IDirect3DQuery9::Issue(query, flags) [sub_82E81F80; ME2 sub_82A90458,
// matcher 0.97, same query offsets; ME3's body has an extra device+0x2B40 block, irrelevant here: the original always
// runs after this]. BEGIN / END of an occlusion query go to Renut's render thread in draw order.
bool Me3RasterCutWindow() {
  const auto cut = g_cut_frame.load(std::memory_order_relaxed);
  const auto now = g_sa2_game_frames.load(std::memory_order_relaxed);
  return cut && now >= cut && now - cut < uint64_t(CutVisibleFrames());
}

uint64_t Me3QuerySerial() { return g_seq.load(std::memory_order_relaxed); }
void Me3TagPrediction(uint32_t query, uint64_t before, uint8_t prediction, const Me3BoxAudit* box) {
  if (!query) return;
  const uint64_t seq = LatestIssue(query);
  if (seq <= before) return;
  std::lock_guard lock(g_umbra_late_mutex);
  g_prediction[seq % kUmbraLateRing] = {(seq << 1) | (prediction == 2), box ? *box : Me3BoxAudit{}};
}

bool Me3SkipUmbraView() {
#if SA2_RENUT_RENDERER
  return banjo::renut_gpu::Me3UmbraSkipOn() && banjo::renut_gpu::Active() && Enabled();
#else
  return false;
#endif
}

REX_EXTERN(__imp__sub_82E81F80);
REX_HOOK_RAW(sub_82E81F80) {
#if SA2_RENUT_RENDERER
  const uint32_t query = ctx.r3.u32, flags = ctx.r4.u32;
  if (query && (flags & 3) && banjo::renut_gpu::Active() && Enabled() && LoadBE(base, query + 4) == 9) {
    static const bool installed = [] {
      g_occlusion_before_draw = BeforeDraw;
      g_occlusion_after_draw = AfterDraw;
      g_occlusion_kick_wanted = KickWanted;  // ME3 (2026-12-14, me3_occlusion_queries_kick)
      render_thread::SetCarriedOp(CarriedOcclusion);
      return true;
    }();
    (void)installed;
    static const bool carry = REXCVAR_GET(me3_occlusion_queries_carry);
    const uint32_t device = LoadBE(base, query);
    if (device && !renut::gpu::IsRecordingCommandBuffer(device)) {
      // A Begin*Vertices draw before the BEGIN / END belongs before it (Umbra's test box: BeginIndexedVertices).
      renut::gpu::FlushDeferredVertices(device);
      if (flags & 2) {
        const uint64_t seq = g_seq.fetch_add(1, std::memory_order_relaxed) + 1;
        Record& r = g_records[seq & (kRecords - 1)];
        r.state.store(kOpen, std::memory_order_relaxed);
        r.count.store(0, std::memory_order_relaxed);
        r.frame.store(g_sa2_game_frames.load(std::memory_order_relaxed), std::memory_order_relaxed);
        r.seq.store(seq, std::memory_order_release);
        SetLatestIssue(query, seq);
        st_begun.fetch_add(1, std::memory_order_relaxed);
        if (carry)
          render_thread::CarryBegin(seq);
        else
          render_thread::Queue([seq] { BeginLocked(seq); });
      }
      if (flags & 1) {
        if (const uint64_t seq = LatestIssue(query)) {
          st_ended.fetch_add(1, std::memory_order_relaxed);
          if (carry)
            render_thread::CarryEnd(seq);
          else
            render_thread::Queue([seq] { EndLocked(seq); });
        }
      }
    }
  }
#endif
  __imp__sub_82E81F80(ctx, base);
}

// ME3 (2026-12-13, occlusion queries port): GetData of an occlusion query (r3 query, type +4 = 9; r4 pData), called by
// me3_hooks.cpp's sub_82E82230 hook. True = answered here (count written, S_OK); false = me3_occlusion_queries off or
// Renut not active: me3_hooks.cpp answers with its stub. Never S_FALSE (see the header).
extern "C" bool Me3OcclusionGetData(PPCContext& ctx, uint8_t* base) {
#if SA2_RENUT_RENDERER
  if (!banjo::renut_gpu::Active() || !Enabled()) return false;
  const uint32_t query = ctx.r3.u32, out = ctx.r4.u32;
  const int tag = t_tag;
  static const int32_t wait_us = REXCVAR_GET(me3_occlusion_queries_wait_us);
  int outcome = kOutUnknown;
  uint64_t seq = 0;
  // Umbra's command 6 reads its tests in the call that issued them: never waited for.
  // An unissued query normally returns kVisible. A reused handle can still
  // carry an older zero from the other A/B half. Never consult it for a
  // skipped command 5. Keep the guest command 6 and its refcounts intact.
  const bool skipped = tag == kTagUmbra && Me3UmbraReadSkipped();
  uint32_t count = skipped ? kVisible : Answer(query, tag, tag == kTagUmbra ? 0 : wait_us, outcome, seq);
  if (skipped) banjo::renut_gpu::Me3UmbraVisible();
  if (tag == kTagUmbra && outcome == kOutLateSame && seq) UmbraLatePush(seq);  // diagnostic: its count, later
  // me3_occlusion_queries_cut_visible_frames: right after a camera cut, UE3's own "no pixels" answers (from the old
  // camera) are visible. Not Umbra's (ME2: tags 1-4 only).
  if (tag != kTagUmbra && count == 0 && CutVisibleFrames() > 0) {
    const uint64_t cut = g_cut_frame.load(std::memory_order_relaxed);
    const uint64_t now = g_sa2_game_frames.load(std::memory_order_relaxed);
    if (cut && now >= cut && now - cut < uint64_t(CutVisibleFrames())) {
      count = kVisible;
      st_cut_overrides.fetch_add(1, std::memory_order_relaxed);
    }
  }
  st_tag[tag][outcome].fetch_add(1, std::memory_order_relaxed);
  if (out) *reinterpret_cast<uint32_t*>(base + out) = __builtin_bswap32(count);
  ctx.r3.u64 = 0;  // S_OK
  MaybeReport();
  return true;
#else
  (void)ctx;
  (void)base;
  return false;
#endif
}

// ME3 (2026-12-13, occlusion queries port): the readers' tags (statistics, and which reads the cut override and the
// wait apply to). ME2's ME2_OCCLUSION_READER.
#define ME3_OCCLUSION_READER(addr, tag)       \
  REX_EXTERN(__imp__sub_##addr);              \
  REX_HOOK_RAW(sub_##addr) {                  \
    const int saved = t_tag;                  \
    t_tag = tag;                              \
    __imp__sub_##addr(ctx, base);             \
    t_tag = saved;                            \
  }
ME3_OCCLUSION_READER(82A12140, kTagPrim)    // per-primitive occlusion read (ME2 sub_82696410, tag 2); high
ME3_OCCLUSION_READER(82807130, kTagPrim2)   // ME3's second per-primitive reader (no ME2 counterpart); medium
ME3_OCCLUSION_READER(82A05438, kTagShadow)  // shadow occlusion read (ME2 sub_82696780 + sub_826A7690, tags 3/4); high
#undef ME3_OCCLUSION_READER

// ME3 (2026-12-13, occlusion queries port): InitViews (r3 = FSceneRenderer; ME2 sub_8269B220, which ME2 only counted).
// Before the original: the camera-cut observer (ME2 fed it from its per-view Umbra hook sub_8274AA38; ME3's per-view
// Umbra functions belong to me3_occlusion_raster.cpp, and InitViews runs before the readers, also in levels without
// Umbra), then the report clock.
REX_EXTERN(__imp__sub_82A098C0);
REX_HOOK_RAW(sub_82A098C0) {
#if SA2_RENUT_RENDERER
  if (Enabled()) {
    st_init_views.fetch_add(1, std::memory_order_relaxed);
    // ME3 (2026-12-14): the frame's half for "ms waited a frame" (InitViews runs once a view family: about once a frame)
    if (const uint64_t f = g_sa2_game_frames.load(std::memory_order_relaxed); f != g_half_frame_seen) {
      g_half_frame_seen = f;
      st_half_frames[banjo::renut_gpu::EarlySubmitOn() ? 1 : 0].fetch_add(1, std::memory_order_relaxed);
    }
    ObserveCamera(base, ctx.r3.u32);
    UmbraLateDrain();
    MaybeReport();
  }
#endif
  const bool early = Me3BeginEarlyRaster(base, ctx.r3.u32);
  __imp__sub_82A098C0(ctx, base);
  if (early) Me3EndEarlyRaster();
}
