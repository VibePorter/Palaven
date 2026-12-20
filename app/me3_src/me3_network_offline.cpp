// ME3 TU6 offline UI cancellation. Mapping and limitations:
// work/me3_network_bypass_notes_1215.md (2026-12-16).
// UI.Connect's caller has already disabled menu input. Run the game's own
// SetState(4) + CloseEANetworking events after the enclosing ProcessEvent,
// because TravelToMainMenu.BeginState enters BlazeLoginFlow AFTER Connect.
#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>

#include <atomic>
#include <cstdint>
#include <cstring>

REXCVAR_DEFINE_BOOL(me3_offline_ui_cancel, false, "ME3",
                    "Cancel ME3 EA UI login after the current script event; retain local profile/save/DLC checks")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REX_EXTERN(__imp__sub_8249DE50);  // UObject::ProcessEvent (UI vtable +0x114).
REX_EXTERN(__imp__sub_82DF08E0);  // UI::Connect (UI vtable +0x168), this, BYTE mode.
REX_EXTERN(__imp__sub_82DF4D08);  // UI interface +0x68: SetState(BYTE), this = object+0x64.
REX_EXTERN(__imp__sub_82DF4C80);  // UI interface +0x64: CloseEANetworking(), same this.

namespace {
constexpr uint32_t kUiVtable = 0x823D42C0;
struct DeferredCancel {
  unsigned depth = 0;
  uint32_t ui = 0;
  uint32_t mode = 0;
  bool draining = false;
};
thread_local DeferredCancel deferred;

bool Enabled() {
  static const bool enabled = REXCVAR_GET(me3_offline_ui_cancel);
  return enabled;
}
uint32_t Load32(const uint8_t* base, uint32_t address) {
  uint32_t value;
  std::memcpy(&value, base + address, sizeof(value));
  return __builtin_bswap32(value);
}
struct EventScope {
  EventScope() { ++deferred.depth; }
  ~EventScope() { --deferred.depth; }
};
struct DrainScope {
  DrainScope() { deferred.draining = true; }
  ~DrainScope() { deferred.draining = false; }
};
bool Note(std::atomic<unsigned>& count) {
  return count.fetch_add(1, std::memory_order_relaxed) < 8;
}
}  // namespace

REX_HOOK_RAW(sub_8249DE50) {
  if (!Enabled()) {
    __imp__sub_8249DE50(ctx, base);
    return;
  }
  static std::atomic_flag seen = ATOMIC_FLAG_INIT;
  if (!seen.test_and_set(std::memory_order_relaxed))
    REXLOG_INFO("[me3-offline] ProcessEvent scope active; UI cancellation enabled");
  {
    EventScope scope;
    try {
      __imp__sub_8249DE50(ctx, base);
    } catch (...) {
      deferred.ui = 0;
      throw;
    }
  }
  if (deferred.depth || deferred.draining || !deferred.ui) return;
  const uint32_t ui = deferred.ui;
  const uint32_t mode = deferred.mode;
  deferred.ui = 0;  // Clear before callbacks: they re-enter ProcessEvent.
  static std::atomic<unsigned> notes{0};
  if (Load32(base, ui) != kUiVtable) {
    if (Note(notes)) REXLOG_WARN("[me3-offline] queued UI changed before cancellation; callbacks skipped");
    return;
  }
  DrainScope drain;
  // Isolate registers and reserve a guest caller frame for these side calls.
  rex::CallFrame call(ctx);
  call.ctx.r1.u32 -= 0x70;
  call.ctx.r3.u64 = ui + 0x64;
  call.ctx.r4.u64 = 4;  // Disconnected. Never report authenticated/connected.
  __imp__sub_82DF4D08(call.ctx, base);
  call.ctx.r3.u64 = ui + 0x64;
  __imp__sub_82DF4C80(call.ctx, base);
  if (Note(notes))
    REXLOG_INFO("[me3-offline] UI login canceled: mode={} state=4; close callback dispatched", mode);
}

REX_HOOK_RAW(sub_82DF08E0) {
  if (!Enabled()) {
    __imp__sub_82DF08E0(ctx, base);
    return;
  }
  const uint32_t ui = ctx.r3.u32;
  if (!ui || Load32(base, ui) != kUiVtable || !deferred.depth || deferred.draining ||
      (deferred.ui && deferred.ui != ui)) {
    static std::atomic<unsigned> notes{0};
    if (Note(notes))
      REXLOG_WARN("[me3-offline] UI.Connect outside supported event scope; using original login");
    __imp__sub_82DF08E0(ctx, base);
    return;
  }
  deferred.ui = ui;
  deferred.mode = ctx.r4.u32 & 0xFF;
  static std::atomic<unsigned> notes{0};
  if (Note(notes))
    REXLOG_INFO("[me3-offline] UI login deferred for cancellation: mode={} event_depth={}",
                deferred.mode, deferred.depth);
  // Native void method: the exec wrapper already consumed its parameter list.
}
