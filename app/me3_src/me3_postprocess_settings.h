#pragma once
#include <array>
#include <cstddef>
#include <string>
#include <string_view>
#include <cstdint>

namespace me3::postprocess {
// TU6 FSystemSettingsData: bools are 32-bit big-endian UE3 UBOOLs.
inline constexpr size_t kMotionBlur=0x34;
inline constexpr size_t kMotionBlurPause=0x38;
inline constexpr size_t kDepthOfField=0x3C;
inline constexpr size_t kRequired=kDepthOfField+4;
struct Settings { bool motion_blur=true; bool depth_of_field=true; };
inline constexpr uint32_t kFirstOptionId=94;
inline constexpr size_t kFrameCapSlot=2, kResolutionSlot=3, kHandheldResolutionSlot=4, kDockedResolutionSlot=5;
using Choices=std::array<uint8_t,6>;  // Stable per-slot codes; 0 always means TOML.
inline constexpr uint8_t GraphicsSlots(bool windows,bool switch_console) {
  return switch_console?0x37:windows?0x0F:0x07;
}
inline constexpr bool ValidChoice(int slot,int value) {
  return slot>=0 && slot<int(Choices{}.size()) && value>=0 && value<=(slot==kDockedResolutionSlot?5:slot>=kFrameCapSlot?4:2);
}
inline constexpr int OptionSlot(uint32_t id) { return id-kFirstOptionId<Choices{}.size()?int(id-kFirstOptionId):-1; }
inline constexpr int FrameCapOverride(Choices choices) {
  constexpr std::array<int,5> rates={0,30,45,60,40};
  return ValidChoice(kFrameCapSlot,choices[kFrameCapSlot])?rates[choices[kFrameCapSlot]]:0;
}
// Keep persisted V4 codes stable while presenting the rates in ascending order.
inline constexpr int FrameCapDisplayIndex(int value) {
  constexpr std::array<int,5> index={0,1,3,4,2};
  return ValidChoice(kFrameCapSlot,value)?index[value]:0;
}
inline constexpr int FrameCapPersistedValue(int index) {
  constexpr std::array<int,5> value={0,1,4,2,3};
  return ValidChoice(kFrameCapSlot,index)?value[index]:-1;
}
inline constexpr int RenderHeightOverride(Choices choices) {
  constexpr std::array<int,5> heights={0,480,720,1080,1440};
  return ValidChoice(kResolutionSlot,choices[kResolutionSlot])?heights[choices[kResolutionSlot]]:0;
}
inline constexpr int SwitchRenderHeightOverride(Choices choices,bool docked) {
  constexpr std::array<int,6> heights={0,360,480,540,720,1080};
  const int slot=docked?kDockedResolutionSlot:kHandheldResolutionSlot;
  return ValidChoice(slot,choices[slot])?heights[choices[slot]]:0;
}
inline constexpr Settings Effective(Settings toml,Choices choices) {
  if (choices[0]==1 || choices[0]==2) toml.motion_blur=choices[0]==2;
  if (choices[1]==1 || choices[1]==2) toml.depth_of_field=choices[1]==2;
  return toml;
}
inline constexpr Choices ResetChoices(Choices values,uint8_t mask) {
  for (size_t i=0;i<values.size();++i) if (mask&(1u<<i)) values[i]=0;
  return values;
}
inline std::string EncodeChoices(Choices values) {
  size_t used=values.size();
  while (used>kFrameCapSlot+1 && !values[used-1]) --used;
  std::string out;
  for (size_t i=0;i<used;++i) out.push_back(char('0'+values[i]));
  out.push_back('\n');
  return out;
}
inline bool DecodeChoices(std::string_view input,Choices& values) {
  if (input.size()<3 || input.size()>Choices{}.size()+1 || input.back()!='\n') return false;
  Choices next{};
  for (size_t i=0;i<input.size()-1;++i) {
    const int value=input[i]-'0';
    if (!ValidChoice(int(i),value)) return false;
    next[i]=uint8_t(value);
  }
  values=next;
  return true;
}
struct Changed { bool motion_blur=false; };
// The combined UE3 effect still uses its stock SystemSettings gate. The
// named MinMaxBlurClamp vector's x/y alone limit lens blur. Neither Bloom
// nor grading uses those weights; z/w retain stock inverse texture sizes.
template <class Float>
inline void ApplyDepthOnlyClamp(bool retain, Float& max_near, Float& max_far) {
  if (!retain) { max_near=Float{0}; max_far=Float{0}; }
}
inline Changed Apply(uint8_t* data,size_t bytes,Settings settings) {
  Changed changed;
  if (!data || bytes<kRequired) return changed;
  const auto disable=[&](size_t offset) {
    // Fail closed on unexpected fields. Known UE3 UBOOL values are 0 and 1.
    if (data[offset] || data[offset+1] || data[offset+2] || data[offset+3]!=1) return false;
    data[offset+3]=0;
    return true;
  };
  if (!settings.motion_blur) changed.motion_blur=disable(kMotionBlur);
  return changed;
}
}
