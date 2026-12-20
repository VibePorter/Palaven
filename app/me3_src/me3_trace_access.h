#pragma once
// Appended after sa2_pch.h in the Windows trace target only. Expand the original
// macros here before replacing them, preserving physical views and byte order.
#include <atomic>
namespace me3trace {
extern std::atomic<bool> enabled;
void emit(const char* file, u32 line, u32 ea, u32 value, u32 kind);
inline void hit(const char* file, u32 line, u32 ea, u32 value, u32 kind) {
  if (enabled.load(std::memory_order_relaxed)) [[unlikely]] emit(file, line, ea, value, kind);
}

#define ME3_TRACE_WIDTH(T, W)                                                         \
  inline T load##W(u8* base, u32 ea, const char* file, u32 line) {                     \
    const T value = REX_LOAD_U##W(ea);                                                \
    hit(file, line, ea, W == 32 ? u32(value) : 0, 0);                                 \
    return value;                                                                     \
  }                                                                                   \
  inline void store##W(u8* base, u32 ea, T value, const char* file, u32 line) {         \
    REX_STORE_U##W(ea, value);                                                        \
    hit(file, line, ea, 0, 1);                                                        \
  }
ME3_TRACE_WIDTH(u8, 8)
ME3_TRACE_WIDTH(u16, 16)
ME3_TRACE_WIDTH(u32, 32)
ME3_TRACE_WIDTH(u64, 64)
#undef ME3_TRACE_WIDTH

// Local SIMD moves have no guest site. Only the generated guest pointer form
// participates. Never inspect a prior TLS access or read the destination.
inline void vectorAccess(const u8* base, const void* p, const char* file, u32 line, u32 kind) {
  const uintptr_t offset = uintptr_t(p) - uintptr_t(base);
  if (offset >= 0x100001000ull || (offset >= 0xe0000000ull && offset < 0xe0001000ull)) return;
  hit(file, line, u32(offset - (offset >= 0xe0001000ull ? 4096 : 0)), 0, kind);
}
inline simde__m128i loadVector(const u8* base, const simde__m128i* p, const char* file, u32 line) {
  auto value = simde_mm_load_si128(p);
  vectorAccess(base, p, file, line, 0);
  return value;
}
inline void storeVector(const u8* base, simde__m128i* p, simde__m128i value, const char* file, u32 line) {
  simde_mm_store_si128(p, value);
  vectorAccess(base, p, file, line, 1);
}
template<int Write>
inline void prefetch(u8* base, u32 ea, const char* file, u32 line) {
  REX_PREFETCH(ea, Write);
  hit(file, line, ea & ~127u, 0, 2);
}
}  // namespace me3trace

#undef REX_LOAD_U8
#undef REX_LOAD_U16
#undef REX_LOAD_U32
#undef REX_LOAD_U64
#undef REX_STORE_U8
#undef REX_STORE_U16
#undef REX_STORE_U32
#undef REX_STORE_U64
#undef REX_PREFETCH
#define REX_LOAD_U8(a) me3trace::load8(base, (u32)(a), __FILE_NAME__, __LINE__)
#define REX_LOAD_U16(a) me3trace::load16(base, (u32)(a), __FILE_NAME__, __LINE__)
#define REX_LOAD_U32(a) me3trace::load32(base, (u32)(a), __FILE_NAME__, __LINE__)
#define REX_LOAD_U64(a) me3trace::load64(base, (u32)(a), __FILE_NAME__, __LINE__)
#define REX_STORE_U8(a,v) me3trace::store8(base, (u32)(a), (u8)(v), __FILE_NAME__, __LINE__)
#define REX_STORE_U16(a,v) me3trace::store16(base, (u32)(a), (u16)(v), __FILE_NAME__, __LINE__)
#define REX_STORE_U32(a,v) me3trace::store32(base, (u32)(a), (u32)(v), __FILE_NAME__, __LINE__)
#define REX_STORE_U64(a,v) me3trace::store64(base, (u32)(a), (u64)(v), __FILE_NAME__, __LINE__)
#define REX_PREFETCH(a,w) me3trace::prefetch<w>(base, (u32)(a), __FILE_NAME__, __LINE__)
#undef simde_mm_load_si128
#undef simde_mm_store_si128
#define simde_mm_load_si128(p) me3trace::loadVector(base, (p), __FILE_NAME__, __LINE__)
#define simde_mm_store_si128(p,v) me3trace::storeVector(base, (p), (v), __FILE_NAME__, __LINE__)
