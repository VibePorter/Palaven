// Mass Effect 3 - removing a streamed level without a long frame (2026-12-24, me3_level_unload, A/B 285).
//
// When a level leaves the world, sub_828CE078 follows every reference from the world to find those into that level and clears them.
// For each object it reached, sub_828CDCB0 walked ALL properties of the object's class to find the few that hold references. Here:
//   - each class is walked once per call of sub_828CE078; what is left is a flat list of offsets (nothing outlives the call, so
//     no class can change under it);
//   - the objects behind the references are fetched ahead, all of one object's at a time;
//   - the order is the game's: same references cleared, same objects queued in the same order.
// +8 flags (low word bit 0x00800000: reached), +40 outer, +52 class; class +60 super, +96 first property;
// property +68 count, +72 size, +80 flags, +92 offset, +96 next, +128 inner property or struct.
// me3_level_unload_check compares with the game's walk object by object; me3_level_unload_times takes turns and logs both.
// Notes: work/me3_perf_map/stutters_1224.md. The garbage collection is in me3_gc_mark.cpp.
#include "../generated/default/sa2_pch.h"

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>

#include <chrono>
#include <cstdint>
#include <unordered_map>
#include <vector>

REXCVAR_DEFINE_BOOL(me3_level_unload, false, "ME3", "Removing a streamed level: references found by a list per class (A/B 285)");
REXCVAR_DEFINE_BOOL(me3_level_unload_check, false, "ME3", "Diagnostic: compare with the game's walk, log '[level-unload]'");
REXCVAR_DEFINE_BOOL(me3_level_unload_times, false, "ME3", "Diagnostic: our walk and the game's in turn, object by object; log both times");
REXCVAR_DECLARE(bool, me3_gc_times);  // me3_gc_mark.cpp

REX_EXTERN(__imp__sub_828CE078);
REX_EXTERN(__imp__sub_828CDFB8);
REX_EXTERN(sub_828CDCB0);
REX_EXTERN(sub_82A73198);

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

constexpr u32 kReached = 0x83B16938u, kQueue = 0x83B16944u;  // lists: data, count, room
constexpr u32 kStatics = 0x83B23AD8u;                        // bits 1, 2, 4: the three classes below are known
constexpr u32 kObjectProperty = 0x83B23AD4u, kStructProperty = 0x83B23AD0u, kArrayProperty = 0x83B23ACCu;
constexpr u32 kLevelKnown = 0x83B23A48u, kLevelClass = 0x83B23A44u;
constexpr u32 kPoolLow = 0x83AFB380u, kPoolHigh = 0x83AFB384u;  // objects that are never collected
constexpr u32 kReachedBit = 0x00800000u;

struct Op {
  u32 offset, inner;  // inner: 0 = one reference, else a list whose elements are this property
};
struct Ref {
  u32 at, object;
};
using Plan = std::vector<Op>;
std::unordered_map<u32, Plan> g_classes, g_elements;
std::unordered_map<u32, bool> g_is_level;
std::vector<Ref> g_refs;
bool g_inside = false;  // in sub_828CE078, with our walk

struct Counts {
  uint64_t objects = 0, refs = 0, cleared = 0, compared = 0, different = 0, of[2] = {};
  int64_t ns[2] = {};
} g_counts;

int64_t Since(Clock::time_point t) { return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t).count(); }
void Call(PPCContext& __restrict ctx, uint8_t* base, u32 target) { REX_CALL_INDIRECT_FUNC(target); }

bool IsA(const uint8_t* base, u32 cls, u32 wanted) {
  for (; cls; cls = R32(cls + 60))
    if (cls == wanted) return true;
  return false;
}

void AddClass(PPCContext& __restrict ctx, uint8_t* base, u32 cls, u32 at, Plan& plan);

void AddProperty(PPCContext& __restrict ctx, uint8_t* base, u32 property, u32 at, Plan& plan) {
  const u32 cls = R32(property + 52);
  if (IsA(base, cls, R32(kArrayProperty))) {
    ctx.r3.u64 = property;
    Call(ctx, base, R32(R32(property) + 436));  // may its elements hold references?
    if (ctx.r3.u32) return void(plan.push_back({at, R32(property + 128)}));
  }
  if (IsA(base, cls, R32(kStructProperty))) return AddClass(ctx, base, R32(property + 128), at, plan);
  if (IsA(base, cls, R32(kObjectProperty))) plan.push_back({at, 0});
}

