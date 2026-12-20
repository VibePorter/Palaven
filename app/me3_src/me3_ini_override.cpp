// ME3 (TU6) - override game config values (the Xbox Coalesced ini) at load time from a cvar, without touching the game
// data. 2026-12-19. Mechanism ported from me2_src/me2_ini_override.cpp; the hook point is ME3's, found by call graph:
//
//   sub_824E74A0(this = GConfig @ 0x83AE1100, r4 = section TCHAR*, r5 = key TCHAR*, r6 = out TArray<FString>* (the values found; GetString uses element 0), r7 = file TCHAR*) -> bool
//   is the one lookup every typed reader ends in: GetInt (sub_824E7E98), GetBool, GetFloat and the FSystemSettingsData loader
//   sub_825E1E28 call GetString sub_824E78F8, which calls it (it walks the config layers; each layer's vtable slot 1 fills the
//   out FString). After it returns true, an override whose section and key match replaces the out FString's text, as if
//   the ini had it (a new FString from the game's own FString(const TCHAR*) sub_82465DA0 is swapped in, the old one freed by
//   ~FString sub_82853598). A key the ini does not have is left alone (nothing is added).
//   NOT covered: values the engine reads as a whole section (UObject::LoadConfig: the class properties of xe-biogame.ini,
//   e.g. SFXDuringAsyncWorkTicker PSCCullDistance). Those need a hook on the section lookup (not done).
//
// me3_ini_override = "Section:Key=Value|Section:Key=Value" (section and key compare case-insensitively). Empty = off.

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/platform.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

// Switch default (2026-12-19). Each line is one thing, see work/me3_game_settings_1219.md:
//   shadows   MaxShadowResolution 512 / 432 -> 256 (about a quarter / a third of the pixels of a shadow map)
//   decals    DecalCullDistanceScale 1.0 -> 0.7 (fewer decals walked and drawn)
//   foliage   FoliageDrawRadiusMultiplier 1.0 -> 0.8
//   particles ParticleLODBias 0 -> 1 (one level lower particle detail)
//   GC        TimeBetweenPurgingPendingKillObjects 30 -> 60 s (the main-thread spikes half as often)
//   audio     Wwise obstruction/occlusion 0.2 -> 0.3 s, environment 0.1 -> 0.2 s
#if REX_PLATFORM_SWITCH
#define ME3_INI_OVERRIDE_DEFAULT                                                                               \
  "SystemSettings:MaxShadowResolution=256|Engine.Engine:MaxShadowResolution=256|"                           \
  "SystemSettings:DecalCullDistanceScale=0.7|SystemSettings:FoliageDrawRadiusMultiplier=0.8|"                \
  "SystemSettings:ParticleLODBias=1|Engine.Engine:TimeBetweenPurgingPendingKillObjects=60|"                  \
  "WwiseAudioSettings:UpdateObsOccTime=0.3|WwiseAudioSettings:UpdateEnvAudioTime=0.2"
#else
#define ME3_INI_OVERRIDE_DEFAULT ""
#endif

REXCVAR_DEFINE_STRING(me3_ini_override, ME3_INI_OVERRIDE_DEFAULT, "ME3",
                      "Override game config values (Coalesced ini) at load, \"Section:Key=Value|...\" (only keys the "
                      "ini has, read through GetString); empty = off. The Switch default lowers shadow resolution, decal "
                      "and foliage distance, particle detail, GC frequency and Wwise update rates")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REX_EXTERN(__imp__sub_824E74A0);  // GConfig lookup: (this, section TCHAR*, key TCHAR*, out FString*, file TCHAR*) -> bool
// Called without hooking them, spelled in two parts so tools/direct_calls.py (which counts every literal 8-digit 82...
// address in the sources as hooked) keeps them direct in the optimised codegen.
#define ME3_GUEST_FN(hi, lo) __imp__sub_##hi##lo
#define ME3_FSTRING_CTOR ME3_GUEST_FN(8246, 5DA0)  // FString::FString(const TCHAR*)
#define ME3_FSTRING_DTOR ME3_GUEST_FN(8285, 3598)  // FString::~FString()
REX_EXTERN(ME3_FSTRING_CTOR);
REX_EXTERN(ME3_FSTRING_DTOR);

