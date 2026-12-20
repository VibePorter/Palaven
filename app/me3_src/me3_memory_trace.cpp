#include "me3_trace_writer.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/system/xthread.h>
#include <rex/ui/keybinds.h>

REXCVAR_DEFINE_BOOL(me3_memory_trace, false, "ME3/Profiling", "Arm F8 guest memory traces for offline replay")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace me3trace {
std::atomic<bool> enabled{false};
static std::atomic<bool> requested{false};
static bool armed = false;
static Writer writer;

void emit(const char* file, uint32_t line, uint32_t ea, uint32_t value, uint32_t kind) {
  // Guest entry is stable even if UE3 changes the thread's display name.
  using rex::system::XThread;
  thread_local XThread* last = nullptr;
  thread_local char label[32] = "host";
  thread_local uint32_t id = 0;
  auto* t = XThread::IsInThread() ? XThread::GetCurrentThread() : nullptr;
  if (t != last) {
    last = t;
    id = t ? t->thread_id() : 0;
    if (t) std::snprintf(label, sizeof(label), "X%08X (%08X)", t->creation_params()->start_address, t->handle());
    else std::snprintf(label, sizeof(label), "host");
  }
  writer.record(file, line, ea, value, kind, id, label);
}
}  // namespace me3trace

void Me3TraceSetup() {
  using namespace me3trace;
  armed = REXCVAR_GET(me3_memory_trace);
  if (!armed) return;
  rex::ui::RegisterBind("bind_me3_memory_trace", "F8", "Record a bounded guest memory trace", [] {
    if (!enabled.load()) requested.store(true);
  });
  REXLOG_INFO("[me3-trace] armed, F8 starts one capture at the next swap");
}

void Me3TraceFrame() {
  using namespace me3trace;
  if (!armed) return;
  if (enabled.load() && !writer.active()) {
    enabled.store(false);
    writer.stop();
    REXLOG_INFO("[me3-trace] {} blocks={} status={}", writer.failed() ? "failed" : "complete",
                writer.blocks_written(), writer.status());
  }
  if (!requested.exchange(false) || enabled.load()) return;
  static const auto session = std::filesystem::path("logs") /
      ("trace_" + std::to_string(std::chrono::system_clock::now().time_since_epoch().count()));
  if (!writer.start(session)) {
    REXLOG_ERROR("[me3-trace] start failed {}", writer.status());
    return;
  }
  REXLOG_INFO("[me3-trace] recording {}", writer.current_path().generic_string());
  enabled.store(true);
}
