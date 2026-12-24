// Mass Effect 3 - animations decoded by our own code (2026-12-24, me3_pose_native, A/B 282).
//
// The two job threads spend ~90 % of their time in fights making character poses, most of it on keyframes: for each bone
// find the two keys around the time, unpack both, blend them. The game does that a bone at a time, copies every key byte by
// byte and works out the blend's angle in all four lanes of a vector, four times the same number. Here the keys of an
// animation are collected first (and fetched ahead), then unpacked and blended four bones at a time.
//   sub_824546F0  one animation of a pose: rest position of the wanted bones, then their tracks (r3 command, r4 job, r5 pose)
//   sub_82457D88  a list of tracks (r3 pose, r4 animation, r5 / r6 rotations, r7 / r8 positions, r10 loops, f1 time)
// Animation record: +04 data, +10 tracks (16 bytes each: position offset, keys, rotation offset, keys), +20 frames,
//   +24 length, +28 position format, +29 rotation format, +2A keys evenly spaced (0) or with a list of frames (1), +2C flags
// Rotations: one key 3 floats; more keys after 24 bytes, format 1 = 3 floats, 6 = 48 bits (three smallest, 15 bits each).
// Other formats (never seen in ME3) and commands with root motion take the game's code; the latter still gets our tracks.
// Every operation is the game's, in its order and rounding: me3_pose_native_check runs both and compares every bit.
// me3_pose_native_times takes turns at random and logs the time a track of both.
// Notes: work/me3_perf_map/job_threads_1224.md.
#include "../generated/default/sa2_pch.h"

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>

#include <simde/x86/sse4.1.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>

REXCVAR_DEFINE_BOOL(me3_pose_native, false, "ME3", "Decode character animations with our own code, four bones at a time (A/B 282)");
REXCVAR_DEFINE_BOOL(me3_pose_native_check, false, "ME3",
                    "Diagnostic: decode every animation with both, compare every bit, log '[pose-native]' with differences and times");
REXCVAR_DEFINE_BOOL(me3_pose_native_times, false, "ME3",
                    "Diagnostic: our decoder and the game's take turns at random; '[pose-native]' logs the time a track of both");

REX_EXTERN(__imp__sub_824546F0);
REX_EXTERN(__imp__sub_82457D88);

namespace banjo::renut_gpu {
bool Me3AbTargetOn(int target);
}

