// Mass Effect 3 - what comes after the marking of a garbage collection (2026-12-24, me3_gc_list A/B 287, me3_gc_no_wait A/B 288).
//
// sub_824CFE88 marks, then walks the whole object table (~163,000) for the objects nobody reached and tells each one to go
// (sub_824C0000). sub_824CF948, called every frame with a limit of 2 ms until it is done, walks the table twice more: once for the
// "is it done, finish it" step, once to delete. ~4 ms for each walk on the console, for a few hundred to a few thousand objects.
// me3_gc_list: the marking tasks each list the unreached objects of their quarter when they run out of work (Me3GcScan). An object
// can still be reached after that, so the list may hold too many, never too few: every visit looks at the flag again, like the game.
// The three walks then go through the list, in the same order, objects fetched ahead. The game's own state stays right all the time
// (its cursor is the table index), so either code can go on where the other stopped.
//
// me3_gc_no_wait: when the last object is gone, the game waits for the render thread and lets that wait for the GPU, twice, so that
// D3D memory waiting to be freed goes at once (sub_825C4DE8). sub_82B70258 frees the same lists at the end of every frame, so in
// play (the calls with a limit) the wait buys a frame or two at most. Purges without a limit (loads) keep it.
//
// me3_gc_list_check: compares the list with the whole table, and looks for forgotten objects when a purge is over.
// Notes: work/me3_perf_map/stutters_1224.md.
#include "../generated/default/sa2_pch.h"

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "me3_gc.h"

REXCVAR_DEFINE_BOOL(me3_gc_list, false, "ME3", "Garbage collection: the unreached objects from a list instead of three walks over all objects (A/B 287)");
REXCVAR_DEFINE_BOOL(me3_gc_no_wait, false, "ME3", "Garbage collection: no wait for the render thread and the GPU after a purge in play (A/B 288)");
REXCVAR_DEFINE_BOOL(me3_gc_list_check, false, "ME3", "Diagnostic: compare the list of unreached objects with the whole table, log '[gc]'");
REXCVAR_DEFINE_BOOL(me3_gc_told_classes, false, "ME3", "Diagnostic: time of telling objects to go per class, log '[gc-told]' (needs me3_gc_list)");
REXCVAR_DEFINE_BOOL(me3_gc_told_cold, false, "ME3", "Diagnostic: empty the PC's cache before the objects are told to go");
REXCVAR_DECLARE(bool, me3_gc_times);

REX_EXTERN(__imp__sub_824CFE88);
REX_EXTERN(__imp__sub_824CF948);
REX_EXTERN(__imp__sub_825C4DE8);
REX_EXTERN(sub_824CF948);
REX_EXTERN(sub_825C4DE8);
REX_EXTERN(sub_824E46A0);
REX_EXTERN(sub_824E4B58);
REX_EXTERN(sub_824E48E8);
REX_EXTERN(sub_824C0000);
REX_EXTERN(sub_824C0128);
REX_EXTERN(sub_82450048);
REX_EXTERN(sub_82629248);
REX_EXTERN(sub_83148180);

namespace banjo::renut_gpu {
bool Me3AbTargetOn(int target);
}

