// Mass Effect 3 - who pays for the game thread's object updates (2026-12-23, diagnostic, me3_tick_census, off).
//
// Three virtual functions are timed and sorted by how long ago their object was last on screen:
//   sub_82A6E980  UParticleSystemComponent::Tick (vtable 0x8230C878 +0x16C)
//   sub_82A6E240  packs its particles for the render thread (+0x31C, called by the manager sub_82A2FB90 every frame)
//   sub_82A46090  copies one emitter for it: size x CAPACITY bytes (+0xB0 x +0xB4) and 2 x capacity of indices, though
//                 only +0xB2 particles are alive
//   sub_82856080  USkeletalMeshComponent::Tick (vtable 0x822DB450 +0x16C)
// Component: +0x1BC LastRenderTime; particles +0x1F0 / +0x1F4 emitter instances (halfword +0xB2 = live particles),
// +0x290 the template (+0xFC its seconds-before-inactive). World time: [[[[0x83AFC380]+0x54]+0x3C]+0]+0x574, as the
// game's own test at 82A6EAE4 reads it.  Frame counter: 64 bits at 0x83A19230. Nothing is changed in the game. Notes: work/me3_perf_map/object_tick_1223.md.
#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/ppc.h>

#include "me3_anim_rate.h"
#include "me3_particles_parallel.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

REXCVAR_DEFINE_BOOL(me3_tick_census, false, "ME3",
                    "Diagnostic: log every 10 s what particle and character updates cost, split by when the object was last on screen");

REXCVAR_DEFINE_BOOL(me3_tick_census_meshes, false, "ME3",
                    "Diagnostic (with me3_tick_census): every 10 s also list each character mesh that was updated: its "
                    "name, owner, last time on screen, size factor, cost, and which other mesh follows it");

REX_EXTERN(__imp__sub_82A6E980);
REX_EXTERN(__imp__sub_82A6E240);
REX_EXTERN(__imp__sub_82856080);

