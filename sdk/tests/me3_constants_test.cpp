#include <array>
#include <cassert>
#include <cstdio>
#include "../../app/src/cpu/hot/n_d3d_constants.h"

int main() {
  using rex::ppc::QuietSingleBits;
  for (bool preserve : {false, true}) {
    rex::ppc::preserve_snan_copies = preserve;
    for (uint32_t sign : {0u, 0x80000000u}) {
      for (uint32_t payload = 1; payload < 0x400000; ++payload) {
        const auto bits = sign | 0x7f800000u | payload;
        assert(QuietSingleBits(bits) == (preserve ? bits : bits | 0x400000u));
      }
      for (auto v : {0u, 1u, 0x007fffffu, 0x7f800000u, 0x7fc01234u})
        assert(QuietSingleBits(sign | v) == (sign | v));
    }
  }

  PPCContext ctx{};
  std::array<uint8_t, 16384> mem{};
  for (size_t i = 0; i < mem.size(); ++i) mem[i] = uint8_t(i * 37 + i / 256);
  ctx.r3.u64 = 256;
  ctx.r4.u64 = 3;
  ctx.r7.u64 = 0x1020304050607080ull;
  using sa2::hot::d3d_constants::Upload;
  for (unsigned first : {120u, 376u}) {
    unsigned mask = first == 120 ? 0 : 8;
    unsigned dst = 256 + (first + 3) * 16;
    for (unsigned offset = 0; offset < 16; ++offset) {
      for (unsigned count : {0u, 1u, 3u, 4u, 5u, 16u, 256u}) {
        ctx.r5.u64 = 12000 + offset;
        ctx.r6.u64 = count;
        auto expected = mem;
        std::memcpy(expected.data() + dst, mem.data() + ctx.r5.u32, count * 16);
        for (unsigned i = 0; i < 8; ++i)
          expected[256 + mask + i] |= uint8_t(ctx.r7.u64 >> (56 - 8 * i));
        assert(Upload(ctx, mem.data(), first, mask));
        assert(mem == expected);
      }
    }
    auto before = mem;
    ctx.r6.u64 = 2;
    for (unsigned src : {dst - 1, dst + 1, 0xfffffff0u}) {
      ctx.r5.u64 = src;
      assert(!Upload(ctx, mem.data(), first, mask));
    }
    ctx.r5.u64 = 12000;
    ctx.r6.u64 = 0x100000001ull;
    assert(!Upload(ctx, mem.data(), first, mask));
    assert(mem == before);
  }
  std::puts("ME3 single copies and shader uploads passed");
}
