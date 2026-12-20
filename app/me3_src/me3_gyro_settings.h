#pragma once
#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace me3::gyro {
// Values are the zero-based TextSlider selection indices sent by Options.
inline constexpr uint32_t kFirstId=90;
inline constexpr std::array<int,4> kSizes={3,20,2,2};
inline constexpr std::array<int,4> kDefaults={1,5,1,1};
inline constexpr std::array<std::string_view,4> kKeys={
    "input_gyro", "input_gyro_sensitivity", "input_gyro_invert_x", "input_gyro_invert_y"};
using Choices=std::array<int,4>;
inline constexpr Choices kUnset={-1,-1,-1,-1};
inline int Slot(uint32_t id) { return id-kFirstId<kSizes.size() ? int(id-kFirstId) : -1; }
inline bool Valid(int slot,int choice) {
  return slot>=0 && size_t(slot)<kSizes.size() && choice>=0 && choice<kSizes[slot];
}
inline int SensChoice(double value) {
  if (!std::isfinite(value)) return kDefaults[1];
  return int(std::lround(2*std::clamp(value,0.5,10.0)))-1;
}
inline std::string CvarValue(int slot,int choice) {
  if (!Valid(slot,choice)) return {};
  if (slot==1) return std::to_string((choice+1)/2)+((choice+1)%2?".5":".0");
  if (slot>=2) return choice?"true":"false";
  return std::to_string(choice);
}
inline Choices Reset(Choices current,uint8_t mask) {
  for (size_t i=0;i<current.size();++i) if (mask&(1u<<i)) current[i]=kDefaults[i];
  return current;
}
// Persist only settings explicitly selected. Untouched TOML values are not quantized or frozen.
inline std::string Encode(const Choices& values) {
  std::string out;
  for (size_t i=0;i<values.size();++i) {
    if (!Valid(int(i),values[i])) continue;
    out+=kKeys[i]; out+='='; out+=std::to_string(values[i]); out+='\n';
  }
  return out;
}
inline bool Decode(std::string_view input,Choices& output) {
  if (input.size()>256) return false;
  Choices values=kUnset;
  while (!input.empty()) {
    size_t end=input.find('\n'); std::string_view line=input.substr(0,end);
    input=end==std::string_view::npos?std::string_view{}:input.substr(end+1);
    if (!line.empty() && line.back()=='\r') line.remove_suffix(1);
    size_t eq=line.find('=');
    if (eq==std::string_view::npos) return false;
    auto found=std::find(kKeys.begin(),kKeys.end(),line.substr(0,eq));
    if (found==kKeys.end()) return false;
    int slot=int(found-kKeys.begin()), idx=-1;
    std::string_view value=line.substr(eq+1);
    auto [ptr,ec]=std::from_chars(value.data(),value.data()+value.size(),idx);
    if (ec!=std::errc{} || ptr!=value.data()+value.size() || !Valid(slot,idx) || values[slot]>=0) return false;
    values[slot]=idx;
  }
  output=values;
  return true;
}
// libnx can reject rename-over-existing. Keep a recoverable old snapshot
// while moving the completed temp file into place on those filesystems.
inline bool CommitSnapshot(const std::filesystem::path& path,const std::filesystem::path& tmp,
                           bool try_replace=true) {
  std::error_code ec;
  auto backup=path; backup+=".bak";
  if (try_replace) {
    std::filesystem::rename(tmp,path,ec);
    if (!ec) { std::filesystem::remove(backup,ec); return true; }
  }
  ec.clear();
  if (!std::filesystem::is_regular_file(std::filesystem::symlink_status(path,ec)) || ec) return false;
  ec.clear();
  const bool has_backup=std::filesystem::exists(backup,ec);
  if (ec || has_backup) return false;
  std::filesystem::rename(path,backup,ec);
  if (ec) return false;
  std::filesystem::rename(tmp,path,ec);
  if (ec) {
    std::filesystem::rename(backup,path,ec);  // If rollback fails, Load may still use the backup.
    return false;
  }
  std::filesystem::remove(backup,ec);
  return true;
}
}
