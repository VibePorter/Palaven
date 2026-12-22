/**
 * @file    gpu/backend/render_thread.cpp
 */
#include "renut_engine/gpu/backend/render_thread.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <utility>
#include <fmt/format.h>
#include <string>
#include <rex/frame_latency.h>
#include <rex/input/read_hook.h>  // sa2-nx (2026-10-20): late input on SA2's reads
#include <vector>

#include "renut_engine/perf/frame_stats.h"
#include "renut_engine/gpu/guest/guest_memory.h"
#include "renut_engine/gpu/log.h"
#include "renut_engine/gpu/backend/video.h"
#include "renut_engine/gpu/banjo_renut_tuning.h"

#include <rex/cvar.h>
REXCVAR_DECLARE(bool, me3_ring_short_draw);
REXCVAR_DEFINE_BOOL(me3_ring_relaxed_wake, false, "ME3/Performance",
                    "Lock-free render queue: a draw does not wait for its own publishing store before it looks whether "
                    "the render thread sleeps (a wake missed that way comes with the next push, at most 2 ms later). "
                    "Needs sa2_renut_wake_batch > 1. A/B 228")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

// sa2-nx (2026-10-20): see g_done_waiters and Run.
REXCVAR_DEFINE_BOOL(sa2_renut_done_notify_waiters, true, "SA2/Renderer",
                    "Renut's render thread signals its work done (frames, fences, drains) only when a thread waits for "
                    "it: a signal is a kernel call on the Switch even with nobody waiting, and it made one after every "
                    "batch of work. Off: after every batch, as before")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(sa2_renut_prefetch_next, true, "SA2/Renderer",
                    "Renut's render thread asks for the next draw's capture (written on the game thread's core) to be "
                    "brought into its cache while it does the draw before it")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(sa2_renut_wake_batch, 16, "SA2/Renderer",
                     "Renut's render thread, when it has caught up and sleeps, is woken by the game's draws only once "
                     "this many are queued (each wake is a kernel call on both threads; the fourth console run woke it "
                     "for almost every draw). Every other item (frames, fences, resources), every wait for it and a "
                     "2 ms timer still wake it at once. 1 or less: every draw wakes it, as before")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// ME2 (2026-11-02, after naruto-nx's batched draw queue, 99831b6 / oc_step10): see DrawBatch below.
REXCVAR_DEFINE_INT32(me2_renut_draw_batch, 32, "ME2/Renderer",
                     "Renut's render queue: the game's draws are collected per producing thread and handed to the render "
                     "thread this many at a time (one lock of the shared queue per batch instead of per draw). Any "
                     "other item, any wait for the render thread and the render thread itself (before it sleeps, every "
                     "2 ms at most) take the collected draws first, so the order the queue had is kept. 1 or less: "
                     "every draw queued on its own, as before")
    .range(1, 256)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(sa2_renut_batch_clock, true, "SA2/Renderer",
                    "Renut's render thread reads the clock once per batch of work instead of once per item (about "
                    "1,800 items a frame in City Escape); its busy time per frame is the same sum")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// sa2-nx (2026-10-28; Dunwall 2026-11-10 from naruto-nx 7509546; ME2 2026-11-12 from the Dunwall port): see RunRing / PushRing. With it the per-thread
// draw batches (me2_renut_draw_batch) are not used: a push is one compare-and-swap.
REXCVAR_DEFINE_BOOL(sa2_renut_lockfree_queue, true, "SA2/Renderer",
                    "Renut's render thread takes its work from a lock-free ring (one compare-and-swap a push) instead "
                    "of a vector under the queue's mutex. Off: the mutex, the vector and the per-thread draw batches")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// Dunwall (2026-11-11, console stacks of 2026-11-10 at a 23 fps spot: Renut's thread does a draw in ~14 us, UE3's
// thread issues one every ~24 us, so Renut's thread caught up and slept after every wake batch; the wakes, a mutex and
// a kernel call each on UE3's thread, the frame's limit, were ~2-3 % of it). Before it sleeps, the render thread polls
// the ring for this long: an item that arrives meanwhile is taken with no wake at all (a push only wakes a thread that
// has said it sleeps). The cost is its own core's time (core 1 on the Switch, which other guest threads may use).
// "[ring-spin]" every 10 s. Lock-free ring only.
REXCVAR_DEFINE_INT32(sa2_renut_ring_spin_us, 0, "SA2/Renderer",
                     "Renut's render thread, when it has caught up, polls its queue this long (microseconds) before it "
                     "sleeps, so the game's draws need not wake it; 0 = it sleeps at once")
    .range(0, 2000)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// ME3 (2026-12-13, port r1; the ultimate base's rr6_frames_ahead): the frames the game may run ahead of the render
// thread, kMaxFramesAhead (1) at most. 0: the game waits at its Swap until the render thread has done the frame, so it
// never rewrites a dynamic buffer the render thread has yet to read (ilomilo-nx needed 0 against vertex explosions from
// rewritten dynamic buffers); it costs the overlap of the game's frame with the render thread's.
REXCVAR_DEFINE_INT32(me3_renut_frames_ahead, 1, "ME3/Renderer",
                     "How many frames the game may run ahead of Renut's render thread. 1: one frame ahead, as before. "
                     "0: the game waits at its Swap until the render thread has done the frame (slower; for dynamic "
                     "buffers the game rewrites before the render thread read them)")
    .range(0, 1)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace renut::gpu {
bool (*g_ring_spin_ab_off)() = nullptr;  // the game port's A/B rotation: the spin off for a slot
}