namespace {

using u8 = uint8_t;
using u16 = uint16_t;
using u32 = uint32_t;
using F = simde__m128;
using I = simde__m128i;
using D = simde__m128d;
using Clock = std::chrono::steady_clock;

#define R8(a) REX_LOAD_U8(a)
#define R16(a) REX_LOAD_U16(a)
#define R32(a) REX_LOAD_U32(a)
#define RF(a) std::bit_cast<float>(R32(a))

constexpr int kMost = 256;  // bone numbers are bytes

// Constants of the game that are filled at start-up. Data addresses, in two parts (tools/direct_calls.py).
constexpr u32 Data(u32 low) { return 0x82000000u + low; }
constexpr u32 kIdentity = Data(0x124EF0);    // 0 0 0 1
constexpr u32 kConjugate = Data(0x1AFDCC0);  // 1 1 1 -1
constexpr u32 kLastA = Data(0x1AFDD30), kLastB = Data(0x1B10040);  // masks: the fourth element
constexpr u32 kRestAtom = Data(0x1B152D0);   // 0 0 0 1, 0 0 0 1
constexpr u32 kNowhere = Data(0x1AFDB20);    // 0 0 0

// ---- four lanes -------------------------------------------------------------------------------------------------------
inline F K(u32 bits) { return simde_mm_castsi128_ps(simde_mm_set1_epi32(int(bits))); }
inline F Add(F a, F b) { return simde_mm_add_ps(a, b); }
inline F Sub(F a, F b) { return simde_mm_sub_ps(a, b); }
inline F Mul(F a, F b) { return simde_mm_mul_ps(a, b); }
inline F Div(F a, F b) { return simde_mm_div_ps(a, b); }
inline F More(F a, F b) { return simde_mm_cmpgt_ps(a, b); }
inline F Flip(F a) { return simde_mm_xor_ps(a, K(0x80000000u)); }
inline F Mad(F a, F b, F c) { return Add(Mul(a, b), c); }         // vmaddfp as generated: two roundings
inline F Nms(F a, F b, F c) { return Flip(Sub(Mul(a, b), c)); }   // vnmsubfp
inline F Pick(F mask, F yes, F no) {
#if defined(__aarch64__)
  return simde__m128_from_neon_f32(vbslq_f32(vreinterpretq_u32_f32(simde__m128_to_neon_f32(mask)), simde__m128_to_neon_f32(yes),
                                             simde__m128_to_neon_f32(no)));
#else
  return simde_mm_or_ps(simde_mm_and_ps(mask, yes), simde_mm_andnot_ps(mask, no));
#endif
}
inline I Swap(I v) {  // the bytes of each word
#if defined(__aarch64__)
  return simde__m128i_from_neon_u8(vrev32q_u8(simde__m128i_to_neon_u8(v)));
#else
  return simde_mm_shuffle_epi8(v, simde_mm_set_epi8(12, 13, 14, 15, 8, 9, 10, 11, 4, 5, 6, 7, 0, 1, 2, 3));
#endif
}
// float(a * b +- c): the scalar fused operations round once in double, then to float. The product is exact in double.
template <bool kMinus>
inline F Wide(F a, F b, F c) {
  const auto half = [](F x, F y, F z) {
    const D p = simde_mm_mul_pd(simde_mm_cvtps_pd(x), simde_mm_cvtps_pd(y)), q = simde_mm_cvtps_pd(z);
    return simde_mm_cvtpd_ps(kMinus ? simde_mm_sub_pd(p, q) : simde_mm_add_pd(p, q));
  };
  const auto high = [](F x) { return simde_mm_movehl_ps(x, x); };
  return simde_mm_movelh_ps(half(a, b, c), half(high(a), high(b), high(c)));
}
inline F Root(F v) { return simde_mm_and_ps(More(v, simde_mm_setzero_ps()), simde_mm_sqrt_ps(v)); }

struct Quat {
  F x, y, z, w;
};
// vmsum4fp: elements 3 + 2, then 1 + 0.
inline F Dot(const Quat& a, const Quat& b) {
  return Add(Add(Mul(a.w, b.w), Mul(a.z, b.z)), Add(Mul(a.y, b.y), Mul(a.x, b.x)));
}

// sub_82457958, format 6. high: the first two halfwords, low: the third.
inline Quat Packed(const u32* high, const u32* low) {
  const I a = simde_mm_load_si128((const I*)high), b = simde_mm_load_si128((const I*)low), bits = simde_mm_set1_epi32(0x7FFF);
  const auto part = [&](I v) {
    return Wide<true>(Mul(simde_mm_cvtepi32_ps(simde_mm_and_si128(v, bits)), K(0x38000100u)), K(0x3FB504F3u), K(0x3F3504F3u));
  };
  const F p0 = part(simde_mm_srli_epi32(a, 16)), p1 = part(a), p2 = part(b);
  const F most = Root(Sub(K(0x3F800000u), Wide<false>(p0, p0, Wide<false>(p2, p2, Mul(p1, p1)))));
  // Which element was left out: two bits, the tops of the first two halfwords.
  const F two = simde_mm_castsi128_ps(simde_mm_srai_epi32(a, 31));
  const F one = simde_mm_castsi128_ps(simde_mm_srai_epi32(simde_mm_slli_epi32(a, 16), 31));
  return {Pick(simde_mm_or_ps(two, one), p0, most), Pick(two, p1, Pick(one, most, p0)), Pick(two, Pick(one, p2, most), p1),
          Pick(simde_mm_and_ps(two, one), most, p2)};
}
// sub_82457180: three floats.
inline Quat Plain(const u32* x, const u32* y, const u32* z) {
  const auto load = [](const u32* p) { return simde_mm_castsi128_ps(simde_mm_load_si128((const I*)p)); };
  const F a = load(x), b = load(y), c = load(z);
  const F left = Flip(Wide<true>(c, c, Flip(Wide<true>(b, b, Flip(Wide<true>(a, a, K(0x3F800000u)))))));
  return {a, b, c, Root(left)};
}

// sub_82459008: the angle of a cosine between 0 and 1.
inline F Angle(F x) {
  const F half = K(0x3F000000u), cube = Mul(Mul(x, x), x), rest = Sub(K(0x3F800001u), x);
  const F p = Mad(Mad(K(0x400B1889u), x, K(0xC0D1360Eu)), x, K(0x40AF6AD8u));
  const F q = Mad(Mad(K(0x3E663246u), x, K(0xBF983F2Fu)), x, K(0x3FB58485u));
  const F r = Mad(Mad(K(0xBED65553u), x, K(0x408980BDu)), x, K(0xC08F6AD9u));
  const F s = Mad(Mad(K(0xBD6DD42Du), x, K(0x3F1DD7B6u)), x, K(0xBFAF4418u));
  const F first = Div(K(0x3F800000u), simde_mm_sqrt_ps(rest));
  const F root = Mad(first, Nms(Mul(rest, half), Mul(first, first), half), first);
  return Sub(Mul(K(0x40490FDBu), half), Mad(Mul(Nms(x, x, x), Mad(s, cube, r)), root, Mul(x, Mad(q, cube, p))));
}
// sub_824590F0.
inline F Sine(F a) {
  const F x = Nms(K(0x40C90FDBu), simde_mm_round_ps(Mul(a, K(0x3E22F983u)), SIMDE_MM_FROUND_TO_NEAREST_INT | SIMDE_MM_FROUND_NO_EXC), a);
  const F xx = Mul(x, x);
  static constexpr u32 kTerms[11] = {0xBE2AAAABu, 0x3C088889u, 0xB9500D01u, 0x3638EF1Du, 0xB2D7322Bu, 0x2F309231u,
                                     0xAB573F9Fu, 0x274A963Cu, 0xA317A4DAu, 0x1EB8DC78u, 0x9A3B0DA1u};
  F power = Mul(xx, x), sum = Mad(K(kTerms[0]), power, x);
  for (int i = 1; i < 11; ++i) {
    power = Mul(power, xx);
    sum = Mad(K(kTerms[i]), power, sum);
  }
  return sum;
}

// The blend in sub_824580D8 and sub_82457528: straight and normalised for close keys, along the arc for others.
inline Quat Blend(const Quat& from, const Quat& b, F t) {
  const F one = K(0x3F800000u), half = K(0x3F000000u);
  const F dot = Dot(from, b), sign = simde_mm_and_ps(More(simde_mm_setzero_ps(), dot), K(0x80000000u));
  const F size = simde_mm_xor_ps(dot, sign), close = More(size, K(0x3F7F069Eu));
  const Quat a{simde_mm_xor_ps(from.x, sign), simde_mm_xor_ps(from.y, sign), simde_mm_xor_ps(from.z, sign), simde_mm_xor_ps(from.w, sign)};
  const int lanes = simde_mm_movemask_ps(close);
  Quat q{one, one, one, one};
  if (lanes) {
    const auto mix = [&](F x, F y) { return Mad(t, Sub(y, x), x); };
    q = {mix(a.x, b.x), mix(a.y, b.y), mix(a.z, b.z), mix(a.w, b.w)};
    const F length = Dot(q, q);
    F r = Div(one, simde_mm_sqrt_ps(length));
    r = Mad(Mul(r, half), Nms(length, Mul(r, r), one), r);
    r = Mad(Mul(r, half), Nms(length, Mul(r, r), one), r);
    q = {Mul(q.x, r), Mul(q.y, r), Mul(q.z, r), Mul(q.w, r)};
  }
  if (lanes != 15) {
    const F angle = Angle(size), whole = Sine(angle);
    F r = Div(one, whole);
    r = Mad(r, Nms(r, whole, one), r);
    r = Mad(r, Nms(r, whole, one), r);
    const F ka = Mul(Sine(Mul(Sub(one, t), angle)), r), kb = Mul(Sine(Mul(t, angle)), r);
    const auto mix = [&](F x, F y, F straight) { return Pick(close, straight, Mad(y, kb, Mul(x, ka))); };
    q = {mix(a.x, b.x, q.x), mix(a.y, b.y, q.y), mix(a.z, b.z, q.z), mix(a.w, b.w, q.w)};
  }
  return q;
}

// ---- keys -------------------------------------------------------------------------------------------------------------
struct Keys {
  int a = 0, b = 0;
  float t = 0;
};
// sub_824573B0: evenly spaced.
inline Keys Even(float at, int n, bool loops) {
  if (n < 2 || !(at > 0.0f)) return {};
  if (!(at < 1.0f)) return loops ? Keys{} : Keys{n - 1, n - 1, 0};
  const float p = at * (loops ? float(n) : float(n) - 1.0f), whole = std::floor(p);
  Keys k{std::min(int(whole), n - 1), 0, p - whole};
  k.b = k.a + 1;
  if (k.b == n) k.b = loops ? 0 : n - 1;
  return k;
}
// sub_82457E50: a list of the keys' frames, bytes up to 255 frames, else halfwords.
inline Keys Listed(float at, int n, bool loops, int frames, const u8* list) {
  if (n < 2 || !(at > 0.0f)) return {};
  const int last = n - 1, end = loops ? frames : frames - 1, after = loops ? 0 : last;
  if (!(at < 1.0f)) return {after, after, 0};
  const auto frame = [&](int i) { return frames > 255 ? int(list[2 * i] << 8 | list[2 * i + 1]) : int(list[i]); };
  const float p = float(end) * at;
  const int now = std::clamp(int(p), 0, std::max(end - 1, 0));
  int i = std::clamp(int(float(last) * at), 0, last);
  if (frame(i) > now) {
    for (--i; i > 0 && frame(i) > now;) --i;
    i = std::max(i, 0);
  } else {
    while (i < last && frame(i + 1) <= now) ++i;
  }
  Keys k{i, i + 1 > last ? after : i + 1, 0};
  const int first = frame(k.a), step = std::max(frame(k.b) - first, 1);
  const float into = p - float(first);
  k.t = (into >= 0.0f ? into : 0.0f) / float(step);
  return k;
}

// ---- one animation ------------------------------------------------------------------------------------------------------
struct Track {
  u32 to, data;  // the atom (rotation, position; 16 bytes each), the keys
  int keys;
};
struct Lanes {
  alignas(16) u32 a[3][kMost + 4], b[3][kMost + 4], same[kMost + 4];
  alignas(16) float t[kMost + 4];
  u32 to[kMost + 4];
  int n = 0;
};
inline u32 Word(const u8* p) {
  u32 v;
  std::memcpy(&v, p, 4);
  return __builtin_bswap32(v);
}
inline u32 Half(const u8* p) {
  u16 v;
  std::memcpy(&v, p, 2);
  return __builtin_bswap16(v);
}
inline I Three(const u8* p) {  // three floats, guest bytes; reads no further
  u32 z;
  std::memcpy(&z, p + 8, 4);
  return simde_mm_unpacklo_epi64(simde_mm_loadl_epi64((const I*)p), simde_mm_cvtsi32_si128(int(z)));
}

inline bool Known(const u8* base, u32 anim) {
  const u32 rotation = R8(anim + 0x29);
  return R8(anim + 0x28) == 0 && (rotation == 6 || rotation == 1) && R8(anim + 0x2A) <= 1;
}

// Four rotations to their atoms, the fourth element negated as sub_82458870 does.
inline void Store(u8* base, const Quat& q, const u32* to, int n) {
  F x = q.x, y = q.y, z = q.z, w = Flip(q.w);
  SIMDE_MM_TRANSPOSE4_PS(x, y, z, w);
  const F rows[4] = {x, y, z, w};
  for (int i = 0; i < n; ++i) simde_mm_storeu_si128((I*)REX_RAW_ADDR(to[i]), Swap(simde_mm_castps_si128(rows[i])));
}

void Decode(u8* base, u32 anim, double time, bool loops, const Track* rotations, int n_rotations, const Track* positions,
            int n_positions) {
  const float at = float(time / double(RF(anim + 0x24)));
  const int frames = int(R32(anim + 0x20));
  const bool listed = R8(anim + 0x2A) == 1, packed = R8(anim + 0x29) == 6;
  const u32 size = packed ? 6 : 12;
  const auto list_of = [](u32 end) { return (end + 3) & ~3u; };
  const float some = at > 0.0f && at < 1.0f ? at : 0.0f;
  // Where each track will be read; most of it is not in any cache.
  const auto fetch = [&](const Track& t, u32 head, u32 key) {
    const int i = int(some * float(t.keys - 1));
    __builtin_prefetch(REX_RAW_ADDR(t.data + head + u32(i) * key));
    if (listed && t.keys > 1) __builtin_prefetch(REX_RAW_ADDR(list_of(t.data + head + u32(t.keys) * key) + u32(i) * (frames > 255 ? 2 : 1)));
  };
  for (int i = 0; i < n_rotations; ++i) fetch(rotations[i], rotations[i].keys == 1 ? 0 : 24, size);
  for (int i = 0; i < n_positions; ++i) fetch(positions[i], 0, 12);

  Lanes pairs, single;
  for (int i = 0; i < n_rotations; ++i) {
    const Track& t = rotations[i];
    if (t.keys == 1) {
      const u8* p = REX_RAW_ADDR(t.data);
      const int n = single.n++;
      for (int e = 0; e < 3; ++e) single.a[e][n] = Word(p + 4 * e);
      single.to[n] = t.to;
      continue;
    }
    const u32 first = t.data + 24;
    const Keys k = listed ? Listed(at, t.keys, loops, frames, REX_RAW_ADDR(list_of(first + u32(t.keys) * size))) : Even(at, t.keys, loops);
    const u8 *a = REX_RAW_ADDR(first + u32(k.a) * size), *b = REX_RAW_ADDR(first + u32(k.b) * size);
    const int n = pairs.n++;
    if (packed) {
      pairs.a[0][n] = Word(a), pairs.a[1][n] = Half(a + 4);
      pairs.b[0][n] = Word(b), pairs.b[1][n] = Half(b + 4);
    } else {
      for (int e = 0; e < 3; ++e) pairs.a[e][n] = Word(a + 4 * e), pairs.b[e][n] = Word(b + 4 * e);
    }
    pairs.t[n] = k.t;
    pairs.same[n] = k.a == k.b ? ~0u : 0u;
    pairs.to[n] = t.to;
  }
  for (int i = 0; i < n_positions; ++i) {
    const Track& t = positions[i];
    const Keys k = listed ? Listed(at, t.keys, loops, frames, REX_RAW_ADDR(list_of(t.data + u32(t.keys) * 12))) : Even(at, t.keys, loops);
    F v = simde_mm_castsi128_ps(Swap(Three(REX_RAW_ADDR(t.data + u32(k.a) * 12))));
    if (k.a != k.b) {
      const F next = simde_mm_castsi128_ps(Swap(Three(REX_RAW_ADDR(t.data + u32(k.b) * 12))));
      v = Mad(Sub(next, v), simde_mm_set1_ps(k.t), v);
    }
    v = simde_mm_blend_ps(v, K(0x3F800000u), 8);
    simde_mm_storeu_si128((I*)REX_RAW_ADDR(t.to + 16), Swap(simde_mm_castps_si128(v)));
  }

  // The last group's empty lanes repeat its first bone.
  if (single.n) {
    for (int i = single.n, from = single.n & ~3; i & 3; ++i)
      for (int e = 0; e < 3; ++e) single.a[e][i] = single.a[e][from];
    for (int i = 0; i < single.n; i += 4)
      Store(base, Plain(single.a[0] + i, single.a[1] + i, single.a[2] + i), single.to + i, std::min(4, single.n - i));
  }
  if (pairs.n) {
    for (int i = pairs.n, from = pairs.n & ~3; i & 3; ++i) {
      for (int e = 0; e < (packed ? 2 : 3); ++e) pairs.a[e][i] = pairs.a[e][from], pairs.b[e][i] = pairs.b[e][from];
      pairs.t[i] = pairs.t[from], pairs.same[i] = pairs.same[from];
    }
    for (int i = 0; i < pairs.n; i += 4) {
      const Quat a = packed ? Packed(pairs.a[0] + i, pairs.a[1] + i) : Plain(pairs.a[0] + i, pairs.a[1] + i, pairs.a[2] + i);
      const Quat b = packed ? Packed(pairs.b[0] + i, pairs.b[1] + i) : Plain(pairs.b[0] + i, pairs.b[1] + i, pairs.b[2] + i);
      Quat q = Blend(a, b, simde_mm_load_ps(pairs.t + i));
      const F same = simde_mm_castsi128_ps(simde_mm_load_si128((const I*)(pairs.same + i)));
      if (simde_mm_movemask_ps(same)) q = {Pick(same, a.x, q.x), Pick(same, a.y, q.y), Pick(same, a.z, q.z), Pick(same, a.w, q.w)};
      Store(base, q, pairs.to + i, std::min(4, pairs.n - i));
    }
  }
}

void Mark([[maybe_unused]] u8* base, u32 at, u32 size) {  // tell the renderer's memory watch, as every guest store does
  for (u32 page = at & ~4095u; page < at + size; page += 4096) REX_CARD(page);
}

// Are the game's own constants what the code above takes them for? They are filled when the game starts.
bool Constants(const u8* base) {
  static std::atomic<int> known{0};
  if (const int k = known.load(std::memory_order_relaxed)) return k > 0;
  const auto is = [&](u32 at, u32 x, u32 y, u32 z, u32 w) { return R32(at) == x && R32(at + 4) == y && R32(at + 8) == z && R32(at + 12) == w; };
  const u32 one = 0x3F800000u, minus = 0xBF800000u;
  const bool good = is(kIdentity, 0, 0, 0, one) && is(kConjugate, one, one, one, minus) && is(kLastA, 0, 0, 0, ~0u) &&
                    is(kLastB, 0, 0, 0, ~0u) && is(kRestAtom, 0, 0, 0, one) && is(kRestAtom + 16, 0, 0, 0, one);
  if (known.exchange(good ? 1 : -1) == 0) {
    if (good) REXLOG_INFO("[pose-native] our own animation decoder is in use");
    else for (const u32 at : {kIdentity, kConjugate, kLastA, kLastB, kRestAtom, kRestAtom + 16})
      REXLOG_WARN("[pose-native] off, the game's constants are not the expected ones: {:08X} = {:08X} {:08X} {:08X} {:08X}", at, R32(at), R32(at + 4),
                  R32(at + 8), R32(at + 12));
  }
  return good;
}

enum class Leaf { kDone, kOther, kMotion, kFormat };
struct Work {
  int tracks = 0;
};

// The whole of sub_824546F0. Anything but kDone: nothing was written.
Leaf Animation(u8* base, u32 command, u32 job, u32 pose, Work& work) {
  const u32 bones = R16(job + 114), index = R16(command + 8), map_index = R16(command + 10), n_wanted = R16(job + 12);
  if (bones != R16(job + 20) || index >= R16(job + 36) || map_index >= R16(job + 44) || n_wanted > kMost) return Leaf::kOther;
  const u32 anim = R32(job + 32) + index * 0x30, map = R32(job + 40) + map_index * 0x18;
  if (!R32(job + 32) || !R32(job + 40)) return Leaf::kOther;
  if (R32(command + 24) || R16(command + 28)) return Leaf::kMotion;  // six bytes: axes of the root taken out of the pose
  if (!Known(base, anim)) return Leaf::kFormat;
  const u32 flags = R32(anim + 0x2C), how = R32(command + 32), atoms = R32(pose);
  const bool loops = (how & 0x80000000u) && (flags & 0x80000000u), rest_only = flags & 0x40000000u, some_positions = flags & 0x20000000u;
  const u32 data = R32(anim + 4), table = R32(anim + 0x10);
  const u32 list = R32(map), with = R32(map + 8), without = R32(map + 16);
  const u32 wanted = R32(job + 8), rest = R32(job + 16);
  Track rotations[kMost], positions[kMost];
  int n_rotations = 0, n_positions = 0;
  bool root = false;
  const I one = simde_mm_castps_si128(K(__builtin_bswap32(0x3F800000u)));
  const I still = simde_mm_loadu_si128((const I*)REX_RAW_ADDR(kIdentity));
  for (u32 i = 0; i < n_wanted; ++i) {
    const u32 bone = R8(wanted + i), track = R32(list + 4 * bone), atom = atoms + bone * 32, from = rest + bone * 0x50;
    I rotation = still, position = still;
    if (!rest_only) {
      rotation = simde_mm_loadu_si128((const I*)REX_RAW_ADDR(from + 16));
      position = simde_mm_blend_epi16(Three(REX_RAW_ADDR(from + 32)), one, 0xC0);
    }
    simde_mm_storeu_si128((I*)REX_RAW_ADDR(atom), rotation);
    simde_mm_storeu_si128((I*)REX_RAW_ADDR(atom + 16), position);
    if (track == 0xFFFFFFFFu) continue;
    const u32 entry = table + track * 16;
    rotations[n_rotations++] = {atom, data + R32(entry + 8), int(R32(entry + 12))};
    if (bone == 0) root = true;
    if (bone == 0 || rest_only || ((!some_positions || R8(with + bone)) && !R8(without + bone)))
      positions[n_positions++] = {atom, data + R32(entry), int(R32(entry + 4))};
  }
  work.tracks = n_rotations + n_positions;
  Decode(base, anim, RF(command + 12), loops, rotations, n_rotations, positions, n_positions);
  if (root) {
    // The game negates the root's once more (sub_82451DD0).
    const I sign = simde_mm_set_epi32(0x80, 0, 0, 0);
    I* const at = (I*)REX_RAW_ADDR(atoms);
    simde_mm_storeu_si128(at, simde_mm_xor_si128(simde_mm_loadu_si128(at), sign));
    if (how & 0x40000000u) simde_mm_storeu_si128(at, still);
    if (how & 0x20000000u) std::memcpy(REX_RAW_ADDR(atoms + 16), REX_RAW_ADDR(kNowhere), 12);
  }
  Mark(base, atoms, bones * 32);
  return Leaf::kDone;
}

// sub_82457D88, for the commands with root motion.
bool Tracks(PPCContext& __restrict ctx, u8* base, Work& work) {
  const u32 view = ctx.r4.u32, anim = R32(view), atoms = R32(ctx.r3.u32), n_rotations = ctx.r6.u32, n_positions = ctx.r8.u32;
  if (n_rotations > kMost || n_positions > kMost || !Known(base, anim)) return false;
  const u32 table = R32(view + 4) + R32(view + 12), data = R32(anim + 4);
  Track rotations[kMost], positions[kMost];
  const auto read = [&](Track* out, u32 pairs, u32 n, u32 half) {
    for (u32 i = 0; i < n; ++i) {
      const u32 entry = table + R32(pairs + 8 * i + 4) * 16 + half;
      out[i] = {atoms + R32(pairs + 8 * i) * 32, data + R32(entry), int(R32(entry + 4))};
    }
  };
  read(rotations, ctx.r5.u32, n_rotations, 8);
  read(positions, ctx.r7.u32, n_positions, 0);
  work.tracks = int(n_rotations + n_positions);
  Decode(base, anim, ctx.f1.f64, ctx.r10.u32 != 0, rotations, int(n_rotations), positions, int(n_positions));
  for (u32 i = 0; i < n_rotations; ++i) REX_CARD(rotations[i].to);
  for (u32 i = 0; i < n_positions; ++i) REX_CARD(positions[i].to);
  return true;
}

// ---- diagnostics --------------------------------------------------------------------------------------------------------
struct Side {
  std::atomic<uint64_t> calls{0}, tracks{0}, ns{0};
};
struct Counts {
  Side sides[2];  // the game's, ours
  std::atomic<uint64_t> compared{0}, different{0}, inner{0}, inner_different{0}, motion{0}, format{0}, other{0};
};
Counts g_counts;
std::atomic<int64_t> g_told{0};
thread_local bool t_plain = false;  // the game's code all the way down

bool Coin() {
  thread_local u32 turn = 1;
  turn ^= turn << 13, turn ^= turn >> 17, turn ^= turn << 5;
  return turn >> 31;
}
void Took(int side, int tracks, Clock::duration time) {
  Side& s = g_counts.sides[side];
  s.ns.fetch_add(uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(time).count()), std::memory_order_relaxed);
  s.tracks.fetch_add(uint64_t(tracks), std::memory_order_relaxed);
  s.calls.fetch_add(1, std::memory_order_relaxed);
}
void Report() {
  const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(Clock::now().time_since_epoch()).count();
  int64_t told = g_told.load(std::memory_order_relaxed);
  if (!told) g_told.compare_exchange_strong(told, now);
  if (!told || now - told < 10 || !g_told.compare_exchange_strong(told, now)) return;
  const auto take = [](std::atomic<uint64_t>& v) { return v.exchange(0, std::memory_order_relaxed); };
  double each[2], tracks[2];
  uint64_t calls[2];
  for (int i = 0; i < 2; ++i) {
    const double ns = double(take(g_counts.sides[i].ns));
    tracks[i] = double(take(g_counts.sides[i].tracks));
    calls[i] = take(g_counts.sides[i].calls);
    each[i] = tracks[i] ? ns / tracks[i] : 0;
  }
  REXLOG_INFO("[pose-native] {} s: ours {} animations, {:.0f} ns a track of {:.0f}; the game's {}, {:.0f} ns of {:.0f}; compared {} animations, {} "
              "different, {} track lists, {} different; left to the game: {} root motion, {} format, {} other",
              now - told, calls[1], each[1], calls[1] ? tracks[1] / double(calls[1]) : 0, calls[0], each[0],
              calls[0] ? tracks[0] / double(calls[0]) : 0, g_counts.compared.load(), g_counts.different.load(), g_counts.inner.load(),
              g_counts.inner_different.load(), take(g_counts.motion), take(g_counts.format), take(g_counts.other));
}

