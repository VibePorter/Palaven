// Mass Effect 3 - particle effects updated on two cores (2026-12-23, me3_particles_parallel, A/B 244).
//
// The game's world tick (sub_82770E38) updates every effect on the game thread, one after the other, between the updates
// of the actors: sub_82A6E980 (UParticleSystemComponent::Tick) = a head (time, moves with its owner), two loops over the
// effect's emitters (nearly all of the time), and a tail (finished?, bounds, registration for the renderer).
// Here the head runs where the game runs it, and the loops and the tail wait until the actors are done (entry of
// sub_82770BC0): then a helper thread and the game thread share the loops, and the game thread runs the tails in the
// game's order. No other game code runs while the helper works.
//
// A memory recording on PC (work/me3_perf_map/object_tick_1223.md) showed what the loops share: one random seed
// (83AF31C0; both threads use it without a lock, two effects can draw the same number), the allocator (locked), and a
// flag in the shared template that is always written with the same value. Only effects whose emitter class and module
// methods were seen in that recording are taken; every other effect runs in place, as the game does it. Sounds are started
// by the game thread (IsEffectSound).
//
// me3_particles_parallel_pack (A/B 245) does the same for the next step of the world tick, sub_82A2FB90: every changed
// effect is packed for the render thread (sub_82A6DD80) and handed over by a render command. The packing is done ahead,
// on both cores; the game then finds the packed data and queues its commands itself, in its own order. An effect whose
// packing would queue commands of its own (both of its buffers in use; old data to be deleted) is left to the game.
//
// 2026-12-24: one call to wake the helper cost the game thread ~0.4 ms a frame in B89's fights (work/me3_perf_map/wakes_1224.md). The
// helper ranks above the game's threads and may run on core 3, where the game thread is at times: it then took the game thread's core and
// did the work in its place. me3_particles_second_helper (A/B 278) wakes one of two helpers, the one that can not run where the game
// thread is; me3_particles_alone_us (A/B 279) wakes nobody for a small batch.
#include "../generated/default/sa2_pch.h"

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xthread.h>

#include <fmt/format.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "me3_helper_cores.h"
#include "../generated/default/me3_particle_tick.inc"  // tools/me3/split_particle_tick.py
#include "me3_particles_parallel.h"

REXCVAR_DEFINE_BOOL(me3_particles_parallel, false, "ME3",
                    "Update particle effects on two cores, after the actors (A/B 244)");
REXCVAR_DEFINE_BOOL(me3_particles_parallel_pack, false, "ME3",
                    "Pack the changed particle effects for the renderer on two cores (A/B 245)");
REXCVAR_DEFINE_STRING(me3_particles_parallel_cores, "A:3", "ME3",
                      "Switch, me3_particles_parallel: the helper's cores, \"MASK[:PREFERRED]\" in hex; not core 0 (UE3's render thread) "
                      "nor 2 (the game thread, which works beside it). Empty = any")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_particles_second_helper, false, "ME3",
                    "me3_particles_parallel: a second helper with cores of its own; the game thread wakes the one that can not run on "
                    "the core it is on itself, so that the helper never takes its core (A/B 278)");
REXCVAR_DEFINE_STRING(me3_particles_second_cores, "6:2", "ME3",
                      "Switch, me3_particles_second_helper: its cores, like me3_particles_parallel_cores")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(me3_particles_alone_us, 0, "ME3",
                     "me3_particles_parallel: a batch that took less than this many microseconds in all lately is done by the game "
                     "thread alone, waking a helper costs more than it saves (0 = always wake; A/B 279)");
REXCVAR_DEFINE_INT32(me3_particles_parallel_log, 0, "ME3",
                     "Diagnostic: 1 = log what me3_particles_parallel did every 10 s; 2 = the same with the helper idle "
                     "(all on the game thread)");
REXCVAR_DEFINE_BOOL(me3_particles_check_cache, false, "ME3",
                    "me3_particles_parallel: ask only for effects that have something to do whether they may leave the game thread, "
                    "and remember the answer for each part of an effect's template instead of reading all its modules (A/B 256)");
REXCVAR_DEFINE_BOOL(me3_particles_check_verify, false, "ME3",
                    "Diagnostic, me3_particles_check_cache: read the modules as well and count different answers");

REX_EXTERN(__imp__sub_82774338);
REX_EXTERN(__imp__sub_82770BC0);
REX_EXTERN(__imp__sub_82A6E980);
REX_EXTERN(__imp__sub_82A42E80);
REX_EXTERN(__imp__sub_82A45E68);
REX_EXTERN(__imp__sub_82A47198);
REX_EXTERN(__imp__sub_82A2FB90);
REX_EXTERN(__imp__sub_82A6DD80);
REX_EXTERN(__imp__sub_82ADCB80);
REX_EXTERN(__imp__sub_8257ACE0);
REX_EXTERN(__imp__sub_82C72990);
REX_EXTERN(__imp__sub_82C72BD0);

namespace banjo::renut_gpu {
bool Me3AbTargetOn(int target);  // 244, 245, 256, 278, 279
}

namespace {

using Clock = std::chrono::steady_clock;
uint64_t Ns(Clock::duration d) { return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(d).count()); }

uint32_t L32(const uint8_t* base, uint32_t a) {
  uint32_t v;
  std::memcpy(&v, base + a, 4);
  return __builtin_bswap32(v);
}
uint32_t L16(const uint8_t* base, uint32_t a) {
  uint16_t v;
  std::memcpy(&v, base + a, 2);
  return __builtin_bswap16(v);
}

// ---------------------------------------------------------------------------------------------------------------------
// Which effects may leave the game thread.

// Emitter vtables. 82308310 and 823083E0 are sprites: one update, they differ only in what they pack for the renderer.
constexpr uint32_t kSpriteEmitter = 0x82308310, kSpriteEmitter2 = 0x823083E0, kMeshEmitter = 0x823084B0;