namespace {

uint32_t Load32(const uint8_t* base, uint32_t address) {
  uint32_t v = 0;
  std::memcpy(&v, base + address, sizeof(v));
  return __builtin_bswap32(v);
}

void Store32(uint8_t* base, uint32_t address, uint32_t value) {
  value = __builtin_bswap32(value);
  std::memcpy(base + address, &value, sizeof(value));
}

struct Override {
  std::string section, key, value;
  std::atomic<uint32_t> applied{0};
  std::atomic<bool> logged{false};
  Override() = default;
  Override(Override&& o) noexcept : section(std::move(o.section)), key(std::move(o.key)), value(std::move(o.value)) {}
};

struct State {
  std::vector<Override> items;
};

char Lower(char c) { return (c >= 'A' && c <= 'Z') ? char(c - 'A' + 'a') : c; }

std::string Trim(const std::string& s) {
  const size_t a = s.find_first_not_of(" \t\"");
  if (a == std::string::npos) return {};
  const size_t b = s.find_last_not_of(" \t\"");
  return s.substr(a, b - a + 1);
}

State& Get() {
  static State s = [] {
    State st;
    const std::string text = REXCVAR_GET(me3_ini_override);
    size_t start = 0;
    while (start <= text.size()) {
      size_t end = text.find('|', start);
      if (end == std::string::npos) end = text.size();
      const std::string item = Trim(text.substr(start, end - start));
      start = end + 1;
      if (item.empty()) continue;
      const size_t colon = item.find(':');
      const size_t eq = item.find('=', colon == std::string::npos ? 0 : colon);
      if (colon == std::string::npos || eq == std::string::npos || colon == 0 || eq == colon + 1) {
        REXLOG_WARN("[me3-ini] ignored \"{}\": expected Section:Key=Value", item);
        continue;
      }
      Override o;
      o.section = Trim(item.substr(0, colon));
      o.key = Trim(item.substr(colon + 1, eq - colon - 1));
      o.value = Trim(item.substr(eq + 1));
      REXLOG_INFO("[me3-ini] override [{}] {}={}", o.section, o.key, o.value);
      st.items.push_back(std::move(o));
    }
    return st;
  }();
  return s;
}

// A guest null-terminated TCHAR string (UTF-16BE) equals an ASCII string.
bool TcharEquals(const uint8_t* base, uint32_t at, const std::string& ascii) {
  if (!at) return false;
  for (size_t i = 0; i <= ascii.size(); ++i) {
    const uint16_t ch = uint16_t(base[at + 2 * i] << 8 | base[at + 2 * i + 1]);
    if (i == ascii.size()) return ch == 0;
    if (ch > 0x7F || Lower(char(ch)) != Lower(ascii[i])) return false;
  }
  return false;
}

// Guest FString (Data, Num including the terminator, Max) equals an ASCII string.
bool GuestStringEquals(const uint8_t* base, uint32_t fstring, const std::string& ascii, bool ignore_case) {
  const uint32_t data = Load32(base, fstring);
  const uint32_t num = Load32(base, fstring + 4);
  if (!data || num != ascii.size() + 1) return false;
  for (size_t i = 0; i < ascii.size(); ++i) {
    const uint16_t ch = uint16_t(base[data + 2 * i] << 8 | base[data + 2 * i + 1]);
    if (ch > 0x7F) return false;
    const char c = char(ch);
    if (ignore_case ? Lower(c) != Lower(ascii[i]) : c != ascii[i]) return false;
  }
  return true;
}

std::string GuestStringToAscii(const uint8_t* base, uint32_t fstring) {
  const uint32_t data = Load32(base, fstring);
  const uint32_t num = Load32(base, fstring + 4);
  std::string out;
  for (uint32_t i = 0; data && i + 1 < num && i < 120; ++i) {
    const uint16_t ch = uint16_t(base[data + 2 * i] << 8 | base[data + 2 * i + 1]);
    out.push_back(ch >= 0x20 && ch < 0x80 ? char(ch) : ' ');
  }
  return out;
}

void WriteTchar(uint8_t* base, uint32_t at, const std::string& text) {
  for (size_t i = 0; i <= text.size(); ++i) {
    const uint16_t ch = i < text.size() ? uint16_t(uint8_t(text[i])) : 0;
    base[at + 2 * i] = uint8_t(ch >> 8);
    base[at + 2 * i + 1] = uint8_t(ch);
  }
}

void ApplyToString(PPCContext& ctx, uint8_t* base, uint32_t out_fstring, Override& o) {
  if (GuestStringEquals(base, out_fstring, o.value, false)) return;
  // Scratch on the guest stack below this hook's frame: temp FString (12 bytes) + the text.
  const size_t text_bytes = (o.value.size() + 1) * 2;
  const uint32_t sp = (ctx.r1.u32 - 0x200u - uint32_t(text_bytes) - 0x40u) & ~15u;
  const uint32_t temp_fstring = sp + 0x90, value_text = sp + 0xA0;
  Store32(base, sp, ctx.r1.u32);  // back chain
  const std::string old = GuestStringToAscii(base, out_fstring);
  WriteTchar(base, value_text, o.value);
  const uint64_t r1 = ctx.r1.u64;
  ctx.r1.u64 = sp;
  ctx.r3.u64 = temp_fstring;
  ctx.r4.u64 = value_text;
  ME3_FSTRING_CTOR(ctx, base);  // temp = FString(value_text), allocated by the game
  for (uint32_t i = 0; i < 12; i += 4) {  // swap: the out string takes the new text, temp the old one
    const uint32_t a = Load32(base, out_fstring + i), b = Load32(base, temp_fstring + i);
    Store32(base, out_fstring + i, b);
    Store32(base, temp_fstring + i, a);
  }
  ctx.r3.u64 = temp_fstring;
  ME3_FSTRING_DTOR(ctx, base);  // free the old text
  ctx.r1.u64 = r1;
  const uint32_t n = ++o.applied;
  if (!o.logged.exchange(true))
    REXLOG_INFO("[me3-ini] [{}] {}: \"{}\" -> \"{}\"", o.section, o.key, old, o.value);
  else if (n == 2)
    REXLOG_INFO("[me3-ini] [{}] {} read again (the game asks more than once)", o.section, o.key);
}

}  // namespace

