// Mass Effect 3 - less waiting for memory in the game thread's loops over actors and textures (2026-12-24).
//
// The samples of B89's fight sit on a few loads that miss the cache (work/me3_perf_map/fight_1224.md).
//
// me3_actor_updates (A/B 269): sub_82770D38 goes over every actor and brings its components up to date (vtable +920,
//   nearly always sub_82614B90). That builds the actor's matrix (sub_82614178) before it looks whether any component wants
//   it; hardly any does. Here the matrix is built when the first component asks. Everything that acts is still the game's code:
//   82615888  attaches, reattaches or moves one component, then calls its vtable +368 (skeletal meshes: what hangs on them)
//   component +80: 80000000 attached, 20000000 attach again, 10000000 moved
//   A +368 that acts could move the actor, so the matrix's inputs are copied first: same result by construction.
// me3_loop_prefetch (A/B 270): hints alone, no value changes. The iterator 827762D8 fetched bytes 0 and 128 of the actor
//   after next (lines of 128 bytes on the 360, of 64 here), but its loops read +484, +356 and the component lists.
//   82AE4FB8 (streaming) goes from texture to resource to a third object, each one a miss.
// me3_actor_updates_check builds the matrix the game's way as well and compares; every other frame it runs the game's own loop
// and counts the actors that reaches, so that actors skipped by mistake show too (the first version lost Shepard that way).
#include "../generated/default/sa2_pch.h"

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>

#include "me3_actor_updates.h"

REXCVAR_DEFINE_BOOL(me3_actor_updates, false, "ME3",
                    "Component updates of all actors: build an actor's matrix only when a component needs it (A/B 269)");
REXCVAR_DEFINE_BOOL(me3_loop_prefetch, false, "ME3",
                    "Fetch actors and textures ahead in the game thread's loops; changes no value (A/B 270)");
REXCVAR_DEFINE_BOOL(me3_actor_updates_check, false, "ME3",
                    "Diagnostic: also build every matrix the game's way, compare, and log '[actor-updates]' counts");

REX_EXTERN(__imp__sub_82770D38);
REX_EXTERN(__imp__sub_827762D8);
REX_EXTERN(sub_827762D8);
REX_EXTERN(__imp__sub_82AE4FB8);
REX_EXTERN(__imp__sub_82614B90);
REX_EXTERN(sub_82FF47D0);
REX_EXTERN(sub_82467408);
REX_EXTERN(sub_82614178);
REX_EXTERN(sub_82615888);

namespace banjo::renut_gpu {
bool Me3AbTargetOn(int target);
}

namespace me3 {
std::atomic<bool> g_loop_prefetch{false};
thread_local bool g_tick_loop = false;
}