namespace {

using u32 = uint32_t;
using Clock = std::chrono::steady_clock;

#define R32(a) REX_LOAD_U32(a)
#define R8(a) REX_LOAD_U8(a)
#define W32(a, v) REX_STORE_U32(a, v)     // the guest stack
#define W32C(a, v) REX_STORE_U32_C(a, v)  // anything else
#define FETCH(a) __builtin_prefetch(REX_RAW_ADDR(a))

constexpr u32 kObjects = 0x83B0FD28u;       // the object table: data, count
constexpr u32 kNotDone = 0x83B0FD64u;       // objects whose render resources were still in use: data, count, room
constexpr u32 kNotDoneCount = 0x83AFB388u;
constexpr u32 kFinishing = 0x83AFB368u;     // the state of a purge: begun,
constexpr u32 kDeleting = 0x83AFB36Cu;      //   every object finished,
constexpr u32 kPending = 0x83AFB370u;       //   there is something to purge,
constexpr u32 kCursor = 0x83AFB374u;        //   the next index,
constexpr u32 kFirst = 0x83AFB378u;         //   the first index that is ever collected,
constexpr u32 kDeleted = 0x83AFB398u;       //   deleted so far
constexpr u32 kCollecting = 0x83AF916Cu, kTemplate = 0x83AF9184u, kInDelete = 0x83AF31F4u;
constexpr u32 kBefore = 0x83A5E9D8u, kAfter = 0x83A5E9B0u;  // ten functions each
constexpr u32 kLog = 0x83AE1118u, kMalloc = 0x83AE110Cu, kHook = 0x83AF9194u;
constexpr u32 kUnreachable = 2u;  // in the high word of the flags
constexpr auto kLimit = std::chrono::microseconds(2000);

std::vector<u32> g_part[4];     // from the tasks
u32 g_part_end[4] = {};         // 0: not scanned
u32 g_scanned = 0;              // the table's size at that time
std::vector<u32> g_list;        // indices, ascending
bool g_valid = false;           // g_list belongs to the purge that is going on
bool g_in_purge = false;

struct Times {
  int64_t told_ns = 0, chains_ns = 0, finish_ns = 0, delete_ns = 0, most_ns = 0, wait_ns = 0, last_wait_ns = 0;
  u32 told = 0, calls = 0;
  bool limited = false;
} g_times;

int64_t Since(Clock::time_point t) { return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t).count(); }
void Call(PPCContext& __restrict ctx, uint8_t* base, u32 target) { REX_CALL_INDIRECT_FUNC(target); }
void Virtual(PPCContext& __restrict ctx, uint8_t* base, u32 object, u32 offset) {
  ctx.r3.u64 = object;
  Call(ctx, base, R32(R32(object) + offset));
}
bool Unreached(const uint8_t* base, u32 object) { return object && (R32(object + 8) & kUnreachable); }

void Scan(uint8_t* base, u32 from, u32 to, std::vector<u32>& out) {
  constexpr u32 kFar = 24;
  const u32 data = R32(kObjects);
  for (u32 i = from; i < to; ++i) {
    if (i + kFar < to)
      if (const u32 later = R32(data + (i + kFar) * 4)) FETCH(later + 8);
    if (Unreached(base, R32(data + i * 4))) out.push_back(i);
  }
}

u32 PartStart(u32 first, u32 count, u32 part) { return count <= first ? count : first + u32(uint64_t(count - first) * part / 4); }

void MakeList(uint8_t* base) {
  const u32 first = R32(kFirst), count = R32(kObjects + 4);
  g_list.clear();
  g_scanned = count;
  for (u32 i = 0; i < 4; ++i) {
    const u32 from = PartStart(first, count, i), to = PartStart(first, count, i + 1);
    if (g_part_end[i] == to && to) g_list.insert(g_list.end(), g_part[i].begin(), g_part[i].end());
    else Scan(base, from, to, g_list);  // the game's marking, or the table grew
  }
  if (!REXCVAR_GET(me3_gc_list_check)) return;
  std::vector<u32> all, ours;
  Scan(base, first, count, all);
  const u32 data = R32(kObjects);
  for (const u32 i : g_list)
    if (Unreached(base, R32(data + i * 4))) ours.push_back(i);
  const bool same = all == ours;
  REXLOG_INFO("[gc] list check: {} unreached objects in the table, {} in the list ({} listed), {}", all.size(), ours.size(), g_list.size(),
              same ? "the same" : "DIFFERENT");
}

// visit(index, object) for every unreached object from the cursor on; false = stop there. The cursor stands on the object during
// the visit and behind it afterwards, as in the game. Returns true at the end of the table.
template <typename Visit>
bool Walk(uint8_t* base, Visit&& visit) {
  size_t p = std::lower_bound(g_list.begin(), g_list.end(), R32(kCursor)) - g_list.begin();
  for (;; ++p) {
    // new objects behind the scanned part are looked at one by one; there are few
    u32 index = p < g_list.size() ? g_list[p] : std::max(g_scanned, R32(kCursor));
    if (p >= g_list.size())
      while (index < R32(kObjects + 4) && !Unreached(base, R32(R32(kObjects) + index * 4))) ++index;
    const u32 count = R32(kObjects + 4), data = R32(kObjects);
    if (index >= count) {
      W32C(kCursor, count);
      return true;
    }
    if (p + 4 < g_list.size())
      if (const u32 later = R32(data + g_list[p + 4] * 4))
        for (u32 line = 0; line < 320; line += 64) FETCH(later + line);
    W32C(kCursor, index);
    const u32 object = R32(data + index * 4);
    const bool go_on = !Unreached(base, object) || visit(index, object);
    W32C(kCursor, index + 1);
    if (!go_on) return index + 1 >= R32(kObjects + 4);
  }
}

