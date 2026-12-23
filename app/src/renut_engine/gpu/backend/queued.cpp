/**
 * @file    gpu/backend/queued.cpp
 */
#include "renut_engine/gpu/backend/queued.h"
#include "renut_engine/gpu/backend/delta_layout_guard.h"  // ME3 port 391

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstring>
#include <initializer_list>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace {
// ME2 (2026-10-28): 'units' blocks of 64 bytes (the deltas' constant groups, 3.5-6 a draw) copied inline. With the
// size not constant the compiler called the library memcpy each time (memmove: 6 % of the UE3 render thread's own
// samples and 4 % of Renut's in the console log 02:26). Explicit NEON: a plain loop of fixed-size memcpy would be turned
// back into one library call (loop distribution).
inline void CopyUnits64(unsigned char *to, const unsigned char *from, unsigned units) {
#if defined(__aarch64__)
  for (unsigned i = 0; i < units; ++i, to += 64, from += 64) {
    const uint8x16x4_t v = vld1q_u8_x4(from);
    vst1q_u8_x4(to, v);
  }
#else
  std::memcpy(to, from, size_t(units) * 64);
#endif
}
}  // namespace

#include <fmt/format.h>
#include <rex/cvar.h>

#include "renut_engine/gpu/guest/callbacks.h"
#include "renut_engine/gpu/guest/command_buffers.h"
#include "renut_engine/gpu/d3d/d3d.h"
#include "renut_engine/gpu/guest/guest_memory.h"
#include "renut_engine/gpu/log.h"
#include "renut_engine/gpu/backend/render_thread.h"
#include "renut_engine/gpu/banjo_renut_tuning.h"
#include "renut_engine/gpu/sa2_line_compare.h"
#include "renut_engine/gpu/me3_delta40.h"
#include "rex/system/xmemory.h"

extern std::atomic<uint64_t> g_sa2_game_frames;
namespace banjo::renut_gpu {
bool Me3AbTargetOn(int target);  // banjo_renut_tuning.cpp
}

#include "../../../../me2_src/me2_watch.h"
#ifdef ME3_DELTA_WATCH
#include "../../../../me3_src/me3_watch.h"
REXCVAR_DEFINE_BOOL(me3_delta_selective, false, "ME3/Renderer",
                    "Compare marked TU6 chunks with periodic full audits. me2_renut_watch_verify audits every draw.");
#endif

// me2-nx-deko (2026-11-04): the watched range (me2_watch.h, tools/watch_marks.py), defined here. The runtime's host
// writers (the CRT memory hooks) reach it through rex::memory::SetWatchedRange.
RexWatchedRange g_me2_watch = {};
static_assert(sizeof(RexWatchedRange) == sizeof(rex::memory::WatchedRange) &&
              offsetof(RexWatchedRange, dirty) == offsetof(rex::memory::WatchedRange, dirty));
extern "C" void Me2CensusDeviceStart();  // me2_write_census.cpp (diagnostic builds; a no-op otherwise)
extern "C" void Me2CensusDeviceTick();

// sa2-nx (2026-10-20): see SnapshotKind below.
REXCVAR_DEFINE_BOOL(sa2_renut_snapshot_deltas, true, "SA2/Renderer",
                    "Renut's renderer: a draw keeps what changed in the device since the device's previous draw (its "
                    "64-byte chunks that differ, and the float constant groups the game marked dirty) instead of a "
                    "copy of the device's first 13,088 bytes; the render thread rebuilds the device from them. Off: "
                    "the whole copy for every draw")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// ME3 (2026-12-12, ultimate base port 391; backend/delta_layout_guard.h): a Gears of War port's float constants lay where
// d3d.h's Device does not put them, and every delta path drew with the wrong bytes (a grey picture) while every verify
// passed. ME3's device layout was shifted by hand from Dunwall's (me3_d3d layout), so the guard checks it: every Nth
// capture of the chain's device, a constant group whose bytes changed with no dirty mark logs an error. ME3 has none of
// the base's group copies, so it only reports.
REXCVAR_DEFINE_INT32(me3_renut_delta_layout_guard, 256, "ME3/Renderer",
                     "The delta chain's float constant layout guard: every Nth capture (1-65536) checks that each "
                     "constant group whose bytes changed was marked dirty (an 8 KB compare and copy a look); one that was "
                     "not means the constants are not where d3d.h's Device puts them for ME3: logged. 0: off")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(me3_renut_delta_layout_guard_looks, 1024, "ME3/Renderer",
                     "With me3_renut_delta_layout_guard: the clean looks (with changed groups seen) after which it stops "
                     "looking for the rest of the run. 0: it looks all run")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(sa2_renut_snapshot_deltas_constants, true, "SA2/Renderer",
                    "Renut's renderer (sa2_renut_snapshot_deltas): the chain's draws tell the constant uploads which "
                    "float constant groups changed since the previous draw, so only those are compared with what the "
                    "GPU holds (as a recorded command buffer's replayed draws do); a frame's first draw compares them "
                    "all. Off: every draw compares every group its shaders read")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(sa2_renut_capture_batches, true, "SA2/Renderer",
                    "Renut's renderer (with banjo_renut_capture_pool): the game thread takes its draws' captures from "
                    "the pool, and the render thread gives them back, 32 at a time instead of one lock of the pool's "
                    "per draw on each thread. Off: one at a time")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(sa2_renut_snapshot_deltas_narrow, true, "SA2/Renderer",
                    "Renut's renderer (sa2_renut_snapshot_deltas): the game thread compares only the device chunks the "
                    "render thread reads (40 of 77: not the dirty masks, ring pointers and call tables before the fetch "
                    "constants, nor the private words from 11008 to 12223, which only the hooks use on the live "
                    "device). The second console run: comparing all 77 was 9 % of the game thread. Off: all 77")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(sa2_renut_deferred_chain, true, "SA2/Renderer",
                    "Renut's renderer (from futari-nx, as peggle2-nx has it): Begin*Vertices draws are deltas of the "
                    "device snapshot chain too, not whole 13 KB copies (sa2_renut_snapshot_deltas). Made and queued "
                    "under the chain's lock; every hook queues its device's waiting Begin*Vertices draw first, so the "
                    "chain stays in order. Off: whole copies outside the chain, as before")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// me2-nx-deko (2026-10-27): console stacks of 22:5x (Omega, 13.9 fps): CaptureDelta still 9 % of the UE3 render thread
// with the batched compare, its samples on the chunk loads themselves: the device and shadow lines (39 + 39) are out of
// L1 again at every draw (the game's code between draws evicts them).
// 23:1x console run (build 23:04): no gain (CaptureDelta 9.1 %, its loads still wait), the prefetch loop itself +2 % of
// the UE3 render thread in the draw hook -> off by default.
REXCVAR_DEFINE_BOOL(me2_renut_delta_prefetch, false, "SA2/Renderer",
                    "Prefetch the device and shadow lines the delta chain compares at the start of QueueDraw, before "
                    "the deferred-draw flush, the ready callbacks and the chain's lock")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// me2-nx-deko (2026-10-31): a measurement for a cheaper CaptureDelta. Only 2-3 of the 39 compared chunks change a draw
// (console logs of 10-30/10-31), yet all 39 lines are loaded each draw (memory-bound: ~9 % of the UE3 render thread).
// The XDK marks what each Set* call changed in the device's D3DTAGCOLLECTION (m_Pending[5]; words 0/1 are the float
// constants this chain already uses). If words 2-4 cover every chunk the compare finds changed, the compare can be
// limited to the tagged chunks. This logs, per changed chunk, how often it changed with no tag set at all and which tag
// bits came with it ("[delta-tags]", every 60 s). Diagnostic only: it changes nothing.
REXCVAR_DEFINE_BOOL(me2_diag_delta_tags, false, "SA2/Renderer",
                    "Diagnostic: relate the device chunks the delta chain finds changed to the XDK's dirty tags "
                    "(m_Pending[2..4]); [delta-tags] lines every 60 s")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_delta_fold40, false, "ME3/Renderer",
                    "Combine five ARM64 narrow masks before copying changed lines (A/B 202).")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_delta_multiload, false, "ME3/Renderer",
                    "Use four-vector NEON loads in the ARM64 eight-line delta comparison (A/B 201).");
REXCVAR_DEFINE_BOOL(me3_delta_compare8, false, "ME3/Renderer",
                    "Compare narrow device deltas in exact batches of eight full lines on ARM64.");
REXCVAR_DEFINE_BOOL(sa2_renut_neon_compare, true, "SA2/Renderer",
                    "Renut's renderer on the Switch: the device chunks of the delta chain and the pushed shared "
                    "constants' lines are compared 64 bytes at a time with NEON (four 128-bit loads a side) instead of "
                    "eight 64-bit words, which GCC left scalar. Off: the 64-bit words")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// me2-nx-deko (2026-11-04): the watch marks (tools/watch_marks.py). The functions that write the D3D device (app/
// watch_writers.txt, from the device census) mark the 64-byte chunks they write; a delta compares only those instead
// of all 39 (CaptureDelta was ~7 % of UE3's render thread on the console, mostly misses on the device and shadow lines).
// On by default since the PC verify of 2026-11-04 (10.7 M draws of menus, fights and conversations: 0 changed chunks
// left unmarked; ~9 chunks compared a delta instead of 39).
REXCVAR_DEFINE_BOOL(me2_renut_watch_chunks, true, "ME2/Renderer",
                    "A draw's device delta compares only the chunks the instrumented D3D writers marked "
                    "(tools/watch_marks.py; needs a build with app/watch_writers.txt)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// me2-nx-deko (2026-11-06): the marked chunks go into the delta as they are, and the render thread (Renut's) compares them
// with its rebuilt device instead (DeviceForDraw): the UE3 render thread no longer waits on the device / shadow loads of
// the compare (console stacks 2026-11-06 19:44: CaptureDelta 4.1 % of that thread, its time on those loads). The rebuilt
// device is the same (an unchanged chunk copied over itself changes nothing); the chain's "changed" chunks are the ones
// that really changed, as before. Off with me2_renut_watch_verify (which needs the shadow). "delta_raw" in me2_ab_cycle
// turns it off in its slots.
REXCVAR_DEFINE_BOOL(me2_renut_watch_raw, false, "ME2/Renderer",  // 2026-11-06 console A/B: no fps gain
                    "me2_renut_watch_chunks: the marked chunks are copied into the delta without comparing them on the "
                    "UE3 render thread; Renut's render thread compares them")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me2_renut_watch_verify, false, "ME2/Renderer",
                    "Tests (me2_renut_watch_chunks): every delta also compares the unmarked chunks, takes those that "
                    "changed anyway and reports them ([watch] unmarked lines; counts in the 10 s device snapshot line)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(sa2_renut_snapshot_deltas_verify, false, "SA2/Renderer",
                    "Tests (sa2_renut_snapshot_deltas): every draw also keeps the whole copy, and the render thread "
                    "counts the draws whose rebuilt device differs from it in any byte (the 10 s \"[renut] device "
                    "snapshots\" line)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// ME3 (2026-12-13, port 385; ssasr-nx 7c0cd28b, the ultimate base's ssasr_capture_pool_mb): a byte cap on what the
// capture pool keeps for reuse, besides its count cap (2,048). A memory bound, not a speed-up: at the cap the pool
// deletes captures, and new ones grow their buffers again on the game thread. ME3's pooled captures are about 13 KB
// each (a whole device or a delta's kDeltaMaxBytes) plus their UP vertices, so the count cap alone holds ~27 MB plus
// whatever vertex buffers they grew. 0 (the default): no byte cap, as before; the base uses 64.
REXCVAR_DEFINE_INT32(me3_renut_capture_pool_mb, 0, "ME3/Renderer",
                     "Renut's capture pool: the most bytes (MB) of pooled captures kept for reuse, besides the count "
                     "cap; a capture past it is deleted. 0: no byte cap (the count cap only, as before). The ultimate "
                     "base uses 64")
    .range(0, 512)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// ME3 (2026-12-14): see CapturePoolSplitOn (the batch lists in separate lines; in-run A/B 194).
REXCVAR_DEFINE_BOOL(me3_capture_pool_split, false, "ME3/Renderer",
                    "Renut's renderer: the capture pool's game-thread and render-thread batch lists in separate cache "
                    "lines (no false sharing between the two cores at every draw)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// ME3 (2026-12-13, ultimate port b1, NOT taken): banjo_renut_small_captures (a delta built in a scratch and copied into
// its capture at its size; the pool up to 8,192 captures under a 32 MB byte cap). Its gain was Bangai-O's pool churn past
// 2,048 captures (4,250 draws a frame); ME3 queues 530-1,370 a frame. Here a pooled capture keeps the 13 KB capacity of
// any rebase, clear or resolve it served (no big/small split as in the base), so a 32 MB cap would start the very churn
// port 385 avoided, on UE3's render thread, plus a copy a draw. See work/port_capture_619_notes.md.
// ME3 (2026-12-13, ultimate port 316; deadpool-nx 8c90b5ca's deadpool_delta_copies): the device's short last chunk (8
// bytes in ME3's 13,064-byte snapshot) was compared with a library memcmp at every delta and copied with library
// memcpy calls when it changed, on UE3's render thread (CaptureDelta, 7.8 % of it in the b31 console profile) and on
// Renut's (DeviceForDraw); now fixed-size inline loads and copies. The constant groups were already copied 64 bytes at
// a time (CopyUnits64). With me2_renut_delta_prefetch on, the prefetch also takes deadpool's light form (one line in
// four of the guest device, none of the shadow, nothing when the chain is on another device). Exact.
REXCVAR_DEFINE_BOOL(me3_instancing, false, "ME3/Renderer",
                    "Copies of one mesh in a group of the depth prepass (me3_prepass_batch) go to the GPU in one draw call. "
                    "The same depth ('[instancing]' lines every 10 s; A/B 222). false: a draw call each")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_instancing_base, false, "ME3/Renderer",
                    "Copies of one mesh in a group of the main colour pass with baked light per vertex (me3_base_batch) go to "
                    "the GPU in one draw call, each with its own light ('[instancing] colour' lines every 10 s; A/B 223). "
                    "false: a draw call each")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_instancing_base_mark, false, "ME3/Diagnostics",
                    "me3_instancing_base's copies get their baked light in bright red: shows which pixels they cover")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_instancing_census, false, "ME3/Diagnostics",
                    "Which device bytes differ between copies of one mesh in the static groups, by shader pair ('[copies]' lines "
                    "every 10 s)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(deadpool_delta_copies, true, "Banjo/Enhancements",
                    "deadpool-nx (exact; ME3 port of the ultimate base's 316): a delta's short chunk compared and "
                    "copied with fixed-size inline loads instead of memcmp / memcpy calls, on the game thread and the "
                    "render thread; me2_renut_delta_prefetch (when on) primes one line in four of the guest device's "
                    "compared chunks and none of the shadow, only when the chain is on this device. false: as before")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

bool Me3DrawCensusOn();  // me3_src/me3_draw_census.cpp
void Me3DrawCensus(const uint64_t *delta, const uint64_t *mesh, uint32_t bytes, uint32_t followers, uint32_t boxes);