void AddClass(PPCContext& __restrict ctx, uint8_t* base, u32 cls, u32 at, Plan& plan) {
  for (u32 p = R32(cls + 96); p; p = R32(p + 96)) {
    if (!(R32(p + 80) & 0x10000000u)) continue;
    const int32_t count = int32_t(R32(p + 68));
    for (int32_t i = 0; i < count; ++i) AddProperty(ctx, base, p, at + R32(p + 72) * u32(i) + R32(p + 92), plan);
  }
}

// References into g_refs, in the game's order.
void Collect(PPCContext& __restrict ctx, uint8_t* base, const Plan& plan, u32 at) {
  const u32 low = R32(kPoolLow), high = R32(kPoolHigh);
  for (const Op& op : plan) {
    const u32 where = at + op.offset;
    if (!op.inner) {
      const u32 object = R32(where);
      if (!object || (object >= low && object < high)) continue;
      FETCH(object + 8);
      FETCH(object + 52);
      g_refs.push_back({where, object});
      continue;
    }
    const int32_t count = int32_t(R32(where + 4));
    if (count <= 0) continue;
    const auto [found, fresh] = g_elements.try_emplace(op.inner);
    Plan& element = found->second;  // stays good when the map grows further down, the iterator does not
    if (fresh) AddProperty(ctx, base, op.inner, 0, element);
    const u32 data = R32(where), size = R32(op.inner + 72);
    for (int32_t i = 0; i < count; ++i) Collect(ctx, base, element, data + size * u32(i));
  }
}

const Plan& ClassPlan(PPCContext& __restrict ctx, uint8_t* base, u32 cls) {
  auto [found, fresh] = g_classes.try_emplace(cls);
  if (fresh) AddClass(ctx, base, cls, 0, found->second);
  return found->second;
}

// The level an object lies in: the first of itself, its outer, ... that is a level.
u32 LevelOf(const uint8_t* base, u32 object) {
  static u32 last_class = 0;
  static bool last = false;
  for (; object; object = R32(object + 40)) {
    const u32 cls = R32(object + 52);
    if (cls != last_class || g_is_level.empty()) {
      auto [found, fresh] = g_is_level.try_emplace(cls);
      if (fresh) found->second = IsA(base, cls, R32(kLevelClass));
      last_class = cls;
      last = found->second;
    }
    if (last) return object;
  }
  return 0;
}

void Push(PPCContext& __restrict ctx, uint8_t* base, u32 list, u32 item) {
  const u32 count = R32(list + 4);
  if (count < R32(list + 8)) {
    W32C(list + 4, count + 1);
    W32C(R32(list) + count * 4, item);
    return;
  }
  ctx.r3.u64 = list;
  ctx.r4.u64 = 1;
  sub_82A73198(ctx, base);  // the game's own add: grows the list
  if (const u32 slot = R32(list) + ctx.r3.u32 * 4) W32C(slot, item);
}

bool Clears(const uint8_t* base, u32 object, u32 level, bool inside) {
  const u32 in = LevelOf(base, object);
  return in && (inside ? in != level : in == level);
}

void Walk(PPCContext& __restrict ctx, uint8_t* base, u32 level, u32 object, bool inside) {
  g_refs.clear();
  Collect(ctx, base, ClassPlan(ctx, base, R32(object + 52)), object);
  for (const Ref& r : g_refs) {
    const bool reached = R32(r.object + 12) & kReachedBit;
    if (Clears(base, r.object, level, inside)) {
      W32C(r.at, 0);
      ++g_counts.cleared;
    }
    if (!reached) Push(ctx, base, kQueue, r.object);
  }
  g_counts.refs += g_refs.size();
}

void Theirs(PPCContext& __restrict ctx, uint8_t* base, u32 level, u32 object, bool inside) {
  ctx.r3.u64 = level;
  ctx.r4.u64 = object;
  ctx.r5.u64 = R32(object + 52);
  ctx.r6.u64 = inside;
  ctx.r7.u64 = object;
  sub_828CDCB0(ctx, base);
}

