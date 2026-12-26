// Mass Effect 3 - taking the unreached objects out of the two object chains (2026-12-24, me3_gc_unhash, A/B 290).
//
// Every object stands in two hash tables of 32,768 slots: by name (0x83A3E9B0, next at +0x10) and by name and owner (0x83A1E9B0,
// next at +0x14). When an object is told to go, sub_824CB0B0 (called by the base BeginDestroy, sub_824BEBD0) looks for it from the
// start of both chains. Objects of one kind in different packages have the same name (each material's "..._0", "..._1"), so the
// chains are long, and one collection walks the same ones again and again.
// Here: before the first object is told, each chain with unreached objects is walked once, several chains at a time, and the place of
// each of them (the address of the pointer to it) is kept. sub_824CB0B0 then unlinks at that place, at the same moment as the game.
// - When an object leaves, the one behind it hangs on the pointer before it: its kept place is moved (behind[]).
// - New objects go in front (sub_824CB170, sub_824BDE10). A kept place that no longer points to its object is not used: we search.
// - sub_824CB0B0 is the only code that takes objects out.
// me3_gc_unhash_check: compares every place with the game's search, and all chains with the objects told at the end.
// Notes: work/me3_perf_map/stutters_1224.md.
#include "../generated/default/sa2_pch.h"

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>

#include <algorithm>
#include <cstdint>
#include <vector>

#include "me3_gc.h"

REXCVAR_DEFINE_BOOL(me3_gc_unhash, false, "ME3", "Garbage collection: each object chain searched once, not once per object (A/B 290, needs me3_gc_list)");
REXCVAR_DEFINE_BOOL(me3_gc_unhash_check, false, "ME3", "Diagnostic: every place in the object chains against the game's search, log '[gc]'");

REX_EXTERN(__imp__sub_824CB0B0);

namespace banjo::renut_gpu {
bool Me3AbTargetOn(int target);
}

namespace {

using u32 = uint32_t;
#define R32(a) REX_LOAD_U32(a)
#define W32C(a, v) REX_STORE_U32_C(a, v)
#define FETCH(a) __builtin_prefetch(REX_RAW_ADDR(a))

constexpr u32 kObjects = 0x83B0FD28u;
constexpr u32 kSlots = 0x8000u, kNone = ~0u;
constexpr u32 kTable[2] = {0x83A3E9B0u, 0x83A1E9B0u}, kNext[2] = {0x10u, 0x14u};
constexpr u32 kUnreachable = 2u;

struct Entry {
  u32 object;
  u32 place[2];   // address of the pointer to it, 0: not known
  u32 behind[2];  // the entry of the object behind it, if that is unreached too
};
std::vector<Entry> g_entries;
std::vector<u32> g_find;  // open addressing, object -> entry
u32 g_mask = 0;
bool g_on = false;
struct { u32 kept, searched, wrong; } g_count;

u32 Hash(u32 object) { return (object >> 4) * 0x9E3779B1u >> 8; }
u32 Find(u32 object) {
  for (u32 i = Hash(object) & g_mask;; i = (i + 1) & g_mask) {
    const u32 e = g_find[i];
    if (e == kNone || g_entries[e].object == object) return e;
  }
}
u32 Slot(const uint8_t* base, u32 object, u32 t) {
  const u32 name = R32(object + 0x2C) ^ R32(object + 0x30);
  return (t ? name ^ u32(int32_t(R32(object + 0x28)) >> 4) : name) & (kSlots - 1);
}
// The game's search: 0 = not in the chain.
u32 Search(const uint8_t* base, u32 object, u32 t) {
  u32 place = kTable[t] + Slot(base, object, t) * 4;
  for (u32 o; (o = R32(place)) != 0; place = o + kNext[t])
    if (o == object) return place;
  return 0;
}

void Unlink(uint8_t* base, u32 object) {
  const u32 e = Find(object);
  const bool check = REXCVAR_GET(me3_gc_unhash_check);
  for (u32 t = 0; t < 2; ++t) {
    u32 place = e == kNone ? 0 : g_entries[e].place[t];
    if (place && R32(place) == object) {
      ++g_count.kept;
      if (check && Search(base, object, t) != place) {
        ++g_count.wrong;
        REXLOG_ERROR("[gc] chains: DIFFERENT, object {:08X}, table {}: kept place {:08X}, the game's {:08X}", object, t, place, Search(base, object, t));
        place = Search(base, object, t);
      }
    } else {
      ++g_count.searched;
      place = Search(base, object, t);
    }
    if (e != kNone) g_entries[e].place[t] = 0;
    if (!place) continue;
    const u32 behind = R32(object + kNext[t]);
    W32C(place, behind);
    u32 moved = e != kNone ? g_entries[e].behind[t] : kNone;
    if (behind && (moved == kNone || g_entries[moved].object != behind)) moved = Find(behind);
    if (behind && moved != kNone && g_entries[moved].place[t] == object + kNext[t]) g_entries[moved].place[t] = place;
  }
}

struct Walk {
  u32 place, left, before;  // the next pointer to read, objects still to find, entry of the node it belongs to
};

}  // namespace

