// banjo-nx (package 28b): banjo_renut_record_worker. See banjo_renut_record.h.
#include "renut_engine/gpu/banjo_renut_record.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>  // ME3 (2026-12-13, ultimate port 251): the command stage's poll sleep
#include <type_traits>
#include <vector>

#include <plume_render_interface.h>
#include <plume_vulkan.h>
#if defined(PLUME_DEKO3D)
#include <plume_deko3d.h>
#endif
#include <unordered_map>

#include <rex/cvar.h>
#include <rex/logging.h>

#include "cpu/banjo_enhancements.h"
#include "me/me_platform_compat.h"  // RexSwitchPinCurrentThreadToCore and the priority helper (no-ops off the Switch)
#include "renut_engine/gpu/backend/backend.h"
#include "renut_engine/gpu/backend/render_thread.h"
#include "renut_engine/gpu/banjo_renut_tuning.h"

REXCVAR_DEFINE_BOOL(banjo_renut_record_worker, true, "Banjo/Enhancements",
                    "Renut's renderer (package 28b): its command recording split across two threads, as banjo-nx's "
                    "renderer's deferred recording: the render thread records into a proxy (each plume call copied "
                    "into a command stream) and a worker on another core plays it on the real command list in the "
                    "same order, so plume's and NVK's recording work (a quarter of the render thread on the console) "
                    "leaves the render thread. The list is ended and submitted once the worker has played all of it. "
                    "Same commands, same order. CPU group; in-run A/B target 14");
// ME2 (2026-10-26): core 2, not 0: me2_core_layout gives core 0 to UE3's game thread alone, and the worker (0x2E,
// above the guest threads) would preempt it there.
REXCVAR_DEFINE_INT32(banjo_renut_record_worker_core, 2, "Banjo",
                     "Renut's renderer, the Switch: the core of banjo_renut_record_worker's thread (-1: not pinned; "
                     "the render thread has banjo_ring_core, the pipeline workers banjo_background_compile_core)")
    .range(-1, 2);
