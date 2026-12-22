// TU6: patch only the in-memory GameOver and ConversationWheel GFx films, before Scaleform reads them.
#include "me3_gameover_layout.h"
#include "me3_interrupt_colour.h"
#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/platform.h>
#include <mutex>

REXCVAR_DEFINE_BOOL(me3_gameover_switch_layout, false, "ME3",
                    "Death screen: put Resume on the right, Main Menu below, and retain Load on the left")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_interrupt_paragon_colour, false, "ME3",
                    "Conversation wheel: draw the Paragon trigger prompt with bright letters on a blue glow, like the "
                    "Renegade one, instead of one flat colour")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REX_EXTERN(__imp__sub_82B43600);  // GFx memory-file constructor (this / URL / bytes / length).
REX_HOOK_RAW(sub_82B43600) {
  static const bool enabled = REX_PLATFORM_SWITCH && REXCVAR_GET(me3_gameover_switch_layout);
  const uint32_t data = ctx.r5.u32;
  const uint32_t size = ctx.r6.u32;
  if (enabled && data && size == me3::gameover::kMovieSize && uint64_t(data) + size <= (1ull << 32)) {
    static std::mutex patch_lock;
    std::lock_guard guard(patch_lock);
    if (me3::gameover::TryPatch(base + data, size))
      REXLOG_INFO("[me3-gameover] Switch layout: Resume right, Main Menu below, Load left");
  }
  static const bool paragon = REXCVAR_GET(me3_interrupt_paragon_colour);
  if (paragon && data && size == me3::interrupt::kMovieSize && uint64_t(data) + size <= (1ull << 32)) {
    static std::mutex patch_lock;
    std::lock_guard guard(patch_lock);
    if (me3::interrupt::TryPatch(base + data, size))
      REXLOG_INFO("[me3-icons] conversation wheel: Paragon prompt in two blues");
  }
  __imp__sub_82B43600(ctx, base);
}
