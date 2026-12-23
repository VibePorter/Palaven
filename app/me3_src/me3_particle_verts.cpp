// Mass Effect 3 - particle sprite vertices by our own code (2026-12-23, me3_particle_verts, A/B 249).
//
// D3DDevice_BeginVertices gives sub_829C5C10 a scratch buffer, and one of two loops fills it, four vertices a particle:
//   82A88668  sprites, 0x40 bytes a vertex (0x50 with a dynamic parameter)
//   82A89050  sprites with sub-images, 0x58 (0x68)
// (r3 replay data, r4 vertices, r5 indices or 0, r6 sort order or 0). The four corners of a sprite differ in the texture
// coordinates alone, but the game builds each of them field by field, some 70 loads and stores a corner. Here a corner
// is made once, in registers, and stored four times with its own coordinates.
//
// Replay data: +0C matrix holder (+0x20: three axes), +14 dynamic parameter used, +30 scale, +44 live particles,
//   +48 particle size, +4C particles, +58 their index list, +70 separate height, +74 world space, +80 limit (-1: none),
//   +88 orbit payload, +8C dynamic parameter payload, +D0 sub-image payload, +D4 / +D8 sub-images across / down,
//   +DC coordinates and size given directly.
// Particle: +00 old position, +10 position, +50 size, +60 colour, +88 rotation. Orbit payload: +10 offset, +50 the offset
//   of the last frame (written back here).
// Vertex: +00 position, +0C old position, +18 size, +24 rotation, +28 colour, +38 coordinates (, +40 second coordinates,
//   +48 blend, +4C never written, +50 corner), then the dynamic parameter.
// me3_particle_verts_check runs both, compares every byte and logs the time of each.
// Notes: work/me3_perf_map/particle_draws_1223.md.
#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/ppc.h>
#include <rex/system/xmemory.h>

#include <simde/x86/sse4.1.h>

#include <chrono>
#include <cstdint>
#include <cstring>
#include <vector>

REXCVAR_DEFINE_BOOL(me3_particle_verts, false, "ME3", "Fill the vertices of particle sprites with our own code (A/B 249)");
REXCVAR_DEFINE_BOOL(me3_particle_verts_check, false, "ME3",
                    "Diagnostic: fill them with both, compare every byte, log the differences and the times");

REX_EXTERN(__imp__sub_82A88668);
REX_EXTERN(__imp__sub_82A89050);

namespace banjo::renut_gpu {
bool Me3AbTargetOn(int target);  // 249
}

namespace {

using Clock = std::chrono::steady_clock;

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

// Vectors keep the guest's element order: x is lane 0. "Raw" ones hold guest bytes, the others host floats.
inline simde__m128i Swap(simde__m128i v) {
  return simde_mm_shuffle_epi8(v, simde_mm_set_epi8(12, 13, 14, 15, 8, 9, 10, 11, 4, 5, 6, 7, 0, 1, 2, 3));
}
inline simde__m128 Raw(const uint8_t* base, uint32_t a) {
  return simde_mm_castsi128_ps(simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(base + (a & ~15u))));
}
inline simde__m128 RawAny(const uint8_t* p) {
  return simde_mm_castsi128_ps(simde_mm_loadu_si128(reinterpret_cast<const simde__m128i*>(p)));
}
inline simde__m128 ToHost(simde__m128 raw) { return simde_mm_castsi128_ps(Swap(simde_mm_castps_si128(raw))); }
inline void Store(uint8_t* p, simde__m128 v) {
  simde_mm_storeu_si128(reinterpret_cast<simde__m128i*>(p), simde_mm_castps_si128(v));
}
inline void StoreLow(uint8_t* p, simde__m128 v) {
  simde_mm_storel_epi64(reinterpret_cast<simde__m128i*>(p), simde_mm_castps_si128(v));
}
inline void StoreHigh(uint8_t* p, simde__m128 v) { StoreLow(p, simde_mm_movehl_ps(v, v)); }

struct Orbit {  // the write-back of a particle's orbit offset
  uint32_t at;
  alignas(16) uint8_t bytes[16];
};

struct Source {
  uint32_t count, size, particles, list, order, orbit, parameter, sub_image, stride;
  bool one_size, local, direct, parametered;
  simde__m128 scale, axis[3], per_image;
};