// ME2 (2026-10-26): the same worker on deko3d. Its own key so the console can A/B it (the Vulkan one stays as it was).
// ME2 (2026-11-02): default OFF. naruto-nx measured the same worker on the console (recA1, in-run A/B target 14): the
// render thread 2.5 ms SLOWER with it (37.6 vs 35.1 ms, ~36k proxied commands and ~88 worker wakes a frame cost more
// than deko3d's cheap recording); ME2 never measured it. Turn it on with banjo_renut_ab_target = 14 to compare.
REXCVAR_DEFINE_BOOL(banjo_deko3d_record_worker, false, "Banjo/Enhancements",
                    "Renut's renderer on deko3d: command recording split across two threads like "
                    "banjo_renut_record_worker on Vulkan (the render thread records into a proxy, a worker on "
                    "banjo_renut_record_worker_core plays it on the real deko3d list in the same order)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

// ME3 (2026-12-13, ultimate port 251; banjo-nx 2026-11-21/22, "the render-thread rounds of 2026-11-21 (the core-3
// command stage)"): the deko3d command stage. The render thread records its command list into the stream (the
// recorder below, which ME3 already had as banjo_deko3d_record_worker's) and a thread on core 3 plays it into deko3d:
// plume's command list and libdeko3d's encoding leave Renut's render thread. Same commands, same order; the lists are
// still ended and submitted by the render thread after a drain (Video's SubmitAndWaitLocked, SubmitAndAdvance and
// KickLocked: so the game kicks, 619's forced split kicks and Umbra's kicks keep working as they are). Not taken:
// banjo_deko3d_stage_submit / _stage_swap / _stage_retired_free (the frame's end, submit and present played by the
// stage, the guest's constants swapped there: they restructure the present, the latency trim and PushFloatConstants,
// which port 316 has just changed), banjo_deko3d_cached_commands(_with_stage) (pokes libdeko3d's private command
// buffer layout), the warm helper (it prefetches for the base's guest command buffer replay, not ME3's hot path) and
// the render-thread cycles (the base's fast-draw code ME3 does not have): docs in work/port251_notes.md.
// Default OFF in ME3 (on in the base): ME3 runs in 4-core mode (process cores 0xF) but core 3 is not idle: the XMA
// decoder is pinned there (0x2B, ~15 %) and every guest thread, the frame-limiting UE3 render thread X824DFBB8 and the
// game thread X82BEC130 included, floats on cores 0-3 (mask 0xF, 0x3B; b31 rex_profile.log), CPU 250-290 % of 400 %.
// A 0x2E thread there preempts those threads, which is the base's own A/B 189 finding (the stage on the game's cores:
// fps -3.3 %), and Renut's render thread ("renut render", ~47 %) is not ME3's frame limiter. A/B it on the console
// (banjo_renut_ab_target = 182) before turning it on.
// renut_stage_core3_fallback (port 440's key, default true here): ME3 has no base "system core" (banjo_system_core),
// so core 3 when the process has it is the stage's only placement; false: only with banjo_deko3d_command_stage_any_core.
REXCVAR_DEFINE_BOOL(renut_stage_core3_fallback, true, "Renut",
                    "deko3d command stage (ME3: no base system core): the stage on core 3 when the process has it (the "
                    "NSP forwarder's 4-core mode), at banjo_deko3d_command_stage_priority, sharing the core with the XMA "
                    "decoder and the guest threads that float there. false: the stage needs "
                    "banjo_deko3d_command_stage_any_core")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(banjo_deko3d_command_stage, false, "Banjo/Enhancements",
                    "deko3d renderer (2026-11-21, the core-3 command stage; ME3 port 251, off by default: core 3 is "
                    "shared with ME3's guest threads): the render thread records its command list into a stream and a "
                    "thread on core 3 (4-core mode only) plays it into deko3d (plume's command list and libdeko3d's "
                    "encoding move off the render thread). Same commands, same order. In-run A/B target 182 (its off "
                    "half: the render thread records directly)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(banjo_deko3d_command_stage_priority, 0x2E, "Banjo",
                     "deko3d command stage: its thread's priority on core 3 (0x2E: below the XMA decoder and the audio "
                     "threads, 0x2B, above the game's threads, 0x3B)")
    .range(0x20, 0x3F)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(banjo_deko3d_command_stage_batch, 1024, "Banjo",
                     "deko3d command stage: commands recorded before a hand-over to its thread (each a possible wake: "
                     "fewer, larger hand-overs cost the render thread less; the list's last part waits for its play)")
    .range(64, 16384)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(banjo_deko3d_command_stage_poll_us, 200, "Banjo",
                     "deko3d command stage: with nothing to play its thread looks for work every this many microseconds "
                     "and the render thread never wakes it (each wake was a system call on the render thread); 0: woken "
                     "at each hand-over")
    .range(0, 5000)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(banjo_deko3d_command_stage_peek, 8, "Banjo",
                     "deko3d command stage: commands it reads ahead of the one it plays, prefetching the pipelines, "
                     "framebuffers and buffers they name (0: none)")
    .range(0, 64)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// banjo-nx (2026-11-22, console run c44): A/B 188 gave the render thread +0.3 %, GPU +0.4 %: off by default.
REXCVAR_DEFINE_INT32(banjo_deko3d_command_stage_stream_ahead, 0, "Banjo",
                     "deko3d command stage: the stream's line this many bytes past each command is prefetched as the "
                     "command is played (0: none)")
    .range(0, 4096)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// banjo-nx (2026-11-22, console run c44): A/B 189 gave the render thread -1.5 % a draw but all threads' CPU +2.5 % and
// fps -3.3 %. Off by default (core 3 alone).
REXCVAR_DEFINE_BOOL(banjo_deko3d_command_stage_float, false, "Banjo",
                    "deko3d command stage: its thread may run on cores 1-3, core 3 preferred, so Horizon moves it to core "
                    "1 or 2 while core 3 is busy. Off: on core 3 alone")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(banjo_deko3d_command_stage_notify_waiters, true, "Banjo",
                    "deko3d command stage (and the record worker): after each chunk it signals the render thread only "
                    "when that thread waits for it (a drain): a signal is a kernel call on the Switch even with nobody "
                    "waiting. Off: after every chunk, as before")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(banjo_deko3d_command_stage_any_core, false, "Banjo/Diagnostics",
                    "deko3d command stage without 4-core mode (the emulator's tests): its thread on any core, not pinned")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(banjo_deko3d_command_stage_verify, false, "Banjo/Diagnostics",
                    "deko3d command stage: before every recorded draw a hash of the render thread's shared constants "
                    "copy (what bindTextures reads) goes into the stream, and the stage compares its own copy's (the "
                    "record worker line's 'shared copies checked / differ')")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DECLARE(bool, banjo_cpu_verify);

namespace banjo::renut_gpu::record {
namespace {

// ME2 (2026-10-26): 0x2E, below the game's audio server thread (0x2D, sdk/src/audio/xma_decoder.cpp): on deko3d the
// worker runs on core 0 with the guest threads, and at 0x2D it shared the audio server's priority (audio cut-outs).
// The render thread (0x2C) waits for it at each Drain anyway.
constexpr int kWorkerPriority = 0x2E;          // below the render thread (0x2C) and the audio server (0x2D), above the game's threads (0x3B)
constexpr size_t kChunkBytes = 256u << 10;     // a chunk of the stream (a command never spans two)
constexpr size_t kPublishBytes = 64u << 10;    // handed to the worker once this much is recorded...
constexpr uint32_t kPublishCommands = 384;     // ...or this many commands (so it starts early in each list; the PC
                                               // run at 96 woke the worker about 70 times a frame)

enum Op : uint16_t {
  kBegin, kEnd, kBarriers, kDispatch, kDraw, kDrawIndexed, kSetPipeline, kSetComputeLayout, kSetComputePush,
  kSetComputeSet, kSetGraphicsLayout, kSetGraphicsPush, kSetGraphicsSet, kSetGraphicsSetDynamic, kSetRootDescriptor,
  kSetIndexBuffer, kSetVertexBuffers, kSetViewports, kSetScissors, kSetFramebuffer, kSetDepthBias,
  kSetStencilReference, kClearColor, kClearDepthStencil, kCopyBufferRegion, kCopyTextureRegion, kCopyBuffer,
  kCopyTexture, kResolveTexture, kResolveTextureRegion, kDiscardTexture, kResetQueryPool, kWriteTimestamp,
  kBlendConstants,
  // ME2 (2026-10-26): plume's deko3d extensions (banjo_deko3d_record_worker).
  kDkMemExport, kDkFetchData, kDkBindUniform, kDkPushUniform, kDkSharedWords,
  kBeginOcclusion, kEndOcclusion,  // ME2 (2026-10-27, me2_occlusion_queries)
  kDkInvalidateZcull,  // ME2 (2026-11-07, me2_deko3d_zcull_invalidate)
  // ME3 (2026-12-13, ultimate port 251): a descriptor set's txq table update in stream order (plume's
  // Deko3DSetImageTrackHook), and banjo_deko3d_command_stage_verify's hash of the render thread's shared copy.
  kDkImageTrack, kDkVerifyShared,
  kOpCount
};

struct Header {
  uint16_t op;
  uint16_t pad;
  uint32_t size;  // the whole command, a multiple of 8
};

template <typename T>
constexpr bool kPod = std::is_trivially_copyable_v<T>;
static_assert(kPod<plume::RenderBufferBarrier> && kPod<plume::RenderTextureBarrier> &&
              kPod<plume::RenderTextureCopyLocation> && kPod<plume::RenderVertexBufferView> &&
              kPod<plume::RenderInputSlot> && kPod<plume::RenderIndexBufferView> && kPod<plume::RenderViewport> &&
              kPod<plume::RenderRect> && kPod<plume::RenderBox> && kPod<plume::RenderColor> &&
              kPod<plume::RenderBufferReference>, "the proxy copies these as bytes");

struct Chunk {
  std::unique_ptr<uint8_t[]> bytes{new uint8_t[kChunkBytes]};
  size_t used = 0;
  plume::RenderCommandList *target = nullptr;  // the real list the chunk's commands are for
};

// Render thread -> worker.
std::mutex g_mutex;
std::condition_variable g_work;   // a chunk queued, or stopping
std::condition_variable g_done;   // a chunk played
// ME3 (2026-12-13, ultimate port 251; banjo_deko3d_command_stage_notify_waiters): threads waiting on g_done (under
// g_mutex); the worker signals g_done only when there is one.
int g_done_waiters = 0;
std::deque<Chunk *> g_queue;
std::vector<Chunk *> g_free;
bool g_worker_waiting = false;
bool g_stop = false;
bool g_started = false;
bool g_exited = false;  // the worker returned (after a stop with everything played)
uint64_t g_published = 0;  // chunks handed over (render thread, under g_mutex)
uint64_t g_played = 0;     // chunks played (worker, under g_mutex)

// Statistics.
std::atomic<uint64_t> g_commands{0}, g_chunks{0}, g_drains{0}, g_drain_wait_us{0}, g_worker_busy_us{0}, g_lists{0},
    g_direct_lists{0}, g_wakes{0};

bool On() {
  static const bool on = EnhancementActive(EnhancementGroup::kCpu, REXCVAR_GET(banjo_renut_record_worker));
  return on && RecordWorkerAbOn();
}

bool DekoOn() {
  static const bool on = EnhancementActive(EnhancementGroup::kCpu, REXCVAR_GET(banjo_deko3d_record_worker));
  return on && RecordWorkerAbOn();
}

// ME3 (2026-12-13, ultimate port 251): the deko3d command stage (banjo_deko3d_command_stage). The stage's core: 3 when
// the process has it (4-core mode) and renut_stage_core3_fallback is on, else -1 (not pinned; the stage then runs only
// with banjo_deko3d_command_stage_any_core). ME3 has no base "system core", so this is port 440's fallback form.
int StageCore() {
#if REX_PLATFORM_SWITCH
  static const bool fallback = REXCVAR_GET(renut_stage_core3_fallback);
  return fallback && (RexSwitchProcessCoreMask() & 0x8u) ? 3 : -1;
#else
  return -1;
#endif
}
// The key and a place for the thread, whatever the A/B half: decides, at the worker's start, that it is the stage.
bool StageConfigured() {
#if defined(PLUME_DEKO3D)
  static const bool on = REXCVAR_GET(banjo_deko3d_command_stage) &&
                         (StageCore() >= 0 || REXCVAR_GET(banjo_deko3d_command_stage_any_core));
  return on;
#else
  return false;
#endif
}
// The stage plays the lists now (its key, a core, not A/B 182's off half).
bool StageOn() { return StageConfigured() && g_ab_off.load(std::memory_order_relaxed) != 182; }

// The shared constants' copy's hash (banjo_deko3d_command_stage_verify): FNV-1a over 64-bit words.
uint64_t SharedHash(const uint8_t *p, uint32_t n) {
  uint64_t h = 0xCBF29CE484222325ull;
  uint32_t i = 0;
  for (; i + 8 <= n; i += 8) {
    uint64_t w;
    std::memcpy(&w, p + i, 8);
    h = (h ^ w) * 0x100000001B3ull;
  }
  for (; i < n; ++i)
    h = (h ^ p[i]) * 0x100000001B3ull;
  return h;
}
std::atomic<uint64_t> g_shared_checked{0}, g_shared_differ{0};
// The worker plays deko3d lists as the command stage (core 3, polling): set before it starts, read by it once.
bool g_deko3d_stage = false;
// A deko3d list is open on the proxy (from the Wrap that gave it to the next Wrap): plume's destructors and setTexture
// then go through the stream (BeforeDestroyHook, ImageTrackHook). Written by the render thread, read by any thread.
std::atomic<bool> g_stage_list{false};
// The worker has been stopped (Shutdown): Wrap gives the real list from then on.
std::atomic<bool> g_stopped{false};
thread_local bool t_recording_thread = false;  // a thread that has wrapped a list (the render thread)
uint32_t g_publish_commands = kPublishCommands;  // render thread (banjo_deko3d_command_stage_batch for the stage)

#if defined(PLUME_DEKO3D)
// ME3 (2026-12-13, ultimate port 251; replaces ME2's g_ubo_copies map, which followed every push from zero): the
// worker's own copy of the shared constants that plume's bindTextures reads (the render thread's, g_bound.pushed_shared,
// is the next draws' by the time a draw is played): set whole at each recorded Deko3DSetSharedWords (its bytes travel
// in the stream), then every recorded push to the buffer bound at uniform slot 2 written into it at its offset, as the
// render thread writes its copy after each push (PushSharedConstants). Worker only. As the base.
std::vector<uint8_t> g_stage_shared;
uint64_t g_stage_shared_address = 0;
constexpr uint32_t kSharedUboSlot = 2;  // plume_deko3d_commands.cpp SharedUboSlot
std::atomic<uint64_t> g_shared_words_redirects{0};
#endif

void Play(plume::RenderCommandList *cmd, const uint8_t *p, const uint8_t *end);

void Worker() {
#if REX_PLATFORM_SWITCH
  if (g_deko3d_stage) {
    // ME3 (2026-12-13, ultimate port 251): the stage's thread on core 3 (or cores 1-3, core 3 preferred, with
    // banjo_deko3d_command_stage_float), at its priority; with banjo_deko3d_command_stage_any_core and no core 3: as it
    // was started (not pinned).
    const int priority = REXCVAR_GET(banjo_deko3d_command_stage_priority);
    const int core = StageCore();
    const bool float_cores = REXCVAR_GET(banjo_deko3d_command_stage_float);
    const unsigned long long mask = core < 0 ? 0ull : (float_cores ? 0xEull : (1ull << core));
    const bool core_ok = core < 0 || RexSwitchSetCurrentThreadMask(core, mask);
    const bool priority_ok = RexSwitchSetCurrentThreadPriorityOk(priority);
    ::banjo::renut_gpu::NameHostThread("renut stage");
    REXLOG_INFO("[renut] deko3d command stage (banjo_deko3d_command_stage): thread on {}{} at priority 0x{:X}{}",
                core < 0 ? std::string("any core (banjo_deko3d_command_stage_any_core)")
                         : fmt::format("core {} (mask {:#x})", core, mask),
                core_ok ? "" : " (NOT accepted)", priority, priority_ok ? "" : " (NOT accepted)");
  } else {
    const int core = REXCVAR_GET(banjo_renut_record_worker_core);
    const bool priority_ok = RexSwitchSetCurrentThreadPriorityOk(kWorkerPriority);
    const bool core_ok = core < 0 || RexSwitchPinCurrentThreadToCore(core);
    ::banjo::renut_gpu::NameHostThread("renut record");  // ME3 (2026-12-13, port 431)
    REXLOG_INFO("[renut] record worker at priority 0x{:X}{}, {}", kWorkerPriority, priority_ok ? "" : " (NOT accepted)",
                core < 0 ? std::string("not pinned") : fmt::format("core {}{}", core, core_ok ? "" : " (NOT accepted)"));
  }
#endif
  // ME3 (2026-12-13, ultimate port 251): the stage polls instead of being woken (banjo_deko3d_command_stage_poll_us),
  // and the worker signals the render thread only when it waits (banjo_deko3d_command_stage_notify_waiters).
  static const int poll_us = REXCVAR_GET(banjo_deko3d_command_stage_poll_us);
  static const bool notify_waiters_only = REXCVAR_GET(banjo_deko3d_command_stage_notify_waiters);
  for (;;) {
    Chunk *c = nullptr;
    {
      std::unique_lock lock(g_mutex);
      while (g_queue.empty() && !g_stop) {
        if (g_deko3d_stage && poll_us > 0) {
          lock.unlock();
          std::this_thread::sleep_for(std::chrono::microseconds(poll_us));
          lock.lock();
          continue;
        }
        g_worker_waiting = true;
        g_work.wait(lock);
        g_worker_waiting = false;
      }
      if (g_queue.empty()) {
        g_exited = true;  // stopping, and everything is played
        g_done.notify_all();
        return;
      }
      c = g_queue.front();
      g_queue.pop_front();
    }
    const auto t0 = std::chrono::steady_clock::now();
    Play(c->target, c->bytes.get(), c->bytes.get() + c->used);
    g_worker_busy_us.fetch_add(
        uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count()),
        std::memory_order_relaxed);
    bool wake;
    {
      std::lock_guard lock(g_mutex);
      c->used = 0;
      g_free.push_back(c);
      ++g_played;
      wake = g_done_waiters > 0 || !notify_waiters_only;
    }
    if (wake)
      g_done.notify_all();
  }
}

template <typename T>
const T &At(const uint8_t *&p) {
  const T &v = *reinterpret_cast<const T *>(p);
  p += (sizeof(T) + 7) & ~size_t(7);
  return v;
}

template <typename T>
const T *Array(const uint8_t *&p, uint32_t count) {
  const T *v = count ? reinterpret_cast<const T *>(p) : nullptr;
  p += (sizeof(T) * count + 7) & ~size_t(7);
  return v;
}

struct Barriers { plume::RenderBarrierStages stages; uint32_t buffers, textures; };
struct U32x4 { uint32_t a, b, c, d; };
struct DrawIndexed { uint32_t count, instances, first; int32_t base; uint32_t first_instance; };
struct Ptr { const void *p; };
struct PushHead { uint32_t range, offset, size; };
struct SetHead { void *set; uint32_t index, count; };
struct RootHead { plume::RenderBufferReference ref; uint32_t index; };
struct VbHead { uint32_t start, count, has_slots; };
struct CountHead { uint32_t count; };
struct DepthBias { float bias, clamp, slope; };
struct ClearColorHead { uint32_t attachment; plume::RenderColor color; uint32_t rects; };
struct ClearDepthHead { uint32_t depth, stencil; float value; uint32_t stencil_value, rects; };
struct CopyBufferRegion { plume::RenderBufferReference dst, src; uint64_t size; };
struct CopyTextureRegionHead { plume::RenderTextureCopyLocation dst, src; uint32_t x, y, z, has_box; };
struct TwoPtr { const void *a, *b; };
struct ResolveRegionHead { const plume::RenderTexture *dst; uint32_t x, y; const plume::RenderTexture *src;
                           uint32_t has_rect; plume::RenderResolveMode mode; };
struct QueryHead { const plume::RenderQueryPool *pool; uint32_t first, count; };
struct Floats4 { float v[4]; };
struct DkPtr { const void *p; };
struct DkAddr { uint64_t address; uint32_t size, slot; };
struct DkPushHead { uint64_t address; uint32_t ubo_size, offset, size, pad; };
struct DkSharedHead { uint32_t size, has_cpu; };
struct VerifyHead { uint64_t hash; uint32_t size, pad; };  // ME3 (2026-12-13, ultimate port 251)
#if defined(PLUME_DEKO3D)
static_assert(kPod<plume::Deko3DImageTrack>, "the stream copies an image track as bytes");
#endif

// ME3 (2026-12-13, ultimate port 251; banjo-nx 2026-11-21, batch 2, banjo_deko3d_command_stage_peek): the objects a
// command names, prefetched while the commands before it are played (the stage's setPipeline was 14.5 % of its thread
// in banjo-nx's console run c42, most of it the pipeline object's first lines).
void PeekPrefetch(const uint8_t *q) {
  const Header &h = *reinterpret_cast<const Header *>(q);
  const uint8_t *payload = q + sizeof(Header);
  switch (Op(h.op)) {
  case kSetPipeline: {
    const char *pp = static_cast<const char *>(reinterpret_cast<const Ptr *>(payload)->p);
    if (pp) {
      __builtin_prefetch(pp);
      __builtin_prefetch(pp + 64);
      __builtin_prefetch(pp + 128);
      __builtin_prefetch(pp + 192);
    }
    break;
  }
  case kSetFramebuffer:
  case kDkMemExport: {
    const char *pp = static_cast<const char *>(reinterpret_cast<const Ptr *>(payload)->p);
    if (pp) {
      __builtin_prefetch(pp);
      __builtin_prefetch(pp + 64);
    }
    break;
  }
  case kSetIndexBuffer: {
    plume::RenderIndexBufferView v;
    std::memcpy(static_cast<void *>(&v), payload, sizeof(v));
    if (v.buffer.ref)
      __builtin_prefetch(v.buffer.ref);
    break;
  }
  default:
    break;
  }
}

void Play(plume::RenderCommandList *cmd, const uint8_t *p, const uint8_t *end) {
  // ME3 (2026-12-13, ultimate port 251): the stage's look-ahead (banjo_deko3d_command_stage_peek) and its stream
  // prefetch (banjo_deko3d_command_stage_stream_ahead, off); neither for the record worker.
  static const uint32_t peek = uint32_t(REXCVAR_GET(banjo_deko3d_command_stage_peek));
  static const uint32_t stream_ahead = uint32_t(REXCVAR_GET(banjo_deko3d_command_stage_stream_ahead));
  const uint32_t ahead_max = g_deko3d_stage ? peek : 0u;
  const uint32_t pf = g_deko3d_stage ? stream_ahead : 0u;
  const uint8_t *q = p;  // the peek cursor: the next command not peeked yet
  uint32_t ahead = 0;
  while (p < end) {
    while (ahead < ahead_max && q < end) {
      PeekPrefetch(q);
      q += reinterpret_cast<const Header *>(q)->size;
      ++ahead;
    }
    if (ahead)
      --ahead;
    else
      q = p + reinterpret_cast<const Header *>(p)->size;  // (peek off: the cursor kept past this command)
    if (pf)
      __builtin_prefetch(p + pf);
    const Header &h = *reinterpret_cast<const Header *>(p);
    const uint8_t *next = p + h.size;
    p += sizeof(Header);
    switch (Op(h.op)) {
    case kBegin: cmd->begin(); break;
    case kEnd: cmd->end(); break;
    case kBarriers: {
      const Barriers &b = At<Barriers>(p);
      const auto *bb = Array<plume::RenderBufferBarrier>(p, b.buffers);
      const auto *tb = Array<plume::RenderTextureBarrier>(p, b.textures);
      cmd->barriers(b.stages, bb, b.buffers, tb, b.textures);
      break;
    }
    case kDispatch: { const U32x4 &d = At<U32x4>(p); cmd->dispatch(d.a, d.b, d.c); break; }
    case kDraw: { const U32x4 &d = At<U32x4>(p); cmd->drawInstanced(d.a, d.b, d.c, d.d); break; }
    case kDrawIndexed: {
      const DrawIndexed &d = At<DrawIndexed>(p);
      cmd->drawIndexedInstanced(d.count, d.instances, d.first, d.base, d.first_instance);
      break;
    }
    case kSetPipeline: {
      auto *pipeline = static_cast<const plume::RenderPipeline *>(At<Ptr>(p).p);
      // banjo_renut_tuning's NVK prefetch hint (the Switch), on the core that binds.
      // ME3 (2026-12-13, ultimate port 251, the stage's ARM audit): Vulkan's only (NVK): not on the deko3d stage.
      if (!g_deko3d_stage)
        banjo::renut_gpu::BeforePipelineBind(const_cast<plume::RenderPipeline *>(pipeline));
      cmd->setPipeline(pipeline);
      break;
    }
    case kSetComputeLayout:
      cmd->setComputePipelineLayout(static_cast<const plume::RenderPipelineLayout *>(At<Ptr>(p).p));
      break;
    case kSetGraphicsLayout:
      cmd->setGraphicsPipelineLayout(static_cast<const plume::RenderPipelineLayout *>(At<Ptr>(p).p));
      break;
    case kSetComputePush:
    case kSetGraphicsPush: {
      const PushHead &ph = At<PushHead>(p);
      const uint8_t *data = Array<uint8_t>(p, ph.size);
      if (h.op == kSetComputePush)
        cmd->setComputePushConstants(ph.range, data, ph.offset, ph.size);
      else
        cmd->setGraphicsPushConstants(ph.range, data, ph.offset, ph.size);
      break;
    }
    case kSetComputeSet:
    case kSetGraphicsSet: {
      const SetHead &s = At<SetHead>(p);
      auto *set = static_cast<plume::RenderDescriptorSet *>(s.set);
      if (h.op == kSetComputeSet)
        cmd->setComputeDescriptorSet(set, s.index);
      else
        cmd->setGraphicsDescriptorSet(set, s.index);
      break;
    }
    case kSetGraphicsSetDynamic: {
      const SetHead &s = At<SetHead>(p);
      const uint32_t *offsets = Array<uint32_t>(p, s.count);
      cmd->setGraphicsDescriptorSetDynamic(static_cast<plume::RenderDescriptorSet *>(s.set), s.index, offsets, s.count);
      break;
    }
    case kSetRootDescriptor: { const RootHead &r = At<RootHead>(p); cmd->setGraphicsRootDescriptor(r.ref, r.index); break; }
    case kSetIndexBuffer: {
      const auto &v = At<plume::RenderIndexBufferView>(p);
      cmd->setIndexBuffer(&v);
      break;
    }
    case kSetVertexBuffers: {
      const VbHead &v = At<VbHead>(p);
      const auto *views = Array<plume::RenderVertexBufferView>(p, v.count);
      const auto *slots = v.has_slots ? Array<plume::RenderInputSlot>(p, v.count) : nullptr;
      cmd->setVertexBuffers(v.start, views, v.count, slots);
      break;
    }
    case kSetViewports: {
      const uint32_t n = At<CountHead>(p).count;
      cmd->setViewports(Array<plume::RenderViewport>(p, n), n);
      break;
    }
    case kSetScissors: {
      const uint32_t n = At<CountHead>(p).count;
      cmd->setScissors(Array<plume::RenderRect>(p, n), n);
      break;
    }
    case kSetFramebuffer: cmd->setFramebuffer(static_cast<const plume::RenderFramebuffer *>(At<Ptr>(p).p)); break;
    case kSetDepthBias: { const DepthBias &d = At<DepthBias>(p); cmd->setDepthBias(d.bias, d.clamp, d.slope); break; }
    case kSetStencilReference: cmd->setStencilReference(At<CountHead>(p).count); break;
    case kClearColor: {
      const ClearColorHead &c = At<ClearColorHead>(p);
      cmd->clearColor(c.attachment, c.color, Array<plume::RenderRect>(p, c.rects), c.rects);
      break;
    }
    case kClearDepthStencil: {
      const ClearDepthHead &c = At<ClearDepthHead>(p);
      cmd->clearDepthStencil(c.depth != 0, c.stencil != 0, c.value, c.stencil_value,
                             Array<plume::RenderRect>(p, c.rects), c.rects);
      break;
    }
    case kCopyBufferRegion: {
      const CopyBufferRegion &c = At<CopyBufferRegion>(p);
      cmd->copyBufferRegion(c.dst, c.src, c.size);
      break;
    }
    case kCopyTextureRegion: {
      const CopyTextureRegionHead &c = At<CopyTextureRegionHead>(p);
      const plume::RenderBox *box = c.has_box ? &At<plume::RenderBox>(p) : nullptr;
      cmd->copyTextureRegion(c.dst, c.src, c.x, c.y, c.z, box);
      break;
    }
    case kCopyBuffer: {
      const TwoPtr &t = At<TwoPtr>(p);
      cmd->copyBuffer(static_cast<const plume::RenderBuffer *>(t.a), static_cast<const plume::RenderBuffer *>(t.b));
      break;
    }
    case kCopyTexture:
    case kResolveTexture: {
      const TwoPtr &t = At<TwoPtr>(p);
      const auto *a = static_cast<const plume::RenderTexture *>(t.a);
      const auto *b = static_cast<const plume::RenderTexture *>(t.b);
      if (h.op == kCopyTexture)
        cmd->copyTexture(a, b);
      else
        cmd->resolveTexture(a, b);
      break;
    }
    case kResolveTextureRegion: {
      const ResolveRegionHead &r = At<ResolveRegionHead>(p);
      const plume::RenderRect *rect = r.has_rect ? &At<plume::RenderRect>(p) : nullptr;
      cmd->resolveTextureRegion(r.dst, r.x, r.y, r.src, rect, r.mode);
      break;
    }
    case kDiscardTexture: cmd->discardTexture(static_cast<const plume::RenderTexture *>(At<Ptr>(p).p)); break;
    case kResetQueryPool: { const QueryHead &q = At<QueryHead>(p); cmd->resetQueryPool(q.pool, q.first, q.count); break; }
    case kWriteTimestamp: { const QueryHead &q = At<QueryHead>(p); cmd->writeTimestamp(q.pool, q.first); break; }
    case kBeginOcclusion: { const QueryHead &q = At<QueryHead>(p); cmd->beginOcclusionQuery(q.pool, q.first); break; }
    case kEndOcclusion: { const QueryHead &q = At<QueryHead>(p); cmd->endOcclusionQuery(q.pool, q.first); break; }
    case kBlendConstants: {
      const Floats4 &f = At<Floats4>(p);
#if defined(PLUME_DEKO3D)
      if (::renut::gpu::IsDeko3D()) {
        plume::Deko3DSetBlendConstant(cmd, f.v);
        break;
      }
#endif
      VkCommandBuffer vk = static_cast<plume::VulkanCommandList *>(cmd)->vk;
      if (vk && vkCmdSetBlendConstants)
        vkCmdSetBlendConstants(vk, f.v);
      break;
    }
#if defined(PLUME_DEKO3D)
    case kDkMemExport:
      plume::Deko3DBindMemExport(cmd, static_cast<const plume::RenderBuffer *>(At<DkPtr>(p).p));
      break;
    case kDkInvalidateZcull:
      plume::Deko3DInvalidateZcull(cmd);
      break;
    case kDkFetchData: {
      const DkAddr &a = At<DkAddr>(p);
      plume::Deko3DBindFetchData(cmd, a.address, a.size);
      break;
    }
    case kDkBindUniform: {
      const DkAddr &a = At<DkAddr>(p);
      if (a.slot == kSharedUboSlot)
        g_stage_shared_address = a.address;
      plume::Deko3DBindUniform(cmd, a.slot, a.address, a.size);
      break;
    }
    case kDkPushUniform: {
      const DkPushHead &ph = At<DkPushHead>(p);
      const uint8_t *data = Array<uint8_t>(p, ph.size);
      plume::Deko3DPushUniform(cmd, ph.address, ph.ubo_size, ph.offset, data, ph.size);
      // ME3 (2026-12-13, ultimate port 251): the worker's shared copy follows a push to the shared buffer, as the
      // render thread's does (PushSharedConstants writes its copy after each push).
      if (ph.address == g_stage_shared_address && uint64_t(ph.offset) + ph.size <= g_stage_shared.size())
        std::memcpy(g_stage_shared.data() + ph.offset, data, ph.size);
      break;
    }
    case kDkSharedWords: {
      // ME3 (2026-12-13, ultimate port 251): the render thread's copy at this point travels in the stream; the worker
      // keeps it (and the pushes after it) and plume reads that copy, exact at every played draw.
      const DkSharedHead &sw = At<DkSharedHead>(p);
      if (sw.has_cpu) {
        const uint8_t *bytes = Array<uint8_t>(p, sw.size);
        g_stage_shared.assign(bytes, bytes + sw.size);
        plume::Deko3DSetSharedWords(cmd, g_stage_shared.data(), sw.size);
        g_shared_words_redirects.fetch_add(1, std::memory_order_relaxed);
      } else {
        plume::Deko3DSetSharedWords(cmd, nullptr, 0);
      }
      break;
    }
    case kDkImageTrack: {
      // ME3 (2026-12-13, ultimate port 251): the txq table's update at its place in the stream. setTexture bumped the
      // device's descriptor epoch when the render thread called it, so a draw this thread played before this point may
      // have taken that change already (flushDescriptorInvalidate: its texturesDirty) and the draws after the update
      // would not look at the table again: the epoch goes up once more here, as setTexture did in direct recording
      // (the next draw invalidates the descriptor cache and binds its textures again, reading the new size).
      const plume::Deko3DImageTrack &t = At<plume::Deko3DImageTrack>(p);
      plume::Deko3DApplyImageTrack(t);
      if (t.set && t.set->device)
        t.set->device->descriptorEpoch.fetch_add(1, std::memory_order_release);
      break;
    }
    case kDkVerifyShared: {  // ME3 (2026-12-13, ultimate port 251): banjo_deko3d_command_stage_verify
      const VerifyHead &v = At<VerifyHead>(p);
      g_shared_checked.fetch_add(1, std::memory_order_relaxed);
      if (v.size != g_stage_shared.size() || SharedHash(g_stage_shared.data(), v.size) != v.hash) {
        if (g_shared_differ.fetch_add(1, std::memory_order_relaxed) < 8)
          REXLOG_WARN("[renut] deko3d command stage verify: the stage's shared constants copy differs from the render "
                      "thread's at a draw ({} bytes against {})", g_stage_shared.size(), v.size);
      }
      break;
    }
#endif
    default:
      REXLOG_ERROR("[renut] record worker: unknown command {}", h.op);
      return;
    }
    p = next;
  }
}

// The proxy. Render thread only.
class Recorder final : public plume::RenderCommandList {
public:
  plume::RenderCommandList *real = nullptr;

  // Makes room for a command of 'payload' bytes and returns where its payload goes.
  uint8_t *Emit(Op op, size_t payload) {
    const size_t size = sizeof(Header) + ((payload + 7) & ~size_t(7));
    if (!cur_ || cur_->used + size > kChunkBytes)
      Publish(true);
    uint8_t *p = cur_->bytes.get() + cur_->used;
    Header &h = *reinterpret_cast<Header *>(p);
    h.op = op;
    h.pad = 0;
    h.size = uint32_t(size);
    cur_->used += size;
    ++commands_;
    return p + sizeof(Header);
  }

  template <typename T>
  static uint8_t *Put(uint8_t *p, const T &v) {
    std::memcpy(p, &v, sizeof(T));
    return p + ((sizeof(T) + 7) & ~size_t(7));
  }
  template <typename T>
  static uint8_t *PutArray(uint8_t *p, const T *v, uint32_t n) {
    if (n)
      std::memcpy(p, v, sizeof(T) * n);
    return p + ((sizeof(T) * n + 7) & ~size_t(7));
  }
  template <typename T>
  static constexpr size_t Size(uint32_t n = 1) {
    return (sizeof(T) * n + 7) & ~size_t(7);
  }

  // Hands the recorded chunk to the worker (always when 'full'; else once enough is recorded).
  void Publish(bool full) {
    // ME3 (2026-12-13, ultimate port 251): the stage's hand-over after banjo_deko3d_command_stage_batch commands.
    if (cur_ && cur_->used && (full || cur_->used >= kPublishBytes || commands_ >= g_publish_commands)) {
      Chunk *c = cur_;
      cur_ = nullptr;
      c->target = real;  // every command since the last hand-over is for the list open now (Wrap)
      bool wake;
      {
        std::lock_guard lock(g_mutex);
        g_queue.push_back(c);
        ++g_published;
        wake = g_worker_waiting;
      }
      if (wake) {
        g_work.notify_one();
        g_wakes.fetch_add(1, std::memory_order_relaxed);
      }
      g_chunks.fetch_add(1, std::memory_order_relaxed);
      g_commands.fetch_add(commands_, std::memory_order_relaxed);
      commands_ = 0;
    }
    if (!cur_) {
      std::lock_guard lock(g_mutex);
      if (!g_free.empty()) {
        cur_ = g_free.back();
        g_free.pop_back();
      }
    }
    if (!cur_)
      cur_ = new Chunk();
  }

  void Drain() {
    Publish(true);
    const auto t0 = std::chrono::steady_clock::now();
    {
      std::unique_lock lock(g_mutex);
      if (g_played != g_published) {
        ::renut::gpu::render_thread::WaitScope wait;
        ++g_done_waiters;  // ME3 (2026-12-13, ultimate port 251): banjo_deko3d_command_stage_notify_waiters
        g_done.wait(lock, [] { return g_played == g_published; });
        --g_done_waiters;
      }
    }
    g_drains.fetch_add(1, std::memory_order_relaxed);
    g_drain_wait_us.fetch_add(
        uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count()),
        std::memory_order_relaxed);
  }

  // A command ends; it goes out once the chunk has enough (the worker starts early in a list).
  void Done() { Publish(false); }

  void begin() override {
    // ME3 (2026-12-13, ultimate port 251; banjo-nx 2026-11-21): plume's begin() forgets the list's shared constants copy
    // (Deko3DSetSharedWords): so does the verify form.
    shared_cpu_ = nullptr;
    shared_size_ = 0;
    Emit(kBegin, 0);
    Done();
  }
  void end() override { Emit(kEnd, 0); Done(); }
  void barriers(plume::RenderBarrierStages stages, const plume::RenderBufferBarrier *bb, uint32_t bn,
                const plume::RenderTextureBarrier *tb, uint32_t tn) override {
    uint8_t *p = Emit(kBarriers, Size<Barriers>() + Size<plume::RenderBufferBarrier>(bn) +
                                     Size<plume::RenderTextureBarrier>(tn));
    p = Put(p, Barriers{stages, bn, tn});
    p = PutArray(p, bb, bn);
    PutArray(p, tb, tn);
    Done();
  }
  void dispatch(uint32_t x, uint32_t y, uint32_t z) override {
    Put(Emit(kDispatch, Size<U32x4>()), U32x4{x, y, z, 0});
    Done();
  }
  void traceRays(uint32_t, uint32_t, uint32_t, plume::RenderBufferReference,
                 const plume::RenderShaderBindingGroupsInfo &) override {
    Unsupported("traceRays");
  }
  void drawInstanced(uint32_t a, uint32_t b, uint32_t c, uint32_t d) override {
    VerifyShared();  // ME3 (2026-12-13, ultimate port 251): banjo_deko3d_command_stage_verify
    Put(Emit(kDraw, Size<U32x4>()), U32x4{a, b, c, d});
    Done();
  }
  void drawIndexedInstanced(uint32_t a, uint32_t b, uint32_t c, int32_t d, uint32_t e) override {
    VerifyShared();  // ME3 (2026-12-13, ultimate port 251): banjo_deko3d_command_stage_verify
    Put(Emit(kDrawIndexed, Size<DrawIndexed>()), DrawIndexed{a, b, c, d, e});
    Done();
  }
  void setPipeline(const plume::RenderPipeline *pipeline) override { PutPtr(kSetPipeline, pipeline); }
  void setComputePipelineLayout(const plume::RenderPipelineLayout *l) override { PutPtr(kSetComputeLayout, l); }
  void setComputePushConstants(uint32_t range, const void *data, uint32_t offset, uint32_t size) override {
    Push(kSetComputePush, range, data, offset, size);
  }
  void setComputeDescriptorSet(plume::RenderDescriptorSet *set, uint32_t index) override {
    Put(Emit(kSetComputeSet, Size<SetHead>()), SetHead{set, index, 0});
    Done();
  }
  void setGraphicsPipelineLayout(const plume::RenderPipelineLayout *l) override { PutPtr(kSetGraphicsLayout, l); }
  void setGraphicsPushConstants(uint32_t range, const void *data, uint32_t offset, uint32_t size) override {
    Push(kSetGraphicsPush, range, data, offset, size);
  }
  void setGraphicsDescriptorSet(plume::RenderDescriptorSet *set, uint32_t index) override {
    Put(Emit(kSetGraphicsSet, Size<SetHead>()), SetHead{set, index, 0});
    Done();
  }
  void setGraphicsDescriptorSetDynamic(plume::RenderDescriptorSet *set, uint32_t index, const uint32_t *offsets,
                                       uint32_t count) override {
    uint8_t *p = Emit(kSetGraphicsSetDynamic, Size<SetHead>() + Size<uint32_t>(count));
    p = Put(p, SetHead{set, index, count});
    PutArray(p, offsets, count);
    Done();
  }
  void setGraphicsRootDescriptor(plume::RenderBufferReference ref, uint32_t index) override {
    Put(Emit(kSetRootDescriptor, Size<RootHead>()), RootHead{ref, index});
    Done();
  }
  void setRaytracingPipelineLayout(const plume::RenderPipelineLayout *) override { Unsupported("raytracing"); }
  void setRaytracingPushConstants(uint32_t, const void *, uint32_t, uint32_t) override { Unsupported("raytracing"); }
  void setRaytracingDescriptorSet(plume::RenderDescriptorSet *, uint32_t) override { Unsupported("raytracing"); }
  void setIndexBuffer(const plume::RenderIndexBufferView *view) override {
    Put(Emit(kSetIndexBuffer, Size<plume::RenderIndexBufferView>()), *view);
    Done();
  }
  void setVertexBuffers(uint32_t start, const plume::RenderVertexBufferView *views, uint32_t count,
                        const plume::RenderInputSlot *slots) override {
    uint8_t *p = Emit(kSetVertexBuffers, Size<VbHead>() + Size<plume::RenderVertexBufferView>(count) +
                                             (slots ? Size<plume::RenderInputSlot>(count) : 0));
    p = Put(p, VbHead{start, count, slots ? 1u : 0u});
    p = PutArray(p, views, count);
    if (slots)
      PutArray(p, slots, count);
    Done();
  }
  void setViewports(const plume::RenderViewport *v, uint32_t count) override {
    uint8_t *p = Emit(kSetViewports, Size<CountHead>() + Size<plume::RenderViewport>(count));
    PutArray(Put(p, CountHead{count}), v, count);
    Done();
  }
  void setScissors(const plume::RenderRect *r, uint32_t count) override {
    uint8_t *p = Emit(kSetScissors, Size<CountHead>() + Size<plume::RenderRect>(count));
    PutArray(Put(p, CountHead{count}), r, count);
    Done();
  }
  void setFramebuffer(const plume::RenderFramebuffer *fb) override { PutPtr(kSetFramebuffer, fb); }
  void setDepthBias(float a, float b, float c) override {
    Put(Emit(kSetDepthBias, Size<DepthBias>()), DepthBias{a, b, c});
    Done();
  }
  void setStencilReference(uint32_t reference) override {
    Put(Emit(kSetStencilReference, Size<CountHead>()), CountHead{reference});
    Done();
  }
  void clearColor(uint32_t attachment, plume::RenderColor color, const plume::RenderRect *rects,
                  uint32_t count) override {
    uint8_t *p = Emit(kClearColor, Size<ClearColorHead>() + Size<plume::RenderRect>(count));
    PutArray(Put(p, ClearColorHead{attachment, color, count}), rects, count);
    Done();
  }
  void clearDepthStencil(bool depth, bool stencil, float value, uint32_t stencil_value,
                         const plume::RenderRect *rects, uint32_t count) override {
    uint8_t *p = Emit(kClearDepthStencil, Size<ClearDepthHead>() + Size<plume::RenderRect>(count));
    PutArray(Put(p, ClearDepthHead{depth ? 1u : 0u, stencil ? 1u : 0u, value, stencil_value, count}), rects, count);
    Done();
  }
  void copyBufferRegion(plume::RenderBufferReference dst, plume::RenderBufferReference src, uint64_t size) override {
    Put(Emit(kCopyBufferRegion, Size<CopyBufferRegion>()), CopyBufferRegion{dst, src, size});
    Done();
  }
  void copyTextureRegion(const plume::RenderTextureCopyLocation &dst, const plume::RenderTextureCopyLocation &src,
                         uint32_t x, uint32_t y, uint32_t z, const plume::RenderBox *box) override {
    uint8_t *p = Emit(kCopyTextureRegion, Size<CopyTextureRegionHead>() + (box ? Size<plume::RenderBox>() : 0));
    p = Put(p, CopyTextureRegionHead{dst, src, x, y, z, box ? 1u : 0u});
    if (box)
      Put(p, *box);
    Done();
  }
  void copyBuffer(const plume::RenderBuffer *dst, const plume::RenderBuffer *src) override {
    Put(Emit(kCopyBuffer, Size<TwoPtr>()), TwoPtr{dst, src});
    Done();
  }
  void copyTexture(const plume::RenderTexture *dst, const plume::RenderTexture *src) override {
    Put(Emit(kCopyTexture, Size<TwoPtr>()), TwoPtr{dst, src});
    Done();
  }
  void resolveTexture(const plume::RenderTexture *dst, const plume::RenderTexture *src) override {
    Put(Emit(kResolveTexture, Size<TwoPtr>()), TwoPtr{dst, src});
    Done();
  }
  void resolveTextureRegion(const plume::RenderTexture *dst, uint32_t x, uint32_t y, const plume::RenderTexture *src,
                            const plume::RenderRect *rect, plume::RenderResolveMode mode) override {
    uint8_t *p = Emit(kResolveTextureRegion, Size<ResolveRegionHead>() + (rect ? Size<plume::RenderRect>() : 0));
    p = Put(p, ResolveRegionHead{dst, x, y, src, rect ? 1u : 0u, mode});
    if (rect)
      Put(p, *rect);
    Done();
  }
  void buildBottomLevelAS(const plume::RenderAccelerationStructure *, plume::RenderBufferReference,
                          const plume::RenderBottomLevelASBuildInfo &) override {
    Unsupported("acceleration structures");
  }
  void buildTopLevelAS(const plume::RenderAccelerationStructure *, plume::RenderBufferReference,
                       plume::RenderBufferReference, const plume::RenderTopLevelASBuildInfo &) override {
    Unsupported("acceleration structures");
  }
  void discardTexture(const plume::RenderTexture *texture) override { PutPtr(kDiscardTexture, texture); }
  void resetQueryPool(const plume::RenderQueryPool *pool, uint32_t first, uint32_t count) override {
    Put(Emit(kResetQueryPool, Size<QueryHead>()), QueryHead{pool, first, count});
    Done();
  }
  void writeTimestamp(const plume::RenderQueryPool *pool, uint32_t index) override {
    Put(Emit(kWriteTimestamp, Size<QueryHead>()), QueryHead{pool, index, 0});
    Done();
  }
  void beginOcclusionQuery(const plume::RenderQueryPool *pool, uint32_t index) override {
    Put(Emit(kBeginOcclusion, Size<QueryHead>()), QueryHead{pool, index, 0});
    Done();
  }
  void endOcclusionQuery(const plume::RenderQueryPool *pool, uint32_t index) override {
    Put(Emit(kEndOcclusion, Size<QueryHead>()), QueryHead{pool, index, 0});
    Done();
  }
  void BlendConstants(const float rgba[4]) {
    Floats4 f;
    std::memcpy(f.v, rgba, sizeof(f.v));
    Put(Emit(kBlendConstants, Size<Floats4>()), f);
    Done();
  }
#if defined(PLUME_DEKO3D)
  void DkInvalidateZcull() {
    Emit(kDkInvalidateZcull, 0);
    Done();
  }
  void DkMemExport(const plume::RenderBuffer *buffer) {
    Put(Emit(kDkMemExport, Size<DkPtr>()), DkPtr{buffer});
    Done();
  }
  void DkFetchData(uint64_t address, uint32_t size) {
    Put(Emit(kDkFetchData, Size<DkAddr>()), DkAddr{address, size, 0});
    Done();
  }
  void DkBindUniform(uint32_t slot, uint64_t address, uint32_t size) {
    Put(Emit(kDkBindUniform, Size<DkAddr>()), DkAddr{address, size, slot});
    Done();
  }
  void DkPushUniform(uint64_t address, uint32_t ubo_size, uint32_t offset, const void *data, uint32_t size) {
    uint8_t *p = Emit(kDkPushUniform, Size<DkPushHead>() + Size<uint8_t>(size));
    PutArray(Put(p, DkPushHead{address, ubo_size, offset, size, 0}), static_cast<const uint8_t *>(data), size);
    Done();
  }
  // ME3 (2026-12-13, ultimate port 251): the render thread's copy's bytes go into the stream (the worker keeps its own
  // copy from them, Play's kDkSharedWords), as the base's stage.
  void DkSharedWords(const void *cpu, uint32_t size) {
    shared_cpu_ = static_cast<const uint8_t *>(cpu);
    shared_size_ = cpu ? size : 0u;
    const uint32_t n = cpu ? size : 0u;
    uint8_t *p = Emit(kDkSharedWords, Size<DkSharedHead>() + Size<uint8_t>(n));
    PutArray(Put(p, DkSharedHead{n, cpu ? 1u : 0u}), static_cast<const uint8_t *>(cpu), n);
    Done();
  }
  // ME3 (2026-12-13, ultimate port 251): plume's setTexture, through ImageTrackHook.
  void DkImageTrack(const plume::Deko3DImageTrack &track) {
    Put(Emit(kDkImageTrack, Size<plume::Deko3DImageTrack>()), track);
    Done();
  }
#endif
  // ME3 (2026-12-13, ultimate port 251, banjo_deko3d_command_stage_verify): the render thread's shared copy (the
  // pointer given to Deko3DSetSharedWords) hashed before each draw, for the stage to compare its own copy with.
  const uint8_t *shared_cpu_ = nullptr;
  uint32_t shared_size_ = 0;
  bool verify_ = false;
  void VerifyShared() {
    if (verify_ && shared_cpu_) {
      Put(Emit(kDkVerifyShared, Size<VerifyHead>()), VerifyHead{SharedHash(shared_cpu_, shared_size_), shared_size_, 0});
      Done();
    }
  }
  // Something recorded and not handed to the worker yet.
  bool Pending() const { return cur_ && cur_->used != 0; }

private:
  Chunk *cur_ = nullptr;
  uint32_t commands_ = 0;

  void PutPtr(Op op, const void *ptr) {
    Put(Emit(op, Size<Ptr>()), Ptr{ptr});
    Done();
  }
  void Push(Op op, uint32_t range, const void *data, uint32_t offset, uint32_t size) {
    if (size == 0) {
      // plume reads the whole range then, whose size the proxy does not know: every caller gives it (package 28b).
      static bool logged = false;
      if (!logged) {
        logged = true;
        REXLOG_ERROR("[renut] record worker: push constants without a size (range {}); not recorded", range);
      }
      return;
    }
    uint8_t *p = Emit(op, Size<PushHead>() + Size<uint8_t>(size));
    PutArray(Put(p, PushHead{range, offset, size}), static_cast<const uint8_t *>(data), size);
    Done();
  }
  static void Unsupported(const char *what) {
    static bool logged = false;
    if (!logged) {
      logged = true;
      REXLOG_ERROR("[renut] record worker: {} is not recorded (Renut's renderer does not use it)", what);
    }
  }
};

Recorder g_recorder;

#if defined(PLUME_DEKO3D)
// ME3 (2026-12-13, ultimate port 251; banjo-nx 2026-11-21, the core-3 command stage): the two plume hooks, set when the
// worker starts on deko3d (the stage, or ME2's banjo_deko3d_record_worker, which had the same two races).
std::atomic<uint64_t> g_image_tracks{0}, g_image_tracks_direct{0}, g_image_tracks_other_thread{0};
std::atomic<uint64_t> g_destroy_drains{0};
std::atomic<uint64_t> g_destroy_drain_kinds[9]{};  // by plume_deko3d.h's kind (1-8; 0: other)
// plume's object destructors (g_deko3dBeforeDestroyHook): on the recording thread with a proxy list open and anything
// recorded not played yet, the worker plays it all first (a command naming the object may be among it). Usually
// nothing is pending (objects retired with a frame slot go at DrainSlot, after that slot's lists were drained at their
// submit): a test, no wait. Objects destroyed on another thread are not covered (the renderer's are destroyed under
// State().mutex by the render thread's work: see work/port251_notes.md).
void BeforeDestroyHook(int kind) {
  if (!g_stage_list.load(std::memory_order_relaxed) || !t_recording_thread)
    return;
  bool busy = g_recorder.Pending();
  if (!busy) {
    std::lock_guard lock(g_mutex);
    busy = g_played != g_published;
  }
  if (busy) {
    g_recorder.Drain();
    g_destroy_drains.fetch_add(1, std::memory_order_relaxed);
    g_destroy_drain_kinds[kind >= 1 && kind <= 8 ? kind : 0].fetch_add(1, std::memory_order_relaxed);
  }
}
// plume's setTexture: on the recording thread with a proxy list open, the txq table's update goes into the stream,
// after the draws recorded so far (the worker reads the table in bindTextures); else plume writes it now.
bool ImageTrackHook(const plume::Deko3DImageTrack &track) {
  if (!g_stage_list.load(std::memory_order_relaxed) || !t_recording_thread) {
    if (g_stage_list.load(std::memory_order_relaxed))
      g_image_tracks_other_thread.fetch_add(1, std::memory_order_relaxed);
    else
      g_image_tracks_direct.fetch_add(1, std::memory_order_relaxed);
    return false;
  }
  g_recorder.DkImageTrack(track);
  g_image_tracks.fetch_add(1, std::memory_order_relaxed);
  return true;
}
#endif

}  // namespace

