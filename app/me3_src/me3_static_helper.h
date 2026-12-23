// ME3 (2026-12-23): me3_static_helper: our static lists (me3_static_prepass.cpp, me3_static_base.cpp, me3_static_light.cpp) made by a
// helper thread while UE3's render thread goes on (work/me3_perf_map/static_ahead_1223.md). Calls of UE3's render thread.
#pragma once

#include <rex/ppc.h>

#include <cstdint>

namespace me3_static {

enum HelperList { kPrepassList, kMainList, kSunList };
// The pass's own way to have the game draw a link, for what the helper leaves out.
struct HelperGame {
  void (*setup)(PPCContext& ctx, uint8_t* base, uint32_t link);
  void (*mesh)(PPCContext& ctx, uint8_t* base, uint32_t link, uint32_t mesh, uint32_t element, uint32_t pass);
  uint32_t frame;  // the stack frame it wants
};

// The visible objects of 'view' are known, nothing of the frame is drawn yet: last frame's lists go to the helper.
void HelperKick(PPCContext& ctx, uint8_t* base, uint32_t view, uint32_t scene);
// A pass reaches a list. True: the helper has it (its draws are queued, what it left out is drawn); 'drawn': anything was visible.
// False: the caller makes it, and reports each link it draws to HelperOpened.
bool HelperTake(PPCContext& ctx, uint8_t* base, int which, int kind, uint32_t list, uint32_t view, uint32_t visible, const HelperGame& game,
                bool& drawn);
void HelperOpened(uint32_t link_index);
void HelperReadsDone();                 // waits until the helper has read all visibility bits
void HelperFinish(uint8_t* base);       // the scene is drawn: waits for the helper; it touches nothing of the game's afterwards

}  // namespace me3_static
