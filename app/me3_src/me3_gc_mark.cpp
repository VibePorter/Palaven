// Mass Effect 3 - the marking part of a garbage collection (2026-12-24, me3_gc_mark, A/B 286).
//
// sub_824CFE88 collects: sub_824E4970 sets "unreachable" on every object and lists the roots (4 tasks), sub_824E4B58 then lets
// 4 tasks (sub_824E3CA0) follow every reference from the roots while the game thread polls. ~200 ms of processor time on the
// console, nearly all of it waiting for memory: each reference reads the flags of an object nobody has touched for seconds.
// A task only marks the objects of its quarter of the object table; every reference into another quarter goes back through a
// locked list to the game thread and into a later round.
// Here:
//   - references are fetched ahead and looked at a little later (kAhead), objects too (kObjectsAhead);
//   - any task marks any object (an atomic clear of the bit decides who follows it), so there are no lists between quarters;
//   - work is shared through one stack, and the game thread, which only waited, helps from it (in sub_824E43D0, its poll).
// What is marked does not depend on the order. References to objects pending kill are set to null as in the game.
//
// Object: +0 vtable, +8 flags (high word: 2 = unreachable, 0x20000000 = pending kill), +52 class.
// Class: +312 flags (0x20000000: has its own function for references, vtable +272), +316 the token list:
// low half offset, then a byte type, then a byte "levels that end here".
// Task (sub_824E3CA0's r3): +4 quarter, +8 its list (data, count, room).
//
// me3_gc_first_pass (A/B 292): sub_824E4500, the task of the first pass, with fetch-ahead.
// me3_gc_mark_bench = n: before each marking n dry ones with the game's first pass and n with ours, from a cold cache (the PC's
// holds everything otherwise, the console's nothing), compared with each other.
// Tried and dropped (2026-12-24): lists inside objects read later (~20 % more work), only the lines a class needs fetched (~5-10 % more).
//
// me3_gc_mark_check: both on every collection, in turn first; logs differences and both times. Notes: work/me3_perf_map/stutters_1224.md.
#include "../generated/default/sa2_pch.h"

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>

#include "me3_gc.h"

REXCVAR_DEFINE_BOOL(me3_gc_mark, false, "ME3", "Garbage collection: own marking with fetch-ahead and shared work (A/B 286)");
REXCVAR_DEFINE_BOOL(me3_gc_first_pass, false, "ME3", "Garbage collection: own first pass with fetch-ahead (A/B 292)");
REXCVAR_DEFINE_INT32(me3_gc_mark_bench, 0, "ME3", "Diagnostic: this many dry markings each without and with 292 from a cold cache, log '[gc]'");
REXCVAR_DEFINE_BOOL(me3_gc_mark_turns, false, "ME3", "Diagnostic: me3_gc_mark for every other collection only, to compare the times");
REXCVAR_DEFINE_BOOL(me3_gc_mark_check, false, "ME3", "Diagnostic: mark twice, by us and by the game, compare, log '[gc]'");
REXCVAR_DEFINE_BOOL(me3_gc_times, false, "ME3", "Diagnostic: log the time of each part of a garbage collection, '[gc]'");

REX_EXTERN(__imp__sub_824E3CA0);
REX_EXTERN(__imp__sub_824E43D0);
REX_EXTERN(__imp__sub_824E4500);
REX_EXTERN(__imp__sub_824E4970);
REX_EXTERN(__imp__sub_824E4B58);
REX_EXTERN(sub_82450048);
REX_EXTERN(sub_82464510);
REX_EXTERN(sub_82629248);
REX_EXTERN(sub_824E46A0);
REX_EXTERN(sub_824E48E8);

namespace banjo::renut_gpu {
bool Me3AbTargetOn(int target);
}