namespace renut::gpu {

extern bool (*g_delta_raw_ab_off)();  // me2-nx-deko (2026-11-06): render/draw.cpp, set by me2_ab_cycle "delta_raw"

namespace {

// sa2-nx (2026-10-20, sa2_renut_snapshot_deltas): how a queued draw holds its device.
//   Whole:  DrawCapture::state is the device's first kDeviceSnapshotSize bytes (every draw before; the Begin*Vertices
//           draws, which are queued later than they are captured, still).
//   Rebase: the same, and the render thread takes it as its device (the chain's first draw, and each frame's).
//   Delta:  DrawCapture::state is a DeltaHeader and the bytes it names: the render thread applies them to its device.
// SA2 records no command buffers, so every draw was a whole copy: 13 KB a draw, 15-18 MB a frame of City Escape's
// 1,100-1,400 draws written on the game thread, into pooled captures last touched by the render thread on another
// core, then read back by the render thread. A draw changes a few bindings, render states and constants: the deltas are
// those. The chain's order is the queue's: deltas are made and queued under g_delta.mutex, and the render thread runs
// the queue in order.
enum class SnapshotKind : u8 { Whole, Rebase, Delta };

// What a queued draw reads besides guest memory the game keeps until a fence.
struct DrawCapture {
  std::vector<u8> state;  // the device, kDeviceSnapshotSize bytes (or a delta: SnapshotKind)
  std::vector<u8> vertices, indices;
  SnapshotKind snapshot = SnapshotKind::Whole;  // sa2-nx (2026-10-20)
  std::vector<u8> verify;  // sa2-nx: the whole device as well (sa2_renut_snapshot_deltas_verify)
  DrawCall call;
  BatchFollowers followers;  // ME3 (2026-12-22, draw_batch.h): drawn after 'call'; empty again once drawn
  LinkDraws *links = nullptr;  // ME3 (2026-12-23, draw_batch.h): the same
  BoxDraws *boxes = nullptr;  // ME3 (2026-12-22, draw_batch.h): drawn instead of 'call' alone; null again once drawn
  // banjo-nx (2026-10-19, CPU proposal 23): a queued clear's or resolve's arguments. They come from the same pool as
  // the draws' captures: each made three heap allocations on the game thread (its arguments, a device snapshot, a
  // closure too large for std::function's own storage), freed on the render thread through the one malloc lock.
  u32 flags = 0;
  bool has_rect = false, has_color = false, has_dest_format = false;
  ClearRect rect{};
  float color[4] = {};
  float depth = 0.0f;
  u32 stencil = 0;
  u32 dest_texture_va = 0, dest_level = 0, dest_slice = 0;
  i32 dest_x = 0, dest_y = 0;
  d3d::TextureFetchConstant dest_format{};
};

// banjo-nx (banjo_renut_capture_pool): a draw's capture comes from a pool and goes back to it once the render thread
// has drawn it. Each draw made three heap allocations on the game thread (the capture, its 12.7 KB device snapshot,
// the queued closure) and freed them on the render thread: about 2,000 a frame through the Switch's one malloc lock.
// A pooled capture keeps its snapshot's storage, and the closure holds a plain pointer, which std::function stores
// without allocating. Off: every capture is deleted after use, as before (a new one per draw).
// sa2-nx (2026-10-20, sa2_renut_capture_batches): the pool's lock was taken twice a draw, by the game thread (Take) and
// by the render thread (Give), on two cores: its cache line went back and forth about 1,800 times a City Escape frame.
// Each thread now keeps a few captures of its own and goes to the pool kBatch at a time.
bool CaptureBatchesOn();

// ME3 (2026-12-14, B41 profile): the two threads' batch lists (chain_taken_: the game thread's Take under g_delta.mutex;
// render_given_: the render thread's Give) are 24-byte vectors side by side; pop_back / push_back write their end
// pointers at pool+80 and pool+104, one 64-byte line, on every draw from two cores (Take 0.97 % of the UE3 thread,
// Give 1.4 % of Renut's). me3_capture_pool_split (init-only) + the in-run A/B 194: each list in a line of its own.
// The packed lists stay; each owner moves its own list's captures across when the half changes (no cross-thread swap).
bool CapturePoolSplitOn() {
  static const bool enabled = [] {
    const bool on = REXCVAR_GET(me3_capture_pool_split);
    if (on)
      RGPU_INFO("[renut] capture pool: the two threads' batch lists in separate lines (me3_capture_pool_split)");
    return on;
  }();
  return enabled && banjo::renut_gpu::Me3CapturePoolSplitAbOn();
}

class CapturePool {
public:
  // sa2-nx (2026-10-20): 'chain_locked' when the caller holds g_delta.mutex (the chain's draws): its batch is a plain
  // list that lock guards. Thread-local lists cost a call a use here (this toolchain's TLS goes through
  // __aarch64_read_tp: 0.8 % of the render thread in the second console run).
  DrawCapture *Take(bool chain_locked = false) {
    if (CaptureBatchesOn() && chain_locked) {
      std::vector<DrawCapture *> &taken = Lane(chain_taken_, taken_split_.list);
      if (taken.empty()) {
        std::lock_guard lock(mutex_);
        const size_t n = std::min(kBatch, free_.size());
        taken.assign(free_.end() - std::ptrdiff_t(n), free_.end());
        free_.resize(free_.size() - n);
        DropHeldLocked(n);  // ME3 (2026-12-13, port 385)
      }
      if (!taken.empty()) {
        DrawCapture *capture = taken.back();
        taken.pop_back();
        // me2-nx-deko (2026-11-03): the next draw's capture was last written by the render thread's core (Give): its
        // first lines start coming now, a whole UE3 draw (~15 us) before that draw takes it.
        if (!taken.empty()) {
          const char *next = reinterpret_cast<const char *>(taken.back());
          __builtin_prefetch(next, 1);
          __builtin_prefetch(next + 64, 1);
          __builtin_prefetch(next + 128, 1);
        }
        return capture;
      }
      return new DrawCapture();
    }
    {
      std::lock_guard lock(mutex_);
      if (!free_.empty()) {
        DrawCapture *capture = free_.back();
        free_.pop_back();
        DropHeldLocked(1);  // ME3 (2026-12-13, port 385)
        return capture;
      }
    }
    return new DrawCapture();
  }
  // sa2-nx (2026-10-20): 'render_thread' from the render thread's items (only that thread then touches its batch; a
  // queue run inline at shutdown has the render thread gone).
  void Give(DrawCapture *capture, bool render_thread = false) {
    if (!capture)
      return;
    if (banjo::renut_gpu::CapturePoolOn()) {
      capture->vertices.clear();
      capture->indices.clear();
      if (CaptureBatchesOn() && render_thread) {
        std::vector<DrawCapture *> &given = Lane(render_given_, given_split_.list);
        given.push_back(capture);
        if (given.size() < kBatch)
          return;
        std::lock_guard lock(mutex_);
        for (DrawCapture *c : given) {
          if (!KeepLocked(c))  // ME3 (2026-12-13, port 385): the count cap, and the byte cap when set
            delete c;
        }
        given.clear();
        return;
      }
      std::lock_guard lock(mutex_);
      if (KeepLocked(capture))  // ME3 (2026-12-13, port 385): the count cap, and the byte cap when set
        return;
    }
    delete capture;
  }

private:
  // ME3 (2026-12-14, me3_capture_pool_split): the owner's list for this half; what the other half's list still holds
  // moves over first (only the owning thread touches either of its two lists).
  static std::vector<DrawCapture *> &Lane(std::vector<DrawCapture *> &packed, std::vector<DrawCapture *> &split) {
    const bool on = CapturePoolSplitOn();
    std::vector<DrawCapture *> &use = on ? split : packed;
    std::vector<DrawCapture *> &other = on ? packed : split;
    if (!other.empty()) [[unlikely]] {
      use.insert(use.end(), other.begin(), other.end());
      other.clear();
    }
    return use;
  }
  struct alignas(64) SplitList {  // a line of its own (the class is then 64-aligned and a multiple of 64)
    std::vector<DrawCapture *> list;
  };
  static constexpr size_t kMaxFree = 2048;  // more than a frame's draws in flight
  static constexpr size_t kBatch = 32;      // sa2-nx: captures a thread takes or gives back at once
  // ME3 (2026-12-13, port 385): me3_renut_capture_pool_mb in bytes, read once (init-only); 0: no byte cap.
  static size_t MaxHeldBytes() {
    static const size_t v = size_t(std::clamp(int(REXCVAR_GET(me3_renut_capture_pool_mb)), 0, 512)) << 20;
    return v;
  }
  // The bytes a pooled capture holds: its buffers' storage, which the pool keeps for the next draw.
  static size_t HeldBytes(const DrawCapture &c) {
    return sizeof(DrawCapture) + c.state.capacity() + c.vertices.capacity() + c.indices.capacity() +
           c.verify.capacity();
  }
  // Under mutex_: 'c' into the pool if the count cap (and the byte cap, when set) leaves room.
  bool KeepLocked(DrawCapture *c) {
    if (free_.size() >= kMaxFree)
      return false;
    if (const size_t cap = MaxHeldBytes()) {
      const size_t held = HeldBytes(*c);
      if (held_ + held > cap)
        return false;
      free_held_.push_back(held);
      held_ += held;
    }
    free_.push_back(c);
    return true;
  }
  // Under mutex_: the last n captures left free_; their bytes leave held_ (free_held_ is in free_'s order).
  void DropHeldLocked(size_t n) {
    if (!MaxHeldBytes() || n == 0)
      return;
    const size_t end = free_held_.size();
    size_t bytes = 0;
    for (size_t i = end - n; i < end; ++i)
      bytes += free_held_[i];
    free_held_.resize(end - n);
    held_ -= bytes;
  }
  std::mutex mutex_;
  std::vector<DrawCapture *> free_;
  std::vector<size_t> free_held_;  // ME3 (2026-12-13, port 385): free_'s captures' bytes (byte cap only)
  size_t held_ = 0;                // their sum
  std::vector<DrawCapture *> chain_taken_;   // sa2-nx: under g_delta.mutex
  std::vector<DrawCapture *> render_given_;  // sa2-nx: the render thread's
  SplitList taken_split_;                    // ME3 (2026-12-14): chain_taken_ in a line of its own
  SplitList given_split_;                    // ME3 (2026-12-14): render_given_ in a line of its own
};
static_assert(sizeof(std::vector<DrawCapture *>) <= 64 && alignof(CapturePool) == 64 && sizeof(CapturePool) % 64 == 0);
CapturePool g_capture_pool;

// A Begin*Vertices draw waiting for its vertices, per device.
struct DeferredDraw {
  DrawCapture *capture = nullptr;  // owned (g_capture_pool)
  const u8 *scratch = nullptr;
  u32 bytes = 0;
  const u8 *index_scratch = nullptr;  // me2-nx-deko: BeginIndexedVertices
  u32 index_bytes = 0;
};
std::mutex g_deferred_mutex;
// ME2 (2026-10-28): a few slots by device instead of an unordered_map. Each Begin*Vertices draw (Umbra's ~400 test
// boxes a frame) inserted a map node and its flush erased it: a malloc and a free through the Switch's one malloc lock
// per draw (console stacks: rmutexLock <- _free_r <- _Hashtable <- FlushDeferredVertices). There is one device.
class DeferredSlots {
 public:
  using Slot = std::pair<u32, DeferredDraw>;
  DeferredSlots() { slots_.reserve(8); }
  Slot *begin() { return slots_.data(); }
  Slot *end() { return slots_.data() + slots_.size(); }
  Slot *find(u32 device_va) {
    for (Slot &s : slots_)
      if (s.first == device_va)
        return &s;
    return end();
  }
  void erase(Slot *it) {
    if (it != &slots_.back())
      *it = std::move(slots_.back());
    slots_.pop_back();
  }
  DeferredDraw &operator[](u32 device_va) {
    Slot *it = find(device_va);
    if (it != end())
      return it->second;
    slots_.push_back({device_va, DeferredDraw{}});
    return slots_.back().second;
  }
  size_t size() const { return slots_.size(); }

