// Mass Effect 3 - the game thread's first tick loop over all actors (2026-12-24, me3_actor_ticks, A/B 273).
//
// sub_82773D10 ticks every actor of the first group and hands the others to the later groups. For most actors a tick does
// nothing, yet costs six virtual calls and a search for the script event "Tick" by name. Here the loop is our own:
//   - an actor whose tick is provably empty gets what the tick would write (its frame bit, timers, life) and no call;
//   - what decides that per class is kept in a small table, filled again every frame, so nothing in it can go stale;
//   - components are fetched ahead (the game's own hint in 827706F0 fetches the list of pointers, not the component).
// An empty tick: AActor's own functions at the slots below, no script Tick, no running state code, no physics, no timer due.
//   +8 bit 61 pending kill, +24 state frame, +52 class, +84 / +88 components, +72 / +76 others that tick, +108 / +112 timers
//   +356 time scale, +392 / +396 tick rate, +420 life left, +484 / +492 flags, +496 physics, +497 / +498 roles, +501 group
// me3_actor_ticks_check runs the game's tick of every actor held for empty and compares the whole object.
// me3_actor_ticks_times takes turns, frame by frame, with the game's loop and logs the time of both.
// Notes: work/me3_perf_map/actor_ticks_1224.md.
#include "../generated/default/sa2_pch.h"

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#include "me3_actor_updates.h"

REXCVAR_DEFINE_BOOL(me3_actor_ticks, false, "ME3",
                    "Tick loop over all actors: no calls for actors whose tick does nothing (A/B 273)");
REXCVAR_DEFINE_BOOL(me3_actor_ticks_check, false, "ME3",
                    "Diagnostic: run the game's tick for actors held for idle as well, compare the objects, log '[actor-ticks]'");
REXCVAR_DEFINE_BOOL(me3_actor_ticks_times, false, "ME3",
                    "Diagnostic: our tick loop and the game's in turn, frame by frame; '[actor-ticks]' logs the time of both");

REX_EXTERN(__imp__sub_82773D10);
REX_EXTERN(sub_827762D8);
REX_EXTERN(sub_827709C8);
REX_EXTERN(sub_827708C8);
REX_EXTERN(sub_82A73198);
REX_EXTERN(sub_824C1D28);

namespace banjo::renut_gpu {
bool Me3AbTargetOn(int target);
}

