// ME3 (2026-12-22, diagnostic, PC only): which part of the game makes each draw, and how much device state it changes
// (work/me3_perf_map/draw_census_1222.md). Off unless me3_draw_census. For each queued draw: the game functions on the
// host stack (the recompiled code keeps the game's call tree there) and the draw's delta. Every 10 s one '[me3-draws]'
// line per call path; work/re_tools/draw_census.py adds them up by pass.
#include <rex/cvar.h>

REXCVAR_DEFINE_BOOL(me3_draw_census, false, "ME3/Diagnostics",
                    "PC: count the draws by the game's call path, with what each changes of the device state, every 10 s "
                    "('[me3-draws]'). Slow")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

#if defined(_WIN32)
#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdint>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

#include <windows.h>

#include <fmt/format.h>
#include <rex/logging.h>
#include <rex/ppc.h>

namespace {
struct Counts {
  uint64_t draws = 0, followers = 0, boxes = 0, whole = 0, bytes = 0;
  // By what changed since the draw before it: nothing; constants only; also streams / index buffer; more than that.
  uint64_t nothing = 0, constants = 0, mesh = 0, state = 0, state_one = 0;
  uint64_t after_same_path = 0, vs_groups = 0, ps_groups = 0;
  uint32_t chunk[128] = {};
};
std::map<std::vector<uint32_t>, Counts> g_paths;
std::unordered_map<uintptr_t, uint32_t> g_guest_of;     // function start -> guest address
std::unordered_map<uintptr_t, uint32_t> g_function_of;  // return address -> guest address, or 1 + the image offset, or 0
const std::vector<uint32_t>* g_last = nullptr;
uint64_t g_frames = 0;

// Guest addresses are from 0x82000000 up, image offsets below (the exe is under 1 GB).
uint32_t FunctionOf(uintptr_t at) {
  const auto [it, fresh] = g_function_of.try_emplace(at, 0);
  if (!fresh) return it->second;
  DWORD64 image = 0;
  const RUNTIME_FUNCTION* f = RtlLookupFunctionEntry(at, &image, nullptr);
  if (!f || image != DWORD64(GetModuleHandleW(nullptr))) return 0;
  const auto guest = g_guest_of.find(uintptr_t(image + f->BeginAddress));
  return it->second = guest != g_guest_of.end() ? guest->second : f->BeginAddress;
}

void Report() {
  using Clock = std::chrono::steady_clock;
  static Clock::time_point since = Clock::now();
  const auto now = Clock::now();
  if (now - since < std::chrono::seconds(10)) return;
  since = now;
  REXLOG_INFO("[me3-draws] window: {} frames, {} paths", g_frames, g_paths.size());
  for (const auto& [path, c] : g_paths) {
    std::string chunks, stack;
    for (int i = 0; i < 128; ++i)
      if (c.chunk[i]) chunks += fmt::format("{}{}:{}", chunks.empty() ? "" : ",", i, c.chunk[i]);
    for (const uint32_t f : path) stack += fmt::format("{}{:X}", stack.empty() ? "" : "<", f);
    REXLOG_INFO("[me3-draws] d {} f {} b {} w {} by {} n {} c {} m {} s {} s1 {} sp {} vg {} pg {} ch {} | {}", c.draws,
                c.followers, c.boxes, c.whole, c.bytes, c.nothing, c.constants, c.mesh, c.state, c.state_one, c.after_same_path,
                c.vs_groups, c.ps_groups, chunks.empty() ? "-" : chunks, stack);
  }
  g_paths.clear();
  g_last = nullptr;
  g_frames = 0;
}
}  // namespace

bool Me3DrawCensusOn() {
  static const bool on = REXCVAR_GET(me3_draw_census);
  return on;
}

// queued.cpp, under the delta chain's lock. 'delta': the header's chunks[2], vs, ps; null: a whole device.
// mesh: the chunks that hold only the vertex streams and the index buffer.
void Me3DrawCensus(const uint64_t* delta, const uint64_t* mesh, uint32_t bytes, uint32_t followers, uint32_t boxes) {
  if (g_guest_of.empty())
    for (const PPCFuncMapping* m = PPCFuncMappings; m->host; ++m) g_guest_of.emplace(uintptr_t(m->host), uint32_t(m->guest));
  void* stack[60];
  const USHORT n = RtlCaptureStackBackTrace(1, 60, stack, nullptr);
  std::vector<uint32_t> path;
  for (USHORT i = 0; i < n; ++i)
    if (const uint32_t f = FunctionOf(uintptr_t(stack[i]))) path.push_back(f);
  const auto it = g_paths.try_emplace(std::move(path)).first;
  Counts& c = it->second;
  ++c.draws;
  c.followers += followers;
  c.boxes += boxes;
  if (!delta) {
    ++c.whole;
    ++g_frames;
  } else {
    const uint64_t state[2] = {delta[0] & ~mesh[0], delta[1] & ~mesh[1]};
    c.bytes += bytes;
    c.vs_groups += uint64_t(std::popcount(delta[2]));
    c.ps_groups += uint64_t(std::popcount(delta[3]));
    ++(state[0] | state[1]           ? c.state
       : delta[0] | delta[1]         ? c.mesh
       : delta[2] | delta[3]         ? c.constants
                                     : c.nothing);
    c.state_one += std::popcount(state[0]) + std::popcount(state[1]) == 1;
    for (int w = 0; w < 2; ++w)
      for (uint64_t b = delta[w]; b; b &= b - 1) ++c.chunk[w * 64 + std::countr_zero(b)];
  }
  c.after_same_path += g_last == &it->first;
  g_last = &it->first;
  Report();
}
#else
bool Me3DrawCensusOn() { return false; }
void Me3DrawCensus(const uint64_t*, const uint64_t*, uint32_t, uint32_t, uint32_t) {}
#endif
