/**
 * @file        rex/ui/overlay/achievement_notification.h
 * @brief       Replaceable achievement notification dialog interface.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <functional>
#include <utility>

#include <rex/system/achievement_manager.h>
#include <rex/ui/imgui_dialog.h>

namespace rex::ui {

class AchievementNotificationDialog : public ImGuiDialog {
 public:
  ~AchievementNotificationDialog() override = default;

  // Thread-safe implementations may receive events from guest threads.
  virtual void Push(const rex::system::AchievementEvent& event) = 0;

  // Dunwall (2026-12-04): called on the UI thread (from OnDraw) once everything pushed has been shown and the dialog
  // has drawn nothing for a while, so the owner can delete it: a registered ImGui dialog keeps the overlay drawing every
  // frame. Called again only after another Push.
  void SetIdleCallback(std::function<void()> callback) { idle_callback_ = std::move(callback); }
  // Still idle (nothing pushed since the idle callback): the owner checks again before deleting.
  virtual bool IsIdle() { return false; }

 protected:
  explicit AchievementNotificationDialog(ImGuiDrawer* drawer) : ImGuiDialog(drawer) {}

  void NotifyIdle() {
    if (idle_callback_) idle_callback_();
  }

 private:
  std::function<void()> idle_callback_;
};

}  // namespace rex::ui
