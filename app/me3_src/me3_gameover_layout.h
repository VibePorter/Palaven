#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace me3::gameover {
inline constexpr uint32_t kMovieSize = 0x5325;
inline constexpr size_t kOptions = 0x996;
inline constexpr std::array<uint8_t, 80> kOptionsStock = {
    0x96, 0x04, 0x00, 0x04, 0x02, 0x08, 0x06, 0x4E, 0x96, 0x02,
    0x00, 0x08, 0x34, 0x4E, 0x12, 0x9D, 0x02, 0x00, 0x1C, 0x00,
    0x96, 0x02, 0x00, 0x08, 0x1E, 0x1C, 0x87, 0x01, 0x00, 0x04,
    0x17, 0x96, 0x04, 0x00, 0x08, 0x1E, 0x08, 0x29, 0x1C, 0x1D,
    0x96, 0x04, 0x00, 0x08, 0x29, 0x04, 0x04, 0x1D, 0x96, 0x04,
    0x00, 0x08, 0x32, 0x08, 0x1E, 0x1C, 0x96, 0x02, 0x00, 0x08,
    0x29, 0x1C, 0x96, 0x02, 0x00, 0x08, 0x2D, 0x1C, 0x96, 0x07,
    0x00, 0x07, 0x03, 0x00, 0x00, 0x00, 0x08, 0x33, 0x40, 0x1D,
};

// Form the three-choice array before the existing AdvanceButtonSwapped branch.
// AVM1 Array pops arguments in reverse push order. Capture the original objects as
// [Load, Resume, Main Menu], which is also the stock swapped-advance three-choice
// result. Leave the branch's two variable aliases intact for two-choice rebuilds.
inline bool TryPatch(uint8_t* movie, uint32_t size) {
  constexpr uint8_t header[] = {'G','F','X',8,0x25,0x53,0,0};
  if (!movie || size != kMovieSize || std::memcmp(movie, header, sizeof header) ||
      std::memcmp(movie + kOptions, kOptionsStock.data(), kOptionsStock.size()))
    return false;
  uint64_t hash = 0xCBF29CE484222325ull;
  for (uint32_t i = 0; i < size; ++i)
    hash = (hash ^ movie[i]) * 0x100000001B3ull;
  if (hash != 0x9DDCFB787F8BDFD3ull)
    return false;

  constexpr size_t branch = 48;
  uint8_t* body = movie + kOptions;
  std::memcpy(body, kOptionsStock.data() + branch, kOptionsStock.size() - branch);
  body[6] = 0x29;   // g_OptionMainMenu, pushed for lower slot
  body[12] = 0x1E;  // g_OptionResume, pushed for right slot
  std::memcpy(body + kOptionsStock.size() - branch, kOptionsStock.data(), branch);
  return true;
}
}  // namespace me3::gameover
