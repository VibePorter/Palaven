// ME3 (2026-12-23): the cores of our own helper threads on the Switch (me3_static_helper_cores, me3_particles_parallel_cores).
// They are host threads: switch_guest_thread_cores and the guest core layout do not reach them, they start with every core allowed and at
// priority 0x2C, above the game's threads (0x3B). Left like that, a helper could push UE3's render thread off core 0.
#pragma once
#include <cstdlib>
#include <string>

#include <rex/logging.h>

#if REX_PLATFORM_SWITCH
extern "C" bool RexSwitchSetCurrentThreadMask(int preferred, unsigned long long mask);  // sdk core/threading_switch.cpp
extern "C" unsigned long long RexSwitchProcessCoreMask(void);
#endif

// The calling thread onto "MASK[:PREFERRED]" (hex), trimmed to the process's cores; empty: as it is.
inline void Me3HelperCores(const char* name, const std::string& text) {
#if REX_PLATFORM_SWITCH
  char* end = nullptr;
  const unsigned long long mask = std::strtoull(text.c_str(), &end, 16) & RexSwitchProcessCoreMask() & 0xFu;
  if (!mask) return;
  int preferred = end && *end == ':' ? int(std::strtol(end + 1, nullptr, 16)) : -1;
  if (preferred < 0 || preferred > 3 || !(mask >> preferred & 1)) preferred = __builtin_ctzll(mask);
  const bool ok = RexSwitchSetCurrentThreadMask(preferred, mask);
  REXLOG_INFO("[cores] {} on cores {:#x}, preferred {} ({})", name, mask, preferred, ok ? "set" : "FAILED");
#else
  (void)name;
  (void)text;
#endif
}