namespace {

using u32 = uint32_t;
using Clock = std::chrono::steady_clock;

#define R32(a) REX_LOAD_U32(a)
#define W32(a, v) REX_STORE_U32(a, v)     // the guest stack
#define W32C(a, v) REX_STORE_U32_C(a, v)  // anything else
#define FETCH(a) __builtin_prefetch(REX_RAW_ADDR(a))

constexpr u32 kPoolLow = 0x83AFB380u, kPoolHigh = 0x83AFB384u;  // objects that are never collected
constexpr u32 kObjects = 0x83B0FD28u;                           // the object table: data, count
constexpr u32 kCollecting = 0x83AFB3A0u;                        // 1 between sub_824E46A0 and sub_824E48E8
constexpr u32 kNoName = 0x83AFD9C8u;
constexpr u32 kUnreachable = 2u, kPendingKill = 0x20000000u;    // in the high word of the flags
constexpr u32 kAhead = 16, kObjectsAhead = 4, kGive = 64;
constexpr int kMaxLevels = 128;

enum Kind : u32 { kPlain, kKeep, kDelegate };  // kKeep: not set to null
struct Ref {
  u32 at, object, kind;
};

bool g_ours = false;  // for the whole of one marking
bool g_first = false;  // 292 for this marking
bool g_bench = false;
bool g_dry = false;   // the check: do not set anything to null, remember where we would
std::mutex g_lock;    // the four below
std::vector<u32> g_shared;
std::vector<Ref> g_nulls;
int g_active = 0;
uint64_t g_followed = 0, g_helped = 0;
std::atomic<u32> g_shared_count{0};

int64_t Since(Clock::time_point t) { return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t).count(); }
void Call(PPCContext& __restrict ctx, uint8_t* base, u32 target) { REX_CALL_INDIRECT_FUNC(target); }

Clock::time_point g_begin;

struct Marker {
  int64_t busy_ns = 0;
  int64_t first_ns = 0, last_ns = 0;  // when it began and when it last had work, from the start of the marking
  std::vector<u32> stack;
  std::vector<Ref> nulls;
  Ref refs[kAhead];
  u32 head = 0, count = 0;
  u32 low = 0, high = 0;
  uint64_t followed = 0;

  void Resolve(uint8_t* base, const Ref& r) {
    std::atomic_ref<u32> flags(*reinterpret_cast<u32*>(REX_RAW_ADDR(r.object + 8)));
    const u32 now = __builtin_bswap32(flags.load(std::memory_order_relaxed));
    if ((now & kPendingKill) && r.kind != kKeep) {
      if (g_dry) return void(nulls.push_back(r));
      W32C(r.at, 0);
      if (r.kind == kDelegate) {
        W32C(r.at + 4, R32(kNoName));
        W32C(r.at + 8, 0);
      }
      return;
    }
    if (!(now & kUnreachable)) return;
    if (flags.fetch_and(~__builtin_bswap32(kUnreachable), std::memory_order_relaxed) & __builtin_bswap32(kUnreachable)) stack.push_back(r.object);
  }

  void Add(uint8_t* base, u32 at, u32 object, u32 kind) {
    if (!object || (object >= low && object < high)) return;
    FETCH(object + 8);
    if (count == kAhead) {
      const Ref oldest = refs[head];
      refs[head] = {at, object, kind};
      head = (head + 1) % kAhead;
      return Resolve(base, oldest);
    }
    refs[(head + count++) % kAhead] = {at, object, kind};
  }

  void Flush(uint8_t* base) {
    for (; count; --count, head = (head + 1) % kAhead) Resolve(base, refs[head]);
  }

  // The class's own function appends its references to a list. 'list': 12 bytes of the guest stack.
  void Own(PPCContext& __restrict ctx, uint8_t* base, u32 object, u32 list) {
    ctx.r3.u64 = object;
    ctx.r4.u64 = list;
    Call(ctx, base, R32(R32(object) + 272));
    const u32 data = R32(list), n = R32(list + 4);
    for (u32 i = 0; i < n && int32_t(n) > 0; ++i) Add(base, 0, R32(data + i * 4), kKeep);
    W32(list + 4, 0);
  }