// sub_824CF948
void Purge(PPCContext& __restrict ctx, uint8_t* base, bool limited) {
  if (!R32(kPending)) return;
  const u32 caller = ctx.r1.u32, sp = (caller - 0x80u) & ~0xFu;
  W32(sp, caller);
  ctx.r1.u64 = sp;
  W32C(kCollecting, 1);
  W32C(kFinishing, 1);
  const auto start = Clock::now();
  bool late = false;
  auto Late = [&] { return late = limited && Clock::now() - start > kLimit; };

  if (!R32(kDeleting)) {
    const bool end = Walk(base, [&](u32, u32 object) {
      Virtual(ctx, base, object, 48);  // has the render thread let go of it?
      if (ctx.r3.u32) {
        ctx.r3.u64 = object;
        sub_824C0128(ctx, base);
      } else {
        ctx.r3.u64 = kNotDone;
        ctx.r4.u64 = kCursor;
        sub_82629248(ctx, base);
        W32C(kNotDoneCount, R32(kNotDoneCount) + 1);
      }
      return !Late();
    });
    if (end) {
      while (int32_t(R32(kNotDoneCount)) > 0) {
        for (u32 i = 0; int32_t(i) < int32_t(R32(kNotDoneCount));) {
          const u32 object = R32(R32(kObjects) + R32(R32(kNotDone) + i * 4) * 4);
          Virtual(ctx, base, object, 48);
          if (ctx.r3.u32) {
            ctx.r3.u64 = object;
            sub_824C0128(ctx, base);
            const u32 left = R32(kNotDoneCount) - 1, data = R32(kNotDone);
            W32C(kNotDoneCount, left);
            W32C(data + i * 4, R32(data + left * 4));
          } else {
            ++i;
          }
          if (Late()) break;
        }
        if (limited) break;
        if (int32_t(R32(kNotDoneCount)) > 0) {
          ctx.r3.u64 = 0;
          sub_83148180(ctx, base);  // Sleep(0)
        }
      }
      if (!R32(kNotDoneCount)) {
        W32C(kNotDone + 4, 0);
        if (R32(kNotDone + 8) != 256) {
          W32C(kNotDone + 8, 256);
          ctx.r3.u64 = kNotDone;
          ctx.r4.u64 = 256;
          ctx.r5.u64 = 4;
          sub_82450048(ctx, base);
        }
        W32C(kCursor, R32(kFirst));
        W32C(kDeleting, 1);
      }
    }
    g_times.finish_ns += Since(start);
  }

  if (R32(kDeleting) && !late) {
    const auto start_delete = Clock::now();
    const bool end = Walk(base, [&](u32, u32 object) {
      const u32 before = R32(kTemplate);
      W32C(kTemplate, (R32(object + 12) & 0x200u) ? 1 : 0);
      W32C(kInDelete, 1);
      ctx.r4.u64 = 1;
      Virtual(ctx, base, object, 0);
      W32C(kTemplate, before);
      W32C(kInDelete, 0);
      W32C(kDeleted, R32(kDeleted) + 1);
      return !Late();
    });
    if (end) {
      W32C(kCursor, R32(kFirst));
      W32C(kFinishing, 0);
      W32C(kDeleting, 0);
      W32C(kPending, 0);
    }
    g_times.delete_ns += Since(start_delete);
  }

  W32C(kCollecting, 0);
  const bool over = !R32(kFinishing) && !R32(kDeleting) && !R32(kPending) && R32(kCursor) == R32(kFirst);
  if (over || !limited) {
    sub_825C4DE8(ctx, base);
    ctx.r3.u64 = R32(kMalloc);
    ctx.r4.u64 = 0;
    ctx.r5.u64 = 0;
    Call(ctx, base, R32(R32(ctx.r3.u32) + 48));
  }
  ctx.r1.u64 = caller;
}

// me3_gc_told_classes
std::string Name(const uint8_t* base, u32 object) {
  if (object < 0x40000000u || object >= 0xE0000000u) return "?";
  const u32 entry = R32(object + 0x2C);
  if (entry < 0x40000000u || entry >= 0xE0000000u) return "?";
  const bool narrow = !(R32(entry) & 0x40000000u);
  std::string text;
  for (u32 i = 0; i < 48; ++i) {
    const u32 c = narrow ? R8(entry + 8 + i) : R8(entry + 9 + 2 * i);
    if (c < 32 || c > 126) break;
    text += char(c);
  }
  return text;
}
struct Told { u32 count = 0, function = 0; int64_t ns = 0; };
std::unordered_map<u32, Told> g_told;  // by class, all collections so far
void ReportTold(const uint8_t* base) {
  std::vector<std::pair<u32, Told>> all(g_told.begin(), g_told.end());
  std::sort(all.begin(), all.end(), [](auto& a, auto& b) { return a.second.ns > b.second.ns; });
  int64_t ns = 0;
  u32 count = 0;
  for (auto& [c, t] : all) ns += t.ns, count += t.count;
  REXLOG_INFO("[gc-told] so far {} objects of {} classes, {:.2f} ms", count, all.size(), ns / 1e6);
  for (size_t i = 0; i < std::min<size_t>(all.size(), 45); ++i) {
    const auto& [c, t] = all[i];
    REXLOG_INFO("[gc-told]  {:6} x {:6.0f} ns = {:7.2f} ms  {:08X}  {}", t.count, double(t.ns) / t.count, t.ns / 1e6, t.function, Name(base, c));
  }
}