 private:
  std::vector<Slot> slots_;
};
DeferredSlots g_deferred;
// sa2-nx (2026-10-20, sa2_renut_callbacks_fast): g_deferred.size(), kept under g_deferred_mutex and read without it
// (FlushDeferredVertices: every hook calls it first). A Begin*Vertices draw is flushed by the next hook of its device,
// on the thread that made it, which sees the count in program order.
std::atomic<size_t> g_deferred_count{0};

// sa2-nx (2026-10-20, sa2_renut_snapshot_deltas): the delta chain's layout. Of the device's first kDeviceSnapshotSize
// bytes, the float constants (VertexShaderF, PixelShaderF: 8 KB, two thirds) go by the groups m_Pending marks dirty
// (one bit per four registers, bit 63 - group, as the recorded command buffers keep them: command_buffers.cpp); the
// rest goes by 64-byte chunks (30 before the constants, 47 after them, the last one 32 bytes), those that differ from
// the chain's previous draw (compared on the game thread with its shadow).
constexpr u32 kDeltaVertexF = u32(offsetof(d3d::Device, m_Constants) + offsetof(d3d::Constants, VertexShaderF));
constexpr u32 kDeltaPixelF = u32(offsetof(d3d::Device, m_Constants) + offsetof(d3d::Constants, PixelShaderF));
constexpr u32 kDeltaTailBegin = kDeltaPixelF + 256 * 16;
constexpr u32 kDeltaUnitBytes = 64;  // a chunk, and a constant group
constexpr u32 kDeltaHeadChunks = kDeltaVertexF / kDeltaUnitBytes;
constexpr u32 kDeltaTailBytes = d3d::kDeviceSnapshotSize - kDeltaTailBegin;
constexpr u32 kDeltaChunks = kDeltaHeadChunks + (kDeltaTailBytes + kDeltaUnitBytes - 1) / kDeltaUnitBytes;
static_assert(kDeltaVertexF % kDeltaUnitBytes == 0 && kDeltaPixelF == kDeltaVertexF + 256 * 16);
static_assert(kDeltaTailBegin == u32(offsetof(d3d::Device, m_Constants) + offsetof(d3d::Constants, VertexShaderB)));
static_assert(kDeltaChunks <= 128);
static_assert(kDeltaHeadChunks == kChainHeadChunks && kDeltaTailBegin == kChainTailBegin);  // draw.h's ChainHint

constexpr u32 DeltaChunkOffset(u32 i) {
  return i < kDeltaHeadChunks ? i * kDeltaUnitBytes : kDeltaTailBegin + (i - kDeltaHeadChunks) * kDeltaUnitBytes;
}
constexpr u32 DeltaChunkSize(u32 i) {
  return i < kDeltaHeadChunks ? kDeltaUnitBytes
                              : std::min(kDeltaUnitBytes, kDeltaTailBytes - (i - kDeltaHeadChunks) * kDeltaUnitBytes);
}

// sa2-nx (2026-10-20, sa2_renut_snapshot_deltas_narrow): the device bytes the render thread never reads from a draw's
// device (DrawStateLocked and what it calls: the accessors of render/draw.cpp, textures.cpp, surfaces.cpp, the pipeline
// key): before the fetch constants (the dirty masks, ring pointers and Set/Get*State call tables, which a recorded
// command buffer's replay leaves zero too), and the private words 11008-12223 (the creation thread, the fences, the
// swap flags: the hooks read and write them on the live device). Their chunks are not compared; the render thread's
// device keeps them as the frame's whole copy had them.
constexpr u32 kDeltaUnreadEnd = kDeltaVertexF - 0x300;  // 0x480: the fetch constants' start
constexpr u32 kDeltaPrivateUnreadBegin = 11008, kDeltaPrivateUnreadEnd = 12160;  /* ME3: 11008 = 172 * 64 (+0 region), 12160 = the 64-byte chunk holding the vertex declaration (12216); Lazarus/ME2 10880, 11776 */
constexpr bool DeltaChunkRead(u32 i) {
  const u32 at = DeltaChunkOffset(i);
  return !(at < kDeltaUnreadEnd || (at >= kDeltaPrivateUnreadBegin && at + 64 <= kDeltaPrivateUnreadEnd));
}
static_assert(kDeltaUnreadEnd == 0x480 && kDeltaUnreadEnd % kDeltaUnitBytes == 0);
static_assert((kDeltaPrivateUnreadBegin - kDeltaTailBegin) % kDeltaUnitBytes == 0 &&
              (kDeltaPrivateUnreadEnd - kDeltaTailBegin) % kDeltaUnitBytes == 0);
static_assert(d3d::kDeviceOffsetVertexDeclaration >= kDeltaPrivateUnreadEnd);
// The chunks compared: all, or the read ones.
struct DeltaChunkList {
  u32 count = 0;
  u8 index[128] = {};
  u16 offset[128] = {};  // me2-nx-deko (2026-10-27): DeltaChunkOffset(index[k]), for Lines64DiffMask16
  u32 whole = 0;         // me2-nx-deko: the leading entries that are whole 64-byte chunks (all but a short last one)
};
constexpr DeltaChunkList MakeDeltaChunkList(bool narrow) {
  DeltaChunkList l{};
  for (u32 i = 0; i < kDeltaChunks; ++i)
    if (!narrow || DeltaChunkRead(i)) {
      l.offset[l.count] = u16(DeltaChunkOffset(i));
      l.index[l.count++] = u8(i);
    }
  l.whole = l.count;
  while (l.whole && DeltaChunkSize(l.index[l.whole - 1]) != kDeltaUnitBytes)
    --l.whole;
  return l;
}
constexpr DeltaChunkList kDeltaAllChunks = MakeDeltaChunkList(false);
constexpr DeltaChunkList kDeltaReadChunks = MakeDeltaChunkList(true);
// me2-nx-deko: 12 of the 30 head chunks (from 0x480) + 27 of the 41 tail chunks (10112-12719 without 10880-11775).
// ME3: 12 + 29 of the 47 tail chunks (10112-13063 without 11008-12159); the last chunk is 8 bytes.
static_assert(kDeltaReadChunks.count == 41);
// Only the device's last chunk is short (48 bytes), and it is the last entry of both lists.
static_assert(kDeltaReadChunks.whole == 40 &&  /* ME3 (ME2: 38) */ kDeltaAllChunks.whole == kDeltaAllChunks.count - 1);
// Whether device byte 'at' is one the render thread reads (the verify mode compares those).
constexpr bool DeltaByteRead(u32 at) {
  return !(at < kDeltaUnreadEnd || (at >= kDeltaPrivateUnreadBegin && at < kDeltaPrivateUnreadEnd));
}

// me2-nx-deko (2026-11-04, me2_renut_watch_chunks): the watched range's chunk b (device bytes 64 b..) is the delta's
// chunk b below the float constants and b - 128 from the bool constants on (the float constants go by m_Pending).
constexpr u32 kWatchTailFirst = kDeltaTailBegin / kDeltaUnitBytes;  // 158
static_assert(kDeltaTailBegin % kDeltaUnitBytes == 0 && kWatchTailFirst - kDeltaHeadChunks == 128);
static_assert(kDeltaHeadChunks == 30 && kDeltaChunks == 77 /* ME3 (ME2: 71) */ && d3d::kDeviceSnapshotSize <= 256 * kDeltaUnitBytes);
// The delta chunks a list compares, as a mask (bit i % 64 of word i / 64).
struct DeltaChunkMask {
  uint64_t w[2] = {};
};
constexpr DeltaChunkMask MaskOf(const DeltaChunkList &l) {
  DeltaChunkMask m{};
  for (u32 k = 0; k < l.count; ++k)
    m.w[l.index[k] / 64] |= uint64_t(1) << (l.index[k] % 64);
  return m;
}
constexpr DeltaChunkMask kDeltaReadMask = MaskOf(kDeltaReadChunks), kDeltaAllMask = MaskOf(kDeltaAllChunks);
// The watched chunks marked since the last call, as delta chunks (and clears the marks).
inline DeltaChunkMask MapWatchMarks(const uint64_t (&d)[4]) {
  constexpr uint64_t kHead = (uint64_t(1) << kDeltaHeadChunks) - 1;
  // Device chunks 158..191 -> delta 30..63; 192..204 -> delta 64..76.
  DeltaChunkMask m;
  m.w[0] = (d[0] & kHead) | (d[2] & ~kHead);
  m.w[1] = d[3] & ((uint64_t(1) << (kDeltaChunks - 64)) - 1);
  return m;
}

inline DeltaChunkMask TakeWatchMarks(DeltaChunkMask *guest = nullptr) {
  uint64_t (&d)[4] = g_me2_watch.dirty;
  auto m = MapWatchMarks(d);
  d[0] = d[1] = d[2] = d[3] = 0;
#ifdef ME3_DELTA_WATCH
  if (me3_watch::range.load(std::memory_order_relaxed)) {
    uint64_t words[4];
    for (unsigned i = 0; i < 4; ++i) words[i] = me3_watch::Take(i);
    const auto writes = MapWatchMarks(words);
    if (guest) *guest = writes;
    for (unsigned w = 0; w < 2; ++w) m.w[w] |= writes.w[w];
  }
#else
  (void)guest;
#endif
  return m;
}

struct DeltaHeader {
  uint64_t chunks[2];  // chunk i follows: bit i % 64 of word i / 64
  uint64_t vs, ps;     // the float constant groups that follow (bit 63 - group), the vertex shader's first
  uint64_t raw;        // me2-nx-deko (me2_renut_watch_raw): the chunks were not compared (may equal the device's)
};
// The most a delta holds: every chunk and every group.
constexpr size_t kDeltaMaxBytes = sizeof(DeltaHeader) + d3d::kDeviceSnapshotSize;

// Calls f(first, count) for each run of consecutive groups in an m_Pending mask (bit 63 - group).
template <typename F>
void ForEachGroupRun(uint64_t mask, F f) {
  while (mask) {
    const u32 first = u32(std::countl_zero(mask));
    const u32 count = u32(std::countl_one(mask << first));
    f(first, count);
    mask = first + count >= 64 ? 0 : mask & (~uint64_t(0) >> (first + count));
  }
}

// Whether two whole chunks differ: fixed-size loads the compiler keeps inline and vectorises.
bool DeltaChunkDiffers(const u8 *a, const u8 *b) {
  uint64_t diff = 0;
  for (u32 k = 0; k < kDeltaUnitBytes; k += 8) {
    uint64_t x, y;
    std::memcpy(&x, a + k, 8);
    std::memcpy(&y, b + k, 8);
    diff |= x ^ y;
  }
  return diff != 0;
}

// ME3 (2026-12-13, ultimate port 316 / b1; the base's ShortChunkDiffers and deadpool-nx's ShortChunkCopy,
// deadpool_delta_copies): a short chunk (under 64 bytes: the device's last, 8 bytes in ME3) compared 8 bytes at a time
// and copied as fixed-size copies, the last overlapping the one before it, all of which the compiler keeps inline (a
// memcmp / memcpy of a size known only at run time was a library call).
inline bool ShortChunkDiffers(const u8 *a, const u8 *b, u32 size) {
  uint64_t diff = 0;
  u32 k = 0;
  for (; k + 8 <= size; k += 8) {
    uint64_t x, y;
    std::memcpy(&x, a + k, 8);
    std::memcpy(&y, b + k, 8);
    diff |= x ^ y;
  }
  for (; k < size; ++k)
    diff |= u8(a[k] ^ b[k]);
  return diff != 0;
}
inline void ShortChunkCopy(u8 *dst, const u8 *src, u32 size) {
  if (size >= 16) {
    u32 k = 0;
    for (; k + 16 <= size; k += 16)
      std::memcpy(dst + k, src + k, 16);
    if (k < size)
      std::memcpy(dst + size - 16, src + size - 16, 16);
    return;
  }
  if (size >= 8) {
    std::memcpy(dst, src, 8);
    std::memcpy(dst + size - 8, src + size - 8, 8);
    return;
  }
  if (size >= 4) {
    std::memcpy(dst, src, 4);
    std::memcpy(dst + size - 4, src + size - 4, 4);
    return;
  }
  for (u32 k = 0; k < size; ++k)
    dst[k] = src[k];
}
bool DeltaCopiesOn();  // ME3 (2026-12-13, ultimate port 316): deadpool_delta_copies, below

// The game threads' side of the chain.
struct DeltaChain {
  std::mutex mutex;                     // the chain's draws are made and queued in one order
  const d3d::Device *device = nullptr;  // the device it follows; none: the next draw rebases
  uint64_t vs = 0, ps = 0;              // groups whole captures consumed since its last draw: they follow
  uint64_t deltas = 0, rebases = 0, bytes = 0, chunks = 0, groups = 0;  // the 10 s report's
  uint64_t whole = 0;  // sa2-nx: whole captures outside the chain (Begin*Vertices draws), under the lock too
  bool raw_since_rebase = false;  // me2_renut_watch_raw: a raw delta left the shadow behind (a compare must rebase)
  alignas(64) u8 shadow[d3d::kDeviceSnapshotSize];  // the device at its last draw (the chunks)
};
DeltaChain g_delta;

// The render thread's side: the device the chain's draws rebuild.
alignas(64) u8 g_delta_device[d3d::kDeviceSnapshotSize];
std::atomic<uint64_t> g_delta_verified{0}, g_delta_differ{0};
// sa2_renut_snapshot_deltas_constants: the chain as a replay of the constant uploads' tracking (draw.h,
// ReplayConstants): its id (a new one at each whole copy; the top bit keeps it apart from the command buffers'
// replays, numbered from 1) and the float constant groups written since the upload last consumed them.
uint64_t g_chain_id = 0, g_chain_count = 0;
uint64_t g_chain_vs_dirty = ~uint64_t(0), g_chain_ps_dirty = ~uint64_t(0);
// sa2_renut_chain_reuse: the number of the chain's last draw (draw.h ChainHint::seq; from 2).
uint64_t g_chain_seq = 1;

bool DeltasOn() {
  static const bool on = REXCVAR_GET(sa2_renut_snapshot_deltas);
  return on;
}
bool ChainConstantsOn() {
  static const bool on = DeltasOn() && REXCVAR_GET(sa2_renut_snapshot_deltas_constants);
  return on;
}
bool CaptureBatchesOn() {
  static const bool on = REXCVAR_GET(sa2_renut_capture_batches);
  return on;
}
bool NeonCompareOn() {
  static const bool on = REXCVAR_GET(sa2_renut_neon_compare);
  return on;
}
// ME3 (2026-12-13, ultimate port 316): deadpool_delta_copies (CaptureDelta, DeviceForDraw, PrefetchDelta).
bool DeltaCopiesOn() {
  static const bool on = REXCVAR_GET(deadpool_delta_copies);
  return on;
}
// sa2-nx (2026-10-20, from futari-nx via peggle2-nx): sa2_renut_deferred_chain (QueueDeferredDraw).
bool DeferredChainOn() {
  static const bool on = REXCVAR_GET(sa2_renut_deferred_chain);
  return on;
}
bool DeltasNarrowOn() {
  static const bool on = REXCVAR_GET(sa2_renut_snapshot_deltas_narrow);
  return on;
}
#ifdef ME3_DELTA_WATCH
bool SelectiveOn() {
  // Only the 41-chunk list has been checked against the TU6 writer map.
  static const bool on = DeltasOn() && DeltasNarrowOn() && REXCVAR_GET(me3_delta_selective);
  return on;
}
// Only the producer accesses these under g_delta.mutex. The consumer may
// independently trip the fail-closed latch during snapshot verification.
std::atomic<bool> g_select_failed{false};
struct SelectStats {
  uint64_t fast = 0, control = 0, audits = 0, filtered = 0;
} g_select_stats;
bool g_select_active = false;
uint64_t g_select_run = 0;
bool g_select_guest = false;
#endif
bool WatchChunksOn() {
#ifdef ME3_DELTA_WATCH
  static const bool on = SelectiveOn() ||
      (DeltasOn() && REXCVAR_GET(me2_renut_watch_chunks) && REXCVAR_GET(me2_renut_watch_verify));
  return on;
#else
  static const bool on = DeltasOn() && REXCVAR_GET(me2_renut_watch_chunks);
  return on;
#endif
}
bool WatchVerifyOn() {
  static const bool on = WatchChunksOn() && REXCVAR_GET(me2_renut_watch_verify);
  return on;
}
bool WatchRawOn() {
#ifdef ME3_DELTA_WATCH
  return false;  // the audit needs an up-to-date shadow
#else
  static const bool on = WatchChunksOn() && !WatchVerifyOn() && REXCVAR_GET(me2_renut_watch_raw);
  return on && !(g_delta_raw_ab_off && g_delta_raw_ab_off());
#endif
}
// The watch marks' 10 s counts (under g_delta.mutex): deltas, marked chunks, chunks the verify found changed unmarked.
uint64_t g_watch_deltas = 0, g_watch_marked = 0, g_watch_unmarked = 0;
#ifdef ME3_DELTA_WATCH
uint64_t g_watch_guest = 0;
#endif
bool DeltasVerifyOn() {
  static const bool on = DeltasOn() && REXCVAR_GET(sa2_renut_snapshot_deltas_verify);
  return on;
}

// The original draw calls consume the device's dirty masks as they write
// their packets; a snapshot taken after this has them clear, as the command
// buffer ops' do.
layout_guard::Guard g_layout_guard;  // ME3 port 391: under the chain's serialisation (g_delta.mutex)
void ClearPending(d3d::Device *device) {
  // sa2-nx (sa2_renut_snapshot_deltas): the dirty constant groups a whole capture consumes go with the chain's next
  // delta (its callers hold g_delta.mutex when the deltas are on).
  if (device == g_delta.device) {
    g_delta.vs |= uint64_t(device->m_Pending[0]);
    g_delta.ps |= uint64_t(device->m_Pending[1]);
  }
  // Port 391: the marks this whole capture consumes still count for the layout guard's window on this device.
  g_layout_guard.Fold(device, uint64_t(device->m_Pending[0]), uint64_t(device->m_Pending[1]));
  for (auto &mask : device->m_Pending)
    mask = 0;
}

// ME2 (2026-10-28, me2_occlusion_umbra_defer), render thread: the device bytes that may have changed since the last
// held-back draw's private copy (the chunks and constant groups of every delta since; 'all' after a whole device), so a
// held-back draw whose device equals that copy shares it (Umbra's boxes: ~4,500 a frame on the console; a copy each
// cost the render thread ~60 MB a frame). g_defer_replayed: a replay ran since the chain's last draw, whose memos
// (sa2_renut_chain_reuse) the chain's next draw must not take.
struct DeferAcc {
  bool all = true;
  uint64_t chunks[2] = {};
  uint64_t vs = 0, ps = 0;
} g_defer_acc;
std::shared_ptr<std::vector<u8>> g_defer_last;
bool g_defer_replayed = false;

// me2_renut_watch_raw's counts (Renut's render thread): chunks that came uncompared, and how many of them had changed.
std::atomic<uint64_t> g_delta_raw_taken{0}, g_delta_raw_changed{0};

// sa2-nx (sa2_renut_snapshot_deltas), on the render thread: the device a queued draw reads.
// ME3 (2026-12-22): the chain's last draw was a batch's last follower (DrawFollowersLocked): the index buffer, these chunks
// and the constants it had differ from the rebuilt device, which is the batch's first draw's again.
bool g_batch_tail = false;
uint64_t g_batch_tail_chunks[2] = {};
constexpr u32 kIndexBufferChunk = ChainChunkOf(d3d::kDeviceOffsetIndexBuffer);
static_assert(kIndexBufferChunk >= 64 && kIndexBufferChunk < 128);
constexpr uint64_t kIndexBufferChunkBit = uint64_t(1) << (kIndexBufferChunk - 64);

const u8 *DeviceForDraw(const DrawCapture &capture) {
  if (g_defer_replayed) {
    ++g_chain_seq;  // a gap: nothing the replays left in the memos is reused
    g_defer_replayed = false;
  }
  if (capture.snapshot == SnapshotKind::Whole) {
    g_chain_hint = {};  // not a chain draw (sa2_renut_chain_reuse)
    g_defer_acc.all = true;
    return capture.state.data();
  }
  if (capture.snapshot == SnapshotKind::Rebase) {
    g_defer_acc.all = true;
    std::memcpy(g_delta_device, capture.state.data(), d3d::kDeviceSnapshotSize);
    g_chain_id = (uint64_t(1) << 63) | ++g_chain_count;  // its first draw compares every group
    g_chain_vs_dirty = g_chain_ps_dirty = ~uint64_t(0);
    g_chain_hint.seq = ++g_chain_seq;
    g_chain_hint.changed[0] = g_chain_hint.changed[1] = ~uint64_t(0);  // a whole copy: every chunk
    g_batch_tail = false;
  } else {
    const u8 *from = capture.state.data();
    DeltaHeader h;
    std::memcpy(&h, from, sizeof(h));
    from += sizeof(h);
    // me2-nx-deko (me2_renut_watch_raw): uncompared chunks are compared here; only those that differ count as changed.
    uint64_t changed[2] = {h.chunks[0], h.chunks[1]};
    for (u32 word = 0; word < 2; ++word) {
      for (uint64_t bits = h.chunks[word]; bits; bits &= bits - 1) {
        const u32 i = word * 64 + u32(std::countr_zero(bits));
        const u32 size = DeltaChunkSize(i);
        u8 *const to = g_delta_device + DeltaChunkOffset(i);
        if (h.raw && std::memcmp(to, from, size) == 0) {
          changed[word] &= ~(uint64_t(1) << (i % 64));
        } else if (size == kDeltaUnitBytes) {
          // Whole chunks as a fixed-size copy, which stays inline.
          std::memcpy(to, from, kDeltaUnitBytes);
        } else if (DeltaCopiesOn()) {
          ShortChunkCopy(to, from, size);  // ME3 (2026-12-13, ultimate port 316): deadpool_delta_copies
        } else {
          std::memcpy(to, from, size);
        }
        from += size;
      }
    }
    g_chain_hint.seq = ++g_chain_seq;
    g_chain_hint.changed[0] = changed[0];
    g_chain_hint.changed[1] = changed[1];
    g_chain_hint.consts_changed = (h.vs | h.ps) != 0;
    if (g_batch_tail) [[unlikely]] {
      g_batch_tail = false;
      g_chain_hint.changed[0] |= g_batch_tail_chunks[0];
      g_chain_hint.changed[1] |= g_batch_tail_chunks[1];
      g_chain_hint.consts_changed = true;
    }
    g_chain_vs_dirty |= h.vs;
    g_chain_ps_dirty |= h.ps;
    g_defer_acc.chunks[0] |= changed[0];
    g_defer_acc.chunks[1] |= changed[1];
    g_defer_acc.vs |= h.vs;
    g_defer_acc.ps |= h.ps;
    if (h.raw) {
      g_delta_raw_taken.fetch_add(uint64_t(std::popcount(h.chunks[0]) + std::popcount(h.chunks[1])),
                                  std::memory_order_relaxed);
      g_delta_raw_changed.fetch_add(uint64_t(std::popcount(changed[0]) + std::popcount(changed[1])),
                                    std::memory_order_relaxed);
    }
    for (const auto [dirty, base] : {std::pair{h.vs, kDeltaVertexF}, std::pair{h.ps, kDeltaPixelF}}) {
      ForEachGroupRun(dirty, [&](u32 first, u32 count) {
        const u32 bytes = count * kDeltaUnitBytes;
        CopyUnits64(g_delta_device + base + first * kDeltaUnitBytes, from, count);
        from += bytes;
      });
    }
  }
  if (!capture.verify.empty()) {
    g_delta_verified.fetch_add(1, std::memory_order_relaxed);
    // sa2-nx (sa2_renut_snapshot_deltas_narrow): the bytes the render thread reads; with the narrow compare off, all.
    bool same;
    if (DeltasNarrowOn()) {
      same = std::memcmp(g_delta_device + kDeltaUnreadEnd, capture.verify.data() + kDeltaUnreadEnd,
                         kDeltaPrivateUnreadBegin - kDeltaUnreadEnd) == 0 &&
             std::memcmp(g_delta_device + kDeltaPrivateUnreadEnd, capture.verify.data() + kDeltaPrivateUnreadEnd,
                         d3d::kDeviceSnapshotSize - kDeltaPrivateUnreadEnd) == 0;
    } else {
      same = std::memcmp(g_delta_device, capture.verify.data(), d3d::kDeviceSnapshotSize) == 0;
    }
    if (!same) {
      g_delta_differ.fetch_add(1, std::memory_order_relaxed);
#ifdef ME3_DELTA_WATCH
      if (SelectiveOn()) g_select_failed.store(true, std::memory_order_relaxed);
#endif
      static uint32_t logged = 0;
      if (logged < 8) {
        ++logged;
        u32 at = 0;
        while (at < d3d::kDeviceSnapshotSize &&
               (g_delta_device[at] == capture.verify[at] || (DeltasNarrowOn() && !DeltaByteRead(at))))
          ++at;
        RGPU_WARN("Device snapshot delta: the rebuilt device differs from the device at +{} ({} draw): {:02X}, the "
                  "device {:02X} (sa2_renut_snapshot_deltas_verify)",
                  at, capture.snapshot == SnapshotKind::Rebase ? "a whole" : "a delta", g_delta_device[at],
                  capture.verify[at]);
      }
#ifdef ME3_DELTA_WATCH
      if (SelectiveOn()) std::memcpy(g_delta_device, capture.verify.data(), d3d::kDeviceSnapshotSize);
#endif
    }
  }
  return g_delta_device;
}

// ME3 (2026-12-22, draw_batch.h), render thread: the draws that go with the chain draw just made. Each is a chain draw of
// its own whose device is the first one's with the index buffer and the patches changed; the device is put back after them,
// as the game thread's side of the chain knows only the first draw.
//
// ME3 (2026-12-22, me3_instancing): followers that draw the same mesh (index buffer and range) and differ in the world matrix
// alone go in one draw call each kMaxMeshInstances, when the vertex shader has an instanced copy (shader_library.h
// FindInstancedEntry): their matrices are written to c16.. of the device, one after another. The same shader text and
// order of operations, so the same depth.
struct InstancingStats {
  uint64_t copies = 0, draws = 0, singles = 0, failed = 0, frame0 = 0;
  uint64_t base_copies = 0, base_draws = 0, base_singles = 0, base_failed = 0, base_unready = 0, base_split = 0;
  std::chrono::steady_clock::time_point since{};
} g_instancing;

void ReportInstancing() {
  InstancingStats &s = g_instancing;
  const auto now = std::chrono::steady_clock::now();
  const uint64_t frame = g_sa2_game_frames.load(std::memory_order_relaxed);
  if (s.since != std::chrono::steady_clock::time_point{}) {
    if (now - s.since < std::chrono::seconds(10)) return;
    const double f = double(std::max<uint64_t>(frame - s.frame0, 1));
    RGPU_INFO("[instancing] a frame: {:.1f} meshes in {:.1f} instanced draws, {:.1f} grouped meshes drawn singly; {} draws failed",
              double(s.copies) / f, double(s.draws) / f, double(s.singles) / f, s.failed);
    if (s.base_copies || s.base_singles)
      RGPU_INFO("[instancing] colour, a frame: {:.1f} meshes in {:.1f} instanced draws, {:.1f} grouped meshes drawn singly; "
                "{:.1f} copies whose light was not ready, {:.1f} alone in their buffer; {} draws failed",
                double(s.base_copies) / f, double(s.base_draws) / f, double(s.base_singles) / f, double(s.base_unready) / f,
                double(s.base_split) / f, s.base_failed);
  }
  s = {};
  s.since = now;
  s.frame0 = frame;
}

// me3_instancing_census: the group's meshes by index buffer and range, its first one included.
void CopiesCensus(const BatchFollowers &batch, const DrawCall &first, size_t stride) {
  struct Kind { uint64_t copies = 0, sets = 0, most = 0; };
  static std::map<std::string, Kind> kinds;
  static std::map<std::string, std::string> declarations;
  static uint64_t frame0 = g_sa2_game_frames.load();
  static auto since = std::chrono::steady_clock::now();
  std::map<std::array<u32, 3>, std::vector<const u8 *>> sets;
  std::vector<u8> own;
  for (const BatchPatch &p : batch.patches) own.insert(own.end(), g_delta_device + p.at, g_delta_device + p.at + p.size);
  u32 ib;
  std::memcpy(&ib, g_delta_device + d3d::kDeviceOffsetIndexBuffer, 4);
  sets[{__builtin_bswap32(ib), first.start_index, first.count}].push_back(own.data());
  for (size_t i = 0; i < batch.draws.size(); ++i)
    sets[{batch.draws[i].index_buffer, batch.draws[i].start_index, batch.draws[i].count}].push_back(batch.bytes.data() + stride * i);
  const std::string shaders = DescribeDrawShadersLocked(g_delta_device, false);
  for (const auto &[mesh, copies] : sets) {
    if (copies.size() < 3) continue;
    std::string vary = " vary:", same = " | same:";
    size_t at = 0;
    for (const BatchPatch &p : batch.patches) {
      bool differs = false;
      for (const u8 *c : copies) differs |= std::memcmp(c + at, copies[0] + at, p.size) != 0;
      at += p.size;
      const bool pixel = p.at >= kDeltaPixelF, constant = p.at >= kDeltaVertexF && p.at < kDeltaTailBegin;
      (differs ? vary : same) += constant ? fmt::format(" {} c{}[{}]", pixel ? "ps" : "vs", (p.at - (pixel ? kDeltaPixelF : kDeltaVertexF)) / 16, p.size)
                                          : fmt::format(" +{:X}[{}]", p.at, p.size);
    }
    Kind &k = kinds[shaders + vary + same];
    k.copies += copies.size();
    ++k.sets;
    k.most = std::max<uint64_t>(k.most, copies.size());
    if (declarations.size() < 200 && !declarations.contains(shaders)) {
      declarations[shaders] = DescribeDrawShadersLocked(g_delta_device, true);
      RGPU_INFO("[copies-declaration] {}:{}", shaders, declarations[shaders]);
    }
  }
  const auto now = std::chrono::steady_clock::now();
  if (now - since < std::chrono::seconds(10)) return;
  const uint64_t frame = g_sa2_game_frames.load();
  const double f = double(std::max<uint64_t>(frame - frame0, 1));
  for (const auto &[text, k] : kinds)
    RGPU_INFO("[copies] a frame: {:.1f} copies in {:.1f} sets (most {}): {}", double(k.copies) / f, double(k.sets) / f, k.most, text);
  kinds.clear();
  since = now;
  frame0 = frame;
}

// me3_instancing_base: the group's copies of one mesh that one draw can take: they differ in c6-c14 and the light map stream
// alone and have their baked light ready in one buffer. 'taken' marks their followers. Changes the device's patched bytes.
struct BaseInstances {
  BatchFollower mesh;
  std::vector<u32> followers;
  std::vector<u8> registers;  // kBaseInstanceRegisters * 16 bytes a copy, as the device has them
  plume::RenderBuffer *buffer = nullptr;
  u32 buffer_bytes = 0;
};
constexpr u32 kLightStream = 3, kLightFetchAt = 0x6F0 + 8 * (17 - kLightStream), kLightSourceAt = 0x320C + 4 * kLightStream;
static_assert(d3d::kDeviceOffsetStreamSources + 4 * kLightStream == kLightSourceAt);

size_t CollectBaseInstances(const BatchFollowers &batch, const DrawCall &first, size_t stride, size_t least,
                            std::vector<BaseInstances> &out, std::vector<u8> &taken) {
  constexpr u32 kOwnAt = kDeltaVertexF + 6 * 16, kOwnEnd = kOwnAt + kBaseInstanceRegisters * 16;
  constexpr size_t kOwnBytes = kBaseInstanceRegisters * 16;
  bool light = false;
  std::vector<std::pair<size_t, size_t>> fixed;  // parts of a follower's bytes its set must share
  size_t at = 0;
  for (const BatchPatch &p : batch.patches) {
    if (p.at == kLightFetchAt && p.size == 8)
      light = true;
    else if (!(p.at == kLightSourceAt && p.size == 4) && !(p.at >= kOwnAt && p.at + p.size <= kOwnEnd))
      fixed.emplace_back(at, p.size);
    at += p.size;
  }
  if (!light) return 0;
  const u8 *const bytes = batch.bytes.data();
  static std::vector<std::vector<u32>> sets;
  size_t set_count = 0;
  for (u32 i = 0; i < batch.draws.size(); ++i) {
    const BatchFollower &f = batch.draws[i];
    size_t k = 0;
    for (; k < set_count; ++k) {
      const u32 other = sets[k][0];
      const BatchFollower &g = batch.draws[other];
      if (g.index_buffer != f.index_buffer || g.start_index != f.start_index || g.count != f.count) continue;
      bool same = true;
      for (const auto &[from, size] : fixed)
        same = same && std::memcmp(bytes + stride * i + from, bytes + stride * other + from, size) == 0;
      if (same) break;
    }
    if (k == set_count) {
      if (set_count == sets.size()) sets.emplace_back();
      sets[set_count++].clear();
    }
    sets[k].push_back(i);
  }
  size_t count = 0;
  for (size_t k = 0; k < set_count; ++k) {
    if (sets[k].size() < least) continue;
    const BatchFollower &mesh = batch.draws[sets[k][0]];
    DrawCall call = first;
    call.start_index = mesh.start_index;
    call.count = mesh.count;
    const u32 be = __builtin_bswap32(mesh.index_buffer);
    std::memcpy(g_delta_device + d3d::kDeviceOffsetIndexBuffer, &be, 4);
    InstanceLightMaps lights;
    if (!lights.Open(g_delta_device, call, kLightStream)) continue;
    const size_t set_first = count;
    for (const u32 i : sets[k]) {
      const u8 *from = bytes + stride * i;
      for (const BatchPatch &p : batch.patches) {
        std::memcpy(g_delta_device + p.at, from, p.size);
        from += p.size;
      }
      InstanceLightMap map;
      if (!lights.Find(g_delta_device, call, map)) {
        ++g_instancing.base_unready;
        continue;
      }
      size_t m = set_first;
      while (m < count && (out[m].buffer != map.buffer || out[m].followers.size() == kMaxBaseInstances)) ++m;
      if (m == count) {
        if (count == out.size()) out.emplace_back();
        BaseInstances &made = out[count++];
        made.mesh = mesh;
        made.followers.clear();
        made.registers.clear();
        made.buffer = map.buffer;
        made.buffer_bytes = map.buffer_bytes;
      }
      BaseInstances &to = out[m];
      to.followers.push_back(i);
      const size_t own = to.registers.size();
      to.registers.resize(own + kOwnBytes);
      std::memcpy(to.registers.data() + own, g_delta_device + kOwnAt, kOwnBytes);
      const u32 block = __builtin_bswap32(std::bit_cast<u32>(float(map.block)));
      std::memcpy(to.registers.data() + own + 4 * 16 + 12, &block, 4);  // c10.w
      static const bool mark = REXCVAR_GET(me3_instancing_base_mark);
      if (mark) {
        const u32 red[4] = {__builtin_bswap32(std::bit_cast<u32>(40.0f)), 0, 0, 0};
        std::memcpy(to.registers.data() + own + 7 * 16, red, 16);  // c13, c14: the light's scales
        std::memcpy(to.registers.data() + own + 8 * 16, red, 16);
      }
    }
  }
  for (size_t m = 0; m < count; ++m) {
    if (out[m].followers.size() < least) {
      g_instancing.base_split += out[m].followers.size();
      out[m].followers.clear();
    }
    for (const u32 i : out[m].followers) taken[i] = 1;
  }
  return count;
}

void DrawFollowersLocked(DrawCapture &capture, const DrawCall &first, const ReplayConstants &chain) {
  BatchFollowers &batch = capture.followers;
  u8 *const buffer = g_delta_device + d3d::kDeviceOffsetIndexBuffer;
  uint64_t vs = 0, ps = 0, chunks[2] = {0, kIndexBufferChunkBit};
  size_t stride = 0;
  for (const BatchPatch &p : batch.patches) {
    stride += p.size;
    const u32 last = p.at + p.size - 1;
    if (p.at >= kDeltaVertexF && last < kDeltaTailBegin) {
      const bool pixel = p.at >= kDeltaPixelF;
      const u32 from = pixel ? kDeltaPixelF : kDeltaVertexF;
      for (u32 g = (p.at - from) / kDeltaUnitBytes; g <= (last - from) / kDeltaUnitBytes; ++g)
        (pixel ? ps : vs) |= uint64_t(1) << (63 - g);
    } else {
      for (u32 c = ChainChunkOf(p.at); c <= ChainChunkOf(last); ++c)
        chunks[c / 64] |= uint64_t(1) << (c % 64);
    }
  }
  if (batch.bytes.size() != stride * batch.draws.size()) {  // never expected
    static bool told = false;
    if (!std::exchange(told, true)) RGPU_WARN("Batch dropped: {} bytes for {} draws of {}", batch.bytes.size(), batch.draws.size(), stride);
    batch.Clear();
    return;
  }
  static std::vector<u8> old;
  old.resize(stride);
  u8 old_buffer[4];
  std::memcpy(old_buffer, buffer, 4);
  size_t at = 0;
  for (const BatchPatch &p : batch.patches) {
    std::memcpy(old.data() + at, g_delta_device + p.at, p.size);
    at += p.size;
  }
  const u8 *from = batch.bytes.data();
  DrawCall call = first;
  static const bool census = REXCVAR_GET(me3_instancing_census);
  if (census) CopiesCensus(batch, first, stride);
  // me3_instancing: 'sets', the followers of one mesh; 'single' those left for the loop below.
  static const bool instancing = REXCVAR_GET(me3_instancing);
  constexpr size_t kMinInstances = 3;  // a shader change and back costs about two of the draws it replaces
  constexpr u32 kWorldAt = kDeltaVertexF + 6 * 16, kInstancesAt = kDeltaVertexF + kInstanceRegister * 16;
  static std::vector<std::vector<u32>> sets;
  size_t set_count = 0;
  const bool world_only = batch.patches.size() == 1 && batch.patches[0].at == kWorldAt && batch.patches[0].size == 64;
  if (instancing && world_only && batch.draws.size() >= kMinInstances && banjo::renut_gpu::Me3AbTargetOn(222) &&
      InstancedShaderReadyLocked(g_delta_device)) {
    for (u32 i = 0; i < batch.draws.size(); ++i) {
      const BatchFollower &f = batch.draws[i];
      size_t k = 0;
      while (k < set_count) {
        const BatchFollower &g = batch.draws[sets[k][0]];
        if (g.index_buffer == f.index_buffer && g.start_index == f.start_index && g.count == f.count) break;
        ++k;
      }
      if (k == set_count) {
        if (set_count == sets.size()) sets.emplace_back();
        sets[set_count++].clear();
      }
      sets[k].push_back(i);
    }
  }
  static std::vector<u8> instanced;  // the follower is in an instanced draw
  instanced.assign(batch.draws.size(), 0);
  for (size_t k = 0; k < set_count; ++k)
    if (sets[k].size() >= kMinInstances)
      for (const u32 i : sets[k]) instanced[i] = 1;
  static const bool instancing_base = REXCVAR_GET(me3_instancing_base);
  static std::vector<BaseInstances> base_sets;
  const size_t base_count = instancing_base && !world_only && batch.draws.size() >= kMinInstances &&
                                    banjo::renut_gpu::Me3AbTargetOn(223)
                                ? CollectBaseInstances(batch, first, stride, kMinInstances, base_sets, instanced)
                                : 0;
  const auto draw_one = [&](u32 index) {
    const BatchFollower &f = batch.draws[index];
    from = batch.bytes.data() + stride * index;
    const u32 be = __builtin_bswap32(f.index_buffer);
    std::memcpy(buffer, &be, 4);
    for (const BatchPatch &p : batch.patches) {
      std::memcpy(g_delta_device + p.at, from, p.size);
      from += p.size;
    }
    call.start_index = f.start_index;
    call.count = f.count;
    g_chain_hint.seq = ++g_chain_seq;
    g_chain_hint.changed[0] = chunks[0];
    g_chain_hint.changed[1] = chunks[1];
    g_chain_hint.consts_changed = true;
    g_chain_vs_dirty |= vs;
    g_chain_ps_dirty |= ps;
    DrawStateLocked(g_delta_device, call, &chain);
  };
  for (u32 i = 0; i < batch.draws.size(); ++i)
    if (!instanced[i]) {
      draw_one(i);
      ++(world_only ? g_instancing.singles : g_instancing.base_singles);
    }
  uint64_t instance_groups = 0;  // the constant groups written below
  alignas(64) static u8 old_instances[kMaxMeshInstances * 64];
  for (size_t k = 0; k < set_count; ++k) {
    const std::vector<u32> &set = sets[k];
    if (set.size() < kMinInstances) continue;
    if (!instance_groups) std::memcpy(old_instances, g_delta_device + kInstancesAt, sizeof(old_instances));
    for (size_t first_copy = 0; first_copy < set.size(); first_copy += kMaxMeshInstances) {
      const u32 n = u32(std::min<size_t>(set.size() - first_copy, kMaxMeshInstances));
      const BatchFollower &f = batch.draws[set[first_copy]];
      const u32 be = __builtin_bswap32(f.index_buffer);
      std::memcpy(buffer, &be, 4);
      uint64_t groups = 0;
      for (u32 i = 0; i < n; ++i) {
        std::memcpy(g_delta_device + kInstancesAt + 64 * i, batch.bytes.data() + stride * set[first_copy + i], 64);
        groups |= uint64_t(1) << (63 - (kInstanceRegister / 4 + i));
      }
      instance_groups |= groups;
      DrawCall many = first;
      many.start_index = f.start_index;
      many.count = f.count;
      many.instances = n;
      g_chain_hint.seq = ++g_chain_seq;
      g_chain_hint.changed[0] = chunks[0];
      g_chain_hint.changed[1] = chunks[1];
      g_chain_hint.consts_changed = true;
      g_chain_vs_dirty |= groups;
      if (DrawStateLocked(g_delta_device, many, &chain)) {
        g_instancing.copies += n;
        ++g_instancing.draws;
      } else {
        ++g_instancing.failed;
        for (u32 i = 0; i < n; ++i) draw_one(set[first_copy + i]);
      }
    }
  }
  for (size_t m = 0; m < base_count; ++m) {
    const BaseInstances &set = base_sets[m];
    const u32 n = u32(set.followers.size());
    if (!n) continue;
    if (!instance_groups) std::memcpy(old_instances, g_delta_device + kInstancesAt, sizeof(old_instances));
    const u32 be = __builtin_bswap32(set.mesh.index_buffer);
    std::memcpy(buffer, &be, 4);
    from = batch.bytes.data() + stride * set.followers[0];  // what the set shares, and a stream 3 to bind
    for (const BatchPatch &p : batch.patches) {
      std::memcpy(g_delta_device + p.at, from, p.size);
      from += p.size;
    }
    std::memcpy(g_delta_device + kInstancesAt, set.registers.data(), set.registers.size());
    uint64_t groups = 0;
    for (u32 g = kInstanceRegister / 4; g <= (kInstanceRegister + n * kBaseInstanceRegisters - 1) / 4; ++g)
      groups |= uint64_t(1) << (63 - g);
    instance_groups |= groups;
    DrawCall many = first;
    many.start_index = set.mesh.start_index;
    many.count = set.mesh.count;
    many.instances = n;
    many.instance_buffer = set.buffer;
    many.instance_buffer_bytes = set.buffer_bytes;
    g_chain_hint.seq = ++g_chain_seq;
    g_chain_hint.changed[0] = chunks[0];
    g_chain_hint.changed[1] = chunks[1];
    g_chain_hint.consts_changed = true;
    g_chain_vs_dirty |= vs | groups;
    g_chain_ps_dirty |= ps;
    if (DrawStateLocked(g_delta_device, many, &chain)) {
      g_instancing.base_copies += n;
      ++g_instancing.base_draws;
    } else {
      ++g_instancing.base_failed;
      for (const u32 i : set.followers) draw_one(i);
    }
  }
  if (instance_groups) {
    std::memcpy(g_delta_device + kInstancesAt, old_instances, sizeof(old_instances));
    g_chain_vs_dirty |= instance_groups;
  }
  if (instancing || instancing_base) ReportInstancing();
  at = 0;
  for (const BatchPatch &p : batch.patches) {
    std::memcpy(g_delta_device + p.at, old.data() + at, p.size);
    at += p.size;
  }
  std::memcpy(buffer, old_buffer, 4);
  g_chain_vs_dirty |= vs;
  g_chain_ps_dirty |= ps;
  g_batch_tail = true;
  g_batch_tail_chunks[0] = chunks[0];
  g_batch_tail_chunks[1] = chunks[1];
  batch.Clear();
}

// ME3 (2026-12-22, QueueBoxDraws): a few lists kept for the next batches.
std::mutex g_box_draws_mutex;
std::vector<BoxDraws *> g_box_draws_free;
void GiveBoxDraws(BoxDraws *boxes) {
  boxes->draws.clear();
  boxes->bytes.clear();
  std::lock_guard lock(g_box_draws_mutex);
  g_box_draws_free.push_back(boxes);
}

// The first draw applies the chain's delta; to the next ones nothing changed but the user memory (RepeatDrawLocked).
void DrawBoxesLocked(DrawCapture &capture, const u8 *device, DrawCall call, const ReplayConstants &chain) {
  BoxDraws &boxes = *capture.boxes;
  bool first = true;
  for (const BoxDraw &b : boxes.draws) {
    call.count = b.index_count;
    call.up_vertex_count = b.vertex_count;
    call.up_vertices = boxes.bytes.data() + b.vertices;
    call.up_indices = boxes.bytes.data() + b.indices;
    if (!std::exchange(first, false)) {
      g_chain_hint.seq = ++g_chain_seq;
      g_chain_hint.changed[0] = g_chain_hint.changed[1] = 0;
      g_chain_hint.consts_changed = false;
    }
    boxes.query_op(0, b.query);
    DrawStateLocked(device, call, &chain);
    boxes.query_op(b.query, 0);
  }
  GiveBoxDraws(std::exchange(capture.boxes, nullptr));
}

// ME3 (2026-12-23, QueueLinkDraws): each draw = the one before it + its patches, on the chain's device copy.
std::mutex g_link_draws_mutex;
std::vector<LinkDraws *> g_link_draws_free;
void GiveLinkDraws(LinkDraws *links) {
  links->Clear();
  std::lock_guard lock(g_link_draws_mutex);
  g_link_draws_free.push_back(links);
}

// ME3 (2026-12-23, QueueOpenLinkDraws): the item is there before its draws.
std::mutex g_open_links_mutex;
std::condition_variable g_open_links_closed;
std::atomic<uint64_t> g_open_links_items{0}, g_open_links_waited{0}, g_open_links_ns{0};
void WaitOpenLinks(LinkDraws &links) {
  if (links.open.load(std::memory_order_acquire) == 0)
    return;
  const auto start = std::chrono::steady_clock::now();
  for (u32 i = 0; i < 64 && links.open.load(std::memory_order_acquire); ++i)
    std::this_thread::yield();
  if (links.open.load(std::memory_order_acquire)) {
    std::unique_lock lock(g_open_links_mutex);
    g_open_links_closed.wait(lock, [&] { return links.open.load(std::memory_order_acquire) == 0; });
  }
  g_open_links_waited.fetch_add(1, std::memory_order_relaxed);
  g_open_links_ns.fetch_add(
      uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count()),
      std::memory_order_relaxed);
}

void DrawLinksLocked(DrawCapture &capture, DrawCall call, const ReplayConstants &chain) {
  LinkDraws &links = *capture.links;
  alignas(64) static u8 old[d3d::kDeviceSnapshotSize];
  std::memcpy(old, g_delta_device, sizeof(old));
  uint64_t all_vs = 0, all_ps = 0, all_chunks[2] = {0, kIndexBufferChunkBit};
  const BatchPatch *patch = links.patches.data();
  const u8 *from = links.bytes.data();
  bool first = true;
  for (const LinkDraw &d : links.draws) {
    uint64_t vs = 0, ps = 0, chunks[2] = {0, kIndexBufferChunkBit};
    for (u32 i = 0; i < d.patches; ++i, ++patch) {
      const u32 at = patch->at, last = at + patch->size - 1;
      std::memcpy(g_delta_device + at, from, patch->size);
      from += patch->size;
      if (at >= kDeltaVertexF && last < kDeltaTailBegin) {
        for (u32 g = (at - kDeltaVertexF) / kDeltaUnitBytes; g <= (last - kDeltaVertexF) / kDeltaUnitBytes; ++g)
          (g < 64 ? vs : ps) |= uint64_t(1) << (63 - g % 64);
      } else {
        for (u32 c = ChainChunkOf(at); c <= ChainChunkOf(last); ++c)
          chunks[c / 64] |= uint64_t(1) << (c % 64);
      }
    }
    const u32 be = __builtin_bswap32(d.index_buffer);
    std::memcpy(g_delta_device + d3d::kDeviceOffsetIndexBuffer, &be, 4);
    if (std::exchange(first, false)) {  // on top of the capture's own changes
      g_chain_hint.changed[0] |= chunks[0];
      g_chain_hint.changed[1] |= chunks[1];
      g_chain_hint.consts_changed |= (vs | ps) != 0;
    } else {
      g_chain_hint.seq = ++g_chain_seq;
      g_chain_hint.changed[0] = chunks[0];
      g_chain_hint.changed[1] = chunks[1];
      g_chain_hint.consts_changed = (vs | ps) != 0;
    }
    g_chain_vs_dirty |= vs;
    g_chain_ps_dirty |= ps;
    all_vs |= vs;
    all_ps |= ps;
    all_chunks[0] |= chunks[0];
    all_chunks[1] |= chunks[1];
    call.primitive = d.primitive;
    call.start_index = d.start_index;
    call.count = d.count;
    DrawStateLocked(g_delta_device, call, &chain);
  }
  std::memcpy(g_delta_device, old, sizeof(old));
  g_chain_vs_dirty |= all_vs;
  g_chain_ps_dirty |= all_ps;
  g_batch_tail = true;
  g_batch_tail_chunks[0] = all_chunks[0];
  g_batch_tail_chunks[1] = all_chunks[1];
  GiveLinkDraws(std::exchange(capture.links, nullptr));
}

// ME3 (2026-12-22, diagnostic, me3_draw_census.cpp).
[[gnu::cold, gnu::noinline]] void NoteDrawCensus(const DrawCapture &capture) {
  // The chunks of the vertex fetch constants (+0x700 .. +0x77F) and of the index buffer and streams (+0x31C0 .. +0x327F).
  static constexpr DeltaChunkMask mesh = [] {
    DeltaChunkMask m{};
    for (u32 i = 0; i < kDeltaChunks; ++i)
      if (const u32 at = DeltaChunkOffset(i); (at >= 0x700 && at < 0x780) || (at >= 0x31C0 && at < 0x3280))
        m.w[i / 64] |= uint64_t(1) << (i % 64);
    return m;
  }();
  DeltaHeader h{};
  const bool delta = capture.snapshot == SnapshotKind::Delta;
  if (delta)
    std::memcpy(&h, capture.state.data(), sizeof(h));
  const uint64_t words[4] = {h.chunks[0], h.chunks[1], h.vs, h.ps};
  u32 bytes = 64 * u32(std::popcount(h.vs) + std::popcount(h.ps));
  for (u32 word = 0; word < 2; ++word)
    for (uint64_t b = h.chunks[word]; b; b &= b - 1)
      bytes += DeltaChunkSize(word * 64 + u32(std::countr_zero(b)));
  Me3DrawCensus(delta ? words : nullptr, mesh.w, bytes, u32(capture.followers.draws.size()),
                capture.boxes ? u32(capture.boxes->draws.size()) : 0);
}

void QueueCapture(DrawCapture *capture) {
  static const bool census = Me3DrawCensusOn();
  if (census) [[unlikely]]
    NoteDrawCensus(*capture);
  // sa2-nx (2026-10-20, sa2_renut_prefetch_next): the capture and its device bytes, written on the game thread's core,
  // are fetched into the render thread's cache while it does the item before this one.
  render_thread::QueuePrefetched(capture, capture->state.data(), [capture] {
    if (capture->links) [[unlikely]]
      WaitOpenLinks(*capture->links);
    DrawCall call = capture->call;
    if (!capture->vertices.empty())
      call.up_vertices = capture->vertices.data();
    if (!capture->indices.empty())
      call.up_indices = capture->indices.data();
    const u8 *device = DeviceForDraw(*capture);
    // ME2 (2026-10-28, me2_occlusion_umbra_defer, draw.h g_defer_draws): held back with a private copy of its device;
    // the chain's next draw sees a gap in its sequence numbers and reuses nothing.
    if (g_defer_draws && g_defer_draws()) {
      g_chain_hint = {};
      // The previous held-back draw's copy when every byte that may have changed since is the same.
      bool same = g_defer_last && !g_defer_acc.all;
      for (u32 word = 0; same && word < 2; ++word)
        for (uint64_t bits = g_defer_acc.chunks[word]; same && bits; bits &= bits - 1) {
          const u32 i = word * 64 + u32(std::countr_zero(bits));
          same = std::memcmp(device + DeltaChunkOffset(i), g_defer_last->data() + DeltaChunkOffset(i),
                             DeltaChunkSize(i)) == 0;
        }
      for (const auto [dirty, base] : {std::pair{g_defer_acc.vs, kDeltaVertexF}, std::pair{g_defer_acc.ps, kDeltaPixelF}})
        if (same)
          ForEachGroupRun(dirty, [&](u32 first, u32 count) {
            same = same && std::memcmp(device + base + first * kDeltaUnitBytes,
                                       g_defer_last->data() + base + first * kDeltaUnitBytes,
                                       count * kDeltaUnitBytes) == 0;
          });
      if (!same)
        g_defer_last = std::make_shared<std::vector<u8>>(device, device + d3d::kDeviceSnapshotSize);
      g_defer_acc = DeferAcc{false};
      auto copy = g_defer_last;
      u32 depth_va;
      std::memcpy(&depth_va, device + d3d::kDeviceOffsetDepthStencil, sizeof(depth_va));
      g_defer_push(
          [copy, call, capture](bool draw, u32 retarget) {
            // The copies are changed below (retarget) or released: later held-back draws take a new one.
            g_defer_last.reset();
            g_defer_acc.all = true;
            if (draw) {
              if (retarget) {
                // Another depth target (the base pass's) and no colour target: Umbra's boxes write no colour.
                const u32 be = __builtin_bswap32(retarget);
                std::memcpy(copy->data() + d3d::kDeviceOffsetDepthStencil, &be, sizeof(be));
                for (u32 i = 0; i < d3d::kMaxRenderTargets; ++i)
                  std::memset(copy->data() + d3d::kDeviceOffsetRenderTargets + i * 4, 0, 4);
              }
              // Consecutive replays of one copy as a chain of their own (memos reused, nothing changed between them).
              static const u8 *last_replayed = nullptr;
              const bool same_copy = copy->data() == last_replayed && g_defer_replayed;
              g_chain_hint.seq = ++g_chain_seq;
              g_chain_hint.changed[0] = g_chain_hint.changed[1] = same_copy ? 0 : ~uint64_t(0);
              g_chain_hint.consts_changed = !same_copy;
              last_replayed = copy->data();
              g_defer_replayed = true;
              DrawStateLocked(copy->data(), call);
              g_chain_hint = {};
            }
            g_capture_pool.Give(capture, true);
          },
          __builtin_bswap32(depth_va));
      return;
    }
    if (capture->snapshot != SnapshotKind::Whole && ChainConstantsOn()) {
      // sa2-nx (sa2_renut_snapshot_deltas_constants): every constant is the rebuilt device's (no running device).
      const ReplayConstants chain{nullptr, ~uint64_t(0), ~uint64_t(0), &g_chain_vs_dirty, &g_chain_ps_dirty,
                                  g_chain_id};
      if (capture->boxes) [[unlikely]]
        DrawBoxesLocked(*capture, device, call, chain);
      else if (capture->links) [[unlikely]]
        DrawLinksLocked(*capture, call, chain);
      else
        DrawStateLocked(device, call, &chain);
      if (!capture->followers.draws.empty())
        DrawFollowersLocked(*capture, call, chain);
    } else {
      DrawStateLocked(device, call);
    }
    g_chain_hint = {};  // sa2-nx: only for the draw itself
    g_capture_pool.Give(capture, true);
  });
}

DrawCapture *Capture(u32 device_va, const DrawCall &call) {
  auto *device = GuestPtr<d3d::Device>(device_va);
  if (!device)
    return nullptr;
  ClearPending(device);
  DrawCapture *capture = g_capture_pool.Take();
  // assign() keeps a pooled capture's storage (Snapshot() made a new vector each time).
  const auto *bytes = reinterpret_cast<const u8 *>(device);
  capture->state.assign(bytes, bytes + d3d::kDeviceSnapshotSize);
  capture->snapshot = SnapshotKind::Whole;  // sa2-nx
  capture->verify.clear();
  capture->call = call;
  capture->call.up_vertices = nullptr;
  capture->call.up_indices = nullptr;
  return capture;
}

// me2-nx-deko (2026-10-31, me2_diag_delta_tags): under g_delta.mutex (CaptureDelta's callers hold it).
struct DeltaTagStats {
  uint32_t changed[128] = {};    // deltas that took chunk i
  uint32_t untagged[128] = {};   // ... with m_Pending[2..4] all zero
  uint32_t cooc[192][128] = {};  // ... with tag bit b (word b / 64 + 2, bit b % 64 from the least significant)
  uint32_t tag_set[192] = {};    // deltas with tag bit b
  uint64_t deltas = 0, tagged = 0;
  std::chrono::steady_clock::time_point since{};
};
DeltaTagStats *g_tag_stats = nullptr;

bool DeltaTagsOn() {
  static const bool on = REXCVAR_GET(me2_diag_delta_tags);
  return on;
}

void NoteDeltaTags(const uint64_t (&tags)[3], const uint64_t (&chunks)[2]) {
  if (!g_tag_stats) g_tag_stats = new DeltaTagStats();
  DeltaTagStats &t = *g_tag_stats;
  const auto now = std::chrono::steady_clock::now();
  if (t.since == std::chrono::steady_clock::time_point{}) t.since = now;
  ++t.deltas;
  const bool any = (tags[0] | tags[1] | tags[2]) != 0;
  t.tagged += any;
  for (u32 w = 0; w < 3; ++w)
    for (uint64_t m = tags[w]; m; m &= m - 1) ++t.tag_set[w * 64 + u32(std::countr_zero(m))];
  for (u32 cw = 0; cw < 2; ++cw) {
    for (uint64_t cm = chunks[cw]; cm; cm &= cm - 1) {
      const u32 i = cw * 64 + u32(std::countr_zero(cm));
      ++t.changed[i];
      if (!any) ++t.untagged[i];
      for (u32 w = 0; w < 3; ++w)
        for (uint64_t m = tags[w]; m; m &= m - 1) ++t.cooc[w * 64 + u32(std::countr_zero(m))][i];
    }
  }
  if (now - t.since < std::chrono::seconds(60)) return;
  RGPU_INFO("[delta-tags] {} deltas, {} with a tag of m_Pending[2..4] set; per changed chunk (device offset): "
                "changes, changes with no tag, the tags most often set with it (bit: count of the changes / count of "
                "all deltas with the bit)", t.deltas, t.tagged);
  for (u32 i = 0; i < 128; ++i) {
    if (!t.changed[i]) continue;
    u32 best[4] = {UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX};
    for (u32 b = 0; b < 192; ++b) {
      if (!t.cooc[b][i]) continue;
      for (u32 k = 0; k < 4; ++k) {
        if (best[k] == UINT32_MAX || t.cooc[b][i] > t.cooc[best[k]][i]) {
          for (u32 m = 3; m > k; --m) best[m] = best[m - 1];
          best[k] = b;
          break;
        }
      }
    }
    std::string list;
    for (u32 k = 0; k < 4 && best[k] != UINT32_MAX; ++k)
      list += fmt::format(" P{}:{}={}/{}", best[k] / 64 + 2, best[k] % 64, t.cooc[best[k]][i], t.tag_set[best[k]]);
    RGPU_INFO("[delta-tags] chunk {} (+{}): {} changes, {} untagged;{}", i, DeltaChunkOffset(i), t.changed[i],
                  t.untagged[i], list);
  }
  *g_tag_stats = DeltaTagStats{};
  g_tag_stats->since = now;
}

// sa2-nx (2026-10-20, sa2_renut_snapshot_deltas): a draw of the chain. Requires g_delta.mutex, held until the capture
// is queued.
static_assert(kDeltaPixelF == kDeltaVertexF + layout_guard::kStageBytes);
[[gnu::cold, gnu::noinline]] void LayoutGuardReport(layout_guard::Result r) {
  const layout_guard::Guard &g = g_layout_guard;
  switch (r) {
    case layout_guard::Result::kTripped:
      RGPU_ERROR("[renut] delta layout guard: float constant groups changed with no dirty mark (vertex {:016X}, pixel "
                 "{:016X}; bit 63 - group) at look {}: ME3's float constants are not where d3d.h's Device puts them "
                 "(device +0x{:X}), or a path lost a mark. Fix d3d.h's layout; meanwhile "
                 "sa2_renut_snapshot_deltas_constants = false (me3_renut_delta_layout_guard)",
                 g.unmarked_vs, g.unmarked_ps, g.looks, kDeltaVertexF);
      break;
    case layout_guard::Result::kNeverChanges:
      RGPU_WARN("[renut] delta layout guard: {} marked float constant groups over {} looks, and none changed at device "
                "+0x{:X} (d3d.h's VertexShaderF): check ME3's device layout (me3_renut_delta_layout_guard)",
                g.marked, g.looks, kDeltaVertexF);
      break;
    case layout_guard::Result::kRetired:
      RGPU_INFO("[renut] delta layout guard: {} clean looks ({} marked groups, {} changed, every change marked): "
                "retired for this run (me3_renut_delta_layout_guard_looks)",
                g.looks, g.marked, g.changed);
      break;
    case layout_guard::Result::kNone:
      break;
  }
}

#ifdef ME3_DELTA_WATCH
// Change modes only at a whole-device snapshot. A half that starts tracking
// cannot inherit an incomplete dirty mask from a half with writers disabled.
void BindDeltaWatch(u32 device_va, bool changed_device) {
  const bool active = WatchChunksOn() &&
      (!SelectiveOn() || (banjo::renut_gpu::Me3DeltaSelectiveAbOn() &&
                          !g_select_failed.load(std::memory_order_relaxed)));
  if (changed_device || active != g_select_active) {
    g_select_active = active;
    g_select_run = 0;
    g_select_guest = false;
    me3_watch::Bind(active ? device_va : 0, active ? d3d::kDeviceSnapshotSize : 0);
    // Discard any final marks from the previous binding, including when off.
    for (unsigned w = 0; w < 4; ++w) me3_watch::Take(w);
  }
}

// Audit before emitting anything. A single missed change sends this same
// draw through the original ordered comparison and disables filtering until exit.
bool PlanSelective(const u8 *bytes, const u8 *shadow, const DeltaChunkMask &seen,
                   const DeltaChunkMask &guest, bool exhaustive) {
  if (g_select_failed.load(std::memory_order_relaxed)) return false;
  ++g_select_run;
  g_select_guest |= ((guest.w[0] & kDeltaReadMask.w[0]) | (guest.w[1] & kDeltaReadMask.w[1])) != 0;
  if (exhaustive || !g_select_guest || g_select_run <= 256 || (g_select_run & 63) == 0) {
    ++g_select_stats.audits;
    for (unsigned w = 0; w < 2; ++w) {
      for (uint64_t bits = kDeltaReadMask.w[w] & ~seen.w[w]; bits; bits &= bits - 1) {
        const u32 i = w * 64 + u32(std::countr_zero(bits));
        const u32 at = DeltaChunkOffset(i), size = DeltaChunkSize(i);
        if (std::memcmp(bytes + at, shadow + at, size) != 0) {
          ++g_watch_unmarked;
          g_select_failed.store(true, std::memory_order_relaxed);
          RGPU_WARN("[me3-select] fallback: unmarked delta {} at device +{:X}, full compare from this draw", i, at);
          return false;
        }
      }
    }
  }
  return g_select_guest;
}
#endif

DrawCapture *CaptureDelta(u32 device_va, const DrawCall &call) {
  auto *device = GuestPtr<d3d::Device>(device_va);
  if (!device)
    return nullptr;
  DeltaChain &c = g_delta;
  // ME3 port 391: the layout guard, before any path below consumes the marks (a look every Nth capture).
  static const bool layout_guard_init = [] {
    const int32_t period = REXCVAR_GET(me3_renut_delta_layout_guard);
    const int32_t looks = REXCVAR_GET(me3_renut_delta_layout_guard_looks);
    g_layout_guard.period = period <= 0 ? 0u : uint32_t(std::min<int32_t>(period, 65536));
    g_layout_guard.retire_after = looks <= 0 ? 0u : uint32_t(looks);
    return true;
  }();
  (void)layout_guard_init;
  if (g_layout_guard.period != 0) {
    const layout_guard::Result r =
        g_layout_guard.Note(device, reinterpret_cast<const u8 *>(device) + kDeltaVertexF,
                            c.vs | uint64_t(device->m_Pending[0]), c.ps | uint64_t(device->m_Pending[1]));
    if (r != layout_guard::Result::kNone) [[unlikely]]
      LayoutGuardReport(r);
  }
  DrawCapture *capture = g_capture_pool.Take(true);
  capture->call = call;
  capture->call.up_vertices = nullptr;
  capture->call.up_indices = nullptr;
  const auto *bytes = reinterpret_cast<const u8 *>(device);
  // me2_renut_watch_raw: raw deltas leave the shadow behind; a compare after them starts the chain again.
  const bool raw = WatchRawOn();
  if (!raw && c.raw_since_rebase)
    c.device = nullptr;
  if (c.device != device) {
    // The chain's first draw (or a frame's): the whole device, which the render thread takes as its own.
    for (auto &mask : device->m_Pending)
      mask = 0;
    capture->state.assign(bytes, bytes + d3d::kDeviceSnapshotSize);
    std::memcpy(c.shadow, bytes, d3d::kDeviceSnapshotSize);
    c.device = device;
    // me2-nx-deko (2026-11-04): the watched range follows the chain's device; the shadow is whole again, so the marks
    // start over.
    const bool changed_device = g_me2_watch.lo != device_va || g_me2_watch.span != d3d::kDeviceSnapshotSize;
#ifdef ME3_DELTA_WATCH
    BindDeltaWatch(device_va, changed_device);
#endif
    if (changed_device) {
      g_me2_watch.lo = device_va;
      g_me2_watch.span = d3d::kDeviceSnapshotSize;
      rex::memory::SetWatchedRange(reinterpret_cast<rex::memory::WatchedRange *>(&g_me2_watch));
      Me2CensusDeviceStart();
    }
    TakeWatchMarks();
    c.vs = c.ps = 0;
    c.raw_since_rebase = false;
    capture->snapshot = SnapshotKind::Rebase;
    ++c.rebases;
    c.bytes += d3d::kDeviceSnapshotSize;
  } else {
    const uint64_t vs = c.vs | uint64_t(device->m_Pending[0]);
    const uint64_t ps = c.ps | uint64_t(device->m_Pending[1]);
    const uint64_t tags[3] = {uint64_t(device->m_Pending[2]), uint64_t(device->m_Pending[3]),
                              uint64_t(device->m_Pending[4])};  // me2_diag_delta_tags
    c.vs = c.ps = 0;
    for (auto &mask : device->m_Pending)
      mask = 0;
    std::vector<u8> &out = capture->state;
    if (out.size() < kDeltaMaxBytes)
      out.resize(kDeltaMaxBytes);  // once per pooled capture: written below, never cleared
    u8 *const begin = out.data();
    // me2-nx-deko (2026-11-03): a pooled capture's buffer was last read on the render thread's core; a delta writes
    // ~500 bytes of it (console logs: 2 chunks and 5 constant groups a draw). Asked for now, they arrive while the 39
    // chunks are compared below instead of stalling the writes after it.
    for (u32 line = 0; line < 512; line += 64)
      __builtin_prefetch(begin + line, 1);
    u8 *to = begin + sizeof(DeltaHeader);
    DeltaHeader h{};
    u32 chunks = 0;
    const DeltaChunkList &list = DeltasNarrowOn() ? kDeltaReadChunks : kDeltaAllChunks;
    const bool neon = NeonCompareOn();  // sa2-nx (sa2_renut_neon_compare)
    const bool short_inline = DeltaCopiesOn();  // ME3 (2026-12-13, ultimate port 316): deadpool_delta_copies
#ifdef ME3_DELTA_WATCH
    const bool verifying = g_select_active && !SelectiveOn();
    bool selective = false;
    DeltaChunkMask seen{};
    if (g_select_active) {
      DeltaChunkMask guest{};
      seen = TakeWatchMarks(&guest);
      const auto &read = DeltasNarrowOn() ? kDeltaReadMask : kDeltaAllMask;
      ++g_watch_deltas;
      for (unsigned w = 0; w < 2; ++w) {
        if (verifying) g_watch_marked += std::popcount(seen.w[w] & read.w[w]);
        g_watch_guest += std::popcount(guest.w[w] & read.w[w]);
      }
      if (!verifying)
        selective = PlanSelective(bytes, c.shadow, seen, guest, WatchVerifyOn());
    } else if (SelectiveOn()) {
      ++g_select_stats.control;
    }
#endif
    // Chunk i differs: into the shadow and the delta (in increasing i, the order DeviceForDraw reads them back).
    const auto take = [&](u32 i) {
      const u32 at = DeltaChunkOffset(i), size = DeltaChunkSize(i);
#ifdef ME3_DELTA_WATCH
      if (verifying && !(seen.w[i / 64] & (uint64_t(1) << (i % 64)))) {
        ++g_watch_unmarked;
        static bool logged[kDeltaChunks]{};
        if (!logged[i]) {
          logged[i] = true;
          u32 first = 0;
          while (first < size && bytes[at + first] == c.shadow[at + first]) ++first;
          RGPU_WARN("[me3-watch] unmarked delta {} device +{:X} first difference +{:X}", i, at, at + first);
        }
      }
#endif
      if (size == kDeltaUnitBytes) {
        // me2-nx-deko (2026-10-27): fixed-size copies stay inline (the variable size called the library memcpy twice
        // a chunk: memmove 4 % of the UE3 render thread in the 22:5x stacks).
        std::memcpy(c.shadow + at, bytes + at, kDeltaUnitBytes);
        std::memcpy(to, bytes + at, kDeltaUnitBytes);
      } else if (short_inline) {
        // ME3 (2026-12-13, ultimate port 316, deadpool_delta_copies): the short last chunk as inline fixed-size copies.
        ShortChunkCopy(c.shadow + at, bytes + at, size);
        ShortChunkCopy(to, bytes + at, size);
      } else {
        std::memcpy(c.shadow + at, bytes + at, size);
        std::memcpy(to, bytes + at, size);
      }
      to += size;
      h.chunks[i / 64] |= uint64_t(1) << (i % 64);
      ++chunks;
    };
    u32 k = 0;
#ifdef ME3_DELTA_WATCH
    if (selective) {
      ++g_select_stats.fast;
      // Same increasing chunk order as the full loop and DeviceForDraw.
      for (unsigned w = 0; w < 2; ++w) {
        const uint64_t look = seen.w[w] & kDeltaReadMask.w[w];
        g_select_stats.filtered += std::popcount(kDeltaReadMask.w[w] & ~look);
        for (uint64_t bits = look; bits; bits &= bits - 1) {
          const u32 i = w * 64 + u32(std::countr_zero(bits));
          const u32 at = DeltaChunkOffset(i), size = DeltaChunkSize(i);
          if (size == kDeltaUnitBytes ? sa2::renut::Line64Differs(bytes + at, c.shadow + at, neon)
                                     : std::memcmp(bytes + at, c.shadow + at, size) != 0)
            take(i);
        }
      }
      k = list.count;
    }
#else
    if (WatchChunksOn()) {
      // me2-nx-deko (2026-11-04): only the marked chunks, compared (a mark means written, maybe with the same value).
      const DeltaChunkMask &read = DeltasNarrowOn() ? kDeltaReadMask : kDeltaAllMask;
      const DeltaChunkMask marked = TakeWatchMarks();
      DeltaChunkMask look{{marked.w[0] & read.w[0], marked.w[1] & read.w[1]}};
      ++g_watch_deltas;
      g_watch_marked += uint64_t(std::popcount(look.w[0]) + std::popcount(look.w[1]));
      if (WatchVerifyOn()) {
        // Every read chunk: the unmarked ones that changed are counted, reported and taken (the picture stays right).
        for (u32 word = 0; word < 2; ++word) {
          for (uint64_t bits = read.w[word] & ~look.w[word]; bits; bits &= bits - 1) {
            const u32 i = word * 64 + u32(std::countr_zero(bits));
            const u32 at = DeltaChunkOffset(i), size = DeltaChunkSize(i);
            if (std::memcmp(bytes + at, c.shadow + at, size) == 0)
              continue;
            ++g_watch_unmarked;
            look.w[word] |= uint64_t(1) << (i % 64);
            static uint32_t logged = 0;
            if (logged < 64) {
              ++logged;
              u32 first = 0;
              while (first < size && bytes[at + first] == c.shadow[at + first])
                ++first;
              RGPU_WARN("[watch] unmarked: device chunk +{:X} changed at +{:X} ({:02X} -> {:02X}) with no mark",
                        at, at + first, c.shadow[at + first], bytes[at + first]);
            }
          }
        }
      }
      // Increasing i: the order DeviceForDraw reads them back.
      if (raw) {
        // Copied as they are (the shadow is left behind: compared on Renut's render thread).
        for (u32 word = 0; word < 2; ++word) {
          for (uint64_t bits = look.w[word]; bits; bits &= bits - 1) {
            const u32 i = word * 64 + u32(std::countr_zero(bits));
            const u32 at = DeltaChunkOffset(i), size = DeltaChunkSize(i);
            if (size == kDeltaUnitBytes)
              std::memcpy(to, bytes + at, kDeltaUnitBytes);
            else
              std::memcpy(to, bytes + at, size);
            to += size;
            ++chunks;
          }
        }
        h.chunks[0] = look.w[0];
        h.chunks[1] = look.w[1];
        h.raw = 1;
        c.raw_since_rebase = true;
        look.w[0] = look.w[1] = 0;
      }
      for (u32 word = 0; word < 2; ++word) {
        for (uint64_t bits = look.w[word]; bits; bits &= bits - 1) {
          const u32 i = word * 64 + u32(std::countr_zero(bits));
          const u32 at = DeltaChunkOffset(i), size = DeltaChunkSize(i);
          // ME3 (2026-12-13, ultimate port 316, deadpool_delta_copies): the short chunk inline, not a memcmp call.
          const bool differs = size == kDeltaUnitBytes ? sa2::renut::Line64Differs(bytes + at, c.shadow + at, neon)
                               : short_inline         ? ShortChunkDiffers(bytes + at, c.shadow + at, size)
                                                       : std::memcmp(bytes + at, c.shadow + at, size) != 0;
          if (differs)
            take(i);
        }
      }
      k = list.count;  // nothing left for the full compare below
    }
#endif
#if defined(__aarch64__)
    static const bool compare8 = REXCVAR_GET(me3_delta_compare8);
    if (compare8 && neon && k == 0 && &list == &kDeltaReadChunks && banjo::renut_gpu::DeltaCompare8On()) {
      static const bool announced = [] {
        RGPU_INFO("[me3-delta] compare8 active: 5 x 8 full lines + short tail");
        return true;
      }();
      (void)announced;
      static_assert(kDeltaReadChunks.whole == 40);
      static const bool multi = REXCVAR_GET(me3_delta_multiload);
      static const bool fold40 = REXCVAR_GET(me3_delta_fold40);
      const auto compare = [&]<bool MultiLoad>() {
#ifdef ME3_DELTA_WATCH
        // Preserve the per-line watch audit and selective fallback.
        const bool allow_fold = !g_select_active;
#else
        const bool allow_fold = true;
#endif
        if (fold40 && allow_fold && banjo::renut_gpu::DeltaFold40On()) {
          static const bool logged = [] {
            RGPU_INFO("[me3-delta] fold40 active");
            return true;
          }();
          (void)logged;
          // Entry requires k == 0, an empty header and the narrow list.
          chunks = sa2::renut::CopyDelta40<kDeltaReadChunks, MultiLoad>(bytes, c.shadow, to, h.chunks);
          to += chunks * kDeltaUnitBytes;
          k = kDeltaReadChunks.whole;
          return;
        }
        for (; k < kDeltaReadChunks.whole; k += 8) {
          for (u32 m = sa2::renut::Lines64DiffMask8<MultiLoad>(bytes, c.shadow, kDeltaReadChunks.offset + k);
               m; m &= m - 1)
            take(kDeltaReadChunks.index[k + u32(std::countr_zero(m))]);
        }
      };
      if (multi && banjo::renut_gpu::DeltaMultiLoadOn()) {
        static const bool logged = [] {
          RGPU_INFO("[me3-delta] multiload active on 40 lines");
          return true;
        }();
        (void)logged;
        compare.template operator()<true>();
      } else {
        compare.template operator()<false>();
      }
    }
    if (neon && k < list.whole) {
      // me2-nx-deko (2026-10-27): the whole chunks 16 at a time, one mask each (Lines64DiffMask16).
      for (; k < list.whole; k += 16) {
        for (u32 m = sa2::renut::Lines64DiffMask16(bytes, c.shadow, list.offset + k, std::min(16u, list.whole - k)); m;
             m &= m - 1)
          take(list.index[k + u32(std::countr_zero(m))]);
      }
      k = list.whole;
    }
#endif
    for (; k < list.count; ++k) {
      const u32 i = list.index[k];
      const u32 at = DeltaChunkOffset(i), size = DeltaChunkSize(i);
      // ME3 (2026-12-13, ultimate port 316, deadpool_delta_copies): the short last chunk (every delta reaches it here)
      // compared inline, not with a memcmp call.
      const bool differs = size == kDeltaUnitBytes ? sa2::renut::Line64Differs(bytes + at, c.shadow + at, neon)
                           : short_inline         ? ShortChunkDiffers(bytes + at, c.shadow + at, size)
                                                   : std::memcmp(bytes + at, c.shadow + at, size) != 0;
      if (differs)
        take(i);
    }
    for (const auto [dirty, base] : {std::pair{vs, kDeltaVertexF}, std::pair{ps, kDeltaPixelF}}) {
      ForEachGroupRun(dirty, [&](u32 first, u32 count) {
        const u32 group_bytes = count * kDeltaUnitBytes;
        CopyUnits64(to, bytes + base + first * kDeltaUnitBytes, count);
        to += group_bytes;
      });
    }
    if (DeltaTagsOn())
      NoteDeltaTags(tags, h.chunks);
    h.vs = vs;
    h.ps = ps;
    std::memcpy(begin, &h, sizeof(h));
    capture->snapshot = SnapshotKind::Delta;
    ++c.deltas;
    c.bytes += uint64_t(to - begin);
    c.chunks += chunks;
    c.groups += uint64_t(std::popcount(vs) + std::popcount(ps));
  }
  if (DeltasVerifyOn())
    capture->verify.assign(bytes, bytes + d3d::kDeviceSnapshotSize);
  else
    capture->verify.clear();
  return capture;
}

} // namespace

