// Mass Effect 3 - the hot loops of the sound engine (Wwise) in our own code (2026-12-23, me3_sound_native, A/B 263).
//
// Thread 82F189E0 uses half a core in a fight, on the cores the game thread queues for; about 60 % of that is a dozen
// small loops. Vector loops: NEON written here (on PC the same source through simde). Scalar loops: written by
// tools/me3/sound_scalar.py from the game's operations, with 32-bit floats instead of the recompiler's doubles.
//   82F31400 mix a channel into another, with a volume that may slide     82F33CF8 / 82F34020 pitch, 16-bit mono / stereo
//   82F4F8D0 / 82F51290 / 82F513E0 the room echo: multiply, add up, FFT   82F684D8 limiter   82F2CCF0 / 82EC5B70 filters
//
// The callers were optimised at link time and keep values in volatile registers across these calls (82F31788 keeps f3-f9
// over six calls of 82F31400), so nothing here writes a guest register, except the resamplers' result in r3. The results
// are the generated code's, bit for bit (multiply and add stay two steps), except fmadds: one rounding here, as on the
// console, two there. me3_sound_native = 2 runs both and compares. Notes: work/me3_perf_map/wwise_1223.md.
#if defined(__aarch64__)
#include <arm_neon.h>
#else  // before anything else that brings simde in without the native names
#define SIMDE_ARM_NEON_A32V7_ENABLE_NATIVE_ALIASES
#define SIMDE_ARM_NEON_A64V8_ENABLE_NATIVE_ALIASES
#include <simde/arm/neon.h>
#endif

#include "me3_sound.h"

#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/ppc.h>
#include <rex/ppc/diet_ops.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

#pragma clang fp contract(off)

REX_EXTERN(__imp__sub_82F31400);
REX_EXTERN(__imp__sub_82F33CF8);
REX_EXTERN(__imp__sub_82F34020);
REX_EXTERN(__imp__sub_82F2CCF0);
REX_EXTERN(__imp__sub_82EC5B70);
REX_EXTERN(__imp__sub_82F4F8D0);
REX_EXTERN(__imp__sub_82F51290);
REX_EXTERN(__imp__sub_82F513E0);
REX_EXTERN(__imp__sub_82F684D8);

namespace {

using F4 = float32x4_t;

#if (defined(_WIN32) || defined(__APPLE__))
inline uint8_t* At(uint8_t* base, uint32_t a) { return base + a + (a >= 0xE0000000u ? 0x1000u : 0u); }
#else
inline uint8_t* At(uint8_t* base, uint32_t a) { return base + a; }
#endif

inline uint32_t Load32(uint8_t* base, uint32_t a) {
  uint32_t v;
  std::memcpy(&v, At(base, a), 4);
  return __builtin_bswap32(v);
}
inline uint32_t Load16(uint8_t* base, uint32_t a) {
  uint16_t v;
  std::memcpy(&v, At(base, a), 2);
  return __builtin_bswap16(v);
}
inline void Store32(uint8_t* base, uint32_t a, uint32_t v) {
  v = __builtin_bswap32(v);
  std::memcpy(At(base, a), &v, 4);
}
inline void Store16(uint8_t* base, uint32_t a, uint32_t v) {
  const uint16_t w = __builtin_bswap16(uint16_t(v));
  std::memcpy(At(base, a), &w, 2);
}
#if defined(__aarch64__)
// Without a detour through an integer register.
inline float LoadF(uint8_t* base, uint32_t a) {
  float f;
  std::memcpy(&f, At(base, a), 4);
  const float32x2_t v = vset_lane_f32(f, vdup_n_f32(0.0f), 0);
  return vget_lane_f32(vreinterpret_f32_u8(vrev32_u8(vreinterpret_u8_f32(v))), 0);
}
inline void StoreF(uint8_t* base, uint32_t a, float f) {
  const float32x2_t v = vset_lane_f32(f, vdup_n_f32(0.0f), 0);
  f = vget_lane_f32(vreinterpret_f32_u8(vrev32_u8(vreinterpret_u8_f32(v))), 0);
  std::memcpy(At(base, a), &f, 4);
}
inline float Fma(float a, float b, float c) { return __builtin_fmaf(a, b, c); }
#else
inline float LoadF(uint8_t* base, uint32_t a) { return std::bit_cast<float>(Load32(base, a)); }
inline void StoreF(uint8_t* base, uint32_t a, float f) { Store32(base, a, std::bit_cast<uint32_t>(f)); }
// As the generated code: without FMA in the build a float fma would be a slow library call.
inline float Fma(float a, float b, float c) { return float(double(a) * double(b) + double(c)); }
#endif

inline F4 Load4(const uint8_t* p) { return vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(p))); }
inline void Store4(uint8_t* p, F4 v) { vst1q_u8(p, vrev32q_u8(vreinterpretq_u8_f32(v))); }

