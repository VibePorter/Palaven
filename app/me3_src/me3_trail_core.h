#pragma once
// Adapted from ultimate-base sdk/include/rex/trail.h (#779, #790-793).
// Only single-line visits. Ring slots are atomic even when the producer laps us.
#include "me3_trail_writer.h"

namespace me3_trail {
constexpr uint32_t kBits = 17, kKeep = kSize - 8192, kLine = 0x3FFFFFF;
constexpr uint32_t kFoundBits = 13, kRecentBits = 13;
class Follower {
 public:
  uint32_t ahead = 1500;
  static constexpr uint32_t near = 32;
  struct Counts {
    uint64_t entries = 0, same = 0, found = 0, lost = 0, asked = 0;
  } counts;

  // first: the number of the first entry (the tests start just before the count wraps).
  void Start(const Ring& ring, uint32_t first = 0) { ring_ = &ring, n_ = first; }

  // The writer is at `end` (its place in the ring). Up to `most` new entries, then what they tell to ask for, up to `asks` lines:
  // ask(line). How many entries it took; `left`: whether there is more to take or to ask for.
  template <class Ask>
  uint32_t Step(uint32_t end, uint32_t most, uint32_t asks, Ask&& ask, bool* left = nullptr) {
    const Ring& ring = *ring_;
    uint32_t n = n_;
    const uint32_t there = (end - n) & kMask, took = there < most ? there : most;
    if (on_ && n - r_ >= kKeep) on_ = false;
    for (uint32_t k = 0; k < took;) {
      // The usual case, kept short: one entry after the other as the last time.
      if (on_) {
        uint32_t r = r_;
        const uint32_t from = k;
        while (k < took) {
          const uint32_t e = ring[n & kMask];
          if (r == n || ring[r & kMask] != e) break;
          if (!(n & 7)) Found(e, n);
          ++r, ++n, ++k;
        }
        counts.same += k - from;
        r_ = r;
        if (k == took) break;
      }
      Place(ring[n & kMask], n);
      ++n, ++k;
    }
    n_ = n;
    counts.entries += took;
    bool more = took < there;
    if (on_) {
      uint32_t to = r_ + ahead, at = asked_;
      if (int32_t(to - n) > 0) to = n;
      if (int32_t(at - (r_ + near)) < 0 || int32_t(at - r_) > int32_t(4 * ahead)) at = r_ + near;
      const uint32_t age = n >> kAgeBits & 63;
      for (; int32_t(to - at) > 0; ++at) {
        if (!asks) {
          more = true;
          break;
        }
        __builtin_prefetch(&recent_[Hash(ring[(at + kEarly) & kMask], kRecentBits)], 1, 3);
        const uint32_t line = ring[at & kMask];
        if (line > kLine) continue;
        if (Recent(line, age)) continue;
        ++counts.asked;
        --asks;
        ask(line);
      }
      asked_ = at;
    }
    if (left) *left = more;
    return took;
  }

 private:
  // A line is asked for again after 7,000 to 8,000 entries: until then the L2 has it as a rule (the model: 36 % fewer requests than with
  // 500 to 1,000, and the same gain).
  static constexpr uint32_t kAgeBits = 10, kRecentAges = 8, kEarly = 12;
  const Ring* ring_ = nullptr;
  uint32_t n_ = kSize, r_ = 0, asked_ = 0;  // entries read; the place in the last round; how far it has asked (counted on for ever)
  bool on_ = false;
  // Both tables hold a few bits of the hash in place of the word itself (port 791): recent_ is 16 KB then, half the L1 it has to share, and an
  // entry nobody wrote before is known by found_ alone, without a look into the ring, half a megabyte that is seldom in a cache.
  uint32_t found_[1u << kFoundBits]{};      // by the entry: one of its places in the ring (kBits) and 15 more bits of its hash
  uint16_t recent_[1u << kRecentBits]{};    // lines asked for: ten more bits of the hash, and when (n_ / 1,024, six bits). One line in a thousand
                                            // is taken for another that was asked for, and the game fetches it itself

  static uint32_t Hash(uint32_t e, uint32_t bits) { return (e * 0x9E3779B1u) >> (32 - bits); }
  static uint32_t Tag(uint32_t e) { return (e * 0x9E3779B1u) << kFoundBits & ~kMask; }
  void Found(uint32_t e, uint32_t n) { found_[Hash(e, kFoundBits)] = Tag(e) | (n & kMask); }
  // Was the line asked for a moment ago? If not, it is now.
  bool Recent(uint32_t line, uint32_t age) {
    const uint32_t h = line * 0x9E3779B1u, tag = h >> (32 - kRecentBits - 10) & 0x3FF;
    uint16_t& q = recent_[h >> (32 - kRecentBits)];
    if ((q & 0x3FFu) == tag && ((age - (q >> 10)) & 63) < kRecentAges) return true;
    q = uint16_t(tag | age << 10);
    return false;
  }

  // Entry n is not the next one of the last round.
  [[gnu::noinline]] void Place(uint32_t e, uint32_t n) {
    bool same = false;
    if (on_) {  // one a little further on: what stood between is gone
      for (uint32_t d = 1; d < 16 && r_ + d - n > kSize; ++d) {
        if ((*ring_)[(r_ + d) & kMask] == e) {
          r_ += d + 1;
          same = true;
          break;
        }
      }
    }
    if (same) {
      ++counts.same;
    } else if (const uint32_t f = found_[Hash(e, kFoundBits)], age = (n - f) & kMask; (f & ~kMask) == Tag(e) && age > 64 && age < kKeep && (*ring_)[f & kMask] == e) {
      r_ = n - age + 1;
      on_ = true;
      ++counts.found;
    } else {
      ++counts.lost;  // a new object: the place stays
    }
    if (!same || !(n & 7)) Found(e, n);
  }
};

// #793. Alternate the order of paired phases to reduce time drift.
struct Judge {
  static constexpr uint32_t kMostPairs = 64;
  // The asks are on in the first half of even pairs and in the second half of odd ones: a drift over the look counts on both sides.
  static constexpr bool Asking(uint32_t phase) { return ((phase & 1) == 0) != ((phase >> 1 & 1) != 0); }
  static float Median(const float* ratios, uint32_t n) {
    float s[kMostPairs];
    n = n < kMostPairs ? n : kMostPairs;
    for (uint32_t i = 0; i < n; ++i) {  // (a few dozen: an insertion sort)
      uint32_t j = i;
      for (; j > 0 && s[j - 1] > ratios[i]; --j) s[j] = s[j - 1];
      s[j] = ratios[i];
    }
    return !n ? 1.0f : n & 1 ? s[n / 2] : 0.5f * (s[n / 2 - 1] + s[n / 2]);
  }
  // 1: keep asking, 0: stop, -1: fewer than `need` pairs, nothing to say.
  static int Keep(const float* ratios, uint32_t n, uint32_t need, double gain) {
    if (n < need || !n) return -1;
    return Median(ratios, n) <= 1.0 - gain ? 1 : 0;
  }
};


}  // namespace me3_trail
