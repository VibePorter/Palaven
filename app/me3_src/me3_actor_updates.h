// ME3 (2026-12-24): me3_loop_prefetch with its A/B switch, refreshed once a frame (me3_actor_updates.cpp).
#pragma once
#include <atomic>
namespace me3 {
extern std::atomic<bool> g_loop_prefetch;
extern thread_local bool g_tick_loop;  // the iterator serves me3_actor_ticks.cpp: fetch what a tick reads
}
