// Mass Effect 3 - what a start and a level load spend on the game thread (2026-12-24).
// From B89's console profile; notes: work/me3_perf_map/loading_1224.md.
//
// 1. me3_texture_wait_ms. After a load sub_82AE4808 asks for textures, 100 a round, and sub_82663168 waits until none is
//    on its way: one step of every texture, a fence for the draw thread, then a sleep of 9 ms, over again. 2.9 s of a
//    load on the console. Here the sleep is ours to choose; the end condition is the game's.
//    me3_texture_wait_frame_ms. The fence is the larger part: whenever the draw thread has nothing to do, sub_825C4138
//    draws a frame of the loading screen at once, its Swap waits for the next 1/30 s, and the game thread's commands
//    queue up behind it, once for every look. While that wait lasts, a loading frame is drawn only every so many ms.
// 2. me3_export_index. sub_824A5BA8 finds an export of a package by name in 256 chains, for every object the title
//    update patches: 2.1 s of a start. Here an index by name leads to the few that fit; the game's own functions decide.
// 3. me3_native_index. sub_824791D8 finds the C++ function of a native script function by asking 550 lookup functions,
//    each comparing strings one by one: 0.9 s of a start. Here one table of the 4,817 names.
// me3_loading_check compares 2 and 3 with the game's answers ('[loading] DIFFERENCE').
#include "../generated/default/sa2_pch.h"

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

REXCVAR_DEFINE_INT32(me3_texture_wait_ms, 9, "ME3",
                     "Sleep between two looks at the textures on their way while a load waits for them (the game: 9 ms)")
    .range(0, 9);
REXCVAR_DEFINE_INT32(me3_texture_wait_frame_ms, 0, "ME3",
                     "While a load waits for its textures: a frame of the loading screen only every this many ms (0 = the game: always)")
    .range(0, 500);
REXCVAR_DEFINE_BOOL(me3_export_index, false, "ME3", "Find a package's exports by name with an index (start, loads)");
REXCVAR_DEFINE_BOOL(me3_native_index, false, "ME3", "Find native script functions by name with one table (start)");
REXCVAR_DEFINE_BOOL(me3_loading_check, false, "ME3",
                    "Diagnostic: compare me3_export_index and me3_native_index with the game's own search, '[loading]' lines");
REXCVAR_DEFINE_BOOL(me3_loading_log, false, "ME3/Diagnostics", "Log what the waits for textures and the two searches cost, '[loading]' lines");

REX_EXTERN(__imp__sub_82663168);
REX_EXTERN(__imp__sub_824A5BA8);
REX_EXTERN(__imp__sub_824A4340);
REX_EXTERN(__imp__sub_824791D8);
REX_EXTERN(__imp__sub_825C4138);
REX_EXTERN(sub_824A4818);
REX_EXTERN(sub_824A4960);
REX_EXTERN(sub_82472410);
REX_EXTERN(sub_824EF938);
REX_EXTERN(sub_82853598);
REX_EXTERN(sub_825C5050);
REX_EXTERN(sub_825C4B48);
REX_EXTERN(sub_825C4CB8);
REX_EXTERN(sub_825C4938);
REX_EXTERN(sub_83148180);

namespace {

using u8 = uint8_t;
using u32 = uint32_t;
using u64 = uint64_t;
using Clock = std::chrono::steady_clock;
double Ms(Clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); }

#define R16(a) REX_LOAD_U16(a)
#define R32(a) REX_LOAD_U32(a)
#define W32(a, v) REX_STORE_U32(a, v)

void Call(PPCContext& __restrict ctx, u8* base, u32 target) { REX_CALL_INDIRECT_FUNC(target); }

// A frame on the guest stack for the calls a hook makes; +0x50 up to its size is free for the hook.
struct Frame {
  PPCContext& ctx;
  const u32 r1;
  const u64 lr;
  Frame(PPCContext& c, u8* base, u32 size) : ctx(c), r1(c.r1.u32), lr(c.lr) {
    ctx.r1.u32 = r1 - size;
    W32(ctx.r1.u32, r1);
  }
  ~Frame() {
    ctx.r1.u32 = r1;
    ctx.lr = lr;
  }
};

