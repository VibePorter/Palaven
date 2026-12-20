#include "renut_engine/gpu/backend/heap_report.h"
#include <cassert>
#include <climits>
using namespace renut::gpu::heap_report;

int main() {
  for (uint64_t i = 0; i < 10000; ++i) {
    assert(!ShouldWalk(i, 0) && !ShouldWalk(i, -1) && !ShouldWalk(i, INT32_MIN));
    assert(ShouldWalk(i, 1));
    assert(ShouldWalk(i, 3) == (i % 3 == 0));
    assert(ShouldWalk(i, INT32_MAX) == (i == 0));
  }
  constexpr uintptr_t a = 0x200000000, b = a + 0xc0000000;
  static_assert(ValidBreak(a, a, b) && ValidBreak(a, b, b) && ValidBreak(a, a + 1, b));
  static_assert(!ValidBreak(a, a - 1, b) && !ValidBreak(a, b + 1, b));
  static_assert(!ValidBreak(a, UINTPTR_MAX, UINTPTR_MAX) && !ValidBreak(0, 0, b));
  static_assert(!ValidBreak(a, 0, b) && !ValidBreak(a, a, a) && !ValidBreak(b, b, a));
}