// The store cards of a range (REX_CARD of the generated code: a zero at base + page).
inline void Cards(uint8_t* base, uint32_t a, uint32_t bytes) {
  if (!bytes) return;
  for (uint32_t page = a >> 12, last = (a + bytes - 1) >> 12; page <= last; ++page) base[page] = 0;
}

// The largest |x| of the first whole blocks of a window, for the limiter. All but the last 4-7 values; NaN: none.
inline uint32_t PeakPrefix(uint8_t* base, uint32_t a, int32_t count, float& peak) {
  if (count < 8 || count > 4096) return 0;
  const uint32_t prefix = (uint32_t(count) - 4) & ~3u;
  const uint8_t* p = At(base, a);
  uint32x4_t best = vdupq_n_u32(0);
  for (uint32_t i = 0; i < prefix; i += 4)
    best = vmaxq_u32(best, vbicq_u32(vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p + 4 * i))), vdupq_n_u32(0x80000000u)));
  const uint32_t bits = vmaxvq_u32(best);
  if (bits >= 0x7F800000u) return 0;
  peak = std::bit_cast<float>(bits);
  return prefix;
}

#include "generated/default/me3_sound_scalar.inc"

// 82F31400: out += in * volume, 16 samples at a time; f1 the volume, f2 its step per sample.
bool Mix(PPCContext& ctx, uint8_t* base) {
  const uint32_t in = ctx.r4.u32, out = ctx.r5.u32, frames = Load16(base, ctx.r3.u32);
  if ((in | out) & 15) return false;
  ctx.fpscr.disableFlushMode();
  const float volume = float(ctx.f1.f64), step = float(ctx.f2.f64);
  if (step == 0.0f && volume == 0.0f) return true;
  const uint32_t blocks = std::max<uint32_t>((frames + 15) / 16, 1);
  const uint8_t* i = At(base, in);
  uint8_t* o = At(base, out);
  Cards(base, out, blocks * 64);
  if (step == 0.0f) {
    ctx.fpscr.enableFlushMode();
    const F4 v = vdupq_n_f32(volume);
    for (uint32_t n = blocks; n; --n, i += 64, o += 64) {
      const F4 a = vaddq_f32(vmulq_f32(Load4(i), v), Load4(o));
      const F4 b = vaddq_f32(vmulq_f32(Load4(i + 16), v), Load4(o + 16));
      const F4 c = vaddq_f32(vmulq_f32(Load4(i + 32), v), Load4(o + 32));
      const F4 d = vaddq_f32(vmulq_f32(Load4(i + 48), v), Load4(o + 48));
      Store4(o, a);
      Store4(o + 16, b);
      Store4(o + 32, c);
      Store4(o + 48, d);
    }
    return true;
  }
  const float first[4] = {volume, volume + step, float(std::fma(double(step), 2.0, double(volume))),
                          float(std::fma(double(step), 3.0, double(volume)))};
  const F4 four = vdupq_n_f32(step * 4.0f);
  F4 va = vld1q_f32(first);
  ctx.fpscr.enableFlushMode();
  F4 vb = vaddq_f32(va, four), vc = vaddq_f32(vb, four), vd = vaddq_f32(vc, four);
  const F4 eight = vaddq_f32(four, four), sixteen = vaddq_f32(eight, eight);
  for (uint32_t n = blocks; n; --n, i += 64, o += 64) {
    const F4 a = vaddq_f32(vmulq_f32(Load4(i), va), Load4(o));
    const F4 b = vaddq_f32(vmulq_f32(Load4(i + 16), vb), Load4(o + 16));
    const F4 c = vaddq_f32(vmulq_f32(Load4(i + 32), vc), Load4(o + 32));
    const F4 d = vaddq_f32(vmulq_f32(Load4(i + 48), vd), Load4(o + 48));
    va = vaddq_f32(va, sixteen);
    vb = vaddq_f32(vb, sixteen);
    vc = vaddq_f32(vc, sixteen);
    vd = vaddq_f32(vd, sixteen);
    Store4(o, a);
    Store4(o + 16, b);
    Store4(o + 32, c);
    Store4(o + 48, d);
  }
  return true;
}

