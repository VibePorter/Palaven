// Mass Effect 3 - several garbage collections in a row become one (2026-12-24, me3_gc_min_gap_s, A/B 289).
//
// The game collects when world+0x190 (seconds since the last collection) passes a limit (30 s, 60 with our ini override). It asks for an
// early one by raising that time: 0.5 s below the limit when a streamed level was removed (sub_82D82A38), above it from script
// (sub_82715CB0 ForceGarbageCollection, and a few others). On Menae that made 32 collections of ~30 ms in 7 minutes, some 1-3 s apart.
// Closing a Flash movie (sub_82B484F8) collects at once, but only when no other collection is unfinished, so nothing relies on it: with
// the gap it becomes a request like the others.
// me3_gc_min_gap_s: such a collection waits until the last one is that long ago. The game's time keeps its value, so the request is not lost.
// Never delayed:
// - full collections (world+0x194) and the ones the game calls directly (loads);
// - when a level waits to be loaded or shown: sub_82D82A38 holds the streaming back until the removed levels are collected;
// - when script waits for it: sub_82839FC0 answers "is the collection over?" and is asked every frame (after loading a save on Earth the
//   scene stood still for 18 s without this rule);
// - a request from an asker this file does not know;
// - sub_82DBA5D8, a sequence that asks and then waits until the level is gone; sub_82707C00, whose purpose is not known;
// - when less than me3_gc_delay_free_mb of guest physical memory is free.
// me3_gc_times logs who asked: '[gc] asked by ...'. Notes: work/me3_perf_map/stutters_1224.md.
#include "../generated/default/sa2_pch.h"

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdint>
#include <string>

#include "me3_gc.h"

REXCVAR_DEFINE_DOUBLE(me3_gc_min_gap_s, 0.0, "ME3", "Garbage collection: at least this many seconds between two, unless something waits for it (A/B 289, 0 = the game's way)");
REXCVAR_DEFINE_INT32(me3_gc_delay_free_mb, 64, "ME3", "me3_gc_min_gap_s: no delay with less guest physical memory free than this");
REXCVAR_DECLARE(bool, me3_gc_times);

REX_EXTERN(__imp__sub_82772080);
REX_EXTERN(__imp__sub_82D82A38);
REX_EXTERN(__imp__sub_82525888);
REX_EXTERN(__imp__sub_82707C00);
REX_EXTERN(__imp__sub_82B484F8);
REX_EXTERN(__imp__sub_82B61BC8);
REX_EXTERN(__imp__sub_82715CB0);
REX_EXTERN(__imp__sub_82715DB8);
REX_EXTERN(__imp__sub_82839FC0);
REX_EXTERN(__imp__sub_82CCFB30);
REX_EXTERN(__imp__sub_82DBA5D8);
REX_EXTERN(__imp__sub_82DECDB0);
REX_EXTERN(sub_824CF948);

namespace banjo::renut_gpu {
bool Me3AbTargetOn(int target);
}