namespace renut::gpu::render_thread {

namespace {

inline void CpuRelax() {
#if defined(__aarch64__)
  __asm__ __volatile__("yield");
#elif defined(__x86_64__) || defined(_M_X64)
  __builtin_ia32_pause();
#endif
}

using Clock = std::chrono::steady_clock;

enum class DrawPath : unsigned char { Normal, Short, Control };
struct Item {
  std::function<void()> work;
  bool locked = true;  // run with State().mutex held
  DrawPath path = DrawPath::Normal;  // travels with the slot, even across an A/B edge
  const void *prefetch[2] = {};  // sa2-nx (2026-10-20, sa2_renut_prefetch_next): fetched while the item before runs
  uint64_t carry_end = 0, carry_begin = 0;  // ME2 (2026-10-28): CarryEnd / CarryBegin, run before 'work'
};

// ME2 (2026-10-28): operations carried by the next item the producing thread queues (render_thread.h CarryEnd /
// CarryBegin). Written and read only by that thread.
CarriedOp g_carried_op = nullptr;
thread_local uint64_t t_carry_end = 0, t_carry_begin = 0;

// sa2-nx (2026-10-20, sa2_renut_prefetch_next): the next item's data into the cache (its first lines).
inline void PrefetchItem(const Item &item) {
  if (const auto *a = static_cast<const char *>(item.prefetch[0])) {
    __builtin_prefetch(a);
    __builtin_prefetch(a + 64);
  }
  if (const auto *b = static_cast<const char *>(item.prefetch[1])) {
    __builtin_prefetch(b);
    __builtin_prefetch(b + 64);
    __builtin_prefetch(b + 128);
    __builtin_prefetch(b + 192);
  }
}

// me2-nx-deko (2026-11-01, diag_wait_sites, sdk xthread.cpp): Renut's waits on a profiled guest thread, tagged.
extern "C" uint64_t RexWaitProfileBegin();
extern "C" void RexWaitProfileEnd(uint64_t start_ns, const char* tag);
struct HostWaitProfile {
  uint64_t start;
  const char* tag;
  explicit HostWaitProfile(const char* t) : start(RexWaitProfileBegin()), tag(t) {}
  ~HostWaitProfile() { RexWaitProfileEnd(start, tag); }
};

std::mutex g_mutex;
std::condition_variable g_work_cv;  // work queued, or stopping
// banjo-nx (banjo_renut_queue_notify_idle): the render thread is in g_work_cv.wait (under g_mutex). A push notifies only
// then: on the Switch every notify is a kernel call, about 1,500 a frame from the game threads, most of them while the
// render thread is busy and not waiting. The render thread reads the queue under g_mutex before it sleeps, so a push
// it has not seen is never missed.
bool g_render_waiting = false;
std::condition_variable g_done_cv;  // work done: frames, fences, drains; or stopped
// sa2-nx (2026-10-20, sa2_renut_done_notify_waiters): threads in g_done_cv's waits (under g_mutex). A done signal goes
// only when there is one: a waiter checks its condition under g_mutex before it counts itself and sleeps, and the
// state it waits for changes under g_mutex too, so no signal it needs is skipped.
int g_done_waiters = 0;
bool DoneNotifyAll() {
  static const bool on = REXCVAR_GET(sa2_renut_done_notify_waiters);
  return !on;
}
// sa2-nx (2026-10-20, sa2_renut_wake_batch): the draws queued before a sleeping render thread is woken (1: each).
size_t WakeBatch() {
  static const size_t n = size_t(std::max(1, int(REXCVAR_GET(sa2_renut_wake_batch))));
  return n;
}
std::vector<Item> g_queue;

// sa2-nx (2026-10-28, sa2_renut_lockfree_queue): the queue as a bounded ring of kRingSlots items (D. Vyukov's bounded
// MPMC queue, with the render thread its one consumer). The items carry ME2's CarryEnd / CarryBegin as before.
bool g_lockfree = false;
bool LockfreeOn() {
  return g_lockfree;
}
bool g_notify_idle = true;
size_t g_wake_batch = 16;

constexpr uint64_t kRingSlots = uint64_t(1) << 14;
constexpr uint64_t kRingAhead = 8;
struct alignas(64) RingSlot {
  std::atomic<uint64_t> seq{0};
  Item item;
};
RingSlot *g_ring = nullptr;
bool g_relaxed_wake = false;  // latched in Start
bool g_short_draw = false;  // latched before starting either side of the queue

// The Switch slot has seq, work, flags and both prefetch pointers in bytes
// 0..63. Only the two query IDs occupy the next line. A Short slot leaves
// those bytes stale, so Execute must use the published tag, never the cvar.
inline void FillRingItem(Item &dst, Item &&src, bool draw) {
  if (g_short_draw && draw && !(src.carry_end | src.carry_begin)) {
    if (banjo::renut_gpu::Me3RingShortDrawAbOn()) {
      dst.work = std::move(src.work);
      dst.locked = src.locked;
      dst.path = DrawPath::Short;
      dst.prefetch[0] = src.prefetch[0];
      dst.prefetch[1] = src.prefetch[1];
      return;
    }
    src.path = DrawPath::Control;
  }
  dst = std::move(src);
}
alignas(64) std::atomic<uint64_t> g_enqueue{0};
alignas(64) std::atomic<uint64_t> g_dequeue{0};
std::atomic<bool> g_waiting{false};  // the render thread is about to sleep, or asleep (RunRing)

inline bool RingReady(uint64_t pos) {
  return g_ring[pos & (kRingSlots - 1)].seq.load(std::memory_order_acquire) == pos + 1;
}
inline bool RingReadySc(uint64_t pos) {
  return g_ring[pos & (kRingSlots - 1)].seq.load(std::memory_order_seq_cst) == pos + 1;
}

std::once_flag g_start_once;
std::thread::id g_thread_id;
bool g_running = false;   // the thread takes work
bool g_stopping = false;  // Stop: finish what is queued, then end
uint64_t g_items_queued = 0;
uint64_t g_items_done = 0;
uint64_t g_frames_queued = 0;
uint64_t g_frames_done = 0;
// Fence completions written, plus callbacks reached. Written under g_mutex; port 563 (fnv-nx): atomic, so FenceProgress
// reads it without the lock.
std::atomic<uint64_t> g_fences_done{0};
uint64_t g_callbacks_reached = 0;
uint64_t g_callbacks_run = 0;
// Fence completions waiting for their callbacks, in order.
struct PendingFence {
  u32 completion_va;
  u32 fence;
  uint64_t after_callback;
};
std::vector<PendingFence> g_pending_fences;

// ME2 (2026-11-02, me2_renut_draw_batch): draws collected per producing thread. The owner appends under the batch's
// own lock (a cache line that stays on its core; g_mutex is shared with the render thread and the other producers),
// and whoever holds g_mutex moves every batch into g_queue before it queues another item or waits for the render
// thread: an item queued after draws (on any thread, ordered by the game's own synchronisation) still runs after them.
// Lock order: g_mutex, then g_batches_mutex, then a batch's lock.
struct DrawBatch {
  std::atomic<bool> busy{false};
  std::atomic<uint32_t> pending{0};  // items.size(), read without the lock to skip empty batches
  std::vector<Item> items;
  void Lock() {
    while (busy.exchange(true, std::memory_order_acquire))
      while (busy.load(std::memory_order_relaxed)) {
#if defined(__aarch64__)
        asm volatile("yield");
#endif
      }
  }
  void Unlock() { busy.store(false, std::memory_order_release); }
};
std::mutex g_batches_mutex;
std::vector<DrawBatch *> g_batches;  // never freed (threads may end; their batch stays, empty)
thread_local DrawBatch *t_batch = nullptr;
std::atomic<bool> g_accepting{false};  // the render thread takes batched draws (Start .. Stop)

size_t DrawBatchSize() {
  static const size_t n = size_t(std::max(1, int(REXCVAR_GET(me2_renut_draw_batch))));
  return n;
}

// Requires g_mutex.
void FlushBatchesLocked() {
  if (DrawBatchSize() <= 1)
    return;
  std::lock_guard reg(g_batches_mutex);
  for (DrawBatch *b : g_batches) {
    if (!b->pending.load(std::memory_order_relaxed))
      continue;
    b->Lock();
    for (Item &item : b->items)
      g_queue.push_back(std::move(item));
    g_items_queued += b->items.size();
    b->items.clear();
    b->pending.store(0, std::memory_order_relaxed);
    b->Unlock();
  }
}


// Requires g_mutex.
void WriteFence(u32 completion_va, u32 fence) {
  if (auto *word = GuestPtr<be_u32>(completion_va))
    *word = fence;
  ++g_fences_done;
}

// Render thread only: time spent running work since the last frame ended, and
// when the running item started; of that time, how much it waited (WaitScope).
Clock::duration g_busy{};
Clock::time_point g_item_start{};
Clock::duration g_waited{};
thread_local bool t_render_thread = false;

void Execute(Item &item) {
  const bool carried = item.path != DrawPath::Short && (item.carry_end | item.carry_begin) != 0 && g_carried_op;
  if (item.locked) {
    std::lock_guard lock(State().mutex);
    if (carried)
      g_carried_op(item.carry_end, item.carry_begin);
    item.work();
  } else {
    if (carried) {
      std::lock_guard lock(State().mutex);
      g_carried_op(item.carry_end, item.carry_begin);
    }
    item.work();
  }
}

// sa2-nx (2026-10-28, sa2_renut_lockfree_queue): Run with the ring. The render thread notes it is about to sleep
// (g_waiting, seq_cst) before it reads the slot again (seq_cst), and a push stores the slot (seq_cst) before it reads
// g_waiting (seq_cst): one of the two sees the other, so no wake is lost; the wake itself takes and drops g_mutex so
// it cannot slip between the thread's last check and its wait.
constexpr size_t kRingRun = 256;
void RunRing() {
  static const bool batch_clock = REXCVAR_GET(sa2_renut_batch_clock);
  static const bool prefetch = REXCVAR_GET(sa2_renut_prefetch_next);
  uint64_t pos = g_dequeue.load(std::memory_order_relaxed);
  static const int64_t spin_us = REXCVAR_GET(sa2_renut_ring_spin_us);
  uint64_t spin_hits = 0, spin_sleeps = 0;
  Clock::time_point spin_report = Clock::now();
  auto draw_report = spin_report;
  uint64_t paths[3]{};
  for (;;) {
    // sa2_renut_ring_spin_us: caught up; poll a little before saying "asleep" (see the cvar).
    if (spin_us > 0 && !RingReady(pos) && !(g_ring_spin_ab_off && g_ring_spin_ab_off())) {
      const Clock::time_point until = Clock::now() + std::chrono::microseconds(spin_us);
      bool ready = false;
      do {
        for (int i = 0; i < 64 && !(ready = RingReady(pos)); ++i)
          CpuRelax();
      } while (!ready && Clock::now() < until);
      ++(ready ? spin_hits : spin_sleeps);
      if (until - spin_report >= std::chrono::seconds(10)) {
        RGPU_INFO("[ring-spin] 10 s: the render thread caught up {} times; work came within {} us for {} of them "
                  "(no wake), it slept after the other {}",
                  spin_hits + spin_sleeps, spin_us, spin_hits, spin_sleeps);
        spin_hits = spin_sleeps = 0;
        spin_report = until;
      }
    }
    if (!RingReady(pos)) {
      g_waiting.store(true, std::memory_order_seq_cst);
      bool stopping = false;
      if (!RingReadySc(pos)) {
        std::unique_lock lock(g_mutex);
        g_render_waiting = true;
        if (g_wake_batch > 1) {
          // sa2-nx (sa2_renut_wake_batch): draws queued without a wake are taken within 2 ms at the latest.
          while (!RingReady(pos) && !g_stopping)
            g_work_cv.wait_for(lock, std::chrono::milliseconds(2));
        } else {
          g_work_cv.wait(lock, [pos] { return RingReady(pos) || g_stopping; });
        }
        g_render_waiting = false;
        stopping = g_stopping;
      }
      g_waiting.store(false, std::memory_order_relaxed);
      if (!RingReady(pos)) {
        if (stopping)
          break;
        continue;
      }
    }
    const Clock::time_point start = Clock::now();
    if (batch_clock)
      g_item_start = start;
    size_t n = 0;
    Clock::time_point item_start = start;
    do {
      RingSlot &slot = g_ring[pos & (kRingSlots - 1)];
      if (prefetch && RingReady(pos + 1))
        PrefetchItem(g_ring[(pos + 1) & (kRingSlots - 1)].item);
      if (!batch_clock)
        g_item_start = item_start;
      if (g_short_draw) ++paths[static_cast<unsigned>(slot.item.path)];
      Execute(slot.item);
      slot.item.work = nullptr;
      slot.seq.store(pos + kRingSlots, std::memory_order_release);
      ++pos;
      g_dequeue.store(pos, std::memory_order_relaxed);
      ++n;
      if (!batch_clock) {
        const Clock::time_point end = Clock::now();
        g_busy += end - item_start;
        item_start = end;
      }
    } while (n < kRingRun && RingReady(pos));
    if (g_short_draw && start - draw_report >= std::chrono::seconds(10)) {
      RGPU_INFO("[me3-ring] {} short draws, {} control draws, {} other items", paths[1], paths[2], paths[0]);
      paths[0] = paths[1] = paths[2] = 0;
      draw_report = start;
    }
    if (batch_clock)
      g_busy += Clock::now() - start;
    bool wake;
    {
      std::lock_guard lock(g_mutex);
      g_items_done += n;
      wake = g_done_waiters > 0 || DoneNotifyAll();
    }
    if (wake)
      g_done_cv.notify_all();
  }
  {
    std::lock_guard lock(g_mutex);
    g_running = false;
  }
  g_accepting.store(false, std::memory_order_release);
  g_done_cv.notify_all();
}

void Run() {
  {
    // banjo-nx: the thread may be a plain pthread on the Switch (Start), so it records its own id.
    std::lock_guard lock(g_mutex);
    g_thread_id = std::this_thread::get_id();
  }
#if defined(_WIN32)
  SetThreadDescription(GetCurrentThread(), L"renut render");
#endif
  banjo::renut_gpu::OnRenderThreadStart();  // banjo-nx: its core and priority on the Switch
  t_render_thread = true;
  if (LockfreeOn()) {
    RunRing();
    return;
  }
  std::vector<Item> batch;
  for (;;) {
    {
      std::unique_lock lock(g_mutex);
      g_render_waiting = true;
      FlushBatchesLocked();  // ME2 (me2_renut_draw_batch)
      if (WakeBatch() > 1 || DrawBatchSize() > 1) {
        // sa2-nx (sa2_renut_wake_batch): draws queued without a wake are taken within 2 ms at the latest; ME2: so are
        // draws still collected in a producer's batch.
        while (g_queue.empty() && !g_stopping) {
          g_work_cv.wait_for(lock, std::chrono::milliseconds(2));
          FlushBatchesLocked();
        }
      } else {
        g_work_cv.wait(lock, [] { return !g_queue.empty() || g_stopping; });
      }
      g_render_waiting = false;
      if (g_queue.empty())
        break;
      batch.swap(g_queue);
    }
    // banjo-nx (2026-10-19, render-thread proposal 19): one clock read per item (the end of one is the start of the
    // next). Its other half, one State().mutex hold across consecutive locked items, hung the emulator run at the
    // first loading screen (a game thread's hook waits on the lock while the render thread's next item waits on it):
    // each item takes the lock on its own, as before.
    Clock::time_point start = Clock::now();
    static const bool batch_clock = REXCVAR_GET(sa2_renut_batch_clock);
    if (batch_clock) {
      // sa2-nx (2026-10-20): the batch's start for every item (QueueFrame's item counts its frame up to itself from
      // there and leaves the rest of the batch to the next frame), one clock read at the end.
      g_item_start = start;
      static const bool prefetch = REXCVAR_GET(sa2_renut_prefetch_next);
      const size_t n = batch.size();
      for (size_t i = 0; i < n; ++i) {
        if (prefetch && i + 1 < n)
          PrefetchItem(batch[i + 1]);
        Execute(batch[i]);
      }
      g_busy += Clock::now() - start;
    } else {
      for (Item &item : batch) {
        g_item_start = start;
        Execute(item);
        const Clock::time_point end = Clock::now();
        g_busy += end - start;
        start = end;
      }
    }
    bool wake;
    {
      std::lock_guard lock(g_mutex);
      g_items_done += batch.size();
      wake = g_done_waiters > 0 || DoneNotifyAll();
    }
    if (wake)
      g_done_cv.notify_all();
    batch.clear();
  }
  {
    std::lock_guard lock(g_mutex);
    g_running = false;
  }
  g_done_cv.notify_all();
}

// Dunwall (2026-11-11, console stacks: std::call_once here takes a mutex on every push with this libstdc++, 11 % of
// QueueDraw on UE3's render thread): one relaxed load once the thread runs.
std::atomic<bool> g_started{false};
void Start() {
  if (g_started.load(std::memory_order_acquire)) [[likely]]
    return;
  std::call_once(g_start_once, [] {
    InstallLateInput();  // banjo-nx (2026-10-19, banjo_late_input): the delay function (it reads the key per frame)
    std::lock_guard lock(g_mutex);
    g_running = true;
    // sa2-nx (sa2_renut_lockfree_queue): the ring, every slot free (its seq = its index), before anything pushes.
    g_lockfree = REXCVAR_GET(sa2_renut_lockfree_queue);
    g_notify_idle = banjo::renut_gpu::QueueNotifyIdleOn();
    g_wake_batch = WakeBatch();
    if (g_lockfree) {
      g_short_draw = REXCVAR_GET(me3_ring_short_draw);
      g_relaxed_wake = REXCVAR_GET(me3_ring_relaxed_wake) && g_wake_batch > 1 && g_notify_idle;
      g_ring = new RingSlot[kRingSlots];
      for (uint64_t i = 0; i < kRingSlots; ++i)
        g_ring[i].seq.store(i, std::memory_order_relaxed);
    }
    g_accepting.store(true, std::memory_order_release);  // ME2 (me2_renut_draw_batch); the ring takes items
    // Never joined or destroyed: the renderer's objects are left at exit too
    // (Video::BeginShutdown), and a joinable std::thread destroyed at exit
    // would terminate the process.
    // banjo-nx: a 1 MB stack on the Switch (the conversions and the driver run deep on this thread), never joined
    // (banjo_renut_tuning.h); Run records its id.
    banjo::renut_gpu::StartLongLivedThread(Run, 1024 * 1024);
    RGPU_INFO("Render thread started (lock-free ring: {})", g_lockfree ? "on" : "off");
  });
  g_started.store(true, std::memory_order_release);
}

// sa2-nx (2026-10-20, sa2_renut_wake_batch): before a thread waits for the render thread, the draws queued without a
// wake are handed over. Requires g_mutex.
void WakeForWaitLocked() {
  if (LockfreeOn()) {
    if (g_render_waiting && g_ring && RingReady(g_dequeue.load(std::memory_order_relaxed)))
      g_work_cv.notify_one();
    return;
  }
  FlushBatchesLocked();  // ME2 (me2_renut_draw_batch): what the waiter queued is in the queue
  if (g_render_waiting && !g_queue.empty())
    g_work_cv.notify_one();
}

// sa2-nx (2026-10-28, sa2_renut_lockfree_queue): an item into the ring. False (the item untouched) only when the ring
// is full and this is the render thread's own item, which then runs at once.
bool PushRing(Item &&item, bool draw) {
  uint64_t pos = g_enqueue.load(std::memory_order_relaxed);
  RingSlot *slot;
  for (;;) {
    slot = &g_ring[pos & (kRingSlots - 1)];
    const uint64_t seq = slot->seq.load(std::memory_order_acquire);
    const int64_t diff = int64_t(seq - pos);
    if (diff == 0) {
      if (g_enqueue.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed))
        break;
    } else if (diff < 0) {
      // Full: the slot still holds an item the render thread has not run.
      if (t_render_thread) {
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true))
          RGPU_WARN("Render thread queue full ({} items): the render thread's own item ran at once "
                    "(sa2_renut_lockfree_queue)", kRingSlots);
        return false;
      }
      if (g_waiting.load(std::memory_order_seq_cst)) {
        {
          std::lock_guard lock(g_mutex);
        }
        g_work_cv.notify_one();
      }
      std::this_thread::yield();
      pos = g_enqueue.load(std::memory_order_relaxed);
    } else {
      pos = g_enqueue.load(std::memory_order_relaxed);
    }
  }
  __builtin_prefetch(&g_ring[(pos + kRingAhead) & (kRingSlots - 1)], 1);
  FillRingItem(slot->item, std::move(item), draw);
  // ME3 (2026-12-22, me3_ring_relaxed_wake, A/B 228): a draw is published with a plain release and does not wait for
  // that store before it looks for a sleeper. A wake missed that way is one of a draw, which wake_batch already lets
  // sleep: the next push sees it, a wait for the render thread takes g_mutex (WakeForWaitLocked), and the render
  // thread looks again within 2 ms. Everything else keeps the ordered form.
  if (draw && g_relaxed_wake && banjo::renut_gpu::Me3AbTargetOn(228)) {
    slot->seq.store(pos + 1, std::memory_order_release);
    if (g_waiting.load(std::memory_order_relaxed) &&
        pos + 1 - g_dequeue.load(std::memory_order_relaxed) >= g_wake_batch) {
      {
        std::lock_guard lock(g_mutex);
      }
      g_work_cv.notify_one();
    }
    return true;
  }
  slot->seq.store(pos + 1, std::memory_order_seq_cst);
  // sa2-nx (sa2_renut_wake_batch): a draw wakes a sleeping render thread once enough are queued.
  const bool wake = (g_waiting.load(std::memory_order_seq_cst) &&
                     (!draw || pos + 1 - g_dequeue.load(std::memory_order_relaxed) >= g_wake_batch)) ||
                    !g_notify_idle;
  if (wake) {
    {
      std::lock_guard lock(g_mutex);
    }
    g_work_cv.notify_one();
  }
  return true;
}

