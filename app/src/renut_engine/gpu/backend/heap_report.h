#pragma once

#include <cstdint>

namespace renut::gpu::heap_report {

// Reports are numbered from zero. Never evaluate a remainder with a disabled cadence.
constexpr bool ShouldWalk(uint64_t report, int32_t every) {
  return every > 0 && report % uint32_t(every) == 0;
}

// sbrk returns (void*)-1 on failure. Only subtract addresses in the fixed heap.
constexpr bool ValidBreak(uintptr_t start, uintptr_t top, uintptr_t end) {
  return start && start < end && top != UINTPTR_MAX && start <= top && top <= end;
}

}  // namespace renut::gpu::heap_report
