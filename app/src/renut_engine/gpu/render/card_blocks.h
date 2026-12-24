// ME3 (2026-12-24, me3_card_blocks, A/B 276): the store cards' page check (PagesClean, draw.cpp) 16 pages at a time.
// No dependencies, so that sdk/tests/card_blocks_test.cpp can hold it against the loop it replaces.
//
// A page's cards are the bytes at 0xA0000 + page, 0xC0000 + page, 0xE0000 + page - 1 and, below page 0x1000, 0x7F000 +
// page: 0 when the guest wrote there since the last check, else 1. page_serial[page] is the interval a check last found
// the page written in. block_serial[page / 16] is the newest of its 16 pages, so that a range nobody wrote reads one
// word for 16 pages (a texture of 1 MB: 256 pages; the page serials alone were 1 KB of it).
#pragma once
#include <cstdint>
#include <cstring>

namespace renut::gpu {

constexpr uint32_t kCardPages = 0x20000, kCardBlockPages = 16;

// One page, as the loop before: a written page gets its cards set back and the interval noted.
inline bool CardPageClean(uint8_t *cards, uint32_t *page_serial, uint32_t *block_serial, uint32_t page, uint32_t serial,
                          uint32_t proven) {
  uint8_t *a = cards + 0xA0000u + page, *c = cards + 0xC0000u + page;
  uint8_t *e = page ? cards + 0xE0000u + page - 1 : a, *f = page < 0x1000u ? cards + 0x7F000u + page : a;
  if (!__atomic_load_n(a, __ATOMIC_RELAXED) || !__atomic_load_n(c, __ATOMIC_RELAXED) ||
      !__atomic_load_n(e, __ATOMIC_RELAXED) || !__atomic_load_n(f, __ATOMIC_RELAXED)) {
    __atomic_store_n(a, uint8_t(1), __ATOMIC_RELAXED);
    __atomic_store_n(c, uint8_t(1), __ATOMIC_RELAXED);
    __atomic_store_n(e, uint8_t(1), __ATOMIC_RELAXED);
    __atomic_store_n(f, uint8_t(1), __ATOMIC_RELAXED);
    page_serial[page] = serial;
    block_serial[page / kCardBlockPages] = serial;  // the intervals only grow: the newest of the block
  }
  return page_serial[page] < proven;
}

// Pages first..last (both included): whether none was found written in or after interval 'proven'. Every page's cards
// are read, and those found written set back, whatever the answer.
inline bool CardRangeClean(uint8_t *cards, uint32_t *page_serial, uint32_t *block_serial, uint32_t first, uint32_t last,
                           uint32_t serial, uint32_t proven) {
  using u128 = unsigned __int128;
  constexpr uint64_t kOnes64 = 0x0101010101010101ull;
  constexpr u128 kOnes = (u128(kOnes64) << 64) | kOnes64;
  const auto load = [](const uint8_t *p) {
    u128 v;
    std::memcpy(&v, p, sizeof(v));
    return v;
  };
  // Up to 8 pages (most vertex and index buffers): one unaligned word a view. Not page 0, not across the end of the
  // 0x7F000000 view or of the table.
  const uint32_t more = last - first;
  if (more < 8 && first && first + 8 <= kCardPages && (last < 0x1000u || first >= 0x1000u)) {
    const auto load64 = [](const uint8_t *p) {
      uint64_t v;
      std::memcpy(&v, p, sizeof(v));
      return v;
    };
    uint64_t all = load64(cards + 0xA0000u + first) & load64(cards + 0xC0000u + first) &
                   load64(cards + 0xE0000u + first - 1);
    if (first < 0x1000u)
      all &= load64(cards + 0x7F000u + first);
    if (((all ^ kOnes64) << (8 * (7 - more))) == 0 && block_serial[first / kCardBlockPages] < proven &&
        block_serial[last / kCardBlockPages] < proven)
      return true;
    bool clean = true;
    for (uint32_t page = first; page <= last; ++page)
      clean &= CardPageClean(cards, page_serial, block_serial, page, serial, proven);
    return clean;
  }
  bool clean = true;
  for (uint32_t block = first / kCardBlockPages; block <= last / kCardBlockPages; ++block) {
    const uint32_t base = block * kCardBlockPages;
    const uint32_t from = first > base ? first : base;
    const uint32_t to = last < base + kCardBlockPages - 1 ? last : base + kCardBlockPages - 1;
    if (block) {  // page 0 has no card in the 0xE0000000 view: its block goes page by page
      u128 all = load(cards + 0xA0000u + base) & load(cards + 0xC0000u + base) & load(cards + 0xE0000u + base - 1);
      if (base < 0x1000u)
        all &= load(cards + 0x7F000u + base);
      const u128 range = (~u128(0) << (8 * (from - base))) & (~u128(0) >> (8 * (base + kCardBlockPages - 1 - to)));
      if (((all ^ kOnes) & range) == 0) {  // no page written since the last check
        if (clean && block_serial[block] >= proven)
          for (uint32_t page = from; page <= to; ++page)
            clean &= page_serial[page] < proven;
        continue;
      }
    }
    for (uint32_t page = from; page <= to; ++page)
      clean &= CardPageClean(cards, page_serial, block_serial, page, serial, proven);
  }
  return clean;
}

}  // namespace renut::gpu
