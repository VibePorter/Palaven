/**
 * @file    gpu/render/draw.h
 * @brief   Guest draws, clears and resolves, recorded from the D3D device's
 *          state at the time of the call.
 *
 * The hooked D3D entry points hand over the call's arguments; everything else
 * (bound shaders, declaration, streams, textures, render targets, render state
 * and constants) is read from a snapshot of the guest D3DDevice, which the
 * game's Set* calls and inline state writes keep current: taken at the call
 * (queued.h) or when a command buffer recorded it. These run on the render
 * thread (render_thread.h) and require State().mutex.
 */
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <vector>
#include <memory>

#include <rex/types.h>

#include "renut_engine/gpu/d3d/d3d.h"
#include "renut_engine/gpu/backend/video.h"

namespace renut::gpu {
// Diagnostic selection follows the scene's current depth resolve, not a heap
// address from another run (guest resource addresses may change at startup).
u32 DiagnosticSceneDepthTextureLocked();

// banjo-nx (2026-10-19, render-thread proposal 1, banjo_renut_store_cards): whether no page of the guest range at
// 'data' (physical memory, through any of its views) was written since interval 'proven' (CardsInterval at the time),
// reading and clearing its cards as the vertex copies' proof does; and the current interval (one per kick).
bool GuestRangeCardsClean(const u8 *data, size_t bytes, uint64_t proven);
uint64_t CardsInterval();

struct DrawCall {
  u32 primitive = 0;  // D3DPRIMITIVETYPE (Xenos primitive type)
  // Non-indexed: 'count' vertices from start_vertex.
  // Indexed: 'count' indices from start_index; vertex = base_vertex + index.
  bool indexed = false;
  u32 start_vertex = 0;
  u32 count = 0;
  i32 base_vertex = 0;
  u32 start_index = 0;

  // DrawIndexedTessellatedVertices: 'primitive' is a patch type (triangle or
  // quad patches), base_vertex the first patch and 'count' the patch count;
  // in adaptive mode the indices from start_index on are the patches' edge
  // tessellation factors. Drawn as one instance per patch
  // (renutVertexRegisters in shader_common.h).
  bool tessellation = false;

  // Draw*UP / Begin*Vertices: stream 0 comes from here instead of its fetch
  // constant, and indices (when indexed) from up_indices: copies the renderer
  // owns, taken when the game's data was complete (queued.h).
  const u8 *up_vertices = nullptr;
  u32 up_stride = 0;
  u32 up_vertex_count = 0;
  const u8 *up_indices = nullptr;
  bool up_indices_32 = false;