// How deep the unreached objects are in the two chains sub_824CB0B0 takes them out of, and how long all the chains are.
void ReportChains(const uint8_t* base) {
  constexpr u32 kByName = 0x83A3E9B0u, kByOuter = 0x83A1E9B0u, kSlots = 0x8000u;
  for (const u32 next : {0x10u, 0x14u}) {
    const u32 table = next == 0x10 ? kByName : kByOuter;
    u32 nodes = 0, used = 0, longest = 0, found = 0, missing = 0;
    uint64_t steps = 0;
    for (u32 i = 0; i < kSlots; ++i) {
      u32 n = 0;
      for (u32 o = R32(table + i * 4); o; o = R32(o + next)) ++n;
      nodes += n, used += n != 0, longest = std::max(longest, n);
    }
    for (const u32 index : g_list) {
      const u32 object = R32(R32(kObjects) + index * 4);
      if (!Unreached(base, object)) continue;
      const u32 a = R32(object + 0x2C), b = R32(object + 0x30);
      const u32 slot = (next == 0x10 ? a ^ b : u32(int32_t(R32(object + 0x28)) >> 4) ^ b ^ a) & (kSlots - 1);
      u32 n = 1, o = R32(table + slot * 4);
      for (; o && o != object; o = R32(o + next)) ++n;
      if (o) ++found, steps += n; else ++missing;
    }
    REXLOG_INFO("[gc-told] chains {}: {} objects in {} of {} slots, longest {}; the {} unreached ones stand at {:.1f} on average, {} not in it",
                next == 0x10 ? "by name" : "by owner", nodes, used, kSlots, longest, found, found ? double(steps) / found : 0.0, missing);
  }
}

// sub_824CFE88
void CollectOurs(PPCContext& __restrict ctx, uint8_t* base) {
  const uint64_t keep = ctx.r3.u64;
  const bool full = ctx.r4.u32 != 0;
  const u32 caller = ctx.r1.u32, sp = (caller - 0xD0u) & ~0xFu, state = sp + 0x60;
  W32(sp, caller);
  ctx.r1.u64 = sp;
  for (u32 i = 0; i < 10; ++i)
    if (const u32 f = R32(kBefore + i * 4)) Call(ctx, base, f);
  ctx.r4.u64 = 0x4B;
  Virtual(ctx, base, R32(kLog), 32);
  W32C(kCollecting, 1);
  if (R32(kFinishing) || R32(kPending)) {
    ctx.r3.u64 = 0;
    sub_824CF948(ctx, base);
  }
  g_valid = false;
  g_times = {};
  ctx.r3.u64 = state;
  sub_824E46A0(ctx, base);
  ctx.r3.u64 = state;
  ctx.r4.u64 = keep;
  sub_824E4B58(ctx, base);
  ctx.r3.u64 = state;
  sub_824E48E8(ctx, base);

  const bool by_class = REXCVAR_GET(me3_gc_told_classes);
  auto start = Clock::now();
  MakeList(base);
  if (by_class && g_list.size() > 100) {
    ReportChains(base);
    start = Clock::now();
  }
  if (REXCVAR_GET(me3_gc_told_cold)) {
    Me3GcChill();
    start = Clock::now();
  }
  Me3GcUnhashBegin(base, g_list);
  g_times.chains_ns = Since(start);
  // The cursor belongs to the purge: this walk has its own index.
  const u32 kept = R32(kCursor);
  size_t visited = 0;
  W32C(kCursor, R32(kFirst));
  Walk(base, [&](u32, u32 object) {
    const u32 at = R32(kCursor);
    // the object's line in its package's export table, which BeginDestroy clears
    if (const size_t later = ++visited + 6; later < g_list.size())
      if (const u32 other = R32(R32(kObjects) + g_list[later] * 4))
        if (const u32 linker = R32(other + 0x1C)) __builtin_prefetch(REX_RAW_ADDR(R32(linker + 0xF0) + R32(other + 0x20) * 0x5C + 0x30), 1);
    W32C(kCursor, kept);
    const u32 cls = R32(object + 52), function = R32(R32(object) + 0x2C);
    const auto one = by_class ? Clock::now() : Clock::time_point{};
    ctx.r3.u64 = object;
    sub_824C0000(ctx, base);
    if (by_class) {
      Told& t = g_told[cls];
      ++t.count;
      t.function = function;
      t.ns += Since(one);
    }
    W32C(kCursor, at);
    ++g_times.told;
    return true;
  });
  W32C(kCursor, kept);
  g_times.told_ns = Since(start);
  Me3GcUnhashEnd(base);
  if (by_class && g_times.told > 100) ReportTold(base);
  g_valid = true;

  ctx.r4.u64 = 0x5B;
  Virtual(ctx, base, R32(kLog), 32);
  if (const u32 hook = R32(kHook)) Virtual(ctx, base, hook, 12);
  W32C(kPending, 1);
  W32C(kDeleted, 0);
  if (full) {
    ctx.r3.u64 = 0;
    sub_824CF948(ctx, base);
  }
  W32C(kCollecting, 0);
  for (u32 i = 0; i < 10; ++i)
    if (const u32 f = R32(kAfter + i * 4)) Call(ctx, base, f);
  ctx.r1.u64 = caller;
}

}  // namespace

