// ME3 TU6 connection-readiness deadline; stock failure dispatch stays in guest.
#include "me3_connection_timeout.h"
#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <atomic>
#include <cstring>

REXCVAR_DEFINE_INT32(me3_connection_ready_timeout_ms, 10000, "ME3",
    "ME3 native connection-readiness deadline in ms (0..10000; 10000 is stock)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REX_EXTERN(__imp__sub_82FEAF88);

namespace {
std::uint32_t Read32(const std::uint8_t* mem, std::uint32_t address) {
  std::uint32_t value;
  std::memcpy(&value, mem + address, sizeof(value));
  return __builtin_bswap32(value);
}
}

REX_HOOK_RAW(sub_82FEAF88) {
  static const auto limit = REXCVAR_GET(me3_connection_ready_timeout_ms);
  const auto object = ctx.r3.u32;
  if (limit >= 0 && limit < 10000) {
    const auto state = Read32(base, object - 364);
    const auto elapsed = Read32(base, object + 672);
    const auto delta = me3::connection_timeout::Delta(
        state, base[object + 676] != 0, elapsed, ctx.r5.u32, limit);
    if (delta != ctx.r5.u32) {
      static std::atomic<unsigned> notes{0};
      if (notes.fetch_add(1, std::memory_order_relaxed) < 4)
        REXLOG_INFO("[me3-connection-timeout] readiness deadline={}ms elapsed={}ms tick={}ms; stock timeout path eligible (connected result retains priority)",
                    limit, elapsed, ctx.r5.u32);
      ctx.r5.u64 = delta;
    }
  }
  __imp__sub_82FEAF88(ctx, base);
}
