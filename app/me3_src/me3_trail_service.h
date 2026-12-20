#pragma once
#include "me3_trail_core.h"
#include <new>

namespace me3_trail {
// All times below are milliseconds except the render thread's cumulative CPU ticks.
// External A/B always takes precedence. Keep collecting during internal no-ask
// phases so the comparison isolates the requests and keeps history warm.
struct Monitor {
  int mode = 0;
  bool automatic = false, quiet = false;
  int phase = -1;
  uint64_t deadline = 0, start_ticks = 0;
  uint32_t start_visits = 0, pairs = 0;
  double cost[2]{};
  float ratios[12]{};

  void Reset(int external, bool judge, uint64_t now) {
    mode = external;
    automatic = external == 0 && judge;
    quiet = external < 0;
    phase = -1;
    pairs = 0;
    deadline = now + 30000;
  }
  bool Asking() const {
    return !quiet && (phase < 0 || Judge::Asking(uint32_t(phase)));
  }
  // Returns true only at the end of a complete look. No usable CPU counter
  // or too little activity means no speculative work until the next trial.
  bool Sample(uint64_t now, uint64_t ticks, uint32_t visits) {
    if (!automatic || now < deadline) return false;
    if (quiet) {
      quiet = false;
      deadline = now + 1000;
      return false;
    }
    if (phase < 0) {
      pairs = 0;
    } else {
      const uint32_t n = visits - start_visits;
      const bool valid = n >= 1000 && start_ticks && ticks > start_ticks && now < deadline + 250;
      cost[Asking()] = valid ? double(ticks - start_ticks) / n : 0;
      if ((phase & 1) && cost[0] && cost[1]) ratios[pairs++] = float(cost[1] / cost[0]);
    }
    if (++phase == 24) {
      quiet = Judge::Keep(ratios, pairs, 6, 0.005) != 1;
      phase = -1;
      deadline = now + 300000;
      return true;
    }
    start_ticks = ticks;
    start_visits = visits;
    deadline = now + 500;
    return false;
  }
};

// Used only by the helper. Reconstruct in place, never on a small thread stack.
struct Consumer {
  Follower follower;
  uint32_t cursor = 0, overruns = 0;
  void Reset(const Ring& queue, uint32_t end, uint32_t ahead) {
    follower.~Follower();
    new (&follower) Follower();
    follower.ahead = ahead;
    follower.Start(queue, end);
    cursor = end;
  }

  template<class Ask>
  uint32_t Pump(const Ring& queue, uint32_t end, uint32_t budget, Ask ask) {
    // An old cursor can be indistinguishable from an empty queue modulo kSize.
    if (end - cursor > 8192) {
      ++overruns;
      Reset(queue, end, follower.ahead);
      return 0;
    }
    const uint32_t took = follower.Step(end, 1024, budget, ask);
    cursor += took;
    return took;
  }
};
}  // namespace me3_trail
