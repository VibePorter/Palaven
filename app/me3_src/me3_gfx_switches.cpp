// Mass Effect 3 (2026-12-22): UE3's own graphics switches (GSystemSettings), one cvar each, changeable while the game runs.
// The object is 0x83B119E8 (TU6; the initializer 825E58B8 loads its data at +4 through sub_825E1E28, whose name / field tables
// gave the offsets: work/re_tools/me3_settings_offsets.py; the readers: me3_settings_readers.py). Every value is a 32-bit UBOOL.
// Written between frames, from Swap on UE3's render thread. A field that holds anything but 0 or 1 is left alone.
#include <atomic>
#include <cstdint>
#include <cstring>

#include <rex/cvar.h>
#include <rex/logging.h>

// -1 = the game's value (coalesced.bin), 0 = off, 1 = on.
REXCVAR_DEFINE_INT32(me3_game_aa, -1, "ME3/Graphics",
                     "The game's own anti-aliasing pass (UE3 bAllowPostprocessAA, an FXAA on the final picture; the renderer "
                     "has its own, me2_renut_fxaa): -1 the game's (on), 0 off, 1 on. A/B 212")
    .range(-1, 1);
REXCVAR_DEFINE_INT32(me3_composite_lights, -1, "ME3/Graphics",
                     "UE3 CompositeDynamicLights: lights without shadows join a dynamic object's light environment instead of "
                     "drawing it once more: -1 the game's (off), 0 off, 1 on. A/B 213")
    .range(-1, 1);
REXCVAR_DEFINE_INT32(me3_dominant_shadows, -1, "ME3/Graphics",
                     "UE3 bAllowWholeSceneDominantShadows: -1 the game's (on), 0 off, 1 on. A/B 214")
    .range(-1, 1);
REXCVAR_DEFINE_INT32(me3_light_env_shadows, -1, "ME3/Graphics",
                     "UE3 LightEnvironmentShadows (characters' shadows from their light environment): -1 the game's (on), 0 off, "
                     "1 on. A/B 215")
    .range(-1, 1);
REXCVAR_DEFINE_INT32(me3_ambient_occlusion, -1, "ME3/Graphics", "UE3 AmbientOcclusion: -1 the game's (on), 0 off, 1 on. A/B 216")
    .range(-1, 1);
REXCVAR_DEFINE_INT32(me3_film_grain, -1, "ME3/Graphics", "UE3 FilmGrain: -1 the game's (on), 0 off, 1 on. A/B 217")
    .range(-1, 1);
REXCVAR_DEFINE_INT32(me3_light_shafts, -1, "ME3/Graphics", "UE3 bAllowLightShafts: -1 the game's (on), 0 off, 1 on. A/B 218")
    .range(-1, 1);

namespace banjo::renut_gpu {
bool Me3AbTargetOn(int target);  // banjo_renut_tuning.cpp
}

namespace {

constexpr uint32_t kSettingsData = 0x83B119E8u + 4;

struct Switch {
  const char* name;
  uint32_t offset;
  int target;
  int32_t (*wanted)();
  int32_t game = -1;     // the game's own value, once seen
  int32_t written = -1;  // what is in the field from here (-1: nothing)
  bool refused = false;
};

#define ME3_SWITCH(cvar, offset, target) {#cvar, offset, target, [] { return int32_t(REXCVAR_GET(cvar)); }}
Switch g_switches[] = {
    ME3_SWITCH(me3_game_aa, 0xB8, 212),
    ME3_SWITCH(me3_composite_lights, 0x24, 213),
    ME3_SWITCH(me3_dominant_shadows, 0x3AC, 214),
    ME3_SWITCH(me3_light_env_shadows, 0x378, 215),
    ME3_SWITCH(me3_ambient_occlusion, 0x40, 216),
    ME3_SWITCH(me3_film_grain, 0x80, 217),
    ME3_SWITCH(me3_light_shafts, 0x4C, 218),
};
#undef ME3_SWITCH

}  // namespace

// Once a frame from Swap (me3_hooks.cpp), on UE3's render thread.
void Me3GfxSwitchesFrame(uint8_t* base) {
  for (Switch& s : g_switches) {
    if (s.refused) continue;
    const int32_t wanted = s.wanted();
    if (wanted < 0 && s.written < 0) continue;
    uint32_t raw;
    std::memcpy(&raw, base + kSettingsData + s.offset, 4);
    const uint32_t value = __builtin_bswap32(raw);
    if (value > 1) {
      s.refused = true;
      REXLOG_WARN("[me3-gfx] {}: the field holds {:08X}, not a switch; left alone", s.name, value);
      continue;
    }
    if (int32_t(value) != s.written) s.game = int32_t(value);  // first look, or the game loaded its settings again
    const int32_t next = wanted >= 0 && banjo::renut_gpu::Me3AbTargetOn(s.target) ? wanted : s.game;
    if (s.written < 0) REXLOG_INFO("[me3-gfx] {} = {} (the game's value: {})", s.name, wanted, s.game);
    if (next != int32_t(value)) {
      raw = __builtin_bswap32(uint32_t(next));
      std::memcpy(base + kSettingsData + s.offset, &raw, 4);
    }
    s.written = next;
  }
}
