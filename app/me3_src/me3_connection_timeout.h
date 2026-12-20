#pragma once
#include <cstdint>

namespace me3::connection_timeout {
// TU6 82FEAF88 uses its delta argument only for the state-6 readiness timer.
// Convert a selected shorter deadline to the original 10000-ms expiry branch.
constexpr std::uint32_t Delta(std::uint32_t state, bool pending,
                              std::uint32_t elapsed, std::uint32_t delta,
                              std::int32_t limit) noexcept {
  if (state != 6 || !pending || limit < 0 || limit >= 10000 || elapsed >= 10000)
    return delta;
  const auto next = std::uint64_t(elapsed) + delta;
  if (next >= static_cast<std::uint32_t>(limit) && next < 10000)
    return 10000 - elapsed;
  return delta;
}
}