// Both on the same atoms, in random order; what ours left goes away again. Only the first is timed: the second finds the
// keys in the cache.
template <class Ours, class Theirs>
bool Compare(u8* base, u32 atoms, u32 bones, u32 anim, bool inner, Ours ours, Theirs theirs) {
  alignas(16) static thread_local u8 before[kMost * 32], mine[kMost * 32];
  const u32 size = std::min(bones, u32(kMost)) * 32;
  u8* const at = REX_RAW_ADDR(atoms);
  std::memcpy(before, at, size);
  const bool first = Coin();
  Work work;
  const auto start = Clock::now();
  if (!first) theirs();
  const auto their_time = Clock::now() - start;
  if (!first) std::memcpy(at, before, size);
  const bool done = ours(work);
  const auto our_time = Clock::now() - start;
  std::memcpy(mine, at, size);
  std::memcpy(at, before, size);
  theirs();
  if (!done) return false;
  first ? Took(1, work.tracks, our_time) : Took(0, work.tracks, their_time);
  (inner ? g_counts.inner : g_counts.compared).fetch_add(1);
  if (!std::memcmp(mine, at, size)) return true;
  (inner ? g_counts.inner_different : g_counts.different).fetch_add(1);
  static std::atomic<int> said{0};
  if (said.fetch_add(1) < 16) {
    u32 words = 0, where = 0;
    for (u32 i = size; i;) {
      i -= 4;
      if (std::memcmp(mine + i, at + i, 4)) where = i, ++words;
    }
    REXLOG_WARN("[pose-native] DIFFERENT: {} words of {} bones, first bone {} word {}: ours {:08X}, the game's {:08X}; formats {} {} {}, frames {}", words,
                bones, where / 32, where % 32 / 4, Word(mine + where), Word(at + where), R8(anim + 0x28), R8(anim + 0x29), R8(anim + 0x2A),
                R32(anim + 0x20));
  }
  return true;
}

}  // namespace

