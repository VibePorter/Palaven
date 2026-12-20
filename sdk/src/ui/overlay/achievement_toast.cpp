/**
 * @file        ui/overlay/achievement_toast.cpp
 * @brief       Achievement toast implementation. See achievement_toast.h for details.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#include <rex/ui/overlay/achievement_toast.h>
#include <imgui.h>

#include <algorithm>
#include <cfloat>

#include <rex/cvar.h>

#include <rex/ui/immediate_drawer.h>

REXCVAR_DECLARE(uint32_t, user_language);  // defined in xam_user.cpp

namespace rex::ui {

namespace {

// Dunwall (2026-12-04): the heading in the language the achievement names come in (user_language, as the title's XDBF
// is read in kernel_state.cpp); English for the others. UTF-8; the toast font has Latin Extended-A and Cyrillic.
const char* UnlockedTitle() {
  switch (REXCVAR_GET(user_language)) {
    case 3: return "Erfolg freigeschaltet";                // German
    case 4: return "Succ\xC3\xA8s d\xC3\xA9" "bloqu\xC3\xA9";  // French: Succes debloque
    case 5: return "Logro desbloqueado";                    // Spanish
    case 6: return "Obiettivo sbloccato";                   // Italian
    case 9: return "Conquista desbloqueada";                // Portuguese
    case 11: return "Osi\xC4\x85gni\xC4\x99" "cie odblokowane";  // Polish: Osiagniecie odblokowane
    case 12:  // Russian: Dostizhenie polucheno
      return "\xD0\x94\xD0\xBE\xD1\x81\xD1\x82\xD0\xB8\xD0\xB6\xD0\xB5\xD0\xBD\xD0\xB8\xD0\xB5 "
             "\xD0\xBF\xD0\xBE\xD0\xBB\xD1\x83\xD1\x87\xD0\xB5\xD0\xBD\xD0\xBE";
    default: return "Achievement Unlocked";
  }
}

}  // namespace

AchievementToastDialog::AchievementToastDialog(ImGuiDrawer* drawer,
                                               ImmediateDrawer* immediate_drawer,
                                               rex::Runtime* runtime)
    : AchievementNotificationDialog(drawer), icon_cache_(immediate_drawer, runtime) {}

AchievementToastDialog::~AchievementToastDialog() {}

void AchievementToastDialog::Push(const rex::system::AchievementEvent& event) {
  std::lock_guard<std::mutex> lock(mutex_);
  queue_.push_back({event, std::chrono::steady_clock::now()});
  idle_since_.reset();
  idle_notified_ = false;
}

bool AchievementToastDialog::IsIdle() {
  std::lock_guard<std::mutex> lock(mutex_);
  return queue_.empty() && idle_notified_;
}

void AchievementToastDialog::OnDraw(ImGuiIO& io) {
  auto now = std::chrono::steady_clock::now();

  PendingToast toast;
  float age = 0.0f;
  bool have_toast = false;
  bool notify_idle = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    while (!queue_.empty()) {
      if (!queue_.front().visible_since) {
        queue_.front().visible_since = now;
      }
      age = std::chrono::duration<float>(now - *queue_.front().visible_since).count();
      if (age >= kDisplaySeconds) {
        queue_.pop_front();
      } else {
        break;
      }
    }
    if (queue_.empty()) {
      // Dunwall (2026-12-04): empty for kIdleSeconds -> NotifyIdle once, and the owner may delete the dialog
      // (rex_app.cpp), so that no ImGui dialog stays registered between unlocks.
      if (!idle_since_) idle_since_ = now;
      if (!idle_notified_ && std::chrono::duration<float>(now - *idle_since_).count() >= kIdleSeconds) {
        idle_notified_ = true;
        notify_idle = true;
      }
    } else {
      idle_since_.reset();
      toast = queue_.front();
      have_toast = true;
    }
  }
  if (!have_toast) {
    if (notify_idle) NotifyIdle();  // outside the lock: the callback may lead to this dialog's deletion
    return;
  }

  float alpha = 1.0f;
  if (age < 0.3f)
    alpha = age / 0.3f;
  else if (age > kDisplaySeconds - 0.5f)
    alpha = (kDisplaySeconds - age) / 0.5f;
  alpha = std::max(0.0f, std::min(1.0f, alpha));

  // Dunwall (2026-12-04): sized to its text (at least 320 px), anchored to the bottom-right corner, in the toast font.
  const float pad = 16.0f;
  ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x - pad, io.DisplaySize.y - pad), ImGuiCond_Always,
                          ImVec2(1.0f, 1.0f));
  ImGui::SetNextWindowSizeConstraints(ImVec2(320.0f, 70.0f), ImVec2(io.DisplaySize.x * 0.6f, FLT_MAX));
  ImFont* font = imgui_drawer()->toast_font();
  const ToastStyle& s = imgui_drawer()->style().toast;
  ImGui::SetNextWindowBgAlpha(s.background_alpha * alpha);

  ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoNav |
                           ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                           ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_AlwaysAutoResize;
  // Colors carry the fade envelope; the style holds them at full opacity.
  auto faded = [alpha](ImVec4 c) { return ImVec4(c.x, c.y, c.z, c.w * alpha); };

  if (font) ImGui::PushFont(font, font->LegacySize);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, s.rounding);
  ImGui::PushStyleColor(ImGuiCol_Text, faded(s.text));
  if (ImGui::Begin("##ach_toast", nullptr, flags)) {
    ImmediateTexture* icon = icon_cache_.GetIcon(toast.event.achievement);
    if (icon) {
      ImGui::Image(reinterpret_cast<ImTextureID>(icon), ImVec2(s.icon_size, s.icon_size));
      ImGui::SameLine();
    }

    ImGui::BeginGroup();
    ImGui::PushStyleColor(ImGuiCol_Text, faded(s.title));
    ImGui::TextUnformatted(UnlockedTitle());
    ImGui::PopStyleColor();
    ImGui::TextUnformatted(toast.event.achievement.label.c_str());
    ImGui::SameLine();
    ImGui::TextDisabled(" (%dG)", static_cast<int>(toast.event.achievement.gamerscore));
    ImGui::EndGroup();
  }
  ImGui::End();
  ImGui::PopStyleColor();
  ImGui::PopStyleVar();
  if (font) ImGui::PopFont();
}

}  // namespace rex::ui
