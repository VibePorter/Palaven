// Mass Effect 3 - characters nobody sees are animated every other frame (2026-12-23).
//
// USkeletalMeshComponent::Tick (sub_82856080) is ~3.7 ms of the game thread in a fight. The game has a rule of its own
// for this at 828561A0: with bit 0 of [0x83AFBE90] set, a mesh whose size factor (+0x334) is at most 0.2 returns on every
// second frame, by the parity of its object index, and the next update gets both frames' time. Nothing sets that switch,
// and it also throttles other actors (82773D10), so it stays off and this file has the rule for characters only:
//   me3_anim_unseen_half  actors not drawn for a second that own nothing drawn since, with nothing attached to them
//   me3_anim_small_half   also actors on screen whose size factor is at most this (the game's own value: 0.2)
// The skipped time is kept here and added to the next update, so animations keep their speed, and events and movement
// that comes from an animation arrive at most one frame late. Never two skipped frames in a row. All meshes of one actor
// are skipped together (index of the actor). Huge meshes (radius over 1,500) always update: a Reaper far away can be
// in view while its last drawn time says otherwise.
//
// Actor: +0x04 object index, +0x84 list of the actors it owns (they point back at +0x168: weapons, effects), +0x90 list of
// the actors attached to it (back at +0x16C; a cutscene's CameraActor rides on a SkeletalMeshCinematicActor),
// +0x1A0 WorldInfo (time +0x574, flag +0x648 & 0x400000), +0x1AC last time drawn. Component: +0x4C its actor, +0x74
// radius, +0x1BC last time drawn. Frame counter: low half at 0x83A19234. Notes: work/me3_perf_map/anim_1223.md.
#include "me3_anim_rate.h"

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/ppc.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <unordered_map>

REXCVAR_DEFINE_BOOL(me3_anim_unseen_half, false, "ME3",
                    "Characters that have not been on screen for a second (nor anything attached to them) are animated "
                    "every other frame, with both frames' time; A/B 257");
REXCVAR_DEFINE_DOUBLE(me3_anim_small_half, 0.0, "ME3",
                      "Characters on screen whose size factor is at most this are animated every other frame too (0 = "
                      "off; the game's own unused rule has 0.2); A/B 258");

REX_EXTERN(__imp__sub_82856080);

namespace banjo::renut_gpu {
bool Me3AbTargetOn(int target);
}

namespace {

struct Actor {
  uint32_t frame = 0;         // of its newest update call
  uint32_t first = 0;         // of its first one, after a pause as well
  float factor = 0;           // largest size factor of its meshes in 'frame'
  float last_factor = 1e9f;   // the same in the frame before
  bool unseen = false;        // decided once a frame
  bool small = false;
};
struct Skipped {
  uint32_t frame = 0;
  float dt = 0;
};
struct Stats {
  uint64_t calls, unseen, small, late;
  uint32_t first_frame;
  std::chrono::steady_clock::time_point since;
  bool open;
};
// Only the game thread runs this function; thread_local keeps a stray caller from mixing in.
thread_local std::unordered_map<uint32_t, Actor> t_actors;
thread_local std::unordered_map<uint32_t, Skipped> t_skipped;
thread_local Stats t_stats;

uint32_t Read32(const uint8_t* base, uint32_t a) {
  uint32_t v;
  std::memcpy(&v, base + a, 4);
  return __builtin_bswap32(v);
}
float ReadF(const uint8_t* base, uint32_t a) {
  const uint32_t v = Read32(base, a);
  float f;
  std::memcpy(&f, &v, 4);
  return f;
}

// True when the actor and all that depends on it were last drawn more than a second ago. Unsure = false.
bool Unseen(const uint8_t* base, uint32_t actor) {
  const uint32_t world = Read32(base, actor + 0x1A0);
  if (!world || !(Read32(base, world + 0x648) & 0x00400000u)) return false;
  const float limit = ReadF(base, world + 0x574) - 1.0f;
  if (!(ReadF(base, actor + 0x1AC) < limit)) return false;
  if (Read32(base, actor + 0x94) != 0) return false;  // something rides on it: cutscene cameras ride on unseen actors
  const uint32_t items = Read32(base, actor + 0x84), count = Read32(base, actor + 0x88);
  if (count > 32) return false;
  for (uint32_t i = 0; items && i < count; ++i) {
    const uint32_t other = Read32(base, items + 4 * i);
    if (other && !(ReadF(base, other + 0x1AC) < limit)) return false;
  }
  return true;
}

void Report(uint32_t frame) {
  Stats& s = t_stats;
  const auto now = std::chrono::steady_clock::now();
  if (s.open && now - s.since < std::chrono::seconds(10)) return;
  if (s.open && s.calls) {
    const double f = std::max<uint32_t>(frame - s.first_frame, 1);
    REXLOG_INFO("[me3-anim] character updates a frame: {:.1f} asked for, {:.1f} left out as unseen, {:.1f} as small; {} late",
                double(s.calls) / f, double(s.unseen) / f, double(s.small) / f, s.late);
  }
  s = Stats{};
  s.open = true;
  s.first_frame = frame;
  s.since = now;
}

}  // namespace

