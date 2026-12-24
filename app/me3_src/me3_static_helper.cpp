// ME3 (2026-12-23): me3_static_helper (A/B 247): the lists of our static renderer made by a helper thread, off UE3's render thread
// (design, study and results: work/me3_perf_map/static_ahead_1223.md; needs me3_own_visibility and the lists' own switches).
//
//   HelperKick    right after the visible objects are known: the lists drawn a frame ago become jobs. The render thread runs the
//                 material code of the links they opened (the game's, not safe on two threads); all else is the helper's.
//   the helper    reads each list (ReadJob: which meshes are visible, which links are ours), then makes the draws (FillJob).
//   HelperTake    where the pass reaches the list: an item is queued that Renut's thread fills in when the helper is done with it
//                 (QueueOpenLinkDraws); links the helper could not take are drawn by the game's code right after it. What the job
//                 assumed (values the pass sets late, bits of the device it keeps) is compared first; if it does not hold, the
//                 render thread makes the list as before.
//   HelperFinish  the scene is drawn: waits until the helper is idle. Between there and the next kick it touches nothing.
//
// me3_static_helper_rest_ms (2026-12-24, A/B 281): no jobs while UE3's render thread has time to spare (me3_static_rest.h): it makes the lists itself, as
// with the helper off, and the game thread keeps the core the helper would take from it.
//
// me3_static_helper_check: the render thread makes every list, and its draws are compared with the helper's.
#include "../generated/default/sa2_pch.h"

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xthread.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <fmt/format.h>

#include "me3_helper_cores.h"
#include "me3_small_lights.h"
#include "me3_static_helper.h"
#include "me3_static_helper_job.h"
#include "me3_static_material.h"
#include "me3_static_rest.h"

#if REX_PLATFORM_SWITCH
#include <switch.h>
#elif defined(_WIN32)
#include <intrin.h>
#include <windows.h>
#else
#include <ctime>
#endif

extern std::atomic<uint64_t> g_sa2_game_frames;
namespace banjo::renut_gpu {
bool Me3AbTargetOn(int target);  // 247, 281
}

REXCVAR_DEFINE_BOOL(me3_static_helper, false, "ME3/Renderer",
                    "The lists of me3_static_prepass, me3_static_base and me3_static_light made by a helper thread. Needs me3_own_visibility. "
                    "A/B 247. '[static-helper]' lines every 10 s")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_static_helper_check, false, "ME3/Diagnostics",
                    "me3_static_helper: UE3's render thread makes every list as well, and the draws are compared")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_STRING(me3_static_helper_cores, "E:2", "ME3/Renderer",
                      "Switch, me3_static_helper: the helper's cores, \"MASK[:PREFERRED]\" in hex; not core 0, where UE3's render thread is. Empty = any")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_DOUBLE(me3_static_helper_rest_ms, 0.0, "ME3/Renderer",
                      "me3_static_helper: UE3's render thread makes the lists itself while it has more than this many ms a frame to spare on top of "
                      "what they cost, so that the helper does not take a core the game thread needs (fights). 0 = the helper always works. A/B 281. "
                      "Diagnostic: -N = change over every N frames");
REXCVAR_DECLARE(bool, me3_static_ahead_check);

REX_EXTERN(__imp__sub_82A0C0D8);