// 82F33CF8 (mono) and 82F34020 (stereo to two planes): 16-bit samples at another speed, linear between two of them.
// r3 in {data, frames left +14}, r4 out {data, plane size +12, frames filled +14}, r5 frames wanted, r6 state {last
// sample(s) 0, frames consumed 24, frames made 28, position 16.16 32, speed 36}. r3 = 45 when the output is full, or 43.
template <uint32_t kChannels>
bool Pitch(PPCContext& ctx, uint8_t* base) {
  const uint32_t ib = ctx.r3.u32, ob = ctx.r4.u32, st = ctx.r6.u32, speed = Load32(base, st + 36);
  if (!speed) return false;  // the game traps
  ctx.fpscr.disableFlushMode();
  uint32_t pos = Load32(base, st + 32);
  const uint32_t made = Load32(base, st + 28), taken = Load32(base, st + 24), frames = Load16(base, ib + 14);
  const uint32_t want = ctx.r5.u32 - made;
  constexpr uint32_t kFrame = 2 * kChannels;
  const uint32_t src = Load32(base, ib) + taken * kFrame - kFrame;  // the frame before the first
  uint32_t out[kChannels];
  for (uint32_t c = 0; c < kChannels; ++c)
    out[c] = Load32(base, ob) + 4 * (made + (c ? Load16(base, ob + 12) : 0));

  const auto one = [&](uint32_t c, uint32_t from, uint32_t to) {  // a sample between two, as 32-bit integers
    const uint32_t a = uint32_t(int32_t(int16_t(from))), b = uint32_t(int32_t(int16_t(to)));
    const int32_t v = int32_t((b - a) * (pos & 0xFFFF) + (a << 16));
    StoreF(base, out[c], float(v) * 0x1p-31f);
    out[c] += 4;
  };

  // Between the last frame of the call before and the first one now.
  const uint32_t lead = std::min((speed - pos + 0xFFFF) / speed, want);
  if (lead) {
    uint32_t from[kChannels], to[kChannels];
    for (uint32_t c = 0; c < kChannels; ++c) {
      Cards(base, out[c], 4 * lead);
      from[c] = Load16(base, st + 2 * c);
      to[c] = Load16(base, src + kFrame + 2 * c);
    }
    for (uint32_t n = lead; n; --n) {
      for (uint32_t c = 0; c < kChannels; ++c) one(c, from[c], to[c]);
      pos += speed;
    }
  }

  const uint32_t count = std::min(want - lead, ((frames << 16) - pos + speed - 1) / speed);
  for (uint32_t c = 0; c < kChannels; ++c) Cards(base, out[c], 4 * count);
  if (count >= 4) {
    ctx.fpscr.enableFlushMode();
    const uint8_t* s = At(base, src);
    uint8_t* o[kChannels];
    for (uint32_t c = 0; c < kChannels; ++c) o[c] = At(base, out[c]);
    const uint32_t start[4] = {pos, pos + speed, pos + 2 * speed, pos + 3 * speed};
    uint32x4_t at = vld1q_u32(start);
    const uint32x4_t next = vdupq_n_u32(4 * speed), low = vdupq_n_u32(0xFFFF);
    const auto blend = [](int32x4_t pair, F4 t) {  // low half the earlier sample, high half the later one
      const F4 a = vcvtq_n_f32_s32(vshrq_n_s32(vshlq_n_s32(pair, 16), 16), 15);
      const F4 b = vcvtq_n_f32_s32(vshrq_n_s32(pair, 16), 15);
      return vaddq_f32(vmulq_f32(vsubq_f32(b, a), t), a);
    };
    for (uint32_t n = count / 4; n; --n) {
      const uint32_t p0 = (pos >> 16) * kFrame, p1 = ((pos + speed) >> 16) * kFrame,
                     p2 = ((pos + 2 * speed) >> 16) * kFrame, p3 = ((pos + 3 * speed) >> 16) * kFrame;
      const F4 t = vcvtq_n_f32_u32(vandq_u32(at, low), 16);
      if constexpr (kChannels == 1) {
        uint32_t w0, w1, w2, w3;
        std::memcpy(&w0, s + p0, 4);
        std::memcpy(&w1, s + p1, 4);
        std::memcpy(&w2, s + p2, 4);
        std::memcpy(&w3, s + p3, 4);
        const uint32x2_t a = vset_lane_u32(w1, vdup_n_u32(w0), 1), b = vset_lane_u32(w3, vdup_n_u32(w2), 1);
        const int32x4_t pairs = vreinterpretq_s32_u8(vrev16q_u8(vreinterpretq_u8_u32(vcombine_u32(a, b))));
        Store4(o[0], blend(pairs, t));
      } else {
        const uint8x16_t a = vrev16q_u8(vcombine_u8(vld1_u8(s + p0), vld1_u8(s + p1)));
        const uint8x16_t b = vrev16q_u8(vcombine_u8(vld1_u8(s + p2), vld1_u8(s + p3)));
        // a = L0 R0 L0' R0' L1 R1 L1' R1' (' = the later sample), b the same for 2 and 3
        const int16x8_t left_right = vreinterpretq_s16_s32(vuzp1q_s32(vreinterpretq_s32_u8(a), vreinterpretq_s32_u8(b)));
        const int16x8_t later = vreinterpretq_s16_s32(vuzp2q_s32(vreinterpretq_s32_u8(a), vreinterpretq_s32_u8(b)));
        Store4(o[0], blend(vreinterpretq_s32_s16(vtrn1q_s16(left_right, later)), t));
        Store4(o[1], blend(vreinterpretq_s32_s16(vtrn2q_s16(left_right, later)), t));
      }
      for (uint32_t c = 0; c < kChannels; ++c) o[c] += 16;
      at = vaddq_u32(at, next);
      pos += 4 * speed;
    }
    for (uint32_t c = 0; c < kChannels; ++c) out[c] += 16 * (count / 4);
  }
  if (count & 3) {
    ctx.fpscr.disableFlushMode();
    for (uint32_t n = count & 3; n; --n) {
      const uint32_t p = src + (pos >> 16) * kFrame;
      for (uint32_t c = 0; c < kChannels; ++c) one(c, Load16(base, p + 2 * c), Load16(base, p + kFrame + 2 * c));
      pos += speed;
    }
  }

  const uint32_t used = std::min(pos >> 16, frames), total = lead + count;
  if (used)
    for (uint32_t c = 0; c < kChannels; ++c) Store16(base, st + 2 * c, Load16(base, src + used * kFrame + 2 * c));
  Store32(base, st + 32, pos - (used << 16));
  Store16(base, ib + 14, frames - used);
  Store16(base, ob + 14, total + made);
  Store32(base, st + 24, used == frames ? 0 : used + taken);
  Cards(base, st, 40);
  Cards(base, ib, 16);
  Cards(base, ob, 16);
  if (total == want) {
    ctx.r3.s64 = 45;
  } else {
    Store32(base, st + 28, made + total);
    ctx.r3.s64 = 43;
  }
  return true;
}

