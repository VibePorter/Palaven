// Mass Effect 3 - what the long frames are made of (2026-12-23, diagnostic, me3_hitch_ms, off). Nothing in the game is changed.
// B83, one hour of play: 81 of the 122 ten-second windows with a frame over 100 ms are explained neither by texture uploads nor by
// pipelines; they follow the number of camera cuts (work/me3_perf_map/hitches_1223.md).
//
// me3_hitch_ms = N: every frame of N ms or more (Swap to Swap, without our pacing sleep) gets a "[hitch]" line.
//   PC      the game thread, UE3's render threads and Renut's thread are sampled every ~0.5 ms all the time; the samples of a long
//           frame go to <the log's folder>/hitches_pc.txt (work/hitch_scratch/hitch_report.py names the functions).
//   Switch  the frame is handed to the stack sampler (RexSwitchPerfHitch: "during the hitches" in rex_profile.log, needs
//           switch_profile_stacks).
// And the game's own wait for textures, which has no time limit: "[tex-wait]" lines with who asked and how long.
//   sub_82AE45A8  the streaming managers' collection, slot +0x20 (r4 = all textures at once, r5 = wait for them, r6 = delayed)
//   sub_82663168  the wait itself: 9 ms sleeps until no texture is on its way (f1 = seconds at most, 0 = no limit)
#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/ppc.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../src/renut_engine/gpu/sa2_renut_pacing.h"

#if defined(_WIN32)
#include <windows.h>
#include <tlhelp32.h>
#endif

REXCVAR_DEFINE_INT32(me3_hitch_ms, 0, "ME3/Diagnostics",
                     "Log every frame of at least this many ms ('[hitch]') with its thread stacks, and the game's waits for textures "
                     "('[tex-wait]'). 0 = off")
    .range(0, 10000)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_INT32(me3_frame_trace, 0, "ME3/Diagnostics",
                     "Log every this many frames ('[trace]') the frame time and the game's draws a frame: average and most. 0 = off")
    .range(0, 600)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

extern std::atomic<uint64_t> g_sa2_game_frames;
extern std::atomic<uint64_t> g_me2_draws_total;
#if REX_PLATFORM_SWITCH
#include <switch.h>
extern "C" void RexSwitchPerfHitch(uint64_t start, uint64_t end);
#endif

REX_EXTERN(__imp__sub_82AE45A8);
void Me3TextureWait(PPCContext& __restrict ctx, uint8_t* base);  // me3_loading.cpp

namespace {

using Clock = std::chrono::steady_clock;
double Ms(Clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); }

int Limit() {
  static const int ms = REXCVAR_GET(me3_hitch_ms);
  return ms;
}

std::atomic<uint64_t> g_wait_us{0}, g_waits{0};  // in sub_82663168, all threads

#if defined(_WIN32)
constexpr size_t kFrames = 40, kStack = 48 * 1024, kRing = 1 << 16;
struct Sample {
  Clock::time_point t;
  uint32_t thread = 0, n = 0;
  uint32_t rva[kFrames];
};
struct Thread {
  DWORD id;
  HANDLE h;
  std::string name;
};
struct Hitch {
  uint64_t frame;
  Clock::time_point from, to;
};
std::mutex g_mutex;
std::vector<Hitch> g_todo;  // with g_mutex
std::atomic<DWORD> g_game_thread{0};  // UE3's game thread (sub_82AE45A8 runs there)
std::atomic<DWORD> g_swap_thread{0};  // UE3's render thread now: the game ends it and starts another

std::string Name(HANDLE h) {
  PWSTR w = nullptr;
  std::string s;
  if (SUCCEEDED(GetThreadDescription(h, &w)) && w) {
    for (const wchar_t* p = w; *p; ++p) s += char(*p < 128 ? *p : '?');
    LocalFree(w);
  }
  return s;
}

// The return addresses of our own module on the stack copy: an address right after a call instruction. Stale ones can slip in.
uint32_t Walk(const uint8_t* text, uint32_t lo, uint32_t hi, const uint64_t* stack, size_t words, uint32_t* out, uint32_t n) {
  const uint64_t base = uint64_t(text);
  for (size_t i = 0; i < words && n < kFrames; ++i) {
    const uint64_t a = stack[i] - base;
    if (a < lo + 8 || a >= hi) continue;
    const uint8_t* p = text + a;
    bool call = p[-5] == 0xE8;
    for (int k = 2; k <= 7 && !call; ++k) call = p[-k] == 0xFF && (p[-k + 1] & 0x38) == 0x10;
    if (call) out[n++] = uint32_t(a);
  }
  return n;
}