// ---------------------------------------------------------------- exports

constexpr u32 kExport = 0x5C;  // +0 name, +8 outer, +0xC class, +0x34 next in the chain
struct Exports {
  u32 linker = 0, list = 0, count = 0, asked = 0;
  u32 mask = 0;
  std::vector<u32> head, next;  // by name and outer; 1-based
  std::vector<u32> any_head, any_next;  // by name alone, for a search in every outer
};
std::mutex g_lock;
std::vector<Exports> g_exports;
u64 g_export_calls = 0, g_export_ns = 0, g_export_steps = 0, g_export_builds = 0, g_export_different = 0;

u32 Mix(u32 name, u32 number, u32 outer) {
  const u32 h = name * 2654435761u ^ number * 2246822519u ^ outer * 3266489917u;
  return h ^ h >> 15;
}

void Build(const u8* base, Exports& x) {
  u32 size = 256;
  while (size < x.count) size *= 2;
  x.mask = size - 1;
  x.head.assign(size, 0);
  x.next.assign(x.count + 1, 0);
  x.any_head = x.head, x.any_next = x.next;
  for (u32 i = 0; i < x.count; ++i) {  // the last one first, as the game's chains have it
    const u32 e = x.list + i * kExport, h = Mix(R32(e), R32(e + 4), R32(e + 8)) & x.mask, a = Mix(R32(e), R32(e + 4), ~0u) & x.mask;
    x.next[i + 1] = x.head[h];
    x.head[h] = i + 1;
    x.any_next[i + 1] = x.any_head[a];
    x.any_head[a] = i + 1;
  }
  ++g_export_builds;
}

// The game's test of one export: name and outer, then the class and the class's package by its own functions.
bool Fits(PPCContext& __restrict ctx, u8* base, u32 linker, u32 list, u32 i, u64 cls, u64 package, u64 name, u32 outer) {
  const u32 e = list + i * kExport;
  if (R32(e) != u32(name >> 32) || R32(e + 4) != u32(name)) return false;
  if (outer != ~0u && R32(e + 8) != outer) return false;
  const u32 out = ctx.r1.u32 + 0x50;
  ctx.r3.u64 = out, ctx.r4.u64 = linker, ctx.r5.u64 = i;
  sub_824A4818(ctx, base);
  if (R32(ctx.r3.u32) != u32(package >> 32) || R32(ctx.r3.u32 + 4) != u32(package)) return false;
  ctx.r3.u64 = out, ctx.r4.u64 = linker, ctx.r5.u64 = i;
  sub_824A4960(ctx, base);
  return R32(ctx.r3.u32) == u32(cls >> 32) && R32(ctx.r3.u32 + 4) == u32(cls);
}

u32 Find(PPCContext& __restrict ctx, u8* base, u32 linker, u64 cls, u64 package, u64 name, u32 outer) {
  const u32 list = R32(linker + 0xF0), count = R32(linker + 0x608);  // +608: exports in the chains so far
  std::lock_guard lock(g_lock);
  Exports* x = nullptr;
  for (auto& k : g_exports)
    if (k.linker == linker) x = &k;
  if (!x) {
    if (g_exports.size() >= 8) g_exports.erase(g_exports.begin());
    x = &g_exports.emplace_back();
    x->linker = linker;
  }
  if (x->list != list || x->count != count) x->list = list, x->count = count, x->asked = 0, x->head.clear();
  if (x->head.empty() && ++x->asked > 8 && count >= 256 && count < (1u << 22)) Build(base, *x);
  if (!x->head.empty()) {
    const auto& head = outer == ~0u ? x->any_head : x->head;
    const auto& next = outer == ~0u ? x->any_next : x->next;
    for (u32 i = head[Mix(u32(name >> 32), u32(name), outer) & x->mask]; i; i = next[i], ++g_export_steps)
      if (Fits(ctx, base, linker, list, i - 1, cls, package, name, outer)) return i - 1;
    return ~0u;
  }
  const u32 hash = (u32(cls >> 32) * 7 + u32(package >> 32) * 31 + u32(name >> 32)) & 255;
  for (u32 i = R32(linker + (hash + 0x7A) * 4); i != ~0u; i = R32(list + i * kExport + 0x34), ++g_export_steps)
    if (Fits(ctx, base, linker, list, i, cls, package, name, outer)) return i;
  return ~0u;
}