// False: something this code does not know.
bool Open(const uint8_t* base, uint32_t data, uint32_t indices, uint32_t order, bool sub_images, Source& s) {
  if (indices) return false;
  s.count = Read32(base, data + 0x44);
  const int32_t limit = int32_t(Read32(base, data + 0x80));
  if (limit >= 0 && int32_t(s.count) > limit) s.count = uint32_t(limit);
  if (int32_t(s.count) < 0) s.count = 0;
  s.size = Read32(base, data + 0x48);
  s.particles = Read32(base, data + 0x4C);
  s.list = Read32(base, data + 0x58);
  s.order = order ? Read32(base, order) : 0;
  s.orbit = Read32(base, data + 0x88);
  s.parameter = Read32(base, data + 0x8C);
  if (int32_t(s.parameter) < 0) s.parameter = 0;
  s.parametered = Read32(base, data + 0x14) != 0;
  s.stride = (sub_images ? 0x58u : 0x40u) + (s.parametered ? 0x10u : 0u);
  s.one_size = !base[data + 0x70];
  s.local = !Read32(base, data + 0x74);
  // Below 0xA0000000 the guest's memory lies at its own address on every platform.
  if (s.particles >= 0xA0000000u || s.list >= 0xA0000000u || s.order >= 0xA0000000u || (s.particles & 15) || (s.size & 15) ||
      (s.orbit & 15))
    return false;
  s.scale = ToHost(Raw(base, data + 0x30));
  const uint32_t matrix = Read32(base, data + 0x0C) + 0x20;
  for (uint32_t i = 0; i < 3; ++i) s.axis[i] = ToHost(Raw(base, matrix + 16 * i));
  if (sub_images) {
    s.sub_image = Read32(base, data + 0xD0);
    s.direct = Read32(base, data + 0xDC) != 0;
    const float u = 1.0f / float(int32_t(Read32(base, data + 0xD4))), v = 1.0f / float(int32_t(Read32(base, data + 0xD8)));
    s.per_image = simde_mm_set_ps(v, u, v, u);
  }
  return true;
}

