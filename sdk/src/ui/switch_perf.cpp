/**
 * @file        switch_perf.cpp
 * @brief       Performance measurement on the console, without a debugger
 *
 * The first boot that reached the title screen ran at 5-10 fps, with two cores at 97% and the
 * GPU at 99.7% according to the Horizon OC monitor. That does not tell what to optimize: it takes
 * knowing which thread spends the CPU and in which function. Horizon has no perf and no debugger
 * on a retail console, so it is measured from inside. Every 10 s a report is appended to
 * <NRO folder>/logs/rex/rex_profile.log:
 *
 *  - Game FPS: guest presents (IssueSwap).
 *  - Faults per second by type: each one costs an exception, or two with the resume through the
 *    kernel.
 *  - Exact CPU of each thread: the kernel keeps each thread's CPU time (svcGetInfo with
 *    InfoType_ThreadTickCount, 13.0.0+), with its priority, its preferred core and its core mask.
 *  - Where it is spent: sampling at 1 kHz. A high-priority thread pauses a busy thread
 *    (svcSetThreadActivity), reads its pc, its lr and its stack through the x29 chain
 *    (svcGetThreadContext3) and resumes it. The stacks also tell what a thread stopped in the
 *    kernel is waiting for. Addresses come out as image+0x...; they are translated with addr2line
 *    on the ELF.
 *
 * Threads: by wrapping libnx's threadCreate and threadClose (--wrap in rexglue_switch.cmake). Every
 * thread goes through there, pthread ones included, so Mesa's and the SDK's show up too. The name
 * comes from pthread_setname_np (switch_libc_supplement.c).
 *
 * libnx calls: also with --wrap, the calls that cost IPC or walk memory are counted, along with the
 * time the calling thread spends inside: fences (zero-timeout queries and waits), submission
 * kickoffs, new NvMaps (with and without CPU cache), GPU addresses and mappings, armDCacheClean, the
 * window queue and svcSleepThread. Every fence query is at least one ioctl even when the GPU has
 * already finished (see docs/platform-notes.md), so the count per second is needed before changing
 * anything.
 *
 * Careful with the pause: while a thread is paused nothing is done that could take a lock (no
 * malloc, no stdio): if the paused thread held it, this one would wait forever. Between pause and
 * resume there are only system calls. If pausing fails (for example because the SDK had already
 * suspended the thread) it is left alone: resuming it would break that suspension.
 *
 * Two threads (ME3, 2026-12-24). The sampler (0x2A, above the game) only takes samples; everything that formats text or
 * writes to the card is done by the writer, at the lowest priority the system accepts. Until then the sampler did both on
 * core 0, where UE3's render thread runs: writing rex_stacks.log took ~0.7 s of that core at once, every minute.
 *
 * It goes in the executable (rexglue_switch_startup): the SDK calls RexSwitchPerfCount from
 * libraries, and the wrappers have to be defined before libnx.a enters the link.
 */

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include <switch.h>

#include "rex/ui/switch_apm.h"
#include "rex/ui/switch_saltynx.h"
#include "rex/ui/switch_sysclk.h"
#include "switch_long_frames.h"

#include <string_view>

// The cvar registry, by name only (rex/cvar.h needs include paths this file is not built with).
namespace rex::cvar {
std::string GetFlagByName(std::string_view name);
enum class Source;  // rex/cvar.h: kDefault (0) = the compiled default, then config, environment, command line, runtime
Source GetFlagSource(std::string_view name);
}

extern "C" {
void _start(void);
/* me2-nx-deko (2026-11-06): guest_memory_switch.cpp, the TLB test of renut-nx (switch_tlb_test_s). */
void RexGmLatencyTest(void (*emit)(const char*));
/* rexglue log folder, ending in '/' (switch_crash_hooks.c), and its creation (only when something is written). */
const char* RexSwitchLogDir(void);
void RexSwitchEnsureLogDir(void);
/*
 * From the guest memory core (guest_memory_switch.cpp): how much backing is
 * committed and how much is mapped in total, counting the 360 mirrors.
 */
size_t RexGmCommittedBytes(void);
size_t RexGmMappedBytes(void);
/* 0 = untested, 1 = permissions (watched pages readable), 2 = unmapping. */
int RexGmProtectionMode(void);
/* ME3 (2026-12-23): refused maps of game memory (switch_map_fallback); false if there were none. */
bool RexGmFallbackReport(char* out, size_t size);
Result __real_threadCreate(Thread* t, ThreadFunc entry, void* arg, void* stack_mem,
                           size_t stack_sz, int prio, int cpuid);
Result __real_threadClose(Thread* t);
void RexSwitchPerfSetThreadName(u32 handle, const char* name);  // below
Result __real_nvFenceWait(NvFence* f, s32 timeout_us);
Result __real_nvGpuChannelKickoff(NvGpuChannel* c);
Result __real_nvGpuChannelAppendEntry(NvGpuChannel* c, iova_t start, size_t num_cmds, u32 flags, u32 flush_threshold);
Result __real_nvMapCreate(NvMap* m, void* cpu_addr, u32 size, u32 align, NvKind kind, bool is_cpu_cacheable);
Result __real_nvAddressSpaceAllocFixed(NvAddressSpace* a, bool sparse, u64 size, iova_t iova);
Result __real_nvioctlNvhostAsGpu_MapBufferEx(u32 fd, u32 flags, u32 kind, u32 nvmap_handle, u32 page_size,
                                             u64 buffer_offset, u64 mapping_size, u64 input_offset, u64* offset);
void __real_armDCacheClean(void* addr, size_t size);
Result __real_nwindowQueueBuffer(NWindow* nw, s32 slot, const NvMultiFence* fence);
Result __real_bqDequeueBuffer(Binder* b, bool async, u32 width, u32 height, s32 format, u32 usage, s32* buf,
                              NvMultiFence* fence);
void __real_svcSleepThread(s64 nano);
}

