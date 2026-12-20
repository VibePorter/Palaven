// ME3 TU6 render-only memory trail. Compiled only for ME3_MEMORY_TRAIL builds.
#include "me3_trail_service.h"
#include <algorithm>
#include <mutex>
#include <rex/cvar.h>
#include <rex/logging.h>
#include <switch.h>

REXCVAR_DEFINE_BOOL(me3_memory_trail, false, "ME3", "Enable the TU6 rendering thread memory trail")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_memory_trail_judge, true, "ME3", "Suspend unproductive prefetching outside A/B 205")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(me3_memory_trail_ahead, 1500, "ME3", "Lookahead in render trail entries (64-4096)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(me3_memory_trail_budget, 256, "ME3", "Maximum L2 hints per helper wake (1-512)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace banjo::renut_gpu {
int MemoryTrailMode();
void NameHostThread(const char*);
}

namespace me3_trail {
constinit Ring ring;
namespace {
std::mutex lifecycle;
Thread helper{};
bool running = false, closing = false;
std::atomic<bool> stop{false};
Consumer consumer;
Handle render;
const void* active;
uintptr_t guest_base;
uint32_t ahead, budget;
bool judge;

uint64_t Cpu(Handle handle) {
  u64 ticks = 0;
  return R_SUCCEEDED(svcGetInfo(&ticks, InfoType_ThreadTickCount, handle, UINT64_MAX)) ? ticks : 0;
}

void Work(void*) {
  banjo::renut_gpu::NameHostThread("ME3 trail");
  const uint64_t freq = armGetSystemTickFreq();
  const uint64_t start = armGetSystemTick();
  uint64_t check = 0, report = 10000, previous = start, requests = 0, visits = 0;
  uint64_t cpu = Cpu(threadGetCurHandle());
  Monitor monitor;
  monitor.Reset(banjo::renut_gpu::MemoryTrailMode(), judge, 0);
  bool enabled = false;
  consumer.overruns = 0;
  while (!stop.load(std::memory_order_acquire)) {
    const uint64_t began = armGetSystemTick();
    const uint64_t now = (began - start) * 1000 / freq;
    const uint32_t end = ring.published.load(std::memory_order_acquire);
    if (now >= check) {
      check = now + 2;
      const int mode = banjo::renut_gpu::MemoryTrailMode();
      if (mode != monitor.mode) monitor.Reset(mode, judge, now);
      if (monitor.automatic && now >= monitor.deadline && monitor.Sample(now, Cpu(render), end)) {
        REXLOG_INFO("[me3-trail] judged pairs={} CPU/visit change={:.2f}% quiet={}",
                    monitor.pairs, 100.0 * (Judge::Median(monitor.ratios, monitor.pairs) - 1), monitor.quiet);
      }
      if (enabled != !monitor.quiet) {
        enabled = !monitor.quiet;
        if (enabled) consumer.Reset(ring, end, ahead);
        ring.owner.store(enabled ? active : nullptr, std::memory_order_release);
        REXLOG_INFO("[me3-trail] writing={} external={} judge={}", enabled, mode, monitor.automatic);
      }
      if (now >= report) {
        const uint64_t ticks = Cpu(threadGetCurHandle());
        const double share = cpu && ticks >= cpu ? 100.0 * (ticks - cpu) / (began - previous) : -1;
        REXLOG_INFO("[me3-trail] visits={} requests={} overruns={} helper={:.1f}% core",
                    visits, requests, consumer.overruns, share);
        previous = began;
        cpu = ticks;
        report = now + 10000;
        visits = requests = 0;
      }
    }
    if (!enabled) {
      svcSleepThread(monitor.automatic ? 20000000 : 2000000);
      continue;
    }
    const bool ask = monitor.Asking();
    const auto took = consumer.Pump(ring, end, budget, [&](uint32_t line) {
      if (!ask) return;
      // Horizon's REX_RAW_ADDR is base + u32(ea), including the physical view.
      // Issue only a cache hint. Never read or translate a guessed address.
      const uintptr_t address = guest_base + (line << 6);
      __asm__ __volatile__("prfm pldl2keep, [%0]" : : "r"(address));
      ++requests;
    });
    visits += took;
    // At most one bounded batch per wake. Pace to roughly 25% of a core
    // under load. Cap an anomalous sleep after preemption to allow shutdown.
    const uint64_t elapsed = std::min<uint64_t>(armGetSystemTick() - began, freq / 100);
    svcSleepThread(std::max<uint64_t>(took ? 100000 : 400000, elapsed * 3000000000ULL / freq));
  }
  ring.owner.store(nullptr, std::memory_order_release);
}

void StopLocked() {
  if (!running) return;
  stop.store(true, std::memory_order_release);
  // A cancelled wait does not mean the thread has exited.
  Result rc;
  do {
    rc = threadWaitForExit(&helper);
  } while (R_VALUE(rc) == KERNELRESULT(Cancelled));
  if (R_FAILED(rc)) {
    REXLOG_WARN("[me3-trail] helper join failed, disabling restart");
    closing = true;
    return;
  }
  threadClose(&helper);
  running = false;
}
}  // namespace

RenderScope::RenderScope(const void* context, const uint8_t* base) {
  if (!REXCVAR_GET(me3_memory_trail)) return;
  std::lock_guard lock(lifecycle);
  if (closing || running) return;
  active = context;
  guest_base = reinterpret_cast<uintptr_t>(base);
  render = threadGetCurHandle();
  ahead = std::clamp(int(REXCVAR_GET(me3_memory_trail_ahead)), 64, 4096);
  budget = std::clamp(int(REXCVAR_GET(me3_memory_trail_budget)), 1, 512);
  judge = REXCVAR_GET(me3_memory_trail_judge);
  stop.store(false, std::memory_order_release);
  if (R_FAILED(threadCreate(&helper, Work, nullptr, nullptr, 0x10000, 0x3B, -2))) {
    REXLOG_WARN("[me3-trail] helper creation failed, disabled");
    return;
  }
  u64 mask = 0;
  if (R_SUCCEEDED(svcGetInfo(&mask, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0)) && (mask & 7))
    svcSetThreadCoreMask(helper.handle, -1, mask & 7);
  if (R_FAILED(threadStart(&helper))) {
    threadClose(&helper);
    REXLOG_WARN("[me3-trail] helper start failed, disabled");
    return;
  }
  started = running = true;
  REXLOG_INFO("[me3-trail] sub_825C42B8 sites=226 ahead={} budget={} judge={}", ahead, budget, judge);
}
RenderScope::~RenderScope() {
  if (!started) return;
  std::lock_guard lock(lifecycle);
  StopLocked();
}
void Shutdown() {
  std::lock_guard lock(lifecycle);
  closing = true;
  StopLocked();
}
}  // namespace me3_trail