namespace {

using u32 = uint32_t;
using Clock = std::chrono::steady_clock;

#define R32(a) REX_LOAD_U32(a)
#define W32C(a, v) REX_STORE_U32_C(a, v)

constexpr u32 kWorld = 0x83AFC380u;     // the world: +0x60 a level being shown, +0x190 seconds since the last collection
constexpr u32 kEngine = 0x83AFBCC4u;    // +0x580 the seconds between two collections
constexpr u32 kSaving = 0x83B0FD58u;    // sub_82772080 does nothing while +4 is above 0
constexpr u32 kRemoved = 0x83B1BEE8u;   // levels removed and not collected yet: data, count

enum Asker : u32 { kLevelRemoved, kForce, kInSeconds, kExecForce, kSequence, kFlush, kUi, kMovie, kAskers };
constexpr const char* kNames[kAskers] = {"a removed level", "script (82715CB0)", "script (82715DB8)", "script (82CCFB30)", "a sequence that waits (82DBA5D8)",
                                         "82707C00", "82DECDB0", "a closed movie"};
constexpr bool kMayWait[kAskers] = {true, true, true, true, false, false, true, true};

u32 g_askers = 0;             // since the last collection, a bit each
u32 g_asked[kAskers] = {};
bool g_levels_wait = false;   // to be loaded or shown, behind the removed ones
bool g_script_waits = false;  // since the last collection
bool g_delaying = false;
const char* g_direct = nullptr;  // the function that collects without asking
Clock::time_point g_last{}, g_delay_start{}, g_memory_at{};
u32 g_free_mb = 0, g_least_mb = 0;

float Time(const uint8_t* base) {
  const u32 world = R32(kWorld);
  return world ? std::bit_cast<float>(R32(world + 0x190)) : 0.0f;
}

// Runs the game's function and notes whether it raised the time.
void Ask(PPCContext& __restrict ctx, uint8_t* base, Asker who, void (*original)(PPCContext& __restrict, uint8_t*)) {
  const float before = Time(base);
  original(ctx, base);
  if (Time(base) > before) {
    g_askers |= 1u << who;
    ++g_asked[who];
  }
}

u32 FreeMb(Clock::time_point now) {
  if (g_free_mb && now - g_memory_at < std::chrono::milliseconds(250)) return g_free_mb;
  g_memory_at = now;
  auto* memory = rex::system::kernel_state()->memory();
  uint64_t used = 0;
  for (const u32 page : {0x1000u, 0x10000u, 0x1000000u})
    if (const auto* heap = memory->LookupHeapByType(true, page)) used += uint64_t(heap->reserved_page_count()) * heap->page_size();
  const uint64_t all = uint64_t(512) << 20;
  return g_free_mb = std::max(1u, u32((used < all ? all - used : 0) >> 20));
}

bool Delay(uint8_t* base, const char*& why) {
  const double gap = REXCVAR_GET(me3_gc_min_gap_s);
  if (gap <= 0.0 || !banjo::renut_gpu::Me3AbTargetOn(289)) return why = "switched off", false;
  const auto now = Clock::now();
  if (now - g_last >= std::chrono::duration<double>(gap)) return why = "long enough after the last", false;
  if (g_script_waits) return why = "script waits for it", false;
  if (!g_askers) return why = "unknown asker", false;
  for (u32 i = 0; i < kAskers; ++i)
    if ((g_askers >> i & 1) && !kMayWait[i]) return why = "the asker waits for it", false;
  if (g_levels_wait && int32_t(R32(kRemoved + 4)) > 0) return why = "a level waits for it", false;
  const u32 free = FreeMb(now);
  if (!g_delaying || free < g_least_mb) g_least_mb = free;
  if (int32_t(free) < REXCVAR_GET(me3_gc_delay_free_mb)) return why = "little memory", false;
  if (!g_delaying) g_delay_start = now;
  g_delaying = true;
  return why = "soon after the last", true;
}

}  // namespace

// sub_824CFE88 is about to run. True: not now, it became a request.
bool Me3GcPutOff(uint8_t* base, bool full) {
  if (!g_direct) return false;
  const char* why = "the game's way";
  const u32 world = R32(kWorld), engine = R32(kEngine);
  bool put_off = false;
  if (g_direct == kNames[kMovie] && !full && world && engine) {
    g_askers |= 1u << kMovie;
    ++g_asked[kMovie];
    put_off = Delay(base, why);
    if (put_off) W32C(world + 0x190, std::bit_cast<u32>(std::max(Time(base), std::bit_cast<float>(R32(engine + 0x580)) + 1.0f)));
  }
  if (REXCVAR_GET(me3_gc_times))
    REXLOG_INFO("[gc] asked directly by {}, {:.1f} s after the last: {} ({})", g_direct,
                g_last == Clock::time_point{} ? 0.0 : std::chrono::duration<double>(Clock::now() - g_last).count(), put_off ? "put off" : "now", why);
  return put_off;
}

