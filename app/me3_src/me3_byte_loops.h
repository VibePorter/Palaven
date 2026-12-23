#pragma once
#include <atomic>

// Mass Effect 3 - the 8-byte copies written as byte loops, in one go (me3_byte_loops, tools/me3/byte_loops.py).
namespace me3 {
inline std::atomic<bool> g_byte_loops{false};
// me3_script.cpp: 0 the original interpreter, 1 ours, 2 ours with a check (me3_script_native).
inline std::atomic<int> g_script_mode{0};
inline std::atomic<bool> g_script_timing{false};
// The cvar's value; 3 = either at random, timed.
inline void SetScriptMode(int mode) {
  g_script_timing.store(mode == 3, std::memory_order_relaxed);
  g_script_mode.store(mode == 3 ? 1 : mode, std::memory_order_relaxed);
}
}
