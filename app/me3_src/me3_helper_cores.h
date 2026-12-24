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
extern "C" int RexSwitchCurrentCore(void);
#endif

struct Me3Cores {
  unsigned mask = 0;  // 0: any core
  int preferred = -1;
};
// "MASK[:PREFERRED]" (hex), trimmed to the cores the process has.
inline Me3Cores Me3ParseCores(const std::string& text, unsigned process_cores) {
  char* end = nullptr;
  Me3Cores c;
  c.mask = unsigned(std::strtoull(text.c_str(), &end, 16)) & process_cores & 0xFu;
  if (!c.mask) return c;
  c.preferred = end && *end == ':' ? int(std::strtol(end + 1, nullptr, 16)) : -1;
  if (c.preferred < 0 || c.preferred > 3 || !(c.mask >> c.preferred & 1)) c.preferred = __builtin_ctz(c.mask);
  return c;
}
// Which of two helpers to wake from core `here`: the first that can not run there, else the first that does not prefer it. A helper
// ranks above the game's threads: woken on the caller's own core it takes that core from the thread it should help.
inline int Me3PickHelper(const Me3Cores& a, const Me3Cores& b, int here) {
  if (here < 0) return 0;
  if (a.mask && !(a.mask >> here & 1)) return 0;
  if (b.mask && !(b.mask >> here & 1)) return 1;
  return a.preferred != here || b.preferred == here ? 0 : 1;
}

// The calling thread onto "MASK[:PREFERRED]" (hex), trimmed to the process's cores; empty: as it is.
inline void Me3HelperCores(const char* name, const std::string& text) {
#if REX_PLATFORM_SWITCH
  const Me3Cores c = Me3ParseCores(text, unsigned(RexSwitchProcessCoreMask()));
  if (!c.mask) return;
  const bool ok = RexSwitchSetCurrentThreadMask(c.preferred, c.mask);
  REXLOG_INFO("[cores] {} on cores {:#x}, preferred {} ({})", name, c.mask, c.preferred, ok ? "set" : "FAILED");
#else
  (void)name;
  (void)text;
#endif
}
