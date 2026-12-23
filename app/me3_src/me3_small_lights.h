// The small-light cut's test (me3_perf_hooks.cpp, me3_light_small_*), shared with our own sunlight pass (me3_static_light.cpp),
// which makes it in its own loop: the separate walk over the lists is not needed then.
#pragma once

#include <bit>
#include <cstdint>
#include <cstring>

namespace me3 {

struct SmallLights {
  bool ours = false;  // this light pass: the lists were not masked, the pass's loop leaves the small meshes out
  float factor = 0.0f, max_radius = 0.0f;
  uint64_t visible = 0, left = 0;  // counted by the loop, for the [light-cull] line
  uint32_t light = 0;              // the light whose pass runs
};
extern SmallLights g_small_lights;  // the render thread's

// 'psi': the primitive's scene info; 'cam': the view's origin.
inline bool SmallForLight(const uint8_t* base, uint32_t psi, const float cam[3], float factor, float max_radius) {
  if (psi < 0x10000u || psi >= 0xF0000000u) return false;
  const auto f = [&](uint32_t at) {
    uint32_t v;
    std::memcpy(&v, base + psi + at, 4);
    return std::bit_cast<float>(__builtin_bswap32(v));
  };
  const float r = f(0x4C);
  if (!(r > 0.0f) || r > max_radius) return false;
  const float dx = f(0x34) - cam[0], dy = f(0x38) - cam[1], dz = f(0x3C) - cam[2];
  const float d = r * factor;
  return dx * dx + dy * dy + dz * dz > d * d;  // false for NaN
}

}  // namespace me3
