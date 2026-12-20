// ME3 (2026-12-15): replace the game's Xbox prompt textures with the Switch artwork under icons/png.
// Match the original untiled guest texels by their FNV-1a hash; the package assets remain untouched.

#include <rex/cvar.h>
#include <rex/logging.h>

#include <cstdint>
#include <cstring>
#include <mutex>
#include <unordered_set>

REXCVAR_DEFINE_BOOL(me3_switch_button_icons, false, "ME3",
                    "Replace ME3's Xbox button glyph textures with the Switch icon artwork")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace renut::gpu {
extern bool (*g_texture_replace)(uint32_t width, uint32_t height, uint8_t* guest_texels);
extern bool (*g_texture_replace_wants)(uint32_t width, uint32_t height);
}  // namespace renut::gpu

namespace {

struct IconReplacement {
  uint64_t hash;
  uint32_t width;
  uint32_t height;
  const uint8_t* texels;
  const char* name;
};

#include "me3_button_icons_data.inc"

uint64_t Fnv1a64(const uint8_t* p, size_t n) {
  uint64_t h = 0xCBF29CE484222325ull;
  for (size_t i = 0; i < n; ++i) {
    h ^= p[i];
    h *= 0x100000001B3ull;
  }
  return h;
}

bool WantsReplacement(uint32_t width, uint32_t height) {
  static const bool on = REXCVAR_GET(me3_switch_button_icons);
  if (!on) return false;
  return (width == 32 && height == 32) || (width == 64 && height == 64) || (width == 512 && height == 512);
}

bool Replace(uint32_t width, uint32_t height, uint8_t* texels) {
  const size_t bytes = size_t(width) * height * 4;
  const uint64_t hash = Fnv1a64(texels, bytes);
  for (const IconReplacement& r : kMe3Icons) {
    if (r.hash != hash || r.width != width || r.height != height) continue;
    std::memcpy(texels, r.texels, bytes);

    static std::mutex log_mutex;
    static std::unordered_set<uint64_t> logged;
    {
      std::lock_guard<std::mutex> lock(log_mutex);
      if (logged.insert(r.hash).second) REXLOG_INFO("[me3-icons] {} -> Switch glyph", r.name);
    }
    return true;
  }
  return false;
}

struct Install {
  Install() {
    renut::gpu::g_texture_replace_wants = WantsReplacement;
    renut::gpu::g_texture_replace = [](uint32_t width, uint32_t height, uint8_t* texels) {
      return Replace(width, height, texels);
    };
  }
} g_install;

}  // namespace