// What we would do, then the game's walk, then: did it do the same?
void Check(PPCContext& __restrict ctx, uint8_t* base, u32 level, u32 object, bool inside) {
  g_refs.clear();
  Collect(ctx, base, ClassPlan(ctx, base, R32(object + 52)), object);
  std::vector<u32> queued, after;
  for (const Ref& r : g_refs) {
    after.push_back(Clears(base, r.object, level, inside) ? 0 : r.object);
    if (!(R32(r.object + 12) & kReachedBit)) queued.push_back(r.object);
    g_counts.cleared += !after.back();
  }
  const u32 before = R32(kQueue + 4);
  Theirs(ctx, base, level, object, inside);
  bool same = R32(kQueue + 4) == before + queued.size();
  for (size_t i = 0; same && i < queued.size(); ++i) same = R32(R32(kQueue) + (before + u32(i)) * 4) == queued[i];
  for (size_t i = 0; same && i < after.size(); ++i) same = R32(g_refs[i].at) == after[i];
  g_counts.refs += g_refs.size();
  ++g_counts.compared;
  if (!same && g_counts.different++ < 16) {
    REXLOG_WARN("[level-unload] DIFFERENT: object {:08X}, class {:08X}: we queue {}, the game {}; {} references", object, R32(object + 52),
                queued.size(), R32(kQueue + 4) - before, g_refs.size());
  }
}

}  // namespace

// One object: mark it reached, let it prepare, follow its references.
REX_HOOK_RAW(sub_828CDFB8) {
  if (!g_inside || (R32(kStatics) & 7) != 7 || !(R32(kLevelKnown) & 1) || !R32(kArrayProperty) || !R32(kStructProperty) ||
      !R32(kObjectProperty) || !R32(kLevelClass)) {
    return __imp__sub_828CDFB8(ctx, base);
  }
  const u32 level = ctx.r3.u32, object = ctx.r4.u32, caller = ctx.r1.u32, sp = (caller - 0x80u) & ~0xFu;
  const u32 flags = R32(object + 12);
  if (flags & kReachedBit) return;
  W32(sp, caller);
  ctx.r1.u64 = sp;
  W32C(object + 12, flags | kReachedBit);
  Push(ctx, base, kReached, object);
  ctx.r3.u64 = object;
  ctx.r4.u64 = level;
  Call(ctx, base, R32(R32(object) + 336));
  bool inside = false;
  for (u32 outer = R32(object + 40); outer && !inside; outer = R32(outer + 40)) inside = outer == level;
  ++g_counts.objects;
  if (REXCVAR_GET(me3_level_unload_check)) {
    Check(ctx, base, level, object, inside);
  } else if (REXCVAR_GET(me3_level_unload_times)) {
    static u32 turn = 0;
    const bool ours = (++turn * 2654435761u) >> 31;
    const auto start = Clock::now();
    ours ? Walk(ctx, base, level, object, inside) : Theirs(ctx, base, level, object, inside);
    g_counts.ns[ours] += Since(start);
    ++g_counts.of[ours];
  } else {
    Walk(ctx, base, level, object, inside);
  }
  ctx.r1.u64 = caller;
}

REX_HOOK_RAW(sub_828CE078) {
  const bool check = REXCVAR_GET(me3_level_unload_check), times = REXCVAR_GET(me3_level_unload_times);
  const bool on = check || times || (REXCVAR_GET(me3_level_unload) && banjo::renut_gpu::Me3AbTargetOn(285));
  if (!on) {
    if (!REXCVAR_GET(me3_gc_times)) return __imp__sub_828CE078(ctx, base);
    const auto start = Clock::now();
    __imp__sub_828CE078(ctx, base);
    REXLOG_INFO("[level-unload] the game's: {:.2f} ms, {} objects reached", Since(start) / 1e6, g_counts.objects);
    return;
  }
  g_classes.clear();
  g_elements.clear();
  g_is_level.clear();
  g_counts = Counts{};
  g_inside = true;
  const auto start = Clock::now();
  __imp__sub_828CE078(ctx, base);
  g_inside = false;
  if (!check && !times && !REXCVAR_GET(me3_gc_times)) return;
  const Counts& c = g_counts;
  REXLOG_INFO("[level-unload] {:.2f} ms: {} objects, {} classes, {} references, {} cleared; {} compared, {} different; ns an object: ours {:.0f}, "
              "the game's {:.0f}", Since(start) / 1e6, c.objects, g_classes.size(), c.refs, c.cleared, c.compared, c.different,
              double(c.ns[1]) / double(c.of[1] ? c.of[1] : 1), double(c.ns[0]) / double(c.of[0] ? c.of[0] : 1));
}
