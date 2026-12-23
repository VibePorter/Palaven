// ME3 (2026-12-23): see me3_ab_cpu.h. A frame rate shows nothing of a thread that is not the limit, nor above the 30 fps cap; the CPU
// time a frame does. Render = the thread that swaps (UE3's render thread), game = the one of the texture streaming update.
#include "me3_ab_cpu.h"

#include <atomic>
#include <cstdint>

#include <rex/platform.h>

#if REX_PLATFORM_SWITCH
#include <switch.h>
#else
#include <windows.h>
#endif

namespace {
std::atomic<uint64_t> g_handles[2];
}

void Me3AbNoteThread(Me3AbThread which) {
  // While loading, the game thread swaps too: the note follows the thread that calls now.
  thread_local uint64_t own = 0;
  if (!own) [[unlikely]] {
#if REX_PLATFORM_SWITCH
    own = threadGetCurHandle();
#else
    HANDLE copy = nullptr;
    if (DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &copy, 0, FALSE, DUPLICATE_SAME_ACCESS))
      own = uint64_t(uintptr_t(copy));
#endif
  }
  g_handles[int(which)].store(own, std::memory_order_release);
}

double Me3AbCpuMs(Me3AbThread which) {
  const uint64_t handle = g_handles[int(which)].load(std::memory_order_acquire);
  if (!handle) return -1.0;
#if REX_PLATFORM_SWITCH
  u64 ticks = 0;
  if (R_FAILED(svcGetInfo(&ticks, InfoType_ThreadTickCount, Handle(handle), UINT64_MAX))) return -1.0;
  return double(armTicksToNs(ticks)) / 1e6;
#else
  FILETIME made, ended, kernel, user;
  if (!GetThreadTimes(HANDLE(uintptr_t(handle)), &made, &ended, &kernel, &user)) return -1.0;
  const auto ms = [](const FILETIME& t) { return double(uint64_t(t.dwHighDateTime) << 32 | t.dwLowDateTime) / 1e4; };
  return ms(kernel) + ms(user);
#endif
}