REX_HOOK_RAW(sub_824E74A0) {
  const uint32_t section = ctx.r4.u32, key = ctx.r5.u32, out = ctx.r6.u32;
  __imp__sub_824E74A0(ctx, base);
  if (!ctx.r3.u32 || !out || !section || !key) return;
  State& s = Get();
  if (s.items.empty()) return;
  Override* hit = nullptr;
  for (Override& o : s.items)
    if (TcharEquals(base, key, o.key) && TcharEquals(base, section, o.section)) { hit = &o; break; }
  if (!hit) return;
  const uint64_t r3 = ctx.r3.u64, r4 = ctx.r4.u64, r5 = ctx.r5.u64, r6 = ctx.r6.u64, r7 = ctx.r7.u64, lr = ctx.lr;
  // r6 is a TArray<FString> {Data, Num, Max} (GetString, sub_824E78F8, takes element 0 of it and frees the array with the
  // TArray<FString> destructor sub_826EA650): the string to replace is the first element, not the array itself.
  // (Treating the array as one FString corrupted it: Ryujinx and console crashed in the allocator, 2026-12-19.)
  const uint32_t array_data = Load32(base, out), array_num = Load32(base, out + 4);
  if (!array_data || int32_t(array_num) <= 0) return;
  ApplyToString(ctx, base, array_data, *hit);
  ctx.r3.u64 = r3;
  ctx.r4.u64 = r4;
  ctx.r5.u64 = r5;
  ctx.r6.u64 = r6;
  ctx.r7.u64 = r7;
  ctx.lr = lr;
}