void Sampler() {
  SetThreadDescription(GetCurrentThread(), L"me3 hitch sampler");
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
  const auto* text = reinterpret_cast<const uint8_t*>(GetModuleHandleW(nullptr));
  const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(text + reinterpret_cast<const IMAGE_DOS_HEADER*>(text)->e_lfanew);
  const uint32_t lo = nt->OptionalHeader.BaseOfCode, hi = lo + nt->OptionalHeader.SizeOfCode;
  std::filesystem::path path = rex::cvar::GetFlagByName("log_file");
  path = (path.has_parent_path() ? path.parent_path() : std::filesystem::path(".")) / "hitches_pc.txt";
  FILE* f = _wfopen(path.c_str(), L"w");
  if (!f) {
    REXLOG_WARN("[hitch] cannot write {}", path.string());
    return;
  }
  HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
  std::vector<Sample> ring(kRing);
  std::vector<uint64_t> stack(kStack / 8);
  std::vector<Thread> threads;
  size_t next = 0;
  Clock::time_point listed{};
  DWORD had_game = 0, had_swap = 0;
  for (;;) {
    const auto now = Clock::now();
    const DWORD game = g_game_thread.load(), swap = g_swap_thread.load();
    if (now - listed > std::chrono::seconds(15) || game != had_game || swap != had_swap) {  // new threads
      listed = now;
      had_game = game;
      had_swap = swap;
      const HANDLE all = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
      THREADENTRY32 e{};
      e.dwSize = sizeof(e);
      for (BOOL ok = Thread32First(all, &e); ok; ok = Thread32Next(all, &e)) {
        if (e.th32OwnerProcessID != GetCurrentProcessId() || e.th32ThreadID == GetCurrentThreadId()) continue;
        if (std::any_of(threads.begin(), threads.end(), [&](const Thread& t) { return t.id == e.th32ThreadID; })) continue;
        HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION, FALSE, e.th32ThreadID);
        if (!h) continue;
        std::string name = Name(h);
        if (e.th32ThreadID == game) name = "game " + name;
        else if (e.th32ThreadID == swap) name = "ue3 render " + name;
        else if (name.find("renut render") == std::string::npos) {
          CloseHandle(h);
          continue;
        }
        std::fprintf(f, "#thread;%zu;%s\n", threads.size(), name.c_str());
        threads.push_back({e.th32ThreadID, h, name});
      }
      CloseHandle(all);
    }
    for (size_t i = 0; i < threads.size(); ++i) {
      // Between the suspension and the resumption only system calls: the thread may hold any lock.
      if (SuspendThread(threads[i].h) == DWORD(-1)) continue;
      CONTEXT c{};
      c.ContextFlags = CONTEXT_CONTROL;
      SIZE_T got = 0;
      const bool ok = GetThreadContext(threads[i].h, &c) != 0;
      if (ok) {
        MEMORY_BASIC_INFORMATION m{};
        if (VirtualQuery(reinterpret_cast<void*>(c.Rsp), &m, sizeof(m))) {
          const uint64_t end = uint64_t(m.BaseAddress) + m.RegionSize;
          ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(c.Rsp), stack.data(),
                            size_t(std::min<uint64_t>(kStack, end - c.Rsp)) & ~size_t(7), &got);
        }
      }
      ResumeThread(threads[i].h);
      if (!ok) continue;
      Sample& s = ring[next++ % kRing];
      s.t = now;
      s.thread = uint32_t(i);
      const uint64_t pc = c.Rip - uint64_t(text);
      s.rva[0] = pc < hi ? uint32_t(pc) : 0;  // 0: in the system
      s.n = Walk(text, lo, hi, stack.data(), got / 8, s.rva, 1);
    }
    std::vector<Hitch> todo;
    {
      std::lock_guard lock(g_mutex);
      todo.swap(g_todo);
    }
    for (const Hitch& h : todo) {
      std::fprintf(f, "#hitch;%llu;%.1f\n", static_cast<unsigned long long>(h.frame), Ms(h.to - h.from));
      for (size_t k = next > kRing ? next - kRing : 0; k < next; ++k) {
        const Sample& s = ring[k % kRing];
        if (s.t < h.from || s.t > h.to) continue;
        std::fprintf(f, "%u;%.1f", s.thread, Ms(s.t - h.from));
        for (uint32_t j = 0; j < s.n; ++j) std::fprintf(f, ";%X", s.rva[j]);
        std::fputc('\n', f);
      }
      std::fflush(f);
    }
    LARGE_INTEGER due{};
    due.QuadPart = -5000;  // 0.5 ms
    SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
    WaitForSingleObject(timer, 20);
  }
}
#endif

