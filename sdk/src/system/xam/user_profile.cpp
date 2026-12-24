/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <chrono>
#include <condition_variable>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <fmt/format.h>

#include <rex/filesystem.h>
#include <rex/logging.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xam/user_profile.h>
#include <rex/cvar.h>

REXCVAR_DEFINE_BOOL(xam_signed_in_live, false, "Kernel",
                    "The profile reports itself signed in to Xbox LIVE (sign-in state 2) instead of locally (1); there "
                    "is still no network")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// ME3 (2026-12-13, port 358; pokersmash-nx via the ultimate base): XamUserWriteProfileSettings on one game thread could
// change the settings map while another read a setting.
REXCVAR_DEFINE_BOOL(pokersmash_profile_settings_lock, true, "Kernel",
                    "The profile's settings map and list behind one lock (AddSetting and GetSetting, the only two "
                    "that touch them): XamUserWriteProfileSettings may run on one game thread while another reads a "
                    "setting. false: no lock, as before")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

// ME3 (2026-12-24): the game writes its profile settings from script in the middle of a fight, and on the Switch each
// write is a file plus a commit of the save data, all on the game thread (B89 console run: 2 % of the thread's time in
// the 28-32 fps windows of a fight, in lumps).
REXCVAR_DEFINE_BOOL(profile_settings_async, false, "Kernel",
                    "The game's profile settings are written to disk by a thread of their own, at most once a second, "
                    "and not at all when nothing changed. false: written at once on the game's thread, as before")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace rex {
namespace system {
namespace xam {

namespace {
// Port 358 (pokersmash_profile_settings_lock): recursive, since AddSetting saves (SaveSetting) and GetSetting loads
// (LoadSetting) under it. The lock covers the containers only: a Setting* that GetSetting returned is still the
// caller's to use, and a later AddSetting of the same id frees it, as before.
std::recursive_mutex g_settings_mutex;
std::unique_lock<std::recursive_mutex> SettingsLock() {
  static const bool on = REXCVAR_GET(pokersmash_profile_settings_lock);
  if (!on)
    return std::unique_lock<std::recursive_mutex>();
  return std::unique_lock<std::recursive_mutex>(g_settings_mutex);
}

bool WriteSettingFile(const std::filesystem::path& path, const std::vector<uint8_t>& bytes) {
  std::error_code ec;
  std::filesystem::create_directories(path.parent_path(), ec);
  auto file = rex::filesystem::OpenFile(path, "wb");
  if (!file) {
    REXSYS_WARN("[save] profile setting could not be written to {}", rex::path_to_utf8(path));
    return false;
  }
  const bool written = fwrite(bytes.data(), 1, bytes.size(), file) == bytes.size();
  return fclose(file) == 0 && written;
}

// profile_settings_async. The newest bytes of every setting written in this session stay here, so a read never meets a
// file that is still to be written.
class SettingsWriter {
 public:
  void Write(ContentManager* content, const std::filesystem::path& path, std::vector<uint8_t> bytes) {
    std::lock_guard lock(mutex_);
    content_ = content;
    ++asked_;
    Entry& entry = entries_[path];
    if (entry.known && entry.bytes == bytes) return;  // on disk already, or about to be
    entry.bytes = std::move(bytes);
    entry.known = entry.dirty = true;
    dirty_ = true;
    if (!started_) {
      started_ = true;
      new std::thread([this] { Loop(); });  // never detached nor destroyed, as in me2_switch_save.cpp (libnx)
    }
    wake_.notify_one();
  }

  bool Read(const std::filesystem::path& path, std::vector<uint8_t>& bytes) {
    std::lock_guard lock(mutex_);
    const auto it = entries_.find(path);
    if (it == entries_.end() || !it->second.known) return false;
    bytes = it->second.bytes;
    return true;
  }

  // Everything still waiting goes to disk now, on the calling thread; returns when nothing is being written.
  void Flush() {
    std::lock_guard io(io_mutex_);
    std::vector<std::pair<std::filesystem::path, std::vector<uint8_t>>> work;
    ContentManager* content;
    uint64_t asked;
    {
      std::lock_guard lock(mutex_);
      if (!dirty_) return;
      for (auto& [path, entry] : entries_) {
        if (entry.dirty) work.emplace_back(path, entry.bytes);
        entry.dirty = false;
      }
      dirty_ = false;
      content = content_;
      asked = asked_;
    }
    const auto start = std::chrono::steady_clock::now();
    for (const auto& [path, bytes] : work) {
      if (WriteSettingFile(path, bytes)) continue;
      std::lock_guard lock(mutex_);
      Entry& entry = entries_[path];
      if (entry.bytes == bytes) entry.known = false;  // the next write of the same value tries again
    }
    content->NotifySavedGameWritten("profile setting");
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    REXSYS_INFO("[save] {} profile setting(s) written off the game thread in {:.1f} ms ({} writes asked for so far)",
                work.size(), ms, asked);
  }

 private:
  struct Entry {
    std::vector<uint8_t> bytes;
    bool known = false, dirty = false;
  };

  void Loop() {
    for (;;) {
      {
        std::unique_lock lock(mutex_);
        wake_.wait(lock, [this] { return dirty_; });
      }
      std::this_thread::sleep_for(std::chrono::seconds(1));  // the game writes several in a row
      Flush();
    }
  }

  std::mutex io_mutex_;  // one writer at a time; taken before mutex_
  std::mutex mutex_;
  std::condition_variable wake_;
  std::map<std::filesystem::path, Entry> entries_;
  ContentManager* content_ = nullptr;
  uint64_t asked_ = 0;
  bool dirty_ = false, started_ = false;
};
// Never destroyed: its thread waits in it until the process ends.
SettingsWriter& Writer() {
  static SettingsWriter* writer = new SettingsWriter;
  return *writer;
}
bool WritesAsync() {
  static const bool on = REXCVAR_GET(profile_settings_async);
  return on;
}
}  // namespace

void FlushProfileSettings() {
  if (WritesAsync()) Writer().Flush();
}

uint32_t UserProfile::signin_state() const {
  static const uint32_t state = REXCVAR_GET(xam_signed_in_live) ? 2u : 1u;
  return state;
}

UserProfile::UserProfile() {
  // 58410A1F checks the user XUID against a mask of 0x00C0000000000000 (3<<54),
  // if non-zero, it prevents the user from playing the game.
  // "You do not have permissions to perform this operation."
  xuid_ = 0xB13EBABEBABEBABE;
  name_ = "User";

  // https://cs.rin.ru/forum/viewtopic.php?f=38&t=60668&hilit=gfwl+live&start=195
  // https://github.com/arkem/py360/blob/master/py360/constants.py
  // XPROFILE_GAMER_YAXIS_INVERSION
  AddSetting(std::make_unique<Int32Setting>(0x10040002, 0));
  // XPROFILE_OPTION_CONTROLLER_VIBRATION
  AddSetting(std::make_unique<Int32Setting>(0x10040003, 3));
  // XPROFILE_GAMERCARD_ZONE
  AddSetting(std::make_unique<Int32Setting>(0x10040004, 0));
  // XPROFILE_GAMERCARD_REGION
  AddSetting(std::make_unique<Int32Setting>(0x10040005, 0));
  // XPROFILE_GAMERCARD_CRED
  AddSetting(std::make_unique<Int32Setting>(0x10040006, 0xFA));
  // XPROFILE_GAMERCARD_REP
  AddSetting(std::make_unique<FloatSetting>(0x5004000B, 0.0f));
  // XPROFILE_OPTION_VOICE_MUTED
  AddSetting(std::make_unique<Int32Setting>(0x1004000C, 0));
  // XPROFILE_OPTION_VOICE_THRU_SPEAKERS
  AddSetting(std::make_unique<Int32Setting>(0x1004000D, 0));
  // XPROFILE_OPTION_VOICE_VOLUME
  AddSetting(std::make_unique<Int32Setting>(0x1004000E, 0x64));
  // XPROFILE_GAMERCARD_MOTTO
  AddSetting(std::make_unique<UnicodeSetting>(0x402C0011, u""));
  // XPROFILE_GAMERCARD_TITLES_PLAYED
  AddSetting(std::make_unique<Int32Setting>(0x10040012, 1));
  // XPROFILE_GAMERCARD_ACHIEVEMENTS_EARNED
  AddSetting(std::make_unique<Int32Setting>(0x10040013, 0));
  // XPROFILE_GAMER_DIFFICULTY
  AddSetting(std::make_unique<Int32Setting>(0x10040015, 0));
  // XPROFILE_GAMER_CONTROL_SENSITIVITY
  AddSetting(std::make_unique<Int32Setting>(0x10040018, 0));
  // Preferred color 1
  AddSetting(std::make_unique<Int32Setting>(0x1004001D, 0xFFFF0000u));
  // Preferred color 2
  AddSetting(std::make_unique<Int32Setting>(0x1004001E, 0xFF00FF00u));
  // XPROFILE_GAMER_ACTION_AUTO_AIM
  AddSetting(std::make_unique<Int32Setting>(0x10040022, 1));
  // XPROFILE_GAMER_ACTION_AUTO_CENTER
  AddSetting(std::make_unique<Int32Setting>(0x10040023, 0));
  // XPROFILE_GAMER_ACTION_MOVEMENT_CONTROL
  AddSetting(std::make_unique<Int32Setting>(0x10040024, 0));
  // XPROFILE_GAMER_RACE_TRANSMISSION
  AddSetting(std::make_unique<Int32Setting>(0x10040026, 0));
  // XPROFILE_GAMER_RACE_CAMERA_LOCATION
  AddSetting(std::make_unique<Int32Setting>(0x10040027, 0));
  // XPROFILE_GAMER_RACE_BRAKE_CONTROL
  AddSetting(std::make_unique<Int32Setting>(0x10040028, 0));
  // XPROFILE_GAMER_RACE_ACCELERATOR_CONTROL
  AddSetting(std::make_unique<Int32Setting>(0x10040029, 0));
  // XPROFILE_GAMERCARD_TITLE_CRED_EARNED
  AddSetting(std::make_unique<Int32Setting>(0x10040038, 0));
  // XPROFILE_GAMERCARD_TITLE_ACHIEVEMENTS_EARNED
  AddSetting(std::make_unique<Int32Setting>(0x10040039, 0));

  // If we set this, games will try to get it.
  // XPROFILE_GAMERCARD_PICTURE_KEY
  AddSetting(std::make_unique<UnicodeSetting>(0x4064000F, u"gamercard_picture_key"));

  // XPROFILE_TITLE_SPECIFIC1
  AddSetting(std::make_unique<BinarySetting>(0x63E83FFF));
  // XPROFILE_TITLE_SPECIFIC2
  AddSetting(std::make_unique<BinarySetting>(0x63E83FFE));
  // XPROFILE_TITLE_SPECIFIC3
  AddSetting(std::make_unique<BinarySetting>(0x63E83FFD));
}

void UserProfile::AddSetting(std::unique_ptr<Setting> setting) {
  const auto lock = SettingsLock();  // ME3 port 358: pokersmash_profile_settings_lock
  Setting* previous_setting = setting.get();
  std::swap(settings_[setting->setting_id], previous_setting);

  if (setting->is_set && setting->is_title_specific()) {
    SaveSetting(setting.get());
  }

  if (previous_setting) {
    // replace: swap out the old setting from the owning list
    for (auto vec_it = setting_list_.begin(); vec_it != setting_list_.end(); ++vec_it) {
      if (vec_it->get() == previous_setting) {
        vec_it->swap(setting);
        break;
      }
    }
  } else {
    // new setting: add to the owning list
    setting_list_.push_back(std::move(setting));
  }
}

UserProfile::Setting* UserProfile::GetSetting(uint32_t setting_id) {
  const auto lock = SettingsLock();  // ME3 port 358: pokersmash_profile_settings_lock
  const auto& it = settings_.find(setting_id);
  if (it == settings_.end()) {
    return nullptr;
  }
  UserProfile::Setting* setting = it->second;
  if (setting->is_title_specific()) {
    // If what we have loaded in memory isn't for the title that is running
    // right now, then load it from disk.
    if (kernel_state_->title_id() != setting->loaded_title_id) {
      LoadSetting(setting);
    }
  }
  return setting;
}

void UserProfile::LoadSetting(UserProfile::Setting* setting) {
  if (setting->is_title_specific()) {
    auto content_dir = kernel_state_->content_manager()->ResolveGameUserContentPath();
    auto setting_id = fmt::format("{:08X}", setting->setting_id);
    auto file_path = content_dir / setting_id;
    if (std::vector<uint8_t> newest; WritesAsync() && Writer().Read(file_path, newest)) {
      setting->Deserialize(std::move(newest));
      setting->loaded_title_id = kernel_state_->title_id();
      return;
    }
    auto file = rex::filesystem::OpenFile(file_path, "rb");
    if (file) {
      fseek(file, 0, SEEK_END);
      uint32_t input_file_size = static_cast<uint32_t>(ftell(file));
      fseek(file, 0, SEEK_SET);

      std::vector<uint8_t> serialized_data(input_file_size);
      fread(serialized_data.data(), 1, serialized_data.size(), file);
      fclose(file);
      setting->Deserialize(serialized_data);
      setting->loaded_title_id = kernel_state_->title_id();
    }
  } else {
    // Unsupported for now.  Other settings aren't per-game and need to be
    // stored some other way.
    REXSYS_WARN("Attempting to load unsupported profile setting from disk");
  }
}

void UserProfile::SaveSetting(UserProfile::Setting* setting) {
  if (setting->is_title_specific()) {
    auto serialized_setting = setting->Serialize();
    auto content_dir = kernel_state_->content_manager()->ResolveGameUserContentPath();
    if (WritesAsync()) {
      Writer().Write(kernel_state_->content_manager(), content_dir / fmt::format("{:08X}", setting->setting_id),
                     std::move(serialized_setting));
      return;
    }
    std::error_code ec;
    std::filesystem::create_directories(content_dir, ec);
    auto setting_id = fmt::format("{:08X}", setting->setting_id);
    auto file_path = content_dir / setting_id;
    auto file = rex::filesystem::OpenFile(file_path, "wb");
    if (!file) {
      REXSYS_WARN("[save] profile setting {} could not be written to {}", setting_id,
                  rex::path_to_utf8(file_path));
      return;
    }
    fwrite(serialized_setting.data(), 1, serialized_setting.size(), file);
    fclose(file);
    kernel_state_->content_manager()->NotifySavedGameWritten("profile setting");
  } else {
    // Unsupported for now.  Other settings aren't per-game and need to be
    // stored some other way.
    REXSYS_WARN("Attempting to save unsupported profile setting to disk");
  }
}

}  // namespace xam
}  // namespace system
}  // namespace rex