// Complex numbers as re, im pairs. w: the other factor; turned: its (-im, re).
inline F4 Turn(F4 w) {
  const uint32x4_t sign = vreinterpretq_u32_u64(vdupq_n_u64(0x80000000ull));
  return vreinterpretq_f32_u32(veorq_u32(vreinterpretq_u32_f32(vrev64q_f32(w)), sign));
}
inline F4 Times(F4 a, F4 w) {
  return vaddq_f32(vmulq_f32(vtrn1q_f32(a, a), w), vmulq_f32(vtrn2q_f32(a, a), Turn(w)));
}

// 82F4F8D0: r3 = r4 * r5, r6 complex numbers.
bool Multiply(PPCContext& ctx, uint8_t* base) {
  const uint32_t to = ctx.r3.u32, a = ctx.r4.u32, b = ctx.r5.u32, n = (ctx.r6.u32 + 1) / 2;
  if ((to | a | b) & 15) return false;
  if (!n) return true;
  ctx.fpscr.enableFlushMode();
  Cards(base, to, 16 * n);
  uint8_t* o = At(base, to);
  const uint8_t *p = At(base, a), *q = At(base, b);
  uint32_t i = 0;
  for (; i + 4 <= n; i += 4, o += 64, p += 64, q += 64) {
    __builtin_prefetch(p + 512);
    __builtin_prefetch(q + 512);
    const F4 r0 = Times(Load4(p), Load4(q)), r1 = Times(Load4(p + 16), Load4(q + 16));
    const F4 r2 = Times(Load4(p + 32), Load4(q + 32)), r3 = Times(Load4(p + 48), Load4(q + 48));
    Store4(o, r0);
    Store4(o + 16, r1);
    Store4(o + 32, r2);
    Store4(o + 48, r3);
  }
  for (; i < n; ++i, o += 16, p += 16, q += 16) Store4(o, Times(Load4(p), Load4(q)));
  return true;
}