REX_HOOK_RAW(sub_824546F0) {
  const bool check = REXCVAR_GET(me3_pose_native_check), times = REXCVAR_GET(me3_pose_native_times);
  if (!check && !times) {
    if (REXCVAR_GET(me3_pose_native) && banjo::renut_gpu::Me3AbTargetOn(282) && Constants(base)) {
      ctx.fpscr.enableFlushMode();
      Work work;
      if (Animation(base, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, work) == Leaf::kDone) {
        ctx.r3.u64 = 1;
        return;
      }
    }
    return __imp__sub_824546F0(ctx, base);
  }
  if (!Constants(base)) return __imp__sub_824546F0(ctx, base);
  const u32 command = ctx.r3.u32, job = ctx.r4.u32, pose = ctx.r5.u32;
  Leaf leaf = Leaf::kDone;
  const auto ours = [&](Work& work) {
    ctx.fpscr.enableFlushMode();
    leaf = Animation(base, command, job, pose, work);
    return leaf == Leaf::kDone;
  };
  const auto theirs = [&] {
    ctx.r3.u64 = command, ctx.r4.u64 = job, ctx.r5.u64 = pose;
    t_plain = true;
    __imp__sub_824546F0(ctx, base);
    t_plain = false;
  };
  if (check) {
    // A command left to the game runs once, with its track lists compared below.
    const bool motion = R32(command + 24) || R16(command + 28), known = Known(base, R32(job + 32) + R16(command + 8) * 0x30);
    if (motion || !known) {
      (motion ? g_counts.motion : g_counts.format).fetch_add(1);
      __imp__sub_824546F0(ctx, base);
    } else if (!Compare(base, R32(pose), R16(job + 114), R32(job + 32) + R16(command + 8) * 0x30, false, ours, theirs)) {
      g_counts.other.fetch_add(1);
    }
    return Report();
  }
  const auto start = Clock::now();
  Work work;
  if (Coin()) {
    if (ours(work)) {
      ctx.r3.u64 = 1;
      Took(1, work.tracks, Clock::now() - start);
    } else {
      (leaf == Leaf::kMotion ? g_counts.motion : leaf == Leaf::kFormat ? g_counts.format : g_counts.other).fetch_add(1);
      __imp__sub_824546F0(ctx, base);
    }
  } else {
    theirs();
    // The same commands and the same count as ours: rotations and positions of the mapped bones.
    if (!R32(command + 24) && !R16(command + 28) && ctx.r3.u32) {
      const auto time = Clock::now() - start;
      const u32 map = R32(job + 40) + R16(command + 10) * 0x18, flags = R32(R32(job + 32) + R16(command + 8) * 0x30 + 0x2C);
      for (u32 i = 0; i < R16(job + 12); ++i) {
        const u32 bone = R8(R32(job + 8) + i);
        if (R32(R32(map) + 4 * bone) == 0xFFFFFFFFu) continue;
        work.tracks += 1 + (bone == 0 || (flags & 0x40000000u) ||
                            ((!(flags & 0x20000000u) || R8(R32(map + 8) + bone)) && !R8(R32(map + 16) + bone)));
      }
      Took(0, work.tracks, time);
    }
  }
  Report();
}

