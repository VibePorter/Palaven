// ME3 (2026-12-23): me3_object_table, "our own object preparation" (work/me3_perf_map/object_prep_1223.md).
//
// Umbra calls sub_82AC4380(callback r3, primitive r4, list flags r5, depth flag r6) for every object it finds visible: record lookup,
// distance, 82AC3E90 (hidden set, draw distances), 82A0D038 (relevance 828A5EC0, LOD, bitmaps, lights, times). For an object with only
// static opaque meshes nearly all of it follows from fields that seldom change. A table keeps those; Fast() does the whole job from it.
// It decides everything before its first write: an object is done completely here, or completely by the game's code.
//
// Entries are made after the game's own 82A0D038 ran for the object. They go away when it is added to / removed from the scene
// (829EF1B8, 829EF8A8), when a light is linked / unlinked (me3_light_lists.cpp calls Me3ObjectTableDrop) and when its proxy is made
// dynamic (825B1A18, its command 825B1B10). A change of an object with a distance-swap parent empties the table: the parent's record
// lists its children. Read live on every visit, in cache lines needed anyway: the primitive's pointers, flags and light list head, the
// proxy's flags and decal count (decals of shots change what the object is).
//
// me3_object_table_check: Fast() runs with its writes logged, they are undone, the game's code runs, and the memory both write to is
// compared. Slower; the game's result stays.
#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/ppc.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <fmt/format.h>

extern std::atomic<uint64_t> g_sa2_game_frames;
namespace banjo::renut_gpu {
float Me3PrepassThreshold(float native_threshold);
bool Me3AbTargetOn(int target);
}

REXCVAR_DEFINE_BOOL(me3_object_table, false, "ME3/Performance",
                    "Prepare visible static objects from a table instead of the game's code. The same result. A/B 238 "
                    "('[object-table]' lines every 10 s)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_object_table_check, false, "ME3/Diagnostics",
                    "me3_object_table: do every object twice, ours then the game's, and compare the memory written. Slower")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DECLARE(int32_t, me3_cull_small_ab_s);

