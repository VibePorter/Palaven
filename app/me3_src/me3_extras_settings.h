#pragma once
#include <cstddef>
#include <cstdint>
#include <optional>

namespace me3::extras_settings {
inline constexpr uint32_t kModePause=0,kModeMainMenu=1;
inline constexpr uint32_t kOnlineLabel=345447,kOnlineStory=345448;
inline constexpr size_t kMaxPages=20;

template <class RefAt>
std::optional<size_t> HiddenOnlineIndex(uint32_t mode,size_t count,RefAt ref_at,bool allow_pause=false) {
  if ((mode!=kModeMainMenu && !(allow_pause && mode==kModePause)) || count<2 || count>kMaxPages) return std::nullopt;
  std::optional<size_t> online;
  for (size_t i=0;i<count;++i) {
    const auto [label,story]=ref_at(i);
    if (label!=kOnlineLabel) continue;
    if (story!=kOnlineStory || online) return std::nullopt;
    online=i;
  }
  return online;
}
}