void Push(std::function<void()> work, bool locked, const void *prefetch0 = nullptr,
          const void *prefetch1 = nullptr, bool draw = false) {
  Start();
  if (LockfreeOn()) {
    Item item{std::move(work), locked, DrawPath::Normal, {prefetch0, prefetch1}, t_carry_end, t_carry_begin};
    t_carry_end = t_carry_begin = 0;
    if (g_accepting.load(std::memory_order_acquire) && PushRing(std::move(item), draw))
      return;
    Execute(item);  // shutting down (or the render thread's own item with the ring full)
    return;
  }
  {
    std::unique_lock lock(g_mutex);
    // (Work queued by the render thread's own work runs after it.)
    if (g_running && !g_stopping) {
      FlushBatchesLocked();  // ME2 (me2_renut_draw_batch): draws collected before this item run before it
      g_queue.push_back({std::move(work), locked, DrawPath::Normal, {prefetch0, prefetch1}, t_carry_end, t_carry_begin});
      t_carry_end = t_carry_begin = 0;
      ++g_items_queued;
      // sa2-nx (sa2_renut_wake_batch): a draw wakes a sleeping render thread once enough are queued.
      const bool wake = (g_render_waiting && (!draw || g_queue.size() >= WakeBatch())) ||
                        !banjo::renut_gpu::QueueNotifyIdleOn();
      lock.unlock();
      if (wake)
        g_work_cv.notify_one();
      return;
    }
  }
  // Shutting down: nothing takes work any more, so run it here.
  Item item{std::move(work), locked, DrawPath::Normal, {}, t_carry_end, t_carry_begin};
  t_carry_end = t_carry_begin = 0;
  Execute(item);
}