void SnapshotDeltasNewFrame() {
  Me2CensusDeviceTick();  // me2-nx-deko (2026-11-04): the device census' reports (diagnostic builds)
  if (!DeltasOn())
    return;
  std::lock_guard lock(g_delta.mutex);
  g_delta.device = nullptr;  // the frame's first draw rebases: whatever went wrong lasts a frame at most
}

void ForgetSnapshotDeltas() {
  if (!DeltasOn())
    return;
  std::lock_guard lock(g_delta.mutex);
  g_delta.device = nullptr;
}

std::string SnapshotDeltaReport() {
  if (!DeltasOn())
    return {};
  uint64_t deltas, rebases, bytes, chunks, groups, whole;
  {
    std::lock_guard lock(g_delta.mutex);
    whole = g_delta.whole;
    g_delta.whole = 0;
    deltas = g_delta.deltas;
    rebases = g_delta.rebases;
    bytes = g_delta.bytes;
    chunks = g_delta.chunks;
    groups = g_delta.groups;
    g_delta.deltas = g_delta.rebases = g_delta.bytes = g_delta.chunks = g_delta.groups = 0;
  }
  const uint64_t draws = deltas + rebases;
  if (!draws)
    return {};
  const double per_delta = double(std::max<uint64_t>(deltas, 1));
  std::string line = fmt::format(
      "device snapshots (sa2_renut_snapshot_deltas): {} draws, {:.0f} bytes kept a draw on average (the whole device "
      "is {}); {:.1f} chunks and {:.1f} constant groups a delta; {} whole copies (the frames' first draws); {} "
      "Begin*Vertices draws as whole copies",
      draws, double(bytes) / double(draws), d3d::kDeviceSnapshotSize, double(chunks) / per_delta,
      double(groups) / per_delta, rebases, whole);
  if (WatchChunksOn()) {
    uint64_t wd, wm, wu;
#ifdef ME3_DELTA_WATCH
    uint64_t wg;
    SelectStats stats;
#endif
    {
      std::lock_guard lock(g_delta.mutex);
      wd = g_watch_deltas;
      wm = g_watch_marked;
      wu = g_watch_unmarked;
#ifdef ME3_DELTA_WATCH
      wg = g_watch_guest;
      g_watch_guest = 0;
      stats = g_select_stats;
      g_select_stats = {};
#endif
      g_watch_deltas = g_watch_marked = g_watch_unmarked = 0;
    }
#if defined(ME3_DELTA_WATCH)
    if (SelectiveOn()) {
      line += fmt::format("; [me3-select] {} selective, {} control, {} audits, {} filtered chunks, {} guest marks, "
                          "{} misses, fallback {}", stats.fast, stats.control, stats.audits, stats.filtered, wg, wu,
                          int(g_select_failed.load(std::memory_order_relaxed)));
    } else {
      line += fmt::format("; [me3-watch] {} deltas, {} marks ({} guest), {} chunks/delta checked", wd, wm, wg,
                          DeltasNarrowOn() ? kDeltaReadChunks.count : kDeltaAllChunks.count);
    }
#else
    line += fmt::format("; watch: {:.1f} marked chunks a delta", double(wm) / double(std::max<uint64_t>(wd, 1)));
#endif
    if (WatchVerifyOn())
      line += fmt::format(", {} changed unmarked", wu);
    // me2_renut_watch_raw: chunks copied without a compare, and how many of them Renut's thread found changed.
    const uint64_t rt = g_delta_raw_taken.exchange(0, std::memory_order_relaxed);
    const uint64_t rc = g_delta_raw_changed.exchange(0, std::memory_order_relaxed);
    if (rt)
      line += fmt::format("; raw (me2_renut_watch_raw): {:.1f} chunks a delta uncompared, {:.1f} of them changed",
                          double(rt) / double(std::max<uint64_t>(wd, 1)), double(rc) / double(std::max<uint64_t>(wd, 1)));
  }
  if (DeltasVerifyOn()) {
    line += fmt::format("; verify: {} draws checked, {} differ", g_delta_verified.exchange(0, std::memory_order_relaxed),
                        g_delta_differ.exchange(0, std::memory_order_relaxed));
  }
  return line;
}

