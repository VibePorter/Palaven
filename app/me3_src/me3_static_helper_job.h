// ME3 (2026-12-23): what UE3's render thread (me3_static_helper.cpp) and the helper (me3_static_helper_lists.cpp) hand each other.
#pragma once

#include <rex/ppc.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <vector>

#include "me3_static_helper.h"
#include "renut_engine/gpu/backend/draw_batch.h"

namespace me3_static_job {

struct Snapshot {  // the device and the view when the visible objects are known; the same for all lists of the frame
  alignas(64) uint8_t device[0x3308];
  alignas(64) uint8_t view[0xFE0];
  alignas(8) uint8_t samplers[26 * 12];
  uint32_t device_at = 0, view_at = 0, samplers_at = 0, sampler_bytes = 0;
};

// Parts of the device a list keeps bits of, as they were when the pass drew it a frame ago: other passes change them after the kick.
struct DeviceBits {
  static constexpr uint32_t kFetchAt = 0x480, kFetchBytes = 0x270, kStateAt = 0x2790, kStateBytes = 0x2AA4 - 0x2790, kMoreAt = 0x2FE0,
                            kMoreBytes = 0x3060 - 0x2FE0;
  alignas(8) uint8_t fetch[kFetchBytes], state[kStateBytes], more[kMoreBytes];
  uint8_t target[4];  // +0x31F8
  void From(const uint8_t* device) {
    std::memcpy(fetch, device + kFetchAt, kFetchBytes);
    std::memcpy(state, device + kStateAt, kStateBytes);
    std::memcpy(more, device + kMoreAt, kMoreBytes);
    std::memcpy(target, device + 0x31F8, 4);
  }
  void To(uint8_t* device) const {
    std::memcpy(device + kFetchAt, fetch, kFetchBytes);
    std::memcpy(device + kStateAt, state, kStateBytes);
    std::memcpy(device + kMoreAt, more, kMoreBytes);
    std::memcpy(device + 0x31F8, target, 4);
  }
};

enum State : uint32_t { kWaiting, kReading, kRead, kTaken };  // kTaken: UE3's render thread makes the list itself

struct Left {  // a visible link the game's code draws, or the meshes of one that it draws
  uint32_t link = 0, first = 0, count = 0;
  bool two_passes = false;
};
struct Mesh {
  uint32_t mesh = 0, element = 0;
};

struct Kept;  // the links as read: me3_static_helper_lists.cpp's
Kept* NewKept();

struct Job {
  // set before the helper sees it
  int which = 0, kind = 0;
  uint32_t list = 0, view = 0, visible = 0;  // 'visible': the bitmap's address
  uint32_t late[4] = {};
  DeviceBits bits;
  bool cut = false;  // the small-light cut
  float factor = 0.0f, max_radius = 0.0f;
  std::vector<uint8_t> evaluated;  // by link index: its material is ready this frame
  renut::gpu::LinkDraws* out = nullptr;
  Kept* kept = NewKept();
  // the helper's, from kRead on
  std::atomic<uint32_t> state{kWaiting};
  uint32_t draws = 0;
  renut::gpu::LinkDraw first;
  std::vector<uint32_t> opened;
  std::vector<Left> left;
  std::vector<Mesh> left_meshes;
  uint64_t visible_meshes = 0, small = 0;
  // the helper's, once out->open is 0
  std::vector<uint32_t> stamps;
  std::atomic<bool> filled{false};
  // UE3's render thread's; read by the helper
  std::atomic<bool> dropped{false}, wanted{false};
};

// On the helper: which links and meshes are visible and ours; their draws.
void ReadJob(PPCContext& ctx, uint8_t* base, const Snapshot& snapshot, Job& job);
void FillJob(uint8_t* base, const Snapshot& snapshot, Job& job);

}  // namespace me3_static_job