// Module methods seen in the recordings without touching anything of the game (ptrace/methods.py), and 82A7AA88 by reading
// it (it only sets the new particle's rotation). Sorted.
constexpr uint32_t kMethods[] = {
    0x825275A0, 0x8266B7E0, 0x82A4A2D0, 0x82A4A8E8, 0x82A4AA48, 0x82A4ABD8, 0x82A4ADF0, 0x82A78D48, 0x82A79220, 0x82A79728, 0x82A79A28, 0x82A7A0B0, 0x82A7A828, 0x82A7A950, 0x82A7AA88,
    0x82A7AB30, 0x82A7ABF0, 0x82A7AC60, 0x82A7AE70, 0x82A7B4A8, 0x82A7B5F0, 0x82A7B878, 0x82A7BCC0, 0x82A7BEF0,
    0x82A7C258, 0x82A7D1C0, 0x82A7D288, 0x82A7D4C0, 0x82A7D768, 0x82A7D9C0, 0x82A7E1B8, 0x82A83330, 0x82A83678,
    0x82A83700, 0x82A83E88, 0x82A84380, 0x82A84448, 0x82A84E78, 0x82A84F60, 0x82A85528, 0x82BC9D08};
bool Known(uint32_t method) { return std::binary_search(std::begin(kMethods), std::end(kMethods), method); }

// The virtual methods the emitters call on modules, one bit each; Methods() = those of a class that are known. Vtables are
// constant, so an answer holds for the session.
enum Method { kSpawn = 1, kUpdate = 2, kFinalUpdate = 4, kRate = 8, kBurst = 16, kTypeSpawn = 32 };

int Methods(const uint8_t* base, uint32_t vtable) {
  struct Entry {
    uint32_t vtable;
    int methods;
  };
  static Entry cache[256];  // game thread only
  Entry& e = cache[(vtable >> 2) * 0x9E3779B1u >> 24];
  if (e.vtable == vtable) return e.methods;
  const auto known = [&](uint32_t slot) { return Known(L32(base, vtable + slot)); };
  int methods = 0;
  if (vtable >= 0x82000000u && vtable < 0x82440000u) {
    if (known(0x154)) methods |= kSpawn;
    if (known(0x158)) methods |= kUpdate;
    if (known(0x15C)) methods |= kFinalUpdate;
    if (known(0x1BC) && known(0x1C0)) methods |= kRate;
    if (known(0x1B8)) methods |= kBurst;
    if (known(0x1C4)) methods |= kTypeSpawn;
  }
  e = {vtable, methods};
  return methods;
}

// What an emitter calls on a module of a list depends on its flags (+0x3C): enabled, has an update, has a final update.
int Called(const uint8_t* base, uint32_t module, int methods) {
  const uint32_t flags = L32(base, module + 0x3C);
  if (!(flags & 0x02000000u)) return 0;
  if (!(flags & 0x40000000u)) methods &= ~kUpdate;
  if (!(flags & 0x20000000u)) methods &= ~kFinalUpdate;
  return methods;
}

// The module that plays a sound (spawn 82C72990, update 82C72BD0) looks up and starts sound objects of the world, so its
// calls are the game thread's. With one sound for the whole effect (+0x58 bit 1 clear) they read the emitter's time and
// its component, no particle: the shared part notes them and the game thread makes them before the effect's tail.
bool IsEffectSound(const uint8_t* base, uint32_t module, uint32_t vtable) {
  return vtable == 0x8236F6B0u && !(L32(base, module + 0x58) & 0x40000000u);
}

enum Why { kOk, kEmitterClass, kModule, kEvents, kOdd, kReasons };

struct Unknown {
  uint32_t what, vtable;
};
Unknown g_unknown[64];
uint32_t g_unknown_count;
uint64_t g_refused;  // by the last Check(): one bit per entry of g_unknown
void NoteUnknown(uint32_t what, uint32_t vtable) {
  for (uint32_t i = 0; i < g_unknown_count; ++i) {
    if (g_unknown[i].what == what && g_unknown[i].vtable == vtable) {
      g_refused |= 1ull << i;
      return;
    }
  }
  if (g_unknown_count == std::size(g_unknown)) return;
  g_refused |= 1ull << g_unknown_count;
  g_unknown[g_unknown_count++] = {what, vtable};
  REXLOG_INFO("[particles] stays on the game thread: {} {:08X}", what ? "module list +" + std::to_string(what) + ", class" : "emitter class",
              vtable);
}

// The modules of one LOD level of an emitter (a part of the effect's template, shared by all its instances).
Why CheckLevel(const uint8_t* base, uint32_t level) {
  if (L32(base, level + 0x70)) return kEvents;  // modules that handle events
  Why why = kOk;  // goes on after an unknown module, so that the log names them all
  static constexpr struct {
    uint32_t list;
    int methods;
  } kLists[] = {{0x3C, kRate}, {0x48, kSpawn}, {0x54, kUpdate | kFinalUpdate}, {0x78, kBurst}};
  for (const auto& l : kLists) {
    const uint32_t modules = L32(base, level + l.list), n = L32(base, level + l.list + 4);
    if (n > 256) return kOdd;
    for (uint32_t m = 0; m < n; ++m) {
      const uint32_t module = L32(base, modules + 4 * m);
      if (!module) continue;
      const uint32_t v = L32(base, module);
      if (Called(base, module, l.methods) & ~Methods(base, v)) {
        if (IsEffectSound(base, module, v)) continue;
        NoteUnknown(l.list, v);
        why = kModule;
      }
    }
  }
  if (const uint32_t type_data = L32(base, level + 0x10C)) {
    const uint32_t v = L32(base, type_data);
    const int called = kSpawn | kTypeSpawn | Called(base, type_data, kUpdate | kFinalUpdate);
    if (called & ~Methods(base, v)) {
      NoteUnknown(0x10C, v);
      why = kModule;
    }
  }
  return why;
}

struct CheckStats {
  uint64_t calls, ns, levels, read, different;
};
CheckStats g_check_stats;
uint32_t g_check_frame;  // counts world ticks
bool g_check_cache;      // me3_particles_check_cache, read once a tick