  void Follow(PPCContext& __restrict ctx, uint8_t* base, u32 object, u32 list) {
    ++followed;
    const u32 cls = R32(object + 52);
    if (R32(cls + 312) & 0x20000000u) Own(ctx, base, object, list);
    struct Level {
      u32 data, stride;
      int32_t left;
      u32 start;
    } levels[kMaxLevels];
    int level = 0;
    levels[0] = {object, 0, -1, 0};
    const u32 tokens = R32(cls + 316);
    u32 at = object, next = 0, ends = 0;
    for (;;) {
      for (; ends; --ends) {
        Level& l = levels[level];
        if (--l.left > 0) {
          at = l.data += l.stride;
          next = l.start;
          break;
        }
        if (level == 0) return;  // never in a good list
        at = levels[--level].data;
      }
      const u32 token = R32(tokens + next * 4), where = at + (token & 0xFFFFu);
      ++next;  // not inside R32: the macro uses its argument twice
      ends = token >> 24;
      switch ((token >> 16) & 0xFFu) {
        case 1: Add(base, where, R32(where), kPlain); break;
        case 2: Add(base, where, R32(where), kKeep); break;
        case 3: {
          const u32 data = R32(where);
          const int32_t n = int32_t(R32(where + 4));
          for (int32_t i = 0; i < n; ++i) Add(base, data + u32(i) * 4, R32(data + u32(i) * 4), kPlain);
          break;
        }
        case 4: {  // a list of structs: +1 their size, +2 where it goes on after them
          const u32 data = R32(where), n = R32(where + 4), skip = R32(tokens + (next + 1) * 4), size = R32(tokens + next * 4);
          if (level + 1 == kMaxLevels) return Bad(object, token);
          levels[++level] = {data, size, int32_t(n), next + 2};
          at = data;
          if (n) {
            next += 2;
            ends = 0;
          } else {  // an empty list still opens its level: 'ends' closes it
            next = (next + 1 + skip) & 0xFFFFFFu;
            ends = (R32(tokens + (next - 1) * 4) >> 24) - (skip >> 24);
          }
          break;
        }
        case 5:  // a fixed number of structs: +1 their size, +2 how many
          if (level + 1 == kMaxLevels) return Bad(object, token);
          levels[++level] = {where, R32(tokens + next * 4), int32_t(R32(tokens + (next + 1) * 4)), next + 2};
          at = where;
          next += 2;
          ends = 0;
          break;
        case 6: return;
        case 7: Add(base, where, R32(where), kDelegate); break;
        default: return Bad(object, token);
      }
    }
  }

  static void Bad(u32 object, u32 token) { REXLOG_ERROR("[gc] object {:08X}: unknown token {:08X}", object, token); }

  void Give() {
    std::lock_guard lock(g_lock);
    const size_t half = std::min<size_t>(stack.size() / 2, 1024);
    g_shared.insert(g_shared.end(), stack.end() - half, stack.end());
    stack.resize(stack.size() - half);
    g_shared_count.store(u32(g_shared.size()), std::memory_order_relaxed);
  }

  // 'joined': this thread is counted in g_active.
  bool Take(bool& joined) {
    std::lock_guard lock(g_lock);
    const size_t n = std::min<size_t>((g_shared.size() + 1) / 2, 256);
    stack.insert(stack.end(), g_shared.end() - n, g_shared.end());
    g_shared.resize(g_shared.size() - n);
    g_shared_count.store(u32(g_shared.size()), std::memory_order_relaxed);
    if (joined != (n != 0)) g_active += n ? 1 : -1;
    joined = n != 0;
    return joined;
  }

  // Until there is nothing left here nor in g_shared. Whoever adds work leaves only then, so nothing is forgotten.
  void Run(PPCContext& __restrict ctx, uint8_t* base, bool wait) {
    const u32 caller = ctx.r1.u32, sp = (caller - 0x80u) & ~0xFu, list = sp + 0x50;
    W32(sp, caller);
    ctx.r1.u64 = sp;
    for (u32 i = 0; i < 12; i += 4) W32(list + i, 0);
    low = R32(kPoolLow);
    high = R32(kPoolHigh);
    head = count = 0;
    followed = 0;
    nulls.clear();
    if (wait) first_ns = Since(g_begin);
    bool joined = !stack.empty();
    if (joined) {
      std::lock_guard lock(g_lock);
      ++g_active;
    }
    for (int idle = 0;;) {
      const auto start = Clock::now();
      u32 ring[kObjectsAhead], n = 0, first = 0, turn = 0;
      for (;;) {
        while (n < kObjectsAhead && !stack.empty()) {
          const u32 object = stack.back();
          stack.pop_back();
          for (u32 line = 0; line < 320; line += 64) FETCH(object + line);
          ring[(first + n++) % kObjectsAhead] = object;
        }
        if (n) {
          const u32 object = ring[first];
          first = (first + 1) % kObjectsAhead;
          --n;
          Follow(ctx, base, object, list);
          if ((++turn & 15) == 0 && stack.size() > kGive && g_shared_count.load(std::memory_order_relaxed) < kGive) Give();
        } else if (count) {
          Flush(base);
        } else {
          break;
        }
      }
      busy_ns += Since(start);
      last_ns = Since(g_begin);
      if (Take(joined)) {
        idle = 0;
        continue;
      }
      if (!wait) break;
      // Others may still give: wait for that, really asleep, they may need this core.
      bool over;
      while (!(over = Over()) && !g_shared_count.load(std::memory_order_relaxed)) {
        if (g_bench) std::this_thread::yield();  // Windows turns 20 us into much more
        else if (++idle > 64) std::this_thread::sleep_for(std::chrono::microseconds(20));
      }
      if (over) break;
      if (Take(joined)) idle = 0;
    }
    if (R32(list)) {
      W32(list + 8, 0);
      ctx.r3.u64 = list;
      ctx.r4.u64 = 0;
      ctx.r5.u64 = 4;
      sub_82450048(ctx, base);  // room for 0: frees it
    }
    ctx.r1.u64 = caller;
    std::lock_guard lock(g_lock);
    g_followed += followed;
    if (!wait) g_helped += followed;
    g_nulls.insert(g_nulls.end(), nulls.begin(), nulls.end());
  }