namespace {

constexpr int kBands = 4;  // on screen (0.2 s), 0.2-1 s ago, 1-10 s ago, longer ago or never
struct Row {
  uint64_t calls[kBands];
  uint64_t ns[kBands];
  uint64_t particles[kBands];
};
struct Census {
  Row rows[3];
  uint64_t copies, copy_ns, copied, live, slots, alive;
  uint64_t own_rule;  // particle ticks whose template lets the game stop them when unseen
  uint32_t first_frame;
  std::chrono::steady_clock::time_point since;
  bool open;
};
// Only the game thread runs these three; thread_local keeps a stray caller from mixing in.
thread_local Census t_census;

uint32_t Read32(const uint8_t* base, uint32_t a) {
  uint32_t v;
  std::memcpy(&v, base + a, 4);
  return __builtin_bswap32(v);
}
uint32_t Read16(const uint8_t* base, uint32_t a) {
  uint16_t v;
  std::memcpy(&v, base + a, 2);
  return __builtin_bswap16(v);
}
uint32_t Load(uint8_t* base, uint32_t a) { return a ? Read32(base, a) : 0; }
float LoadF(uint8_t* base, uint32_t a) {
  const uint32_t v = Read32(base, a);
  float f;
  std::memcpy(&f, &v, 4);
  return f;
}

int Band(uint8_t* base, uint32_t component) {
  uint32_t p = Load(base, 0x83AFC380);
  p = p ? Load(base, p + 0x54) : 0;
  p = p ? Load(base, p + 0x3C) : 0;
  p = Load(base, p);
  if (!p) return kBands - 1;
  const float age = LoadF(base, p + 0x574) - LoadF(base, component + 0x1BC);
  return age <= 0.2f ? 0 : age <= 1.0f ? 1 : age <= 10.0f ? 2 : 3;
}

// One character mesh in this window.
struct Mesh {
  uint64_t calls = 0, ns = 0;
  int bands[kBands] = {};
  float factor = 0;
};
thread_local std::unordered_map<uint32_t, Mesh> t_meshes;

// UObject: +0x2C its name (an FName: pointer to the entry, text at +8, then the number), +0x34 its class.
std::string Name(uint8_t* base, uint32_t object) {
  if (object < 0x40000000u || object >= 0xF0000000u) return object ? "?" : "-";
  const uint32_t entry = Read32(base, object + 0x2C);
  if (entry < 0x40000000u || entry >= 0xF0000000u) return "?";
  std::string text;
  const bool narrow = (Read32(base, entry) & 0x40000000u) == 0;  // else two bytes a letter (824EF268)
  for (uint32_t i = 0; i < 40; ++i) {
    const uint32_t c = narrow ? base[entry + 8 + i] : Read16(base, entry + 8 + 2 * i);
    if (!c) break;
    if (c < 32 || c > 126) return text + "?";
    text += char(c);
  }
  const uint32_t number = Read32(base, object + 0x30);
  return number ? text + "_" + std::to_string(number - 1) : text;
}

bool Object(uint32_t a) { return a >= 0x40000000u && a < 0x80000000u && (a & 3) == 0; }

// Where an actor keeps the actors attached to it, and its own last time on screen: found by comparing memory.
void FindActorFields(uint8_t* base) {
  std::unordered_map<uint32_t, float> actors;
  for (const auto& [c, m] : t_meshes) {
    const uint32_t o = Read32(base, c + 0x4C);
    if (!Object(o)) continue;
    auto [it, fresh] = actors.emplace(o, LoadF(base, c + 0x1BC));
    if (!fresh) it->second = std::max(it->second, LoadF(base, c + 0x1BC));
  }
  std::unordered_map<uint32_t, int> times;
  for (const auto& [o, t] : actors) {
    for (uint32_t off = 0x38; off < 0x340; off += 4) {
      if (t != 0.0f && LoadF(base, o + off) == t) ++times[off];
      const uint32_t list = Read32(base, o + off), n = Read32(base, o + off + 4), room = Read32(base, o + off + 8);
      if (!Object(list) || n == 0 || n > 16 || room < n || room > 64) continue;
      std::string found;
      for (uint32_t i = 0; i < n; ++i) {
        const uint32_t e = Read32(base, list + 4 * i);
        if (!Object(e)) { found.clear(); break; }
        for (uint32_t back = 0x38; back < 0x340; back += 4) {
          if (Read32(base, e + back) == o) {
            found += fmt::format(" {} ({}) points back at +{:X};", Name(base, e), Name(base, Read32(base, e + 0x34)), back);
            break;
          }
        }
      }
      if (!found.empty()) REXLOG_INFO("[tick-fields] {} ({}) +{:X} holds {}:{}", Name(base, o), Name(base, Read32(base, o + 0x34)), off, n, found);
    }
  }
  std::string s;
  for (const auto& [off, n] : times) if (n > 1) s += fmt::format(" +{:X} {}x", off, n);
  REXLOG_INFO("[tick-fields] {} actors; fields equal to the newest last-drawn time of their meshes:{}", actors.size(), s);
}

void ReportMeshes(uint8_t* base, double frames) {
  FindActorFields(base);
  std::vector<std::pair<uint32_t, Mesh>> rows(t_meshes.begin(), t_meshes.end());
  std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.second.ns > b.second.ns; });
  REXLOG_INFO("[tick-meshes] {} meshes; the game's half-rate switch [83AFBE90] = {:08X}", rows.size(), Read32(base, 0x83AFBE90));
  for (const auto& [c, m] : rows) {
    if (m.ns < 1000) break;
    const uint32_t owner = Read32(base, c + 0x4C), parent = Read32(base, c + 0x220);
    std::string followers;
    for (const auto& [o, unused] : t_meshes) {
      if (o != c && Read32(base, o + 0x220) == c) followers += fmt::format(" {:08X}", o);
    }
    REXLOG_INFO("[tick-meshes] {:08X} {} | owner {:08X} {} ({}) | mesh {} | us a frame {:.1f}, updates a frame {:.2f}, on "
                "screen/1 s/10 s/older {}/{}/{}/{} | factor {:.3f} radius {:.0f} | follows {:08X}, followed by{} | flags {:08X} {:08X} "
                "{:08X} tree {:08X}",
                c, Name(base, c), owner, Name(base, owner), owner >= 0x40000000u ? Name(base, Read32(base, owner + 0x34)) : "-",
                Name(base, Read32(base, c + 0x200)), double(m.ns) / 1000.0 / frames, double(m.calls) / frames, m.bands[0],
                m.bands[1], m.bands[2], m.bands[3], m.factor, LoadF(base, c + 0x74), parent, followers.empty() ? " none" : followers,
                Read32(base, c + 0x378), Read32(base, c + 0x37C), Read32(base, c + 0x3A4), Read32(base, c + 0x20C));
  }
}