// me2-nx-deko (me2_renut_delta_prefetch): the lines CaptureDelta compares, requested ahead (only the addresses are
// read: the shadow without the chain's lock is fine for a prefetch).
static void PrefetchDelta(u32 device_va) {
  static const bool on = DeltasOn() && REXCVAR_GET(me2_renut_delta_prefetch);
  if (!on)
    return;
  const auto *bytes = reinterpret_cast<const u8 *>(GuestPtr<d3d::Device>(device_va));
  if (!bytes)
    return;
  const DeltaChunkList &list = DeltasNarrowOn() ? kDeltaReadChunks : kDeltaAllChunks;
  if (DeltaCopiesOn()) {
    // ME3 (2026-12-13, ultimate port 316, deadpool_delta_copies; deadpool-nx's PrefetchDeltaLines): nothing when the
    // chain's device is another (CaptureDelta rebases: no compare); one line in four of the guest device's compared
    // chunks (the hardware's stream prefetch takes the lines between); none of the shadow, which stays in this core's
    // cache from its last compare. ME2's console A/B of the full form (23:1x, 2026-10-27): no gain, the loop itself +2 %
    // of UE3's render thread, which this form cuts to a quarter of the device's lines. The chain's device is read
    // without the lock (a relaxed load of the pointer; only a hint depends on it).
    if (__atomic_load_n(&g_delta.device, __ATOMIC_RELAXED) != reinterpret_cast<const d3d::Device *>(bytes))
      return;
    for (u32 k = 0; k < list.count; k += 4)
      __builtin_prefetch(bytes + list.offset[k]);
    return;
  }
  for (u32 k = 0; k < list.count; ++k) {
    __builtin_prefetch(bytes + list.offset[k]);
    __builtin_prefetch(g_delta.shadow + list.offset[k]);
  }
}