// CheckLevel()'s answer, remembered. It hangs on the level's module lists (compared here on every call) and on the classes
// and switches of the modules in them, which the game sets when it loads the effect. A level whose memory was given to
// another one differs in its lists; as a second guard every answer is made again after 32 to 63 ticks.
Why CachedLevel(const uint8_t* base, uint32_t level) {
  struct Entry {
    uint32_t level, until;
    uint8_t lists[0x48];  // +0x3C .. +0x83: the four module lists and the count of modules that handle events
    uint32_t type_data;
    Why why;
    uint64_t refused;
  };
  static Entry cache[2048];  // game thread only
  const uint32_t slot = (level >> 4) * 0x9E3779B1u >> 21;
  Entry& e = cache[slot];
  const uint32_t type_data = L32(base, level + 0x10C);
  ++g_check_stats.levels;
  if (e.level == level && int32_t(e.until - g_check_frame) > 0 && e.type_data == type_data &&
      !std::memcmp(e.lists, base + level + 0x3C, sizeof e.lists)) {
    if (REXCVAR_GET(me3_particles_check_verify)) {
      const uint64_t before = g_refused;
      g_refused = 0;
      const Why now = CheckLevel(base, level);
      if (now != e.why || g_refused != e.refused) {
        if (!g_check_stats.different++) REXLOG_WARN("[particles] level {:08X}: remembered {}, now {}", level, int(e.why), int(now));
      }
      g_refused = before;
    }
    g_refused |= e.refused;
    return e.why;
  }
  ++g_check_stats.read;
  const uint64_t before = g_refused;
  g_refused = 0;
  const Why why = CheckLevel(base, level);
  e.level = level;
  e.until = g_check_frame + 32 + (slot & 31);
  std::memcpy(e.lists, base + level + 0x3C, sizeof e.lists);
  e.type_data = type_data;
  e.why = why;
  e.refused = g_refused;
  g_refused |= before;
  return why;
}

// cost: a rough weight (live particles), to hand out the big effects first.
Why CheckEffect(const uint8_t* base, uint32_t component, uint32_t& cost) {
  const uint32_t list = L32(base, component + 0x1F0), count = L32(base, component + 0x1F4);
  if (!list || !count || count > 256) return kOdd;
  cost = 0;
  g_refused = 0;
  Why why = kOk;
  uint32_t last = 0;
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t emitter = L32(base, list + 4 * i);
    if (!emitter || !L32(base, emitter + 0x5C)) continue;
    const uint32_t level = L32(base, emitter + 0x64);
    if (!level || !(L32(base, level + 0x130) & 0x80000000u)) continue;
    const uint32_t vtable = L32(base, emitter);
    if (vtable != kSpriteEmitter && vtable != kSpriteEmitter2 && vtable != kMeshEmitter) {
      NoteUnknown(0, vtable);
      return kEmitterClass;
    }
    cost += 8 + L16(base, emitter + 0xB2);
    if (level == last) continue;
    last = level;
    const Why w = g_check_cache ? CachedLevel(base, level) : CheckLevel(base, level);
    if (w == kEvents || w == kOdd) return w;
    if (w != kOk) why = w;
  }
  return why;
}

Why Check(const uint8_t* base, uint32_t component, uint32_t& cost) {
  if (!REXCVAR_GET(me3_particles_parallel_log)) return CheckEffect(base, component, cost);
  const auto start = Clock::now();
  const Why why = CheckEffect(base, component, cost);
  g_check_stats.ns += Ns(Clock::now() - start);
  ++g_check_stats.calls;
  return why;
}

// ---------------------------------------------------------------------------------------------------------------------
// The two emitter loops of sub_82A6E980 (82A6ED78..82A6EEA8).

void Emitters(PPCContext& ctx, uint8_t* base, uint32_t component, double step) {
  const uint32_t sp = ctx.r1.u32;
  ctx.r1.u64 = (sp - 0x100u) & ~15u;
  REX_STORE_U32(ctx.r1.u32, sp);
  for (int pass = 0; pass < 2; ++pass) {
    for (uint32_t i = 0; int32_t(i) < int32_t(L32(base, component + 0x1F4)); ++i) {
      const uint32_t emitter = L32(base, L32(base, component + 0x1F0) + 4 * i);
      if (!emitter || !L32(base, emitter + 0x5C)) continue;
      const uint32_t level = L32(base, emitter + 0x64);
      if (!level || !(L32(base, level + 0x130) & 0x80000000u)) continue;
      const uint32_t target = L32(base, L32(base, emitter) + (pass ? 0xB4 : 0x1C));
      ctx.r3.u64 = emitter;
      ctx.f1.f64 = step;
      ctx.fpscr.disableFlushMode();
      ctx.r5.u64 = (L32(base, component + 0x2C0) >> 29) & 1;
      if (target == 0x82A42E80u)
        __imp__sub_82A42E80(ctx, base);
      else if (target == 0x82A45E68u)
        __imp__sub_82A45E68(ctx, base);
      else if (target == 0x82A47198u)
        __imp__sub_82A47198(ctx, base);
      else
        REX_CALL_INDIRECT_FUNC(target);
    }
  }
  ctx.r1.u64 = sp;
}

// ---------------------------------------------------------------------------------------------------------------------
// The helpers.

thread_local bool t_in_job;  // on every thread while they share work

struct SoundCall {
  uint32_t effect;  // index in g_waiting
  uint32_t module, emitter, offset, time;
  double step;
  bool update;
};
std::vector<SoundCall> g_sounds[3];  // noted by the game thread, by each helper
thread_local uint32_t t_effect;
thread_local std::vector<SoundCall>* t_sounds;

bool NoteSound(const PPCContext& ctx, const uint8_t* base, bool update) {
  if (!t_in_job || !t_sounds) return false;
  t_sounds->push_back({t_effect, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, L32(base, ctx.r4.u32 + 0x70), ctx.f1.f64, update});
  return true;
}

struct Job {
  me3::ParticleJob run;
  uint32_t a, b;
  double step;
  uint32_t cost;
};

enum JobKind { kUpdateJobs, kPackJobs, kOtherJobs, kJobKinds };