// ---------------------------------------------------------------- native script functions

constexpr u32 kBase = 0x82000000u;
struct Table {
  u32 function, table, step;
};
constexpr Table kTables[] = {
#include "../generated/default/me3_native_tables.inc"  // tools/me3/native_tables.py
};
constexpr u32 kLookups = 0x83A19A90u, kSlots = 0xB20 / 4;  // the lookup functions, entered as their classes register
struct Native {
  u32 slot, at;  // at: where the address of the function stands
};
u32 g_slots[kSlots];
bool g_unknown = false;
std::unordered_map<std::string, Native> g_natives;
u64 g_native_calls = 0, g_native_ns = 0, g_native_different = 0;

char Fold(u32 c) { return char(c >= 'A' && c <= 'Z' ? c + 32 : c); }

// A wide string in lower case, as sub_83332DC8 compares. False: too long, or not ASCII.
bool Append(const u8* base, u32 text, std::string& to) {
  for (u32 n = 0; n < 512; ++n, text += 2) {
    const u32 c = R16(text);
    if (!c) return true;
    if (c > 126) return false;
    to += Fold(c);
  }
  return false;
}

void Refresh(const u8* base) {
  for (u32 slot = 0; slot < kSlots; ++slot) {
    const u32 f = R32(kLookups + slot * 4);
    if (f == g_slots[slot]) continue;
    if (g_slots[slot]) {  // never seen: an entry replaced. Start over.
      g_natives.clear();
      std::memset(g_slots, 0, sizeof g_slots);
      g_unknown = false;
      return Refresh(base);
    }
    g_slots[slot] = f;
    const auto* t = std::lower_bound(std::begin(kTables), std::end(kTables), f - kBase,
                                     [](const Table& k, u32 v) { return k.function < v; });
    if (t == std::end(kTables) || t->function != f - kBase) {
      if (!g_unknown) REXLOG_WARN("[loading] lookup function {:08X} is not in the table: native functions are searched as before", f);
      g_unknown = true;
      continue;
    }
    for (u32 e = kBase + t->table; R32(e); e += t->step) {
      std::string name;
      if (!Append(base, R32(e), name)) {
        g_unknown = true;
        break;
      }
      const auto [it, fresh] = g_natives.try_emplace(std::move(name), Native{slot, e + 4});
      if (!fresh && slot < it->second.slot) it->second = {slot, e + 4};
    }
  }
}

// 0: not for us. 1: no such function. Else: its address.
u32 FindNative(PPCContext& __restrict ctx, u8* base, u32 function) {
  if (!(R32(function + 0x84) & 0x400u) || R16(function + 0x88) || R32(function + 4) == ~0u) return 0;
  Refresh(base);
  if (g_unknown) return 0;
  Frame frame(ctx, base, 0xA0);
  ctx.r3.u64 = function;
  sub_82472410(ctx, base);
  const u32 owner = ctx.r3.u32;
  if ((R32(owner + 0xA4) & 0x4000u) || R32(owner + 4) == ~0u) return 0;
  std::string name = "int";
  bool good = true;
  ctx.r3.u64 = owner;
  Call(ctx, base, R32(R32(owner) + 0x178));  // "A" or "U"
  good &= Append(base, ctx.r3.u32, name);
  const u32 text = ctx.r1.u32 + 0x50;
  for (const u32 object : {owner, function}) {
    if (object == function) name += "exec";
    W32(text, 0), W32(text + 4, 0), W32(text + 8, 0);
    ctx.r3.u64 = object + 0x2C, ctx.r4.u64 = text;
    sub_824EF938(ctx, base);
    if (R32(text + 4)) good &= Append(base, R32(text), name);
    W32(text + 4, 0), W32(text + 8, 0);
    ctx.r3.u64 = text;
    sub_82853598(ctx, base);
  }
  if (!good) return 0;
  const auto it = g_natives.find(name);
  return it == g_natives.end() ? 1 : R32(it->second.at);
}

