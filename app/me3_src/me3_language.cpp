// ME3 (2026-12-18): the game's language as a toml key. ME3 asks XGetLanguage, which the SDK answers from user_language
// (an Xbox 360 XLanguage id); this file sets user_language from the readable key me3_language, before the game or the
// ME2 import (me3_me2_import.cpp) asks for it. The disc has the text files of English, German, French, Spanish, Italian,
// Japanese, Polish and Russian (biogame_*.tlk).
//
//   me3_language = "default"   leave user_language as the toml / command line has it (the old way, e.g. user_language = 12)
//   me3_language = "english" | "german" | "french" | "spanish" | "italian" | "japanese" | "polish" | "russian"
//   me3_language = "system"    the console's (Windows: the display) language when the disc has it, else English
//
// The voices and most packages stay English (the disc has no other language's); the text, and the menus' language
// dependent parts of this port (the local-career labels), follow. Fonts: see the notes of 2026-12-18 (Cyrillic).
#include <cctype>
#include <string>

#include <rex/cvar.h>
#include <rex/logging.h>

#if REX_PLATFORM_SWITCH
#include <switch.h>
#elif defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

REXCVAR_DEFINE_STRING(me3_language, "default", "ME3",
                      "Game language: default (user_language as configured), english, german, french, spanish, italian, "
                      "japanese, polish, russian, or system (the console's / Windows display language)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace me3::language {
namespace {
// Xbox 360 XLanguage ids.
constexpr unsigned kEnglish = 1, kJapanese = 2, kGerman = 3, kFrench = 4, kSpanish = 5, kItalian = 6, kPolish = 11,
                   kRussian = 12;

unsigned SystemLanguage() {
#if REX_PLATFORM_SWITCH
  unsigned id = kEnglish;
  if (R_SUCCEEDED(setInitialize())) {
    u64 code = 0;
    SetLanguage language = SetLanguage_ENUS;
    if (R_SUCCEEDED(setGetSystemLanguage(&code)) && R_SUCCEEDED(setMakeLanguage(code, &language))) {
      switch (language) {
        case SetLanguage_JA: id = kJapanese; break;
        case SetLanguage_FR:
        case SetLanguage_FRCA: id = kFrench; break;
        case SetLanguage_DE: id = kGerman; break;
        case SetLanguage_IT: id = kItalian; break;
        case SetLanguage_ES:
        case SetLanguage_ES419: id = kSpanish; break;
        case SetLanguage_RU: id = kRussian; break;
        default: id = kEnglish; break;
      }
    }
    setExit();
  }
  return id;
#elif defined(_WIN32)
  switch (PRIMARYLANGID(GetUserDefaultUILanguage())) {
    case LANG_JAPANESE: return kJapanese;
    case LANG_FRENCH: return kFrench;
    case LANG_GERMAN: return kGerman;
    case LANG_SPANISH: return kSpanish;
    case LANG_ITALIAN: return kItalian;
    case LANG_POLISH: return kPolish;
    case LANG_RUSSIAN: return kRussian;
    default: return kEnglish;
  }
#else
  return kEnglish;
#endif
}
}  // namespace

// Called by the app after the runtime is set up, before the game asks XGetLanguage.
void Apply() {
  std::string name = REXCVAR_GET(me3_language);
  for (char& c : name) c = char(std::tolower(static_cast<unsigned char>(c)));
  unsigned id = 0;
  if (name == "default" || name.empty()) return;
  if (name == "english") id = kEnglish;
  else if (name == "german") id = kGerman;
  else if (name == "french") id = kFrench;
  else if (name == "spanish") id = kSpanish;
  else if (name == "italian") id = kItalian;
  else if (name == "japanese") id = kJapanese;
  else if (name == "polish") id = kPolish;
  else if (name == "russian") id = kRussian;
  else if (name == "system") id = SystemLanguage();
  else {
    REXLOG_WARN("[me3-language] me3_language = \"{}\" is not known: user_language is left as configured", name);
    return;
  }
  rex::cvar::SetFlagByName("user_language", std::to_string(id));
  REXLOG_INFO("[me3-language] {} (Xbox language {})", name, id);
}
}  // namespace me3::language