namespace {

constexpr size_t kMaxThreads = 160;
constexpr u64 kSampleIntervalNs = 1000000ULL;  // 1 ms
constexpr u64 kSecondNs = 1000000000ULL;      // tick for the console overlays

/* internal resolution published to the overlays. The game sets it when choosing the video mode. */
std::atomic<uint32_t> g_resolution{(1280u << 16) | 720u};
constexpr u64 kPassiveIntervalNs = 100000000ULL;  // 100 ms, without pausing threads
// Next to the rexglue logs, in <NRO folder>/logs/rex/.
std::string StackFlagPath() {
  return std::string(RexSwitchLogDir()) + "stacks_profile.flag";
}
constexpr u64 kReportSeconds = 10;
/*
 * Let the game start first. This only delays stack sampling and the first report, which read the
 * SD and pause threads. The console overlays (FPS and resolution) are published from second zero:
 * see the warm-up loop in ProfilerMain.
 */
constexpr u64 kStartDelayNs = 8000000000ULL;
// me2-nx-deko (2026-11-01): 1 << 15 with 24-frame stacks (about the memory of 1 << 16 with 10): two focused threads at
// 1 kHz are 20,000 samples in a 10 s report.
constexpr size_t kMaxSamples = 1 << 15;
constexpr size_t kMaxEventSamples = 1 << 14;  // without the constant sampling: one freeze or long frame
using rex::ui::long_frames::kFrames;
using rex::ui::long_frames::Sample;
// 0-32 renderer/audio counters (see RexSwitchPerfAdd); 40-55 host-runtime overhead (include/rex/sys_counters.h).
constexpr unsigned kCounterCount = 64;
// In <NRO folder>/logs/rex/ (switch_crash_hooks.c computes it at startup).
std::string ReportPath() {
  return std::string(RexSwitchLogDir()) + "rex_profile.log";
}

struct Slot {
  std::atomic<u32> handle{0};
  char name[32]{};
  // Only the writer touches these:
  u32 seen = 0;
  u64 last_ticks = 0;
  double cpu = 0.0;
  // Set by the writer (Report), read by the sampler:
  std::atomic<bool> busy{true};
  std::atomic<bool> focus{false};  // me2-nx-deko (2026-10-31): among the switch_profile_stacks_top busiest threads
  std::atomic<bool> watch{false};  // ME3 (2026-12-24): sampled at every tick of a long frame, its CPU time followed
  // Only the sampler: the thread's CPU time when the frame began, and whose it is.
  u64 frame_ticks = 0;
  u32 frame_handle = 0;
};
Slot g_slots[kMaxThreads];
int g_stacks_top = 0;  // switch_profile_stacks_top, read once at the start of sampling
// me2-nx-deko (2026-11-07): switch_profile_stacks_always, name substrings of threads always in the focus set (a thread
// that stalls by waiting uses no CPU and never made the busiest list), and how many threads the set holds.
std::vector<std::string> g_stacks_always;
std::atomic<size_t> g_focus_count{0};
// Exclusive core for the hottest guest thread (the game's main thread): -1 = off. See ApplyExclusiveCore.
std::atomic<int> g_exclusive_core{-1};
std::atomic<bool> g_light_core{false};
std::atomic<bool> g_core_render{false};

/*
 * Long frame windows. The renderer calls RexSwitchPerfHitch with the interval of every frame over
 * 45 ms; the report separates the samples taken inside those intervals and says what each thread was
 * doing right then (section "during the hitches"). Only works with stacks_profile.flag.
 */
constexpr size_t kMaxHitches = 256;
constexpr size_t kWatched = 8;  // threads followed in a long frame (switch_profile_long_frame_ms)
struct WindowHitch {
  u64 start;
  u64 end;
};
WindowHitch g_hitches[kMaxHitches];
std::atomic<u32> g_num_hitches{0};
// me2-nx-deko (2026-10-31): the intervals of UE3's garbage collections (RexSwitchPerfGc), reported apart ("during
// the garbage collections") so the time inside the collector can be split by function.
WindowHitch g_gcs[kMaxHitches];
std::atomic<u32> g_num_gcs{0};
// The sampler's buffer. With the constant sampling there are two: at a report the full one goes to the writer.
Sample* g_samples = nullptr;
size_t g_sample_count = 0, g_sample_max = 0;
// Handed over at a report; the writer clears g_report_pending when it is done with it.
Sample* g_report_samples = nullptr;
size_t g_report_count = 0;
std::atomic<bool> g_report_pending{false};
// The present time of the last frame (armGetSystemTick), stored before counter 0 goes up.
std::atomic<u64> g_present_tick{0};

std::atomic<u64> g_counters[kCounterCount];

/*
 * Wrapped libnx calls (see the file header): how many, how much time inside and, where it makes
 * sense, how many bytes. They are constant-initialized, so they are valid even if someone calls
 * before the constructors.
 */
enum : unsigned {
  kFenceQuery,     // nvFenceWait with wait 0
  kFenceWait,       // nvFenceWait with wait
  kKickoff,           // nvGpuChannelKickoff
  kNvMapCached,     // nvMapCreate with CPU cache
  kNvMapNoCache,     // nvMapCreate without CPU cache
  kReserveAddress,  // nvAddressSpaceAllocFixed
  kMappingGpu,          // nvioctlNvhostAsGpu_MapBufferEx
  kCacheClean,        // armDCacheClean
  kQueueBuffer,       // nwindowQueueBuffer
  kDequeueBuffer,     // bqDequeueBuffer
  kSleep0,            // svcSleepThread(0)
  kSleepYield,        // svcSleepThread(-1 o -2)
  kSleepShort,        // up to 1 ms
  kSleepLong,        // over 1 ms
  kCallsCount,
};
struct Calls {
  std::atomic<u64> n{0};
  std::atomic<u64> ticks{0};
  std::atomic<u64> bytes{0};
};
Calls g_calls[kCallsCount];

inline void Note(unsigned id, u64 from, u64 bytes = 0) {
  const u64 ticks = armGetSystemTick() - from;
  Calls& l = g_calls[id];
  l.n.fetch_add(1, std::memory_order_relaxed);
  l.ticks.fetch_add(ticks, std::memory_order_relaxed);
  if (bytes) {
    l.bytes.fetch_add(bytes, std::memory_order_relaxed);
  }
}

/*
 * Automatic A/B tests. Each report (10 s) removes one part of the GPU work: those commands (draw or
 * dispatch) stop being recorded, but everything else stays the same, so the state does not break.
 * The image looks wrong while the mode lasts; that is expected. If with "nothing" it is just as
 * slow, the cost is not in the work but in something fixed (submissions, driver).
 */
struct Mode {
  u32 mask;
  const char* name;
};
constexpr Mode kModes[] = {
    {0, "normal"},
    {1, "no draws"},
    {2, "no transfers"},
    {4, "no resolves"},
    {8, "no texture loads"},
    {16, "no presentation effect"},
    {32, "no tile dispatch"},
    {63, "nothing"},
};
constexpr size_t kModeCount = sizeof(kModes) / sizeof(kModes[0]);

/*
 * A/B tests, started by hand
 *
 * They used to be enabled with this constant and rotate on their own from startup. That is no good:
 * the game takes a while to reach a race, and on the way it spent its time in modes with drawing
 * turned off. Once they were left on by mistake and the game did not even reach the title screen.
 *
 * Now the player starts the rotation with L+R+ZL from inside the race, which is the only place where
 * the measurement is useful. From then on it removes one part of the GPU work per report, goes once
 * through the eight modes and returns to "normal".
 *
 * How to read it. If with "nothing" the game is just as slow, the cost is not in the GPU work but
 * in something fixed: submissions, the driver, or the guest itself. If FPS shoots up, the mode where
 * it rises most points to the culprit.
 */
std::atomic<bool> g_ab_active{false};
std::atomic<u32> g_skip_mask{0};

extern "C" void RexSwitchPerfToggleAb(void) {
  const bool new_value = !g_ab_active.load(std::memory_order_relaxed);
  g_ab_active.store(new_value, std::memory_order_relaxed);
  if (!new_value) {
    g_skip_mask.store(0, std::memory_order_relaxed);
  }
}

/*
 * Horizon limits how much memory a process may map (LimitableResource_Memory). Our
 * guest memory model maps each chunk several times (the shadow and once per 360
 * view), so that limit is the real ceiling, not free memory. When it runs out,
 * even committing 4 KB fails with 2001-0103 (resource exhausted).
 */
void LimitOfMapping(u64* used_mb, u64* cap_mb, u64* process_mb, u64* total_mb) {
  *used_mb = *cap_mb = *process_mb = *total_mb = 0;
  u64 v = 0;
  if (R_SUCCEEDED(svcGetInfo(&v, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0))) {
    *process_mb = v >> 20;
  }
  if (R_SUCCEEDED(svcGetInfo(&v, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0))) {
    *total_mb = v >> 20;
  }
  Handle reslimit = INVALID_HANDLE;
  if (R_FAILED(svcGetInfo(&v, InfoType_ResourceLimit, CUR_PROCESS_HANDLE, 0))) {
    return;
  }
  reslimit = static_cast<Handle>(v);
  s64 actual = 0, cap = 0;
  if (R_SUCCEEDED(svcGetResourceLimitCurrentValue(&actual, reslimit, LimitableResource_Memory))) {
    *used_mb = static_cast<u64>(actual) >> 20;
  }
  if (R_SUCCEEDED(svcGetResourceLimitLimitValue(&cap, reslimit, LimitableResource_Memory))) {
    *cap_mb = static_cast<u64>(cap) >> 20;
  }
  svcCloseHandle(reslimit);
}

u64 g_base = 0, g_text_lo = 0, g_text_hi = 0;
Thread g_thread;

void Register(Handle h) {
  if (!h) {
    return;
  }
  for (auto& s : g_slots) {
    u32 expected = 0;
    if (s.handle.compare_exchange_strong(expected, h)) {
      s.name[0] = 0;
      return;
    }
  }
}

void Unregister(Handle h) {
  if (!h) {
    return;
  }
  for (auto& s : g_slots) {
    u32 expected = h;
    if (s.handle.compare_exchange_strong(expected, 0)) {
      return;
    }
  }
}

bool InText(u64 addr) { return addr >= g_text_lo && addr < g_text_hi; }

void PrintAddr(FILE* f, u64 addr) {
  if (InText(addr)) {
    std::fprintf(f, "image+0x%" PRIx64, addr - g_base);
  } else {
    std::fprintf(f, "0x%016" PRIx64, addr);
  }
}

/*
 * Is the pc right after a system call? Then the thread is waiting in the kernel,
 * not using CPU.
 */
bool AfterSvc(u64 pc) {
  if (!InText(pc) || pc < g_text_lo + 4) {
    return false;
  }
  // A thread blocked in the kernel reports either the svc itself or the instruction after it as its pc
  // (on this firmware the svc itself: every thread showed 0 % in the kernel with only the pc - 4 check).
  auto is_svc = [](u32 insn) { return (insn & 0xFFE0001Fu) == 0xD4000001u; };
  return is_svc(*reinterpret_cast<const u32*>(pc - 4)) ||
         (InText(pc + 4) && is_svc(*reinterpret_cast<const u32*>(pc)));
}

// The writer lets the game in: when the system gave it no priority below the game's (0x3B), half a millisecond of work is
// followed by a millisecond of sleep.
bool g_writer_polite = false;
void Breathe() {
  if (!g_writer_polite) return;
  static u64 since = 0;  // the writer only
  const u64 now = armGetSystemTick();
  if (now - since < armGetSystemTickFreq() / 2000) return;
  __real_svcSleepThread(1000000);
  since = armGetSystemTick();
}

struct Count {
  u64 addr;
  u32 n;
};

std::vector<Count> Histogram(std::vector<u64>& addrs) {
  std::sort(addrs.begin(), addrs.end());
  std::vector<Count> out;
  for (u64 a : addrs) {
    if (out.empty() || out.back().addr != a) {
      out.push_back({a, 1});
    } else {
      ++out.back().n;
    }
  }
  std::sort(out.begin(), out.end(), [](const Count& x, const Count& y) { return x.n > y.n; });
  return out;
}

/*
 * Exclusive core (RexSwitchPerfExclusiveCore): once the hottest guest thread ("XThread...", the game's main
 * thread in gameplay) uses more than 60 % of a core, it is pinned to core K alone and every other registered
 * thread loses core K from its mask (threads pinned to K alone are left alone). Re-applied at every report
 * so that threads created later move off K too. Same work, different placement: the main thread no longer
 * shares its core with the ring thread and the C20 worker, which run at a higher priority (0x2C < 0x3B).
 */
// ME2 (2026-10-26): guest threads are "XThread<host id>" or, named by entry point, "X<8 hex digits>".
bool IsGuestThreadName(const char* name) {
  if (std::strncmp(name, "XThread", 7) == 0) return true;
  if (name[0] != 'X') return false;
  for (int i = 1; i <= 8; ++i)
    if (!std::isxdigit(static_cast<unsigned char>(name[i]))) return false;
  return true;
}

void ApplyExclusiveCore(FILE* f, const std::vector<size_t>& order) {
  static u32 pinned = 0;
  const int k = g_exclusive_core.load(std::memory_order_relaxed);
  if (k < 0 || k > 2) return;
  const u64 bit = 1ull << k;
  if (!pinned) {
    for (size_t i : order) {
      const Slot& s = g_slots[i];
      if (!IsGuestThreadName(s.name)) continue;
      if (s.cpu < 60.0) break;
      if (R_SUCCEEDED(svcSetThreadCoreMask(s.handle.load(), k, bit))) {
        pinned = s.handle.load();
        std::fprintf(f, "-- exclusive core %d for \"%s\" (CPU %.1f%%)\n", k, s.name, s.cpu);
      }
      break;
    }
    if (!pinned) return;
  }
  // 20 + K: also raise the second-hottest guest thread (UE3's render thread, the main thread's critical
  // path since C45) above the ring thread and the C20 worker (0x2C), which preempted it on cores 0-1.
  static u32 raised = 0;
  if (g_core_render.load(std::memory_order_relaxed) && !raised) {
    for (size_t i : order) {
      const Slot& s = g_slots[i];
      if (s.handle.load() == pinned || !IsGuestThreadName(s.name)) continue;
      if (s.cpu < 35.0) break;
      if (R_SUCCEEDED(svcSetThreadPriority(s.handle.load(), 0x2B))) {
        raised = s.handle.load();
        std::fprintf(f, "-- priority 0x2B for \"%s\" (CPU %.1f%%)\n", s.name, s.cpu);
      }
      break;
    }
  }
  const bool light = g_light_core.load(std::memory_order_relaxed);
  for (size_t i = 0; i < kMaxThreads; ++i) {
    const u32 h = g_slots[i].handle.load();
    if (!h || h == pinned) continue;
    s32 preferred = -1;
    u64 mask = 0;
    if (R_FAILED(svcGetThreadCoreMask(&preferred, &mask, h))) continue;
    // Light guest threads (audio, streaming: under 35 % of a core) may use the main thread's spare time on K,
    // which leaves cores 0-1 to the ring and render threads. Same priority as the main thread (0x3B): they
    // only run on K while it waits.
    if (light && std::strncmp(g_slots[i].name, "XThread", 7) == 0 && g_slots[i].cpu < 35.0) {
      if (mask == 0x6 || mask == 0x5 || mask == 0x3) svcSetThreadCoreMask(h, -3, mask | bit);
      continue;
    }
    if (!(mask & bit) || mask == bit) continue;
    const u64 new_entry = mask & ~bit;
    if (preferred == k || (preferred >= 0 && !(new_entry & (1ull << preferred)))) preferred = -1;
    svcSetThreadCoreMask(h, preferred, new_entry);
  }
}

// me2-nx-deko (2026-11-01): every sample of the focused threads (switch_profile_stacks_top) over the whole session, by
// full stack (pc + 24 frames), counted by the report window's frame rate (game fps < 28, 28-32, 32+), written to
// <log dir>/rex_stacks.log every 60 s (whole file): one line per stack, "n0 n1 n2 thread pc frame0 frame1 ...", image
// offsets in hex, innermost first. Turned into an exact call tree offline (inclusive cost of every function).
struct StackAgg {
  u64 pc = 0;
  u64 frames[kFrames] = {};
  u32 n[3] = {};
  char name[32] = {};
};
std::unordered_map<u64, StackAgg> g_stack_agg;
double g_window_fps = 0.0;
u64 g_stack_agg_dropped = 0;
u64 g_stack_agg_written = 0;
constexpr size_t kStackAggMax = 80000;

void StackAggAdd(const std::vector<const Sample*>& samples, double fps, u64 now_ticks, u64 tick_freq) {
  const int band = fps < 28.0 ? 0 : (fps < 32.0 ? 1 : 2);
  size_t done = 0;
  for (const Sample* sample : samples) {
    const Sample& m = *sample;
    if (++done % 64 == 0) Breathe();
    if (!g_slots[m.slot].focus) continue;
    u64 key = m.pc * 0x9E3779B97F4A7C15ull ^ m.slot;
    for (size_t j = 0; j < kFrames && m.frames[j]; ++j) key = (key ^ m.frames[j]) * 0x100000001B3ull;
    auto it = g_stack_agg.find(key);
    if (it == g_stack_agg.end()) {
      if (g_stack_agg.size() >= kStackAggMax) {
        ++g_stack_agg_dropped;
        continue;
      }
      StackAgg a;
      a.pc = m.pc;
      std::memcpy(a.frames, m.frames, sizeof(a.frames));
      std::snprintf(a.name, sizeof(a.name), "%s", g_slots[m.slot].name[0] ? g_slots[m.slot].name : "?");
      it = g_stack_agg.emplace(key, a).first;
    }
    ++it->second.n[band];
  }
  if (now_ticks - g_stack_agg_written < 59 * tick_freq) return;  // 59: the sixth 10 s report comes a little early or late
  g_stack_agg_written = now_ticks;
  const std::string path = std::string(RexSwitchLogDir()) + "rex_stacks.log";
  FILE* f = std::fopen(path.c_str(), "w");
  if (!f) return;
  // me2-nx-deko (2026-11-06): no stdio buffer of 1 KB (newlib's default): the ~60,000 lines became ~10,000 small SD writes,
  // up to 69 s. ME3 (2026-12-24): pieces of 256 KB, and the lines are put together by hand, not by ~25 fprintf calls each.
  constexpr size_t kPiece = 256u << 10;
  std::setvbuf(f, nullptr, _IONBF, 0);
  static std::string text;  // the writer only
  text.reserve(kPiece + 4096);
  char head[256];
  std::snprintf(head, sizeof(head),
                "# rex_stacks: %zu stacks (%llu samples dropped: table full); columns: fps<28 28-32 32+ thread pc frames"
                " (image offsets, innermost first)\n",
                g_stack_agg.size(), (unsigned long long)g_stack_agg_dropped);
  text = head;
  const auto hex = [](u64 v) {
    text.push_back(' ');
    rex::ui::long_frames::AppendHex(text, InText(v) ? v - g_base : v);
  };
  for (const auto& [k, a] : g_stack_agg) {
    std::snprintf(head, sizeof(head), "%u %u %u ", a.n[0], a.n[1], a.n[2]);
    text += head;
    for (const char* c = a.name; *c; ++c) text.push_back(*c == ' ' ? '_' : *c);
    hex(a.pc);
    for (size_t j = 0; j < kFrames && a.frames[j]; ++j) hex(a.frames[j]);
    text.push_back('\n');
    if (text.size() >= kPiece) {
      std::fwrite(text.data(), 1, text.size(), f);
      text.clear();
    }
    Breathe();
  }
  std::fwrite(text.data(), 1, text.size(), f);
  std::fclose(f);
}

void Report(u64 elapsed_ticks, u64 tick_freq, u64 counters_last[kCounterCount],
            const char* mode, const Sample* taken, size_t taken_count) {
  const double seconds = double(elapsed_ticks) / double(tick_freq);

  u64 counters_now[kCounterCount];
  for (unsigned i = 0; i < kCounterCount; ++i) {
    counters_now[i] = g_counters[i].load(std::memory_order_relaxed);
  }
  g_window_fps = double(counters_now[0] - counters_last[0]) / seconds;  // me2-nx-deko: rex_stacks.log bands

  // CPU of each thread over the interval, as % of one core.
  std::vector<size_t> order;
  for (size_t i = 0; i < kMaxThreads; ++i) {
    Slot& s = g_slots[i];
    const u32 h = s.handle.load();
    if (!h) {
      s.seen = 0;
      continue;
    }
    u64 ticks = 0;
    if (R_FAILED(svcGetInfo(&ticks, InfoType_ThreadTickCount, h, UINT64_MAX))) {
      continue;
    }
    if (s.seen != h) {  // new thread: no interval yet
      s.seen = h;
      s.last_ticks = ticks;
      s.busy = true;
      s.cpu = 0.0;
      continue;
    }
    s.cpu = double(ticks - s.last_ticks) * 100.0 / double(elapsed_ticks);
    s.last_ticks = ticks;
    /*
     * All threads are sampled, including those that use no CPU. In a hang caused by
     * a wait, the thread that matters is exactly that one: the stopped one.
     */
    s.busy = true;
    order.push_back(i);
  }
  std::sort(order.begin(), order.end(),
            [](size_t a, size_t b) { return g_slots[a].cpu > g_slots[b].cpu; });
  // me2-nx-deko (2026-10-31, switch_profile_stacks_top): the busiest threads of this interval are the next one's
  // sampled set.
  if (g_stacks_top > 0) {
    for (auto& s : g_slots) s.focus = false;
    for (size_t k = 0; k < order.size() && k < size_t(g_stacks_top); ++k) g_slots[order[k]].focus = true;
    for (size_t i : order) {
      for (const std::string& want : g_stacks_always) {
        if (!want.empty() && std::strstr(g_slots[i].name, want.c_str())) g_slots[i].focus = true;
      }
    }
    size_t focused = 0;
    for (const auto& s : g_slots) focused += s.focus ? 1 : 0;
    g_focus_count = focused;
  }
  // ME3 (2026-12-24, switch_profile_long_frame_ms): the busiest threads, and the ones always wanted.
  for (size_t k = 0; k < order.size(); ++k) {
    Slot& s = g_slots[order[k]];
    bool want = k < kWatched && s.cpu >= 1.0;
    for (const std::string& name : g_stacks_always) want = want || (!name.empty() && std::strstr(s.name, name.c_str()));
    s.watch = want;
  }

  FILE* f = std::fopen(ReportPath().c_str(), "a");
  if (!f) return;
  static std::vector<char> io_buffer(256u << 10);  // outlives the fclose; newlib's 1 KB made a card write of every few lines
  std::setvbuf(f, io_buffer.data(), _IOFBF, io_buffer.size());

  ApplyExclusiveCore(f, order);

  u64 lim_used = 0, lim_cap = 0, proc_used = 0, proc_total = 0;
  LimitOfMapping(&lim_used, &lim_cap, &proc_used, &proc_total);

  double total_cpu = 0.0;
  for (size_t i : order) {
    total_cpu += g_slots[i].cpu;
  }
  std::fprintf(f,
               "==== %.1f s | mode: %s | game %.1f fps | CPU total %.0f%% (400%% = 4 cores) | faults/s: "
               "emulated read %.0f, SDK handler %.0f, emulated retry %.0f, SEH %.0f, "
               "physical committed %.0f, views %.0f | guest %zu/%zu MB (backing/mapped) | "
               "mapping limit %llu/%llu MB, process %llu/%llu MB | "
               "samples %zu | watching: %s | samplers: %.0f new/s, %.0f stalls/s\n",
               seconds, mode, double(counters_now[0] - counters_last[0]) / seconds, total_cpu,
               double(counters_now[1] - counters_last[1]) / seconds,
               double(counters_now[2] - counters_last[2]) / seconds,
               double(counters_now[3] - counters_last[3]) / seconds,
               double(counters_now[4] - counters_last[4]) / seconds,
               double(counters_now[17] - counters_last[17]) / seconds,
               double(counters_now[18] - counters_last[18]) / seconds,
               RexGmCommittedBytes() >> 20, RexGmMappedBytes() >> 20,
               (u64)lim_used, (u64)lim_cap, (u64)proc_used, (u64)proc_total, taken_count,
                (RexGmProtectionMode() == 1   ? "permissions (readable pages)"
                 : RexGmProtectionMode() == 2 ? "unmapping (every read faults)"
                                              : "untested"),
                double(counters_now[20] - counters_last[20]) / seconds,
                double(counters_now[19] - counters_last[19]) / seconds);
  {
    static char fallback[1400];  // only this thread writes reports
    if (RexGmFallbackReport(fallback, sizeof(fallback))) std::fprintf(f, "     %s\n", fallback);
  }
  // Work the game sends to the GPU, per presented frame. One screen is
  // 1280x720 = 921,600 pixels.
  const auto delta = [&](unsigned id) { return double(counters_now[id] - counters_last[id]); };
  const double frames = delta(0);
  // Mix clipping before conversion to 16 bits (21 samples above 1.0, 22 buffers with a peak of 0.98 or
  // more, 23 maximum peak of the interval in ten-thousandths) and the console mode, for the crackling
  // in handheld mode.
  const u64 audio_peak = g_counters[23].exchange(0, std::memory_order_relaxed);
  std::fprintf(f,
               "     audio: %.0f client blocks mixed, %.0f requests without data, "
               "%.0f/%.0f audout buffers with non-zero PCM, %.0f saturated samples (above 1.0 before clipping), "
               "%.0f buffers with a peak of 0.98 or more, maximum peak %.3f | console in %s mode\n",
               delta(24), delta(25), delta(26), delta(27), delta(21), delta(22), double(audio_peak) / 10000.0,
               rex::ui::switch_saltynx::BaseMode(appletGetOperationMode() == AppletOperationMode_Console)
                   ? "docked"
                   : "handheld");
  // ME2 (2026-10-26): where cut-outs come from. Whole-mix dropouts (sdk audio/switch/switch_audio_system.cpp) and
  // per-voice XMA silences (audio/xma_context.cpp NoteProduction).
  std::fprintf(f,
               "     audio gaps: %.0f mix dropouts (%.0f frames of 5.33 ms) | XMA voice silences: %.0f of 5-50 ms, "
               "%.0f of 50 ms or more, %.0f with no input from the game | urgent critical-section waits: %.0f, "
               "%.1f ms in total (xboxkrnl_rtl.cpp, kernel_critsec_priority_inherit)\n",
               delta(60), delta(61), delta(57), delta(58), delta(59), delta(62), delta(63) / 1000.0);
  // Reverse-NX state as is, without interpretation. A whole test session was wasted because its
  // overlay said "Docked" while "Controlled by system" was Yes, and in that case its mode does not
  // rule: it only mirrors the console's. This shows at a glance which of the two is happening.
  {
    const auto reverse = rex::ui::switch_saltynx::ReverseState();
    const bool real = appletGetOperationMode() == AppletOperationMode_Console;
    if (!reverse.has) {
      std::fprintf(f, "     Reverse-NX: no block (console %s, it rules)\n",
                   real ? "docked" : "in hand");
    } else {
      std::fprintf(f,
                   "     Reverse-NX: says %s, rules %s (Controlled by system %s), the game has asked: %s; "
                   "real console %s -> obeying %s\n",
                   reverse.in_base ? "docked" : "handheld", reverse.by_default ? "the console" : "Reverse-NX",
                   reverse.by_default ? "Yes" : "No", reverse.plugin_active ? "yes" : "no",
                   real ? "docked" : "in hand",
                   rex::ui::switch_saltynx::BaseMode(real) ? "docked" : "handheld");
    }
  }
  // Real console clocks (clkrst, 8.0.0+) and the cores the process may use. It tells whether the
  // session ran overclocked and with which CPU limit it was measured: performance tests run without
  // overclock.
  {
    static bool started = false;
    static bool has_clkrst = false;
    static ClkrstSession sessions[3]{};
    static u64 cores_mask = 0;
    if (!started) {
      started = true;
      if (R_FAILED(svcGetInfo(&cores_mask, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0))) {
        cores_mask = 0;
      }
      if (R_SUCCEEDED(clkrstInitialize())) {
        static const PcvModuleId modules[3] = {PcvModuleId_CpuBus, PcvModuleId_GPU, PcvModuleId_EMC};
        has_clkrst = true;
        for (unsigned i = 0; i < 3; ++i) {
          if (R_FAILED(clkrstOpenSession(&sessions[i], modules[i], 3))) {
            has_clkrst = false;
          }
        }
      }
    }
    u32 hz[3] = {0, 0, 0};
    if (has_clkrst) {
      for (unsigned i = 0; i < 3; ++i) {
        clkrstGetClockRate(&sessions[i], &hz[i]);
      }
    }
    unsigned cores = 0;
    for (unsigned i = 0; i < 64; ++i) {
      cores += unsigned((cores_mask >> i) & 1);
    }
    // SoC and board temperature (ts service, sessions on [10.0.0+]). The system lowers clocks around
    // 70 degrees and Erista gets there before Mariko: without this, "it is slow" cannot be told apart
    // from "it is hot". On the OLED model the board sensor reads wrong, because it sits next to the
    // charging IC.
    static bool ts_started = false;
    static bool has_ts = false;
    static TsSession ts_soc{}, ts_board{};
    if (!ts_started) {
      ts_started = true;
      if (R_SUCCEEDED(tsInitialize())) {
        has_ts = R_SUCCEEDED(tsOpenSession(&ts_soc, TsDeviceCode_LocationExternal)) &&
                 R_SUCCEEDED(tsOpenSession(&ts_board, TsDeviceCode_LocationInternal));
      }
    }
    float degrees_soc = 0.0f, degrees_board = 0.0f;
    if (has_ts) {
      tsSessionGetTemperature(&ts_soc, &degrees_soc);
      tsSessionGetTemperature(&ts_board, &degrees_board);
    }
    std::fprintf(f,
                 "     clocks: CPU %.1f MHz, GPU %.1f MHz, memory %.1f MHz%s | process cores %u "
                 "(mask 0x%llX) | SoC %.1f C, board %.1f C%s\n",
                 double(hz[0]) / 1.0e6, double(hz[1]) / 1.0e6, double(hz[2]) / 1.0e6,
                 has_clkrst ? "" : " (clkrst not available)", cores,
                 (unsigned long long)cores_mask, double(degrees_soc), double(degrees_board),
                 has_ts ? "" : " (ts not available)");
  }
  // libnx calls: per second, with the ms per second the calling threads spend inside.
  {
    static u64 last[kCallsCount][3];
    double n[kCallsCount], ms[kCallsCount], mb[kCallsCount];
    for (unsigned i = 0; i < kCallsCount; ++i) {
      const u64 vn = g_calls[i].n.load(std::memory_order_relaxed);
      const u64 vt = g_calls[i].ticks.load(std::memory_order_relaxed);
      const u64 vb = g_calls[i].bytes.load(std::memory_order_relaxed);
      n[i] = double(vn - last[i][0]) / seconds;
      ms[i] = double(vt - last[i][1]) * 1000.0 / double(tick_freq) / seconds;
      mb[i] = double(vb - last[i][2]) / 1048576.0 / seconds;
      last[i][0] = vn;
      last[i][1] = vt;
      last[i][2] = vb;
    }
    std::fprintf(f,
                 "     libnx per second (calls and ms inside): fences queried %.0f (%.1f ms), waited %.0f "
                 "(%.1f ms) | kickoff %.0f (%.1f ms) | NvMap new %.1f cached (%.1f MB) and %.1f uncached "
                 "(%.1f MB), %.1f ms | GPU addresses %.1f (%.1f ms), mappings %.1f (%.1f MB, %.1f ms) | "
                 "armDCacheClean %.0f (%.1f MB, %.1f ms) | window queue %.1f (%.1f ms), dequeue buffer %.1f "
                 "(%.1f ms) | svcSleepThread: 0 %.0f, yield %.0f, up to 1 ms %.0f (%.1f ms), more %.0f\n",
                 n[kFenceQuery], ms[kFenceQuery], n[kFenceWait], ms[kFenceWait], n[kKickoff],
                 ms[kKickoff], n[kNvMapCached], mb[kNvMapCached], n[kNvMapNoCache], mb[kNvMapNoCache],
                 ms[kNvMapCached] + ms[kNvMapNoCache], n[kReserveAddress], ms[kReserveAddress],
                 n[kMappingGpu], mb[kMappingGpu], ms[kMappingGpu], n[kCacheClean], mb[kCacheClean], ms[kCacheClean],
                 n[kQueueBuffer], ms[kQueueBuffer], n[kDequeueBuffer], ms[kDequeueBuffer], n[kSleep0],
                 n[kSleepYield], n[kSleepShort], ms[kSleepShort], n[kSleepLong]);
  }
  // Host-runtime overhead (rex/sys_counters.h): wake-ups spent polling and lock stalls, per second.
  std::fprintf(f,
               "     system per second: alertable waits: %.0f poll-slice wakes, %.0f woken by APC hint | "
               "WaitMultiple: %.0f parked, %.0f woken by signal, %.0f safety re-polls, %.0f legacy 1 ms polls | "
               "timestamp timer ticks %.0f | UpdateGuestClock %.0f calls, %.0f contended | ObjectTable lookups "
               "%.0f, %.0f contended | VolumeChangeMask %.0f | vblank thread wakes %.0f | native audio DSP calls "
               "%.0f, %.0f mismatches | critical-section host waits %.0f | signals with nobody blocked (no wake "
               "syscall, thread_signal_skip_idle) %.0f\n",
               delta(40) / seconds, delta(41) / seconds, delta(42) / seconds, delta(43) / seconds,
               delta(44) / seconds, delta(45) / seconds, delta(46) / seconds, delta(47) / seconds,
               delta(48) / seconds, delta(49) / seconds, delta(50) / seconds, delta(51) / seconds,
               delta(52) / seconds, delta(53) / seconds, delta(54) / seconds, delta(55) / seconds,
               delta(56) / seconds);
  if (frames > 0) {
    std::fprintf(f,
                 "     per frame: %.0f draws | scissor %.1f screens | %.1f submits | "
                 "%.1f resolves (%.2f screens) | transfers: %.1f calls, %.1f render "
                 "targets, %.1f draws | %.1f textures loaded | %.2f MB of shared "
                 "memory uploaded | pipelines created in the interval: %.0f\n",
                 delta(5) / frames, delta(6) / frames / 921600.0, delta(7) / frames,
                 delta(9) / frames, delta(10) / frames / 921600.0, delta(11) / frames,
                 delta(12) / frames, delta(13) / frames, delta(14) / frames,
                 delta(15) / frames / 1048576.0, delta(16));
    std::fprintf(f,
                 "     draws by surface width: 1600+ %.0f | 1280-1599 %.0f | "
                 "640-1279 %.0f | 256-639 %.0f | under 256 %.0f\n",
                 delta(28) / frames, delta(29) / frames, delta(30) / frames, delta(31) / frames,
                 delta(32) / frames);
  }

  for (unsigned i = 0; i < kCounterCount; ++i) {
    counters_last[i] = counters_now[i];
  }

  // Pointers, thread by thread, each in the order taken (a sample is 224 bytes: sorting 25,000 of them moved megabytes
  // about). The samples of slot i are samples[first[i]] to samples[first[i + 1]].
  std::vector<const Sample*> samples;
  std::vector<size_t> first(kMaxThreads + 1);
  for (size_t i = 0; i < taken_count; ++i) {
    if (!taken[i].extra) ++first[taken[i].slot + 1];
    if (i % 256 == 0) Breathe();
  }
  for (size_t i = 0; i < kMaxThreads; ++i) first[i + 1] += first[i];
  samples.resize(first[kMaxThreads]);
  {
    std::vector<size_t> next(first.begin(), first.end() - 1);
    for (size_t i = 0; i < taken_count; ++i) {
      if (!taken[i].extra) samples[next[taken[i].slot]++] = &taken[i];
      if (i % 256 == 0) Breathe();
    }
  }
  // me2-nx-deko (2026-11-01): the session's folded stacks (rex_stacks.log).
  if (g_stacks_top > 0 && !samples.empty())
    StackAggAdd(samples, g_window_fps, armGetSystemTick(), tick_freq);

  // What each thread was doing during the long frames of this interval (and, me2-nx-deko, during its collections).
  const auto during = [&](WindowHitch* windows, std::atomic<u32>& count, const char* title) {
    const u32 nt = std::min<u32>(count.exchange(0), kMaxHitches);
    if (nt && !samples.empty()) {
      std::vector<WindowHitch> v(windows, windows + nt);
      std::sort(v.begin(), v.end(), [](const WindowHitch& a, const WindowHitch& b) { return a.start < b.start; });
      double ms_total = 0.0;
      for (const WindowHitch& w : v) {
        ms_total += double(w.end - w.start) * 1000.0 / double(tick_freq);
      }
      const auto inside = [&v](u64 t) {
        auto it = std::upper_bound(v.begin(), v.end(), t, [](u64 x, const WindowHitch& w) { return x < w.start; });
        return it != v.begin() && t <= (it - 1)->end;
      };
      std::fprintf(f, "\n== during the %s: %u intervals (%.0f ms in total) ==\n", title, nt, ms_total);
      for (size_t i : order) {
        std::vector<u64> pcs;
        std::vector<const Sample*> all;
        size_t inside_svc = 0;
        for (size_t k = first[i]; k < first[i + 1]; ++k) {
          const Sample* m = samples[k];
          if (k % 256 == 0) Breathe();
          if (!inside(m->tick)) {
            continue;
          }
          all.push_back(m);
          if (AfterSvc(m->pc)) {
            ++inside_svc;
          } else {
            pcs.push_back(m->pc);
          }
        }
        Breathe();
        if (all.size() < 5) {
          continue;
        }
        const Slot& s = g_slots[i];
        std::fprintf(f, "-- thread \"%s\": %zu samples during the %s, %.0f%% waiting in the kernel\n",
                     s.name[0] ? s.name : "?", all.size(), title, double(inside_svc) * 100.0 / double(all.size()));
        const auto h = Histogram(pcs);
        for (size_t k = 0; k < h.size() && k < 25; ++k) {
          std::fprintf(f, "   %5.1f%%  pc ", double(h[k].n) * 100.0 / double(all.size()));
          PrintAddr(f, h[k].addr);
          std::fputc('\n', f);
        }
        std::sort(all.begin(), all.end(), [](const Sample* a, const Sample* b) {
          return std::memcmp(a->frames, b->frames, sizeof(a->frames)) < 0;
        });
        std::vector<std::pair<const Sample*, u32>> stack_groups;
        for (const Sample* m : all) {
          if (stack_groups.empty() || std::memcmp(stack_groups.back().first->frames, m->frames, sizeof(m->frames)) != 0) {
            stack_groups.push_back({m, 1});
          } else {
            ++stack_groups.back().second;
          }
        }
        std::sort(stack_groups.begin(), stack_groups.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
        for (size_t k = 0; k < stack_groups.size() && k < 10; ++k) {
          std::fprintf(f, "   %5.1f%%  stack", double(stack_groups[k].second) * 100.0 / double(all.size()));
          for (size_t j = 0; j < kFrames && stack_groups[k].first->frames[j]; ++j) {
            std::fputs(j == 0 ? " " : " <- ", f);
            PrintAddr(f, stack_groups[k].first->frames[j]);
          }
          std::fputc('\n', f);
        }
      }
    }
  };
  during(g_hitches, g_num_hitches, "hitches");
  during(g_gcs, g_num_gcs, "garbage collections");

  for (size_t i : order) {
    const Slot& s = g_slots[i];
    /*
     * Threads that use no CPU are listed too, with less detail: in a hang their
     * stacks are needed to know what they are waiting for.
     */
    const bool active = s.cpu >= 1.0;
    u64 tid = 0;
    svcGetThreadId(&tid, s.handle.load());
    // Horizon priority, preferred core and allowed cores: who can take the CPU from whom.
    s32 priority = -1;
    s32 preferred = -1;
    u64 mask = 0;
    svcGetThreadPriority(&priority, s.handle.load());
    svcGetThreadCoreMask(&preferred, &mask, s.handle.load());
    std::fprintf(f,
                 "\n-- thread %" PRIu64 " \"%s\": CPU %.1f%% | priority 0x%X, preferred core %d, "
                 "mask 0x%llX\n",
                 tid, s.name[0] ? s.name : "?", s.cpu, static_cast<unsigned>(priority),
                 static_cast<int>(preferred), static_cast<unsigned long long>(mask));

    const auto lo = samples.begin() + ptrdiff_t(first[i]), hi = samples.begin() + ptrdiff_t(first[i + 1]);
    const size_t n = size_t(hi - lo);
    if (n == 0) {
      std::fprintf(f, "   no samples\n");
      continue;
    }
    std::vector<u64> pcs, lrs;
    size_t in_svc = 0;
    for (auto it = lo; it != hi; ++it) {
      if (AfterSvc((*it)->pc)) {
        ++in_svc;
        continue;
      }
      pcs.push_back((*it)->pc);
      lrs.push_back((*it)->lr);
    }
    Breathe();
    std::fprintf(f, "   %zu samples, %.0f%% waiting in the kernel\n", n,
                 double(in_svc) * 100.0 / double(n));
    const auto pc_hist = Histogram(pcs);
    const size_t busy = pcs.size();
    // Every sampled pc with its raw count (" xN"): tools/switch_profile_report.py adds them up per function with
    // the ELF's symbols. All of them for an active thread: the old cap (top 80 plus every pc seen twice) dropped
    // 20-45 % of the main and ring threads' running samples, and not at random. Histogram's std::sort leaves the
    // single-sample pcs in an order that follows their addresses, so the dropped ones were mostly the lowest
    // addresses, where the hot-function ordering (SA2_SWITCH_HOT_ORDER) puts the hottest functions (round 4: the
    // ring's vk_dynamic_graphics_state_copy fell from 12.6 % to 0.4 % of the printed samples while NVK's own
    // stopwatch still timed it at ~1.1 us per draw, as in round 2).
    for (size_t k = 0; k < pc_hist.size() && (active || k < 3u); ++k) {
      std::fprintf(f, "   %5.1f%%  pc ", double(pc_hist[k].n) * 100.0 / double(busy));
      PrintAddr(f, pc_hist[k].addr);
      std::fprintf(f, " x%u\n", unsigned(pc_hist[k].n));
      Breathe();
    }
    const auto lr_hist = Histogram(lrs);
    for (size_t k = 0; k < lr_hist.size() && k < (active ? 40u : 3u); ++k) {
      std::fprintf(f, "   %5.1f%%  lr ", double(lr_hist[k].n) * 100.0 / double(busy));
      PrintAddr(f, lr_hist[k].addr);
      std::fputc('\n', f);
    }

    // Full stacks, waits included: they say what the thread is waiting for.
    std::vector<const Sample*> by_stack;
    for (auto it = lo; it != hi; ++it) {
      by_stack.push_back(*it);
    }
    std::sort(by_stack.begin(), by_stack.end(), [](const Sample* a, const Sample* b) {
      return std::memcmp(a->frames, b->frames, sizeof(a->frames)) < 0;
    });
    struct StackCount {
      const Sample* s;
      u32 n;
    };
    std::vector<StackCount> stacks;
    for (const Sample* s : by_stack) {
      if (stacks.empty() ||
          std::memcmp(stacks.back().s->frames, s->frames, sizeof(s->frames)) != 0) {
        stacks.push_back({s, 1});
      } else {
        ++stacks.back().n;
      }
    }
    std::sort(stacks.begin(), stacks.end(),
              [](const StackCount& a, const StackCount& b) { return a.n > b.n; });
    for (size_t k = 0; k < stacks.size() && k < (active ? 30u : 3u); ++k) {
      std::fprintf(f, "   %5.1f%%  stack", double(stacks[k].n) * 100.0 / double(n));
      for (size_t j = 0; j < kFrames && stacks[k].s->frames[j]; ++j) {
        std::fputs(j == 0 ? " " : " <- ", f);
        PrintAddr(f, stacks[k].s->frames[j]);
      }
      std::fputc('\n', f);
      Breathe();
    }
    // Kernel waits (svc) grouped by their first callers only: full stacks of waits are scattered across many
    // distinct stacks and never reach the list above, so a contended lock had no visible owner.
    if (active && in_svc) {
      struct Wait {
        u64 frames[5];
        u32 n;
      };
      std::vector<Wait> waits;
      for (auto it = lo; it != hi; ++it) {
        if (!AfterSvc((*it)->pc)) continue;
        Wait e{};
        for (size_t j = 0; j < 5 && j < kFrames; ++j) e.frames[j] = (*it)->frames[j];
        auto same = std::find_if(waits.begin(), waits.end(), [&](const Wait& o) {
          return std::memcmp(o.frames, e.frames, sizeof(e.frames)) == 0;
        });
        if (same == waits.end()) {
          e.n = 1;
          waits.push_back(e);
        } else {
          ++same->n;
        }
      }
      std::sort(waits.begin(), waits.end(), [](const Wait& a, const Wait& b) { return a.n > b.n; });
      for (size_t k = 0; k < waits.size() && k < 12; ++k) {
        std::fprintf(f, "   %5.1f%%  wait", double(waits[k].n) * 100.0 / double(n));
        for (size_t j = 0; j < 5 && waits[k].frames[j]; ++j) {
          std::fputs(j == 0 ? " " : " <- ", f);
          PrintAddr(f, waits[k].frames[j]);
        }
        std::fputc('\n', f);
      }
    }
  }
  std::fputc('\n', f);
  std::fclose(f);
}

/*
 * The one-second tick for the console overlays, separate from the profile loop.
 *
 * Two loops use it: the warm-up one (from second zero) and the normal one (from kStartDelayNs on).
 * When it lived only in the normal loop there was neither FPS nor resolution until 8 seconds had
 * passed: they appeared with the EA logo instead of with the first splash screen, which comes much
 * earlier.
 *
 * It is cheap: two counter reads and a few bytes in shared memory. Update also re-attaches the
 * block if it is missing, so the overlay can be opened at any time.
 */
struct TicOverlay {
  u64 tic = 0;
  u64 presented = 0;
  double media[10] = {};
  size_t pos = 0;

  void Boot(u64 now) {
    tic = now;
    presented = g_counters[0].load(std::memory_order_relaxed);
    // Publish what is known right away: the resolution is valid from the first instant (g_resolution
    // starts at 1280x720 and the game corrects it when choosing the video mode), so the overlay's RES
    // row can show up even before the first frame.
    const uint32_t res = g_resolution.load(std::memory_order_relaxed);
    rex::ui::switch_saltynx::Update(0.0, 0.0, res >> 16, res & 0xFFFF, presented);
  }

  // Once per second. `with_clocks` turns off the Reverse-NX and clock sysmodule part, which is better
  // left alone during warm-up.
  void Step(u64 now, u64 freq, bool with_clocks) {
    if (now - tic < freq) {
      return;
    }
    const double seconds = double(now - tic) / double(freq);
    const u64 presented_now = g_counters[0].load(std::memory_order_relaxed);
    const double fps = seconds > 0.0 ? double(presented_now - presented) / seconds : 0.0;
    media[pos] = fps;
    pos = (pos + 1) % 10;
    double sum = 0.0;
    size_t how_many = 0;
    for (double v : media) {
      if (v > 0.0) {
        sum += v;
        ++how_many;
      }
    }
    const uint32_t res = g_resolution.load(std::memory_order_relaxed);
    rex::ui::switch_saltynx::Update(fps, how_many ? sum / double(how_many) : fps, res >> 16, res & 0xFFFF,
                                        presented_now);
    // Reverse-NX is also told that the game keeps asking for the mode (its overlay requires it to show
    // the controls) and, if the system rules, the real mode is mirrored.
    // And if requested, the clock sysmodule is asked for its docked clocks.
    if (with_clocks) {
      const bool docked_real = appletGetOperationMode() == AppletOperationMode_Console;
      const bool docked = rex::ui::switch_saltynx::BaseMode(docked_real);
      rex::ui::switch_sysclk::FollowMode(docked, docked_real);
    }
    /*
     * The memory clock is watched here too. It is outside the if above on purpose: the
     * system raises the EMC right after we request the GPU profile, that is, during
     * warm-up, which is when with_clocks is false. It is one clkrst read per second for
     * the first 20 and one every 30 after that; when we have not changed anything it
     * does not even do that.
     */
    RexSwitchApmWatch();
    presented = presented_now;
    tic = now;
  }
};

// sa2-nx, second CPU round (2026-10-12): what one access of FPCR costs on this CPU. The recompiled code switches the
// host's float flush mode with `msr fpcr`, and every choice between "a test in each conversion" and "a switch" (the
// generator's fp_moves_modeless, fp_mode_lookahead and fp_copy_pairs) hangs on that cost, which had never been
// measured on the A57. Four loops of the same shape, the best of five runs each: empty, a read, a write of the
// value already there, a write that toggles FZ (what a real switch does). Run once, for the report's header.
struct FpcrCost {
  double read_ns, write_same_ns, write_toggle_ns;
};
FpcrCost MeasureFpcrCost(u64 tick_freq) {
  constexpr int kCount = 200000;
  u64 saved;
  asm volatile("mrs %0, fpcr" : "=r"(saved));
  const auto loop = [&](int kind) {
    u64 best = ~u64(0);
    for (int run = 0; run < 5; ++run) {
      u64 v = saved;
      const u64 t0 = armGetSystemTick();
      for (int i = 0; i < kCount; ++i) {
        if (kind == 1) {
          asm volatile("mrs %0, fpcr" : "=r"(v));
        } else if (kind == 2) {
          asm volatile("msr fpcr, %0" : : "r"(v));
        } else if (kind == 3) {
          v ^= u64(1) << 24;  // FZ
          asm volatile("msr fpcr, %0" : : "r"(v));
        } else {
          asm volatile("" : "+r"(v));
        }
      }
      const u64 t = armGetSystemTick() - t0;
      if (t < best) best = t;
      asm volatile("msr fpcr, %0" : : "r"(saved));
    }
    return double(best) * 1e9 / double(tick_freq) / double(kCount);
  };
  const double empty = loop(0);
  return {loop(1) - empty, loop(2) - empty, loop(3) - empty};
}

// ME3 (2026-12-22, switch_profile_freeze_ms): the samples of one freeze (no presented picture for at least that long)
// to logs/rex/rex_freezes.log, at once: every thread, how much of the time it sat in the kernel, its commonest stacks.
// Sampling only runs inside a freeze, so normal play is not slowed.
void WriteFreeze(double seconds, u64 frame, int number, const char* when, const std::vector<Sample>& samples) {
  RexSwitchEnsureLogDir();
  FILE* f = std::fopen((std::string(RexSwitchLogDir()) + "rex_freezes.log").c_str(), number == 1 ? "w" : "a");
  if (!f) return;
  if (number == 1) std::fprintf(f, "image 0x%016" PRIx64 ", code up to 0x%016" PRIx64 "\n", g_base, g_text_hi);
  std::fprintf(f, "\n== freeze %d: over at %s, %.2f s without a new picture after frame %" PRIu64 ", %zu samples ==\n",
               number, when, seconds, frame, samples.size());
  std::vector<std::vector<const Sample*>> by_thread(kMaxThreads);
  for (const Sample& m : samples) by_thread[m.slot].push_back(&m);
  for (size_t i = 0; i < kMaxThreads; ++i) {
    std::vector<const Sample*>& all = by_thread[i];
    if (all.empty()) continue;
    Breathe();
    size_t waiting = 0;
    for (const Sample* m : all) waiting += AfterSvc(m->pc) ? 1 : 0;
    std::fprintf(f, "-- thread \"%s\": %zu samples, %.0f%% waiting in the kernel\n",
                 g_slots[i].name[0] ? g_slots[i].name : "?", all.size(), double(waiting) * 100.0 / double(all.size()));
    const auto order = [](const Sample* a, const Sample* b) { return std::memcmp(a->frames, b->frames, sizeof(a->frames)); };
    std::sort(all.begin(), all.end(), [&](const Sample* a, const Sample* b) { return order(a, b) < 0; });
    std::vector<std::pair<const Sample*, u32>> stacks;
    for (const Sample* m : all) {
      if (stacks.empty() || order(stacks.back().first, m) != 0) stacks.push_back({m, 1});
      else ++stacks.back().second;
    }
    std::sort(stacks.begin(), stacks.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
    for (size_t k = 0; k < stacks.size() && k < 8; ++k) {
      std::fprintf(f, "   %5.1f%%  stack ", double(stacks[k].second) * 100.0 / double(all.size()));
      PrintAddr(f, stacks[k].first->pc);
      for (size_t j = 0; j < kFrames && stacks[k].first->frames[j]; ++j) {
        std::fputs(" <- ", f);
        PrintAddr(f, stacks[k].first->frames[j]);
      }
      std::fputc('\n', f);
    }
  }
  std::fclose(f);
}

// ME3 (2026-12-24): what the sampler hands to the writer besides the 10 s reports.
struct Event {
  rex::ui::long_frames::Record record;
  bool long_frame = false, freeze = false;
  double gap_s = 0.0;
};
std::mutex g_events_mutex;
std::vector<Event> g_events;        // with g_events_mutex
u32 g_events_lost = 0;              // with g_events_mutex: the writer was behind
constexpr size_t kMaxEvents = 4;    // each holds up to 3.8 MB of samples, usually ~0.3 MB
std::atomic<bool> g_writer_busy{false};
std::atomic<u64> g_writer_last{0};  // when the last report began

// The wall clock with milliseconds, as me3.log has it.
std::string WallClock() {
  const auto now = std::chrono::system_clock::now();
  const std::time_t wall = std::chrono::system_clock::to_time_t(now);
  std::tm tm{};
  if (!localtime_r(&wall, &tm)) return "?";
  char day[32], text[48];
  std::strftime(day, sizeof(day), "%Y-%m-%d %H:%M:%S", &tm);
  std::snprintf(text, sizeof(text), "%s.%03d", day,
                int(std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000));
  return text;
}

struct WriterArgs {
  bool report = false;
  u64 long_ms = 0;
};
WriterArgs g_writer_args;
Thread g_writer_thread;

/* Everything slow: the reports, the freezes and the long frames as text, and the card. */
void WriterMain(void*) {
  const u64 tick_freq = armGetSystemTickFreq();
  // Below the game when the system allows it. 0x3B is the game's own priority: then in small pieces (Breathe).
  int priority = 0;
  for (const int p : {0x3F, 0x3E, 0x3D, 0x3C, 0x3B}) {
    if (R_SUCCEEDED(svcSetThreadPriority(CUR_THREAD_HANDLE, static_cast<u32>(p)))) {
      priority = p;
      break;
    }
  }
  g_writer_polite = priority == 0 || priority == 0x3B;
  u64 cores = 0;
  if (R_SUCCEEDED(svcGetInfo(&cores, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0)) && cores)
    svcSetThreadCoreMask(CUR_THREAD_HANDLE, -1, static_cast<u32>(cores));
  std::fprintf(stderr, "[perf] writer thread: priority 0x%X%s, cores 0x%llX\n", unsigned(priority),
               g_writer_polite ? " (none below the game: works in small pieces)" : "", (unsigned long long)cores);

  const bool report = g_writer_args.report;
  u64 counters_last[kCounterCount]{};
  for (unsigned i = 0; i < kCounterCount; ++i) {
    counters_last[i] = g_counters[i].load(std::memory_order_relaxed);
  }
  RexSwitchEnsureLogDir();
  if (FILE* f = report ? std::fopen(ReportPath().c_str(), "w") : nullptr) {
    std::fprintf(f, "image 0x%016" PRIx64 ", code up to 0x%016" PRIx64 "\n\n", g_base,
                 g_text_hi);
    std::fprintf(f, "Stack sampling: %s\n", g_report_samples ? "active (1 ms)" : "disabled");
    const FpcrCost fpcr = MeasureFpcrCost(tick_freq);
    std::fprintf(f,
                 "FPCR on this CPU (per access, loop overhead taken off): read %.1f ns, write of the same value "
                 "%.1f ns, write that toggles the flush mode %.1f ns (one cycle is 0.98 ns at 1020 MHz)\n",
                 fpcr.read_ns, fpcr.write_same_ns, fpcr.write_toggle_ns);
    std::fclose(f);
  }
  const std::string long_path = std::string(RexSwitchLogDir()) + "rex_long_frames.log";
  if (g_writer_args.long_ms) {
    if (FILE* f = std::fopen(long_path.c_str(), "w")) {
      std::fprintf(f,
                   "# rex_long_frames: frames of %llu ms or more, image 0x%016" PRIx64 ". Stack lines: samples, first-last ms "
                   "in the frame, pc, return addresses (image offsets, innermost first). tools/me3/long_frames_report.py\n",
                   (unsigned long long)g_writer_args.long_ms, g_base);
      std::fclose(f);
    }
  }

  // A short first report just to set the starting CPU time.
  if (report) Report(1, tick_freq, counters_last, "startup", nullptr, 0);
  u64 report_start = armGetSystemTick();
  size_t mode_index = 0;
  int freezes = 0;
  while (true) {
    __real_svcSleepThread(50000000);  // 50 ms: nothing here is urgent
    if (g_report_pending.load(std::memory_order_acquire)) {
      g_writer_busy.store(true, std::memory_order_relaxed);
      const u64 now = armGetSystemTick();
      g_writer_last.store(now, std::memory_order_relaxed);
      Report(now - report_start, tick_freq, counters_last, kModes[mode_index].name, g_report_samples, g_report_count);
      if (g_ab_active.load(std::memory_order_relaxed)) {
        mode_index = (mode_index + 1) % kModeCount;
        g_skip_mask.store(kModes[mode_index].mask, std::memory_order_relaxed);
        if (mode_index == 0) {
          // Full cycle: it turns itself off and the game looks right again.
          g_ab_active.store(false, std::memory_order_relaxed);
        }
      }
      // me2-nx-deko (2026-11-06): the next interval starts where Report took its counters ('now'), not when it
      // returned. Report rewrites the whole rex_stacks.log, which grows over the session: its time went into the next
      // interval's counters but not into its seconds (console log 11-06: every report "60.0 s", fps 28 -> 64, CPU up
      // to 515 % of 400 %, and the stacks' fps bands all "32+").
      report_start = now;
      const double report_ms = double(armGetSystemTick() - now) * 1000.0 / double(tick_freq);
      if (report_ms >= 500.0)
        std::fprintf(stderr, "[perf] the report took %.0f ms (rex_stacks.log rewrite included)\n", report_ms);
      g_report_count = 0;
      g_writer_busy.store(false, std::memory_order_relaxed);
      g_report_pending.store(false, std::memory_order_release);
    }
    std::vector<Event> events;
    u32 lost = 0;
    {
      std::lock_guard lock(g_events_mutex);
      events.swap(g_events);
      std::swap(lost, g_events_lost);
    }
    if (events.empty()) continue;
    g_writer_busy.store(true, std::memory_order_relaxed);
    for (const Event& e : events) {
      if (e.freeze) {
        WriteFreeze(double(e.record.to - e.record.from) / double(tick_freq), e.record.frame, ++freezes,
                    e.record.when.c_str(), e.record.samples);
      }
      if (!e.long_frame && e.gap_s <= 0.0) continue;
      std::string text;
      if (e.long_frame) {
        text = rex::ui::long_frames::Format(
            e.record, tick_freq, [](u64 a) { return InText(a) ? a - g_base : a; }, [](u64 pc) { return AfterSvc(pc); },
            [] { Breathe(); });
      } else {
        char line[200];
        std::snprintf(line, sizeof(line),
                      "\n== gap | %.2f s | over at %s | not even the profiler ran: HOME, sleep, or the whole process stood "
                      "still ==\n",
                      e.gap_s, e.record.when.c_str());
        text = line;
      }
      if (lost) text += "   (" + std::to_string(lost) + " more long frames lost: the writer was behind)\n";
      lost = 0;
      if (FILE* f = std::fopen(long_path.c_str(), "a")) {
        std::setvbuf(f, nullptr, _IONBF, 0);
        std::fwrite(text.data(), 1, text.size(), f);
        std::fclose(f);
      }
    }
    g_writer_busy.store(false, std::memory_order_relaxed);
  }
}

// ME3 (2026-12-24): the counters worth a word in a long frame, as they stood when it began.
struct FrameCounters {
  u64 counters[kCounterCount];
  u64 calls[kCallsCount][3];
  void Take() {
    for (unsigned i = 0; i < kCounterCount; ++i) counters[i] = g_counters[i].load(std::memory_order_relaxed);
    for (unsigned i = 0; i < kCallsCount; ++i) {
      calls[i][0] = g_calls[i].n.load(std::memory_order_relaxed);
      calls[i][1] = g_calls[i].ticks.load(std::memory_order_relaxed);
      calls[i][2] = g_calls[i].bytes.load(std::memory_order_relaxed);
    }
  }
  std::string Since(const FrameCounters& a, u64 tick_freq) const {
    struct Name {
      unsigned id;
      const char* what;
    };
    static constexpr Name kCounters[] = {{1, "reads emulated"},          {2, "faults"},
                                         {14, "textures loaded"},        {15, "bytes uploaded"},
                                         {16, "pipelines"},              {17, "memory chunks committed"},
                                         {18, "memory chunks mapped"},   {55, "critical-section host waits"},
                                         {60, "sound dropouts"},         {62, "urgent critical-section waits"},
                                         {63, "us in them"}};
    static constexpr Name kCalls[] = {{kFenceWait, "GPU fence waits"},        {kKickoff, "kickoffs"},
                                      {kNvMapCached, "GPU memory (cached)"},  {kNvMapNoCache, "GPU memory (uncached)"},
                                      {kReserveAddress, "GPU addresses"},     {kMappingGpu, "GPU mappings"},
                                      {kCacheClean, "cache cleans"},          {kQueueBuffer, "window queue"},
                                      {kDequeueBuffer, "window dequeue"}};
    std::string out;
    char text[128];
    for (const Name& n : kCounters) {
      if (counters[n.id] == a.counters[n.id]) continue;
      std::snprintf(text, sizeof(text), "%s%s %llu", out.empty() ? "" : ", ", n.what,
                    (unsigned long long)(counters[n.id] - a.counters[n.id]));
      out += text;
    }
    for (const Name& n : kCalls) {
      if (calls[n.id][0] == a.calls[n.id][0]) continue;
      std::snprintf(text, sizeof(text), "%s%s %llu (%.1f ms", out.empty() ? "" : ", ", n.what,
                    (unsigned long long)(calls[n.id][0] - a.calls[n.id][0]),
                    double(calls[n.id][1] - a.calls[n.id][1]) * 1000.0 / double(tick_freq));
      out += text;
      if (const u64 bytes = calls[n.id][2] - a.calls[n.id][2]) {
        std::snprintf(text, sizeof(text), ", %.2f MB", double(bytes) / 1048576.0);
        out += text;
      }
      out += ")";
    }
    return out;
  }
};

// One thread's registers and return addresses into the buffer. False: it cannot be paused.
bool TakeSample(size_t idx, u32 h, bool extra) {
  if (R_FAILED(svcSetThreadActivity(h, ThreadActivity_Paused))) return false;
  ThreadContext ctx;
  const Result rc = svcGetThreadContext3(&ctx, h);
  if (R_SUCCEEDED(rc) && g_sample_count < g_sample_max) {
    Sample& out = g_samples[g_sample_count++];
    out = {};
    out.pc = ctx.pc.x;
    out.lr = ctx.lr;
    out.slot = static_cast<u16>(idx);
    out.extra = extra ? 1 : 0;
    out.tick = armGetSystemTick();
    // The stack, with the thread still paused: it is our own memory and
    // there are no locks. Only frames within the region of its sp.
    MemoryInfo smi;
    u32 spi = 0;
    if (R_SUCCEEDED(svcQueryMemory(&smi, &spi, ctx.sp)) && (smi.perm & Perm_R)) {
      const u64 lo = smi.addr, hi = smi.addr + smi.size;
      u64 fp = ctx.fp;
      for (size_t k = 0; k < kFrames && fp >= lo && fp + 16 <= hi && (fp & 7) == 0; ++k) {
        out.frames[k] = reinterpret_cast<const u64*>(fp)[1];
        const u64 next = reinterpret_cast<const u64*>(fp)[0];
        if (next <= fp) {
          break;
        }
        fp = next;
      }
    }
  }
  svcSetThreadActivity(h, ThreadActivity_Runnable);
  return true;
}

void ProfilerMain(void*) {
  const u64 tick_freq = armGetSystemTickFreq();

  /*
   * The overlay first, without waiting for kStartDelayNs. Those 8 seconds are for stack sampling and
   * the first report (which read the SD and pause threads), not for this: publishing FPS and
   * resolution is a few bytes in shared memory, and it has to show already at the first splash screen.
   * During warm-up the tick keeps running every second, so attaching the block is also retried if
   * SaltyNX is slow.
   */
  TicOverlay overlay;
  const u64 start = armGetSystemTick();
  std::fprintf(stderr, "[perf] profiler thread started; overlay boot\n");  // ME2 (2026-10-26): where it stops
  overlay.Boot(start);
  std::fprintf(stderr, "[perf] overlay booted; warm-up\n");
  const u64 warmup = (kStartDelayNs / 1000000ULL) * tick_freq / 1000ULL;
  while (armGetSystemTick() - start < warmup) {
    __real_svcSleepThread(kPassiveIntervalNs);
    overlay.Step(armGetSystemTick(), tick_freq, false);
  }

  // Invasive sampling is only enabled explicitly, for diagnostics.
  // The normal mode keeps FPS, CPU and counters, without stopping the game.
  bool sample_stacks = false;
  if (FILE* flag = std::fopen(StackFlagPath().c_str(), "r")) {
    sample_stacks = true;
    std::fclose(flag);
  }
  // Or the title's cvar switch_profile_stacks: a toml key travels with the configuration, a flag file is easily left
  // behind when only the NRO is copied. Read by name (rex/cvar.h needs include paths this file is not built with).
  // When the configuration sets the cvar, it wins: an explicit false turns sampling off even with an old flag file
  // left on the card (copying a new package over the folder never deletes it), so a verify config stays unsampled.
  // The flag file only decides while the cvar is at its compiled default (or the title has no such cvar).
  {
    const std::string v = rex::cvar::GetFlagByName("switch_profile_stacks");
    const bool set_explicitly = static_cast<int>(rex::cvar::GetFlagSource("switch_profile_stacks")) != 0;
    if (v == "true" || v == "1") {
      sample_stacks = true;
    } else if (set_explicitly) {
      sample_stacks = false;
    }
  }

  // sa2-nx (2026-10-08): the report file only with the title's cvar switch_profile_report on (read by name like the
  // one above; a title without it keeps the report). Off, nothing is written to logs/rex/ and nothing is sampled; the
  // overlay's FPS and resolution keep going.
  const bool report = rex::cvar::GetFlagByName("switch_profile_report") != "false";
  {
    const std::string top = rex::cvar::GetFlagByName("switch_profile_stacks_top");
    g_stacks_top = std::max(0, std::min(16, std::atoi(top.c_str())));
    const std::string always = rex::cvar::GetFlagByName("switch_profile_stacks_always");
    for (size_t start = 0; start <= always.size();) {
      size_t end = always.find(',', start);
      if (end == std::string::npos) end = always.size();
      std::string item = always.substr(start, end - start);
      while (!item.empty() && (item.front() == ' ' || item.front() == '"')) item.erase(item.begin());
      while (!item.empty() && (item.back() == ' ' || item.back() == '"')) item.pop_back();
      if (!item.empty()) g_stacks_always.push_back(item);
      start = end + 1;
    }
  }
  // me2-nx-deko (2026-11-02): the report's period, switch_profile_report_s (default 10 s).
  u64 report_seconds = kReportSeconds;
  {
    const int s = std::atoi(rex::cvar::GetFlagByName("switch_profile_report_s").c_str());
    if (s >= 5 && s <= 600) report_seconds = u64(s);
  }
  if (!report) sample_stacks = false;
  // me2-nx-deko (2026-11-06, from renut-nx 1.0.2): the TLB test (switch_tlb_test_s), once, this many seconds in.
  const u64 tlb_test_s = u64(std::max(0, std::atoi(rex::cvar::GetFlagByName("switch_tlb_test_s").c_str())));
  bool tlb_test_done = tlb_test_s == 0;

  // ME3 (2026-12-22): see WriteFreeze. Alone it does not work together with the constant sampling.
  // ME3 (2026-12-24): switch_profile_long_frame_ms does, and then the freezes are kept too. It needs the report: that is
  // where the busiest threads come from.
  const u64 long_ms =
      report ? u64(std::max(0, std::atoi(rex::cvar::GetFlagByName("switch_profile_long_frame_ms").c_str()))) : 0;
  const u64 freeze_ms = sample_stacks && !long_ms
                            ? 0
                            : u64(std::max(0, std::atoi(rex::cvar::GetFlagByName("switch_profile_freeze_ms").c_str())));
  constexpr u64 kFirstFrame = 600;          // not the start-up
  constexpr int kMaxFreezes = 40;           // a session's file stays small
  constexpr size_t kFreezeSamples = 15000;  // about 15 s: a loading screen needs no more
  if (sample_stacks || long_ms || freeze_ms) {
    g_sample_max = sample_stacks ? kMaxSamples : kMaxEventSamples;
    g_samples = static_cast<Sample*>(std::calloc(g_sample_max, sizeof(Sample)));
    if (sample_stacks) g_report_samples = static_cast<Sample*>(std::calloc(g_sample_max, sizeof(Sample)));
    if (!g_samples || (sample_stacks && !g_report_samples)) {
      std::fprintf(stderr, "[perf] no memory for the samples: nothing is sampled\n");
      std::free(g_samples);
      std::free(g_report_samples);
      g_samples = g_report_samples = nullptr;
      g_sample_max = 0;
      sample_stacks = false;
    }
  }
  const bool events = g_samples && (long_ms || freeze_ms);
  rex::ui::long_frames::Watch watch(tick_freq, u32(long_ms ? long_ms : freeze_ms), long_ms != 0, kFirstFrame);
  rex::ui::long_frames::Quota quota(tick_freq, 8, 300);
  std::fprintf(stderr, "[perf] warm-up done: report %s, stack sampling %s, file %s\n", report ? "on" : "off",
               sample_stacks ? "on" : "off", ReportPath().c_str());
  if (events && long_ms)
    std::fprintf(stderr, "[perf] frames of %llu ms or more go to rex_long_frames.log\n", (unsigned long long)long_ms);
  if (events && freeze_ms)
    std::fprintf(stderr, "[perf] frames of %llu ms or more go to rex_freezes.log\n", (unsigned long long)freeze_ms);

  // The console overlays read from SaltyNX's shared memory. That is already running from second
  // zero (see the warm-up loop above); only the normal loop continues here.
  if (report || events) {
    g_writer_args = {report, events ? long_ms : 0};
    Result rc = MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
    // Born at the game's priority if the system takes nothing lower; WriterMain sets both itself.
    for (const int p : {0x3F, 0x3B, 0x2C}) {
      rc = __real_threadCreate(&g_writer_thread, WriterMain, nullptr, nullptr, 0x20000, p, -2);
      if (R_SUCCEEDED(rc)) break;
    }
    if (R_SUCCEEDED(rc)) {
      Register(g_writer_thread.handle);
      RexSwitchPerfSetThreadName(g_writer_thread.handle, "perf writer");
      threadStart(&g_writer_thread);
    } else {
      std::fprintf(stderr, "[perf] no writer thread (0x%X): no reports, nothing sampled\n", rc);
      while (true) {
        __real_svcSleepThread(kPassiveIntervalNs);
        overlay.Step(armGetSystemTick(), tick_freq, true);
      }
    }
  }

  u64 report_start = armGetSystemTick();
  const u64 loop_start = report_start;  // me2-nx-deko (2026-11-06): switch_tlb_test_s
  int freezes = 0;
  u32 records = 0;
  FrameCounters at_start{}, at_end{};
  u64 sampled_since = 0, next_watch = 0, next_sweep = 0;
  const auto ms_ticks = [&](u64 ms) { return ms * tick_freq / 1000; };

  size_t rr = 0;
  while (true) {
    const bool room = g_sample_count < (sample_stacks ? g_sample_max : std::min(g_sample_max, kFreezeSamples));
    __real_svcSleepThread(sample_stacks || (watch.sampling() && room) ? kSampleIntervalNs
                          : events && long_ms                         ? 10 * kSampleIntervalNs
                                                                      : kPassiveIntervalNs);
    if (events) {
      const u64 frames = g_counters[0].load(std::memory_order_acquire);
      const u64 present = g_present_tick.load(std::memory_order_relaxed);
      const u64 now = armGetSystemTick();
      const auto step = watch.Poll(now, frames, present);
      if (step.begin) {
        if (!sample_stacks) g_sample_count = 0;
        sampled_since = now;
        next_watch = next_sweep = 0;
      }
      if (step.new_frame) {
        // An event for the writer: the frame's samples, and what its threads and the counters did in it.
        const bool freeze = step.record && freeze_ms && step.to - step.from >= ms_ticks(freeze_ms) && freezes < kMaxFreezes;
        const bool keep = step.record && long_ms && quota.Take(now);
        const bool gap = step.gap_s > 0.0 && long_ms && frames >= kFirstFrame;
        if (freeze || keep || gap) {
          Event e;
          e.long_frame = keep;
          e.freeze = freeze;
          e.gap_s = step.gap_s;
          e.record.when = WallClock();
          if (freeze) ++freezes;
          if (step.record) {
            e.record.number = keep ? ++records : records;
            e.record.skipped = keep ? quota.TakeSkipped() : 0;
            e.record.frame = step.frame;
            e.record.from = step.from;
            e.record.to = step.to;
            e.record.usual_ms = watch.usual_ticks() * 1000.0 / double(tick_freq);
            at_end.Take();
            e.record.notes = at_end.Since(at_start, tick_freq);
            char text[128];
            const u64 last = g_writer_last.load(std::memory_order_relaxed);
            std::snprintf(text, sizeof(text), "%sour own writer: %s, last report began %.1f s before", 
                          e.record.notes.empty() ? "" : "; ",
                          g_writer_busy.load(std::memory_order_relaxed) ? "at work" : "idle",
                          last && last < now ? double(now - last) / double(tick_freq) : -1.0);
            e.record.notes += text;
            size_t from = g_sample_count;
            while (from > 0 && g_samples[from - 1].tick >= step.from) --from;
            e.record.samples.assign(g_samples + from, g_samples + g_sample_count);
            bool seen[kMaxThreads] = {};
            for (const Sample& m : e.record.samples) seen[m.slot] = true;
            for (int followed = 1; followed >= 0; --followed) {
              for (size_t i = 0; i < kMaxThreads; ++i) {
                Slot& s = g_slots[i];
                const u32 h = s.handle.load();
                const bool has_time = s.watch && s.frame_handle == h;
                if (!h || !seen[i] || has_time != (followed != 0)) continue;
                rex::ui::long_frames::ThreadInfo t;
                t.slot = static_cast<u16>(i);
                t.name = s.name;
                u64 ticks = 0;
                if (has_time && R_SUCCEEDED(svcGetInfo(&ticks, InfoType_ThreadTickCount, h, UINT64_MAX)))
                  t.ran_ms = double(ticks - s.frame_ticks) * 1000.0 / double(tick_freq);
                s32 priority = -1, core = -1;
                u64 mask = 0;
                svcGetThreadPriority(&priority, h);
                svcGetThreadCoreMask(&core, &mask, h);
                t.priority = priority;
                t.core = core;
                t.mask = mask;
                e.record.threads.push_back(std::move(t));
              }
            }
          }
          std::lock_guard lock(g_events_mutex);
          if (g_events.size() < kMaxEvents) g_events.push_back(std::move(e));
          else ++g_events_lost;
        }
        if (!sample_stacks) g_sample_count = 0;
        // The next frame starts here.
        at_start.Take();
        for (auto& s : g_slots) {
          const u32 h = s.handle.load();
          s.frame_handle = 0;
          if (h && s.watch && R_SUCCEEDED(svcGetInfo(&s.frame_ticks, InfoType_ThreadTickCount, h, UINT64_MAX)))
            s.frame_handle = h;
        }
      }
    }

    // me2-nx-deko (2026-10-31, switch_profile_stacks_top): with a focus set (the busiest threads of the last report)
    // every one of them is sampled at each tick; before the first report (no set yet), and without it, one thread of all
    // in turn as before.
    bool focused = false;
    if (sample_stacks && g_stacks_top > 0) {
      for (const auto& s : g_slots) focused = focused || s.focus;
    }
    const bool late = watch.sampling() && room;
    size_t sampled_this_tick = 0;
    for (size_t tries = 0; (sample_stacks || (late && !long_ms)) && tries < kMaxThreads; ++tries) {
      const size_t idx = rr;
      rr = (rr + 1) % kMaxThreads;
      Slot& s = g_slots[idx];
      const u32 h = s.handle.load();
      if (!h || !s.busy || (focused && !s.focus)) {
        continue;
      }
      if (!TakeSample(idx, h, false)) break;
      if (!focused || ++sampled_this_tick >= std::max(g_focus_count.load(), size_t(g_stacks_top))) break;
    }
    // ME3 (2026-12-24): inside a long frame the followed threads at every tick, and all threads every 25 ms: whoever
    // holds what the game waits for need not be busy. After a second (a loading screen) ten times and four times less.
    if (late && long_ms) {
      const u64 now = armGetSystemTick();
      const bool old = now - sampled_since > tick_freq;
      const bool sweep = now >= next_sweep, watched = now >= next_watch;
      if (sweep) next_sweep = now + ms_ticks(old ? 100 : 25);
      if (watched) next_watch = now + (old ? ms_ticks(10) : 0);
      for (size_t i = 0; i < kMaxThreads && (sweep || watched); ++i) {
        Slot& s = g_slots[i];
        const u32 h = s.handle.load();
        if (h && !(focused && s.focus) && (sweep || s.watch)) TakeSample(i, h, true);
      }
    }

    const u64 now = armGetSystemTick();
    // Once per second, FPS and resolution for the overlay (the profile report runs every 10 s).
    overlay.Step(now, tick_freq, true);
    if (!tlb_test_done && now - loop_start >= tlb_test_s * tick_freq) {
      tlb_test_done = true;
      RexGmLatencyTest([](const char* line) { std::fprintf(stderr, "%s\n", line); });
      watch.Awake(armGetSystemTick());  // the test's own time is not a gap
    }
    // The report is the writer's; if it is still at the last one, this one waits (and takes the longer interval).
    if (report && !watch.sampling() && now - report_start >= report_seconds * tick_freq &&
        !g_report_pending.load(std::memory_order_acquire)) {
      if (sample_stacks) {
        std::swap(g_samples, g_report_samples);
        g_report_count = g_sample_count;
        g_sample_count = 0;
      }
      report_start = now;
      g_report_pending.store(true, std::memory_order_release);
    }
  }
}

/* Priority 102: after switch_crash_hooks.c, before the SDK. */
__attribute__((constructor(102))) void StartProfiler() {
  g_base = reinterpret_cast<u64>(&_start);
  MemoryInfo mi;
  u32 page_info = 0;
  if (R_SUCCEEDED(svcQueryMemory(&mi, &page_info, g_base))) {
    g_text_lo = mi.addr;
    g_text_hi = mi.addr + mi.size;
  }
  Register(envGetMainThreadHandle());
  std::strncpy(g_slots[0].name, "main (UI)", sizeof(g_slots[0].name) - 1);
  // 0x2A: above everything in the game (audio runs at 0x2B), so the samples
  // are taken on time. It sleeps almost all the time.
  if (R_SUCCEEDED(__real_threadCreate(&g_thread, ProfilerMain, nullptr, nullptr, 0x10000, 0x2A,
                                      -2))) {
    threadStart(&g_thread);
  }
}

}  // namespace

extern "C" {

Result __wrap_threadCreate(Thread* t, ThreadFunc entry, void* arg, void* stack_mem,
                           size_t stack_sz, int prio, int cpuid) {
  const Result rc = __real_threadCreate(t, entry, arg, stack_mem, stack_sz, prio, cpuid);
  if (R_SUCCEEDED(rc) && t) {
    Register(t->handle);
  }
  return rc;
}

Result __wrap_threadClose(Thread* t) {
  if (t) {
    Unregister(t->handle);
  }
  return __real_threadClose(t);
}

/* libnx calls that cost IPC or walk memory. See g_calls. */
Result __wrap_nvFenceWait(NvFence* f, s32 timeout_us) {
  const u64 from = armGetSystemTick();
  const Result rc = __real_nvFenceWait(f, timeout_us);
  Note(timeout_us == 0 ? kFenceQuery : kFenceWait, from);
  return rc;
}

// ME2 (2026-11-12, backported from the Dunwall port): deko3d aborts on a failed kickoff without its result; the
// renderer's hook (plume_deko3d.cpp, weak: none in a build without it) logs the result and what was submitted first.
extern "C" void rex_switch_kickoff_failed(NvGpuChannel* c, u32 entries, Result rc) __attribute__((weak));

// ME2 (2026-11-14, from the Dunwall port 2026-11-13): told once a kickoff that found the GPU's command ring full went
// through on a retry (plume_deko3d.cpp logs it).
extern "C" void rex_switch_kickoff_retried(u32 entries, u32 tries, u64 waited_us) __attribute__((weak));

// ME2 (2026-11-14, from the Dunwall port 2026-11-13, the level-load "GPU timeout" 0xD5C): the channel's hardware ring
// holds GPFIFO_QUEUE_SIZE (2048) entries (libnx nvGpuChannelCreate). When the CPU is further ahead than that (texture
// streaming at a level load: Dunwall had ~8,400 pieces of work queued), the submit finds no room and the driver says
// "try again" (EAGAIN), which nvservices returns as Timeout (libnx 0xD5C); deko3d then aborted the game. It is not a GPU
// hang: the breadcrumbs showed the GPU still finishing work up to the failure. So a Timeout is retried while the GPU
// drains the ring; only after kKickoffRetryLimitUs is it a real failure (then logged as before).
constexpr u64 kKickoffRetryLimitUs = 20'000'000;

Result __wrap_nvGpuChannelKickoff(NvGpuChannel* c) {
  const u32 entries = c ? c->num_entries : 0;
  const u32 fenceIncr = c ? c->fence_incr : 0;
  const u64 from = armGetSystemTick();
  Result rc = __real_nvGpuChannelKickoff(c);
  u32 tries = 1;
  while (c && R_FAILED(rc) && R_MODULE(rc) == Module_LibnxNvidia && R_DESCRIPTION(rc) == LibnxNvidiaError_Timeout &&
         armTicksToNs(armGetSystemTick() - from) / 1000 < kKickoffRetryLimitUs) {
    // The same entries again (libnx keeps them on a failure; restored should a version clear them: nothing appends
    // in between, the array still holds them).
    if (c->num_entries == 0 && entries != 0) {
      c->num_entries = entries;
      c->fence_incr = fenceIncr;
    }
    svcSleepThread(tries < 20 ? 100'000ll : 1'000'000ll);  // 0.1 ms, then 1 ms
    rc = __real_nvGpuChannelKickoff(c);
    ++tries;
  }
  Note(kKickoff, from);
  if (tries > 1 && R_SUCCEEDED(rc) && rex_switch_kickoff_retried)
    rex_switch_kickoff_retried(entries, tries, armTicksToNs(armGetSystemTick() - from) / 1000);
  if (R_FAILED(rc) && rex_switch_kickoff_failed) rex_switch_kickoff_failed(c, entries, rc);
  return rc;
}

// ME2 (2026-11-12, backported from the Dunwall port): at most kMaxKickoffEntries gpfifo entries a kickoff. libnx
// kicks off by itself only when its 2048-entry queue is nearly full (deko3d appends with threshold 0), and Ryujinx
// refuses a large kickoff (Dunwall: a loading screen's frame of 591 entries failed with NvResult 1, libnx 0x559, and
// deko3d aborted the game; 269 went through). The console takes either. Kicking off earlier is what libnx does at its
// own threshold: the same commands, in order, the fence increments with the entries they follow.
constexpr u32 kMaxKickoffEntries = 256;

Result __wrap_nvGpuChannelAppendEntry(NvGpuChannel* c, iova_t start, size_t num_cmds, u32 flags, u32 flush_threshold) {
  if (c && c->num_entries >= kMaxKickoffEntries) {
    const Result rc = nvGpuChannelKickoff(c);  // through the wrapper above (--wrap)
    if (R_FAILED(rc)) return rc;
  }
  return __real_nvGpuChannelAppendEntry(c, start, num_cmds, flags, flush_threshold);
}

/*
 * Ultimate base port 282 (2026-12-11 into me3-nx), from blur-nx (2026-11-23, the boot crash of 17:32:19): deko3d's
 * dkMemBlockCreate aborts the process when nvMapCreate or the GPU mapping (nvAddressSpaceMap ->
 * nvioctlNvhostAsGpu_MapBufferEx) fails: its MemBlock::initialize returns DkResult_Fail and dkMemBlockCreate calls RaiseError -> diagAbortWithResult (2359-0001),
 * with no failure path for the caller. It failed as the title screen loaded, three audout appends refused as ring-full
 * (0x1099: the audio service had stopped taking buffers) just before, as in the 11-13 21:16 crash during a race load.
 * So a failed call is made again, after waits of 1, 2, 4 ... 250 ms, for up to switch_nv_map_retry_ms (libnx's
 * nvMapCreate closes its handle when it fails; a GPU mapping that failed leaves nothing behind), and each failure, saved
 * or not, is reported through RexSwitchNvRetryLogHook (plume's deko3d log) with the result codes, the time, the
 * process's unused memory and its count of memory regions. The last one is kept for __wrap_diagAbortWithResult below.
 */
void (*RexSwitchNvRetryLogHook)(const char* line) = nullptr;

struct RexNvFailure {
  u32 seq, which;           // which: 1 nvMapCreate, 2 the GPU mapping (MapBufferEx)
  u32 rc_first, rc_last;    // the first failure, the last call's result
  u32 calls, ok, ms;        // calls made, whether the last succeeded, the time from the first failure
  u32 flags_kind;           // nvMapCreate: kind | cacheable << 31; MapBufferEx: flags | kind << 16
  u64 size, addr;           // nvMapCreate: the CPU address; MapBufferEx: the nvmap handle
};
static std::atomic<u32> g_rex_nv_fail_seq{0};
static RexNvFailure g_rex_nv_last_fail{};
static std::atomic<s64> g_rex_nv_retry_ms{-1};

static u32 RexNvRetryBudgetMs(void) {
  s64 v = g_rex_nv_retry_ms.load(std::memory_order_relaxed);
  if (v < 0) {
    const std::string s = rex::cvar::GetFlagByName("switch_nv_map_retry_ms");
    v = s.empty() ? 10000 : std::strtol(s.c_str(), nullptr, 10);
    if (v < 0) v = 0;
    g_rex_nv_retry_ms.store(v, std::memory_order_relaxed);
  }
  return static_cast<u32>(v);
}

// blur_nv_fail_inject (Blur's cvar, a test): every this many pins and GPU mappings, the first call is failed here
// (LibnxNvidiaError_Timeout, without reaching nvservices) so the second tries above are seen to work. Read at the first
// call (the config is loaded before deko3d's device is made).
static std::atomic<s64> g_rex_nv_inject{-1};
static std::atomic<u32> g_rex_nv_inject_calls{0};
static bool RexNvInjectFailure(void) {
  s64 k = g_rex_nv_inject.load(std::memory_order_relaxed);
  if (k < 0) {
    const std::string s = rex::cvar::GetFlagByName("blur_nv_fail_inject");
    k = s.empty() ? 0 : std::strtol(s.c_str(), nullptr, 10);
    if (k < 0) k = 0;
    g_rex_nv_inject.store(k, std::memory_order_relaxed);
  }
  return k > 0 && (g_rex_nv_inject_calls.fetch_add(1, std::memory_order_relaxed) + 1) % static_cast<u32>(k) == 0;
}

// The process's memory regions as svcQueryMemory lists them (the kernel's blocks after merging), and those with an
// attribute set (device-shared, uncached, locked).
static void RexCountMemoryRegions(u32& regions, u32& with_attr) {
  regions = with_attr = 0;
  MemoryInfo mi;
  u32 page_info = 0;
  u64 addr = 0;
  while (regions < 200000) {
    if (R_FAILED(svcQueryMemory(&mi, &page_info, addr)) || mi.size == 0) break;
    ++regions;
    if (mi.type != MemType_Unmapped && mi.attr != 0) ++with_attr;
    const u64 next = mi.addr + mi.size;
    if (next <= addr) break;
    addr = next;
  }
}

}  // extern "C" (a template cannot have C linkage)
template <typename Call>
static Result RexNvRetry(u32 which, Result rc, u64 size, u64 addr, u32 flags_kind, Call&& call) {
  const u64 t0 = armGetSystemTick();
  const u32 budget = RexNvRetryBudgetMs();
  const Result first = rc;
  u32 calls = 1;
  u64 wait_ms = 1;
  while (R_FAILED(rc)) {
    const u64 spent = armTicksToNs(armGetSystemTick() - t0) / 1000000ULL;
    if (spent >= budget) break;
    __real_svcSleepThread(static_cast<s64>(std::min<u64>(wait_ms, budget - spent)) * 1000000LL);
    wait_ms = std::min<u64>(wait_ms * 2, 250);
    rc = call();
    ++calls;
  }
  RexNvFailure f{};
  f.seq = g_rex_nv_fail_seq.fetch_add(1, std::memory_order_relaxed) + 1;
  f.which = which;
  f.rc_first = first;
  f.rc_last = rc;
  f.calls = calls;
  f.ok = R_SUCCEEDED(rc) ? 1 : 0;
  f.ms = static_cast<u32>(armTicksToNs(armGetSystemTick() - t0) / 1000000ULL);
  f.flags_kind = flags_kind;
  f.size = size;
  f.addr = addr;
  g_rex_nv_last_fail = f;
  if (RexSwitchNvRetryLogHook) {
    u64 total = 0, used = 0;
    svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    u32 regions = 0, with_attr = 0;
    RexCountMemoryRegions(regions, with_attr);
    char line[384];
    snprintf(line, sizeof(line),
             "nv failure %u: %s of %" PRIu64 " KiB (%s 0x%" PRIx64 ", 0x%X) failed with 0x%X (%04u-%04u): %s after "
             "%u calls in %u ms (the last 0x%X); process %" PRIu64 " MB unused, %u memory regions (%u with an attribute)",
             f.seq, which == 1 ? "nvMapCreate" : "the GPU mapping", size >> 10, which == 1 ? "at" : "nvmap handle",
             addr, flags_kind, first, 2000 + R_MODULE(first), R_DESCRIPTION(first),
             f.ok ? "made" : "STILL FAILING", calls, f.ms, rc, total > used ? (total - used) >> 20 : 0, regions,
             with_attr);
    RexSwitchNvRetryLogHook(line);
  }
  return rc;
}
extern "C" {

Result __wrap_nvMapCreate(NvMap* m, void* cpu_addr, u32 size, u32 align, NvKind kind, bool is_cpu_cacheable) {
  const u64 from = armGetSystemTick();
  Result rc = RexNvInjectFailure() ? MAKERESULT(Module_LibnxNvidia, LibnxNvidiaError_Timeout)
                                   : __real_nvMapCreate(m, cpu_addr, size, align, kind, is_cpu_cacheable);
  if (R_FAILED(rc)) {
    rc = RexNvRetry(1, rc, size, reinterpret_cast<u64>(cpu_addr),
                    static_cast<u32>(kind) | (is_cpu_cacheable ? 0x80000000u : 0u),
                    [&] { return __real_nvMapCreate(m, cpu_addr, size, align, kind, is_cpu_cacheable); });
  }
  Note(is_cpu_cacheable ? kNvMapCached : kNvMapNoCache, from, size);
  return rc;
}

/*
 * blur-nx (2026-11-23): deko3d's errors end in diagAbortWithResult, which writes nothing: the 17:32:19 crash left an
 * empty rex_crash.log, and Atmosphère's report dumps only the first 0x100 bytes of the thread's TLS (plume's DKBLOCK1
 * crumb is at 0x138; me3-nx's plume keeps no crumb there: those bytes are whatever the TLS holds). Here
 * rex_crash.log is written first (the reason with the last nv failure, the stack, the recent stderr), and a record ("RXABORT1": the result, the last nv failure, the crumb) is left in this frame, which the
 * report's stack dump (0x100 bytes from the break's stack pointer, 32 below this frame) shows. abort() and the exit hook
 * (Module_Libnx 101 and 103) have written rex_crash.log already.
 */
void __real_diagAbortWithResult(Result res) NX_NORETURN;
void RexSwitchCrashLog(const char* reason, const ThreadExceptionDump* ctx, u64 stack, u64 pc);

static __attribute__((noinline)) void RexAbortReport(Result res, u64 frame, u64 pc) {
  if (R_MODULE(res) == Module_Libnx && (R_DESCRIPTION(res) == 101 || R_DESCRIPTION(res) == 103)) return;
  const RexNvFailure f = g_rex_nv_last_fail;
  char reason[320];
  if (f.seq) {
    snprintf(reason, sizeof(reason),
             "diagAbortWithResult(0x%X = %04u-%04u); the last nv failure (%u): %s of %" PRIu64 " KiB, 0x%" PRIx64
             ", 0x%X: 0x%X first, 0x%X last, %u calls, %u ms, %s",
             res, 2000 + R_MODULE(res), R_DESCRIPTION(res), f.seq, f.which == 1 ? "nvMapCreate" : "the GPU mapping",
             f.size >> 10, f.addr, f.flags_kind, f.rc_first, f.rc_last, f.calls, f.ms, f.ok ? "made" : "not made");
  } else {
    snprintf(reason, sizeof(reason), "diagAbortWithResult(0x%X = %04u-%04u); no nv failure before it", res,
             2000 + R_MODULE(res), R_DESCRIPTION(res));
  }
  RexSwitchCrashLog(reason, NULL, frame, pc);
}

NX_NORETURN void __wrap_diagAbortWithResult(Result res) {
  struct Record {
    char magic[8];
    u32 res;
    RexNvFailure nv;
    u8 crumb[0x44];
  };
  volatile Record r;
  const char magic[8] = {'R', 'X', 'A', 'B', 'O', 'R', 'T', '1'};
  for (int i = 0; i < 8; ++i) r.magic[i] = magic[i];
  r.res = res;
  const RexNvFailure f = g_rex_nv_last_fail;
  const u8* fb = reinterpret_cast<const u8*>(&f);
  volatile u8* rb = reinterpret_cast<volatile u8*>(&r.nv);
  for (size_t i = 0; i < sizeof(f); ++i) rb[i] = fb[i];
  const volatile u8* tls = static_cast<const volatile u8*>(armGetTls()) + 0x138;
  for (size_t i = 0; i < sizeof(r.crumb); ++i) r.crumb[i] = tls[i];
  RexAbortReport(res, reinterpret_cast<u64>(__builtin_frame_address(0)),
                 reinterpret_cast<u64>(__builtin_return_address(0)));
  __asm__ volatile("" : : "r"(&r) : "memory");
  __real_diagAbortWithResult(res);
}


Result __wrap_nvAddressSpaceAllocFixed(NvAddressSpace* a, bool sparse, u64 size, iova_t iova) {
  const u64 from = armGetSystemTick();
  const Result rc = __real_nvAddressSpaceAllocFixed(a, sparse, size, iova);
  Note(kReserveAddress, from, size);
  return rc;
}

Result __wrap_nvioctlNvhostAsGpu_MapBufferEx(u32 fd, u32 flags, u32 kind, u32 nvmap_handle, u32 page_size,
                                             u64 buffer_offset, u64 mapping_size, u64 input_offset, u64* offset) {
  const u64 from = armGetSystemTick();
  Result rc = RexNvInjectFailure() ? MAKERESULT(Module_LibnxNvidia, LibnxNvidiaError_Timeout)
                                   : __real_nvioctlNvhostAsGpu_MapBufferEx(fd, flags, kind, nvmap_handle, page_size,
                                                                           buffer_offset, mapping_size, input_offset,
                                                                           offset);
  if (R_FAILED(rc)) {  // ultimate base port 282 (blur-nx, 2026-11-23): see RexNvRetry
    rc = RexNvRetry(2, rc, mapping_size, nvmap_handle, (flags & 0xFFFF) | (kind << 16), [&] {
      return __real_nvioctlNvhostAsGpu_MapBufferEx(fd, flags, kind, nvmap_handle, page_size, buffer_offset,
                                                   mapping_size, input_offset, offset);
    });
  }
  Note(kMappingGpu, from, mapping_size);
  return rc;
}

void __wrap_armDCacheClean(void* addr, size_t size) {
  const u64 from = armGetSystemTick();
  __real_armDCacheClean(addr, size);
  Note(kCacheClean, from, size);
}

/*
 * The presentation interval (sa2_interval_swap).
 *
 * It is reapplied on every present, not when the chain is created, on purpose: the WSI sets it to 1
 * when creating the swapchain, and the chain is recreated when switching from docked to handheld.
 * With 0 nothing is touched and the swapchain mode rules (IMMEDIATE -> interval 0).
 *
 * libnx only accepts interval 0 if the NWindow has three or more buffers; the Horizon WSI always
 * configures exactly 3, so the condition holds. 2 is always accepted.
 *
 * Warning: it is 0 and must stay that way. Measured: with the current frame time, setting 2 sends
 * 22 % of the frames to 66.7 ms. It only makes sense with a median frame time below 31 ms.
 */
std::atomic<unsigned> g_interval_swap{0};

Result __wrap_nwindowQueueBuffer(NWindow* nw, s32 slot, const NvMultiFence* fence) {
  const u64 from = armGetSystemTick();
  const unsigned request = g_interval_swap.load(std::memory_order_relaxed);
  if (request != 0 && nw != nullptr && nw->swap_interval != request) {
    nwindowSetSwapInterval(nw, request);
  }
  const Result rc = __real_nwindowQueueBuffer(nw, slot, fence);
  Note(kQueueBuffer, from);
  return rc;
}

Result __wrap_bqDequeueBuffer(Binder* b, bool async, u32 width, u32 height, s32 format, u32 usage, s32* buf,
                              NvMultiFence* fence) {
  const u64 from = armGetSystemTick();
  const Result rc = __real_bqDequeueBuffer(b, async, width, height, format, usage, buf, fence);
  Note(kDequeueBuffer, from);
  return rc;
}

void __wrap_svcSleepThread(s64 nano) {
  const u64 from = armGetSystemTick();
  __real_svcSleepThread(nano);
  Note(nano == 0 ? kSleep0 : nano < 0 ? kSleepYield : nano <= 1000000 ? kSleepShort : kSleepLong, from);
}

/*
 * Counters: 0 = guest present, 1 = read emulated through the shadow,
 * 2 = fault resolved by an SDK handler, 3 = retry emulated through the
 * shadow, 4 = SEH. 28..32 = draws per surface width from IssueDraw
 * (1600 or more, 1280-1599, 640-1279, 256-639, under 256).
 */
// A long frame, in armGetSystemTick ticks (see WindowHitch).
void RexSwitchPerfHitch(u64 start, u64 end) {
  const u32 i = g_num_hitches.fetch_add(1);
  if (i < kMaxHitches) {
    g_hitches[i] = {start, end};
  }
}

void RexSwitchPerfGc(u64 start, u64 end) {
  const u32 i = g_num_gcs.fetch_add(1);
  if (i < kMaxHitches) {
    g_gcs[i] = {start, end};
  }
}

void RexSwitchPerfExclusiveCore(int core) {
  // 10 + K: core K, light guest threads allowed on it too.
  // 10 + K: light guest threads allowed on K; 20 + K: the render thread raised above the ring thread.
  // Both may be combined: 30 + K.
  if (core < 0) return;
  g_core_render.store(core >= 20, std::memory_order_relaxed);
  g_light_core.store((core % 20) >= 10, std::memory_order_relaxed);
  g_exclusive_core.store(core % 10, std::memory_order_relaxed);
}

void RexSwitchPerfResolution(unsigned w, unsigned h) {
  g_resolution.store(((w & 0xFFFF) << 16) | (h & 0xFFFF), std::memory_order_relaxed);
}

// See g_interval_swap, next to the nwindowQueueBuffer wrapper. 0 = touch nothing (the normal case).
void RexSwitchPerfIntervalSwap(unsigned vblanks) {
  g_interval_swap.store(vblanks, std::memory_order_relaxed);
}

void RexSwitchPerfCount(unsigned id) {
  if (id == 0) g_present_tick.store(armGetSystemTick(), std::memory_order_relaxed);  // before the count: Watch::Poll
  if (id < kCounterCount) {
    g_counters[id].fetch_add(1, std::memory_order_release);
  }
  if (id == 0) {
    // Counter 0 is presents. The console overlay clears the "alive" mark and the resolution mark and
    // only waits 100 ms, so it has to be answered on every frame, not once per second. It is writing a
    // few bytes to shared memory.
    const uint32_t res = g_resolution.load(std::memory_order_relaxed);
    rex::ui::switch_saltynx::Beat(res >> 16, res & 0xFFFF);
  }
}

/*
 * 5 draws, 6 scissor area of the draws (pixels), 7 queue submissions,
 * 9 resolves, 10 resolve area, 11 render target transfer calls,
 * 12 render targets transferred, 13 transfer draws, 14 textures loaded,
 * 15 shared memory bytes uploaded, 16 pipelines created, 17 physical memory
 * chunks committed on touch, 18 chunks mapped into a view on touch,
 * 21 clipped audio samples, 22 audio buffers with a peak of 0.98 or more.
 */
void RexSwitchPerfAdd(unsigned id, u64 value) {
  if (id < kCounterCount) {
    g_counters[id].fetch_add(value, std::memory_order_relaxed);
  }
}

/* max counter (23 = audio mix peak in ten-thousandths; the report resets it to 0). */
void RexSwitchPerfMax(unsigned id, u64 value) {
  if (id >= kCounterCount) {
    return;
  }
  u64 actual = g_counters[id].load(std::memory_order_relaxed);
  while (value > actual && !g_counters[id].compare_exchange_weak(actual, value, std::memory_order_relaxed)) {
  }
}

/*
 * Bits: 1 draws, 2 transfers, 4 resolves, 8 texture loads,
 * 16 presentation effect, 32 tiled dispatch.
 */
bool RexSwitchPerfSkip(unsigned bit) {
  return (g_skip_mask.load(std::memory_order_relaxed) & bit) != 0;
}

void RexSwitchPerfSetThreadName(u32 handle, const char* name) {
  if (!handle || !name) {
    return;
  }
  for (auto& s : g_slots) {
    if (s.handle.load() == handle) {
      char tmp[sizeof(s.name)]{};
      std::strncpy(tmp, name, sizeof(tmp) - 1);
      std::memcpy(s.name, tmp, sizeof(tmp));
      return;
    }
  }
}

}  // extern "C"
