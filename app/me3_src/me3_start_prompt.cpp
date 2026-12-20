// ME3 TU6 FBioTlkFile lookup, mapped 2026-12-16. See work/me3_start_prompt_notes_1216.md.
#include "me3_start_prompt.h"
#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <atomic>

REXCVAR_DEFINE_BOOL(me3_switch_start_prompt, false, "ME3",
                    "Replace START with + in ME3's title/start-button talk-table strings, retaining translation")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_BOOL(me3_switch_controller_label, false, "ME3",
                    "On Switch, rename the English Options page Xbox 360 Controller to Controller")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

#if REX_PLATFORM_WIN32
REXCVAR_DEFINE_BOOL(me3_pc_controller_label, false, "ME3",
                    "On Windows, rename the English Options page Xbox 360 Controller to Controller")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
#endif

REX_EXTERN(__imp__sub_824E34A0);
extern "C" bool Me3OfflineMenuTlk(uint8_t* base, uint32_t id, uint32_t out);
bool Me3LocalTickerTlk(PPCContext& ctx, uint8_t* base, uint32_t id, uint32_t out);
namespace {
uint32_t Load32(const uint8_t* base, uint32_t va) {
  uint32_t value; std::memcpy(&value,base+va,4); return __builtin_bswap32(value);
}
}
REX_HOOK_RAW(sub_824E34A0) {
  // r3 file, r4 optional cache, r5 string id, r6 FString out, r7 female.
  const uint32_t id=ctx.r5.u32 & 0x0FFFFFFF;
  const uint32_t out=ctx.r6.u32;
  __imp__sub_824E34A0(ctx,base);
  if (out && ctx.r3.u32 && Me3LocalTickerTlk(ctx,base,id,out)) return;
  if (out && ctx.r3.u32 && Me3OfflineMenuTlk(base,id,out)) return;
  if (!out || !ctx.r3.u32) return;
  static const bool start_enabled=REXCVAR_GET(me3_switch_start_prompt);
#if REX_PLATFORM_SWITCH
  static const bool controller_enabled=REXCVAR_GET(me3_switch_controller_label);
#elif REX_PLATFORM_WIN32
  static const bool controller_enabled=REXCVAR_GET(me3_pc_controller_label);
#else
  constexpr bool controller_enabled=false;
#endif
  const bool controller=controller_enabled && id==me3::prompt::kControllerLabelId;
  if (!controller && !(start_enabled && me3::prompt::IsStartString(id))) return;
  const uint32_t data=Load32(base,out);
  uint32_t units=Load32(base,out+4);
  const int32_t capacity=static_cast<int32_t>(Load32(base,out+8));
  if (!data || units>512 || capacity<0 || uint32_t(capacity)<units) return;
  if (controller ? !me3::prompt::ReplaceControllerLabel(id,base+data,units,uint32_t(capacity))
                 : !me3::prompt::ReplaceStart(base+data,units)) return;
  const uint32_t be=__builtin_bswap32(units);
  std::memcpy(base+out+4,&be,4);
  static std::atomic_flag controller_note=ATOMIC_FLAG_INIT;
  static std::atomic<unsigned> start_notes{0};
  if (controller ? !controller_note.test_and_set(std::memory_order_relaxed)
                 : start_notes.fetch_add(1,std::memory_order_relaxed)<8)
    REXLOG_INFO("[me3-prompt] TLK {}: {}", id,
                controller ? "Xbox 360 Controller -> Controller" : "START -> + (translation retained)");
}