namespace {

using u8 = uint8_t;
using u32 = uint32_t;
using Clock = std::chrono::steady_clock;

#define R8(a) REX_LOAD_U8(a)
#define R32(a) REX_LOAD_U32(a)
#define RF(a) double(std::bit_cast<float>(R32(a)))
#define W32(a, v) REX_STORE_U32(a, v)     // the guest stack
#define W32C(a, v) REX_STORE_U32_C(a, v)  // anything else
#define WFC(a, v) W32C(a, std::bit_cast<u32>(float(v)))
#define FETCH(a) __builtin_prefetch(REX_RAW_ADDR(a))

constexpr u32 kWorld = 0x83AFC380u;     // +328 the frame bit, +332 the tick group
constexpr u32 kEngine = 0x83AFBCC4u;
constexpr u32 kSpread = 0x83AFBE90u;    // > 0: far actors tick every second frame only
constexpr u32 kGroups = 0x83B15DD8u;    // four times: list of actors, list of components (12 bytes each)
constexpr u32 kName = u32((-32238 * 65536) + 32120 + (13 * 65536) - 4744);  // "Tick", as sub_82776250 builds it
// Written in two parts: tools/direct_calls.py takes any whole address in the code for a hook and stops inlining that function.
constexpr u32 Code(u32 low) { return 0x82000000u + low; }
constexpr u32 kNothing = Code(0xBC9D08);  // an empty function
constexpr u32 kFrameBit = 0x08000000u;

struct Kind {
  u32 frame = 0, vtable = 0, cls = 0, state = 0;
  bool plain = false;
};
Kind g_kinds[512];
u32 g_frame = 0;

struct Counts {
  uint64_t frames = 0, seen = 0, ticked = 0, quiet = 0, components = 0, component_calls = 0, kinds = 0, compared = 0, different = 0;
  uint64_t why[8] = {};  // other class or script Tick, tick rate, role, state code, timer, life, physics, rest
  uint64_t frames_of[2] = {};
  int64_t ns[2] = {};
};
Counts t_counts;
// The check: what each class costs and why its actors are not idle.
struct Class {
  uint64_t ticks = 0, script = 0;
  int64_t ns = 0;
  uint64_t why[8] = {}, physics[16] = {};
  u32 vtable = 0, tick_event = 0;
};
std::unordered_map<u32, Class> g_classes;
int g_why = 0;

std::string Name(const u8* base, u32 object) {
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
Clock::time_point t_since;

void Call(PPCContext& __restrict ctx, u8* base, u32 target) { REX_CALL_INDIRECT_FUNC(target); }

// Has this class (in this state) AActor's own functions where a tick calls them, and no script Tick?
bool Plain(PPCContext& __restrict ctx, u8* base, u32 actor, bool count) {
  const u32 vtable = R32(actor), cls = R32(actor + 52), frame = R32(actor + 24), state = frame ? R32(frame + 44) : 0;
  u32 at = ((vtable >> 2) * 2654435761u ^ (cls >> 3) * 2246822519u ^ (state >> 3) * 3266489917u) >> 23;
  for (int tries = 0; tries < 8; ++tries, at = (at + 1) & 511) {
    Kind& k = g_kinds[at];
    if (k.frame == g_frame) {
      if (k.vtable == vtable && k.cls == cls && k.state == state) return k.plain;
      continue;
    }
    bool plain = R32(vtable + 476) == Code(0x76CDF0) && R32(vtable + 284) == Code(0x8111A0) && R32(vtable + 560) == Code(0x76C438) &&
                 R32(vtable + 568) == Code(0x76C890) && (R32(vtable + 276) == Code(0x49DE50) || R32(vtable + 276) == Code(0x60BF78));  // AActor's own filters, then calls it
    if (plain) {  // as sub_82776250 looks for it
      ctx.r3.u64 = actor;
      ctx.r4.u64 = uint64_t(kName) << 32;
      ctx.r5.u64 = 0;
      ctx.r6.u64 = 18;
      sub_824C1D28(ctx, base);
      const u32 function = ctx.r3.u32;
      plain = function && !(R32(function + 132) & 0x402u);  // sub_8249DE50 returns at once: neither script nor native
    }
    k = Kind{g_frame, vtable, cls, state, plain};
    if (count) ++t_counts.kinds;
    return plain;
  }
  return false;
}

// The whole of sub_8276CDF0 for an actor that has nothing to do. False: nothing was written, the game's code must run.
bool Quiet(PPCContext& __restrict ctx, u8* base, u32 actor, double delta, u32 bit, bool count) {
  const auto no = [&](int why) {
    if (count) ++t_counts.why[why], g_why = why;
    return false;
  };
  const u32 roles = R32(actor + 496);  // physics, remote role, role, ...
  const u32 physics = roles >> 24, remote = (roles >> 16) & 255, role = (roles >> 8) & 255;
  const u32 flags = R32(actor + 492);
  if (remote == 2 || role <= 1) return no(2);
  if (physics != 0 && role != 2) return no(6);
  if ((flags & 0x01000000u) || ((flags & 0x00400000u) && R32(actor + 448))) return no(7);
  if ((R32(R32(kEngine) + 1572) & 0x00100000u) && !(RF(actor + 392) == 0.0 && !(RF(actor + 396) > 0.0))) return no(1);
  if (const u32 frame = R32(actor + 24))
    if (R32(frame + 28) && (role >= 3 || (R32(R32(frame + 44) + 144) & 4u))) return no(3);
  if (!Plain(ctx, base, actor, count)) return no(0);
  const double life = RF(actor + 420);
  const double left = REX_FSUBS(life, delta);
  if (life != 0.0 && !(left > 9.999999747378752e-05)) return no(5);
  const int32_t timers = int32_t(R32(actor + 112));
  if (timers > 0) {  // +8 rate, +12 time so far, +16 speed, +20 object, +24 flags (40000000 stopped)
    const u32 list = R32(actor + 108);
    for (int pass = 0; pass < 2; ++pass) {
      for (int32_t i = 0; i < timers; ++i) {
        const u32 t = list + u32(i) * 28;
        const double old = RF(t + 12);
        const bool runs = !(R32(t + 24) & 0x40000000u);
        const double now = runs ? double(float(std::fma(RF(t + 16), delta, old))) : old;
        if (!pass) {
          const u32 object = R32(t + 20);
          const double rate = RF(t + 8);
          // Pending kill is asked of the object by a virtual call, so only the actor itself is safe to answer for.
          if (rate == 0.0 || object != actor || !(rate >= now)) return no(4);
        } else if (runs) {
          WFC(t + 12, now);
        }
      }
    }
  }
  if (life != 0.0) WFC(actor + 420, left);
  W32C(actor + 484, (R32(actor + 484) & ~kFrameBit) | (bit ? kFrameBit : 0));
  return true;
}

// The check: what Quiet leaves against what the game's tick leaves, over the whole object but +1AC, the time it was last
// drawn: the render thread writes that whenever it likes (me3_object_table.cpp), and no function of the tick does.
constexpr u32 kDrawn = 0x1AC;
bool Compare(PPCContext& __restrict ctx, u8* base, u32 actor, double delta, u32 bit, u32 type) {
  static u8 before[4096], ours[4096];
  const u32 size = std::min(R32(R32(actor + 52) + 72), 4096u);
  const int32_t timers = std::min(int32_t(R32(actor + 112)), 64);
  static u8 timers_before[64 * 28], timers_ours[64 * 28];
  const u32 list = R32(actor + 108), timer_bytes = timers > 0 ? u32(timers) * 28 : 0;
  std::memcpy(before, REX_RAW_ADDR(actor), size);
  if (timer_bytes) std::memcpy(timers_before, REX_RAW_ADDR(list), timer_bytes);
  if (!Quiet(ctx, base, actor, delta, bit, true)) return false;
  std::memcpy(ours, REX_RAW_ADDR(actor), size);
  if (timer_bytes) std::memcpy(timers_ours, REX_RAW_ADDR(list), timer_bytes);
  if (size < kDrawn + 4) return true;  // never so small: an AActor's own fields end after it
  std::memcpy(REX_RAW_ADDR(actor), before, kDrawn);
  std::memcpy(REX_RAW_ADDR(actor + kDrawn + 4), before + kDrawn + 4, size - kDrawn - 4);
  if (timer_bytes) std::memcpy(REX_RAW_ADDR(list), timers_before, timer_bytes);
  ctx.r3.u64 = actor;
  ctx.f1.f64 = delta;
  ctx.r5.u64 = type;
  Call(ctx, base, R32(R32(actor) + 476));
  ++t_counts.compared;
  const u32 returned = ctx.r3.u32;
  static u8 theirs[4096];
  std::memcpy(theirs, REX_RAW_ADDR(actor), size);
  std::memcpy(theirs + kDrawn, ours + kDrawn, 4);
  const bool timers_same = !timer_bytes || !std::memcmp(timers_ours, REX_RAW_ADDR(list), timer_bytes);
  if (returned != 1 || !timers_same || std::memcmp(ours, theirs, size)) {
    static u32 told = 0;
    ++t_counts.different;
    if (told++ < 16) {
      u32 at = 0, bytes = 0;
      for (u32 i = size; i-- > 0;)
        if (ours[i] != theirs[i]) at = i, ++bytes;
      REXLOG_WARN("[actor-ticks] DIFFERENT: actor {:08X}, vtable {:08X}: {} bytes, the first at +{:X} of {:X}; timers {}; returned {}",
                  actor, R32(actor), bytes, at, size, timers_same ? "the same" : "different", returned);
    }
  }
  return true;
}

// sub_82773D10 for a full tick (r5 = 2) of the first group, no spreading.
void Loop(PPCContext& __restrict ctx, u8* base, bool check) {
  const u32 caller = ctx.r1.u32, sp = (caller - 0x100u) & ~0xFu, it = sp + 0x50, world = ctx.r3.u32, type = ctx.r5.u32;
  const double delta = ctx.f1.f64;
  W32(sp, caller);
  ctx.r1.u64 = sp;
  ++g_frame;
  W32C(world + 316, 0);  // the list of actors made during this loop
  // Later groups: +0 / +4 / +8 a list. The game's own add (sub_82A73198) grows it.
  const auto later = [&](u32 list, u32 item) {
    ctx.r3.u64 = list;
    ctx.r4.u64 = 1;
    sub_82A73198(ctx, base);
    if (const u32 slot = R32(list) + ctx.r3.u32 * 4) W32C(slot, item);
  };
  W32(it, 0xFFFFFFFFu);
  for (u32 i = 4; i <= 16; i += 4) W32(it + i, 0);
  const auto next = [&] {
    ctx.r3.u64 = it;
    me3::g_tick_loop = true;  // other loops may run inside a tick
    sub_827762D8(ctx, base);
    me3::g_tick_loop = false;
    return R32(it + 8) == 0;
  };
  while (next()) {
    const u32 actor = R32(it + 16);
    if (check) ++t_counts.seen;
    u32 flags = R32(actor + 484);
    if (flags & 0x10000000u) continue;
    if (REX_LOAD_U64(actor + 8) & (uint64_t(1) << 61)) continue;
    const u32 group = R32(R32(kWorld) + 332), own = R8(actor + 501);
    if (own >= 1 && own <= 4 && int32_t(group) < int32_t(own)) {
      later(kGroups + (own - 1) * 24, actor);
      continue;
    }
    if (R32(actor + 492) & 0x20u) continue;
    if (flags & 0x82000000u) continue;
    if (check) ++t_counts.ticked;
    const u32 bit = R32(R32(kWorld) + 328);
    if (((flags >> 27) & 1u) != bit) {
      const double scaled = REX_FMULS(RF(actor + 356), delta);
      if (check ? Compare(ctx, base, actor, scaled, bit, type) : Quiet(ctx, base, actor, scaled, bit, false)) {
        if (check) ++t_counts.quiet;
      } else {
        ctx.r3.u64 = actor;
        ctx.f1.f64 = scaled;
        ctx.r5.u64 = type;
        const u32 cls = R32(actor + 52), vtable = R32(actor), physics = R8(actor + 496) & 15;
        const auto start = check ? Clock::now() : Clock::time_point{};
        Call(ctx, base, R32(R32(actor) + 476));
        if (check) {
          Class& c = g_classes[cls];
          c.ns += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
          ++c.ticks;
          ++c.why[g_why];
          ++c.physics[physics];
          c.vtable = vtable;
        }
        if (ctx.r3.u32 != 1) continue;
      }
    }
    // sub_827706F0.
    for (int32_t i = 0; i < int32_t(R32(actor + 88)); ++i) {
      const u32 list = R32(actor + 84);
      if (i + 2 < int32_t(R32(actor + 88)))
        if (const u32 ahead = R32(list + u32(i + 2) * 4)) {
          FETCH(ahead);
          FETCH(ahead + 80);
        }
      const u32 component = R32(list + u32(i) * 4);
      if (!component) continue;
      if (check) ++t_counts.components;
      const u32 its = R8(component + 84);
      if (its >= 1 && its <= 4 && int32_t(R32(R32(kWorld) + 332)) < int32_t(its)) {
        later(kGroups + 12 + (its - 1) * 24, component);
        continue;
      }
      if (!(R32(component + 80) & 0x80000000u)) continue;
      const u32 tick = R32(R32(component) + 364);
      if (tick == kNothing) continue;
      if (check) ++t_counts.component_calls;
      ctx.r3.u64 = component;
      ctx.f1.f64 = delta;
      Call(ctx, base, tick);
    }
    for (int32_t i = 0; i < int32_t(R32(actor + 76)); ++i) {
      const u32 other = R32(R32(actor + 72) + u32(i) * 4);
      if (!other) continue;
      if (!(R32(other + 68) & 0x08000000u) && (R32(R32(actor + 416) + 1608) & 0x00200000u)) continue;
      ctx.r3.u64 = other;
      ctx.f1.f64 = REX_FMULS(RF(actor + 356), delta);
      Call(ctx, base, R32(R32(other) + 364));
    }
  }
  ctx.r3.u64 = world;
  if (R32(world + 332) == 1) {
    sub_827709C8(ctx, base);
  } else {
    ctx.r5.u64 = type;
    ctx.f1.f64 = delta;
    sub_827708C8(ctx, base);
  }
  ctx.r1.u64 = caller;
}

void Report(const u8* base) {
  const auto now = Clock::now();
  if (t_since == Clock::time_point{}) t_since = now;
  if (now - t_since < std::chrono::seconds(10)) return;
  t_since = now;
  const Counts& c = t_counts;
  const double n = c.frames ? double(c.frames) : 1.0;
  REXLOG_INFO(
      "[actor-ticks] a frame: {:.0f} actors, {:.0f} ticked, {:.0f} idle; not idle: {:.0f} class or script, {:.0f} rate, {:.0f} role, {:.0f} "
      "state, {:.0f} timer, {:.0f} life, {:.0f} physics, {:.0f} other; {:.0f} components, {:.0f} of them ticked, {:.0f} kinds; {} "
      "compared, {} different; us a frame: ours {:.0f}, the game's {:.0f}",
      c.seen / n, c.ticked / n, c.quiet / n, c.why[0] / n, c.why[1] / n, c.why[2] / n, c.why[3] / n, c.why[4] / n, c.why[5] / n,
      c.why[6] / n, c.why[7] / n, c.components / n, c.component_calls / n, c.kinds / n, c.compared, c.different,
      c.ns[1] / 1e3 / double(c.frames_of[1] ? c.frames_of[1] : 1), c.ns[0] / 1e3 / double(c.frames_of[0] ? c.frames_of[0] : 1));
  std::vector<std::pair<u32, Class>> rows(g_classes.begin(), g_classes.end());
  std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.second.ns > b.second.ns; });
  if (rows.size() > 26) rows.resize(26);
  for (const auto& [cls, k] : rows) {
    std::string why, physics;
    for (int i = 0; i < 8; ++i) if (k.why[i]) why += fmt::format(" {}:{:.1f}", i, k.why[i] / n);
    for (int i = 0; i < 16; ++i) if (k.physics[i]) physics += fmt::format(" {}:{:.1f}", i, k.physics[i] / n);
    REXLOG_INFO("[actor-ticks-class] {:6.1f} us a frame, {:5.1f} ticks, {:5.0f} ns each, {} vt {:08X}; why{}; physics{}; slots {:08X} {:08X} {:08X} "
                "{:08X} {:08X} {:08X}", k.ns / 1e3 / n, k.ticks / n, double(k.ns) / k.ticks, Name(base, cls), k.vtable, why, physics,
                R32(k.vtable + 476), R32(k.vtable + 284), R32(k.vtable + 560), R32(k.vtable + 568), R32(k.vtable + 608), R32(k.vtable + 276));
  }
  g_classes.clear();
  t_counts = Counts{};
}

}  // namespace

REX_HOOK_RAW(sub_82773D10) {
  const bool check = REXCVAR_GET(me3_actor_ticks_check), times = REXCVAR_GET(me3_actor_ticks_times);
  const bool on = check || times || (REXCVAR_GET(me3_actor_ticks) && banjo::renut_gpu::Me3AbTargetOn(273));
  ctx.fpscr.disableFlushMode();
  if (!on || ctx.r5.u32 != 2 || int32_t(R32(kSpread)) > 0 || int32_t(R32(ctx.r3.u32 + 320)) < 0 || ctx.r3.u32 != R32(kWorld)) {
    return __imp__sub_82773D10(ctx, base);
  }
  if (!check && !times) return Loop(ctx, base, false);
  static u32 turn = 0;
  const bool ours = check || ((++turn * 2654435761u) >> 31);  // no fixed rhythm: other work runs every second frame
  const auto start = Clock::now();
  ours ? Loop(ctx, base, check) : __imp__sub_82773D10(ctx, base);
  t_counts.ns[ours] += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
  ++t_counts.frames_of[ours];
  ++t_counts.frames;
  Report(base);
}
