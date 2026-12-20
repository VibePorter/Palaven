// ME3 (2026-12-18): New Game -> Import ME2 Character from a folder of ME2 PC saves, with no desktop step.
//
// ME3's own import (ImportAllCareersXenon / LegacyLoadList) lists the saved games of the ME2 title (454108CE, content
// type 1) next to its own. At startup this file converts the newest save (or every save, me3_me2_import_all) of the
// folder me3_me2_import_dir ("" = the folder ME2 next to the executable: /switch/me3-nx/ME2 on the console) from the PC
// byte order to the Xbox 360's (me3_me2_save.cpp) and writes it as a saved game of 454108CE:
//   <saved game root>/<xuid>/454108CE/00000001/<Name>_30_<Class>_<yymmdd>/Save_0001.xbsav  + its content header.
// Confirmed on the PC build (2026-12-18): the career is listed on the Import screen.
// An existing folder is never replaced (delete it to stage again); ME3's own careers are never touched.
// Already-converted Xbox saves (.xbsav) are staged as they are. Same tool on the desktop: tools/me3/me2_import.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include <fmt/format.h>
#include <rex/cvar.h>
#include <rex/filesystem.h>
#include <rex/logging.h>
#include <rex/runtime.h>
#include <rex/string/utf8.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xam/content_manager.h>
#include <rex/system/xcontent.h>
#include <rex/system/xam/user_profile.h>

#include "me3_me2_save.h"

REXCVAR_DEFINE_BOOL(me3_me2_import, true, "ME3",
                    "Stage the ME2 saves of me3_me2_import_dir as ME2 careers at startup, so New Game -> Import ME2 "
                    "Character lists them")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_STRING(me3_me2_import_dir, "", "ME3",
                      "Folder with the ME2 saves to import (PC .pcsav or Xbox .xbsav files of one career); \"\" = the "
                      "folder ME2 next to the executable")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_me2_import_all, false, "ME3",
                    "Stage every save of the folder (names kept) instead of only the newest (as Save_0001)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_STRING(me3_me2_import_latin_names, "auto", "ME3",
                      "The imported character's first name in Latin letters (the default Russian Джон / Джейн -> John / "
                      "Jane, other Cyrillic transliterated; PC saves only). auto = only when the game is not in Russian "
                      "(user_language 12, or a game_overlay_root with BIOGame_RUS.tlk): the English game's fonts have no "
                      "Cyrillic and draw squares; on; off = as the save stores it")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_me2_import_swap_name, true, "ME3",
                    "Stage the character's first name with the two bytes of every UTF-16 unit exchanged: the game reads the "
                    "name in that order (stored as in a genuine Xbox save it draws as squares, in any language). Off = "
                    "keep the save's bytes")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_STRING(me3_me2_import_name, "Shepard", "ME3", "The character name in the staged career's folder and title")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace fs = std::filesystem;