class Helper {
 public:
  // Runs every job once, on this thread and a helper; returns when all are done.
  void Run(PPCContext& ctx, uint8_t* base, std::vector<Job>& jobs, me3::ParallelTimes& times, bool alone, JobKind kind) {
    const auto start = Clock::now();
    std::sort(jobs.begin(), jobs.end(), [](const Job& x, const Job& y) { return x.cost > y.cost; });
    const uint32_t count = uint32_t(jobs.size());
    jobs_ = &jobs;
    base_ = base;
    fpscr_ = ctx.fpscr.csr;
    done_.store(0, std::memory_order_relaxed);
    helper_ns_.store(0, std::memory_order_relaxed);
    helper_jobs_.store(0, std::memory_order_relaxed);
    const int32_t least_us = REXCVAR_GET(me3_particles_alone_us);
    const bool small = least_us > 0 && usual_ns_[kind] && usual_ns_[kind] < uint64_t(least_us) * 1000 && banjo::renut_gpu::Me3AbTargetOn(279);
    times.small += small;
    alone = alone || small || count < 2;
    Worker* worker = alone ? nullptr : Pick();
    next_.store(uint64_t(count) << 32, std::memory_order_release);
    if (worker) {
      // A helper that was woken but has no core yet owns its mutex already (Horizon hands it over at the wake): only for one that
      // sleeps is the mutex taken. One that is awake looks at its batch number before it sleeps again.
      worker->batch.fetch_add(1, std::memory_order_seq_cst);
      if (worker->asleep.exchange(false, std::memory_order_seq_cst)) {
        { std::lock_guard lock(worker->mutex); }
        worker->wake.notify_one();
      }
      ++times.woken;
      times.second += worker == &workers_[1];
    }
    const uint32_t mine = Work(ctx);
    const auto finished = Clock::now();
    if (mine != count) {
      // The helper is on its last job.
      for (int spin = 0; spin < 2000 && done_.load(std::memory_order_acquire) != count; ++spin) Pause();
      if (done_.load(std::memory_order_acquire) != count) {
        std::unique_lock lock(mutex_);
        finished_.wait(lock, [&] { return done_.load(std::memory_order_acquire) == count; });
      }
    }
    const auto end = Clock::now();
    // A helper that wakes late finds nothing left.
    next_.store(0, std::memory_order_release);
    times.runs += 1;
    times.jobs += count;
    times.helper_jobs += helper_jobs_.load(std::memory_order_relaxed);
    times.game_ns += Ns(finished - start);
    times.wait_ns += Ns(end - finished);
    times.helper_ns += helper_ns_.load(std::memory_order_relaxed);
    // What a batch of this kind takes in all, smoothed; one long interruption of this thread counts as twice the usual at most.
    const uint64_t took = Ns(finished - start) + helper_ns_.load(std::memory_order_relaxed), usual = usual_ns_[kind];
    usual_ns_[kind] = usual ? (usual * 7 + std::min(took, usual * 2 + 1000)) / 8 : std::max<uint64_t>(took, 1);
  }

 private:
  static void Pause() {
#if defined(__x86_64__) || defined(_M_X64)
    __builtin_ia32_pause();
#else
    __asm__ volatile("yield");
#endif
  }

  struct Worker {
    rex::system::object_ref<rex::system::XHostThread> thread;
    bool failed = false;
    std::mutex mutex;
    std::condition_variable wake;
    std::atomic<uint64_t> batch{0};
    std::atomic<bool> asleep{false};  // set by the helper before its last look at `batch`, cleared by whoever wakes it
  };

  // The helper to wake: the first, or with me3_particles_second_helper the one that can not run on this thread's core.
  Worker* Pick() {
    if (REXCVAR_GET(me3_particles_second_helper) && banjo::renut_gpu::Me3AbTargetOn(278)) {
#if REX_PLATFORM_SWITCH
      static const Me3Cores first = Me3ParseCores(REXCVAR_GET(me3_particles_parallel_cores), unsigned(RexSwitchProcessCoreMask()));
      static const Me3Cores second = Me3ParseCores(REXCVAR_GET(me3_particles_second_cores), unsigned(RexSwitchProcessCoreMask()));
      const int which = Me3PickHelper(first, second, RexSwitchCurrentCore());
#else
      // The PC's threads have no fixed cores: by turns, so that both helpers are exercised.
      const int which = int(++turn_ & 1);
#endif
      if (which == 1 && Started(1)) return &workers_[1];
    }
    return Started(0) ? &workers_[0] : nullptr;
  }

  bool Started(int index) {
    Worker& w = workers_[index];
    if (w.thread) return true;
    if (w.failed) return false;
    auto* kernel = rex::system::kernel_state();
    if (!kernel) return false;
    w.thread = rex::system::object_ref<rex::system::XHostThread>(
        new rex::system::XHostThread(kernel, 256 * 1024, 0, [this, index]() { return Loop(index); }));
    w.thread->set_name(index ? "ME3 particles 2" : "ME3 particles");
    if (w.thread->Create() != 0) {
      REXLOG_WARN("[particles] helper thread {} could not be made; {} does the work", index + 1, index ? "the first" : "the game thread");
      w.thread.reset();
      w.failed = true;
      return false;
    }
    REXLOG_INFO("[particles] helper thread {} started", index + 1);
    return true;
  }

  int Loop(int index) {
    Worker& w = workers_[index];
    if (index)
      Me3HelperCores("ME3 particles 2", REXCVAR_GET(me3_particles_second_cores));
    else
      Me3HelperCores("ME3 particles", REXCVAR_GET(me3_particles_parallel_cores));
    PPCContext& ctx = *rex::system::XThread::GetCurrentThread()->thread_state()->context();
    ctx.fpscr.InitHost();
    uint64_t seen = 0;
    for (;;) {
      {
        std::unique_lock lock(w.mutex);
        // Marked before every sleep, not once: a game thread that was held up between its two steps in Run clears the mark late, for
        // a batch this helper has finished already. Its notify then brings the helper back here (found by work/wake_1224/helper_test).
        w.wake.wait(lock, [&] {
          w.asleep.store(true, std::memory_order_seq_cst);
          return w.batch.load(std::memory_order_seq_cst) != seen;
        });
        w.asleep.store(false, std::memory_order_seq_cst);
        seen = w.batch.load(std::memory_order_seq_cst);
      }
      Work(ctx, uint32_t(index) + 1);
    }
  }

  // `helper`: 0 = the game thread. A helper that woke late can join a later batch, beside the one that was woken for it.
  uint32_t Work(PPCContext& ctx, uint32_t helper = 0) {
    uint32_t mine = 0;
    for (;;) {
      // Count and next index in one word: an index taken late can not be read against another batch's count.
      const uint64_t ticket = next_.fetch_add(1, std::memory_order_acq_rel);
      const uint32_t index = uint32_t(ticket), count = uint32_t(ticket >> 32);
      if (index >= count) return mine;
      const Job& job = (*jobs_)[index];
      const auto start = helper ? Clock::now() : Clock::time_point{};
      if (helper && !mine) ctx.fpscr.restoreGuestBits(fpscr_);
      t_in_job = true;
      t_sounds = &g_sounds[helper];
      job.run(ctx, base_, job.a, job.b, job.step);
      t_in_job = false;
      ++mine;
      if (helper) {
        helper_ns_.fetch_add(Ns(Clock::now() - start), std::memory_order_relaxed);
        helper_jobs_.fetch_add(1, std::memory_order_relaxed);
      }
      if (done_.fetch_add(1, std::memory_order_acq_rel) + 1 == count && helper) {
        std::lock_guard lock(mutex_);
        finished_.notify_one();
      }
    }
  }

