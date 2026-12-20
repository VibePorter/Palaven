/**
 * @file    renut_engine/gpu/render/untile_row.h
 * @brief   ME3 (2026-12-13, port 530; the ultimate base's untile_row.h, from mw3-nx v1.0.1's Round 8): TiledOffset2D
 *          (texture_layout.cpp) with the parts that depend on the row only worked out once per row.
 *
 * ReadCopy2D (textures.cpp) already untiles and swaps in one pass; it computed the whole TiledOffset2D for every run
 * (16 bytes for 4-, 8- and 16-byte blocks). TiledRow2D::Offset(x) returns the same offset as TiledOffset2D(x, y, pitch,
 * log2) for the row's y: the same bytes in the same places.
 */
#pragma once

#include <cstdint>

namespace renut::gpu {

struct TiledRow2D {
  uint32_t shift = 0, log2 = 0, tiles_per_row = 0;
  uint32_t y_tile = 0, y_micro = 0, y_a_extra = 0, y_b_lo = 0, y_b_hi = 0;

  TiledRow2D(uint32_t pitch_blocks, uint32_t y, uint32_t log2_block_bytes)
      : shift(log2_block_bytes + 6), log2(log2_block_bytes),
        tiles_per_row(((pitch_blocks + 31u) & ~31u) >> 5) {
    y_tile = (y >> 5) * tiles_per_row;
    y_micro = ((y << 2) & 0x18u) << log2;
    y_a_extra = (((y >> 3) & 1u) << shift) + ((y & 1u) << 4);
    y_b_lo = ((y >> 4) & 1u) << 11;
    y_b_hi = (y >> 2) & 2u;
  }

  uint32_t Offset(uint32_t x) const {
    const uint32_t tile = (((x >> 5) + y_tile) << shift) & 0x1FFFFFFFu;
    const uint32_t micro = y_micro + ((x & 7u) << log2);
    const uint32_t a = 2u * (tile + (micro & ~0xFu)) + (micro & 0xFu) + y_a_extra;
    const uint32_t b_hi = (2u * ((x >> 3) + y_b_hi)) & 6u;
    return y_b_lo + (((a >> 6) & 7u) << 8) + (b_hi << 5) + ((a & ~0x1FFu) << 3) + (a & 0x3Fu);
  }
};

}  // namespace renut::gpu