void Report(uint8_t* base, uint32_t frame) {
  Census& c = t_census;
  const auto now = std::chrono::steady_clock::now();
  if (!c.open) {
    c = Census{};
    c.open = true;
    c.first_frame = frame;
    c.since = now;
    return;
  }
  if (now - c.since < std::chrono::seconds(10)) return;
  const double frames = double(frame - c.first_frame);
  if (frames > 0) {
    static const char* const kNames[3] = {"particle update", "particle packing", "skeletal mesh update"};
    for (int k = 0; k < 3; ++k) {
      const Row& r = c.rows[k];
      const auto n = [&](int b) { return double(r.calls[b]) / frames; };
      const auto us = [&](int b) { return double(r.ns[b]) / 1000.0 / frames; };
      const auto p = [&](int b) { return double(r.particles[b]) / frames; };
      REXLOG_INFO("[tick-census] {}: a frame, calls / us / particles: on screen {:.1f} / {:.1f} / {:.0f} | 0.2-1 s ago "
                  "{:.1f} / {:.1f} / {:.0f} | 1-10 s {:.1f} / {:.1f} / {:.0f} | longer or never {:.1f} / {:.1f} / {:.0f}",
                  kNames[k], n(0), us(0), p(0), n(1), us(1), p(1), n(2), us(2), p(2), n(3), us(3), p(3));
    }
    REXLOG_INFO("[tick-census] emitter copies a frame: {:.1f}, {:.1f} us, {:.1f} KB copied, {:.1f} KB of it live ({:.0f} of "
                "{:.0f} particles)",
                double(c.copies) / frames, double(c.copy_ns) / 1000.0 / frames, double(c.copied) / 1024.0 / frames,
                double(c.live) / 1024.0 / frames, double(c.alive) / frames, double(c.slots) / frames);
    REXLOG_INFO("[tick-census] {:.0f} frames; particle updates the game itself may stop when unseen: {:.1f} a frame",
                frames, double(c.own_rule) / frames);
    if (REXCVAR_GET(me3_tick_census_meshes)) ReportMeshes(base, frames);
  }
  t_meshes.clear();
  c = Census{};
  c.open = true;
  c.first_frame = frame;
  c.since = now;
}

void Timed(PPCContext& ctx, uint8_t* base, int kind, PPCFunc* original) {
  if (!REXCVAR_GET(me3_tick_census)) {
    original(ctx, base);
    return;
  }
  const uint32_t self = ctx.r3.u32;
  Report(base, Read32(base, 0x83A19234));
  const int band = Band(base, self);
  Row& row = t_census.rows[kind];
  if (kind < 2) {
    const uint32_t list = Read32(base, self + 0x1F0), count = Read32(base, self + 0x1F4);
    for (uint32_t i = 0; list && i < count && i < 64; ++i) {
      const uint32_t e = Read32(base, list + 4 * i);
      if (e) row.particles[band] += Read16(base, e + 0xB2);
    }
    const uint32_t t = Read32(base, self + 0x290);
    if (kind == 0 && t && (LoadF(base, t + 0xFC) > 0.0f || LoadF(base, self + 0x29C) > 0.0f)) ++t_census.own_rule;
  }
  const auto a = std::chrono::steady_clock::now();
  original(ctx, base);
  const uint64_t ns =
      uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - a).count());
  row.ns[band] += ns;
  ++row.calls[band];
  if (kind == 2 && REXCVAR_GET(me3_tick_census_meshes)) {
    Mesh& m = t_meshes[self];
    ++m.calls;
    m.ns += ns;
    ++m.bands[band];
    m.factor = LoadF(base, self + 0x334);
  }
}

}  // namespace

// The copy's hook is in me3_particles.cpp.
bool Me3TickCensusOn() { return REXCVAR_GET(me3_tick_census); }
void Me3TickCensusCopy(uint64_t ns, uint64_t size, uint64_t alive, uint64_t slots) {
  Census& c = t_census;
  c.copy_ns += ns;
  ++c.copies;
  c.copied += (size + 2) * slots;
  c.live += (size + 2) * alive;
  c.slots += slots;
  c.alive += alive;
}
// Particle updates may be split over two cores (me3_particles_parallel.cpp), characters may miss a frame (me3_anim_rate.cpp).
REX_HOOK_RAW(sub_82A6E980) { Timed(ctx, base, 0, &me3::ParticleTick); }
REX_HOOK_RAW(sub_82A6E240) { Timed(ctx, base, 1, __imp__sub_82A6E240); }
REX_HOOK_RAW(sub_82856080) { Timed(ctx, base, 2, &me3::SkeletalMeshTick); }