  Worker workers_[2];
  uint32_t turn_ = 0;
  uint64_t usual_ns_[kJobKinds] = {};  // game thread only
  std::mutex mutex_;
  std::condition_variable finished_;
  std::vector<Job>* jobs_ = nullptr;
  uint8_t* base_ = nullptr;
  uint32_t fpscr_ = 0;  // the game thread's rounding and flush bits
  std::atomic<uint64_t> next_{0};
  std::atomic<uint32_t> done_{0}, helper_jobs_{0};
  std::atomic<uint64_t> helper_ns_{0};
};
// Never destroyed: its thread waits in it until the process ends.
Helper& TheHelper() {
  static Helper* helper = new Helper;
  return *helper;
}

// ---------------------------------------------------------------------------------------------------------------------
// The game thread's side.

struct Waiting {
  uint32_t component;
  double step;
};

struct Stats {
  uint64_t frames, taken, in_place[kReasons], in_place_ns[kReasons], early, twice, gone, changed, sounds, head_ns, tail_ns;
  me3::ParallelTimes times;
  Clock::time_point since;
  std::map<uint64_t, std::pair<uint64_t, uint64_t>> refused;  // classes -> effects, ns (log on)
};

std::vector<Waiting> g_waiting;
std::vector<Job> g_jobs;
Stats g_stats;
thread_local bool t_open;    // between the start of the actors' updates and the join, on the game thread
thread_local int t_nested;  // inside an effect's own update (warm-up runs it many times)

void RunEmitters(PPCContext& ctx, uint8_t* base, uint32_t component, uint32_t effect, double step) {
  t_effect = effect;
  Emitters(ctx, base, component, step);
}

// The sounds an effect asked for, with the emitter's time as it was then.
void PlaySounds(PPCContext& ctx, uint8_t* base, uint32_t effect) {
  for (const auto& list : g_sounds) {  // an effect's calls are all in one of them
    for (const SoundCall& c : list) {
      if (c.effect != effect) continue;
      const uint32_t now = L32(base, c.emitter + 0x70);
      REX_STORE_U32(c.emitter + 0x70, c.time);
      ctx.r3.u64 = c.module;
      ctx.r4.u64 = c.emitter;
      ctx.r5.u64 = c.offset;
      ctx.f1.f64 = c.step;
      ctx.fpscr.disableFlushMode();
      if (c.update)
        __imp__sub_82C72BD0(ctx, base);
      else
        __imp__sub_82C72990(ctx, base);
      REX_STORE_U32(c.emitter + 0x70, now);
      ++g_stats.sounds;
    }
  }
}

// The effect's emitters or template were taken away since its head ran: the game would have found them gone too.
bool Gone(const uint8_t* base, uint32_t component) { return !L32(base, component + 0x290) || !L32(base, component + 0x1F4); }

void LogWakes(const char* what, const me3::ParallelTimes& t) {
  REXLOG_INFO("[particles] {}: {} batches, a helper woken for {} ({} times the second); {} left to the game thread as too small", what, t.runs,
              t.woken, t.second, t.small);
}

void Report() {
  Stats& s = g_stats;
  const auto now = Clock::now();
  if (s.since == Clock::time_point{}) s.since = now;
  if (now - s.since < std::chrono::seconds(10) || !s.frames) return;
  const double f = double(s.frames), us = 1000.0 * f;
  REXLOG_INFO("[particles] parallel update, a frame: {:.1f} effects shared, {:.1f} of them done by the helper; {:.1f} in place "
              "(emitter class {:.1f}, module {:.1f}, events {:.1f}, other {:.1f}), {:.1f} ended early; {} twice, {} gone, {} changed; {:.1f} sound calls",
              double(s.taken) / f, double(s.times.helper_jobs) / f,
              double(s.in_place[kEmitterClass] + s.in_place[kModule] + s.in_place[kEvents] + s.in_place[kOdd]) / f,
              double(s.in_place[kEmitterClass]) / f, double(s.in_place[kModule]) / f, double(s.in_place[kEvents]) / f,
              double(s.in_place[kOdd]) / f, double(s.early) / f, s.twice, s.gone, s.changed, double(s.sounds) / f);
  REXLOG_INFO("[particles] parallel update, us a frame: heads {:.1f}, own emitters {:.1f}, waiting {:.1f}, tails {:.1f}; helper {:.1f}; "
              "{:.0f} frames",
              double(s.head_ns) / us, double(s.times.game_ns) / us, double(s.times.wait_ns) / us, double(s.tail_ns) / us,
              double(s.times.helper_ns) / us, f);
  LogWakes("update", s.times);
  REXLOG_INFO("[particles] in place, us a frame: emitter class {:.1f}, module {:.1f}, events {:.1f}, other {:.1f}",
              double(s.in_place_ns[kEmitterClass]) / us, double(s.in_place_ns[kModule]) / us, double(s.in_place_ns[kEvents]) / us,
              double(s.in_place_ns[kOdd]) / us);
  const CheckStats& c = g_check_stats;
  REXLOG_INFO("[particles] may it leave the game thread ({}): {:.1f} questions a frame, {:.1f} us; {:.1f} levels remembered or read, {:.2f} read, "
              "{} different answers",
              g_check_cache ? "remembered" : "read each time", double(c.calls) / f, double(c.ns) / us, double(c.levels) / f, double(c.read) / f,
              c.different);
  g_check_stats = CheckStats{};
  for (const auto& [classes, r] : s.refused) {
    if (!classes) continue;
    std::string names;
    for (uint32_t i = 0; i < g_unknown_count; ++i)
      if (classes >> i & 1) names += fmt::format(" {:08X}+{:X}", g_unknown[i].vtable, g_unknown[i].what);
    REXLOG_INFO("[particles]   because of{}: {:.1f} effects, {:.1f} us", names, double(r.first) / f, double(r.second) / us);
  }
  s = Stats{};
  s.since = now;
}