  // ME3 (2026-12-22, me3_instancing): not 0: this many copies of the mesh in one draw, by the vertex shader's instanced
  // copy; copy i's world matrix is at c(kInstanceRegister + 4 * i) instead of c6-c9.
  u32 instances = 0;
  // me3_instancing_base: the colour pass's copies: kBaseInstanceRegisters registers each (c6-c14), and the buffer their
  // baked light is read from (InstanceLightMaps).
  plume::RenderBuffer *instance_buffer = nullptr;
  u32 instance_buffer_bytes = 0;
};
constexpr u32 kBaseInstanceRegisters = 9, kMaxBaseInstances = 26;  // c16-c249; the shaders have literals from c252 on
// ME3 (2026-12-22, me3_instancing_base): where the copies of one mesh have their baked light. Open: whether the device's
// draw is one the instanced copies of its vertex shader take (the shader, the declaration, the back end). Find: the light map
// of the copy whose bytes the device has now, when its host copy is made and current. Requires State().mutex.
struct InstanceLightMap {
  plume::RenderBuffer *buffer = nullptr;
  u32 buffer_bytes = 0;
  u32 block = 0;  // the offset / 256
};
class InstanceLightMaps {
public:
  bool Open(const u8 *device_state, const DrawCall &call, u32 stream);
  bool Find(const u8 *device_state, const DrawCall &call, InstanceLightMap &out);

private:
  const void *vs_ = nullptr, *declaration_ = nullptr;
  const u32 *strides_ = nullptr;
  u32 stream_ = 0, first_vertex_ = 0, vertex_range_ = 0;
};
constexpr u32 kInstanceRegister = 16, kMaxMeshInstances = 60;
// Whether the device's vertex shader has an instanced copy (built on first use). Requires State().mutex.
bool InstancedShaderReadyLocked(const u8 *device_state);
// me3_instancing_census: the device's shader hashes and its declaration's elements as text.
std::string DescribeDrawShadersLocked(const u8 *device_state, bool elements);

// Reads the guest vertex buffers (and vertex fetch buffers) the draws recorded
// since the last call use into their host copies. Draws leave the reads for
// the device's KickOff, which calls this, as the GPU reads them only once the
// ring is kicked; the game may write them after the draw call until then.
// Also before the command list is submitted.
void FlushVertexFillsLocked();

// The float constants of a replayed draw: the groups of four registers its
// command buffer had set by the draw (m_Pending bit 63 - group) are in the
// draw's snapshot, the rest are the running device's.
struct ReplayConstants {
  const u8 *running = nullptr;
  uint64_t vs_set = 0, ps_set = 0;
  // Groups written since the last draw of this replay that uploaded its
  // constants (same bit order), which only those need comparing: Replay
  // gathers each op's writes, the upload consumes them. 'replay' tells
  // replays apart (0: unknown, compare everything); within one the running
  // device is the same.
  uint64_t *vs_dirty = nullptr, *ps_dirty = nullptr;
  uint64_t replay = 0;
};

// A draw from a device state snapshot (kDeviceSnapshotSize bytes laid out as
// the guest D3DDevice). Without 'replay', every float constant is the
// snapshot's.
bool DrawStateLocked(const u8 *device_state, const DrawCall &call,
                     const ReplayConstants *replay = nullptr);

// sa2-nx (2026-10-20, sa2_renut_chain_reuse): set by backend/queued.cpp around a draw of its delta chain
// (sa2_renut_snapshot_deltas): the device chunks that changed since the chain's previous draw. The chain's chunks: the
// 30 of 64 bytes before the float constants (device bytes 0-1919), then 47 from the bool constants on (10112-13087,
// the last one 32 bytes). 'seq' numbers the chain's draws (consecutive, from 2; a whole copy marks every chunk); 0 for
// any other draw. A memo of a draw's derived state is valid for the next draw when its seq is the memo's + 1 and none
// of the chunks it reads changed.
// ME2 (2026-10-28, me2_renut_repeat_draws): consts_changed, whether any float constant may have changed as well (the
// chunks leave them out); true unless the chain knows they did not.
struct ChainHint {
  uint64_t seq = 0;
  uint64_t changed[2] = {};
  bool consts_changed = true;
};
extern ChainHint g_chain_hint;
constexpr u32 kChainHeadChunks = 30;
constexpr u32 kChainTailBegin = 10112;
// The chain chunk of a device byte outside the float constants.
constexpr u32 ChainChunkOf(u32 device_offset) {
  return device_offset < kChainTailBegin ? device_offset / 64 : kChainHeadChunks + (device_offset - kChainTailBegin) / 64;
}
// Whether any chunk of device bytes [first, last] changed (both outside the float constants, on the same side).
inline bool ChainChanged(const ChainHint &h, u32 first, u32 last) {
  for (u32 c = ChainChunkOf(first); c <= ChainChunkOf(last); ++c) {
    if ((h.changed[c / 64] >> (c % 64)) & 1)
      return true;
  }
  return false;
}

// MakeKey reads the main state packets AND m_PointPacket's polygon offsets. Missing the latter reused a
// preceding shadow/decal draw's bias. Both ranges fit in word 0: one mask test keeps this per-draw check cheap.
inline bool PipelineKeyStateChanged(const ChainHint &h) {
  constexpr uint64_t mask = [] {
    uint64_t bits = 0;
    for (u32 c = ChainChunkOf(10112); c <= ChainChunkOf(10599); ++c)
      bits |= uint64_t(1) << c;
    constexpr u32 first = u32(offsetof(d3d::Device, m_PointPacket));
    constexpr u32 last = first + sizeof(d3d::Device::m_PointPacket) - 1;
    static_assert(ChainChunkOf(last) < 64);
    for (u32 c = ChainChunkOf(first); c <= ChainChunkOf(last); ++c)
      bits |= uint64_t(1) << c;
    return bits;
  }();
  return (h.changed[0] & mask) != 0;
}

struct ClearRect {
  i32 x1, y1, x2, y2;
};

// Predicated tiling (D3DDevice_BeginTiling .. EndTiling): the tile rects, in
// screen space; count 0 ends tiling. A draw predicated to one tile
// (d3d::kDeviceOffsetPredication) is set up for that tile's EDRAM, which the
// GPU resolves to the tile's rect: the host cuts it to the rect, offsetting
// it there unless its viewport spans the screen (see ComputeViewport).
void SetTilesLocked(const ClearRect *rects, u32 count);

// The predication mask of the RunCommandBuffer being replayed, which the
// replayed draws' own masks narrow; ~0 outside a replay. Returns the previous.
u32 SetReplayPredicationLocked(u32 mask);

// D3DDevice_ClearF. flags: 0x1-0x8 render targets 0-3, 0x10 depth, 0x20 stencil.
void ClearStateLocked(const u8 *device_state, u32 flags, const ClearRect *rect,
                      const float color[4], float depth, u32 stencil);

// D3DDevice_Resolve. flags & 7: source (0-3 render target, 4 depth);
// 0x100 clear the color target after, 0x200 clear depth/stencil after.
// 'dest_format': the destination header's fetch constant when the resolve was
// issued, or nullptr to read the header now.
struct HostTexture;

// banjo-nx (2026-10-19, banjo_renut_depth_words_lazy): 'dest' (a depth resolve destination) is read through its words:
// writes them now if its last resolve did not (from the unchanged source), and from now on at every resolve.
void EnsureDepthWordsLocked(HostTexture &dest);

void ResolveStateLocked(const u8 *device_state, u32 flags, const ClearRect *source_rect,
                        u32 dest_texture_va, const d3d::TextureFetchConstant *dest_format,
                        i32 dest_x, i32 dest_y, u32 dest_level, u32 dest_slice,
                        const float clear_color[4], float clear_depth, u32 clear_stencil);

// Reads render target 'source' (0-3) of the device state back for the CPU:
// what a color resolve of its rect (0, 0, width, height) into an X8R8G8B8
// texture would write, untiled, as width x height guest words (bytes
// FF RR GG BB each), row after row; the host texels a guest pixel covers at
// the target's render scale are averaged. 'width' and 'height' come back
// clamped to the target. Submits the open command list and waits for the GPU.
bool ReadRenderTargetLocked(const u8 *device_state, u32 source, u32 &width, u32 &height,
                            std::vector<u32> &words);

// What Swap scans out for the guest front buffer texture, or an empty image.
PresentImage FrontBufferImageLocked(u32 texture_va);
// banjo-nx (2026-10-19): the texture at that address holds what a resolve wrote (not a new, uninitialised image).
bool FrontBufferWrittenLocked(u32 texture_va);

// A vertex declaration record at 'declaration_va' is being destroyed.
void ForgetVertexDeclarationLocked(u32 declaration_va);

// Once per guest Swap: ages the converted vertex stream cache and drops the
// streams no draw has read for a while.
void AdvanceStreamCacheFrameLocked();

// For the memory report: the converted vertex stream and index caches (the
// pool's host memory and what the copies in it take).
struct StreamCacheMemory {
  uint64_t pool_bytes = 0;
  uint64_t cached_bytes = 0;
  size_t streams = 0;
  size_t index_ranges = 0;
};
StreamCacheMemory StreamCacheMemoryLocked();

// ME2 (2026-10-27, me2_occlusion_queries: app/me2_src/me2_occlusion.cpp): set by the game's side, render thread only.
// Around each guest draw DrawStateLocked records on the host: before returns the occlusion query it began around the
// draw (UINT32_MAX = none), after ends it.
extern uint32_t (*g_occlusion_before_draw)(plume::RenderCommandList *cmd);
extern void (*g_occlusion_after_draw)(plume::RenderCommandList *cmd, uint32_t query);
// ME3 (2026-12-14, me3_occlusion_queries_kick): true when an occlusion query closed in the open list and none is open
// now: DrawStateLocked then ends and submits the list before this draw (as a 619 split), so the GPU gets the batch of
// query draws now instead of at a later kick or the present. Render thread, State().mutex held. Null: never.
extern bool (*g_occlusion_kick_wanted)();

// ME2 (2026-10-28, me2_occlusion_umbra_defer: app/me2_src/me2_occlusion.cpp): render thread only, under State().mutex.
// g_defer_draws: true while the draws the render thread takes now are to be held back; backend/queued.cpp then hands
// each to g_defer_push (its depth target and a replay: replay(true) draws it with a private copy of its device,
// replay(false) only releases it; a non-zero second argument draws it into that depth target instead, with no colour
// target). g_before_depth_resolve: called by a depth resolve before it reads the depth target
// (its device address); g_frame_end: called at each present.
extern bool (*g_defer_draws)();
extern void (*g_defer_push)(std::function<void(bool draw, u32 retarget_depth_va)> replay, u32 depth_va);
extern void (*g_before_depth_resolve)(u32 depth_va);
extern void (*g_frame_end)();
// me2-nx-deko (2026-11-06, me2_renut_color_handover): true while the A/B rotation has the colour hand-over off.
extern bool (*g_color_handover_ab_off)();
extern bool (*g_delta_raw_ab_off)();  // me2-nx-deko (2026-11-06): me2_ab_cycle "delta_raw" (backend/queued.cpp)

// ME2 (2026-10-28, me2_occlusion_umbra_cpu: app/me2_src/me2_occlusion.cpp): the frame's scene depth reduced to a grid
// for Umbra's occlusion tests on the CPU. g_occlusion_depth_on: set by the game's side before the first frame. Each
// full-size (1280x720 guest) depth resolve of a frame dispatches the reduction (the frame's last one is kept) with the
// view-projection OcclusionDepthViewLocked last noted (queued by the UE3 render thread at its view set-up, so it is the
// same frame's); the grid reaches OcclusionDepthLatest when the frame's GPU work is known done (WaitSlotLocked).
struct OcclusionDepthGrid {
  uint64_t frame = 0;  // the game frame of the view-projection
  uint32_t width = 0, height = 0;
  float view_projection[16] = {};  // UE3 FMatrix, row vectors: clip = (x, y, z, 1) * M
  std::vector<float> cells;        // nearest, farthest depth per cell, row after row
};
extern bool g_occlusion_depth_on;
extern uint32_t g_occlusion_grid_w, g_occlusion_grid_h;  // set with g_occlusion_depth_on, before the first capture
extern uint32_t g_occlusion_capture_resolve;  // which full-size depth resolve of a frame is taken (0 = each, last kept)
void OcclusionDepthViewLocked(const float view_projection[16], uint64_t frame);
void OcclusionDepthCollectLocked(uint32_t slot);
std::shared_ptr<const OcclusionDepthGrid> OcclusionDepthLatest();
uint64_t OcclusionDepthCaptures();  // ME3 (2026-12-22, me3_umbra_cpu report): reductions dispatched so far

// ME2 (2026-10-28, me2_renut_repeat_draws): chain draws DrawStateLocked made as a repeat of the previous one (the same
// device: only the geometry, the query and the draw recorded), for the 10 s log.
extern std::atomic<uint64_t> g_repeat_draws;

} // namespace renut::gpu
