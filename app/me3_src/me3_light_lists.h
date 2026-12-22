// ME3 (2026-12-22): the light list walk of sub_82A0D038 (per visible primitive) without its dead nodes; me3_light_lists.cpp
// explains. tools/me3/hotloops.py puts these calls into the generated loop 82A0DEB4..82A0E11C.
#pragma once

#include <cstdint>

namespace me3 {

struct LightWalk {              // UE3's render thread only
  const uint32_t* next = nullptr;
  uint32_t left = 0;
  bool active = false;          // the walk in progress goes through the short list
};
extern LightWalk g_light_walk;
extern bool g_light_lists;        // me3_light_lists or its check
extern bool g_light_lists_check;

uint32_t LightFirstSlow(const uint8_t* base, uint32_t primitive, uint32_t head);
void LightCheckSlow(const uint8_t* base, uint32_t node, uint32_t live);

// The first node to walk, 0: none. 'head': the list's first (not 0).
inline uint32_t LightFirst(const uint8_t* base, uint32_t primitive, uint32_t head) {
  return g_light_lists ? LightFirstSlow(base, primitive, head) : head;
}
// 'node': the next one in the game's list.
inline uint32_t LightNext(const uint8_t* base, uint32_t node) {
  LightWalk& w = g_light_walk;
  if (!w.active) return node;
  if (!w.left) return 0;
  node = *w.next++;
  if (--w.left) {  // the game's own hint is for its next node, mostly one left out here
    __builtin_prefetch(base + *w.next);
    __builtin_prefetch(base + *w.next + 0x34);
  }
  return node;
}
// Before the node's flags are stored. 'live': the game finds something to do.
inline void LightCheck(const uint8_t* base, uint32_t node, uint32_t live) {
  if (g_light_lists_check) LightCheckSlow(base, node, live);
}

}  // namespace me3