void Tail(PPCContext& ctx, uint8_t* base, uint32_t component, double step) {
  ctx.r3.u64 = component;
  ctx.f1.f64 = step;
  ctx.fpscr.disableFlushMode();
  ++t_nested;
  ParticleTickTail(ctx, base, step);
  --t_nested;
}

void Join(PPCContext& ctx, uint8_t* base) {
  if (g_waiting.empty()) return;
  g_jobs.clear();
  std::vector<Waiting> late;
  for (auto& list : g_sounds) list.clear();
  for (uint32_t i = 0; i < g_waiting.size(); ++i) {
    const Waiting& w = g_waiting[i];
    uint32_t cost = 0;
    if (Gone(base, w.component)) {
      ++g_stats.gone;
    } else if (Check(base, w.component, cost) != kOk) {
      ++g_stats.changed;
      late.push_back(w);
    } else {
      g_jobs.push_back({&RunEmitters, w.component, i, w.step, cost});
    }
  }
  ++t_nested;
  if (!g_jobs.empty())
    TheHelper().Run(ctx, base, g_jobs, g_stats.times, REXCVAR_GET(me3_particles_parallel_log) == 2, kUpdateJobs);
  for (const Waiting& w : late) Emitters(ctx, base, w.component, w.step);
  --t_nested;
  const auto start = Clock::now();
  // By index: a tail can run script, and script could update another effect.
  std::vector<Waiting> order;
  order.swap(g_waiting);
  for (uint32_t i = 0; i < order.size(); ++i) {
    const Waiting& w = order[i];
    if (Gone(base, w.component)) continue;
    PlaySounds(ctx, base, i);
    if (!Gone(base, w.component)) Tail(ctx, base, w.component, w.step);
  }
  g_stats.tail_ns += Ns(Clock::now() - start);
}

// An effect that waits is asked to update again: finish its first update now, as the game would have.
void FinishFirst(PPCContext& ctx, uint8_t* base, uint32_t component) {
  for (size_t i = 0; i < g_waiting.size(); ++i) {
    if (g_waiting[i].component != component) continue;
    const Waiting w = g_waiting[i];
    g_waiting.erase(g_waiting.begin() + ptrdiff_t(i));
    ++g_stats.twice;
    if (Gone(base, component)) return;
    const PPCRegister f1 = ctx.f1;
    ++t_nested;
    Emitters(ctx, base, component, w.step);
    --t_nested;
    Tail(ctx, base, component, w.step);
    ctx.r3.u64 = component;
    ctx.f1 = f1;
    return;
  }
}

// ---------------------------------------------------------------------------------------------------------------------
// Packing for the renderer.

struct Pack {
  uint32_t component, proxy, data;
};
std::vector<Pack> g_packs;
size_t g_next_pack;
bool g_packs_ready;

enum PackWhy { kPacked, kNothing, kPackClass, kPackOwner, kBuffers, kOldData, kPackReasons };
struct PackStats {
  uint64_t frames, why[kPackReasons], unused, ring_moved, check_ns;
  me3::ParallelTimes times;
  Clock::time_point since;
};
PackStats g_pack_stats;

constexpr uint32_t kRing = 0x83B1158C;  // the render command ring; +0x10 = where the game thread writes next

float F32(const uint8_t* base, uint32_t a) { return std::bit_cast<float>(L32(base, a)); }

// An emitter that will hand out data: the conditions of sub_82A467D0 / sub_82A47AA8 (update the old data) and of the
// methods they call.
bool HasData(const uint8_t* base, uint32_t component, uint32_t emitter, uint32_t vtable) {
  if (!L32(base, emitter + 0x5C) || !L16(base, emitter + 0xB2)) return false;
  const uint32_t level = L32(base, emitter + 0x64);
  if (!level || !(L32(base, level + 0x130) & 0x80000000u)) return false;
  if (vtable != kMeshEmitter) return true;
  const int32_t mesh = int32_t(L32(base, emitter + 0xC4));
  return L32(base, emitter + 0x60) == component && mesh >= 0 && mesh < int32_t(L32(base, component + 0x20C)) &&
         L32(base, L32(base, component + 0x208) + 4 * uint32_t(mesh));
}

// sub_82ADCB80: the old data of a buffer is of the emitters' kinds. Known pairs of classes are answered here.
bool SameKinds(PPCContext& ctx, uint8_t* base, uint32_t component, uint32_t buffer) {
  static std::vector<uint64_t> good;
  const uint32_t count = L32(base, component + 0x1F4), emitters = L32(base, component + 0x1F0), old = L32(base, buffer + 0x10);
  bool known = true;
  const auto pair = [&](uint32_t i) {
    const uint32_t e = L32(base, emitters + 4 * i), d = L32(base, old + 4 * i);
    return e && d ? uint64_t(L32(base, e)) << 32 | L32(base, d) : 0;
  };
  for (uint32_t i = 0; i < count && known; ++i)
    if (const uint64_t p = pair(i)) known = std::find(good.begin(), good.end(), p) != good.end();
  if (known) return true;
  ctx.r3.u64 = buffer;
  ctx.r4.u64 = component;
  __imp__sub_82ADCB80(ctx, base);
  if (!ctx.r3.u32) return false;
  for (uint32_t i = 0; i < count; ++i)
    if (const uint64_t p = pair(i); p && good.size() < 32 && std::find(good.begin(), good.end(), p) == good.end()) good.push_back(p);
  return true;
}