void Me3GcCollected() {
  g_last = Clock::now();
  g_askers = 0;
  g_script_waits = false;
  std::fill(std::begin(g_asked), std::end(g_asked), 0u);
  g_delaying = false;
}

// The collection that is not a full one, from the world's tick; r3 = world.
REX_HOOK_RAW(sub_82772080) {
  if (int32_t(R32(kSaving + 4)) > 0 || R32(R32(kWorld) + 0x60)) return __imp__sub_82772080(ctx, base);  // returns without collecting
  const char* why = "";
  if (Delay(base, why)) {
    // What the tick does when no collection is due: go on deleting.
    ctx.r3.u64 = 1;
    return sub_824CF948(ctx, base);
  }
  if (REXCVAR_GET(me3_gc_times)) {
    const auto now = Clock::now();
    std::string askers;
    for (u32 i = 0; i < kAskers; ++i)
      if (g_askers >> i & 1) askers += fmt::format("{}{} x{}", askers.empty() ? "" : ", ", kNames[i], g_asked[i]);
    REXLOG_INFO("[gc] asked by {}; {:.1f} s after the last, delayed {:.1f} s, now because: {}; {} removed levels, a level waits: {}; {} MB free",
                askers.empty() ? "time or unknown" : askers, g_last == Clock::time_point{} ? 0.0 : std::chrono::duration<double>(now - g_last).count(),
                g_delaying ? std::chrono::duration<double>(now - g_delay_start).count() : 0.0, why, int32_t(R32(kRemoved + 4)), g_levels_wait, FreeMb(now));
  }
  __imp__sub_82772080(ctx, base);
}

// A step of the level streaming: r3 = 0 for the one of every frame. Returns 0 while removed levels are not collected; the caller
// (sub_82D82F58) then neither loads nor shows any. Its lists: +0x80, +0x60 to load, +0x50, +0x70 to show.
REX_HOOK_RAW(sub_82D82A38) {
  const u32 step = ctx.r3.u32, lists = ctx.r1.u32;
  if (step == 0) g_levels_wait = R32(lists + 0x84) | R32(lists + 0x64) | R32(lists + 0x54) | R32(lists + 0x74);
  Ask(ctx, base, kLevelRemoved, __imp__sub_82D82A38);
}

// Script: 1 = no collection is due and none is going on.
REX_HOOK_RAW(sub_82839FC0) {
  __imp__sub_82839FC0(ctx, base);
  if (const u32 engine = R32(kEngine)) g_script_waits = g_script_waits || Time(base) > std::bit_cast<float>(R32(engine + 0x580));
}

REX_HOOK_RAW(sub_82715CB0) { Ask(ctx, base, kForce, __imp__sub_82715CB0); }
REX_HOOK_RAW(sub_82715DB8) { Ask(ctx, base, kInSeconds, __imp__sub_82715DB8); }
REX_HOOK_RAW(sub_82CCFB30) { Ask(ctx, base, kExecForce, __imp__sub_82CCFB30); }
REX_HOOK_RAW(sub_82DBA5D8) { Ask(ctx, base, kSequence, __imp__sub_82DBA5D8); }
REX_HOOK_RAW(sub_82707C00) { Ask(ctx, base, kFlush, __imp__sub_82707C00); }
REX_HOOK_RAW(sub_82DECDB0) { Ask(ctx, base, kUi, __imp__sub_82DECDB0); }

// These collect without asking.
#define DIRECT(function, name)              \
  REX_HOOK_RAW(function) {                  \
    const char* const before = g_direct;    \
    g_direct = name;                        \
    __imp__##function(ctx, base);           \
    g_direct = before;                      \
  }
DIRECT(sub_82B484F8, kNames[kMovie])
DIRECT(sub_82525888, "82525888")
DIRECT(sub_82B61BC8, "82B61BC8")