// 82F51290: r3 += r4, r5 floats.
bool AddUp(PPCContext& ctx, uint8_t* base) {
  const uint32_t to = ctx.r3.u32, from = ctx.r4.u32, n = (ctx.r5.u32 + 3) / 4;
  if ((to | from) & 15) return false;
  if (!n) return true;
  ctx.fpscr.enableFlushMode();
  Cards(base, to, 16 * n);
  uint8_t* o = At(base, to);
  const uint8_t* p = At(base, from);
  uint32_t i = 0;
  for (; i + 4 <= n; i += 4, o += 64, p += 64) {
    __builtin_prefetch(o + 512);
    __builtin_prefetch(p + 512);
    const F4 a = vaddq_f32(Load4(o), Load4(p)), b = vaddq_f32(Load4(o + 16), Load4(p + 16));
    const F4 c = vaddq_f32(Load4(o + 32), Load4(p + 32)), d = vaddq_f32(Load4(o + 48), Load4(p + 48));
    Store4(o, a);
    Store4(o + 16, b);
    Store4(o + 32, c);
    Store4(o + 48, d);
  }
  for (; i < n; ++i, o += 16, p += 16) Store4(o, vaddq_f32(Load4(o), Load4(p)));
  return true;
}

// a * b + c in two lanes, one rounding (on PC as the generated code does it, see Fma).
inline float32x2_t Fma2(float32x2_t a, float b, float32x2_t c) {
#if defined(__aarch64__)
  return vfma_n_f32(c, a, b);
#else
  float x[2], y[2];
  vst1_f32(x, a);
  vst1_f32(y, c);
  y[0] = Fma(x[0], b, y[0]);
  y[1] = Fma(x[1], b, y[1]);
  return vld1_f32(y);
#endif
}
inline float32x2_t Load2(const uint8_t* p) { return vreinterpret_f32_u8(vrev32_u8(vld1_u8(p))); }
inline void Store2(uint8_t* p, float32x2_t v) { vst1_u8(p, vrev32_u8(vreinterpret_u8_f32(v))); }