namespace me3_static {
namespace {

using me3_static_job::Job;
using me3_static_job::Snapshot;
using Clock = std::chrono::steady_clock;
uint64_t Ns(Clock::duration d) { return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(d).count()); }

constexpr uint32_t kSceneLights = 0x3A04, kLightId = 0x128;  // the scene's sparse array of lights {data, count}, 0x40 bytes each
constexpr uint32_t kSceneBytes = 0x4000;

// A list as the pass drew it: next frame's job.
struct Known {
  int which = 0, kind = 0;
  uint32_t list = 0, visible = 0;  // 'visible' from the view's start
  uint32_t light = 0;              // sunlight: the light it belongs to
  uint32_t late[4] = {};
  me3_static_job::DeviceBits bits;
  bool cut = false;
  float factor = 0.0f, max_radius = 0.0f;
  std::vector<uint32_t> opened;  // indices of the links with something visible
  bool Same(const Known& o) const { return which == o.which && kind == o.kind && list == o.list && visible == o.visible; }
};

struct Stats {
  uint64_t frames = 0, jobs = 0, taken = 0, draws = 0, links = 0, left_links = 0, left_meshes = 0, evaluated = 0;
  uint64_t not_foreseen = 0, taken_back = 0, not_queued = 0, light_gone = 0, not_in_scene = 0;
  uint64_t kick_ns = 0, evaluate_ns = 0, take_ns = 0, read_wait_ns = 0, left_ns = 0, finish_ns = 0;
  uint64_t late[4] = {}, cut = 0;
  uint64_t helper_read_ns = 0, helper_fill_ns = 0;
  std::map<uint32_t, uint64_t> guards;  // device offset -> lists not taken for it
  // the check
  uint64_t same = 0, same_draws = 0, other = 0, other_draws = 0, length = 0, pieces = 0, with_left = 0;
  std::map<uint32_t, uint64_t> places;
  uint64_t rested = 0;
  double idle_ms = 0.0;
  Clock::time_point since{};
};
Stats g_s;

// ---------------------------------------------------------------------------------------------------------------------
// The thread. Jobs [0, released) are its to read; it is idle when it has seen the last batch and nothing is left to do.
class Thread {
 public:
  bool Started() {
    if (thread_) return true;
    if (failed_) return false;
    auto* kernel = rex::system::kernel_state();
    if (!kernel) return false;
    thread_ = rex::system::object_ref<rex::system::XHostThread>(new rex::system::XHostThread(kernel, 256 * 1024, 0, [this]() { return Loop(); }));
    thread_->set_name("ME3 static lists");
    if (thread_->Create() != 0) {
      REXLOG_WARN("[static-helper] the helper thread could not be made; UE3's render thread makes the lists");
      thread_.reset();
      failed_ = true;
      return false;
    }
    REXLOG_INFO("[static-helper] helper thread started");
    return true;
  }

  // On UE3's render thread, the helper idle.
  void Begin(uint8_t* base, const Snapshot* snapshot, uint32_t fpscr) {
    base_ = base;
    snapshot_ = snapshot;
    fpscr_ = fpscr;
    released_ = 0;
  }
  void Release(Job* const* jobs, size_t released) {
    {
      std::lock_guard lock(mutex_);
      jobs_ = jobs;
      released_ = released;
      ++batch_;
    }
    wake_.notify_one();
  }
  template <typename Test>
  void Wait(Test test) {
    for (int spin = 0; spin < 200; ++spin) {
      if (test()) return;
      std::this_thread::yield();
    }
    std::unique_lock lock(mutex_);
    done_.wait(lock, test);
  }
  void WaitIdle() {
    std::unique_lock lock(mutex_);
    done_.wait(lock, [&] { return idle_ && seen_ == batch_; });
    released_ = 0;
  }
  // Every list let go so far is read.
  void WaitRead() {
    std::unique_lock lock(mutex_);
    done_.wait(lock, [&] {
      return std::none_of(jobs_, jobs_ + released_, [](const Job* job) {
        const uint32_t state = job->state.load(std::memory_order_acquire);
        return state == me3_static_job::kReading || (state == me3_static_job::kWaiting && !job->dropped.load(std::memory_order_relaxed));
      });
    });
  }
  uint64_t read_ns = 0, fill_ns = 0;  // read while it is idle