// ME2 (2026-11-02, me2_renut_draw_batch): a game draw into the producing thread's batch; false: queue it as before.
bool PushDrawBatched(std::function<void()> &work, const void *prefetch0, const void *prefetch1) {
  const size_t cap = DrawBatchSize();
  if (cap <= 1 || t_render_thread)
    return false;
  // me2-nx-deko (2026-11-03): Start() is a call_once (pthread_once, 0.1 % of the UE3 render thread at ~3,000 draws a
  // frame); once the render thread accepts draws it has run, so only the first draws call it.
  if (!g_accepting.load(std::memory_order_relaxed)) {
    Start();
    if (!g_accepting.load(std::memory_order_relaxed))
      return false;
  }
  if (LockfreeOn())
    return false;  // sa2_renut_lockfree_queue: straight into the ring (Push)
  DrawBatch *b = t_batch;
  if (!b) {
    b = new DrawBatch;
    b->items.reserve(cap);
    std::lock_guard reg(g_batches_mutex);
    g_batches.push_back(b);
    t_batch = b;
  }
  b->Lock();
  b->items.push_back({std::move(work), true, DrawPath::Normal, {prefetch0, prefetch1}, t_carry_end, t_carry_begin});
  const size_t n = b->items.size();
  b->pending.store(uint32_t(n), std::memory_order_relaxed);
  b->Unlock();
  t_carry_end = t_carry_begin = 0;
  if (n >= cap) {
    bool wake;
    {
      std::lock_guard lock(g_mutex);
      FlushBatchesLocked();
      wake = g_render_waiting || !banjo::renut_gpu::QueueNotifyIdleOn();
    }
    if (wake)
      g_work_cv.notify_one();
  }
  return true;
}

} // namespace