plume::RenderCommandList *Wrap(plume::RenderCommandList *real) {
  t_recording_thread = true;  // ME3 (2026-12-13, ultimate port 251): the plume hooks' thread test
  // Vulkan (banjo_renut_record_worker) and, ME2 2026-10-26, deko3d (banjo_deko3d_record_worker: plume's deko3d
  // extensions go through the wrappers below, never with the proxy).
  // ME3 (2026-12-13, ultimate port 251): deko3d also with the command stage (banjo_deko3d_command_stage, A/B 182).
  const bool deko3d = ::renut::gpu::IsDeko3D();
  const bool backend_ok = ::renut::gpu::IsVulkan() ? On() : (deko3d && (StageOn() || DekoOn()));
  if (!real || !backend_ok || g_stopped.load(std::memory_order_relaxed)) {
    // ME3 (2026-12-13, ultimate port 251): from the proxy to direct recording (an A/B half): what the stream still
    // holds (txq table updates made since the last drain) is played first, in order with what the render thread does
    // now.
    if (g_stage_list.load(std::memory_order_relaxed)) {
      g_stage_list.store(false, std::memory_order_relaxed);
      if (g_started && !g_stopped.load(std::memory_order_relaxed))
        g_recorder.Drain();
    }
    g_direct_lists.fetch_add(1, std::memory_order_relaxed);
    return real;
  }
  {
    std::lock_guard lock(g_mutex);
    if (!g_started) {
      g_started = true;
#if defined(PLUME_DEKO3D)
      if (deko3d) {
        // ME3 (2026-12-13, ultimate port 251): the worker is the command stage when its key is on and it has a core
        // (whatever the A/B half now); set before the worker starts (it reads them once).
        g_deko3d_stage = StageConfigured();
        if (g_deko3d_stage) {
          g_publish_commands = uint32_t(REXCVAR_GET(banjo_deko3d_command_stage_batch));
          g_recorder.verify_ = REXCVAR_GET(banjo_deko3d_command_stage_verify);
        }
        plume::Deko3DSetImageTrackHook(&ImageTrackHook);
        plume::g_deko3dBeforeDestroyHook = &BeforeDestroyHook;
      }
#endif
      StartLongLivedThread(&Worker, 256u << 10);
    }
  }
  // Every earlier list was drained before its submit: the stream holds no command for an earlier list here (at most
  // txq table updates, which name no list), so the target switches cleanly.
  g_recorder.real = real;
  g_stage_list.store(deko3d, std::memory_order_relaxed);
  g_lists.fetch_add(1, std::memory_order_relaxed);
  return &g_recorder;
}