 private:
  int Loop() {
    Me3HelperCores("ME3 static lists", REXCVAR_GET(me3_static_helper_cores));
    PPCContext& ctx = *rex::system::XThread::GetCurrentThread()->thread_state()->context();
    ctx.fpscr.InitHost();
    const uint32_t sp = ctx.r1.u32;
    std::unique_lock lock(mutex_);
    for (;;) {
      Job* job = nullptr;
      bool fill = false;
      for (size_t i = 0; i < released_ && !job; ++i) {
        uint32_t waiting = me3_static_job::kWaiting;
        if (!jobs_[i]->dropped.load(std::memory_order_relaxed) &&
            jobs_[i]->state.compare_exchange_strong(waiting, me3_static_job::kReading, std::memory_order_acq_rel))
          job = jobs_[i];
      }
      for (int any = 0; any < 2 && !job; ++any)  // the ones already queued first
        for (size_t i = 0; i < released_ && !job; ++i) {
          Job& j = *jobs_[i];
          const bool wanted = j.wanted.load(std::memory_order_relaxed);
          if (j.state.load(std::memory_order_relaxed) != me3_static_job::kRead || j.filled.load(std::memory_order_relaxed) || !j.draws ||
              (!wanted && (!any || j.dropped.load(std::memory_order_relaxed))))
            continue;
          job = &j;
          fill = true;
        }
      if (!job) {
        if (seen_ == batch_) {
          idle_ = true;
          done_.notify_all();
          wake_.wait(lock, [&] { return batch_ != seen_; });
          idle_ = false;
        }
        seen_ = batch_;
        continue;
      }
      const uint32_t fpscr = fpscr_;
      lock.unlock();
      const auto start = Clock::now();
      ctx.fpscr.restoreGuestBits(fpscr);
      if (fill) {
        me3_static_job::FillJob(base_, *snapshot_, *job);
      } else {
        ctx.r1.u64 = (sp - 0x400u) & ~15u;
        S32(base_, ctx.r1.u32, sp);
        me3_static_job::ReadJob(ctx, base_, *snapshot_, *job);
        ctx.r1.u64 = sp;
      }
      (fill ? fill_ns : read_ns) += Ns(Clock::now() - start);
      if (fill) renut::gpu::CloseLinkDraws(job->out);  // last: a queued one belongs to Renut's thread from here on
      lock.lock();
      if (fill) job->filled.store(true, std::memory_order_release);
      else job->state.store(me3_static_job::kRead, std::memory_order_release);
      done_.notify_all();
    }
  }

