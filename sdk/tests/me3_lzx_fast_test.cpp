// ME3 (2026-12-24): me3_lzx_fast, the LZX decoder (app/me3_src/me3_lzx_fast.h), on streams this test writes itself: random
// literals, matches and code trees in verbatim, aligned and uncompressed blocks, frames of 32 KB. 'control' breaks one bit
// of each stream and exits 0 only if that is noticed (refused, or other bytes).
#include "me3_lzx_fast.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <random>
#include <vector>

namespace {
std::mt19937 rng(20261224);
uint32_t Rand(uint32_t n) { return uint32_t(rng() % n); }

struct Writer {
  std::vector<uint8_t> out;
  uint32_t word = 0, n = 0;
  void Put(uint32_t v, uint32_t bits) {
    while (bits--) {
      word = (word << 1) | ((v >> bits) & 1);
      if (++n == 16) {
        out.push_back(uint8_t(word));
        out.push_back(uint8_t(word >> 8));
        word = n = 0;
      }
    }
  }
  void Align() {
    while (n) Put(0, 1);
  }
};
struct Tree {
  std::vector<uint8_t> len;
  std::vector<uint32_t> code;
};
// A random complete code for the used symbols, no code longer than 'most'.
Tree MakeTree(std::vector<uint32_t> use, uint32_t symbols, uint32_t most, bool may_be_empty) {
  Tree t{std::vector<uint8_t>(symbols), std::vector<uint32_t>(symbols)};
  std::sort(use.begin(), use.end());
  use.erase(std::unique(use.begin(), use.end()), use.end());
  if (use.empty() && may_be_empty) return t;
  while (use.size() < 2) {
    const uint32_t s = Rand(symbols);
    if (std::find(use.begin(), use.end(), s) == use.end()) use.push_back(s);
  }
  std::vector<uint8_t> depth{1, 1};
  const bool skewed = Rand(2);
  uint32_t tries = 0;
  while (depth.size() < use.size()) {
    size_t i = skewed && tries++ < 40 ? depth.size() - 1 : Rand(uint32_t(depth.size()));
    if (depth[i] >= most) i = size_t(std::min_element(depth.begin(), depth.end()) - depth.begin());
    depth.push_back(++depth[i]);
  }
  std::shuffle(depth.begin(), depth.end(), rng);
  for (size_t i = 0; i < use.size(); ++i) t.len[use[i]] = depth[i];
  uint32_t c = 0;
  for (uint32_t n = 1; n <= 16; ++n, c <<= 1)
    for (uint32_t s = 0; s < symbols; ++s)
      if (t.len[s] == n) t.code[s] = c++;
  return t;
}
void PutLengths(Writer& w, std::vector<uint8_t>& old, const std::vector<uint8_t>& now, uint32_t i, uint32_t end) {
  struct Op {
    uint32_t symbol, extra, bits, second;
  };
  std::vector<Op> ops;
  const auto delta = [&](uint32_t k) { return uint32_t((old[k] + 17 - now[k]) % 17); };
  while (i < end) {
    uint32_t run = 1;
    while (i + run < end && now[i + run] == now[i]) ++run;
    if (now[i] == 0 && run >= 20 && Rand(8)) {
      run = std::min(run, 51u);
      ops.push_back({18, run - 20, 5, 99});
    } else if (now[i] == 0 && run >= 4 && Rand(8)) {
      run = std::min(run, 19u);
      ops.push_back({17, run - 4, 4, 99});
    } else if (run >= 4 && Rand(8)) {
      run = std::min(run, 5u);
      ops.push_back({19, run - 4, 1, delta(i)});
    } else {
      run = 1;
      ops.push_back({delta(i), 0, 0, 99});
    }
    i += run;
  }
  std::vector<uint32_t> use;
  for (const Op& o : ops) {
    use.push_back(o.symbol);
    if (o.second != 99) use.push_back(o.second);
  }
  const Tree t = MakeTree(use, 20, 15, false);
  for (uint32_t k = 0; k < 20; ++k) w.Put(t.len[k], 4);
  for (const Op& o : ops) {
    w.Put(t.code[o.symbol], t.len[o.symbol]);
    w.Put(o.extra, o.bits);
    if (o.second != 99) w.Put(t.code[o.second], t.len[o.second]);
  }
}

uint64_t g_blocks[4], g_matches, g_repeats, g_long_codes, g_odd;

void MakeStream(std::vector<uint8_t>& stream, std::vector<uint8_t>& data, uint32_t size) {
  Writer w;
  data.clear();
  std::vector<uint8_t> main_len(528), length_len(249);
  uint32_t r[3] = {1, 1, 1};
  uint32_t base[34], extra[34], b = 0;
  for (uint32_t s = 0; s < 34; ++s) {
    extra[s] = s < 4 ? 0 : s / 2 - 1;
    base[s] = b;
    b += 1u << extra[s];
  }
  w.Put(0, 1);
  const uint32_t alphabet = 1 + Rand(256), match_share = Rand(100);
  while (data.size() < size) {
    const uint32_t left = size - uint32_t(data.size()), type = 1 + Rand(3);
    const uint32_t want = 1 + Rand(Rand(3) ? std::min(left, 3000u) : left);
    ++g_blocks[type];
    w.Put(type, 3);
    w.Put(want, 24);
    if (type == 3) {
      g_odd += want & 1;
      if (w.n) w.Align(); else w.Put(Rand(65536), 16);
      for (uint32_t& x : r) {  // the block may set the distances anew
        if (Rand(4) == 0) x = 1 + Rand(uint32_t(data.size()) + 1);
        for (int k = 0; k < 4; ++k) w.out.push_back(uint8_t(x >> (8 * k)));
      }
      for (uint32_t k = 0; k < want; ++k) {
        data.push_back(uint8_t(Rand(256)));
        w.out.push_back(data.back());
      }
      continue;
    }
    struct Token {
      uint32_t main, length, value, at;  // length: symbol or 999; value: the extra bits; at: where in the data it ends
    };
    std::vector<Token> tokens;
    for (uint32_t done = 0; done < want;) {
      const uint32_t pos = uint32_t(data.size()), room = std::min(want - done, 32768 - pos % 32768);
      if (room >= 2 && pos && Rand(100) < match_share) {
        const uint32_t n = std::min(room, 2 + (Rand(3) ? Rand(12) : Rand(256)));
        uint32_t distance = 0, slot = Rand(6), value = 0;
        if (slot < 3) {
          distance = r[slot];
          if (distance == 0 || distance > pos) slot = 9; else ++g_repeats;
        }
        if (slot >= 3) {
          distance = 1 + Rand(std::min(pos, Rand(2) ? 24u : 131069u));
          slot = 33;
          while (base[slot] > distance + 2) --slot;
          value = distance + 2 - base[slot];
        }
        if (slot == 1) std::swap(r[0], r[1]);
        else if (slot == 2) std::swap(r[0], r[2]);
        else if (slot >= 3) r[2] = r[1], r[1] = r[0], r[0] = distance;
        for (uint32_t k = 0; k < n; ++k) data.push_back(data[data.size() - distance]);
        tokens.push_back({256 + slot * 8 + std::min(n - 2, 7u), n >= 9 ? n - 9 : 999, value, uint32_t(data.size())});
        done += n;
        ++g_matches;
      } else {
        data.push_back(uint8_t(Rand(alphabet)));
        tokens.push_back({data.back(), 999, 0, uint32_t(data.size())});
        ++done;
      }
    }
    std::vector<uint32_t> use_main, use_length, use_aligned;
    for (const Token& t : tokens) {
      use_main.push_back(t.main);
      if (t.length != 999) use_length.push_back(t.length);
      const uint32_t e = t.main >= 256 ? extra[(t.main - 256) >> 3] : 0;
      if (e >= 3) use_aligned.push_back(t.value & 7);
    }
    const Tree a = MakeTree(use_aligned, 8, 7, false), m = MakeTree(use_main, 528, 16, false),
               l = MakeTree(use_length, 249, 16, true);
    if (type == 2)
      for (uint32_t k = 0; k < 8; ++k) w.Put(a.len[k], 3);
    PutLengths(w, main_len, m.len, 0, 256);
    PutLengths(w, main_len, m.len, 256, 528);
    PutLengths(w, length_len, l.len, 0, 249);
    main_len = m.len;
    length_len = l.len;
    for (const Token& t : tokens) {
      g_long_codes += m.len[t.main] > me3::lzx::kMainBits;
      w.Put(m.code[t.main], m.len[t.main]);
      if (t.main >= 256) {
        if (t.length != 999) w.Put(l.code[t.length], l.len[t.length]);
        const uint32_t e = extra[(t.main - 256) >> 3];
        if (type == 2 && e >= 3) {
          w.Put(t.value >> 3, e - 3);
          w.Put(a.code[t.value & 7], a.len[t.value & 7]);
        } else {
          w.Put(t.value, e);
        }
      }
      if (t.at % 32768 == 0) w.Align();
    }
  }
  w.Align();
  stream = std::move(w.out);
}
}  // namespace