namespace me3 {

void SkeletalMeshTick(PPCContext& ctx, uint8_t* base) {
  const bool unseen_on = REXCVAR_GET(me3_anim_unseen_half) && banjo::renut_gpu::Me3AbTargetOn(257);
  const float small_limit = banjo::renut_gpu::Me3AbTargetOn(258) ? float(REXCVAR_GET(me3_anim_small_half)) : 0.0f;
  if (!unseen_on && !(small_limit > 0.0f) && t_skipped.empty()) {
    __imp__sub_82856080(ctx, base);
    return;
  }
  const uint32_t self = ctx.r3.u32, frame = Read32(base, 0x83A19234);
  const uint32_t owner = Read32(base, self + 0x4C);
  Report(frame);
  ++t_stats.calls;

  bool skip = false, unseen = false;
  if (owner && (unseen_on || small_limit > 0.0f)) {
    if (t_actors.size() > 4096) t_actors.clear();
    Actor& a = t_actors[owner];
    const float factor = ReadF(base, self + 0x334);
    if (a.frame != frame) {
      if (a.first == 0 || frame - a.frame > 2) {
        a.first = frame;  // new here, or back after a pause: whole updates for a while
        a.factor = 1e9f;
      }
      a.last_factor = a.factor;
      a.factor = factor;
      a.frame = frame;
      const bool settled = frame - a.first >= 30;
      a.unseen = settled && Unseen(base, owner);
      a.small = settled && !a.unseen && a.last_factor > 0.0f && a.last_factor <= small_limit;
    } else {
      a.factor = std::max(a.factor, factor);
    }
    unseen = a.unseen;
    skip = ((unseen && unseen_on) || a.small) && ((Read32(base, owner + 4) + frame) & 1) == 0 &&
           ReadF(base, self + 0x74) <= 1500.0f;
  }

  const auto it = t_skipped.find(self);
  if (it != t_skipped.end()) {
    const uint32_t gap = frame - it->second.frame;
    if (skip && gap != 0) skip = false;  // it has already missed one
    if (!skip) {
      if (gap <= 1) {
        ctx.f1.f64 = double(float(ctx.f1.f64) + it->second.dt);
      } else {
        ++t_stats.late;  // was not asked for in between: a new object at this address, or one that was paused
      }
      t_skipped.erase(it);
    }
  }
  if (skip) {
    Skipped& s = t_skipped[self];
    s.frame = frame;
    s.dt += float(ctx.f1.f64);
    ++(unseen ? t_stats.unseen : t_stats.small);
    return;
  }
  __imp__sub_82856080(ctx, base);
}

}  // namespace me3