void Me3GcMarkBegins() { std::fill(std::begin(g_part_end), std::end(g_part_end), 0u); }

void Me3GcScan(uint8_t* base, u32 part) {
  if (!REXCVAR_GET(me3_gc_list)) return;
  const u32 first = R32(kFirst), count = R32(kObjects + 4), to = PartStart(first, count, part + 1);
  g_part[part].clear();
  Scan(base, PartStart(first, count, part), to, g_part[part]);
  g_part_end[part] = to;
}

void Me3GcCollect(PPCContext& __restrict ctx, uint8_t* base) {
  if (REXCVAR_GET(me3_gc_list) && banjo::renut_gpu::Me3AbTargetOn(287)) return CollectOurs(ctx, base);
  g_valid = false;
  g_times = {};
  __imp__sub_824CFE88(ctx, base);
}

REX_HOOK_RAW(sub_824CF948) {
  if (!R32(kPending)) return;
  const bool limited = ctx.r3.u32 != 0, ours = g_valid;
  const auto start = Clock::now();
  g_in_purge = true;
  g_times.limited = limited;
  g_times.last_wait_ns = 0;
  if (ours) Purge(ctx, base, limited);
  else __imp__sub_824CF948(ctx, base);
  g_in_purge = false;
  ++g_times.calls;
  const int64_t ns = Since(start) - g_times.last_wait_ns;
  g_times.most_ns = std::max(g_times.most_ns, ns);
  static int64_t total = 0;
  total += ns;
  if (R32(kPending)) return;
  g_valid = false;
  if (REXCVAR_GET(me3_gc_list_check)) {
    std::vector<u32> left;
    Scan(base, R32(kFirst), R32(kObjects + 4), left);
    if (left.empty()) REXLOG_INFO("[gc] purge check: nothing left behind, {}", ours ? "ours" : "the game's");
    else REXLOG_ERROR("[gc] purge check: DIFFERENT, {} objects left behind, {}, first index {}", left.size(), ours ? "ours" : "the game's", left[0]);
  }
  if (REXCVAR_GET(me3_gc_times))
    REXLOG_INFO("[gc] purge over ({}, {}): {} objects, {:.2f} ms in {} calls, longest {:.2f}; told to go {:.2f} ({} objects, list and chains {:.2f}); waited for the "
                "render thread {:.2f} ms", ours ? "ours" : "the game's", limited ? "in play" : "all at once", R32(kDeleted), total / 1e6, g_times.calls,
                g_times.most_ns / 1e6, g_times.told_ns / 1e6, g_times.told, g_times.chains_ns / 1e6, g_times.wait_ns / 1e6);
  total = 0;
}

REX_HOOK_RAW(sub_825C4DE8) {
  if (g_in_purge && g_times.limited && REXCVAR_GET(me3_gc_no_wait) && banjo::renut_gpu::Me3AbTargetOn(288)) return;
  const auto start = Clock::now();
  __imp__sub_825C4DE8(ctx, base);
  g_times.last_wait_ns = Since(start);
  g_times.wait_ns += g_times.last_wait_ns;
}