bool StageActive() { return StageOn(); }  // ME3 (2026-12-13, ultimate port 251)

void Drain() {
  // ME3 (2026-12-13, ultimate port 251): never into a stopped worker (a list still open at the device's teardown).
  if (g_started && !g_stopped.load(std::memory_order_relaxed))
    g_recorder.Drain();
}

bool SetBlendConstants(plume::RenderCommandList *cmd, const float rgba[4]) {
  if (cmd != &g_recorder)
    return false;
  g_recorder.BlendConstants(rgba);
  return true;
}

bool IsProxy(const plume::RenderCommandList *cmd) {
  return cmd == &g_recorder;
}

#if defined(PLUME_DEKO3D)
bool Deko3DInvalidateZcull(plume::RenderCommandList *cmd) {
  if (cmd != &g_recorder)
    return plume::Deko3DInvalidateZcull(cmd);
  g_recorder.DkInvalidateZcull();
  return true;
}
bool Deko3DBindMemExport(plume::RenderCommandList *cmd, const plume::RenderBuffer *buffer) {
  if (cmd != &g_recorder)
    return plume::Deko3DBindMemExport(cmd, buffer);
  if (!buffer)
    return false;
  g_recorder.DkMemExport(buffer);
  return true;
}
bool Deko3DBindFetchData(plume::RenderCommandList *cmd, uint64_t address, uint32_t size) {
  if (cmd != &g_recorder)
    return plume::Deko3DBindFetchData(cmd, address, size);
  if (!address)
    return false;
  g_recorder.DkFetchData(address, size);
  return true;
}
bool Deko3DBindUniform(plume::RenderCommandList *cmd, uint32_t slot, uint64_t address, uint32_t size) {
  if (cmd != &g_recorder)
    return plume::Deko3DBindUniform(cmd, slot, address, size);
  if (!address || slot >= 16)
    return false;
  g_recorder.DkBindUniform(slot, address, size);
  return true;
}
bool Deko3DPushUniform(plume::RenderCommandList *cmd, uint64_t address, uint32_t ubo_size, uint32_t offset,
                       const void *data, uint32_t size) {
  if (cmd != &g_recorder)
    return plume::Deko3DPushUniform(cmd, address, ubo_size, offset, data, size);
  if (!address || !size || offset + size > ubo_size)
    return false;
  g_recorder.DkPushUniform(address, ubo_size, offset, data, size);
  return true;
}
bool Deko3DSetSharedWords(plume::RenderCommandList *cmd, const void *cpu, uint32_t size) {
  if (cmd != &g_recorder)
    return plume::Deko3DSetSharedWords(cmd, cpu, size);
  g_recorder.DkSharedWords(cpu, size);
  return true;
}
#endif