void Report(bool now) {
  static auto last = Clock::now();
  static u64 seen = 0;
  if (!REXCVAR_GET(me3_loading_log) && !REXCVAR_GET(me3_loading_check)) return;
  const u64 calls = g_export_calls + g_native_calls;
  if (calls == seen || (!now && Clock::now() - last < std::chrono::seconds(2))) return;
  last = Clock::now(), seen = calls;
  REXLOG_INFO("[loading] exports: {} searches, {:.1f} ms, {} steps, {} indexes, {} different; native functions: {} searches, {:.1f} ms, {} names, {} different",
              g_export_calls, double(g_export_ns) / 1e6, g_export_steps, g_export_builds, g_export_different, g_native_calls,
              double(g_native_ns) / 1e6, g_natives.size(), g_native_different);
}
u64 Since(Clock::time_point t) { return u64(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t).count()); }

}  // namespace

REX_HOOK_RAW(sub_824A4340) {  // a package puts its exports into the chains: whatever we knew of this address is over
  if (REXCVAR_GET(me3_export_index) && !R32(ctx.r3.u32 + 0x608)) {
    std::lock_guard lock(g_lock);
    std::erase_if(g_exports, [&](const Exports& x) { return x.linker == ctx.r3.u32; });
  }
  __imp__sub_824A4340(ctx, base);
}

REX_HOOK_RAW(sub_824A5BA8) {
  const bool ours = REXCVAR_GET(me3_export_index), check = REXCVAR_GET(me3_loading_check);
  if (!ours && !REXCVAR_GET(me3_loading_log)) return __imp__sub_824A5BA8(ctx, base);
  const auto t = Clock::now();
  const u32 linker = ctx.r3.u32, outer = ctx.r7.u32;
  const u64 cls = ctx.r4.u64, package = ctx.r5.u64, name = ctx.r6.u64;
  if (ours) {
    u32 found;
    {
      Frame frame(ctx, base, 0x80);
      found = Find(ctx, base, linker, cls, package, name, outer);
    }
    if (check) {
      ctx.r3.u64 = linker, ctx.r4.u64 = cls, ctx.r5.u64 = package, ctx.r6.u64 = name, ctx.r7.u64 = outer;
      __imp__sub_824A5BA8(ctx, base);
      if (ctx.r3.u32 != found && ++g_export_different <= 20)
        REXLOG_WARN("[loading] DIFFERENCE: export {:016X} of {:08X}: ours {}, the game's {}", name, linker, int32_t(found), ctx.r3.s32);
      found = ctx.r3.u32;
    }
    ctx.r3.s64 = int32_t(found);
  } else {
    __imp__sub_824A5BA8(ctx, base);
  }
  ++g_export_calls;
  g_export_ns += Since(t);
  Report(false);
}

REX_HOOK_RAW(sub_824791D8) {
  const bool ours = REXCVAR_GET(me3_native_index);
  if (!ours && !REXCVAR_GET(me3_loading_log)) return __imp__sub_824791D8(ctx, base);
  const auto t = Clock::now();
  const u32 function = ctx.r3.u32;
  const u32 found = ours ? FindNative(ctx, base, function) : 0;
  if (!found || REXCVAR_GET(me3_loading_check)) {
    const u32 before = R32(function + 0x80);
    ctx.r3.u64 = function;
    __imp__sub_824791D8(ctx, base);
    const u32 after = R32(function + 0x80);
    if (found && after != (found == 1 ? before : found) && ++g_native_different <= 20)
      REXLOG_WARN("[loading] DIFFERENCE: native function of {:08X}: ours {:08X}, the game's {:08X} (before {:08X})", function, found, after, before);
  } else if (found != 1) {
    REX_STORE_U32_C(function + 0x80, found);
  }
  ++g_native_calls;
  g_native_ns += Since(t);
  Report(false);
}