// The orbit offsets go to 'orbits' (check) or to the particles (orbits == nullptr).
template <bool kSubImages>
void Fill(uint8_t* base, const Source& s, uint8_t* out, std::vector<Orbit>* orbits) {
  constexpr uint32_t kOne = 0x0000803Fu;  // 1.0f as the guest stores it
  const simde__m128 corner[4] = {
      simde_mm_castsi128_ps(simde_mm_set_epi32(0, 0, 0, 0)), simde_mm_castsi128_ps(simde_mm_set_epi32(0, 0, kOne, 0)),
      simde_mm_castsi128_ps(simde_mm_set_epi32(0, 0, kOne, kOne)), simde_mm_castsi128_ps(simde_mm_set_epi32(0, 0, 0, kOne))};
  const simde__m128 ones = simde_mm_castsi128_ps(simde_mm_set1_epi32(kOne));
  const simde__m128 one = simde_mm_set1_ps(1.0f);
  const uint32_t stride = s.stride;
  const auto particle = [&](uint32_t i) {
    const uint32_t slot = s.order ? Read32(base, s.order + 8 * i) : i;
    return s.particles + Read16(base, s.list + 2 * slot) * s.size;
  };
  uint32_t next = s.count ? particle(0) : 0;
  for (uint32_t i = 0; i < s.count; ++i) {
    const uint32_t p = next;
    if (i + 1 < s.count) {
      next = particle(i + 1);
      __builtin_prefetch(base + next);
      __builtin_prefetch(base + next + 0x50);
    }
    simde__m128 old_position = Raw(base, p), position = Raw(base, p + 0x10);
    simde__m128 size = simde_mm_mul_ps(ToHost(Raw(base, p + 0x50)), s.scale);
    if (s.one_size) size = simde_mm_shuffle_ps(size, size, SIMDE_MM_SHUFFLE(3, 2, 0, 0));
    size = ToHost(size);  // the same swap back
    if (s.orbit) {
      simde__m128 offset = ToHost(Raw(base, p + s.orbit + 0x10));
      if (s.local) {
        const simde__m128 x = simde_mm_mul_ps(s.axis[0], simde_mm_shuffle_ps(offset, offset, 0x00));
        const simde__m128 y = simde_mm_add_ps(simde_mm_mul_ps(s.axis[1], simde_mm_shuffle_ps(offset, offset, 0x55)), x);
        offset = simde_mm_add_ps(simde_mm_mul_ps(s.axis[2], simde_mm_shuffle_ps(offset, offset, 0xAA)), y);
      }
      position = ToHost(simde_mm_add_ps(ToHost(position), offset));
      old_position = ToHost(simde_mm_add_ps(ToHost(old_position), ToHost(Raw(base, p + s.orbit + 0x50))));
      offset = ToHost(offset);
      if (orbits) {
        Orbit o;
        o.at = p + s.orbit + 0x50;
        Store(o.bytes, offset);
        orbits->push_back(o);
      } else {
        Store(base + p + s.orbit + 0x50, offset);
        rex::memory::MarkStoreCardsAt(base, p + s.orbit + 0x50, 16);
      }
    }
    const simde__m128 colour = RawAny(base + p + 0x60);
    const simde__m128 rotation = simde_mm_load_ps1(reinterpret_cast<const float*>(base + p + 0x88));
    // x y z X | Y Z sx sy | sz r cr cg | cb ca u v
    const simde__m128 a = simde_mm_blend_ps(position, simde_mm_shuffle_ps(old_position, old_position, 0x00), 8);
    const simde__m128 b = simde_mm_shuffle_ps(old_position, size, SIMDE_MM_SHUFFLE(1, 0, 2, 1));
    const simde__m128 c = simde_mm_shuffle_ps(simde_mm_unpackhi_ps(size, rotation), colour, SIMDE_MM_SHUFFLE(1, 0, 1, 0));
    const simde__m128 parameter = s.parameter ? RawAny(base + p + s.parameter) : ones;
    simde__m128 uv[4];  // sub-images: both pairs of coordinates of a corner
    uint32_t blend = 0;
    if constexpr (kSubImages) {
      const uint8_t* image = base + p + s.sub_image;
      simde__m128 lo = ToHost(simde_mm_shuffle_ps(RawAny(image), RawAny(image + 16), SIMDE_MM_SHUFFLE(1, 0, 1, 0))), hi;
      if (s.direct) {
        lo = simde_mm_shuffle_ps(lo, lo, SIMDE_MM_SHUFFLE(3, 2, 3, 2)), hi = lo;  // the size, for now
        const simde__m128 at = ToHost(RawAny(image));
        lo = simde_mm_shuffle_ps(at, at, SIMDE_MM_SHUFFLE(1, 0, 1, 0));
        hi = simde_mm_add_ps(lo, hi);
      } else {
        lo = simde_mm_cvtepi32_ps(simde_mm_cvttps_epi32(lo));
        hi = simde_mm_add_ps(lo, one);
      }
      lo = ToHost(simde_mm_mul_ps(lo, s.per_image));
      hi = ToHost(simde_mm_mul_ps(hi, s.per_image));
      uv[0] = lo;
      uv[1] = simde_mm_blend_ps(lo, hi, 0b1010);
      uv[2] = hi;
      uv[3] = simde_mm_blend_ps(lo, hi, 0b0101);
      std::memcpy(&blend, image + 8, 4);
    }
    for (uint32_t k = 0; k < 4; ++k, out += stride) {
      Store(out, a);
      Store(out + 0x10, b);
      Store(out + 0x20, c);
      if constexpr (kSubImages) {
        Store(out + 0x30, simde_mm_shuffle_ps(colour, uv[k], SIMDE_MM_SHUFFLE(1, 0, 3, 2)));
        StoreHigh(out + 0x40, uv[k]);
        std::memcpy(out + 0x48, &blend, 4);
        StoreLow(out + 0x50, corner[k]);
        if (s.parametered) Store(out + 0x58, parameter);
      } else {
        Store(out + 0x30, simde_mm_shuffle_ps(colour, corner[k], SIMDE_MM_SHUFFLE(1, 0, 3, 2)));
        if (s.parametered) Store(out + 0x40, parameter);
      }
    }
  }
}

struct Counts {
  uint64_t calls, particles, different, declined, orbit, local, ordered, one_size, parametered, direct, ours_ns, game_ns;
};
thread_local Counts t_counts[2];
thread_local Clock::time_point t_since;
thread_local uint32_t t_shown;