  rex::system::object_ref<rex::system::XHostThread> thread_;
  bool failed_ = false;
  std::mutex mutex_;
  std::condition_variable wake_, done_;
  uint64_t batch_ = 0, seen_ = 0;
  bool idle_ = false;
  Job* const* jobs_ = nullptr;
  size_t released_ = 0;
  uint8_t* base_ = nullptr;
  const Snapshot* snapshot_ = nullptr;
  uint32_t fpscr_ = 0;
};
Thread& T() {  // never destroyed: its thread waits in it until the process ends
  static Thread* thread = new Thread;
  return *thread;
}

// ---------------------------------------------------------------------------------------------------------------------
// UE3's render thread.

Snapshot g_snapshot;
std::vector<std::unique_ptr<Job>> g_pool;  // [0, g_count) this frame's
std::vector<Job*> g_jobs;
std::vector<const Known*> g_job_known;
size_t g_count = 0;
std::vector<Known> g_last, g_now;
uint32_t g_view = 0;  // the view of the last kick, 0 once its scene is drawn
uint64_t g_helper_ns = 0;  // the helper's work since the last kick
uint64_t g_changes = 0;    // between resting and working, since the start
std::vector<uint32_t>* g_record = nullptr;  // the list the render thread makes itself: the links it opens

struct Compare {
  Job* job = nullptr;
  bool pieces = false;
} g_compare;

bool Checking() {
  static const bool check = REXCVAR_GET(me3_static_helper_check);
  return check;
}
bool On() {
  static const bool on = (REXCVAR_GET(me3_static_helper) || Checking()) && !REXCVAR_GET(me3_static_ahead_check);
  return on;
}

// What share of the time since the last call the calling thread was not running, in ms; -1 the first time.
double IdleMs() {
  static Clock::time_point last;
  static double last_busy = 0.0;
  const auto now = Clock::now();
#if REX_PLATFORM_SWITCH
  u64 ticks = 0;
  if (R_FAILED(svcGetInfo(&ticks, InfoType_ThreadTickCount, CUR_THREAD_HANDLE, UINT64_MAX))) return -1.0;
  const double busy = double(armTicksToNs(ticks)) / 1e6;
#elif defined(_WIN32)
  // Thread times come in steps of 15.6 ms on Windows; a thread's cycles count at the rate of the time stamp counter.
  static uint64_t last_stamp = 0;
  static double sum = 0.0;
  static uint64_t last_cycles = 0;
  ULONG64 cycles = 0;
  if (!QueryThreadCycleTime(GetCurrentThread(), &cycles)) return -1.0;
  const uint64_t stamp = __rdtsc();
  if (last_stamp && stamp > last_stamp) sum += double(cycles - last_cycles) / double(stamp - last_stamp) * double(Ns(now - last)) / 1e6;
  last_stamp = stamp;
  last_cycles = cycles;
  const double busy = sum;
#else
  timespec t{};
  clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
  const double busy = double(t.tv_sec) * 1e3 + double(t.tv_nsec) / 1e6;
#endif
  const double idle = last == Clock::time_point{} ? -1.0 : double(Ns(now - last)) / 1e6 - (busy - last_busy);
  last = now;
  last_busy = busy;
  return idle;
}

// me3_static_helper_rest_ms: no jobs this frame. Asked at every kick, decided once a frame.
bool Rests(uint64_t helper_ns) {
  static RestGate gate;
  static uint64_t last_frame = 0, helper_since = 0;
  static double frames_seen = 0.0;
  static bool rest = false;
  helper_since += helper_ns;
  const double spare = REXCVAR_GET(me3_static_helper_rest_ms);
  const uint64_t frame = g_sa2_game_frames.load(std::memory_order_relaxed);
  if (frame != last_frame) {
    const double frames = double(frame - last_frame), idle = IdleMs();
    last_frame = frame;
    frames_seen += 1.0;
    if (idle >= 0.0) rest = gate.Frame(idle / frames, double(std::exchange(helper_since, 0)) / 1e6 / frames, spare);
    g_s.idle_ms += std::max(idle, 0.0);
  }
  if (spare < 0.0) return uint64_t(frames_seen / -spare) & 1;
  const bool rests = spare > 0.0 && rest && banjo::renut_gpu::Me3AbTargetOn(281);
  g_changes = gate.changes();
  return rests;
}

std::string Places(const std::map<uint32_t, uint64_t>& places) {
  std::vector<std::pair<uint64_t, uint32_t>> worst;
  for (const auto& [at, n] : places) worst.push_back({n, at});
  std::sort(worst.rbegin(), worst.rend());
  std::string line;
  for (size_t i = 0; i < worst.size() && i < 12; ++i) line += fmt::format(" +{:04X}:{}", worst[i].second, worst[i].first);
  return line.empty() ? " -" : line;
}

void Report() {
  Stats& s = g_s;
  const auto now = Clock::now();
  if (s.since == Clock::time_point{}) {
    s.since = now;
    return;
  }
  if (now - s.since < std::chrono::seconds(10)) return;
  const double f = double(std::max<uint64_t>(s.frames, 1));
  const auto us = [&](uint64_t ns) { return double(ns) / 1000.0 / f; };
  const auto waits = renut::gpu::TakeOpenLinkDrawsWaits();
  REXLOG_INFO("[static-helper] {} frames; a frame: {:.1f} lists let go, {:.1f} taken, {:.1f} links, {:.1f} draws, left to the game's code {:.1f} links with "
              "{:.1f} meshes; helper {:.1f} us reading, {:.1f} us making draws; render thread: kick {:.1f} us (of it {:.1f} materials {:.1f} us), at the lists "
              "{:.1f} us (of it waiting {:.1f}, the game's code {:.1f}), at the end {:.1f} us; Renut's thread waited at {} of {} items, {:.1f} us a frame",
              s.frames, double(s.jobs) / f, double(s.taken) / f, double(s.links) / f, double(s.draws) / f, double(s.left_links) / f,
              double(s.left_meshes) / f, us(s.helper_read_ns), us(s.helper_fill_ns), us(s.kick_ns), double(s.evaluated) / f, us(s.evaluate_ns),
              us(s.take_ns), us(s.read_wait_ns), us(s.left_ns), us(s.finish_ns), waits.waited, waits.items, us(waits.ns));
  REXLOG_INFO("[static-helper] not the helper's: not foreseen {}, taken back {}, not queued {}, light gone {}, outside the scene {}, depth offset {}, reversed "
              "depth {}, mask in use {}, mask texture {}, small-light cut {}, device{}", s.not_foreseen, s.taken_back, s.not_queued, s.light_gone,
              s.not_in_scene, s.late[0], s.late[1], s.late[2], s.late[3], s.cut, Places(s.guards));
  REXLOG_INFO("[static-helper] rested in {} of {} frames; UE3's render thread idle {:.1f} ms a frame; {} changes since the start", s.rested, s.frames,
              s.idle_ms / f, g_changes);
  if (Checking())
    REXLOG_INFO("[static-helper] check: {} lists the same ({} draws); {} lists with {} other draws; other length {}; not compared: sent in pieces {}, with "
                "links left to the game {}; places{}", s.same, s.same_draws, s.other, s.other_draws, s.length, s.pieces, s.with_left, Places(s.places));
  s = {};
  s.since = now;
}

// ---- the check ----
void CompareEnd(const LinkDraws* real) {
  Job* job = std::exchange(g_compare.job, nullptr);
  g_ahead.compare = nullptr;
  if (!job) return;
  const size_t n = real ? real->draws.size() : 0;
  if (std::exchange(g_compare.pieces, false)) {
    ++g_s.pieces;
  } else if (n != job->draws || (n && n != job->out->draws.size())) {
    ++g_s.length;
  } else if (!n) {
    ++g_s.same;
  } else if (const uint64_t other = AheadDifferent(*job->out, *real, g_s.places)) {
    ++g_s.other;
    g_s.other_draws += other;
  } else {
    ++g_s.same;
    g_s.same_draws += n;
  }
}
void OnCompare(const LinkDraws& real, bool last) {
  if (last) CompareEnd(&real);
  else if (!real.draws.empty()) g_compare.pieces = true;
}

// ---- the lists ----
// Bits of the device a list keeps as they are: the job has a frame ago's. 0: the same, else where they differ.
uint32_t GuardDiffers(const uint8_t* base, const Job& job, uint32_t device) {
  static uint8_t then[kTo];
  job.bits.To(then);
  const uint8_t* const real = base + device;
  const auto differs = [&](uint32_t at, uint32_t bits) { return ((L32(then, at) ^ L32(real, at)) & bits) != 0; };
  if (differs(kModeControl, ~0x1FFFu)) return kModeControl;
  if (job.which == kPrepassList) return 0;
  if (std::memcmp(then + 0x2A70, real + 0x2A70, 0x2AA4 - 0x2A70) != 0) return 0x2A70;  // the samplers' limits
  if (std::memcmp(then + 0x302C, real + 0x302C, 0x3060 - 0x302C) != 0) return 0x302C;
  for (uint32_t slot = 0; slot < kSamplers; ++slot) {  // what PutTexture leaves of a texture's fetch constant
    const uint32_t at = kFrom + 24 * slot;
    if (differs(at + 4, 0x800u) || differs(at + 12, Bits(1, 3)) || differs(at + 16, Bits(0, 9)) || differs(at + 20, 0x1E7u)) return at;
  }
  if (job.which == kSunList) {
    for (uint32_t at = 0x2790; at < 0x27A0; at += 4)
      if (differs(at, ~0u)) return at;
    return 0;
  }
  if (differs(0x2FE0, ~0u)) return 0x2FE0;
  if (differs(0x2FE4, ~Bits(0, 1))) return 0x2FE4;
  if (differs(0x293C, ~0xFu)) return 0x293C;
  if ((L32(then, 0x31F8) != 0) != (L32(real, 0x31F8) != 0)) return 0x31F8;
  if (differs(0x2884, ~0u)) return 0x2884;
  return 0;
}

bool LightAlive(const uint8_t* base, uint32_t scene, uint32_t light) {
  const uint32_t data = L32(base, scene + kSceneLights), count = L32(base, scene + kSceneLights + 4);
  if (!light || !data || count > 0x10000) return false;
  for (uint32_t i = 0; i < count; ++i)  // the light itself may be gone, so not by its index
    if (L32(base, data + 0x40 * i) == light) return L32(base, light + kLightId) == i;
  return false;
}

Job& NewJob() {
  if (g_count == g_pool.size()) g_pool.push_back(std::make_unique<Job>());
  Job& job = *g_pool[g_count++];
  job.state.store(me3_static_job::kWaiting, std::memory_order_relaxed);
  job.dropped.store(false, std::memory_order_relaxed);
  job.wanted.store(false, std::memory_order_relaxed);
  job.filled.store(false, std::memory_order_relaxed);
  job.draws = 0;
  job.visible_meshes = job.small = 0;
  job.opened.clear();
  job.left.clear();
  job.left_meshes.clear();
  job.stamps.clear();
  job.evaluated.clear();
  job.out = renut::gpu::TakeLinkDraws();
  job.out->open.store(1, std::memory_order_relaxed);
  return job;
}

// The materials of the links a list opened a frame ago, evaluated for this frame: the helper takes only these.
void Materials(PPCContext& ctx, uint8_t* base, const Known& known, Job& job) {
  uint32_t most = 0;
  for (const uint32_t index : known.opened) most = std::max(most, index + 1);
  if (!most) return;
  static std::vector<uint8_t> wanted;
  wanted.assign(most, 0);
  for (const uint32_t index : known.opened) wanted[index] = 1;
  job.evaluated.assign(most, 0);
  const uint32_t order = L32(base, job.list), links = L32(base, job.list + 0xC);
  const int32_t count = int32_t(L32(base, job.list + 4));
  for (int32_t i = 0; i < count; ++i) {
    const uint32_t index = L32(base, order + 4 * uint32_t(i));
    if (index >= most || !wanted[index]) continue;
    const uint32_t policy = links + index * 0x60 + 0x18, proxy = L32(base, policy + 8);
    const uint32_t s = L32(base, policy + (job.which == kSunList ? 0x1C : 0x14)), p = L32(base, policy + (job.which == kSunList ? 0x20 : 0x18));
    if ((L32(base, policy + 0xC) & 0x20000000u) || !proxy || !s || !p || !(L32(base, s + 0x10) >> 31) || !(L32(base, p + 0x10) >> 31)) continue;
    Material(ctx, base, proxy);
    g_s.evaluated += Evaluate(ctx, base, proxy, s, false);
    g_s.evaluated += Evaluate(ctx, base, proxy, p, true);
    job.evaluated[index] = 1;
  }
}

void Finish(uint8_t* base) {
  CompareEnd(nullptr);
  g_view = 0;
  g_record = nullptr;
  if (!g_count) return;
  const auto start = Clock::now();
  for (size_t i = 0; i < g_count; ++i) g_jobs[i]->dropped.store(true, std::memory_order_relaxed);  // 'wanted' ones are filled all the same
  T().WaitIdle();
  g_helper_ns += T().read_ns + T().fill_ns;
  g_s.helper_read_ns += std::exchange(T().read_ns, 0);
  g_s.helper_fill_ns += std::exchange(T().fill_ns, 0);
  const uint32_t device = L32(base, kDevicePtr), fence = device ? L32(base, device + kFenceTag) : 0;
  for (size_t i = 0; i < g_count; ++i) {
    Job& job = *g_jobs[i];
    if (job.wanted.load(std::memory_order_relaxed)) {
      for (const uint32_t resource : job.stamps) S32(base, resource + 8, fence);
    } else {
      renut::gpu::GiveBackLinkDraws(job.out);
    }
    job.out = nullptr;
  }
  g_count = 0;
  g_s.finish_ns += Ns(Clock::now() - start);
}

}  // namespace

