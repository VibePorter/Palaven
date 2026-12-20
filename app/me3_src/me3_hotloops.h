#pragma once
namespace banjo::renut_gpu {
float Me3PrepassThreshold(float native_threshold);
void Me3PrepassExcluded();
}
#if defined(__SWITCH__) && defined(__aarch64__)
#include <arm_neon.h>
#include <bit>
#include <cstdint>

namespace banjo::renut_gpu {
bool Me3PeakOn();
bool Me3HeadHintOn();
}

namespace me3 {
// TU6 82F688CC. f12 is seeded with +0 and consumed only through fabs.
// Retain the final full iteration and scalar tail for their other live-outs.
// The caller already disabled flush mode on entry to the DSP block.
inline uint32_t PeakPrefix(const uint8_t *base, uint32_t addr, int32_t count, double &peak) {
  if (count < 8 || count > 4096 || addr > UINT32_MAX - uint32_t(count) * 4)
    return 0;
  const uint32_t prefix = (uint32_t(count) - 4) & ~3u;
  auto best = vdupq_n_u32(0);
  for (uint32_t i = 0; i < prefix; i += 4) {
    const auto words = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(base + addr + i * 4)));
    best = vmaxq_u32(best, vandq_u32(words, vdupq_n_u32(0x7fffffffu)));
  }
  // All nonfinite magnitudes sort after all finite floats. Resume the
  // original loop from its initial state for unordered comparisons.
  const uint32_t bits = vmaxvq_u32(best);
  if (bits >= 0x7f800000u)
    return 0;
  peak = double(std::bit_cast<float>(bits));
  return prefix;
}
}  // namespace me3
#endif
