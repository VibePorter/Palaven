// Hide only the visual NetworkMessage show call; preserve the wait and its hide.
#include "me3_network_indicator.h"
#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <atomic>
#include <cstring>

REXCVAR_DEFINE_BOOL(me3_hide_communicating, false, "ME3",
    "Hide the TU6 Communicating network indicator; retain connection and save/load behavior")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

extern "C" bool Me3LocalCampaignMonitorReadRange(std::uint32_t, std::uint32_t);
namespace {
std::uint32_t Read(const std::uint8_t* mem, std::uint32_t at) {
  std::uint32_t word;
  std::memcpy(&word, mem + at, 4);
  return __builtin_bswap32(word);
}
}

bool Me3HideCommunicating(PPCContext& ctx, std::uint8_t* mem) {
  static const bool enabled = REXCVAR_GET(me3_hide_communicating);
  const auto frame = ctx.r4.u32;
  if (!enabled || !mem || !frame || !Me3LocalCampaignMonitorReadRange(frame, 0x20)) return false;
  const auto node = Read(mem, frame + 0x14);
  if (!node || !Me3LocalCampaignMonitorReadRange(node, 0x54) || Read(mem, node + 0x50) != 0xAC)
    return false;
  const auto script = Read(mem, node + 0x4C), code = Read(mem, frame + 0x1C);
  if (!script || code < script || code - script != 0x63 ||
      !Me3LocalCampaignMonitorReadRange(script, 0xAC) ||
      !me3::network_indicator::Matches(mem + script, 0xAC, code - script)) return false;
  // Void ShowNetworkMessage(false, omitted message): UFunction* (8 bytes),
  // EX_False, EX_EmptyParmValue, EX_EndFunctionParms. Continue at stock Jump.
  auto next = __builtin_bswap32(script + 0x6E);
  std::memcpy(mem + frame + 0x1C, &next, 4);
  static std::atomic_flag noted = ATOMIC_FLAG_INIT;
  if (!noted.test_and_set(std::memory_order_relaxed))
    REXLOG_INFO("[me3-network-indicator] Communicating visual hidden; stock wait retained");
  return true;
}