static thread_local DrawBatchHook *t_draw_batch = nullptr;
void SetDrawBatchHook(DrawBatchHook *hook) { t_draw_batch = hook; }
bool DrawBatchesPossible() { return ChainConstantsOn() && !g_defer_draws; }

LinkDraws *TakeLinkDraws() {
  std::lock_guard lock(g_link_draws_mutex);
  if (g_link_draws_free.empty())
    return new LinkDraws;
  LinkDraws *links = g_link_draws_free.back();
  g_link_draws_free.pop_back();
  return links;
}

void KeepChainConstants(u32 device_va, uint64_t vs, uint64_t ps) {
  if (!(vs | ps))
    return;
  std::lock_guard<std::mutex> chain(g_delta.mutex);
  if (g_delta.device && g_delta.device == GuestPtr<d3d::Device>(device_va)) {  // else: a whole copy comes
    g_delta.vs |= vs;
    g_delta.ps |= ps;
  }
}

bool QueueLinkDraws(u32 device_va, LinkDraws *links) {
  FlushDeferredVertices(device_va);
  RunReadyCallbacks();
  if (!links->draws.empty() && DrawBatchesPossible()) {
    DrawCall call;
    call.primitive = links->draws[0].primitive;
    call.indexed = true;
    call.start_index = links->draws[0].start_index;
    call.count = links->draws[0].count;
    std::unique_lock<std::mutex> chain(g_delta.mutex);
    if (DrawCapture *capture = CaptureDelta(device_va, call)) {
      capture->links = links;
      QueueCapture(capture);
      return true;
    }
  }
  GiveLinkDraws(links);
  return false;
}