void Queue(std::function<void()> work) {
  Push(std::move(work), true);
}

void SetCarriedOp(CarriedOp op) { g_carried_op = op; }

void FlushCarried() {
  if (t_carry_end | t_carry_begin)
    Push([] {}, false);  // an item of their own (Execute takes State().mutex for them)
}

void CarryEnd(uint64_t seq) {
  // A BEGIN still waiting (nothing queued since it) or an earlier END: they run first, in their order.
  if (t_carry_end | t_carry_begin)
    FlushCarried();
  t_carry_end = seq;
}

void CarryBegin(uint64_t seq) {
  if (t_carry_begin)
    FlushCarried();
  t_carry_begin = seq;
}

bool CancelCarriedBegin(uint64_t seq) {
  if (!seq || t_carry_begin != seq)
    return false;
  t_carry_begin = 0;
  return true;
}

void QueueUnlocked(std::function<void()> work) {
  Push(std::move(work), false);
}

void QueuePrefetched(const void *prefetch0, const void *prefetch1, std::function<void()> work) {
  if (PushDrawBatched(work, prefetch0, prefetch1))
    return;
  Push(std::move(work), true, prefetch0, prefetch1, true);  // sa2-nx: the game's draws (sa2_renut_wake_batch)
}

void QueueFenceCompletion(u32 completion_va, u32 fence, uint64_t after_callback) {
  QueueUnlocked([completion_va, fence, after_callback] {
    bool wake;
    {
      std::lock_guard lock(g_mutex);
      // Fences complete in order: behind one still waiting, this one waits too.
      if (g_pending_fences.empty() && after_callback <= g_callbacks_run)
        WriteFence(completion_va, fence);
      else
        g_pending_fences.push_back({completion_va, fence, after_callback});
      wake = g_done_waiters > 0 || DoneNotifyAll();  // sa2-nx
    }
    if (wake)
      g_done_cv.notify_all();
  });
}

