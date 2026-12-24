// ME3 (2026-12-24): when the static-list helper (me3_static_helper.cpp) may rest, me3_static_helper_rest_ms. No game or platform code: tested by
// work/static_rest_1224/rest_test.cpp.
//
// The helper ranks above the game's threads and uses the cores the game thread needs (2.6-3.1 ms a frame in fights). It only pays while UE3's
// render thread is the limit. With time to spare there, that thread makes the lists itself, on its own core.
#pragma once

#include <algorithm>
#include <cstdint>

namespace me3_static {

class RestGate {
 public:
  // Once a frame. idle_ms: what UE3's render thread did not use of the last frame; helper_ms: the helper's work for that frame, 0 if it rested;
  // spare_ms: the setting. True: rest this frame.
  bool Frame(double idle_ms, double helper_ms, double spare_ms) {
    idle_ms = std::clamp(idle_ms, 0.0, 34.0);  // a loading pause is not idle time to plan with
    idle_ += (idle_ms - idle_) * (idle_ms < idle_ ? 1.0 / 3 : 1.0 / 8);  // the helper is back within a few frames
    if (!resting_ && helper_ms > 0.0) helper_ += (helper_ms - helper_) * (helper_ > 0.0 ? 1.0 / 8 : 1.0);
    if (hold_) --hold_;
    if (resting_) {
      if (idle_ < spare_ms * 0.5) {
        resting_ = false;
        ++changes_;
        hold_ = kHold;
        enough_ = 0;
      }
    } else {
      // The lists cost the render thread about what they cost the helper; half as much again to be safe.
      enough_ = idle_ > spare_ms + 1.5 * helper_ ? enough_ + 1 : 0;
      if (enough_ >= kEnough && !hold_) {
        resting_ = true;
        ++changes_;
      }
    }
    return resting_;
  }
  double idle() const { return idle_; }
  uint64_t changes() const { return changes_; }

 private:
  static constexpr uint32_t kEnough = 30;  // frames in a row with time to spare before it rests
  static constexpr uint32_t kHold = 150;   // frames it stays awake after it was called back
  bool resting_ = false;
  double idle_ = 0.0, helper_ = 0.0;
  uint32_t enough_ = 0, hold_ = 0;
  uint64_t changes_ = 0;
};

}  // namespace me3_static