std::atomic<bool> g_waiting{false};
std::atomic<u32> g_drawn{0}, g_held{0};

REX_HOOK_RAW(sub_825C4138) {  // draw thread, idle: a frame of the loading screen
  static Clock::time_point last{};
  const int every = REXCVAR_GET(me3_texture_wait_frame_ms);
  if (every && g_waiting.load(std::memory_order_relaxed)) {
    if (Clock::now() - last < std::chrono::milliseconds(every)) {  // returns as the game's own limit in there does
      g_held.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    g_drawn.fetch_add(1, std::memory_order_relaxed);
  }
  __imp__sub_825C4138(ctx, base);
  if (every) last = Clock::now();
}

// sub_82663168, called from its hook in me3_hitches.cpp. f1: seconds at most, 0 = until done.
void Me3TextureWait(PPCContext& __restrict ctx, u8* base) {
  const bool log = REXCVAR_GET(me3_loading_log);
  const int pause = REXCVAR_GET(me3_texture_wait_ms);
  if (ctx.f1.f64 > 0.0 || (pause == 9 && !log && !REXCVAR_GET(me3_texture_wait_frame_ms))) return __imp__sub_82663168(ctx, base);
  Report(true);
  constexpr u32 kTextures = 0x83B155BCu, kHeld = 0x83AFB7D4u;  // list (0x70 bytes each) and length; commands held for the draw thread
  const auto start = Clock::now();
  Clock::duration looked{}, fenced{}, slept{};
  u32 passes = 0, first = 0, sum = 0;
  Frame frame(ctx, base, 0xA0);
  g_drawn = 0, g_held = 0;
  g_waiting = true;
  sub_825C5050(ctx, base);
  const auto flushed = Clock::now() - start;
  for (;;) {
    auto t = Clock::now();
    u32 pending = 0;
    for (int32_t i = 0; i < int32_t(R32(kTextures + 4)); ++i) {
      const u32 texture = R32(R32(kTextures) + u32(i) * 0x70);
      if (!texture) continue;
      ctx.r3.u64 = texture;
      Call(ctx, base, R32(R32(texture) + 0x18C));
      if (ctx.r3.u32) ++pending;
    }
    auto now = Clock::now();
    looked += now - t, t = now;
    if (!passes++) first = pending;
    sum += pending;
    if (!pending) break;
    const u32 held = R32(kHeld), fence = ctx.r1.u32 + 0x50;
    W32(fence, 0);
    REX_STORE_U32_C(kHeld, 0);
    ctx.r3.u64 = fence;
    sub_825C4B48(ctx, base);
    ctx.r3.u64 = fence;
    sub_825C4CB8(ctx, base);
    if (held) {
      ctx.r3.u64 = held;
      sub_825C4938(ctx, base);
    }
    now = Clock::now();
    fenced += now - t, t = now;
    ctx.r3.u64 = u32(pause);
    sub_83148180(ctx, base);
    slept += Clock::now() - t;
  }
  g_waiting = false;
  if (log && passes > 1)
    REXLOG_INFO("[loading] textures: {} on their way, {:.1f} ms in {} looks: {:.1f} flushing first, {:.1f} looking, {:.1f} at the fence, {:.1f} asleep, {:.0f} open on average; loading frames {} drawn, {} held back",
                first, Ms(Clock::now() - start), passes, Ms(flushed), Ms(looked), Ms(fenced), Ms(slept), double(sum) / passes, g_drawn.load(), g_held.load());
}