void Me3GcUnhashBegin(uint8_t* base, const std::vector<u32>& list) {
  g_on = false;
  if (!REXCVAR_GET(me3_gc_unhash) || list.size() < 32 || !banjo::renut_gpu::Me3AbTargetOn(290)) return;
  g_count = {};
  g_entries.clear();
  const u32 data = R32(kObjects), size = u32(list.size());
  for (u32 i = 0; i < size; ++i) {
    if (i + 16 < size)
      if (const u32 later = R32(data + list[i + 16] * 4)) FETCH(later + 8);
    const u32 object = R32(data + list[i] * 4);
    // index -1 or already told: the game leaves it alone
    if (object && (R32(object + 8) & kUnreachable) && !(R32(object + 12) & 0x8000u) && R32(object + 4) != kNone)
      g_entries.push_back({object, {0, 0}, {kNone, kNone}});
  }
  u32 room = 64;
  while (room < g_entries.size() * 2) room *= 2;
  g_mask = room - 1;
  g_find.assign(room, kNone);
  for (u32 e = 0; e < g_entries.size(); ++e) {
    u32 i = Hash(g_entries[e].object) & g_mask;
    while (g_find[i] != kNone) i = (i + 1) & g_mask;
    g_find[i] = e;
  }

  static std::vector<uint16_t> wanted(kSlots);
  static std::vector<u32> slots;
  for (u32 t = 0; t < 2; ++t) {
    slots.clear();
    for (const Entry& e : g_entries) {
      const u32 slot = Slot(base, e.object, t);
      if (!wanted[slot]++) slots.push_back(slot);
    }
    constexpr u32 kAtOnce = 12;
    Walk walks[kAtOnce];
    u32 live = 0;
    size_t next = 0;
    auto Take = [&](Walk& w) {
      if (next == slots.size()) return false;
      const u32 slot = slots[next++];
      w = {kTable[t] + slot * 4, wanted[slot], kNone};
      wanted[slot] = 0;
      if (const u32 first = R32(w.place)) FETCH(first + 8);
      return true;
    };
    while (live < kAtOnce && Take(walks[live])) ++live;
    while (live) {
      for (u32 i = 0; i < live;) {
        Walk& w = walks[i];
        const u32 object = R32(w.place);
        bool over = !object;
        if (object) {
          u32 e = kNone;
          if (R32(object + 8) & kUnreachable) e = Find(object);
          if (e != kNone) {
            g_entries[e].place[t] = w.place;
            if (w.before != kNone) g_entries[w.before].behind[t] = e;
            over = --w.left == 0;
          }
          w.before = e;
          w.place = object + kNext[t];
          if (!over)
            if (const u32 later = R32(w.place)) FETCH(later + 8);
        }
        if (over && !Take(w)) w = walks[--live];
        else ++i;
      }
    }
  }
  g_on = true;
}

void Me3GcUnhashEnd(uint8_t* base) {
  if (!g_on) return;
  g_on = false;
  if (!REXCVAR_GET(me3_gc_unhash_check)) return;
  u32 left = 0, nodes[2] = {};
  for (u32 t = 0; t < 2; ++t)
    for (u32 slot = 0; slot < kSlots; ++slot)
      for (u32 o = R32(kTable[t] + slot * 4); o; o = R32(o + kNext[t]), ++nodes[t]) {
        const u32 e = Find(o);
        if (e != kNone && (R32(o + 12) & 0x8000u) && g_entries[e].place[t] == 0) ++left;
      }
  if (left || g_count.wrong || nodes[0] != nodes[1])
    REXLOG_ERROR("[gc] chains: DIFFERENT, {} told objects still in a chain, {} wrong places, {} / {} objects in the tables", left, g_count.wrong, nodes[0], nodes[1]);
  else
    REXLOG_INFO("[gc] chains: the same, {} objects, {} places kept, {} searched, {} objects left in each table", g_entries.size(), g_count.kept,
                g_count.searched, nodes[0]);
}

// r3 stays the object: sub_824BEBD0 goes on using it.
REX_HOOK_RAW(sub_824CB0B0) {
  if (g_on) Unlink(base, ctx.r3.u32);
  else __imp__sub_824CB0B0(ctx, base);
}