void QueueCallbackMarker(uint64_t seq) {
  QueueUnlocked([seq] {
    bool wake;
    {
      std::lock_guard lock(g_mutex);
      g_callbacks_reached = std::max(g_callbacks_reached, seq);
      ++g_fences_done;  // wakes WaitForFenceProgress: there is a callback to run
      wake = g_done_waiters > 0 || DoneNotifyAll();  // sa2-nx
    }
    if (wake)
      g_done_cv.notify_all();
  });
}

uint64_t CallbacksReached() {
  std::lock_guard lock(g_mutex);
  return g_callbacks_reached;
}

void CallbacksRun(uint64_t seq) {
  bool wake;
  {
    std::lock_guard lock(g_mutex);
    g_callbacks_run = std::max(g_callbacks_run, seq);
    size_t written = 0;
    for (; written < g_pending_fences.size(); ++written) {
      const PendingFence &p = g_pending_fences[written];
      if (p.after_callback > g_callbacks_run)
        break;
      WriteFence(p.completion_va, p.fence);
    }
    g_pending_fences.erase(g_pending_fences.begin(), g_pending_fences.begin() + written);
    wake = g_done_waiters > 0 || DoneNotifyAll();  // sa2-nx
  }
  if (wake)
    g_done_cv.notify_all();
}