// The same step for the shortest lengths, one number at a time and (unlike the long ones) with fused operations.
bool FftShort(PPCContext& ctx, uint8_t* base, uint32_t data, uint32_t m, uint32_t plan) {
  ctx.fpscr.disableFlushMode();
  const size_t gap = size_t(ctx.r4.u32) * 8, leg = size_t(m) * 8;
  Cards(base, data, 32 * m);
  uint8_t* p = At(base, data);
  const uint8_t *w1 = At(base, Load32(base, plan + 72)), *w2 = w1, *w3 = w1;
  const bool back = Load32(base, plan + 4) != 0;
  const uint32x2_t re = vreinterpret_u32_u64(vdup_n_u64(0x80000000ull)), im = vreinterpret_u32_u64(vdup_n_u64(0x80000000ull << 32));
  const auto turn = [](float32x2_t v, uint32x2_t sign) {
    return vreinterpret_f32_u32(veor_u32(vreinterpret_u32_f32(vrev64_f32(v)), sign));
  };
  const auto times = [&](const uint8_t* at, const uint8_t* factor) {
    const float32x2_t v = Load2(at), w = Load2(factor);
    return Fma2(v, vget_lane_f32(w, 0), vmul_lane_f32(turn(v, re), w, 1));
  };
  for (uint32_t n = m; n; --n, p += 8, w1 += gap, w2 += 2 * gap, w3 += 3 * gap) {
    const float32x2_t a = Load2(p), b = times(p + leg, w1), c = times(p + 2 * leg, w2), d = times(p + 3 * leg, w3);
    const float32x2_t bd = vadd_f32(b, d), ac = vadd_f32(a, c), rest = vsub_f32(a, c), diff = vsub_f32(b, d);
    Store2(p, vadd_f32(ac, bd));
    Store2(p + leg, vadd_f32(rest, turn(diff, back ? re : im)));
    Store2(p + 2 * leg, vsub_f32(ac, bd));
    Store2(p + 3 * leg, vadd_f32(rest, turn(diff, back ? im : re)));
  }
  return true;
}

// 82F513E0: a radix-4 step of the FFT, in place. r3 data, r4 distance of the twiddles, r5 plan {backwards +4, twiddles
// +72}, r6 a quarter of the length.
bool Fft4(PPCContext& ctx, uint8_t* base) {
  const uint32_t data = ctx.r3.u32, m = ctx.r6.u32, plan = ctx.r5.u32;
  if (m == 1) return FftShort(ctx, base, data, m, plan);
  if (m < 2 || (m & 1) || (data & 15)) return false;
  ctx.fpscr.enableFlushMode();
  const size_t gap = size_t(ctx.r4.u32) * 8, leg = size_t(m) * 8;
  Cards(base, data, 32 * m);
  uint8_t* p = At(base, data);
  const uint8_t *w1 = At(base, Load32(base, plan + 72)), *w2 = w1, *w3 = w1;
  const uint64_t odd = 0x80000000ull << 32, even = 0x80000000ull;
  const bool back = Load32(base, plan + 4) != 0;
  const uint32x4_t s1 = vreinterpretq_u32_u64(vdupq_n_u64(back ? even : odd));
  const uint32x4_t s3 = vreinterpretq_u32_u64(vdupq_n_u64(back ? odd : even));
  const auto twiddles = [](const uint8_t* w, size_t d) {
    return vreinterpretq_f32_u8(vrev32q_u8(vcombine_u8(vld1_u8(w), vld1_u8(w + d))));
  };
  for (uint32_t n = m / 2; n; --n, p += 16) {
    const F4 a = Load4(p);
    const F4 b = Times(Load4(p + leg), twiddles(w1, gap));
    const F4 c = Times(Load4(p + 2 * leg), twiddles(w2, 2 * gap));
    const F4 d = Times(Load4(p + 3 * leg), twiddles(w3, 3 * gap));
    w1 += 2 * gap;
    w2 += 4 * gap;
    w3 += 6 * gap;
    const F4 bd = vaddq_f32(b, d), ac = vaddq_f32(a, c), rest = vsubq_f32(a, c);
    const uint32x4_t turned = vreinterpretq_u32_f32(vrev64q_f32(vsubq_f32(b, d)));
    Store4(p, vaddq_f32(ac, bd));
    Store4(p + leg, vaddq_f32(vreinterpretq_f32_u32(veorq_u32(turned, s1)), rest));
    Store4(p + 2 * leg, vsubq_f32(ac, bd));
    Store4(p + 3 * leg, vaddq_f32(vreinterpretq_f32_u32(veorq_u32(turned, s3)), rest));
  }
  return true;
}

// 82F2CCF0: r3 state (4 floats), r4 coefficients, r5 where the sample pointer is, r6 samples.
bool FilterHook(PPCContext& ctx, uint8_t* base) {
  ctx.fpscr.disableFlushMode();
  Cards(base, Load32(base, ctx.r5.u32), 4 * ctx.r6.u32);
  Cards(base, ctx.r3.u32, 16);
  Filter(ctx, base);
  return true;
}

