#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace me3::version_footer {
inline constexpr std::string_view kDefault="0.0.1";

// Fixed-width, print-safe MAJOR.MINOR.PATCH with an optional input "v".
// Bound each component so even the longest label fits the original font.
inline std::optional<std::string_view> Parse(std::string_view input) {
  while (!input.empty() && (input.front()==' ' || input.front()=='\t')) input.remove_prefix(1);
  while (!input.empty() && (input.back()==' ' || input.back()=='\t')) input.remove_suffix(1);
  if (!input.empty() && (input.front()=='v' || input.front()=='V')) input.remove_prefix(1);
  if (input.size()<5 || input.size()>14) return std::nullopt;
  unsigned groups=1,digits=0;
  for (const char c:input) {
    if (c=='.') {
      if (!digits || ++groups>3) return std::nullopt;
      digits=0;
    } else if (c>='0' && c<='9') {
      if (++digits>4) return std::nullopt;
    } else return std::nullopt;
  }
  if (groups!=3 || !digits) return std::nullopt;
  return input;
}
// russian: the game language is Russian (user_language 12): "Версия игры v".
inline std::u16string Caption(std::string_view input,bool russian=false) {
  std::u16string label=russian?u"\u0412\u0435\u0440\u0441\u0438\u044f \u0438\u0433\u0440\u044b v":u"Game version v";
  for (const char c:Parse(input).value_or(kDefault)) label.push_back(static_cast<char16_t>(c));
  return label;
}
}