namespace {

using u8 = uint8_t;
using u32 = uint32_t;

#define R32(a) REX_LOAD_U32(a)
#define W32(a, v) REX_STORE_U32(a, v)
#define FETCH(a) __builtin_prefetch(REX_RAW_ADDR(a))

constexpr u32 kWorld = 0x83AFC380u;       // the world; +68 the scene
constexpr u32 kThreaded = 0x83AFB7A8u;    // nonzero: a render thread of its own
constexpr u32 kRing = 0x83B1158Cu;
constexpr u32 kPlainUpdate = 0x82614B90u; // AActor's component update
constexpr u32 kNothing = 0x82BC9D08u;     // an empty function
constexpr u32 kAttachments = 0x82854E70u; // USkeletalMeshComponent, +772 = how many hang on it

struct Counts {
  uint64_t frames = 0, actors = 0, components = 0, asked = 0, matrices = 0, copies = 0, calls = 0, other = 0, compared = 0,
           different = 0, their_frames = 0, their_actors = 0,
           our_actors = 0;
};
Counts t_counts;  // the game thread alone
uint64_t* g_arrivals = nullptr;  // the check: counts what reaches 82614B90 during the loop, nested calls too
std::chrono::steady_clock::time_point t_since;

void Call(PPCContext& __restrict ctx, u8* base, u32 target) { REX_CALL_INDIRECT_FUNC(target); }

// sub_82614B90 with r4 = 0. sp: room on the guest stack, +0x80 the matrix, +0xC0 the check's, +0x100 the copied inputs.
void Update(PPCContext& __restrict ctx, u8* base, u32 actor, u32 sp, bool check) {
  int32_t count = int32_t(R32(actor + 64));
  if (count <= 0) return;
  const u32 matrix = sp + 0x80, copy = sp + 0x100;
  bool built = false, copied = false;
  const auto build = [&](u32 to, u32 a, u32 b) {  // a: the actor's +184, b: its +348
    ctx.r3.u64 = to;
    ctx.r4.u64 = a;
    ctx.r5.u64 = a + 12;
    ctx.r6.u64 = a + 36;
    ctx.r7.u64 = a + 24;
    ctx.r8.u64 = b;
    sub_82614178(ctx, base);
  };
  if (check) build(sp + 0xC0, actor + 184, actor + 348);
  for (int32_t k = 0; k < count; ++k) {
    const u32 list = R32(actor + 60);
    if (k + 2 < count)
      if (const u32 ahead = R32(list + u32(k + 2) * 4)) {
        FETCH(ahead);
        FETCH(ahead + 80);
      }
    if (const u32 component = R32(list + u32(k) * 4)) {
      const u32 flags = R32(component + 80);
      if (check) ++t_counts.components;
      if (!(flags & 0x80000000u) || (flags & 0x30000000u)) {
        if (!built) {
          copied ? build(matrix, copy, copy + 64) : build(matrix, actor + 184, actor + 348);
          built = true;
          if (check) {
            ++t_counts.compared;
            if (std::memcmp(REX_RAW_ADDR(matrix), REX_RAW_ADDR(sp + 0xC0), 64) && t_counts.different++ < 4)
              REXLOG_WARN("[actor-updates] DIFFERENT matrix, actor {:08X}, component {}", actor, k);
          }
        }
        if (check) ++t_counts.asked;
        ctx.r3.u64 = component;
        ctx.r4.u64 = R32(R32(kWorld) + 68);
        ctx.r5.u64 = actor;
        ctx.r6.u64 = matrix;
        ctx.r7.u64 = 0;
        sub_82615888(ctx, base);
      } else {
        const u32 update = R32(R32(component) + 368);
        if (update != kNothing && !(update == kAttachments && !R32(component + 772))) {
          if (!built && !copied) {
            std::memcpy(REX_RAW_ADDR(copy), REX_RAW_ADDR(actor + 184), 64);
            std::memcpy(REX_RAW_ADDR(copy + 64), REX_RAW_ADDR(actor + 348), 16);
            copied = true;
            if (check) ++t_counts.copies;
          }
          if (check) ++t_counts.calls;
          ctx.r3.u64 = component;
          Call(ctx, base, update);
        }
      }
    }
    count = int32_t(R32(actor + 64));
  }
  if (check) t_counts.matrices += built;
}

void Report() {
  ++t_counts.frames;
  const auto now = std::chrono::steady_clock::now();
  if (t_since == std::chrono::steady_clock::time_point{}) t_since = now;
  if (now - t_since < std::chrono::seconds(10)) return;
  t_since = now;
  const Counts& c = t_counts;
  const double n = double(c.frames);
  REXLOG_INFO(
      "[actor-updates] a frame: {:.0f} actors, {:.0f} components, {:.1f} asked, {:.1f} matrices built, {:.1f} inputs copied, {:.1f} "
      "calls to components, {:.1f} actors of another kind; check: {} compared, {} different; reached 82614B90 a frame: ours {:.2f}, the "
      "game's {:.2f}",
      c.actors / n, c.components / n, c.asked / n, c.matrices / n, c.copies / n, c.calls / n, c.other / n, c.compared, c.different,
      c.our_actors / n, c.their_actors / double(c.their_frames ? c.their_frames : 1));
  t_counts = Counts{};
}

// sub_82770D38.
void UpdateAll(PPCContext& __restrict ctx, u8* base, bool check) {
  const u32 caller = ctx.r1.u32, sp = (caller - 0x200u) & ~0xFu, it = sp + 0x50;
  W32(sp, caller);
  ctx.r1.u64 = sp;
  const u32 ring = R32(kRing);
  if (check) g_arrivals = &t_counts.our_actors;
  if (R32(kThreaded)) {
    ctx.r3.u64 = 1;
    sub_82FF47D0(ctx, base);
    ctx.r3.u64 = 1;
    sub_82467408(ctx, base);
  }
  W32(it, 0xFFFFFFFFu);
  for (u32 i = 4; i <= 16; i += 4) W32(it + i, 0);
  const auto next = [&] {
    ctx.r3.u64 = it;
    sub_827762D8(ctx, base);
    return R32(it + 8) == 0;
  };
  while (next()) {
    const u32 actor = R32(it + 16);
    if (R32(actor + 484) & 0x10000000u) continue;
    if (REX_LOAD_U64(actor + 8) & ((uint64_t(1) << 61) | 0x600u)) continue;  // both tests are of the 64 bits at +8
    const u32 update = R32(R32(actor) + 920);
    if (check) {
      ++t_counts.actors;
      t_counts.other += update != kPlainUpdate;
    }
    if (update == kPlainUpdate) {
      if (check) ++t_counts.our_actors;
      Update(ctx, base, actor, sp, check);
    } else {
      ctx.r3.u64 = actor;
      ctx.r4.u64 = 0;
      Call(ctx, base, update);
    }
  }
  if (R32(kThreaded)) {
    ctx.r3.u64 = 0;
    sub_82FF47D0(ctx, base);
    ctx.r3.u64 = ring;
    sub_82467408(ctx, base);
  }
  ctx.r1.u64 = caller;
  g_arrivals = nullptr;
  if (check) Report();
}

}  // namespace