// 82EC5B70: r3 buffer {data, plane size +12, frames +14}, r4 coefficients, r5 states of 16 bytes, r6 channels.
bool FilterEqHook(PPCContext& ctx, uint8_t* base) {
  ctx.fpscr.disableFlushMode();
  const uint32_t data = Load32(base, ctx.r3.u32), plane = 4 * Load16(base, ctx.r3.u32 + 12);
  for (uint32_t c = 0; c < ctx.r6.u32; ++c) Cards(base, data + c * plane, 4 * Load16(base, ctx.r3.u32 + 14));
  Cards(base, ctx.r5.u32, 16 * ctx.r6.u32);
  FilterEq(ctx, base);
  return true;
}

// 82F684D8: r3 state, r4-r10 and six stack slots the planes of six channels in and out, the last slot the frames.
constexpr uint32_t kLimiterState = 10176;  // allocated in 82F68F80; the second delay line starts at 5088
template <typename Fn>
void LimiterPlanes(PPCContext& ctx, uint8_t* base, Fn&& fn) {
  const uint32_t frames = Load32(base, ctx.r1.u32 + 124);
  for (uint32_t slot = 84; slot <= 116; slot += 8) fn(Load32(base, ctx.r1.u32 + slot), 4 * frames);
  fn(ctx.r10.u32, 4 * frames);
}
bool LimiterHook(PPCContext& ctx, uint8_t* base) {
  ctx.fpscr.disableFlushMode();
  Cards(base, ctx.r3.u32, kLimiterState);
  LimiterPlanes(ctx, base, [&](uint32_t a, uint32_t bytes) { Cards(base, a, bytes); });
  Limiter(ctx, base);
  return true;
}

// ---- me3_sound_native = 2: ours, undo, the game's, compare -----------------------------------------------------------

struct Range {
  uint32_t at, bytes;
  bool floats;
};
struct Tally {
  uint64_t calls = 0, left = 0, words = 0, near = 0, far = 0;
  double worst = 0;
};
constexpr const char* kNames[] = {"mix", "pitch mono", "pitch stereo", "filter", "eq filter", "echo multiply",
                                  "echo add", "echo fft", "limiter"};
thread_local Tally t_tally[9];
thread_local std::chrono::steady_clock::time_point t_since;

void Report() {
  const auto now = std::chrono::steady_clock::now();
  if (now - t_since < std::chrono::seconds(10)) return;
  t_since = now;
  for (int k = 0; k < 9; ++k) {
    const Tally& t = t_tally[k];
    REXLOG_INFO("[me3-sound] check {}: {} calls ({} left to the game), {} values, {} off by a rounding, {} DIFFERENT, "
                "largest difference {:.3g}", kNames[k], t.calls, t.left, t.words, t.near, t.far, t.worst);
  }
}

void Compare(Tally& t, const Range& r, const uint8_t* ours, const uint8_t* games) {
  for (uint32_t i = 0; i + 4 <= r.bytes; i += 4) {
    uint32_t a, b;
    std::memcpy(&a, ours + i, 4);
    std::memcpy(&b, games + i, 4);
    ++t.words;
    if (a == b) continue;
    const float x = std::bit_cast<float>(__builtin_bswap32(a)), y = std::bit_cast<float>(__builtin_bswap32(b));
    const double d = std::fabs(double(x) - double(y));
    // Samples are at most ~1; a rounding of an intermediate value shows as a few 2^-24 of the largest one around.
    if (r.floats && d <= std::max(1e-6, 1e-5 * std::fabs(double(y)))) ++t.near; else ++t.far;
    if (d > t.worst) t.worst = d;
  }
}

using Ours = bool (*)(PPCContext&, uint8_t*);
template <typename Game>
void Checked(int kind, PPCContext& ctx, uint8_t* base, Ours ours, Game&& game, const std::vector<Range>& ranges) {
  Tally& t = t_tally[kind];
  ++t.calls;
  std::vector<std::vector<uint8_t>> before, after;
  for (const Range& r : ranges) before.emplace_back(At(base, r.at), At(base, r.at) + r.bytes);
  const PPCContext saved = ctx;
  if (!ours(ctx, base)) {
    ++t.left;
    ctx = saved;
    ctx.fpscr.setcsr(ctx.fpscr.csr);
    game();
    return;
  }
  const uint32_t result = ctx.r3.u32;
  for (const Range& r : ranges) after.emplace_back(At(base, r.at), At(base, r.at) + r.bytes);
  for (size_t i = 0; i < ranges.size(); ++i) std::memcpy(At(base, ranges[i].at), before[i].data(), before[i].size());
  ctx = saved;
  ctx.fpscr.setcsr(ctx.fpscr.csr);
  game();
  for (size_t i = 0; i < ranges.size(); ++i) Compare(t, ranges[i], after[i].data(), At(base, ranges[i].at));
  if ((kind == 1 || kind == 2) && result != ctx.r3.u32) ++t.far;
  Report();
}