bool QueueOpenLinkDraws(u32 device_va, LinkDraws *links, const LinkDraw &first) {
  FlushDeferredVertices(device_va);
  RunReadyCallbacks();
  if (!DrawBatchesPossible())
    return false;
  DrawCall call;
  call.primitive = first.primitive;
  call.indexed = true;
  call.start_index = first.start_index;
  call.count = first.count;
  std::unique_lock<std::mutex> chain(g_delta.mutex);
  DrawCapture *capture = CaptureDelta(device_va, call);
  if (!capture)
    return false;
  capture->links = links;
  g_open_links_items.fetch_add(1, std::memory_order_relaxed);
  QueueCapture(capture);
  return true;
}
void CloseLinkDraws(LinkDraws *links) {
  // Under the lock: the waiter may give 'links' back as soon as it reads 0, and does not miss the notice.
  std::lock_guard lock(g_open_links_mutex);
  links->open.store(0, std::memory_order_release);
  g_open_links_closed.notify_all();
}
void GiveBackLinkDraws(LinkDraws *links) { GiveLinkDraws(links); }
OpenLinkDrawsWaits TakeOpenLinkDrawsWaits() {
  return {g_open_links_items.exchange(0, std::memory_order_relaxed), g_open_links_waited.exchange(0, std::memory_order_relaxed),
          g_open_links_ns.exchange(0, std::memory_order_relaxed)};
}