namespace {

constexpr uint32_t kMeshes = 6, kNodes = 6, kSets = 8192;
// The addresses in two parts: tools/direct_calls.py takes a whole one for a hook.
constexpr uint32_t kRelevanceFn = 0x828A0000u + 0x5EC0u;
constexpr uint32_t kFadeSwitch = 0x83AFBCCCu, kGlobals = 0x83AFC914u, kDecalLimit = 0x83B11DFCu, kLightSwitch = 0x83B11D94u;
// The relevance word without its low six bits (left over from the stack) and the bit that follows the distance.
constexpr uint32_t kRelMask = ~0x1000003Fu;
constexpr uint32_t kRelNotSimple = 0x40000000u | 0x00080000u | 0x00000200u | 0x0C000000u;  // dynamic, translucent, distortion, decals
constexpr uint32_t kPendingFlag = 0x10000u;

enum Why : uint32_t {
  kNoEntry, kNotSimple, kGuard, kPending, kFade, kViewState, kRelNew, kRelKind, kDecals, kNotify, kLightState, kSetGrows, kNoStatic, kWhys
};
const char* const kWhyNames[kWhys] = {"no entry", "not simple", "fields changed", "meshes changing", "fading", "view state", "relevance not known",
                                      "transparent / decal / dynamic", "decals attached", "first-visible notice", "light state not known",
                                      "owner set full", "no static meshes"};
enum NotSimple : uint32_t { kOtherClass, kProxyFlags, kLod, kOcclusion, kTooMany, kNotSimples };
const char* const kNotSimpleNames[kNotSimples] = {"other class", "proxy flags", "distance swap", "occlusion read", "too many meshes / lights"};

struct Mesh {
  uint32_t id;
  float min2, max2;
  int8_t lod;
  uint8_t depth;
  uint16_t pad;
};
struct Node {
  uint32_t light_id;
  uint16_t type;     // light+0x164
  uint16_t blocked;  // its flag 0x40000000
};
struct Rel {
  uint32_t key[3], value;
};
struct alignas(64) Entry {
  uint32_t primitive, gen;
  uint32_t head[6];  // primitive +4 proxy, +8 component, +0xC owner, +0x10 meshes, +0x14 their count, +0x1C id
  uint32_t flags;    // +0x30 without kPendingFlag
  uint32_t lights[4];  // +0x80 list, +0xA4, +0xA8, +0xAC
  uint32_t proxy_flags;
  float proxy_distance;
  uint8_t mesh_count, node_count, rels;
  bool boxed : 1, simple : 1;  // boxed: the hidden and distance tests hold, also for an object that is not simple
  float lo[3], hi[3], centre[3];
  float radius, radius2, min2, max2;  // compact +0x28, its square, +0x2C, +0x30 (as lowered by the size rule of me3_perf_hooks.cpp)
  uint32_t owner_index;               // where the view's owner set had it last
  uint32_t node_rel;                  // the relevance the nodes' flag 0x08000000 was last set for
  uint32_t why;                       // NotSimple
  Mesh mesh[kMeshes];
  Rel rel[2];
  Node node[kNodes];
};
static_assert(sizeof(Entry) <= 320);
std::unique_ptr<Entry[]> g_table;
uint32_t g_gen = 1;  // entries of another one are void
std::atomic<bool> g_flush{false};
std::thread::id g_owner_thread;

struct Stats {
  uint64_t frame0 = 0, calls = 0, done = 0, cut = 0, hidden = 0, not_shown = 0, meshes = 0, lights = 0, owners = 0, owners_added = 0,
           built = 0, replaced = 0, dropped = 0, flushed = 0, other_thread = 0;
  uint64_t why[kWhys] = {}, simple[kNotSimples] = {};
  std::chrono::steady_clock::time_point since{};
} g_s;

// The check's.
struct Write {
  uint32_t va, before, after;
};
bool g_log_on = false;
std::vector<Write> g_log;
Entry g_again;  // the object's fixed part read again while the game's 82A0D038 ran
uint64_t g_compared = 0, g_wrong = 0, g_untracked = 0;

bool g_on = false, g_check = false;
bool On() {
  static const bool once = [] {
    g_check = REXCVAR_GET(me3_object_table_check);
    g_on = g_check || REXCVAR_GET(me3_object_table);
    if (g_on && REXCVAR_GET(me3_cull_small_ab_s) > 0) {
      g_on = g_check = false;
      REXLOG_WARN("[object-table] off: me3_cull_small_ab_s changes the draw distances the table keeps");
    }
    if (g_on) {
      g_table = std::make_unique<Entry[]>(kSets * 2);
      REXLOG_INFO("[object-table] on{}, {} KB", g_check ? " as a check: the game's result stays" : "", sizeof(Entry) * kSets * 2 / 1024);
    }
    return true;
  }();
  (void)once;
  return g_on;
}

inline uint32_t L32(const uint8_t* b, uint32_t a) {
  uint32_t v;
  std::memcpy(&v, b + a, 4);
  return __builtin_bswap32(v);
}
inline float LF(const uint8_t* b, uint32_t a) { return std::bit_cast<float>(L32(b, a)); }
inline void S32(uint8_t* b, uint32_t a, uint32_t v) {
  if (g_log_on) [[unlikely]] g_log.push_back({a, L32(b, a), v});
  v = __builtin_bswap32(v);
  std::memcpy(b + a, &v, 4);
}
inline float Mul(double a, double b) { return float(a * b); }

inline Entry* Set(uint32_t primitive) { return &g_table[((primitive >> 4) * 0x9E3779B1u >> 19) * 2]; }
static_assert(kSets == 1u << (32 - 19));
inline Entry* Find(uint32_t primitive) {
  Entry* e = Set(primitive);
  if (e[0].primitive == primitive && e[0].gen == g_gen) return e;
  if (e[1].primitive == primitive && e[1].gen == g_gen) return e + 1;
  return nullptr;
}

// A TBitArray (16 bytes inline or the heap at +0x10): the word of a bit.
inline uint32_t BitWord(const uint8_t* b, uint32_t map, uint32_t id) {
  const uint32_t heap = L32(b, map + 0x10);
  return (heap ? heap : map) + (id >> 5) * 4;
}
inline void SetBit(uint8_t* b, uint32_t map, uint32_t id) {
  const uint32_t va = BitWord(b, map, id), v = L32(b, va), bit = 1u << (id & 31);
  if (!(v & bit)) S32(b, va, v | bit);
}

// The nodes that can have an effect (me3_light_lists.cpp has the proof).
inline bool NodeMatters(uint32_t type, uint32_t flags) { return type == 2 || type == 3 || (type != 0 && !(flags & 0x40000000u)); }

// The game's pointer hash, 82464B10.
inline uint32_t PointerHash(uint32_t x) {
  uint32_t a = 0x9E3779B9u, c = x;  // b starts as the same constant
  a = (a - c) ^ (c << 8);
  uint32_t t = (0u - (a + c)) ^ (a >> 13);
  c = (c - a - t) ^ (t >> 12);
  a = (a - c - t) ^ (c << 16);
  t = (t - a - c) ^ (a >> 5);
  c = (c - a - t) ^ (t >> 3);
  a = (a - c - t) ^ (c << 10);
  return (t - a - c) ^ (a >> 15);
}

// A TSet of pointers, 12 bytes an element (key, next, hash slot). Its hash table: inline at +0x30, or the heap at 'hash'; size at hash+4.
uint32_t SetFind(const uint8_t* b, uint32_t set, uint32_t hash, uint32_t key, uint32_t* slot_va) {
  const uint32_t size = L32(b, hash + 4);
  if (!size) return ~0u;
  const uint32_t heap = L32(b, hash);
  const uint32_t slot = (heap ? heap : set + 0x30) + (PointerHash(key) & (size - 1)) * 4;
  if (slot_va) *slot_va = slot;
  const uint32_t data = L32(b, set);
  for (uint32_t i = L32(b, slot); i != ~0u; i = L32(b, data + i * 12 + 4))
    if (L32(b, data + i * 12) == key) return i;
  return ~0u;
}

// What 82A0F688 does for a key that is not there yet, as long as nothing has to grow.
struct OwnerAdd {
  uint32_t index, slot;
};
bool PlanOwnerAdd(const uint8_t* b, uint32_t set, uint32_t slot, OwnerAdd& p) {
  const uint32_t num = L32(b, set + 4), free_count = L32(b, set + 0x2C), size = L32(b, set + 0x4034);
  if (!slot || !size) return false;
  uint32_t used;
  if (int32_t(free_count) > 0) {
    p.index = L32(b, set + 0x28);
    used = num - (free_count - 1);
  } else {
    const uint32_t bits = L32(b, set + 0x20);
    if (int32_t(num) >= int32_t(L32(b, set + 8)) || bits != num || bits >= L32(b, set + 0x24)) return false;
    p.index = num;
    used = num + 1 - free_count;
  }
  if (size < (used < 4 ? 1u : std::bit_ceil((used >> 1) + 8))) return false;
  p.slot = slot;
  return true;
}
void DoOwnerAdd(uint8_t* b, uint32_t set, uint32_t key, const OwnerAdd& p) {
  const uint32_t element = L32(b, set) + p.index * 12, free_count = L32(b, set + 0x2C);
  if (int32_t(free_count) > 0) {
    S32(b, set + 0x2C, free_count - 1);
    S32(b, set + 0x28, L32(b, element));
  } else {
    S32(b, set + 4, p.index + 1);
    S32(b, set + 0x20, p.index + 1);
  }
  const uint32_t word = BitWord(b, set + 0xC, p.index);
  S32(b, word, L32(b, word) | 1u << (p.index & 31));
  const uint32_t heap = L32(b, set + 0x4030);
  S32(b, element, key);
  S32(b, element + 8, (p.slot - (heap ? heap : set + 0x30)) / 4);
  S32(b, element + 4, L32(b, p.slot));
  S32(b, p.slot, p.index);
}

// 825B1D10 for an object without owner rules: the relevance bit 0x10000000.
bool NearBit(const uint8_t* b, uint32_t view, const Entry& e) {
  if (!(e.flags & 0x48000000u)) return false;
  if (e.proxy_flags & 0x80000000u) return e.flags & 0x04000000u;
  float d2 = 0.0f;
  if (LF(b, view + 0x2FC) > 0.0f) {
    const float y = e.centre[1] - LF(b, view + 0x2F4), z = e.centre[2] - LF(b, view + 0x2F8), x = e.centre[0] - LF(b, view + 0x2F0);
    d2 = float(double(x) * x + double(float(double(z) * z + double(Mul(y, y)))));
  }
  const float scale = LF(b, view + 0x480);
  return !(Mul(Mul(scale, scale), d2) > Mul(e.proxy_distance, e.proxy_distance));
}

inline void Keys(const uint8_t* b, uint32_t view, uint32_t (&key)[3]) {
  const uint32_t show = L32(b, view);
  key[0] = L32(b, show + 0x14);
  key[1] = L32(b, show + 0x18);
  key[2] = L32(b, kDecalLimit);
}

bool GuardsHold(const uint8_t* b, uint32_t p, uint32_t live, const Entry& e) {
  return (live & ~kPendingFlag) == e.flags && L32(b, p + 4) == e.head[0] && L32(b, p + 8) == e.head[1] && L32(b, p + 0xC) == e.head[2] &&
         L32(b, p + 0x10) == e.head[3] && L32(b, p + 0x14) == e.head[4] && L32(b, p + 0x1C) == e.head[5] && L32(b, p + 0x80) == e.lights[0] &&
         L32(b, p + 0xA4) == e.lights[1] && L32(b, p + 0xA8) == e.lights[2] && L32(b, p + 0xAC) == e.lights[3];
}

inline bool Leave(Why w) {
  ++g_s.why[w];
  return false;
}

// 82AC4380 for one object. False: nothing was written, the game's code has to do it.
bool Fast(uint8_t* base, uint32_t callback, uint32_t p, uint32_t list_flags, uint32_t depth_flag) {
  Entry* const found = Find(p);
  if (!found) return Leave(int32_t(L32(base, p + 0x14)) <= 0 ? kNoStatic : kNoEntry);
  Entry& e = *found;
  if (!e.boxed) return Leave(kNotSimple);
  const uint32_t live = L32(base, p + 0x30);
  if (live & kPendingFlag) return Leave(kPending);
  if (!GuardsHold(base, p, live, e)) return Leave(kGuard);
  if (L32(base, kFadeSwitch)) return Leave(kFade);
  const uint32_t view = L32(base, callback + 0x50), vi = L32(base, callback + 0x4C), renderer = L32(base, callback + 0x68);
  const uint32_t state = L32(base, view + 4);
  if ((state && int32_t(L32(base, state + 8)) > 0) || view != L32(base, renderer + 0x50) + vi * 0xFE0) return Leave(kViewState);

  // 828AD458: the squared distance to the object's box.
  float dist = 0.0f;
  for (uint32_t i = 0; i < 3; ++i) {
    const float v = LF(base, view + 0x2F0 + 4 * i);
    float d;
    if (v < e.lo[i]) d = v - e.lo[i];
    else if (v > e.hi[i]) d = v - e.hi[i];
    else continue;
    dist = i ? float(double(d) * d + double(dist)) : Mul(d, d);
  }
  // 82AC3E90: the view's hidden objects, then the draw distances (the renderer has limits too).
  if (L32(base, view + 0x148) && SetFind(base, view + 0x110, view + 0x144, e.head[1], nullptr) != ~0u) {
    ++g_s.hidden;
    return true;
  }
  const float far_limit = LF(base, renderer + 0xC4), near_limit = LF(base, renderer + 0xC0);
  if (dist > (e.max2 - far_limit >= 0.0f ? far_limit : e.max2) || dist < (e.min2 - near_limit >= 0.0f ? e.min2 : near_limit)) {
    ++g_s.cut;
    return true;
  }

  if (!e.simple) return Leave(kNotSimple);

  // Relevance.
  uint32_t key[3];
  Keys(base, view, key);
  uint32_t r = 0;
  while (r < e.rels && std::memcmp(e.rel[r].key, key, sizeof key)) ++r;
  if (r == e.rels) return Leave(kRelNew);
  uint32_t rel = e.rel[r].value;
  if (rel & kRelNotSimple) return Leave(kRelKind);
  const uint32_t proxy = e.head[0];
  if (L32(base, proxy + 0x78) != e.proxy_flags) return Leave(kGuard);
  if (L32(base, proxy + 0x68)) return Leave(kDecals);
  // The proxy's call +0x34 when the object was not seen since the counter moved (82AC4078).
  if ((rel & 0x400u) && (!(L32(base, 0x83B1D80Cu) & 1) || int32_t(L32(base, p + 0xC8)) < int32_t(L32(base, 0x83B1D5B8u)))) return Leave(kNotify);
  const bool shown = rel & 0x80000000u;
  if (shown && e.node_count && e.node_rel != rel) return Leave(kLightState);

  // The view's set of owners seen (82A0F688).
  uint32_t owners = 0;
  bool add = false;
  OwnerAdd plan{};
  if (shown && e.head[2] && (owners = L32(base, view + 0xFD4))) {
    owners += 4;
    ++g_s.owners;
    if (e.owner_index >= L32(base, owners + 4) || L32(base, L32(base, owners) + e.owner_index * 12) != e.head[2]) {
      uint32_t slot = 0;
      const uint32_t at = SetFind(base, owners, owners + 0x4030, e.head[2], &slot);
      if (at != ~0u) {
        e.owner_index = at;
      } else {
        if (!PlanOwnerAdd(base, owners, slot, plan)) return Leave(kSetGrows);
        add = true;
      }
    }
  }

  // From here on everything is decided: write.
  if ((key[1] & 0x40u) && NearBit(base, view, e)) rel |= 0x10000000u;
  S32(base, L32(base, view + 0x4E4) + 4 * e.head[5], rel);
  if (!shown) {
    ++g_s.not_shown;
    return true;
  }
  const uint32_t globals = L32(base, kGlobals);
  const bool parallel = L32(base, renderer + 0x4C) != 0;
  const float scale = LF(base, view + 0x480), scaled = Mul(Mul(scale, scale), dist);
  int lod = -1;
  for (uint32_t i = 0; i < e.mesh_count; ++i)
    if (!(scaled < e.mesh[i].min2) && scaled < e.mesh[i].max2) {
      lod = e.mesh[i].lod;
      break;
    }
  const bool by_flags = L32(base, 0x83AFB7F4u) != 0;
  const bool first = by_flags ? (list_flags & 1) != 0 : true;
  const bool second = by_flags ? (list_flags & 2) != 0 : L32(base, 0x839BE0F0u) && L32(base, 0x83AFC938u);
  bool depth = depth_flag != 0;
  if (depth) {
    const float limit = LF(base, 0x839BDE70u);
    if (!parallel) {
      depth = e.radius2 > Mul(limit, scaled);
    } else if (const float cut = banjo::renut_gpu::Me3PrepassThreshold(limit); cut > 0) {
      depth = !(e.radius2 <= Mul(cut, scaled));
    }
  }
  const bool large = !(live & 0x80000000u) && e.radius2 > Mul(LF(base, 0x839BDF30u), scaled);
  uint32_t drawn = 0;
  for (uint32_t i = 0; i < e.mesh_count; ++i) {
    const Mesh& m = e.mesh[i];
    if (m.lod != lod) continue;
    ++drawn;
    if (parallel && first) {
      SetBit(base, view + 0x50C, m.id);
      S32(base, globals + vi * 8 + 0x1C, 1);
    }
    if (parallel && second) {
      SetBit(base, view + 0x528, m.id);
      S32(base, globals + (vi + 4) * 8, 1);
    }
    SetBit(base, view + 0x4F0, m.id);
    SetBit(base, view + 0x57C, m.id);
    if (m.depth && depth) {
      SetBit(base, view + 0x544, m.id);
      if (parallel && (rel & 0x01800000u)) {
        const uint32_t va = globals + 0x3C, flag = rel & 0x01000000u ? 0x00010000u : 0x00000100u;  // the bytes +0x3D / +0x3E
        const uint32_t v = L32(base, va);
        S32(base, va, (v & ~(flag * 0xFFu)) | flag);
      }
    }
    if (large) SetBit(base, view + 0x560, m.id);
  }
  if (drawn) S32(base, view + 0xF7C, L32(base, view + 0xF7C) + drawn);
  SetBit(base, view + 0x490, e.head[5]);

  for (uint32_t i = 0; i < e.node_count; ++i) {
    const Node& n = e.node[i];
    const bool directional = (rel & 0x1000u) && (n.type == 2 || n.type == 3);
    if (!directional && (n.type == 0 || n.blocked)) continue;
    const uint32_t info = L32(base, view + 0x788) + n.light_id * 0x9C;
    for (uint32_t dpg = 0; dpg < 4; ++dpg)
      if (rel & (0x02000000u >> dpg)) S32(base, info + dpg * 0x1C + 0x1C, 1);
  }

  const uint32_t time = L32(base, renderer + 0x24);
  const float gap = float(double(std::bit_cast<float>(time)) - double(LF(base, renderer + 0x28)));
  if (LF(base, p + 0xB8) < float(double(gap) - double(LF(base, 0x8220CFFCu)))) S32(base, p + 0xBC, time);
  S32(base, p + 0xB8, time);
  S32(base, e.head[1] + 0x1BC, time);
  if (e.head[2]) {
    if (add) {
      DoOwnerAdd(base, owners, e.head[2], plan);
      e.owner_index = plan.index;
      ++g_s.owners_added;
    }
    S32(base, e.head[2] + 0x1AC, time);
  }
  ++g_s.done;
  g_s.meshes += drawn;
  g_s.lights += e.node_count;
  return true;
}

// Fills an entry's fixed part from the game's memory.
void Read(const uint8_t* b, uint32_t p, uint32_t compact, Entry& e) {
  std::memset(&e, 0, sizeof e);
  e.primitive = p;
  e.gen = g_gen;
  e.owner_index = ~0u;
  static constexpr uint32_t kHead[6] = {4, 8, 0xC, 0x10, 0x14, 0x1C}, kLights[4] = {0x80, 0xA4, 0xA8, 0xAC};
  for (uint32_t i = 0; i < 6; ++i) e.head[i] = L32(b, p + kHead[i]);
  for (uint32_t i = 0; i < 4; ++i) e.lights[i] = L32(b, p + kLights[i]);
  e.flags = L32(b, p + 0x30) & ~kPendingFlag;
  const uint32_t proxy = e.head[0];
  const auto no = [&](NotSimple w) { e.why = w; };
  if (L32(b, compact + 0x38) || L32(b, compact + 0x48)) return no(kLod);
  for (uint32_t i = 0; i < 3; ++i) {
    const float c = LF(b, compact + 0x10 + 4 * i), x = LF(b, compact + 0x1C + 4 * i);
    e.centre[i] = c;
    e.lo[i] = c - x;
    e.hi[i] = c + x;
  }
  e.radius = LF(b, compact + 0x28);
  e.radius2 = Mul(e.radius, e.radius);
  e.min2 = LF(b, compact + 0x2C);
  e.max2 = LF(b, compact + 0x30);
  e.boxed = true;
  if (L32(b, L32(b, proxy) + 0x30) != kRelevanceFn) return no(kOtherClass);
  e.proxy_flags = L32(b, proxy + 0x78);
  e.proxy_distance = LF(b, proxy + 0x88);
  if (e.proxy_flags & (0x06800000u | 0x18000000u)) return no(kProxyFlags);  // dynamic, owner rules
  if (L32(b, compact + 0x40) & 0x00080000u) return no(kOcclusion);
  if (e.head[4] > kMeshes) return no(kTooMany);
  for (uint32_t i = 0; i < e.head[4]; ++i) {
    const uint32_t m = L32(b, e.head[3] + 4 * i);
    e.mesh[i] = {L32(b, m + 0xF0), LF(b, m + 0xE0), LF(b, m + 0xE4), int8_t(b[m + 0xC0]), uint8_t((L32(b, m + 0xD0) & 0x40000u) != 0), 0};
  }
  e.mesh_count = uint8_t(e.head[4]);
  for (uint32_t n = e.lights[0]; n; n = L32(b, n + 0x34)) {
    const uint32_t type = b[L32(b, n + 0xC) + 0x164], flags = L32(b, n + 0x14);
    if (!NodeMatters(type, flags)) continue;
    if (e.node_count == kNodes) return no(kTooMany);
    e.node[e.node_count++] = {L32(b, n + 8), uint16_t(type), uint16_t((flags & 0x40000000u) != 0)};
  }
  e.simple = true;
}

Entry& Build(const uint8_t* base, uint32_t p, uint32_t compact, Entry* e) {
  if (!e) {
    Entry* set = Set(p);
    static uint32_t turn = 0;
    e = set[0].gen != g_gen || !set[0].primitive ? set : set[1].gen != g_gen || !set[1].primitive ? set + 1 : set + (++turn & 1);
    if (e->gen == g_gen && e->primitive) ++g_s.replaced;
  }
  Read(base, p, compact, *e);
  ++g_s.built;
  return *e;
}

// After the game's 82A0D038 for this object: keep what it worked out.
void Learn(const uint8_t* base, uint32_t p, uint32_t compact, uint32_t view) {
  if (g_check) Read(base, p, compact, g_again);
  const uint32_t live = L32(base, p + 0x30);
  if ((live & kPendingFlag) || int32_t(L32(base, p + 0x14)) <= 0 || L32(base, kFadeSwitch)) return;
  Entry* e = Find(p);
  if (!e || !GuardsHold(base, p, live, *e) || (e->simple && L32(base, e->head[0] + 0x78) != e->proxy_flags))
    e = &Build(base, p, compact, e);
  if (!e->simple) {
    ++g_s.simple[e->why];
    return;
  }
  if (L32(base, e->head[0] + 0x68)) return;  // decals: this relevance is not the bare object's
  uint32_t key[3];
  Keys(base, view, key);
  const uint32_t rel = L32(base, L32(base, view + 0x4E4) + 4 * e->head[5]) & kRelMask;
  uint32_t r = 0;
  while (r < e->rels && std::memcmp(e->rel[r].key, key, sizeof key)) ++r;
  if (r == e->rels) {
    if (r == 2) r = 1;  // the first one stays: mostly the main view's
    else ++e->rels;
    std::memcpy(e->rel[r].key, key, sizeof key);
  }
  e->rel[r].value = rel;
  if (rel & 0x80000000u) e->node_rel = rel;  // the walk has just set the nodes' flag for it
}

void Report() {
  const auto now = std::chrono::steady_clock::now();
  Stats& s = g_s;
  const uint64_t frame = g_sa2_game_frames.load(std::memory_order_relaxed);
  if (s.since != std::chrono::steady_clock::time_point{}) {
    if (now - s.since < std::chrono::seconds(10)) return;
    const double f = double(std::max<uint64_t>(frame - s.frame0, 1));
    REXLOG_INFO("[object-table] a frame: {:.1f} objects, {:.1f} from the table ({:.1f} %): {:.1f} drawn, {:.1f} too far, {:.1f} hidden, "
                "{:.1f} not shown; {:.1f} meshes, {:.1f} lights, {:.1f} owners ({:.1f} added); {:.2f} built, {:.2f} replaced, {:.2f} dropped, "
                "{} times emptied, {} calls from another thread",
                s.calls / f, (s.done + s.cut + s.hidden + s.not_shown) / f,
                100.0 * (s.done + s.cut + s.hidden + s.not_shown) / std::max<uint64_t>(s.calls, 1), s.done / f, s.cut / f, s.hidden / f,
                s.not_shown / f, s.meshes / f, s.lights / f, s.owners / f, s.owners_added / f, s.built / f, s.replaced / f, s.dropped / f,
                s.flushed, s.other_thread);
    std::string left;
    for (uint32_t i = 0; i < kWhys; ++i)
      if (s.why[i]) left += fmt::format(" {} {:.2f};", kWhyNames[i], s.why[i] / f);
    for (uint32_t i = 0; i < kNotSimples; ++i)
      if (s.simple[i]) left += fmt::format(" [{} {:.2f}]", kNotSimpleNames[i], s.simple[i] / f);
    REXLOG_INFO("[object-table] left to the game, a frame:{}", left.empty() ? " none" : left);
    if (g_check)
      REXLOG_INFO("[object-table] check since the start: {} objects done twice, {} differences, {} untracked changes", g_compared, g_wrong,
                  g_untracked);
  }
  s = {};
  s.since = now;
  s.frame0 = frame;
}

bool OwnThread() {
  if (g_owner_thread == std::thread::id{}) g_owner_thread = std::this_thread::get_id();
  if (g_owner_thread == std::this_thread::get_id()) return true;
  ++g_s.other_thread;
  return false;
}

void Drop(uint32_t primitive) {
  if (g_owner_thread == std::thread::id{}) return;  // nothing kept yet
  if (g_owner_thread != std::this_thread::get_id()) {
    ++g_s.other_thread;
    g_flush.store(true, std::memory_order_release);
    return;
  }
  if (Entry* e = Find(primitive)) {
    e->primitive = 0;
    ++g_s.dropped;
  }
}
void DropAll() {
  if (g_owner_thread == std::this_thread::get_id()) {
    ++g_gen;
    ++g_s.flushed;
  } else {
    g_flush.store(true, std::memory_order_release);
  }
}
void SceneChange(const uint8_t* base, uint32_t primitive) {
  if (L32(base, primitive + 0xC4)) DropAll();  // it has a distance-swap parent
  else Drop(primitive);
}

// The check: memory the game's code may write for the object, besides what Fast() itself wrote.
struct Region {
  uint32_t va;
  std::vector<uint8_t> after;
};
std::vector<Region> g_regions;

void Checked(PPCContext& ctx, uint8_t* base, void (*game)(PPCContext&, uint8_t*)) {
  const uint32_t p = ctx.r4.u32, callback = ctx.r3.u32, view = L32(base, callback + 0x50), renderer = L32(base, callback + 0x68);
  Entry* const e = Find(p);
  if (!e || !e->boxed) {
    Leave(e ? kNotSimple : int32_t(L32(base, p + 0x14)) <= 0 ? kNoStatic : kNoEntry);
    game(ctx, base);
    return;
  }
  const Entry before = *e;
  g_again.primitive = 0;
  static std::vector<std::pair<uint32_t, uint32_t>> list;  // address, size
  list.clear();
  list.push_back({view, 0xFE0});
  list.push_back({p, 0xD0});
  list.push_back({e->head[0], 0x90});
  list.push_back({e->head[1] + 0x1B0, 0x10});
  if (e->head[2]) list.push_back({e->head[2] + 0x1A0, 0x10});
  list.push_back({L32(base, kGlobals), 0x80});
  list.push_back({renderer, 0xD0});
  const uint32_t rel_va = L32(base, view + 0x4E4) + 4 * e->head[5];
  list.push_back({rel_va, 4});
  if (const uint32_t set = L32(base, view + 0xFD4)) list.push_back({set + 4, 0x30});
  for (uint32_t i = 0; i < e->mesh_count; ++i)
    for (const uint32_t map : {0x50Cu, 0x528u, 0x4F0u, 0x57Cu, 0x544u, 0x560u}) list.push_back({BitWord(base, view + map, e->mesh[i].id), 4});
  for (uint32_t n = L32(base, p + 0x80), k = 0; n && k < 32; n = L32(base, n + 0x34), ++k) {
    list.push_back({n, 0x40});
    list.push_back({L32(base, view + 0x788) + L32(base, n + 8) * 0x9C, 0x9C});
  }
  g_log.clear();
  g_log_on = true;
  const bool done = Fast(base, callback, p, ctx.r5.u32, ctx.r6.u32);
  g_log_on = false;
  if (!done) {
    if (!g_log.empty()) REXLOG_ERROR("[object-table] check: object {:08X} written although left to the game", p);
    game(ctx, base);
    return;
  }
  g_regions.resize(std::max(g_regions.size(), list.size()));
  for (size_t i = 0; i < list.size(); ++i) {
    g_regions[i].va = list[i].first;
    g_regions[i].after.assign(base + list[i].first, base + list[i].first + list[i].second);
  }
  for (size_t i = g_log.size(); i-- > 0;) {
    const uint32_t v = __builtin_bswap32(g_log[i].before);
    std::memcpy(base + g_log[i].va, &v, 4);
  }
  game(ctx, base);

  ++g_compared;
  const auto wrong = [&](uint32_t va, uint32_t ours, uint32_t theirs, const char* where) {
    if (va == rel_va && !((ours ^ theirs) & ~0x3Fu)) return false;
    if (++g_wrong <= 40)
      REXLOG_WARN("[object-table] DIFFERENT: object {:08X} {} {:08X}: ours {:08X}, the game's {:08X}", p, where, va, ours, theirs);
    return true;
  };
  bool bad = false;
  for (size_t i = 0; i < list.size() && !bad; ++i) {
    const auto& after = g_regions[i].after;
    for (uint32_t o = 0; o < after.size() && !bad; o += 4) {
      const uint32_t ours = L32(after.data(), o), theirs = L32(base, g_regions[i].va + o);
      if (ours != theirs) bad = wrong(g_regions[i].va + o, ours, theirs, fmt::format("region {} +{:X}", i, o).c_str());
    }
  }
  for (size_t i = g_log.size(); i-- > 0 && !bad;) {
    bool last = true;
    for (size_t k = i + 1; k < g_log.size() && last; ++k) last = g_log[k].va != g_log[i].va;
    if (last && L32(base, g_log[i].va) != g_log[i].after) bad = wrong(g_log[i].va, g_log[i].after, L32(base, g_log[i].va), "write");
  }
  // The fixed part again: did it change without a hook noticing? (Not for an object cut before 82A0D038.)
  if (g_again.primitive != p) return;
  const auto same = [&](auto Entry::* field) { return !std::memcmp(&(before.*field), &(g_again.*field), sizeof(before.*field)); };
  const char* what = !same(&Entry::head) || !same(&Entry::flags)                        ? "primitive"
                     : !same(&Entry::lights) || !same(&Entry::node)                     ? "lights"
                     : !same(&Entry::proxy_flags) || !same(&Entry::proxy_distance)      ? "proxy"
                     : !same(&Entry::lo) || !same(&Entry::hi) || !same(&Entry::centre) || !same(&Entry::radius) ? "bounds"
                     : !same(&Entry::min2) || !same(&Entry::max2)                       ? "draw distances"
                     : !same(&Entry::mesh)                                              ? "meshes"
                     : before.simple != g_again.simple                                  ? "kind"
                                                                                        : nullptr;
  if (what && ++g_untracked <= 20) REXLOG_WARN("[object-table] UNTRACKED: object {:08X}: {} changed", p, what);
}

}  // namespace