  static bool Over() {
    std::lock_guard lock(g_lock);
    return g_active == 0 && g_shared.empty();
  }
};

Marker g_markers[5];  // the four tasks, the game thread

int64_t g_mark_ns = 0, g_first_ns = 0;

std::vector<bool> Reached(const uint8_t* base) {
  const u32 data = R32(kObjects), n = R32(kObjects + 4);
  std::vector<bool> reached(n);
  for (u32 i = 0; i < n; ++i) {
    const u32 object = R32(data + i * 4);
    reached[i] = object && !(R32(object + 8) & kUnreachable);
  }
  return reached;
}

int64_t Mark(PPCContext& __restrict ctx, uint8_t* base, bool ours, bool dry, bool first) {
  g_first = first;
  for (Marker& m : g_markers) m.first_ns = m.last_ns = m.busy_ns = 0, m.followed = 0;
  g_ours = ours;
  g_dry = dry;
  g_followed = g_helped = 0;
  g_nulls.clear();
  Me3GcMarkBegins();
  const auto start = Clock::now();
  __imp__sub_824E4B58(ctx, base);
  g_ours = g_dry = g_first = false;
  return Since(start) - g_first_ns;
}

bool First() { return REXCVAR_GET(me3_gc_first_pass) && banjo::renut_gpu::Me3AbTargetOn(292); }

}  // namespace
void Me3GcChill() {  // more than the PC's last cache
  static std::vector<uint64_t> room((size_t{256} << 20) / 8);
  for (size_t i = 0; i < room.size(); i += 8) room[i] += i;
}
namespace {

void Bench(PPCContext& __restrict ctx, uint8_t* base, int rounds) {
  const uint64_t state = ctx.r3.u64, keep = ctx.r4.u64;
  const u32 caller = ctx.r1.u32, sp = (caller - 0xA0u) & ~0xFu;
  W32(sp, caller);
  ctx.r1.u64 = sp;
  std::vector<bool> before;
  int64_t first[2] = {};
  g_bench = true;
  size_t different = 0;
  for (int k = 0; k < rounds * 2; ++k) {
    const bool better = ((k + 1) >> 1) & 1;  // 0 1 1 0
    ctx.r3.u64 = sp + 0x50;
    sub_824E46A0(ctx, base);
    Me3GcChill();
    ctx.r3.u64 = sp + 0x50;
    ctx.r4.u64 = keep;
    Mark(ctx, base, true, true, better);
    first[better] += g_first_ns;
    std::vector<bool> now = Reached(base);
    if (k) for (size_t i = 0; i < now.size(); ++i) different += now[i] != before[i];
    before = std::move(now);
    ctx.r3.u64 = sp + 0x50;
    sub_824E48E8(ctx, base);
    W32C(kCollecting, 1);
  }
  g_bench = false;
  REXLOG_INFO("[gc] cold, {} each: first pass {:.2f} -> {:.2f} ms, {} followed, {} {}", rounds, first[0] / 1e6 / rounds, first[1] / 1e6 / rounds,
              g_followed, different, different ? "DIFFERENT" : "different");
  ctx.r1.u64 = caller;
  ctx.r3.u64 = state;
  ctx.r4.u64 = keep;
}

}  // namespace

