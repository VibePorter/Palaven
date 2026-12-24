// ME3 (2026-12-24): LZX decoder for whole blocks in memory (me3_lzx_fast, used by me3_lzx.cpp). Nothing of the game or the
// runtime in here, so work/lzxfast_1224 can run it on the PC against libmspack.
//
// The stream is what XMemCompress writes, frame headers taken out: window 2^17, 32 KB frames, each aligned to 16 bits, no pad
// byte after an odd-length uncompressed block. What makes it faster than lzxd: the whole input and the whole output are plain
// buffers (no callbacks, no window that wraps, nothing cleared per block), 48 bits or more per refill, table entries that
// already say what to do, matches copied 16 bytes at a time.
//
// It is stricter than lzxd: anything odd (E8 translation, a distance before the block's start, codes that do not fill their
// tree, input that runs out) returns false, and the caller takes the slower way. It reads up to kInputSlack bytes past the
// input and writes up to kOutputSlack past the output, so both buffers must be that much larger; what is there does not matter.
#pragma once

#include <cstdint>
#include <cstring>

#if defined(__aarch64__)
#include <arm_acle.h>
#endif

namespace me3::lzx {

inline constexpr uint32_t kWindow = 1u << 17, kFrame = 32768;
inline constexpr uint32_t kSlots = 34, kMainSymbols = 256 + kSlots * 8, kLengthSymbols = 249;
inline constexpr uint32_t kMainBits = 11, kLengthBits = 9;
// Checks of the input's end come once per frame and per block header: a frame takes at most 6 bytes for each byte it makes.
inline constexpr size_t kInputSlack = 6 * size_t(kFrame) + 4096;
inline constexpr size_t kOutputSlack = 257 + 31;

struct Decoder {
  // Table entries, main tree: bits 0-5 code length (0 = longer than kMainBits), 8-15 the literal or the match length,
  // 16-21 position slot, then the flags. Length tree: bits 0-5 code length, 8-15 the symbol.
  uint32_t main[1u << kMainBits];
  uint16_t length[1u << kLengthBits];
  uint8_t aligned[1u << 7];  // symbol << 4 | code length
  uint8_t pre[1u << 6];      // symbol << 3 | code length; codes over 6 bits go the long way
  // Codes longer than the table: limit[n] = first 16-bit value past the codes of n bits, first[n] = where they start,
  // index[n] = the first of them in 'sorted'.
  struct Long {
    uint32_t limit[17];
    uint32_t first[17];
    uint16_t index[17];
  } main_long, length_long, pre_long;
  uint16_t main_sorted[kMainSymbols], length_sorted[kLengthSymbols], pre_sorted[20];
  uint8_t main_len[kMainSymbols + 64], length_len[kLengthSymbols + 64];  // + 64: a run of zeros may end late (as in lzxd)
  bool length_empty;
};

namespace detail {

inline constexpr uint32_t kLiteral = 1u << 31, kLengthFollows = 1u << 30;

struct Tables {
  uint32_t main[kMainSymbols];  // entry without the code length
  uint32_t base[kSlots];        // position base - 2
  uint8_t extra[kSlots];
};
constexpr Tables MakeTables() {
  Tables t{};
  uint32_t base = 0;
  for (uint32_t s = 0; s < kSlots; ++s) {
    t.extra[s] = uint8_t(s < 4 ? 0 : s / 2 - 1);
    t.base[s] = base - 2;
    base += 1u << t.extra[s];
  }
  for (uint32_t i = 0; i < 256; ++i) t.main[i] = kLiteral | (i << 8);
  for (uint32_t i = 256; i < kMainSymbols; ++i) {
    const uint32_t length = ((i - 256) & 7) + 2, slot = (i - 256) >> 3;
    t.main[i] = (length << 8) | (slot << 16) | (length == 9 ? kLengthFollows : 0);
  }
  return t;
}
inline constexpr Tables kTables = MakeTables();

// Four 16-bit words, each stored low byte first, read as one number with the first word on top.
inline uint64_t Load(const uint8_t* p) {
  uint64_t v;
  std::memcpy(&v, p, 8);
#if defined(__aarch64__)
  return __rev16ll(__revll(v));
#else
  v = (v >> 32) | (v << 32);
  return ((v >> 16) & 0x0000FFFF0000FFFFull) | ((v & 0x0000FFFF0000FFFFull) << 16);
#endif
}

// The next bits on top of 'buf'. Only the low six bits of 'left' count (subtracting a whole table entry is fine).
struct Bits {
  uint64_t buf = 0;
  uint32_t left = 0;
  const uint8_t* p = nullptr;