PackWhy CheckPack(PPCContext& ctx, uint8_t* base, uint32_t component, uint32_t proxy, uint32_t& cost) {
  const uint32_t flags = L32(base, component + 0x2C0);
  // As sub_82A2FB90 and sub_82A6E240 decide; the rare ways (a reset of its instances 0x4000, a periodic refresh, a
  // replay) stay with the game.
  if ((flags & 0x01024000u) != 0x01000000u || L32(base, L32(base, component) + 0x31C) != 0x82A6E240u) return kNothing;
  const uint32_t list = L32(base, component + 0x1F0), count = L32(base, component + 0x1F4), effect = L32(base, component + 0x290);
  if (!list || !count || count > 256 || !effect || base[component + 0x2C5]) return kNothing;
  if (!(F32(base, component + 0x2B4) <= F32(base, effect + 0xF0))) return kNothing;
  uint32_t active = 0;
  cost = 8;
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t emitter = L32(base, list + 4 * i);
    if (!emitter) continue;
    const uint32_t vtable = L32(base, emitter);
    if (vtable != kSpriteEmitter && vtable != kSpriteEmitter2 && vtable != kMeshEmitter) return kPackClass;
    active += L16(base, emitter + 0xB2) != 0;
    cost += 4 + L16(base, emitter + 0xB2) * L16(base, emitter + 0xB0) / 64;
  }
  if (!active && !(flags & 0x2000u)) return kNothing;
  if (const uint32_t owner = L32(base, component + 0x4C); owner && L32(base, L32(base, owner) + 0xE8) != 0x8250E200u) return kPackOwner;
  // The two buffers. The render thread only ever frees one, so a free one stays free; which one the packing takes can
  // still change, so both must do.
  bool free = false;
  for (uint32_t b = 0; b < 2; ++b) {
    const uint32_t buffer = L32(base, proxy + 0x1E4 + 4 * b);
    if (!buffer) {
      free = true;
      continue;
    }
    if (!L32(base, buffer + 0x50)) free = true;
    const uint32_t old_count = L32(base, buffer + 0x14);
    if (!old_count) continue;
    if (old_count != count) return kOldData;
    const uint32_t old = L32(base, buffer + 0x10);
    for (uint32_t i = 0; i < count; ++i) {
      if (!L32(base, old + 4 * i)) continue;
      const uint32_t emitter = L32(base, list + 4 * i);
      if (!emitter || !HasData(base, component, emitter, L32(base, emitter))) return kOldData;
    }
    if (!SameKinds(ctx, base, component, buffer)) return kOldData;
  }
  return free ? kPacked : kBuffers;
}

void RunPack(PPCContext& ctx, uint8_t* base, uint32_t component, uint32_t index, double) {
  const uint32_t sp = ctx.r1.u32;
  ctx.r1.u64 = (sp - 0x100u) & ~15u;
  REX_STORE_U32(ctx.r1.u32, sp);
  ctx.r3.u64 = component;
  ctx.r4.u64 = g_packs[index].proxy;
  ctx.fpscr.disableFlushMode();
  __imp__sub_82A6DD80(ctx, base);
  g_packs[index].data = ctx.r3.u32;
  ctx.r1.u64 = sp;
}

void PackAhead(PPCContext& ctx, uint8_t* base, uint32_t manager) {
  const auto start = Clock::now();
  g_packs.clear();
  g_jobs.clear();
  g_next_pack = 0;
  // A sparse array: elements of 16 bytes at +0, the bits of those in use at +0xC (inline) or where +0x1C points.
  const uint32_t set = manager + 4, elements = L32(base, set), heap = L32(base, set + 0x1C), size = L32(base, set + 0x20);
  const uint32_t bits = heap ? heap : set + 0xC;
  for (uint32_t i = 0; elements && i < size; ++i) {
    if (!(L32(base, bits + 4 * (i / 32)) >> (i % 32) & 1)) continue;
    const uint32_t component = L32(base, elements + 16 * i);
    if (!component) continue;
    const uint32_t scene = L32(base, component + 0x78), proxy = scene ? L32(base, scene + 4) : 0;
    if (!proxy) continue;
    uint32_t cost = 0;
    const PackWhy why = CheckPack(ctx, base, component, proxy, cost);
    ++g_pack_stats.why[why];
    if (why != kPacked) continue;
    g_jobs.push_back({&RunPack, component, uint32_t(g_packs.size()), 0.0, cost});
    g_packs.push_back({component, proxy, 0});
  }
  g_pack_stats.check_ns += Ns(Clock::now() - start);
  if (g_jobs.empty()) return;
  const uint32_t written = L32(base, kRing + 0x10);
  TheHelper().Run(ctx, base, g_jobs, g_pack_stats.times, REXCVAR_GET(me3_particles_parallel_log) == 2, kPackJobs);
  if (L32(base, kRing + 0x10) != written) {
    if (!g_pack_stats.ring_moved++) REXLOG_WARN("[particles] a render command was queued while effects were packed ahead");
  }
  g_packs_ready = true;
}

void PacksDone(uint8_t* base) {
  g_packs_ready = false;
  for (const Pack& p : g_packs) {
    if (!p.data) continue;
    // Never handed over: free the buffer again.
    if (!g_pack_stats.unused++) REXLOG_WARN("[particles] effect {:08X} was packed ahead and not asked for", p.component);
    REX_STORE_U32(p.data + 0x50, 0);
  }
}

void ReportPacks() {
  PackStats& s = g_pack_stats;
  const auto now = Clock::now();
  ++s.frames;
  if (s.since == Clock::time_point{}) s.since = now;
  if (now - s.since < std::chrono::seconds(10)) return;
  const double f = double(s.frames), us = 1000.0 * f;
  REXLOG_INFO("[particles] packing ahead, a frame: {:.1f} effects, {:.1f} of them by the helper; left to the game: nothing or rare {:.1f}, "
              "class {:.1f}, owner {:.1f}, buffers busy {:.1f}, old data {:.1f}; {} not asked for, {} queued a command",
              double(s.why[kPacked]) / f, double(s.times.helper_jobs) / f, double(s.why[kNothing]) / f, double(s.why[kPackClass]) / f,
              double(s.why[kPackOwner]) / f, double(s.why[kBuffers]) / f, double(s.why[kOldData]) / f, s.unused, s.ring_moved);
  REXLOG_INFO("[particles] packing ahead, us a frame: check {:.1f}, own {:.1f}, waiting {:.1f}; helper {:.1f}; {:.0f} frames",
              double(s.check_ns) / us, double(s.times.game_ns) / us, double(s.times.wait_ns) / us, double(s.times.helper_ns) / us, f);
  LogWakes("packing", s.times);
  s = PackStats{};
  s.since = now;
}

}  // namespace