void Shutdown() {
  if (!g_started || g_stopped.load(std::memory_order_relaxed))
    return;
#if defined(PLUME_DEKO3D)
  // ME3 (2026-12-13, ultimate port 251): no plume hook may drain into a stopped worker: they go first (what the stream
  // holds is still played below), and Wrap gives the real list from now on.
  plume::g_deko3dBeforeDestroyHook = nullptr;
  plume::Deko3DSetImageTrackHook(nullptr);
#endif
  g_recorder.Drain();
  g_stage_list.store(false, std::memory_order_relaxed);
  g_stopped.store(true, std::memory_order_relaxed);
  std::unique_lock lock(g_mutex);
  g_stop = true;
  g_work.notify_all();
  ++g_done_waiters;
  g_done.wait(lock, [] { return g_exited; });
  --g_done_waiters;
}

void Report(int seconds) {
  (void)seconds;
  const uint64_t lists = g_lists.exchange(0, std::memory_order_relaxed);
  const uint64_t direct = g_direct_lists.exchange(0, std::memory_order_relaxed);
  if (!lists && !g_started)
    return;
  const uint64_t commands = g_commands.exchange(0, std::memory_order_relaxed);
  const uint64_t chunks = g_chunks.exchange(0, std::memory_order_relaxed);
  const uint64_t drains = g_drains.exchange(0, std::memory_order_relaxed);
  const uint64_t wait_us = g_drain_wait_us.exchange(0, std::memory_order_relaxed);
  const uint64_t busy_us = g_worker_busy_us.exchange(0, std::memory_order_relaxed);
  const uint64_t wakes = g_wakes.exchange(0, std::memory_order_relaxed);
  uint64_t redirects = 0;
  // ME3 (2026-12-13, ultimate port 251): the stage's counts (the base's line).
  uint64_t tracks = 0, tracks_direct = 0, tracks_other = 0, destroy_drains = 0;
  uint64_t kinds[9] = {};
#if defined(PLUME_DEKO3D)
  redirects = g_shared_words_redirects.exchange(0, std::memory_order_relaxed);
  tracks = g_image_tracks.exchange(0, std::memory_order_relaxed);
  tracks_direct = g_image_tracks_direct.exchange(0, std::memory_order_relaxed);
  tracks_other = g_image_tracks_other_thread.exchange(0, std::memory_order_relaxed);
  destroy_drains = g_destroy_drains.exchange(0, std::memory_order_relaxed);
  for (int i = 0; i < 9; ++i)
    kinds[i] = g_destroy_drain_kinds[i].exchange(0, std::memory_order_relaxed);
#endif
  REXLOG_INFO("[renut] record worker (banjo_renut_record_worker / banjo_deko3d_record_worker{}): {} lists through it, "
              "{} direct; {} commands in {} chunks ({} wakes); worker playing {:.1f} ms; the render thread waited "
              "{:.1f} ms in {} drains; {} shared-words binds from the worker's copy; txq table updates {} in the stream, "
              "{} direct, {} off the render thread with a proxy list open; drains before an object went {} (buffers "
              "{}, textures {}, descriptor sets {}, query pools {}, pipelines {}, views {}, compute {}, framebuffers "
              "{}); shared copies checked {}, differ {}",
              g_deko3d_stage ? ", banjo_deko3d_command_stage" : "", lists, direct, commands, chunks, wakes,
              double(busy_us) / 1000.0, double(wait_us) / 1000.0, drains, redirects, tracks, tracks_direct,
              tracks_other, destroy_drains, kinds[1], kinds[2], kinds[3], kinds[4], kinds[5], kinds[6], kinds[7],
              kinds[8], g_shared_checked.exchange(0, std::memory_order_relaxed),
              g_shared_differ.load(std::memory_order_relaxed));
}

}  // namespace banjo::renut_gpu::record