  [[gnu::always_inline]] inline void Refill() {  // 48 to 63 bits
    buf |= Load(p) >> (left & 63);
    p += 6 - ((left >> 3) & 6);
    left |= 48;
  }
  [[gnu::always_inline]] inline void Skip(uint32_t n) {
    buf <<= (n & 63);
    left -= n;
  }
  [[gnu::always_inline]] inline uint32_t Take(uint32_t n) {  // 0 to 32
    const uint32_t v = uint32_t((buf >> 1) >> (63 - n));
    Skip(n);
    return v;
  }
};

// Code lengths -> symbols in code order, and the ranges of the long codes. False: the codes do not fill the tree.
template <uint32_t kTableBits, uint32_t kSymbols>
inline bool Sort(const uint8_t* len, uint16_t* sorted, Decoder::Long& l, uint32_t (&count)[17]) {
  for (uint32_t& c : count) c = 0;
  for (uint32_t i = 0; i < kSymbols; ++i) ++count[len[i]];
  uint32_t code = 0, index = 0;
  uint16_t next[17];
  for (uint32_t n = 1; n <= 16; ++n) {
    next[n] = uint16_t(index);
    if (n > kTableBits) {
      l.first[n] = code;
      l.index[n] = uint16_t(index);
    }
    code += count[n] << (16 - n);
    index += count[n];
    if (n > kTableBits) l.limit[n] = code;
  }
  if (code != 1u << 16) return false;
  for (uint32_t i = 0; i < kSymbols; ++i)
    if (len[i]) sorted[next[len[i]]++] = uint16_t(i);
  return true;
}
// The entries of all codes up to kTableBits, in order; the rest 0.
template <uint32_t kTableBits, typename Entry, typename Make>
inline void Fill(Entry* table, const uint16_t* sorted, const uint32_t (&count)[17], Make&& make) {
  Entry* t = table;
  for (uint32_t n = 1; n <= kTableBits; ++n) {
    const uint32_t repeat = 1u << (kTableBits - n);
    for (uint32_t c = count[n]; c; --c) {
      const Entry e = make(*sorted++, n);
      for (uint32_t k = 0; k < repeat; ++k) t[k] = e;
      t += repeat;
    }
  }
  for (Entry* end = table + (1u << kTableBits); t < end; ++t) *t = 0;
}
// A code longer than the table: its symbol; 'n' gets its length.
template <uint32_t kTableBits>
[[gnu::noinline]] inline uint32_t FindLong(uint64_t buf, const Decoder::Long& l, const uint16_t* sorted, uint32_t& n) {
  const uint32_t code = uint32_t(buf >> 48);
  n = kTableBits + 1;
  while (n < 16 && code >= l.limit[n]) ++n;
  return sorted[l.index[n] + ((code - l.first[n]) >> (16 - n))];
}

inline bool ReadLengths(Decoder& d, Bits& b, uint8_t* len, uint32_t i, uint32_t end) {
  uint8_t pre_len[20];
  b.Refill();
  for (uint32_t k = 0; k < 20; ++k) {
    if (k == 10) b.Refill();
    pre_len[k] = uint8_t(b.Take(4));
  }
  uint32_t count[17];
  if (!Sort<6, 20>(pre_len, d.pre_sorted, d.pre_long, count)) return false;
  Fill<6>(d.pre, d.pre_sorted, count, [](uint32_t s, uint32_t n) { return uint8_t(s << 3 | n); });
  const auto symbol = [&]() -> uint32_t {
    const uint32_t e = d.pre[b.buf >> 58];
    if (e) [[likely]] {
      b.Skip(e & 7);
      return e >> 3;
    }
    uint32_t n;
    const uint32_t s = FindLong<6>(b.buf, d.pre_long, d.pre_sorted, n);
    b.Skip(n);
    return s;
  };
  while (i < end) {
    b.Refill();  // 16 + 5 + 16 bits at most
    uint32_t s = symbol();
    if (s <= 16) {
      const int v = int(len[i]) - int(s);
      len[i++] = uint8_t(v < 0 ? v + 17 : v);
      continue;
    }
    uint32_t run, value = 0;
    if (s == 17) {
      run = b.Take(4) + 4;
    } else if (s == 18) {
      run = b.Take(5) + 20;
    } else {
      run = b.Take(1) + 4;
      s = symbol();
      if (s > 16) return false;
      const int v = int(len[i]) - int(s);
      value = uint32_t(v < 0 ? v + 17 : v);
    }
    while (run--) len[i++] = uint8_t(value);
  }
  return true;
}

// 'length' bytes from 'distance' back, writing up to 31 bytes more.
[[gnu::always_inline]] inline void Copy(uint8_t* o, uint32_t distance, uint32_t length) {
  const uint8_t* s = o - distance;
  uint8_t* const end = o + length;
  if (distance >= 16) [[likely]] {
    do {
      std::memcpy(o, s, 16);
      o += 16;
      s += 16;
    } while (o < end);
    return;
  }
  if (distance < 8) {
    // The first 8 bytes singly; then the pattern repeats at a distance of 8 or more, a multiple of the first.
    static constexpr uint8_t kBack[8] = {0, 8, 8, 9, 8, 10, 12, 14};
    for (int k = 0; k < 8; ++k) o[k] = s[k];
    o += 8;
    if (o >= end) return;
    s = o - kBack[distance];
  }
  do {
    std::memcpy(o, s, 8);
    std::memcpy(o + 8, s + 8, 8);
    o += 16;
    s += 16;
  } while (o < end);
}

template <bool kAligned>
[[gnu::noinline]] inline uint8_t* Run(const Decoder& d, Bits& bits, const uint8_t* start, uint8_t* o, uint8_t* const end,
                                      uint32_t (&recent)[3]) {
  Bits b = bits;
  uint32_t r0 = recent[0], r1 = recent[1], r2 = recent[2];
  const auto main_long = [&d](uint64_t buf) {
    uint32_t n;
    const uint32_t s = FindLong<kMainBits>(buf, d.main_long, d.main_sorted, n);
    return kTables.main[s] | n;
  };
  while (o < end) {
    b.Refill();
    uint32_t e = d.main[b.buf >> (64 - kMainBits)];
    if (e & kLiteral) {
      b.Skip(e);
      *o++ = uint8_t(e >> 8);
      if (o == end) break;
      e = d.main[b.buf >> (64 - kMainBits)];
      if (e & kLiteral) {  // 26 bits are left: enough for any third code
        b.Skip(e);
        *o++ = uint8_t(e >> 8);
        if (o == end) break;
        e = d.main[b.buf >> (64 - kMainBits)];
      }
      if (e & kLiteral) {
        b.Skip(e);
        *o++ = uint8_t(e >> 8);
        continue;
      }
      b.Refill();
    }
    if (!(e & 63)) [[unlikely]] {
      e = main_long(b.buf);
      if (e & kLiteral) {
        b.Skip(e);
        *o++ = uint8_t(e >> 8);
        continue;
      }
    }
    // A match: at most 16 + 16 + 15 bits, in an aligned block 16 + 16 + 12 + 7 (refilled once more).
    b.Skip(e);
    uint32_t length = (e >> 8) & 0xFF;
    if (e & kLengthFollows) {
      uint32_t f = d.length[b.buf >> (64 - kLengthBits)];
      if (!f) [[unlikely]] {
        if (d.length_empty) return nullptr;
        uint32_t n;
        f = FindLong<kLengthBits>(b.buf, d.length_long, d.length_sorted, n) << 8;
        f |= n;
      }
      b.Skip(f);
      length += f >> 8;
      if (kAligned) b.Refill();
    }
    const uint32_t slot = (e >> 16) & 63;
    uint32_t distance;
    if (slot >= 3) {
      const uint32_t extra = kTables.extra[slot];
      distance = kTables.base[slot];
      if (kAligned && extra >= 3) {
        distance += b.Take(extra - 3) << 3;
        const uint32_t a = d.aligned[b.buf >> 57];
        b.Skip(a & 15);
        distance += a >> 4;
      } else {
        distance += b.Take(extra);
      }
      r2 = r1;
      r1 = r0;
      r0 = distance;
    } else if (slot == 0) {
      distance = r0;
    } else if (slot == 1) {
      distance = r1;
      r1 = r0;
      r0 = distance;
    } else {
      distance = r2;
      r2 = r0;
      r0 = distance;
    }
    if (size_t(distance) - 1 >= size_t(o - start)) [[unlikely]] return nullptr;
    Copy(o, distance, length);
    o += length;
  }
  if (o != end) return nullptr;  // a match past the end of the frame or the block
  recent[0] = r0;
  recent[1] = r1;
  recent[2] = r2;
  b.left &= 63;
  bits = b;
  return o;
}

}  // namespace detail

/* 'in' (in_len bytes, kInputSlack more readable) -> exactly out_len bytes at 'out' (kOutputSlack more writable). */
inline bool Decode(Decoder& d, const uint8_t* in, size_t in_len, uint8_t* const out, size_t out_len) {
  using namespace detail;
  Bits b;
  b.p = in;
  const uint8_t* const in_end = in + in_len;
  // p is ahead of what was used by the whole bytes still in 'buf'. What lies past the input never gets into a result.
  const auto overrun = [&] { return b.p - ((b.left & 63) >> 3) > in_end; };
  std::memset(d.main_len, 0, sizeof(d.main_len));
  std::memset(d.length_len, 0, sizeof(d.length_len));
  uint32_t recent[3] = {1, 1, 1};
  b.Refill();
  if (b.Take(1)) return false;  // E8 translation: not in the game's data

  enum { kVerbatim = 1, kAlignedBlock = 2, kUncompressed = 3 };
  uint32_t type = 0, block = 0;  // block: bytes left in it
  uint8_t* o = out;
  uint8_t* const out_end = out + out_len;
  while (o < out_end) {
    uint8_t* const frame_end = size_t(out_end - o) < kFrame ? out_end : o + kFrame;
    while (o < frame_end) {
      if (!block) {
        b.Refill();
        type = b.Take(3);
        block = b.Take(24);
        if (type == kVerbatim || type == kAlignedBlock) {
          uint32_t count[17];
          if (type == kAlignedBlock) {
            b.Refill();
            uint8_t len[8];
            for (uint8_t& l : len) l = uint8_t(b.Take(3));
            uint16_t sorted[8];
            Decoder::Long unused;
            if (!Sort<7, 8>(len, sorted, unused, count)) return false;
            Fill<7>(d.aligned, sorted, count, [](uint32_t s, uint32_t n) { return uint8_t(s << 4 | n); });
          }
          if (!ReadLengths(d, b, d.main_len, 0, 256) || !ReadLengths(d, b, d.main_len, 256, kMainSymbols)) return false;
          if (!Sort<kMainBits, kMainSymbols>(d.main_len, d.main_sorted, d.main_long, count)) return false;
          Fill<kMainBits>(d.main, d.main_sorted, count, [](uint32_t s, uint32_t n) { return kTables.main[s] | n; });
          if (!ReadLengths(d, b, d.length_len, 0, kLengthSymbols)) return false;
          d.length_empty = false;
          if (Sort<kLengthBits, kLengthSymbols>(d.length_len, d.length_sorted, d.length_long, count)) {
            Fill<kLengthBits>(d.length, d.length_sorted, count, [](uint32_t s, uint32_t n) { return uint16_t(s << 8 | n); });
          } else {
            if (count[0] != kLengthSymbols) return false;
            d.length_empty = true;
            std::memset(d.length, 0, sizeof(d.length));
          }
        } else if (type == kUncompressed) {
          // On to the next 16-bit word (a whole one if already there), then bytes: the three distances and the data.
          const uint32_t rest = (b.left & 15) ? (b.left & 15) : 16;
          b.Refill();
          b.Skip(rest);
          b.p -= (b.left & 63) >> 3;
          b.buf = 0;
          b.left = 0;
          if (b.p > in_end || in_end - b.p < 12) return false;
          std::memcpy(recent, b.p, 12);
          b.p += 12;
        } else {
          return false;
        }
        if (overrun()) return false;
        if (!block) continue;
      }
      const uint32_t run = size_t(frame_end - o) < block ? uint32_t(frame_end - o) : block;
      if (type == kUncompressed) {
        if (b.p > in_end || size_t(in_end - b.p) < run) return false;
        std::memcpy(o, b.p, run);
        b.p += run;
        o += run;
      } else {
        o = type == kVerbatim ? Run<false>(d, b, out, o, o + run, recent) : Run<true>(d, b, out, o, o + run, recent);
        if (!o || overrun()) return false;
      }
      block -= run;
    }
    b.Skip(b.left & 15);  // a frame ends on a 16-bit word
  }
  return !overrun();
}

}  // namespace me3::lzx
