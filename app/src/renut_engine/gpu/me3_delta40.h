#pragma once
#include "sa2_line_compare.h"
#include <bit>
#include <cstring>

#if defined(__aarch64__)
namespace sa2::renut {
// ME3 narrow list positions 0..25 map to chunks 18..43, 26..39 to 62..75.
// The short final chunk (76) is handled separately by CaptureDelta.
template <auto &List, bool MultiLoad>
inline unsigned CopyDelta40(const uint8_t *device, uint8_t *shadow, uint8_t *out, uint64_t *header) {
  static_assert([] {
    if (List.whole != 40 || List.count != 41 || List.index[40] != 76) return false;
    for (unsigned j = 0; j < 40; ++j) {
      const unsigned i = j < 26 ? j + 18 : j + 36;
      if (List.index[j] != i || List.offset[j] != 64 * (i < 30 ? i : i + 128)) return false;
    }
    return true;
  }());
  uint64_t bits = 0;
  for (unsigned k = 0; k < 40; k += 8)
    bits |= uint64_t(Lines64DiffMask8<MultiLoad>(device, shadow, List.offset + k)) << k;
  header[0] = ((bits & 0x3ffffffull) << 18) | ((bits >> 26) << 62);
  header[1] = bits >> 28;
  unsigned n = 0;
  for (; bits; bits &= bits - 1) {
    const unsigned at = List.offset[std::countr_zero(bits)];
    std::memcpy(shadow + at, device + at, 64);
    std::memcpy(out + 64 * n, device + at, 64);
    ++n;
  }
  return n;
}
}  // namespace sa2::renut
#endif
