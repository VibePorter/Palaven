#pragma once
#include <cstdint>
#include <cstring>

namespace me3::prompt {
inline constexpr uint32_t kControllerLabelId = 163473;

// Only the English Options page label, never a partial match or a translated label.
inline bool ReplaceControllerLabel(uint32_t id, uint8_t* text, uint32_t& units, uint32_t capacity) {
  constexpr char original[] = "Xbox 360 Controller";
  constexpr char replacement[] = "Controller";
  if (id != kControllerLabelId || !text || units != sizeof(original) || capacity < units) return false;
  for (uint32_t i=0; i<sizeof(original); ++i)
    if (text[2*i] || text[2*i+1] != uint8_t(original[i])) return false;
  for (uint32_t i=0; i<sizeof(replacement); ++i) {
    text[2*i]=0;
    text[2*i+1]=uint8_t(replacement[i]);
  }
  units=sizeof(replacement);  // Includes the new UTF-16 NUL.
  return true;
}

inline bool IsStartString(uint32_t id) {
  return id == 168205 || id == 174829 || id == 387040;
}
// UTF-16BE FString storage. All eight shipped languages use ASCII START/Start
// in these entries; retain the surrounding translated wording and allocation.
inline bool ReplaceStart(uint8_t* text, uint32_t& units) {
  if (!text || units < 6 || units > 512 || text[2*(units-1)] || text[2*(units-1)+1]) return false;
  constexpr char word[] = "start";
  for (uint32_t at=0; at+5<units; ++at) {
    bool match=true;
    for (uint32_t j=0; j<5; ++j) {
      const uint8_t c=text[2*(at+j)+1];
      if (text[2*(at+j)] || (c | 0x20) != uint8_t(word[j])) { match=false; break; }
    }
    if (!match) continue;
    text[2*at]=0; text[2*at+1]='+';
    std::memmove(text+2*(at+1), text+2*(at+5), 2*(units-at-5)); // Includes NUL.
    units-=4;
    return true;
  }
  return false;
}
}
