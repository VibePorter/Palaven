// ME3 (2026-12-22, me3_prepass_batch.cpp, me3_base_batch.cpp): indexed draws that differ from a queued one only in the
// index buffer, the range and a few device bytes (constants, a stream). They go with its capture; the render thread draws
// them right after it, through DrawStateLocked, as if each had been queued with those bytes changed (backend/queued.cpp).
// No other include: the game's hooks use it without the renderer's headers.
#pragma once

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
bool DrawBatchesPossible();                  // the delta chain with its constants is on, and no draws are held back

}  // namespace renut::gpu
