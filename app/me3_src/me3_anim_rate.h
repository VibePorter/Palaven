// Mass Effect 3 - characters nobody sees are animated every other frame (me3_anim_rate.cpp).
#pragma once
#include <rex/ppc.h>
#include <cstdint>

namespace me3 {
// Behind the hook of sub_82856080 in me3_tick_census.cpp.
void SkeletalMeshTick(PPCContext& ctx, uint8_t* base);
}  // namespace me3