void Me3ObjectTableDrop(uint32_t primitive) {
  if (On()) Drop(primitive);
}

// Before the game's 82AC3E90 (me3_perf_hooks.cpp, its size rule already in the record): an object it is about to drop for its distance
// never reaches 82A0D038, so its entry is made here.
void Me3ObjectTableSee(const uint8_t* base, uint32_t compact, double dist) {
  if (!g_on || g_owner_thread != std::this_thread::get_id()) return;
  if (!(dist > LF(base, compact + 0x30)) && !(dist < LF(base, compact + 0x2C))) return;
  const uint32_t p = L32(base, compact), live = L32(base, p + 0x30);
  if (live & kPendingFlag) return;
  Entry* e = Find(p);
  if (!e || !GuardsHold(base, p, live, *e)) Build(base, p, compact, e);
}

bool Me3OwnVisOn();  // me3_own_visibility.cpp
bool Me3OwnVisSee(const uint8_t* base, uint32_t primitive, uint32_t list, uint32_t depth);

REX_EXTERN(__imp__sub_82AC4380);
REX_HOOK_RAW(sub_82AC4380) {
  if (Me3OwnVisOn() && Me3OwnVisSee(base, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32)) [[unlikely]]
    return;
  if (!On() || !OwnThread()) {
    __imp__sub_82AC4380(ctx, base);
    return;
  }
  Stats& s = g_s;
  if (!(++s.calls & 255)) Report();
  if (g_flush.load(std::memory_order_relaxed) && g_flush.exchange(false, std::memory_order_acquire)) DropAll();
  static uint32_t light_switch = 0;  // decides about light nodes in 82A0DF98
  if (const uint32_t v = L32(base, kLightSwitch); v != light_switch) {
    light_switch = v;
    DropAll();
  }
  if (g_check) {
    Checked(ctx, base, [](PPCContext& c, uint8_t* b) { __imp__sub_82AC4380(c, b); });
    return;
  }
  if (banjo::renut_gpu::Me3AbTargetOn(238) && Fast(base, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32)) return;
  __imp__sub_82AC4380(ctx, base);
}