int main(int argc, char** argv) {
  const bool control = argc > 1 && argv[1][0] == 'c';
  const uint32_t kStreams = control ? 300 : 3000;
  auto decoder = std::make_unique<me3::lzx::Decoder>();
  uint64_t bad = 0, refused = 0, noticed = 0, short_ok = 0, bytes = 0, touched = 0;
  std::vector<uint8_t> stream, data;
  for (uint32_t i = 0; i < kStreams; ++i) {
    MakeStream(stream, data, 1 + Rand(i % 4 ? 40000 : 131072));
    bytes += data.size();
    const size_t in_len = stream.size(), size = data.size();
    std::vector<uint8_t> in(in_len + me3::lzx::kInputSlack), out(size + me3::lzx::kOutputSlack + 64, 0xA5);
    std::copy(stream.begin(), stream.end(), in.begin());
    for (size_t k = in_len; k < in.size(); ++k) in[k] = uint8_t(rng());  // what lies past the input must not matter
    if (control) in[Rand(uint32_t(in_len))] ^= uint8_t(1u << Rand(8));
    const bool ok = me3::lzx::Decode(*decoder, in.data(), in_len, out.data(), size);
    const bool same = ok && std::equal(data.begin(), data.end(), out.begin());
    if (control) {
      noticed += !same;
      continue;
    }
    refused += !ok;
    bad += ok && !same;
    for (size_t k = 0; k < 64; ++k) touched += out[size + me3::lzx::kOutputSlack + k] != 0xA5;
    // Two bytes less: must be refused.
    if (in_len > 2) short_ok += me3::lzx::Decode(*decoder, in.data(), in_len - 2, out.data(), size);
  }
  if (control) {
    std::printf("control: one bit broken in %u streams, noticed in %llu\n", kStreams, (unsigned long long)noticed);
    return noticed > kStreams * 9 / 10 ? 0 : 1;  // an unused code or a padding bit may go unnoticed
  }
  std::printf("%u streams, %.1f MB; blocks: %llu verbatim, %llu aligned, %llu uncompressed (%llu odd); %llu matches (%llu "
              "repeated distances), %llu codes longer than the table\n",
              kStreams, double(bytes) / 1e6, (unsigned long long)g_blocks[1], (unsigned long long)g_blocks[2],
              (unsigned long long)g_blocks[3], (unsigned long long)g_odd, (unsigned long long)g_matches,
              (unsigned long long)g_repeats, (unsigned long long)g_long_codes);
  std::printf("wrong %llu, refused %llu, cut short but accepted %llu, bytes written past the slack %llu\n",
              (unsigned long long)bad, (unsigned long long)refused, (unsigned long long)short_ok,
              (unsigned long long)touched);
  return bad || refused || short_ok || touched;
}
