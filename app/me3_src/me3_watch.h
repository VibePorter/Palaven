#pragma once

// TU6 PC and Switch. Keep guest marks separate from the SDK host-writer
// words so simultaneous guest ORs never race with the SDK's plain stores.
#include <atomic>
#include <cstdint>
namespace me3_watch {
inline std::atomic<uint64_t> range{};
inline std::atomic<uint64_t> dirty[4]{};

inline void Bind(uint32_t base, uint32_t span) {
  range.store((uint64_t(base) << 32) | span, std::memory_order_relaxed);
}
inline uint64_t Take(unsigned word) {
  return dirty[word].exchange(0, std::memory_order_relaxed);
}
}  // namespace me3_watch

inline void RexWatchN(uint32_t ea, uint32_t n) {
  const uint64_t binding = me3_watch::range.load(std::memory_order_relaxed);
  if (!binding) return;
  const uint64_t lo = binding >> 32, span = uint32_t(binding), end = uint64_t(ea) + n;
  if (!span || !n || end <= lo || ea >= lo + span) return;
  const unsigned first = ea > lo ? unsigned(ea - lo) >> 6 : 0;
  const unsigned last = unsigned((end - lo < span ? end - lo : span) - 1) >> 6;
  for (unsigned i = first; i <= last; ++i)
    me3_watch::dirty[i >> 6].fetch_or(uint64_t(1) << (i & 63), std::memory_order_relaxed);
}

#define RexWatch(ea) RexWatchN(ea, 4)
#define REX_GUEST_CAS_W(ea,p,e,d) (RexWatch(ea), REX_GUEST_CAS_C(ea,p,e,d))
#define REX_STORE_D_U8_W(r,d,v) (REX_STORE_D_U8_C(r,d,v), RexWatchN((u32)(r)+(u32)(d), 1))
#define REX_STORE_U8_W(a,v) (REX_STORE_U8_C(a,v), RexWatchN((u32)(a), 1))
#define REX_MM_STORE_U8_W(a,v) do { REX_MM_STORE_U8_C(a,v); RexWatchN((u32)(a), 1); } while (0)
#define REX_STORE_D_U16_W(r,d,v) (REX_STORE_D_U16_C(r,d,v), RexWatchN((u32)(r)+(u32)(d), 2))
#define REX_STORE_U16_W(a,v) (REX_STORE_U16_C(a,v), RexWatchN((u32)(a), 2))
#define REX_MM_STORE_U16_W(a,v) do { REX_MM_STORE_U16_C(a,v); RexWatchN((u32)(a), 2); } while (0)
#define REX_STORE_D_U32_W(r,d,v) (REX_STORE_D_U32_C(r,d,v), RexWatchN((u32)(r)+(u32)(d), 4))
#define REX_STORE_U32_W(a,v) (REX_STORE_U32_C(a,v), RexWatchN((u32)(a), 4))
#define REX_MM_STORE_U32_W(a,v) do { REX_MM_STORE_U32_C(a,v); RexWatchN((u32)(a), 4); } while (0)
#define REX_STORE_D_U64_W(r,d,v) (REX_STORE_D_U64_C(r,d,v), RexWatchN((u32)(r)+(u32)(d), 8))
#define REX_STORE_U64_W(a,v) (REX_STORE_U64_C(a,v), RexWatchN((u32)(a), 8))
#define REX_MM_STORE_U64_W(a,v) do { REX_MM_STORE_U64_C(a,v); RexWatchN((u32)(a), 8); } while (0)
