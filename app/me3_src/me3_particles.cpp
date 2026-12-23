// Mass Effect 3 - copy only the live particles for the renderer (2026-12-23, me3_particles_live_copy, A/B 243).
//
// Every frame sub_82A46090(emitter r3, replay data r4) copies an emitter for the render thread, with two calls of the
// XDK's XMemCpy sub_831478E8:
//   82A46208  the particles: source [emitter+0x50], size [+0xB0] x CAPACITY [+0xB4] bytes, to [replay+0x2C]
//   82A46250  their index list: source [emitter+0x54], 2 x capacity bytes, to [replay+0x38]
// Only [+0xB2] particles are alive; particle i sits in slot index[i]. PC, 2026-12-23: 47-62 % of the bytes were dead
// slots. Here the live slots alone are copied, each to its own slot, so every reader finds them where it did; the index
// list is copied whole. The arrays keep the game's size. Anything unexpected (an index out of range, addresses in the
// physical windows) goes to the game's copy.
// me3_particles_live_copy_check also fills the skipped slots with 0xCD: a reader of a dead slot then shows as garbage
// on screen or in the log. Notes: work/me3_perf_map/object_tick_1223.md.
#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/ppc.h>
#include <rex/system/xmemory.h>

#include <chrono>
#include <cstdint>
#include <cstring>

REXCVAR_DEFINE_BOOL(me3_particles_live_copy, false, "ME3",
                    "Copy only the live particles of an effect for the renderer, not its whole capacity (A/B 243)");
REXCVAR_DEFINE_BOOL(me3_particles_live_copy_check, false, "ME3",
                    "Diagnostic: also fill the particles that were not copied with garbage, and log the counts");

REX_EXTERN(__imp__sub_82A46090);
REX_EXTERN(__imp__sub_831478E8);

// me3_tick_census.cpp
bool Me3TickCensusOn();
void Me3TickCensusCopy(uint64_t ns, uint64_t size, uint64_t alive, uint64_t slots);

namespace banjo::renut_gpu {
bool Me3AbTargetOn(int target);  // 243
}

namespace {

thread_local uint32_t t_emitter;  // the emitter sub_82A46090 is copying on this thread

uint32_t Read32(const uint8_t* base, uint32_t a) {
  uint32_t v;
  std::memcpy(&v, base + a, 4);
  return __builtin_bswap32(v);
}
uint32_t Read16(const uint8_t* base, uint32_t a) {
  uint16_t v;
  std::memcpy(&v, base + a, 2);
  return __builtin_bswap16(v);
}

struct Counts {
  uint64_t emitters, live, slots, declined;
  std::chrono::steady_clock::time_point since;
};
thread_local Counts t_counts;

void CountCopy(uint32_t live, uint32_t slots, bool declined) {
  Counts& c = t_counts;
  const auto now = std::chrono::steady_clock::now();
  if (!c.emitters && !c.declined) c.since = now;
  declined ? ++c.declined : ++c.emitters;
  c.live += live;
  c.slots += slots;
  if (now - c.since < std::chrono::seconds(10)) return;
  REXLOG_INFO("[particles] live copy check: {} emitters, {} of {} particles copied, the rest filled with garbage; {} left "
              "to the game",
              c.emitters, c.live, c.slots, c.declined);
  c = Counts{};
}

// True when the copy was done here.
bool CopyLive(uint8_t* base, uint32_t emitter, uint32_t to, uint32_t from, uint32_t bytes) {
  const uint32_t slots = Read16(base, emitter + 0xB4);
  if (from == Read32(base, emitter + 0x54) && bytes == 2 * slots) {
    if (to >= 0xA0000000u || from >= 0xA0000000u) return false;
    std::memcpy(base + to, base + from, bytes);
    rex::memory::MarkStoreCardsAt(base, to, bytes);
    return true;
  }
  const uint32_t size = Read16(base, emitter + 0xB0), live = Read16(base, emitter + 0xB2);
  const uint32_t indices = Read32(base, emitter + 0x54);
  if (from != Read32(base, emitter + 0x50) || bytes != size * slots || !bytes || live > slots || !indices) return false;
  const bool check = REXCVAR_GET(me3_particles_live_copy_check);
  bool ok = to < 0xA0000000u && from < 0xA0000000u;
  for (uint32_t i = 0; ok && i < live; ++i) ok = Read16(base, indices + 2 * i) < slots;
  if (check) CountCopy(ok ? live : 0, ok ? slots : 0, !ok);
  if (!ok) return false;
  if (check) std::memset(base + to, 0xCD, bytes);
  for (uint32_t i = 0; i < live;) {
    // Neighbouring slots in one go.
    const uint32_t first = Read16(base, indices + 2 * i);
    uint32_t run = 1;
    while (i + run < live && Read16(base, indices + 2 * (i + run)) == first + run) ++run;
    std::memcpy(base + to + size_t(first) * size, base + from + size_t(first) * size, size_t(run) * size);
    i += run;
  }
  rex::memory::MarkStoreCardsAt(base, to, bytes);
  return true;
}

}  // namespace

REX_HOOK_RAW(sub_831478E8) {
  // r3 stays the destination, as the original returns it.
  if (t_emitter && CopyLive(base, t_emitter, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32)) return;
  __imp__sub_831478E8(ctx, base);
}

REX_HOOK_RAW(sub_82A46090) {
  const uint32_t emitter = ctx.r3.u32;
  const bool census = Me3TickCensusOn();
  const auto start = census ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
  t_emitter = REXCVAR_GET(me3_particles_live_copy) && banjo::renut_gpu::Me3AbTargetOn(243) ? emitter : 0;
  __imp__sub_82A46090(ctx, base);
  t_emitter = 0;
  if (census && ctx.r3.u32)
    Me3TickCensusCopy(uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count()),
                      Read16(base, emitter + 0xB0), Read16(base, emitter + 0xB2), Read16(base, emitter + 0xB4));
}