template <bool kSubImages>
void Check(PPCContext& ctx, uint8_t* base, const Source& s, uint32_t to, PPCFunc* game) {
  static thread_local std::vector<uint8_t> ours;
  static thread_local std::vector<Orbit> orbits;
  const uint32_t bytes = s.count * 4 * s.stride;
  if (ours.size() < bytes) ours.resize(bytes);
  orbits.clear();
  const auto start = Clock::now();
  Fill<kSubImages>(base, s, ours.data(), &orbits);
  const auto middle = Clock::now();
  game(ctx, base);
  const auto end = Clock::now();
  Counts& c = t_counts[kSubImages];
  ++c.calls;
  c.particles += s.count;
  c.orbit += s.orbit != 0;
  c.local += s.orbit && s.local;
  c.ordered += s.order != 0;
  c.one_size += s.one_size;
  c.parametered += s.parametered;
  c.direct += kSubImages && s.direct;
  c.ours_ns += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(middle - start).count());
  c.game_ns += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(end - middle).count());
  const uint8_t* theirs = base + to;
  for (uint32_t v = 0; v < s.count * 4; ++v) {
    const uint8_t *x = ours.data() + size_t(v) * s.stride, *y = theirs + size_t(v) * s.stride;
    if (kSubImages) std::memcpy(ours.data() + size_t(v) * s.stride + 0x4C, y + 0x4C, 4);  // never written
    if (!std::memcmp(x, y, s.stride)) continue;
    ++c.different;
    uint32_t at = 0;
    while (x[at] == y[at]) ++at;
    at &= ~3u;
    if (t_shown++ < 40)
      REXLOG_WARN("[particle-verts] DIFFERENT {} vertex {} of {} (stride {:X}) at +{:X}: ours {:08X}, game {:08X}, orbit {:X}",
                  kSubImages ? "sub-image" : "sprite", v, s.count * 4, s.stride, at, Read32(x, at), Read32(y, at), s.orbit);
  }
  for (const Orbit& o : orbits)
    if (std::memcmp(o.bytes, base + o.at, 16)) {
      ++c.different;
      if (t_shown++ < 40)
        REXLOG_WARN("[particle-verts] DIFFERENT orbit offset: ours {:08X} {:08X}, game {:08X} {:08X}", Read32(o.bytes, 0),
                    Read32(o.bytes, 12), Read32(base, o.at), Read32(base, o.at + 12));
    }
}

void Report() {
  const auto now = Clock::now();
  if (t_since == Clock::time_point{}) t_since = now;
  if (now - t_since < std::chrono::seconds(10)) return;
  t_since = now;
  for (int i = 0; i < 2; ++i) {
    const Counts& c = t_counts[i];
    if (!c.calls && !c.declined) continue;
    REXLOG_INFO(
        "[particle-verts] {}: {} draws, {} particles, {} different, {} left to the game; orbit {} (local {}), sorted {}, one size "
        "{}, parameter {}, direct {}; ns a particle: ours {:.1f}, game {:.1f}",
        i ? "sub-image" : "sprite", c.calls, c.particles, c.different, c.declined, c.orbit, c.local, c.ordered, c.one_size,
        c.parametered, c.direct, double(c.ours_ns) / double(c.particles ? c.particles : 1),
        double(c.game_ns) / double(c.particles ? c.particles : 1));
    t_counts[i] = Counts{};
  }
}

template <bool kSubImages>
void Vertices(PPCContext& ctx, uint8_t* base, PPCFunc* game) {
  const bool check = REXCVAR_GET(me3_particle_verts_check);
  if (!check && !(REXCVAR_GET(me3_particle_verts) && banjo::renut_gpu::Me3AbTargetOn(249))) return game(ctx, base);
  const uint32_t to = ctx.r4.u32;
  Source s;
  // The game's vector arithmetic flushes denormals.
  ctx.fpscr.enableFlushMode();
  if (to >= 0xE0000000u || !Open(base, ctx.r3.u32, ctx.r5.u32, ctx.r6.u32, kSubImages, s)) {
    if (check) ++t_counts[kSubImages].declined;
    return game(ctx, base);
  }
  if (check) {
    Check<kSubImages>(ctx, base, s, to, game);
    return Report();
  }
  Fill<kSubImages>(base, s, base + to, nullptr);
  if (s.count) rex::memory::MarkStoreCardsAt(base, to, s.count * 4 * s.stride);
  ctx.r3.s64 = 1;
}

}  // namespace

REX_HOOK_RAW(sub_82A88668) { Vertices<false>(ctx, base, __imp__sub_82A88668); }
REX_HOOK_RAW(sub_82A89050) { Vertices<true>(ctx, base, __imp__sub_82A89050); }
