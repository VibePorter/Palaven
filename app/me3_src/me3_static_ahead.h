// ME3 (2026-12-23): me3_static_ahead_check, a PC diagnostic: could another core make our static lists while UE3's render thread goes on?
// (work/me3_perf_map/static_ahead_1223.md). Right after the visible objects are known, last frame's lists of the main colour pass and the
// sunlight are made early into host memory; when the pass really runs, its patches are compared with the early ones.
#pragma once

#include <rex/ppc.h>

#include <chrono>
#include <cstdint>
#include <map>

#include "renut_engine/gpu/backend/draw_batch.h"

namespace me3_static {

struct Ahead {
  bool check = false;      // the diagnostic is on
  bool whole = false;      // lists emit every place they touch at least once
  bool early = false;      // inside an early list: no guest writes, nothing drawn
  bool broken = false;     // the early list met something for the game's code
  bool flushed = false;    // the real list was sent in more than one piece
  void (*compare)(const renut::gpu::LinkDraws& real, bool last) = nullptr;  // me3_static_helper_check: the draws about to be queued
  uint64_t evaluate_ns = 0, evaluated = 0;  // of the early lists: runs the game's code, so it stays on the render thread
};
inline Ahead g_ahead;

bool AheadLeaveState();  // me3_static_ahead_no_state: the guest device stays as if the list were empty

// The visible objects of 'view' are known, nothing of the frame is drawn yet.
void AheadMake(PPCContext& ctx, uint8_t* base, uint32_t view, uint32_t scene);
// A real list starts (which 0: main colour, 1: sunlight), its draws are ready, it ends.
void AheadList(int which, int kind, uint32_t list, uint32_t view, uint32_t visible);
void AheadCompare(const renut::gpu::LinkDraws& real);
void AheadListEnd();
// Draw by draw, all bytes set so far: how many draws differ. Both lists have the same number of draws. 'places': device offsets.
uint64_t AheadDifferent(const renut::gpu::LinkDraws& early, const renut::gpu::LinkDraws& real, std::map<uint32_t, uint64_t>& places);
// The guest time stamp of an evaluated material, put back after the early lists so that the pass evaluates it again.
void AheadKeep(uint32_t address, uint32_t value);
void AheadMark(int point);  // 0: the search starts, 1: the depth pass is done

}  // namespace me3_static