REX_EXTERN(__imp__sub_82A0D038);
REX_HOOK_RAW(sub_82A0D038) {
  if (!On() || !OwnThread()) {
    __imp__sub_82A0D038(ctx, base);
    return;
  }
  const uint32_t compact = ctx.r6.u32, view = L32(base, ctx.r3.u32 + 0x50) + ctx.r4.u32 * 0xFE0;
  // The game rebuilds the meshes' draw lists in this call: nothing kept about them holds any more.
  if (L32(base, L32(base, compact) + 0x30) & kPendingFlag) Drop(L32(base, compact));
  __imp__sub_82A0D038(ctx, base);
  Learn(base, L32(base, compact), compact, view);
}

REX_EXTERN(__imp__sub_829EF1B8);
REX_HOOK_RAW(sub_829EF1B8) {  // AddToScene(primitive)
  const uint32_t primitive = ctx.r3.u32;
  __imp__sub_829EF1B8(ctx, base);
  if (On()) SceneChange(base, primitive);
}
REX_EXTERN(__imp__sub_829EF8A8);
REX_HOOK_RAW(sub_829EF8A8) {  // RemoveFromScene(primitive)
  if (On()) SceneChange(base, ctx.r3.u32);
  __imp__sub_829EF8A8(ctx, base);
}
// The proxy's "force dynamic" flag: set at once, or by the command (proxy at +4).
REX_EXTERN(__imp__sub_825B1A18);
REX_HOOK_RAW(sub_825B1A18) {
  const uint32_t proxy = ctx.r3.u32;
  __imp__sub_825B1A18(ctx, base);
  // With a render thread this only queued the command; the hook below does the work then.
  if (On() && !L32(base, 0x83AFB7A4u))
    if (const uint32_t primitive = L32(base, proxy + 0x10)) Drop(primitive);
}
REX_EXTERN(__imp__sub_825B1B10);
REX_HOOK_RAW(sub_825B1B10) {
  const uint32_t proxy = L32(base, ctx.r3.u32 + 4);
  __imp__sub_825B1B10(ctx, base);
  if (On())
    if (const uint32_t primitive = L32(base, proxy + 0x10)) Drop(primitive);
}
