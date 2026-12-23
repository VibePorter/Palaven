// ME3 (2026-12-22, me3_prepass_batch.cpp, me3_base_batch.cpp): indexed draws that differ from a queued one only in the
// index buffer, the range and a few device bytes (constants, a stream). They go with its capture; the render thread draws
// them right after it, through DrawStateLocked, as if each had been queued with those bytes changed (backend/queued.cpp).
// No other include: the game's hooks use it without the renderer's headers.
#pragma once

#include <atomic>
#include <cstdint>
#include <vector>

namespace renut::gpu {

struct BatchFollower {
  uint32_t index_buffer = 0;  // the D3D resource's address (device + kDeviceOffsetIndexBuffer)
  uint32_t start_index = 0, count = 0;
};
// Device bytes every follower has its own of: 'size' bytes at device + 'at', inside the fetch constants, the float
// constants or the bytes after them.
struct BatchPatch {
  uint32_t at = 0, size = 0;
};
struct BatchFollowers {
  std::vector<BatchFollower> draws;
  std::vector<BatchPatch> patches;  // the same for all
  std::vector<uint8_t> bytes;       // guest byte order: the patches' bytes in order, one draw after another
  void Clear() {
    draws.clear();
    patches.clear();
    bytes.clear();
  }
};
// The queued draw. 'plain': indexed, no user memory, no tessellation, not a recording command buffer.
struct BatchDraw {
  uint32_t primitive = 0, start_index = 0, count = 0;
  bool plain = false;
};
// Called in QueueDraw on the thread that set it, for each of its draws: fills 'followers' or leaves them empty.
struct DrawBatchHook {
  void (*on_draw)(void *self, const BatchDraw &draw, BatchFollowers &followers);
  void *self;
};
void SetDrawBatchHook(DrawBatchHook *hook);  // this thread's; null: none
// ME3 (2026-12-22, me3_native_umbra_tests.cpp): Umbra's box tests of one command as one queue item: draws of the device's
// state as it is, each with vertices and 32-bit indices of its own, inside an occlusion query of its own.
struct BoxDraw {
  uint64_t query = 0;                       // the issue's serial
  uint32_t vertices = 0, vertex_count = 0;  // byte offset into BoxDraws::bytes, count
  uint32_t indices = 0, index_count = 0;
};
struct BoxDraws {
  std::vector<BoxDraw> draws;
  std::vector<uint8_t> bytes;                                         // guest byte order
  void (*query_op)(uint64_t end_seq, uint64_t begin_seq) = nullptr;  // on the render thread, around each draw
};
BoxDraws *TakeBoxDraws();                                                       // empty, from a pool
bool QueueBoxDraws(uint32_t device_va, uint32_t primitive, uint32_t stride, BoxDraws *boxes);  // takes 'boxes' either way
// ME3 (2026-12-23, me3_static_prepass.cpp): indexed draws whose device bytes the game's side computed itself, as one queue
// item. The render thread's device copy takes each draw's patches (they stay for the draws after it), and is restored at the
// end: the caller then writes the same bytes to the guest device, with the constants' marks, for the next draw's delta.
struct LinkDraw {
  uint32_t index_buffer = 0, primitive = 0, start_index = 0, count = 0;
  uint32_t patches = 0;  // how many of LinkDraws::patches are applied before it
};
struct LinkDraws {
  std::vector<LinkDraw> draws;
  std::vector<BatchPatch> patches;
  std::vector<uint8_t> bytes;  // guest byte order: the patches' bytes in order
  std::atomic<uint32_t> open{0};  // 1: queued by QueueOpenLinkDraws while another thread still makes the draws
  void Clear() {
    draws.clear();
    patches.clear();
    bytes.clear();
    open.store(0, std::memory_order_relaxed);
  }
};
LinkDraws *TakeLinkDraws();                                  // empty, from a pool
bool QueueLinkDraws(uint32_t device_va, LinkDraws *links);  // takes 'links' either way
// ME3 (2026-12-23, me3_static_helper.cpp): the same for draws another thread makes: 'links' has 'open' set, 'first' is its first
// draw. The render thread waits at the item until CloseLinkDraws. False: not queued, 'links' stays the caller's.
bool QueueOpenLinkDraws(uint32_t device_va, LinkDraws *links, const LinkDraw &first);
void CloseLinkDraws(LinkDraws *links);  // all is in it; the caller does not touch it afterwards
void GiveBackLinkDraws(LinkDraws *links);  // to the pool, not queued
struct OpenLinkDrawsWaits {
  uint64_t items = 0, waited = 0, ns = 0;
};
OpenLinkDrawsWaits TakeOpenLinkDrawsWaits();  // since the last call
// Constant groups (bit 63 - group) written into the device outside the game's setters: they go with the chain's next delta even
// when the game's SetVertexShader / SetPixelShader (sub_82E8A470, sub_82E8A1B8) takes their pending marks away first: it clears
// those of the groups the new shader has literals in.
void KeepChainConstants(uint32_t device_va, uint64_t vs, uint64_t ps);
bool DrawBatchesPossible();                  // the delta chain with its constants is on, and no draws are held back

}  // namespace renut::gpu