BoxDraws *TakeBoxDraws() {
  std::lock_guard lock(g_box_draws_mutex);
  if (g_box_draws_free.empty())
    return new BoxDraws();
  BoxDraws *boxes = g_box_draws_free.back();
  g_box_draws_free.pop_back();
  return boxes;
}

bool QueueBoxDraws(u32 device_va, u32 primitive, u32 stride, BoxDraws *boxes) {
  FlushDeferredVertices(device_va);
  RunReadyCallbacks();
  if (!boxes->draws.empty() && DrawBatchesPossible()) {
    DrawCall call;
    call.primitive = primitive;
    call.indexed = true;
    call.up_stride = stride;
    call.up_indices_32 = true;
    std::unique_lock<std::mutex> chain(g_delta.mutex);
    if (DrawCapture *capture = CaptureDelta(device_va, call)) {
      capture->boxes = boxes;
      QueueCapture(capture);
      return true;
    }
  }
  GiveBoxDraws(boxes);
  return false;
}

void QueueDraw(u32 device_va, const DrawCall &call, u32 up_vertex_bytes, u32 up_index_bytes) {
  PrefetchDelta(device_va);
  FlushDeferredVertices(device_va);
  RunReadyCallbacks();
  // sa2-nx (2026-10-20, sa2_renut_snapshot_deltas): made and queued under the chain's lock.
  std::unique_lock<std::mutex> chain;
  if (DeltasOn())
    chain = std::unique_lock<std::mutex>(g_delta.mutex);
  DrawCapture *capture = DeltasOn() ? CaptureDelta(device_va, call) : Capture(device_va, call);
  if (!capture)
    return;
  // ME3 (2026-12-13, port 385; ssasr-nx, the ultimate base's GrowWithRoom): a buffer that must grow grows to the size
  // rounded up to 1 KB: assign() alone sizes a pooled capture's storage exactly, so the next UP draw a little bigger
  // on it grew it again (a malloc and a free under the one malloc lock). Only capacity: the bytes are the same.
  // (QueueDeferredDraw has its own power-of-two growth.)
  const auto grow_with_room = [](std::vector<u8> &v, size_t need) {
    if (need > v.capacity()) [[unlikely]]
      v.reserve((need + 1023) / 1024 * 1024);
  };
  if (call.up_vertices) {
    grow_with_room(capture->vertices, up_vertex_bytes);
    capture->vertices.assign(call.up_vertices, call.up_vertices + up_vertex_bytes);
  }
  if (call.up_indices) {
    grow_with_room(capture->indices, up_index_bytes);
    capture->indices.assign(call.up_indices, call.up_indices + up_index_bytes);
  }
  if (t_draw_batch && capture->snapshot != SnapshotKind::Whole) [[unlikely]]
    t_draw_batch->on_draw(t_draw_batch->self,
                          {call.primitive, call.start_index, call.count,
                           call.indexed && !call.up_vertices && !call.up_indices && !call.tessellation},
                          capture->followers);
  QueueCapture(capture);
}

void QueueDeferredDraw(u32 device_va, const DrawCall &call, const u8 *scratch, u32 bytes, const u8 *index_scratch,
                       u32 index_bytes) {
  FlushDeferredVertices(device_va);
  RunReadyCallbacks();
  // sa2-nx (2026-10-20, sa2_renut_deferred_chain, from futari-nx via peggle2-nx): a Begin*Vertices draw of the chain
  // too. Made under the chain's lock and queued by FlushDeferredVertices under it as well, before any other draw of the
  // device is made (every hook flushes its device's deferred draw first), so the render thread still applies the chain
  // in order. A draw that will not be queued (no scratch) stays a whole capture outside the chain, as before.
  if (DeltasOn() && DeferredChainOn() && scratch) {
    std::unique_lock<std::mutex> chain(g_delta.mutex);
    {
      std::lock_guard lock(g_deferred_mutex);
      auto it = g_deferred.find(device_va);
      if (it != g_deferred.end()) {
        // One not flushed (FlushDeferredVertices above queues it, so none is expected): dropped as the original
        // replaced it; its delta never reaches the render thread, so the chain rebases.
        g_capture_pool.Give(it->second.capture);
        g_deferred.erase(it);
        g_deferred_count.store(g_deferred.size(), std::memory_order_release);
        g_delta.device = nullptr;
      }
    }
    DrawCapture *delta = CaptureDelta(device_va, call);
    if (!delta)
      return;
    std::lock_guard lock(g_deferred_mutex);
    g_deferred[device_va] = {delta, scratch, bytes, index_scratch, index_bytes};
    g_deferred_count.store(g_deferred.size(), std::memory_order_release);
    return;
  }
  DrawCapture *capture = nullptr;
  {
    // sa2-nx (sa2_renut_snapshot_deltas): a whole capture (queued later than made: outside the chain), whose dirty
    // constant groups ClearPending hands to the chain's next delta.
    std::unique_lock<std::mutex> chain;
    if (DeltasOn())
      chain = std::unique_lock<std::mutex>(g_delta.mutex);
    capture = Capture(device_va, call);
    if (DeltasOn())
      ++g_delta.whole;
  }
  if (!capture)
    return;
  if (!scratch) {
    g_capture_pool.Give(capture);
    return;
  }
  std::lock_guard lock(g_deferred_mutex);
  DeferredDraw &slot = g_deferred[device_va];
  g_capture_pool.Give(slot.capture);  // one not flushed (the original replaced it the same way)
  slot = {capture, scratch, bytes, index_scratch, index_bytes};
  g_deferred_count.store(g_deferred.size(), std::memory_order_release);
}

void FlushDeferredVertices(u32 device_va) {
  FlushRecordedVertices(device_va);
  if (HookFastPathsOn() && g_deferred_count.load(std::memory_order_acquire) == 0)
    return;  // sa2-nx (2026-10-20): none waiting, no lock
  // sa2-nx (2026-10-20, sa2_renut_deferred_chain): a chain draw is queued under the chain's lock (taken before the
  // deferred map's, as QueueDeferredDraw takes them), so no draw of the chain is made or queued between.
  std::unique_lock<std::mutex> chain;
  if (DeltasOn() && DeferredChainOn())
    chain = std::unique_lock<std::mutex>(g_delta.mutex);
  DeferredDraw deferred;
  {
    std::lock_guard lock(g_deferred_mutex);
    auto it = g_deferred.find(device_va);
    if (it == g_deferred.end())
      return;
    deferred = std::move(it->second);
    g_deferred.erase(it);
    g_deferred_count.store(g_deferred.size(), std::memory_order_release);
  }
  // Dunwall (2026-11-12, perf item 2): pooled captures keep their vectors' storage, but assign() sizes it exactly, so
  // a capture reallocated whenever its next Begin*Vertices draw was a little bigger (malloc + free under newlib's one
  // lock on UE3's render thread: ~0.8 % of it in slow frames of NRO b4563e94). Grown in powers of two (at least 1 KB),
  // a capture reallocates a few times in its life.
  const auto grow = [](std::vector<u8> &v, size_t n) {
    if (v.capacity() < n)
      v.reserve(std::bit_ceil(std::max<size_t>(n, 1024)));
  };
  grow(deferred.capture->vertices, deferred.bytes);
  deferred.capture->vertices.assign(deferred.scratch, deferred.scratch + deferred.bytes);
  if (deferred.index_scratch)
    grow(deferred.capture->indices, deferred.index_bytes);
  if (deferred.index_scratch)
    deferred.capture->indices.assign(deferred.index_scratch, deferred.index_scratch + deferred.index_bytes);
  else
    deferred.capture->indices.clear();
  QueueCapture(deferred.capture);
}

void QueueClear(u32 device_va, u32 flags, const ClearRect *rect, const float color[4], float depth,
                u32 stencil) {
  FlushDeferredVertices(device_va);
  RunReadyCallbacks();
  const auto *device = GuestPtr<const u8>(device_va);
  if (!device)
    return;
  DrawCapture *args = g_capture_pool.Take();  // banjo-nx (2026-10-19): pooled, see DrawCapture
  args->state.assign(device, device + d3d::kDeviceSnapshotSize);
  args->has_rect = rect != nullptr;
  args->rect = rect ? *rect : ClearRect{};
  std::memcpy(args->color, color, sizeof(args->color));
  args->flags = flags;
  args->depth = depth;
  args->stencil = stencil;
  render_thread::Queue([args] {
    ClearStateLocked(args->state.data(), args->flags, args->has_rect ? &args->rect : nullptr, args->color,
                     args->depth, args->stencil);
    g_capture_pool.Give(args, true);
  });
}

void QueueResolve(u32 device_va, u32 flags, const ClearRect *source_rect, u32 dest_texture_va,
                  i32 dest_x, i32 dest_y, u32 dest_level, u32 dest_slice,
                  const float clear_color[4], float clear_depth, u32 clear_stencil) {
  FlushDeferredVertices(device_va);
  RunReadyCallbacks();
  const auto *device = GuestPtr<const u8>(device_va);
  if (!device)
    return;
  // The destination header as it is now: the game often builds it on the
  // stack (as for recorded resolves).
  DrawCapture *args = g_capture_pool.Take();  // banjo-nx (2026-10-19): pooled, see DrawCapture
  args->state.assign(device, device + d3d::kDeviceSnapshotSize);
  args->has_rect = source_rect != nullptr;
  args->rect = source_rect ? *source_rect : ClearRect{};
  args->has_color = clear_color != nullptr;
  if (clear_color)
    std::memcpy(args->color, clear_color, sizeof(args->color));
  const auto *header = GuestPtr<const d3d::BaseTexture>(dest_texture_va);
  args->has_dest_format = header != nullptr;
  if (header)
    args->dest_format = header->Format;
  args->flags = flags;
  args->dest_texture_va = dest_texture_va;
  args->dest_x = dest_x;
  args->dest_y = dest_y;
  args->dest_level = dest_level;
  args->dest_slice = dest_slice;
  args->depth = clear_depth;
  args->stencil = clear_stencil;
  render_thread::Queue([args] {
    ResolveStateLocked(args->state.data(), args->flags, args->has_rect ? &args->rect : nullptr,
                       args->dest_texture_va, args->has_dest_format ? &args->dest_format : nullptr,
                       args->dest_x, args->dest_y, args->dest_level, args->dest_slice,
                       args->has_color ? args->color : nullptr, args->depth, args->stencil);
    g_capture_pool.Give(args, true);
  });
}

} // namespace renut::gpu