inline int Mode() {
  const int mode = me3::g_sound_mode.load(std::memory_order_relaxed);
  if (mode) {
    static const bool logged = [mode] {
      REXLOG_INFO("[me3-sound] the sound engine's hot loops in own code (me3_sound_native = {})", mode);
      return true;
    }();
    (void)logged;
  }
  return mode;
}

}  // namespace

#define SOUND_HOOK(kind, address, ours, ...)                                                             \
  REX_HOOK_RAW(sub_##address) {                                                                          \
    const int mode = Mode();                                                                             \
    if (mode == 2) [[unlikely]] {                                                                        \
      Checked(kind, ctx, base, ours, [&] { __imp__sub_##address(ctx, base); }, __VA_ARGS__);             \
      return;                                                                                            \
    }                                                                                                    \
    if (!mode || !ours(ctx, base)) __imp__sub_##address(ctx, base);                                      \
  }

namespace {
std::vector<Range> PitchRanges(PPCContext& ctx, uint8_t* base, uint32_t channels) {
  const uint32_t ob = ctx.r4.u32, st = ctx.r6.u32, made = Load32(base, st + 28);
  std::vector<Range> r{{st, 40, false}, {ctx.r3.u32, 16, false}, {ob, 16, false}};
  for (uint32_t c = 0; c < channels; ++c)
    r.push_back({Load32(base, ob) + 4 * (made + c * Load16(base, ob + 12)), 4 * (ctx.r5.u32 - made), true});
  return r;
}
std::vector<Range> EqRanges(PPCContext& ctx, uint8_t* base) {
  std::vector<Range> r{{ctx.r5.u32, 16 * ctx.r6.u32, true}};
  for (uint32_t c = 0; c < ctx.r6.u32; ++c)
    r.push_back({Load32(base, ctx.r3.u32) + 4 * c * Load16(base, ctx.r3.u32 + 12), 4 * Load16(base, ctx.r3.u32 + 14), true});
  return r;
}
std::vector<Range> LimiterRanges(PPCContext& ctx, uint8_t* base) {
  std::vector<Range> r{{ctx.r3.u32, kLimiterState, true}};
  LimiterPlanes(ctx, base, [&](uint32_t a, uint32_t bytes) { r.push_back({a, bytes, true}); });
  return r;
}
}  // namespace

SOUND_HOOK(0, 82F31400, Mix, {{ctx.r5.u32, std::max<uint32_t>((Load16(base, ctx.r3.u32) + 15) / 16, 1) * 64, true}})
SOUND_HOOK(1, 82F33CF8, Pitch<1>, PitchRanges(ctx, base, 1))
SOUND_HOOK(2, 82F34020, Pitch<2>, PitchRanges(ctx, base, 2))
SOUND_HOOK(3, 82F2CCF0, FilterHook,
           {{ctx.r3.u32, 16, true}, {ctx.r5.u32, 4, false}, {Load32(base, ctx.r5.u32), 4 * ctx.r6.u32, true}})
SOUND_HOOK(4, 82EC5B70, FilterEqHook, EqRanges(ctx, base))
SOUND_HOOK(5, 82F4F8D0, Multiply, {{ctx.r3.u32, 16 * ((ctx.r6.u32 + 1) / 2), true}})
SOUND_HOOK(6, 82F51290, AddUp, {{ctx.r3.u32, 16 * ((ctx.r5.u32 + 3) / 4), true}})
SOUND_HOOK(7, 82F513E0, Fft4, {{ctx.r3.u32, 32 * ctx.r6.u32, true}})
SOUND_HOOK(8, 82F684D8, LimiterHook, LimiterRanges(ctx, base))