void OnFrame(double work_ms, double sleep_ms) {
  const int limit = Limit();
  static const uint64_t every = uint64_t(REXCVAR_GET(me3_frame_trace));
  if (every) {
    static uint64_t frames = 0, draws = 0, most = 0, before = 0;
    static double ms = 0.0, worst = 0.0;
    const uint64_t total = g_me2_draws_total.load(std::memory_order_relaxed), d = total - before;
    before = total;
    draws += d;
    most = std::max(most, d);
    ms += work_ms;
    worst = std::max(worst, work_ms);
    if (++frames == every) {
      REXLOG_INFO("[trace] frame {}: {:.1f} ms (worst {:.1f}), {} draws (most {})", g_sa2_game_frames.load(std::memory_order_relaxed),
                  ms / double(every), worst, draws / every, most);
      frames = draws = most = 0;
      ms = worst = 0.0;
    }
  }
  if (limit <= 0) return;
  static uint64_t last_us = 0, last_n = 0;
  const uint64_t us = g_wait_us.load(std::memory_order_relaxed), n = g_waits.load(std::memory_order_relaxed);
#if defined(_WIN32)
  const DWORD self = GetCurrentThreadId();
  if (!g_swap_thread.load(std::memory_order_relaxed)) std::thread(Sampler).detach();
  if (g_swap_thread.load(std::memory_order_relaxed) != self) g_swap_thread.store(self);
#endif
  if (work_ms >= double(limit)) {
    const uint64_t frame = g_sa2_game_frames.load(std::memory_order_relaxed);
    REXLOG_INFO("[hitch] frame {}: {:.1f} ms Swap to Swap; in it {} wait(s) for textures, {:.1f} ms", frame, work_ms, n - last_n,
                double(us - last_us) / 1000.0);
#if REX_PLATFORM_SWITCH
    const uint64_t freq = armGetSystemTickFreq();
    const uint64_t end = armGetSystemTick() - uint64_t(sleep_ms * double(freq) / 1000.0);
    RexSwitchPerfHitch(end - uint64_t(work_ms * double(freq) / 1000.0), end);
#elif defined(_WIN32)
    const auto to = Clock::now() - std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double, std::milli>(sleep_ms));
    std::lock_guard lock(g_mutex);
    if (g_todo.size() < 64)
      g_todo.push_back({frame, to - std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double, std::milli>(work_ms)), to});
#endif
  }
  last_us = us;
  last_n = n;
}

// Before main, as ME2's me2_frame_diag.cpp does it: g_frame_observer is constant-initialised.
struct Register {
  Register() { sa2::renut::g_frame_observer.store(&OnFrame, std::memory_order_relaxed); }
} g_register;

}  // namespace

REX_HOOK_RAW(sub_82AE45A8) {
  if (Limit() <= 0) return __imp__sub_82AE45A8(ctx, base);
#if defined(_WIN32)
  g_game_thread.store(GetCurrentThreadId());
#endif
  const uint32_t from = uint32_t(ctx.lr), all = ctx.r4.u32, wait = ctx.r5.u32, delayed = ctx.r6.u32;
  const uint64_t us = g_wait_us.load(std::memory_order_relaxed);
  const auto t = Clock::now();
  __imp__sub_82AE45A8(ctx, base);
  REXLOG_INFO("[tex-wait] frame {}: asked from {:08X} (all {}, wait {}, delayed {}): {:.1f} ms, {:.1f} of it asleep",
              g_sa2_game_frames.load(std::memory_order_relaxed), from, all, wait, delayed, Ms(Clock::now() - t),
              double(g_wait_us.load(std::memory_order_relaxed) - us) / 1000.0);
}

REX_HOOK_RAW(sub_82663168) {
  if (Limit() <= 0) return Me3TextureWait(ctx, base);
  const auto t = Clock::now();
  Me3TextureWait(ctx, base);
  g_wait_us.fetch_add(uint64_t(Ms(Clock::now() - t) * 1000.0), std::memory_order_relaxed);
  g_waits.fetch_add(1, std::memory_order_relaxed);
}