namespace {
constexpr uint32_t kMe2Title = 0x454108CE;
constexpr uint64_t kDefaultXuid = 0xB13EBABEBABEBABEull;  // the local user of both the PC session and the console
constexpr uint32_t kDevice = 1;                           // the SDK's hard drive

struct Source {
  fs::path path;
  fs::file_time_type time;
};

bool ReadAll(const fs::path& path, std::vector<uint8_t>& data) {
  FILE* f = rex::filesystem::OpenFile(path, "rb");
  if (!f) return false;
  std::fseek(f, 0, SEEK_END);
  const long size = std::ftell(f);
  std::fseek(f, 0, SEEK_SET);
  data.resize(size > 0 ? size_t(size) : 0);
  const bool ok = size > 0 && std::fread(data.data(), 1, data.size(), f) == data.size();
  std::fclose(f);
  return ok;
}

bool WriteAll(const fs::path& path, const std::vector<uint8_t>& data) {
  FILE* f = rex::filesystem::OpenFile(path, "wb");
  if (!f) return false;
  const bool ok = std::fwrite(data.data(), 1, data.size(), f) == data.size();
  return std::fclose(f) == 0 && ok;
}

std::string Lower(std::string s) {
  for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

// Is the game itself in Russian? XGetLanguage answers from user_language (12); a Russian overlay (game_overlay_root with
// the RU disc's BIOGame_RUS.tlk) also makes it Russian.
bool GameInRussian() {
  if (rex::cvar::GetFlagByName("user_language") == "12") return true;
  const std::string overlay = rex::cvar::GetFlagByName("game_overlay_root");
  if (overlay.empty()) return false;
  std::error_code ec;
  return fs::exists(fs::path(overlay) / "Biogame" / "CookedXenon" / "BIOGame_RUS.tlk", ec) ||
         fs::exists(fs::path(overlay) / "BioGame" / "CookedXenon" / "BIOGame_RUS.tlk", ec);
}
}  // namespace

namespace me2::me1_import {
// Called by the app after the runtime is set up, before the game first looks for saved games (me2_main.cpp).
void Startup(rex::Runtime* runtime) {
  if (!REXCVAR_GET(me3_me2_import)) return;
  const std::string dir_text = REXCVAR_GET(me3_me2_import_dir);
  const fs::path dir = dir_text.empty() ? rex::filesystem::GetExecutableFolder() / "ME2" : fs::path(dir_text);
  std::error_code ec;
  if (!fs::is_directory(dir, ec)) return;  // nothing to import: silent

  std::vector<Source> sources;
  for (const auto& entry : fs::directory_iterator(dir, ec)) {
    if (!entry.is_regular_file(ec)) continue;
    const std::string ext = Lower(entry.path().extension().string());
    if (ext == ".pcsav" || ext == ".xbsav") sources.push_back({entry.path(), entry.last_write_time(ec)});
  }
  if (sources.empty()) {
    REXLOG_INFO("[me2-import] {} holds no .pcsav / .xbsav", rex::path_to_utf8(dir));
    return;
  }
  std::sort(sources.begin(), sources.end(), [](const Source& a, const Source& b) { return a.time < b.time; });
  const bool all = REXCVAR_GET(me3_me2_import_all);
  if (!all) sources.erase(sources.begin(), sources.end() - 1);

  auto* kernel = REX_KERNEL_STATE();
  auto* content = kernel ? kernel->content_manager() : nullptr;
  if (!content) {
    REXLOG_ERROR("[me2-import] no content manager yet");
    return;
  }
  const fs::path root = content->saved_game_root().empty() ? content->root_path() : content->saved_game_root();
  uint64_t xuid = kernel->user_profile() ? kernel->user_profile()->xuid() : 0;
  if (!xuid) xuid = kDefaultXuid;

  const std::string latin_mode = Lower(REXCVAR_GET(me3_me2_import_latin_names));
  const bool latin = latin_mode == "on" || latin_mode == "true" || (latin_mode == "auto" && !GameInRussian());
  // Convert first: nothing is written unless every chosen save converts.
  struct Staged { std::string name; std::vector<uint8_t> data; };
  std::vector<Staged> staged;
  std::string class_name = "Soldier";
  for (const Source& s : sources) {
    std::vector<uint8_t> in, out;
    std::string error;
    bool pc = false;
    uint32_t version = 0;
    if (!ReadAll(s.path, in) || !me3::me2save::Convert(in, out, error, &pc, &version, latin)) {
      REXLOG_ERROR("[me2-import] {}: {}", rex::path_to_utf8(s.path.filename()), error.empty() ? "unreadable" : error);
      return;
    }
    std::string name = all ? rex::path_to_utf8(s.path.stem()) + ".xbsav" : "Save_0001.xbsav";
    REXLOG_INFO("[me2-import] {}: ME2 save version {}, {}, {} bytes, first name {}", rex::path_to_utf8(s.path.filename()),
                version, pc ? "PC -> Xbox 360" : "already Xbox 360", in.size(),
                !pc ? "as stored" : latin ? "in Latin letters where needed" : "as stored");
    class_name = me3::me2save::ClassName(in);
    std::vector<uint8_t> data = pc ? std::move(out) : std::move(in);
    if (REXCVAR_GET(me3_me2_import_swap_name)) {
      std::string swap_error;
      if (!me3::me2save::SwapFirstName(data, swap_error))
        REXLOG_WARN("[me2-import] {}: first name not exchanged ({})", rex::path_to_utf8(s.path.filename()), swap_error);
      else
        REXLOG_INFO("[me2-import] {}: first name bytes exchanged (me3_me2_import_swap_name)", rex::path_to_utf8(s.path.filename()));
    }
    staged.push_back({name, std::move(data)});
  }

  const auto stamp = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
  std::tm tm{};
#if defined(_WIN32)
  localtime_s(&tm, &stamp);
#else
  localtime_r(&stamp, &tm);
#endif
  const std::string folder = fmt::format("{}_30_{}_{:02}{:02}{:02}", REXCVAR_GET(me3_me2_import_name), class_name,
                                         tm.tm_year % 100, tm.tm_mon + 1, tm.tm_mday);
  const fs::path title_root = root / fmt::format("{:016X}", xuid) / fmt::format("{:08X}", kMe2Title);
  const fs::path career = title_root / "00000001" / folder;

  // Already staged (same bytes): nothing to do. A same-named folder with other content is the user's: leave it.
  if (fs::exists(career, ec)) {
    std::vector<uint8_t> existing;
    const bool same = ReadAll(career / staged.back().name, existing) && existing == staged.back().data;
    REXLOG_INFO("[me2-import] {} already exists ({}); not replaced", rex::path_to_utf8(career),
                same ? "same save" : "different content, kept");
    return;
  }
  // The folder is named after the day, so an earlier day's staging of the same save is found by its content.
  for (const auto& e : fs::directory_iterator(title_root / "00000001", ec)) {
    if (!e.is_directory(ec)) continue;
    std::vector<uint8_t> existing;
    if (ReadAll(e.path() / staged.back().name, existing) && existing == staged.back().data) {
      REXLOG_INFO("[me2-import] {} already holds this save; not staged again", rex::path_to_utf8(e.path()));
      return;
    }
  }
  fs::create_directories(career, ec);
  for (const Staged& s : staged)
    if (!WriteAll(career / s.name, s.data)) {
      REXLOG_ERROR("[me2-import] cannot write {}", rex::path_to_utf8(career / s.name));
      return;
    }
  rex::system::xam::XCONTENT_AGGREGATE_DATA data;
  data.device_id = kDevice;
  data.content_type = rex::system::XContentType::kSavedGame;
  data.set_display_name(rex::string::to_utf16(fmt::format("{} - {} (ME2 import)", REXCVAR_GET(me3_me2_import_name), class_name)));
  data.set_file_name(folder);
  data.xuid = 0;  // as the console's own ME2 careers (the header's owner is empty)
  data.title_id = kMe2Title;
  content->WriteContentHeaderFile(xuid, data);
  REXLOG_INFO("[me2-import] staged {} save(s) -> {}", staged.size(), rex::path_to_utf8(career));
}
}  // namespace me2::me1_import