void HelperKick(PPCContext& ctx, uint8_t* base, uint32_t view, uint32_t scene) {
  if (!On()) return;
  Finish(base);  // a scene that was not drawn to its end
  Report();
  const auto start = Clock::now();
  if (Checking()) g_ahead.whole = true;
  ++g_s.frames;
  g_last.swap(g_now);
  g_now.clear();
  static uint32_t last_scene = 0;
  if (last_scene != scene) g_last.clear();  // the lists of a scene that is gone
  last_scene = scene;
  g_view = view;
  const bool rests = Rests(std::exchange(g_helper_ns, 0));
  g_s.rested += rests;
  const uint32_t device = L32(base, kDevicePtr);
  if (rests || g_last.empty() || !device || !L32(base, device + kFenceTag) || L32(base, kInstances) > 1 || !renut::gpu::DrawBatchesPossible() ||
      !banjo::renut_gpu::Me3AbTargetOn(247) || !T().Started())
    return;
  Snapshot& s = g_snapshot;
  std::memcpy(s.device + kFrom, base + device + kFrom, kTo - kFrom);
  std::memcpy(s.view, base + view, kViewBytes);
  s.device_at = device;
  s.view_at = view;
  const uint32_t samplers = L32(base, kSamplersPtr);
  s.samplers_at = samplers ? L32(base, samplers) : 0;
  s.sampler_bytes = s.samplers_at ? std::min(L32(base, samplers + 4), kSamplers) * 12 : 0;
  if (s.sampler_bytes) std::memcpy(s.samplers, base + s.samplers_at, s.sampler_bytes);

  std::stable_sort(g_last.begin(), g_last.end(), [](const Known& a, const Known& b) { return a.which < b.which; });
  g_jobs.clear();
  g_job_known.clear();
  size_t prepass = 0;
  for (size_t i = 0; i < g_last.size(); ++i) {
    const Known& k = g_last[i];
    if (std::any_of(g_last.begin(), g_last.begin() + ptrdiff_t(i), [&](const Known& o) { return o.Same(k); })) continue;
    if (k.which == kSunList ? !LightAlive(base, scene, k.light) : k.list - scene >= kSceneBytes) {
      ++(k.which == kSunList ? g_s.light_gone : g_s.not_in_scene);
      continue;
    }
    if (int32_t(L32(base, k.list + 4)) <= 0) continue;
    Job& job = NewJob();
    job.which = k.which;
    job.kind = k.kind;
    job.list = k.list;
    job.view = view;
    job.visible = view + k.visible;
    std::copy(std::begin(k.late), std::end(k.late), job.late);
    job.bits = k.bits;
    job.cut = k.cut;
    job.factor = k.factor;
    job.max_radius = k.max_radius;
    g_jobs.push_back(&job);
    g_job_known.push_back(&k);
    prepass += k.which == kPrepassList;
  }
  g_s.jobs += g_count;
  if (!g_count) return;
  const PPCContext saved = ctx;
  ctx.fpscr.disableFlushMode();
  T().Begin(base, &g_snapshot, ctx.fpscr.csr);
  if (prepass) T().Release(g_jobs.data(), prepass);
  if (prepass < g_count) {
    const auto materials = Clock::now();
    ctx.r1.u32 = (saved.r1.u32 - 0x400) & ~15u;
    S32(base, ctx.r1.u32, saved.r1.u32);
    g.view = view;
    for (size_t i = prepass; i < g_count; ++i) Materials(ctx, base, *g_job_known[i], *g_jobs[i]);
    g_s.evaluate_ns += Ns(Clock::now() - materials);
    T().Release(g_jobs.data(), g_count);
  }
  ctx = saved;
  g_s.kick_ns += Ns(Clock::now() - start);
}