namespace {
// 'seen_before' null: the count as the lock is taken (the form before port 563).
bool WaitForFenceProgressFrom(const uint64_t *seen_before, std::chrono::milliseconds timeout) {
  HostWaitProfile wait_profile("renut:fence");
  std::unique_lock lock(g_mutex);
  if (!g_running || g_stopping)
    return false;
  const uint64_t seen = seen_before ? *seen_before : g_fences_done.load(std::memory_order_relaxed);
  if (g_fences_done.load(std::memory_order_relaxed) != seen)
    return true;  // port 563: completed since the caller's snapshot
  WakeForWaitLocked();  // sa2-nx (sa2_renut_wake_batch)
  ++g_done_waiters;  // sa2-nx (sa2_renut_done_notify_waiters)
  g_done_cv.wait_for(lock, timeout, [seen] {
    return g_fences_done.load(std::memory_order_relaxed) != seen || !g_running || g_stopping;
  });
  --g_done_waiters;
  return g_running && !g_stopping;
}
}  // namespace

bool WaitForFenceProgress(std::chrono::milliseconds timeout) {
  return WaitForFenceProgressFrom(nullptr, timeout);
}

// Port 563 (fnv-nx, CypherNoodle/FNV-NX at e9e53ce): render_thread.h.
uint64_t FenceProgress() {
  return g_fences_done.load(std::memory_order_acquire);
}

bool WaitForFenceProgress(uint64_t seen, std::chrono::milliseconds timeout) {
  return WaitForFenceProgressFrom(&seen, timeout);
}

// banjo-nx (2026-10-19, input latency, banjo_late_input): the game reads its controller at the start of a frame, and
// when the render thread is the slower of the two its frame then waits: the Swap below waits for the frame before to be
// done. The slack of a frame is that wait plus the delay its read already had: how much later the read could have been
// without the frame reaching the render thread any later. The next frame's first read is delayed by the least slack of
// the last kSlackFrames frames less kLateInputMarginUs (rex::latency::SetFrameReadDelayFunction): a frame whose game
// work runs long eats into the margin, and a run of them shrinks the delay; with the game thread or the frame cap the
// limit there is no wait, and the delay goes to 0.
namespace {
constexpr uint32_t kSlackFrames = 16;
constexpr uint64_t kLateInputMarginUs = 2000;
// banjo-nx (2026-10-19, latency batch 3): the most the read is delayed: 80 % of the game's frame interval (averaged over
// the frames at QueueFrame), at most kLateInputCeilingUs. A fixed 30 ms held it back where the GPU is the limit: the
// console's 18 fps scenes (package 35) delayed 30.0 ms with more slack than that.
constexpr uint64_t kLateInputCeilingUs = 60000;
std::atomic<uint64_t> g_frame_interval_us{0};
uint64_t g_last_queue_us = 0;
uint64_t g_slack_us[kSlackFrames] = {};
uint32_t g_slack_next = 0;
uint32_t g_slack_count = 0;
std::atomic<uint32_t> g_applied_delay_us{0};
std::atomic<uint64_t> g_delay_total_us{0}, g_delay_frames{0};

uint32_t LateInputDelay() {
  if (!banjo::renut_gpu::LateInputOn() || g_slack_count < kSlackFrames) {
    g_applied_delay_us.store(0, std::memory_order_relaxed);
    return 0;
  }
  uint64_t least = UINT64_MAX;
  for (uint64_t s : g_slack_us)
    least = std::min(least, s);
  const uint64_t interval = g_frame_interval_us.load(std::memory_order_relaxed);
  const uint64_t ceiling = std::min(kLateInputCeilingUs, interval * 4 / 5);
  const uint64_t delay = least > kLateInputMarginUs ? std::min(least - kLateInputMarginUs, ceiling) : 0;
  g_applied_delay_us.store(uint32_t(delay), std::memory_order_relaxed);
  g_delay_total_us.fetch_add(delay, std::memory_order_relaxed);
  g_delay_frames.fetch_add(1, std::memory_order_relaxed);
  return uint32_t(delay);
}
}  // namespace