REX_HOOK_RAW(sub_82770D38) {
  // Once a frame, on the game thread.
  me3::g_loop_prefetch.store(REXCVAR_GET(me3_loop_prefetch) && banjo::renut_gpu::Me3AbTargetOn(270), std::memory_order_relaxed);
  const bool check = REXCVAR_GET(me3_actor_updates_check);
  if (check && t_counts.their_frames <= t_counts.frames) {
    ++t_counts.their_frames;
    g_arrivals = &t_counts.their_actors;
    __imp__sub_82770D38(ctx, base);
    g_arrivals = nullptr;
    return;
  }
  if (check || (REXCVAR_GET(me3_actor_updates) && banjo::renut_gpu::Me3AbTargetOn(269))) return UpdateAll(ctx, base, check);
  __imp__sub_82770D38(ctx, base);
}

REX_HOOK_RAW(sub_82614B90) {
  if (g_arrivals && !ctx.r4.u32) ++*g_arrivals;
  __imp__sub_82614B90(ctx, base);
}

// The next actor of all loaded levels. r3: +0 place in the level's list, +4 level, +8 at the end.
REX_HOOK_RAW(sub_827762D8) {
  const u32 it = ctx.r3.u32;
  __imp__sub_827762D8(ctx, base);
  const bool tick = me3::g_tick_loop;
  if (!(tick || me3::g_loop_prefetch.load(std::memory_order_relaxed)) || R32(it + 8)) return;
  const u32 level = R32(R32(R32(kWorld) + 72) + R32(it + 4) * 4), at = R32(it);
  const u32 list = R32(level + 580), count = R32(level + 584);
  if (at + 5 < count) {
    FETCH(list + (at + 16) * 4);
    if (const u32 far = R32(list + (at + 5) * 4)) {
      FETCH(far);
      FETCH(far + 64);
      FETCH(far + 356);
      if (me3::g_tick_loop) FETCH(far + 420);
      FETCH(far + 484);
    }
  }
  if (at + 2 < count)
    if (const u32 near = R32(list + (at + 2) * 4)) {
      if (const u32 parts = R32(near + (tick ? 84 : 60))) FETCH(parts);
      if (const u32 ticked = R32(near + 72)) FETCH(ticked);
    }
  if (at + 1 < count)
    if (const u32 near = R32(list + (at + 1) * 4))
      if (int32_t(R32(near + (tick ? 88 : 64))) > 0)
        if (const u32 part = R32(R32(near + (tick ? 84 : 60)))) {
          FETCH(part);
          FETCH(part + 80);
        }
}

// Texture streaming, the pass that starts loads: all it reads of each texture, fetched in stages before it runs.
REX_HOOK_RAW(sub_82AE4FB8) {
  if (me3::g_loop_prefetch.load(std::memory_order_relaxed)) {
    const u32 entries = R32(0x839BE0F4u), order = R32(0x839BE100u), count = R32(0x839BE104u);
    if (count && count <= 4096 && entries && order) {
      const auto texture = [&](u32 i) { return R32(entries + R32(order + i * 4) * 32); };
      for (u32 i = 0; i < count + 24; ++i) {
        if (i < count) FETCH(entries + R32(order + i * 4) * 32);
        if (i >= 8 && i - 8 < count)
          if (const u32 t = texture(i - 8)) {
            FETCH(t);
            FETCH(t + 60);
            FETCH(t + 244);
            FETCH(t + 292);
          }
        if (i >= 16 && i - 16 < count)
          if (const u32 t = texture(i - 16))
            if (const u32 resource = R32(t + 60)) FETCH(resource + 252);
        if (i >= 24)
          if (const u32 t = texture(i - 24))
            if (const u32 resource = R32(t + 60))
              if (const u32 last = R32(resource + 252)) FETCH(last + 32);
      }
    }
  }
  __imp__sub_82AE4FB8(ctx, base);
}
