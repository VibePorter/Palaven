#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

// ME3 (2026-12-22): GUI_SF_ConversationWheel.ConversationWheel flattens the whole Paragon interrupt clip to one colour
// (multiply 0, add 51/204/255), so the ZL prompt loses its bright letters and glow; Renegade keeps its art's colours.
// The new transform maps the red art to blue: R - 204, G + 102, B = 255. The clip's ring and emblem (255,102,102) still
// give exactly 51/204/255; cream letters turn bright cyan and the red glow blue. Multipliers stay within 0..1.
namespace me3::interrupt {
inline constexpr uint32_t kMovieSize = 0xBBBD;
inline constexpr uint64_t kMovieHash = 0x32A2DEDEE09F3ACFull;
inline constexpr size_t kFrames = 10;
inline constexpr size_t kClips[] = {0x87F2, 0x8DDC};  // InterruptLT, InterruptRT_PC: frame 1's CXFORMWITHALPHA
inline constexpr size_t kBytes = 11;                  // 2 flags, 4-bit width (10), 4 multiply, 4 add; 2 bits of padding
using Transform = std::array<uint8_t, kBytes>;

constexpr size_t FrameOffset(size_t clip, size_t frame) {  // frame 0..9; frame 1's tag also holds id and name
  return clip + (frame ? 27 + 18 * (frame - 1) : 0);
}
constexpr Transform Encode(const std::array<int, 8>& v) {
  Transform out{};
  size_t bit = 0;
  auto put = [&](uint32_t value, int bits) {
    while (bits--) {
      out[bit / 8] |= uint8_t(((value >> bits) & 1) << (7 - bit % 8));
      ++bit;
    }
  };
  put(3, 2);
  put(10, 4);
  for (int x : v) put(uint32_t(x) & 0x3FF, 10);
  return out;
}
constexpr int Lerp(int from, int to, size_t frame) {  // from the stock white flash (frame 0) to the settled colour
  const int d = (to - from) * int(frame);
  return from + (d >= 0 ? d + 4 : d - 4) / 9;
}
constexpr Transform Colour(size_t f) {
  return Encode({Lerp(0, 256, f), Lerp(0, 256, f), 0, 256, Lerp(255, -204, f), Lerp(255, 102, f), 255, 0});
}

// Only the exact TU6 movie is changed (whole-movie hash); a patched copy no longer matches, so a repeat is a no-op.
inline bool TryPatch(uint8_t* movie, uint32_t size) {
  constexpr uint8_t header[] = {'G', 'F', 'X', 8, 0xBD, 0xBB, 0, 0};
  if (!movie || size != kMovieSize || std::memcmp(movie, header, sizeof header)) return false;
  uint64_t hash = 0xCBF29CE484222325ull;
  for (uint32_t i = 0; i < size; ++i) hash = (hash ^ movie[i]) * 0x100000001B3ull;
  if (hash != kMovieHash) return false;
  for (size_t clip : kClips)
    for (size_t f = 0; f < kFrames; ++f) {
      const Transform t = Colour(f);
      std::memcpy(movie + FrameOffset(clip, f), t.data(), t.size());
    }
  return true;
}
}  // namespace me3::interrupt