REX_HOOK_RAW(sub_82457D88) {
  const bool check = REXCVAR_GET(me3_pose_native_check), times = REXCVAR_GET(me3_pose_native_times);
  if ((check || times) && (t_plain || times)) return __imp__sub_82457D88(ctx, base);
  if (!check && !(REXCVAR_GET(me3_pose_native) && banjo::renut_gpu::Me3AbTargetOn(282))) return __imp__sub_82457D88(ctx, base);
  if (!Constants(base)) return __imp__sub_82457D88(ctx, base);
  if (!check) {
    ctx.fpscr.enableFlushMode();
    Work work;
    if (!Tracks(ctx, base, work)) __imp__sub_82457D88(ctx, base);
    return;
  }
  const PPCContext saved = ctx;
  const auto again = [&] {  // the registers of the call; the mode as it is now
    const auto mode = ctx.fpscr;
    ctx = saved;
    ctx.fpscr = mode;
    saved.fpscr.csr & ctx.fpscr.FlushMask ? ctx.fpscr.enableFlushMode() : ctx.fpscr.disableFlushMode();
  };
  u32 bones = 1;
  for (u32 i = 0; i < ctx.r6.u32; ++i) bones = std::max(bones, R32(ctx.r5.u32 + 8 * i) + 1);
  for (u32 i = 0; i < ctx.r8.u32; ++i) bones = std::max(bones, R32(ctx.r7.u32 + 8 * i) + 1);
  Compare(
      base, R32(ctx.r3.u32), bones, R32(ctx.r4.u32), true,
      [&](Work& work) {
        again();
        ctx.fpscr.enableFlushMode();
        return Tracks(ctx, base, work);
      },
      [&] {
        again();
        __imp__sub_82457D88(ctx, base);
      });
}