void InstallLateInput() {
  rex::latency::SetFrameReadDelayFunction(&LateInputDelay);
  // sa2-nx (2026-10-20): SA2's SDK did not call the delay or the probe at the controller reads (banjo-nx's input system
  // does), so late input never ran on SA2: the read hook does both now.
  rex::input::SetReadHook([] {
    rex::latency::BeforeInputRead();
    rex::latency::NoteInputRead();
  });
}

std::string LateInputReport() {
  const uint64_t frames = g_delay_frames.exchange(0, std::memory_order_relaxed);
  const uint64_t total = g_delay_total_us.exchange(0, std::memory_order_relaxed);
  return frames ? fmt::format("late input: the first controller read of a frame delayed {:.1f} ms on average ({} "
                              "frames)",
                              double(total) / 1000.0 / double(frames), frames)
                : std::string("late input: no delay");
}

uint64_t QueueFrame(std::function<void()> work) {
  {
    std::lock_guard lock(g_mutex);
    ++g_frames_queued;
  }
  QueueUnlocked([work = std::move(work)] {
    work();
    // The frame's work includes this item's (the present); Run adds the whole
    // item afterwards, so what is left of it counts to the next frame.
    const Clock::duration so_far = Clock::now() - g_item_start;
    const double busy_ms =
        std::chrono::duration<double, std::milli>(g_busy + so_far - g_waited).count();
    g_busy = -so_far;
    g_waited = {};
    frame_stats::OnRenderThreadFrame(busy_ms);
    bool wake;
    {
      std::lock_guard lock(g_mutex);
      ++g_frames_done;
      wake = g_done_waiters > 0 || DoneNotifyAll();  // sa2-nx
    }
    if (wake)
      g_done_cv.notify_all();
  });
  const auto waiting = std::chrono::steady_clock::now();
  HostWaitProfile wait_profile("renut:frame");
  std::unique_lock lock(g_mutex);
  WakeForWaitLocked();  // sa2-nx (sa2_renut_wake_batch)
  ++g_done_waiters;  // sa2-nx (sa2_renut_done_notify_waiters)
  g_done_cv.wait(lock, [] {
    // ME3 (2026-12-13, port r1): me3_renut_frames_ahead, read once (init-only), kMaxFramesAhead at most.
    static const uint64_t ahead =
        std::min<uint64_t>(uint64_t(std::max(0, int(REXCVAR_GET(me3_renut_frames_ahead)))), kMaxFramesAhead);
    return !g_running || g_stopping || g_frames_queued - g_frames_done <= ahead;
  });
  --g_done_waiters;
  const uint64_t done = g_frames_done;
  lock.unlock();
  const auto waited = std::chrono::steady_clock::now() - waiting;
  frame_stats::OnGameThreadWait(std::chrono::duration<double, std::milli>(waited).count());
  // banjo-nx (2026-10-19, banjo_late_input): this frame's slack (the game thread only: one Swap at a time).
  {
    // The game's frame interval (the game thread only), averaged over about 16 frames.
    const uint64_t at = uint64_t(
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count());
    if (g_last_queue_us && at > g_last_queue_us) {
      const uint64_t gap = std::min<uint64_t>(at - g_last_queue_us, 1'000'000);
      const uint64_t avg = g_frame_interval_us.load(std::memory_order_relaxed);
      g_frame_interval_us.store(avg ? avg + (int64_t(gap) - int64_t(avg)) / 16 : gap, std::memory_order_relaxed);
    }
    g_last_queue_us = at;
  }
  g_slack_us[g_slack_next] =
      uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(waited).count()) +
      g_applied_delay_us.exchange(0, std::memory_order_relaxed);
  g_slack_next = (g_slack_next + 1) % kSlackFrames;
  g_slack_count = std::min(g_slack_count + 1, kSlackFrames);
  return done;
}

uint64_t FramesDone() {
  std::lock_guard lock(g_mutex);
  return g_frames_done;
}

void Drain() {
  HostWaitProfile wait_profile("renut:drain");
  std::unique_lock lock(g_mutex);
  if (!g_running || std::this_thread::get_id() == g_thread_id)
    return;
  FlushBatchesLocked();  // ME2 (me2_renut_draw_batch): the caller's draws are part of the target
  // sa2_renut_lockfree_queue: the ring's items are counted by their position (g_items_done counts from 0 as well).
  const uint64_t target = LockfreeOn() ? g_enqueue.load(std::memory_order_acquire) : g_items_queued;
  WakeForWaitLocked();  // sa2-nx (sa2_renut_wake_batch)
  ++g_done_waiters;  // sa2-nx (sa2_renut_done_notify_waiters)
  g_done_cv.wait(lock, [target] { return !g_running || g_items_done >= target; });
  --g_done_waiters;
}

WaitScope::WaitScope() : start_(Clock::now()), counted_(t_render_thread) {}

WaitScope::~WaitScope() {
  if (counted_)
    g_waited += Clock::now() - start_;
}

void Stop() {
  {
    std::lock_guard lock(g_mutex);
    if (!g_running || g_stopping)
      return;
    g_stopping = true;
    g_accepting.store(false, std::memory_order_relaxed);  // ME2: draws from here on are queued (or run) as before
    FlushBatchesLocked();
  }
  g_work_cv.notify_all();
  g_done_cv.notify_all();
}

} // namespace renut::gpu::render_thread