// The first pass, a quarter of the table a task: roots and objects with a flag to keep go to the marking task's list, the rest is
// "unreachable" until something refers to it. Task: +12 from, +16 to, +20 flags to keep, +28 the marking task, +32 a list of classes.
REX_HOOK_RAW(sub_824E4500) {
  if (!g_first) return __imp__sub_824E4500(ctx, base);
  const u32 task = ctx.r3.u32, caller = ctx.r1.u32, sp = (caller - 0x80u) & ~0xFu;
  W32(sp, caller);
  ctx.r1.u64 = sp;
  sub_82464510(ctx, base);
  const u32 meta = ctx.r3.u32, to = R32(task + 16), keep_high = R32(task + 20), keep_low = R32(task + 24), marking = R32(task + 28);
  const bool keep_all = (keep_high & keep_low) == ~0u;
  const auto append = [&](u32 list, u32 value) {
    const u32 n = R32(list + 4);
    if (n < R32(list + 8)) {
      W32C(R32(list) + n * 4, value);
      W32C(list + 4, n + 1);
      return;
    }
    W32(sp + 0x50, value);
    ctx.r3.u64 = list;
    ctx.r4.u64 = sp + 0x50;
    sub_82629248(ctx, base);
  };
  for (u32 i = R32(task + 12); int32_t(i) < int32_t(to); ++i) {
    const u32 data = R32(kObjects);
    if (i + 24 < to)
      if (const u32 later = R32(data + (i + 24) * 4)) {
        FETCH(later + 8);
        FETCH(later + 52);
      }
    const u32 object = R32(data + i * 4);
    if (!object) continue;
    const u32 low = R32(object + 12);
    if (low & 0x4000u) {
      append(marking + 8, object);
    } else {
      u32 high = R32(object + 8);
      if (const u32 asks = R32(R32(object) + 0x40); asks != 0x8246B818u) {  // that one only reads the flag
        ctx.r3.u64 = object;
        Call(ctx, base, asks);
        high = R32(object + 8);
        if (ctx.r3.u32) W32C(object + 8, high |= kPendingKill);
      }
      if ((keep_all || (high & keep_high) || (R32(object + 12) & keep_low)) && !(high & kPendingKill)) append(marking + 8, object);
      else W32C(object + 8, high | kUnreachable);
    }
    if (const u32 cls = R32(object + 52); cls == meta && !(R32(object + 12) & 0x1000u))
      append(task + 32, R32(cls + 0xA8) & 0x20u ? object : 0);
  }
  ctx.r1.u64 = caller;
}

REX_HOOK_RAW(sub_824E3CA0) {
  if (!g_ours) return __imp__sub_824E3CA0(ctx, base);
  const u32 task = ctx.r3.u32, data = R32(task + 8), n = R32(task + 12);
  Marker& m = g_markers[R32(task + 4) & 3];
  m.stack.clear();
  for (u32 i = 0; i < n; ++i) m.stack.push_back(R32(data + i * 4));
  W32C(task + 12, 0);
  m.Run(ctx, base, true);
  if (!g_dry) Me3GcScan(base, R32(task + 4) & 3);
}

// The game thread asks a task's list of foreign references, again and again while the tasks run.
REX_HOOK_RAW(sub_824E43D0) {
  if (!g_ours) return __imp__sub_824E43D0(ctx, base);
  if (g_shared_count.load(std::memory_order_relaxed)) g_markers[4].Run(ctx, base, false);
  ctx.r3.u64 = 0;
}

REX_HOOK_RAW(sub_824E4970) {
  const auto start = Clock::now();
  __imp__sub_824E4970(ctx, base);
  g_first_ns = Since(start);
  g_begin = Clock::now();
}

