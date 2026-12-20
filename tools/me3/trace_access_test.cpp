// Compile with the Windows sa2_recomp flags and trace PCH. No game required.
#include "sa2_pch.h"
#include "me3_src/me3_trace_access.h"
#include <cstdlib>
#include <cstring>

namespace me3trace {
std::atomic<bool> enabled{false};
unsigned count, address, data, type;
void emit(const char* file, u32 line, u32 ea, u32 value, u32 kind) {
  if (!line || std::strcmp(file, "trace_access_test.cpp")) std::abort();
  ++count;
  address = ea;
  data = value;
  type = kind;
}
}  // namespace me3trace

#define CHECK(x) do { if (!(x)) std::abort(); } while (0)
int main() {
  using namespace me3trace;
  alignas(16) u8 bytes[128]{};
  u8* base = bytes;
  REX_STORE_U32(4, 0x12345678);
  CHECK(!count && bytes[4] == 0x12 && bytes[7] == 0x78);
  enabled = true;
  alignas(16) simde__m128i local{};
  simde_mm_store_si128(&local, simde_mm_setzero_si128());
  CHECK(!count);
  unsigned i = 4;
  CHECK(REX_LOAD_U32(i++) == 0x12345678 && i == 5 && count == 1 && data == 0x12345678 && address == 4 && type == 0);
  REX_STORE_D_U32(12, -4, 0x3f800000);
  CHECK(count == 2 && type == 1 && !data && address == 8);
  CHECK(REX_LOAD_D_F32(4, 4) == 1.f && count == 3 && data == 0x3f800000);
  REX_STORE_U64(16, 0x123456789abcdef0ull);
  CHECK(REX_LOAD_U64(16) == 0x123456789abcdef0ull && !data);
  REX_STORE_U16(24, 0x1234);
  CHECK(REX_LOAD_U16(24) == 0x1234 && !data);
  REX_STORE_U8(26, 0xfe);
  CHECK(REX_LOAD_U8(26) == 0xfe && !data && count == 9);
  simde_mm_store_si128((simde__m128i*)REX_RAW_ADDR(32), simde_mm_set1_epi8(7));
  CHECK(count == 10 && type == 1 && bytes[47] == 7);
  simde_mm_store_si128(&local, simde_mm_load_si128((simde__m128i*)REX_RAW_ADDR(32)));
  CHECK(count == 11 && !type && address == 32);
  REX_PREFETCH(71, 0);
  CHECK(count == 12 && type == 2 && !address);
  vectorAccess(base, reinterpret_cast<void*>(uintptr_t(base) + 0xe0001234ull), __FILE_NAME__, __LINE__, 1);
  CHECK(count == 13 && address == 0xe0000234);
}