namespace me3 {

void RunParticleJobs(PPCContext& ctx, uint8_t* base, const ParallelJob* jobs, size_t count, ParallelTimes& times) {
  static std::vector<Job> list;
  list.clear();
  for (size_t i = 0; i < count; ++i) list.push_back({jobs[i].run, jobs[i].a, jobs[i].b, 0.0, jobs[i].cost});
  TheHelper().Run(ctx, base, list, times, REXCVAR_GET(me3_particles_parallel_log) == 2, kOtherJobs);
}

void ParticleTick(PPCContext& ctx, uint8_t* base) {
  if (!t_open || t_nested) {
    ++t_nested;
    __imp__sub_82A6E980(ctx, base);
    --t_nested;
    return;
  }
  const uint32_t component = ctx.r3.u32;
  if (!g_waiting.empty()) FinishFirst(ctx, base, component);
  uint32_t cost = 0;
  if (g_check_cache) {
    // The head first: more than half of the effects have nothing to do and need no answer (fight save, 2026-12-23). The
    // head, the loops and the tail are the game's function in its order, so a refused effect runs them here one by one.
    ++t_nested;
    const auto start = Clock::now();
    double step = 0.0;
    const bool to_do = ParticleTickHead(ctx, base, step);
    const auto after = Clock::now();
    g_stats.head_ns += Ns(after - start);
    if (!to_do) {
      --t_nested;
      ++g_stats.early;
      return;
    }
    const Why why = Check(base, component, cost);
    if (why == kOk) {
      --t_nested;
      ++g_stats.taken;
      g_waiting.push_back({component, step});
      return;
    }
    const uint64_t refused = g_refused;
    ++g_stats.in_place[why];
    Emitters(ctx, base, component, step);
    Tail(ctx, base, component, step);
    --t_nested;
    const uint64_t ns = Ns(Clock::now() - after);
    g_stats.in_place_ns[why] += ns;
    if (REXCVAR_GET(me3_particles_parallel_log)) {
      auto& r = g_stats.refused[why == kModule ? refused : 0];
      ++r.first;
      r.second += ns;
    }
    return;
  }
  const Why why = Check(base, component, cost);
  ++t_nested;
  if (why != kOk) {
    ++g_stats.in_place[why];
    const uint64_t refused = g_refused;
    const auto start = Clock::now();
    __imp__sub_82A6E980(ctx, base);
    const uint64_t ns = Ns(Clock::now() - start);
    --t_nested;
    g_stats.in_place_ns[why] += ns;
    if (REXCVAR_GET(me3_particles_parallel_log)) {
      auto& r = g_stats.refused[why == kModule ? refused : 0];
      ++r.first;
      r.second += ns;
    }
    return;
  }
  const auto start = Clock::now();
  double step = 0.0;
  const bool to_do = ParticleTickHead(ctx, base, step);
  g_stats.head_ns += Ns(Clock::now() - start);
  --t_nested;
  if (!to_do) {
    ++g_stats.early;
    return;
  }
  ++g_stats.taken;
  g_waiting.push_back({component, step});
}

}  // namespace me3

// The actors' updates (one call a world tick; the calls at 82771304 and 82771380 of sub_82770E38 point here).
REX_HOOK_RAW(sub_82774338) {
  if (t_open) Join(ctx, base);
  t_open = REXCVAR_GET(me3_particles_parallel) && banjo::renut_gpu::Me3AbTargetOn(244);
  g_check_cache = REXCVAR_GET(me3_particles_check_cache) && banjo::renut_gpu::Me3AbTargetOn(256);
  ++g_check_frame;
  __imp__sub_82774338(ctx, base);
}
REX_HOOK_RAW(sub_82770BC0) {
  if (t_open) {
    t_open = false;
    const uint32_t world = ctx.r3.u32;
    Join(ctx, base);
    ctx.r3.u64 = world;
    ++g_stats.frames;
    if (REXCVAR_GET(me3_particles_parallel_log)) Report();
  }
  __imp__sub_82770BC0(ctx, base);
}

// The packing of the changed effects (both calls, in sub_82770E38, point here).
REX_HOOK_RAW(sub_82A2FB90) {
  if (!REXCVAR_GET(me3_particles_parallel_pack) || !banjo::renut_gpu::Me3AbTargetOn(245)) {
    __imp__sub_82A2FB90(ctx, base);
    return;
  }
  const uint32_t manager = ctx.r3.u32;
  PackAhead(ctx, base, manager);
  ctx.r3.u64 = manager;
  __imp__sub_82A2FB90(ctx, base);
  if (g_packs_ready) PacksDone(base);
  if (REXCVAR_GET(me3_particles_parallel_log)) ReportPacks();
}
// One effect's packing (its one call, in sub_82A6E240, points here).
REX_HOOK_RAW(sub_82A6DD80) {
  if (g_packs_ready && !t_in_job) {
    const uint32_t component = ctx.r3.u32, proxy = ctx.r4.u32;
    for (size_t i = g_next_pack; i < g_packs.size(); ++i) {
      Pack& p = g_packs[i];
      if (p.component != component || p.proxy != proxy || !p.data) continue;
      ctx.r3.u64 = p.data;
      p.data = 0;
      g_next_pack = i + 1;
      return;
    }
  }
  __imp__sub_82A6DD80(ctx, base);
}
// UMaterialInstance::GetMaterial. The game marks the material while it asks the parent, to stop endless loops; a second
// caller at that moment gets the default material. While two cores pack effects they could be each other's second caller,
// so here the parents are followed without the mark.
REX_HOOK_RAW(sub_8257ACE0) {
  if (t_in_job) {
    uint32_t material = ctx.r3.u32;
    for (int depth = 0; depth < 64; ++depth) {
      const uint32_t parent = L32(base, material + 0xA8);
      if (!parent) break;
      const uint32_t get = L32(base, L32(base, parent) + 0x168);
      ctx.r3.u64 = parent;
      if (get != 0x8257ACE0u) {
        REX_CALL_INDIRECT_FUNC(get);
        return;
      }
      material = parent;
    }
    ctx.r3.u64 = material;
  }
  __imp__sub_8257ACE0(ctx, base);
}
// The sound module's spawn and update.
REX_HOOK_RAW(sub_82C72990) {
  if (!NoteSound(ctx, base, false)) __imp__sub_82C72990(ctx, base);
}
REX_HOOK_RAW(sub_82C72BD0) {
  if (!NoteSound(ctx, base, true)) __imp__sub_82C72BD0(ctx, base);
}
