// ME3 (2026-12-24): CardRangeClean (render/card_blocks.h, me3_card_blocks) against the page by page loop of PagesClean
// (render/draw.cpp), on random writes and ranges: the answers, the cards and the page serials after every check.
// A third state takes turns between the two, as the in-run A/B does. 'control': block serials not kept, must differ.
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <random>
#include <vector>

#include "renut_engine/gpu/render/card_blocks.h"
using namespace renut::gpu;

constexpr uint32_t kFirst = 0x7F000, kBytes = 0x100000 - kFirst;
struct State {
  std::vector<uint8_t> cards = std::vector<uint8_t>(0x100000 + 64, 1);
  std::vector<uint32_t> pages = std::vector<uint32_t>(kCardPages), blocks = std::vector<uint32_t>(kCardPages / 16);
};
// The loop before (draw.cpp, without its diagnostics); blocks kept as draw.cpp now does.
static bool Loop(State &s, uint32_t first, uint32_t last, uint32_t serial, uint32_t proven, bool keep_blocks) {
  bool clean = true;
  for (uint32_t page = first; page <= last; ++page) {
    uint8_t *a = &s.cards[0xA0000u + page], *c = &s.cards[0xC0000u + page];
    uint8_t *e = page ? &s.cards[0xE0000u + page - 1] : a, *f = page < 0x1000u ? &s.cards[0x7F000u + page] : a;
    if (!*a || !*c || !*e || !*f) {
      *a = *c = *e = *f = 1;
      s.pages[page] = serial;
      if (keep_blocks)
        s.blocks[page / 16] = serial;
    }
    if (s.pages[page] >= proven)
      clean = false;
  }
  return clean;
}

int main(int argc, char **argv) {
  const bool control = argc > 1 && !std::strcmp(argv[1], "control");
  State ref, now, mix;
  std::mt19937 rng(20261224);
  uint64_t checks = 0, dirty = 0, differences = 0;
  uint32_t serial = 1;
  auto below = [&](uint32_t n) { return uint32_t(rng() % n); };
  auto same = [&](const State &x) {
    return !std::memcmp(&x.cards[kFirst], &ref.cards[kFirst], kBytes) && x.pages == ref.pages;
  };
  for (int round = 0; round < 3000; ++round) {
    // Everything happens in a few windows (both ends of memory, the 0x7F view's end), so that writes and checks meet.
    static constexpr uint32_t windows[] = {0, 0xFC0, 0x5000, 0x1FF00};
    const uint32_t window = windows[below(4)], span = 0x100;
    for (int step = 0; step < 200; ++step) {
      if (below(4) == 0)
        serial += 1 + below(3);
      for (uint32_t w = below(3); w--;) {
        const uint32_t page = window + below(span);
        static constexpr uint32_t views[] = {0xA0000, 0xC0000, 0xE0000, 0x7F000};
        const uint32_t view = below(4);
        if (view == 3 && page >= 0x1000)
          continue;
        for (State *s : {&ref, &now, &mix})
          s->cards[views[view] + page] = 0;
      }
      const uint32_t first = window + below(span), size = below(8) ? below(24) : below(span);
      const uint32_t last = std::min(std::min(first + size, window + span - 1), kCardPages - 1);
      const uint32_t back = below(12), proven = serial > back ? serial - back : 1;
      const bool want = Loop(ref, first, last, serial, proven, false);
      const bool got = CardRangeClean(now.cards.data(), now.pages.data(), now.blocks.data(), first, last, serial, proven);
      const bool mixed = below(2) ? Loop(mix, first, last, serial, proven, !control)
                                  : CardRangeClean(mix.cards.data(), mix.pages.data(), mix.blocks.data(), first, last,
                                                   serial, proven);
      ++checks, dirty += !want;
      differences += (got != want) + (mixed != want);
    }
    differences += !same(now) + !same(mix);
  }
  std::printf("%llu checks, %llu with a written page, %llu differences%s\n", (unsigned long long)checks,
              (unsigned long long)dirty, (unsigned long long)differences, control ? " (control)" : "");
  if (!control)
    for (uint32_t pages : {2u, 5u, 8u, 9u, 17u, 65u, 257u}) {
      double ns[2];
      for (int which = 0; which < 2; ++which) {
        uint64_t sum = 0;
        const auto t0 = std::chrono::steady_clock::now();
        for (uint32_t i = 0; i < 400000; ++i) {
          const uint32_t first = 0x2000 + (i * 331) % 0x8000, last = first + pages - 1;
          sum += which ? CardRangeClean(now.cards.data(), now.pages.data(), now.blocks.data(), first, last, serial, ~0u)
                       : Loop(ref, first, last, serial, ~0u, false);
        }
        ns[which] = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count() / 400000;
        if (!sum)
          std::printf("?");
      }
      std::printf("%3u pages: loop %.1f ns, blocks %.1f ns\n", pages, ns[0], ns[1]);
    }
  return control ? differences == 0 : differences != 0;
}
