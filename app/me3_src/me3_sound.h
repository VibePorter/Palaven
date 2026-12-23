#pragma once
#include <atomic>

// me3_sound.cpp: Wwise's hot loops. 0 the game's own, 1 ours, 2 ours with a check against the game's (me3_sound_native).
namespace me3 {
inline std::atomic<int> g_sound_mode{0};
}