REX_HOOK_RAW(sub_824E4B58) {
  if (const int rounds = REXCVAR_GET(me3_gc_mark_bench)) Bench(ctx, base, rounds);
  if (!REXCVAR_GET(me3_gc_mark_check)) {
    static bool turn = false;
    turn = !turn;
    const bool ours = REXCVAR_GET(me3_gc_mark) && banjo::renut_gpu::Me3AbTargetOn(286) && (turn || !REXCVAR_GET(me3_gc_mark_turns));
    g_mark_ns = Mark(ctx, base, ours, false, First());
    return;
  }
  // Ours sets nothing to null here; the game's does. After the game's, ours must find nothing left to set.
  static bool ours_first = false;
  ours_first = !ours_first;
  const uint64_t state = ctx.r3.u64, keep = ctx.r4.u64;
  const u32 caller = ctx.r1.u32, sp = (caller - 0xA0u) & ~0xFu;
  int64_t ns[2] = {};
  uint64_t followed = 0, helped = 0;
  std::vector<bool> reached[2];
  std::vector<Ref> nulls;
  for (int turn = 0; turn < 2; ++turn) {
    const bool ours = (turn == 0) == ours_first;
    if (turn) {  // a marking uses its state up
      W32(sp, caller);
      ctx.r1.u64 = sp;
      ctx.r3.u64 = sp + 0x50;
      sub_824E46A0(ctx, base);
    }
    ctx.r3.u64 = turn ? sp + 0x50 : state;
    ctx.r4.u64 = keep;
    ns[ours] = Mark(ctx, base, ours, ours, ours && First());
    reached[ours] = Reached(base);
    if (ours) {
      nulls = g_nulls;
      followed = g_followed;
      helped = g_helped;
    }
    if (turn) {
      ctx.r3.u64 = sp + 0x50;
      sub_824E48E8(ctx, base);
      ctx.r1.u64 = caller;
      W32C(kCollecting, 1);
    }
  }
  g_mark_ns = ns[0];
  size_t different = 0, left = 0, alive = 0;
  for (size_t i = 0; i < std::min(reached[0].size(), reached[1].size()); ++i) {
    alive += reached[0][i];
    if (reached[0][i] == reached[1][i]) continue;
    if (different++ < 8) {
      const u32 object = R32(R32(kObjects) + u32(i) * 4);
      REXLOG_WARN("[gc] DIFFERENT: object {:08X}, class {:08X}: reached by {} only", object, object ? R32(object + 52) : 0, reached[1][i] ? "us" : "the game");
    }
  }
  for (const Ref& r : nulls) left += R32(r.at) != 0;
  REXLOG_INFO("[gc] check, {} first: {} of {} objects reached, {} different; {} references to null, {} of them the game did not set; marking: "
              "ours {:.2f} ms ({} followed, {} by the game thread), the game's {:.2f} ms", ours_first ? "ours" : "the game's", alive,
              reached[0].size(), different + (reached[0].size() != reached[1].size()), nulls.size(), left, ns[1] / 1e6, followed, helped, ns[0] / 1e6);
}

REX_HOOK_RAW(sub_824CFE88) {
  if (Me3GcPutOff(base, ctx.r4.u32 != 0)) return;
  if (!REXCVAR_GET(me3_gc_times)) {
    Me3GcCollect(ctx, base);
    return Me3GcCollected();
  }
  g_mark_ns = g_first_ns = 0;
  const u32 full = ctx.r4.u32;
  const auto start = Clock::now();
  Me3GcCollect(ctx, base);
  const int64_t all = Since(start);
  Me3GcCollected();
  REXLOG_INFO("[gc] {:.2f} ms: first pass {:.2f}, marking {:.2f} ({} followed by us, {} of them by the game thread), the rest {:.2f}; {} objects{}",
              all / 1e6, g_first_ns / 1e6, g_mark_ns / 1e6, g_followed, g_helped, (all - g_first_ns - g_mark_ns) / 1e6, R32(kObjects + 4),
              full ? ", full purge" : "");
  const auto ms = [](int64_t ns) { return ns / 1e6; };
  REXLOG_INFO("[gc] marking threads, from-to, work (followed): {:.1f}-{:.1f}, {:.1f} ({}) | {:.1f}-{:.1f}, {:.1f} ({}) | {:.1f}-{:.1f}, {:.1f} ({}) | "
              "{:.1f}-{:.1f}, {:.1f} ({}); game thread {:.1f} ms of work", ms(g_markers[0].first_ns), ms(g_markers[0].last_ns), ms(g_markers[0].busy_ns),
              g_markers[0].followed, ms(g_markers[1].first_ns), ms(g_markers[1].last_ns), ms(g_markers[1].busy_ns), g_markers[1].followed,
              ms(g_markers[2].first_ns), ms(g_markers[2].last_ns), ms(g_markers[2].busy_ns), g_markers[2].followed, ms(g_markers[3].first_ns),
              ms(g_markers[3].last_ns), ms(g_markers[3].busy_ns), g_markers[3].followed, ms(g_markers[4].busy_ns));
}