void HelperOpened(uint32_t link_index) {
  if (g_record) g_record->push_back(link_index);
}

void HelperReadsDone() {
  if (g_count) T().WaitRead();
}

bool HelperTake(PPCContext& ctx, uint8_t* base, int which, int kind, uint32_t list, uint32_t view, uint32_t visible, const HelperGame& game,
                bool& drawn) {
  g_record = nullptr;
  if (!g_view || view != g_view || int32_t(L32(base, list + 4)) <= 0) return false;
  if (g_compare.job) CompareEnd(nullptr);  // the last list drew nothing
  const auto start = Clock::now();
  Known& now = g_now.emplace_back();
  now.which = which;
  now.kind = kind;
  now.list = list;
  now.visible = visible - view;
  for (int i = 0; i < 4; ++i) now.late[i] = L32(base, kLateAt[i]);
  now.bits.From(base + g.device);
  me3::SmallLights& small = me3::g_small_lights;
  if (which == kSunList) {
    now.light = small.light;
    now.cut = small.ours;
    now.factor = small.factor;
    now.max_radius = small.max_radius;
  }
  g_record = &now.opened;
  if (!g_count) return false;

  Stats& s = g_s;
  Job* found = nullptr;
  for (size_t i = 0; i < g_count && !found; ++i) {
    Job& j = *g_jobs[i];
    if (j.which == which && j.kind == kind && j.list == list && j.visible == visible && !j.dropped.load(std::memory_order_relaxed) &&
        !j.wanted.load(std::memory_order_relaxed))
      found = &j;
  }
  if (!found) {
    ++s.not_foreseen;
    return false;
  }
  Job& job = *found;
  const auto drop = [&](uint64_t& why) {
    ++why;
    job.dropped.store(true, std::memory_order_relaxed);
    s.take_ns += Ns(Clock::now() - start);
    return false;
  };
  for (int i = 0; i < (which == kSunList ? 4 : 2); ++i)
    if (job.late[i] != now.late[i]) return drop(s.late[i]);
  if (job.cut != now.cut || (job.cut && (job.factor != now.factor || job.max_radius != now.max_radius))) return drop(s.cut);
  const uint32_t device = g.device;
  if (device != g_snapshot.device_at) return drop(s.guards[0]);
  if (const uint32_t at = GuardDiffers(base, job, device)) return drop(s.guards[at]);

  const auto read = [&] { return job.state.load(std::memory_order_acquire) == me3_static_job::kRead; };
  if (!read()) {
    const auto wait = Clock::now();
    if (!Checking())
      while (job.state.load(std::memory_order_acquire) == me3_static_job::kWaiting) {
        if (Ns(Clock::now() - wait) > 300'000) {  // it has not come to it: faster to make the list here
          uint32_t waiting = me3_static_job::kWaiting;
          if (job.state.compare_exchange_strong(waiting, me3_static_job::kTaken, std::memory_order_acq_rel)) {
            s.read_wait_ns += Ns(Clock::now() - wait);
            return drop(s.taken_back);
          }
          break;
        }
        std::this_thread::yield();
      }
    T().Wait(read);
    s.read_wait_ns += Ns(Clock::now() - wait);
  }

  if (Checking()) {
    if (!job.left.empty()) {
      return drop(s.with_left);
    }
    if (job.draws) T().Wait([&] { return job.filled.load(std::memory_order_acquire); });
    g_compare = {&job, false};
    g_ahead.compare = OnCompare;
    return false;
  }

  if (job.draws || !job.left.empty()) DropIndices(base);
  if (job.draws) {
    if (!renut::gpu::QueueOpenLinkDraws(device, job.out, job.first)) return drop(s.not_queued);
    job.wanted.store(true, std::memory_order_relaxed);
    g_me2_draws_total.fetch_add(job.draws, std::memory_order_relaxed);
  } else {
    job.dropped.store(true, std::memory_order_relaxed);
  }
  if (!job.left.empty()) {
    const auto left = Clock::now();
    const uint32_t sp = ctx.r1.u32;
    ctx.r1.u32 = sp - game.frame;
    S32(base, ctx.r1.u32, sp);
    for (const auto& l : job.left) {
      game.setup(ctx, base, l.link);
      for (uint32_t i = 0; i < l.count; ++i) {
        const auto& m = job.left_meshes[l.first + i];
        game.mesh(ctx, base, l.link, m.mesh, m.element, 0);
        if (l.two_passes) game.mesh(ctx, base, l.link, m.mesh, m.element, 1);
      }
    }
    ctx.r1.u32 = sp;
    s.left_links += job.left.size();
    s.left_meshes += job.left_meshes.size();
    s.left_ns += Ns(Clock::now() - left);
  }
  if (which == kSunList) {
    small.visible += job.visible_meshes;
    small.left += job.small;
  }
  ++s.taken;
  s.links += job.opened.size();
  s.draws += job.draws;
  now.opened.swap(job.opened);
  g_record = nullptr;
  drawn = job.draws || !job.left.empty();
  s.take_ns += Ns(Clock::now() - start);
  return true;
}

void HelperFinish(uint8_t* base) {
  if (On()) Finish(base);
}

// sub_82A0C0D8: FSceneRenderer::Render (r3 the renderer: views at +0x50, how many at +0x54). Its caller deletes the renderer and the views.
}  // namespace me3_static

REX_HOOK_RAW(sub_82A0C0D8) {
  const uint32_t renderer = ctx.r3.u32;
  __imp__sub_82A0C0D8(ctx, base);
  using namespace me3_static;
  if (!g_view) return;
  const uint32_t views = L32(base, renderer + 0x50), count = L32(base, renderer + 0x54);
  if (g_view >= views && (g_view - views) / 0xFE0u < count) HelperFinish(base);
}
