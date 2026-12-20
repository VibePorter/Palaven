/**
 * @file    gpu/d3d/hooks/device.cpp
 * @brief   Device lifecycle hooks: creation and release, the command ring,
 *          fences, command buffer recording and Swap.
 *
 * The command ring is a stub, as in reblue: m_pRing points at a scratch block
 * that KickOff simply rewinds, and none of the hooked D3D calls writes packets
 * (d3d_native.h). The renderer consumes D3D's API-level state instead (the
 * device's constant/packet shadows and the hooked state-setting and draw calls).
 *
 * The renderer runs on its own thread (render_thread.h). KickOff and Swap
 * queue the end of a batch of work and its fence, which completes once the
 * render thread has read the batch's data; D3D's fence waits wait for that
 * (BlockOnFence_hook), and Swap waits when the game gets a frame too far ahead.
 */
#include <rex/frame_latency.h>  // banjo-nx (2026-10-19)
#include "renut_engine/display_sync.h"
#include "renut_engine/gpu/render/pipeline.h"  // banjo-nx (2026-10-20): SyncPipelineListLocked
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <rex/hook.h>

#include "renut_engine/gpu/banjo_renut_tuning.h"  // banjo-nx: CountFenceQuery
#include "renut_engine/gpu/banjo_renut_checks.h"  // banjo-nx (package 27c): QueueKickFlush
#include "renut_engine/gpu/banjo_renut_select.h"
#include "renut_engine/gpu/sa2_renut_pacing.h"  // sa2-nx
#include "sa2_capture.h"
#include "renut_engine/gpu/banjo_renut_capture.h"  // sa2-nx: lockstep captures
#include "me/sa2_render_mode.h"                     // sa2-nx (1.0.3.1): the PC's docked test toggles

#include <rex/cvar.h>
#include <rex/kernel/xboxkrnl/video.h>
#include <rex/ppc.h>
#include <rex/system/xvideo.h>
#include <rex/types.h>

#include "renut_engine/perf/frame_stats.h"
#include "renut_engine/gpu/guest/callbacks.h"
#include "renut_engine/gpu/guest/command_buffers.h"
#include "renut_engine/gpu/d3d/d3d.h"
#include "renut_engine/gpu/d3d/d3d_native.h"
#include "renut_engine/gpu/d3d/me2_hook_map.h"
#include "renut_engine/gpu/render/draw.h"
#include "renut_engine/gpu/guest/guest_memory.h"
#include "renut_engine/gpu/guest/guest_records.h"
#include "renut_engine/gpu/log.h"
#include "renut_engine/gpu/backend/memory_report.h"
#include "renut_engine/gpu/backend/queued.h"
#include "renut_engine/gpu/backend/render_thread.h"
#include "renut_engine/gpu/render/surfaces.h"
#include "renut_engine/gpu/render/textures.h"
#include "renut_engine/gpu/backend/video.h"

using namespace renut::gpu;

// sa2-nx: frames the game has presented (src/sa2_d3d_trace.cpp; the test recorder waits on it).
extern std::atomic<uint64_t> g_sa2_game_frames;
REXCVAR_DECLARE(bool, sa2_renut_gamma_ramp);  // sa2-nx (2026-10-20): backend/present.cpp
// sa2-nx (2026-10-20, sa2_renut_core_layout): the SDK's core layout (system/xthread.cpp).
extern "C" uint32_t RexSetGuestThreadCoreLayout(int main_core, uint32_t others_mask, int others_preferred);

// Kernel exports the device code uses.
REX_IMPORT(__imp__rex_GetCurrentThreadId, GuestGetCurrentThreadId, u32());
REX_IMPORT(__imp__RtlInitializeCriticalSection, RtlInitializeCriticalSection, void(u32));
REX_IMPORT(__imp__KeQueryPerformanceFrequency, KeQueryPerformanceFrequency, u32());
REX_IMPORT(__imp__KeGetCurrentProcessType, KeGetCurrentProcessType, u32());
REX_IMPORT(__imp__VdGetCurrentDisplayGamma, VdGetCurrentDisplayGamma, void(u32, u32));

// me2-nx-deko (2026-11-01, user: while traversing Omega / the Normandy the loading disc shows, then the screen goes
// black for about a second and comes back). That is UE3 blocking on level streaming: it suspends rendering for the
// load (SuspendRenderingDuringLoad -> sub_827DDB58, me2_frame_diag.cpp), and the frames it presents meanwhile are
// empty; the 360 kept the last picture on screen through such a suspend. me2_hold_image: a frame presented while
// rendering is suspended, or one with at most me2_hold_frame_draws draws, and no movie, is not presented: the display
// keeps showing the last real picture (while suspended for up to me2_hold_suspended_max_ms, else me2_hold_max_ms).
// Movie frames (loading screens, cutscene movies: the Bink pixel shader, render/surfaces.cpp) are always shown.
// "[hold]" logs each hold. 2026-11-01 (run 18): the threshold was 4 draws, and the pause menu, the wheels and the other
// interactive menus draw 3 a frame: they were held for 0.5-0.7 s at a time (user: "updated once per few seconds"). The
// streaming waits are frames while suspended with 0 draws (one of 4.8 s, past the 3 s cap then): now 0 draws, and the
// suspended ones held as long as the suspend lasts.
// Port 563 (fnv-nx, CypherNoodle/FNV-NX at e9e53ce): BlockOnFence_hook's wait counts progress from before its check.
REXCVAR_DEFINE_BOOL(renut_fence_wait_snapshot, true, "Renut",
                    "Port 563 (fnv-nx): a fence wait (BlockOnFence) counts the render thread's progress from before it "
                    "checks the fence, so a fence completed between the check and the wait ends the wait at once "
                    "instead of after its 2 ms. false: counted as the wait starts (as before)");
REXCVAR_DEFINE_BOOL(me2_hold_image, true, "ME2/Renderer",
                    "Keep the last picture on screen instead of the empty (black) frames UE3 presents while it waits "
                    "for level streaming")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(me2_hold_frame_draws, 0, "ME2/Renderer",
                     "me2_hold_image: a frame with at most this many draws (and no movie) is an empty one (menus draw "
                     "3 a frame: keep this below that)")
    .range(0, 1000)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(me3_hold_nongame_draws, 0, "ME3/Renderer",
                     "me2_hold_image: a frame in which the renderer replays at least this many draws the game's own draw "
                     "hooks did not count (Bink draws its movie frames outside them, and ME3's movie shader is not the "
                     "one me2_renut_ui_native_starters names) is a movie frame, not an empty one: never held. 0 = off "
                     "(ME2). ME3 sets 1")
    .range(0, 1000)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(me2_hold_max_ms, 3000, "ME2/Renderer",
                     "me2_hold_image: the longest a picture is held for empty frames; past it the game's frames are "
                     "shown again")
    .range(0, 600000)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(me2_hold_suspended_max_ms, 30000, "ME2/Renderer",
                     "me2_hold_image: the longest a picture is held while UE3 has rendering suspended for a load")
    .range(0, 600000)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
extern std::atomic<uint64_t> g_me2_draws_total;  // hooks/draw.cpp: every draw (game side)
extern std::atomic<bool> g_me2_d3d_suspended;    // me2_frame_diag.cpp: UE3 has rendering suspended
namespace renut::gpu {
extern std::atomic<uint64_t> g_me2_movie_draws;  // render/surfaces.cpp: movie draws (render thread)
extern std::atomic<uint64_t> g_me2_renderer_draws;  // render/surfaces.cpp: every replayed draw (render thread)
}
// Read by backend/present.cpp: while a hold lasts, the UI pump's stall present does not present either.
std::atomic<bool> g_me2_hold_active{false};

namespace {

// Render thread, per presented frame: true = do not present this one (the last picture stays on screen).
bool Me2HoldFrame(uint64_t draws, bool suspended, bool has_image) {
  struct Hold {
    bool good = false, active = false;
    std::chrono::steady_clock::time_point start{};
    uint32_t frames = 0, held = 0, suspended_frames = 0, logged = 0;
    uint64_t draws = 0, movie_before = 0, renderer_before = 0, nongame = 0;
  };
  static Hold h;
  static const bool on = REXCVAR_GET(me2_hold_image);
  static const uint64_t few = uint64_t(REXCVAR_GET(me2_hold_frame_draws));
  static const int32_t max_ms = REXCVAR_GET(me2_hold_max_ms);
  static const int32_t suspended_max_ms = REXCVAR_GET(me2_hold_suspended_max_ms);
  const uint64_t movie_now = renut::gpu::g_me2_movie_draws.load(std::memory_order_relaxed);
  const uint64_t movie = movie_now - h.movie_before;
  h.movie_before = movie_now;
  static const uint64_t nongame_min = uint64_t(REXCVAR_GET(me3_hold_nongame_draws));
  const uint64_t renderer_now = renut::gpu::g_me2_renderer_draws.load(std::memory_order_relaxed);
  const uint64_t renderer = renderer_now - h.renderer_before;
  h.renderer_before = renderer_now;
  const uint64_t nongame = renderer > draws ? renderer - draws : 0;  // replayed draws the game's hooks did not count
  if (!on)
    return false;
  const bool movie_frame = movie != 0 || (nongame_min && nongame >= nongame_min);
  const bool empty = (suspended || draws <= few) && !movie_frame;
  const auto now = std::chrono::steady_clock::now();
  if (empty && h.good) {
    if (!h.active) {
      h.active = true;
      h.start = now;
      h.frames = h.held = h.suspended_frames = 0;
      h.draws = 0;
      h.nongame = 0;
      g_me2_hold_active.store(true, std::memory_order_relaxed);
    }
    ++h.frames;
    h.draws += draws;
    h.nongame += nongame;
    h.suspended_frames += suspended;
    if (now - h.start <= std::chrono::milliseconds(suspended ? std::max(max_ms, suspended_max_ms) : max_ms)) {
      ++h.held;
      return true;
    }
    g_me2_hold_active.store(false, std::memory_order_relaxed);  // past the cap: the game's frames again
    return false;
  }
  if (h.active) {
    h.active = false;
    g_me2_hold_active.store(false, std::memory_order_relaxed);
    if (h.logged++ < 200)
      RGPU_INFO("[hold] the last picture kept on screen for {:.0f} ms: {} of {} empty frames not presented ({} while "
                "UE3 had rendering suspended, {:.1f} draws a frame, {:.1f} renderer draws the game did not count){}",
                std::chrono::duration<double, std::milli>(now - h.start).count(), h.held, h.frames, h.suspended_frames,
                h.frames ? double(h.draws) / double(h.frames) : 0.0,
                h.frames ? double(h.nongame) / double(h.frames) : 0.0,
                h.held < h.frames ? "; then shown (me2_hold_max_ms)" : "");
  }
  if (!empty && has_image)
    h.good = true;  // a real picture is on screen: the one a hold keeps
  return false;
}


// Scratch space packets go to: the inline writers in N&B's own code (D3D's
// header helpers), which reserve against m_pRingGuarantee. Large enough for
// the biggest single reservation; the guarantee margin is what inline writers
// assume is free without calling KickOff.
constexpr u32 kRingSinkSize = 4u << 20;
constexpr u32 kRingSinkGuaranteeMargin = 256u << 10;
// Scratch handed out for inline data (RingBufferDeviceAllocate), reused in a
// circle: nothing reads it either.
constexpr u32 kRingDataSize = 1u << 20;

// CDevice-private state Direct3D_CreateDevice (0x8264DAC0) sets up, as byte
// offsets into the device allocation. sa2-nx (2026-10-20): SA2's (d3d.h),
// read from its Direct3D_CreateDevice sub_826B1CA0, sub_8255BE40, sub_8255BEB0
// and the hardware path sub_8255C3D8; N&B's in brackets.
// Byte whose 0x80 bit marks a device without GPU hardware (its device-type-2
// path sets it); D3D's code skips hardware work for it.
constexpr u32 kDeviceOffsetFlags = 11068;  /* ME3 (Lazarus/ME2: 10940) */ // [10940] me2: same as N&B
constexpr u8 kDeviceFlagNoHardware = 0x80;
// Byte whose 0x2 bit makes CDevice::SetFence (0x82278528) write each fence's
// completion value itself instead of waiting for the GPU to. The title device
// runs without it once created: its fences complete on the render thread.
constexpr u32 kDeviceOffsetFlags2 = 11069;  /* ME3 (Lazarus/ME2: 10941) */ // [10941]
constexpr u8 kDeviceFlagImmediateFences = 0x02;
// Pointer to the completed-fence word IsFencePending / BlockOnFence read.
constexpr u32 kDeviceOffsetFenceCompletion = 11024;  /* ME3 (Lazarus/ME2: 10896) */ // [10896]
// Nonzero while a KickOff is in progress (BlockOnFence does not kick then).
// sa2-nx: the word SA2's CDevice::BlockOnFence (sub_826B3B30) tests [13232].
constexpr u32 kDeviceOffsetInKickOff = 13584;  /* ME3 (Lazarus/ME2: 13232) */ // me2: KickOff sub_82AA0BA8, BlockOnFence sub_82AA0CA8
// Side buffer (0x12C0 bytes) every device gets.
constexpr u32 kDeviceOffsetSideBuffer = 17120;  /* ME3 (Lazarus/ME2: 16728) */ // [16728]
constexpr u32 kSideBufferSize = 0x12C0;
// Set to -1 by the device-type-2 path.
constexpr u32 kDeviceOffsetsMinusOne[] = {21952, 21956, 15324};  /* ME3 (Lazarus/ME2: 21560 21564 14936) */ // [21560, 21564, 14936] me2: hardware init sub_82AA8A20
constexpr u32 kDeviceTypeNoHardware = 2;
// Copied from the global qword at 0x82F49738 into every device.
constexpr u32 kDeviceOffsetGlobalQword = 11008;  /* ME3 (Lazarus/ME2: 10880) */ // [10880]
constexpr u32 kGlobalQwordVa = 0x839C4670;  /* ME3 (Lazarus/ME2: 0x83387E90) */ // [0x82F49738] me2: CreateDevice `lis r11,-31945; ld r11,32368(r11)`
// Hardware-path fields: two critical sections, QueryPerformanceFrequency and
// its reciprocal as floats, and 41 words set to -1.
constexpr u32 kDeviceOffsetCriticalSection0 = 15332;  /* ME3 (Lazarus/ME2: 14944; Dunwall 15348) */  // [14944]
constexpr u32 kDeviceOffsetCriticalSection1 = 15360;  /* ME3 (Lazarus/ME2: 14972; Dunwall 15376) */  // [14972]
constexpr u32 kDeviceOffsetPerfFrequency = 21980;  /* ME3 (Lazarus/ME2: 21588; Dunwall 21996) */  // [21588]
constexpr u32 kDeviceOffsetTitleMinusOne = 23776;  /* ME3 (Lazarus/ME2: 23380; Dunwall 23792) */
// Import slot holding the address of the kernel's VdGlobalDevice variable.
// sa2-nx: SA2's (sub_8255C3D8 stores the title device there) [0x820007FC].
constexpr u32 kVdGlobalDeviceImportSlot = 0x82000854;  /* ME3 (Lazarus/ME2: 0x82000800) */ // me2: IsFencePending sub_82AA10D8 (title process)

constexpr u32 kE_OUTOFMEMORY = 0x8007000Eu;

u32 g_ring_sink = 0;
u32 g_ring_data = 0;
std::atomic<u32> g_ring_data_offset{0};

// Device blocks of released devices, for the next Direct3D_CreateDevice (the
// records heap never frees physical blocks). N&B creates and releases a pair
// of no-hardware devices around every section it loads.
std::mutex g_free_devices_mutex;
std::vector<u32> g_free_devices;

void WriteU32(u8 *device_bytes, u32 offset, u32 value) {
  *reinterpret_cast<be_u32 *>(device_bytes + offset) = value;
}

u32 LoadGuestU32(u32 va) {
  const auto *p = GuestPtr<const be_u32>(va);
  return p ? u32(*p) : 0;
}

// The newest fence queued for completion (the title device's).
std::atomic<u32> g_queued_fence{0};

// What CDevice::SetFence (0x82278528) does at a KickOff: the current fence
// covers the work issued so far, and the device moves on to the next. The
// fence completes when the render thread has read that work's data (and
// written its memexport results): until then the game must not reuse it.
// Without completing no resource tagged with a fence would stop being busy.
void KickFence(u8 *bytes) {
  const u32 fence = *reinterpret_cast<const be_u32 *>(bytes + d3d::kDeviceOffsetFenceTag);
  const u32 completion = *reinterpret_cast<const be_u32 *>(bytes + kDeviceOffsetFenceCompletion);
  WriteU32(bytes, d3d::kDeviceOffsetFenceTag, fence + 2);
  g_queued_fence.store(fence, std::memory_order_release);
  render_thread::QueueFenceCompletion(completion, fence, LastCallback());
}

// IsFencePending's test.
bool FencePending(const u8 *bytes, u32 fence) {
  const u32 tag = *reinterpret_cast<const be_u32 *>(bytes + d3d::kDeviceOffsetFenceTag);
  const u32 completion = *reinterpret_cast<const be_u32 *>(bytes + kDeviceOffsetFenceCompletion);
  const auto *word = GuestPtr<const be_u32>(completion);
  return word && tag - fence < tag - u32(*word);
}

// ---------------------------------------------------------------------------
// Device initialisation (N&B's D3D, natively)
// ---------------------------------------------------------------------------

// D3D::XenonGpu_Initialize (0x8280EDF8): the register image's power-on
// values, everything dirty. (Its register writes go into the ring.)
void XenonGpuInitialize(native::Device d) {
  d.SetQ(0x2E38/*NB:0x2E30*/, 0x00000000FFFFFFFFull);
  for (u32 i = 0; i < 26; ++i)  // texture fetch constants: type 0
    d.SetW(native::off::TextureFetch + i * 24, d.W(native::off::TextureFetch + i * 24) & ~3u);
  for (u32 i = 0; i < 18; ++i) {  // vertex fetch constants: type 1
    const u32 offset = native::off::VertexFetch + i * 8;
    d.SetW(offset, (d.W(offset) & ~3u) | 1);
  }
  d.SetW(0x28BC, 0x20002000);
  d.SetW(0x29D4, 0xFF000);
  d.SetW(0x2A14, 0x10);
  d.SetW(native::off::ClipControl, d.W(native::off::ClipControl) | 0x80000);
  d.SetW(0x2984, 0xE);
  d.SetW(0x2A10, 0xE);
  d.SetW(0x296C, 8);
  d.SetW(0x29D8, 0xFF100);
  d.SetW(0x2954, 4);
  // PA_SU_SC_MODE_CNTL vtx_window_offset_enable: one-tile draws are in screen
  // space (see draw.cpp, ComputeViewport).
  d.SetW(native::off::ModeControl, d.W(native::off::ModeControl) | 0x10000);
  d.SetW(0x28CC, 0xFFFFFF);
  d.SetW(0x29C0, 4);
  d.SetW(0x2A48, 2);
  for (u32 word = 0; word < 5; ++word)
    d.SetPending(word, ~u64(0));
  d.SetW(0x2AA4, 0xE);
}

// D3D::InitializeApiState (0x826591E8).
void InitializeApiState(native::Device d) {
  const u32 present_interval = d.W(0x351C);
  const u32 behavior_flags2 = d.W(0x5DAC);
  native::InitializeStateTables(d);
  d.SetW(0x2FA8/*NB:0x2FA0*/, 5);
  d.SetW(0x2FAC/*NB:0x2FA4*/, 1);
  native::SetScreenExtentQueryMode(d, 2);  // D3DSEQM_PRECLIP
  d.SetW(0x3098/*NB:0x3090*/, 2);
  d.SetW(0x2FE0/*NB:0x2FD8*/, 0x2A23B9);
  d.SetH(0x2FDC/*NB:0x2FD4*/, 0);
  d.SetH(0x2FDE/*NB:0x2FD6*/, 0);
  d.SetB(0x2FE4/*NB:0x2FDC*/, 0);
  d.SetB(0x2FE5/*NB:0x2FDD*/, 0);
  d.SetB(0x2FE6/*NB:0x2FDE*/, 0);
  d.SetW(0x2FEC/*NB:0x2FE4*/, ~0u);
  // Three zero bytes; N&B leaves the fourth from its stack.
  d.SetW(0x2FF0/*NB:0x2FE8*/, 0);
  d.SetW(0x2FE8/*NB:0x2FE0*/, 0x00FF0000);
  d.SetW(0x2FC0/*NB:0x2FB8*/, 1);
  d.SetW(0x2FC4/*NB:0x2FBC*/, 0);
  d.SetW(0x2FD8/*NB:0x2FD0*/, 0);
  // The default vertex declaration is the device's own, at +0x2FA0.
  d.SetW(0x2E30/*NB:0x2E2C*/, d.va + 0x2FA0);
  d.Dirty(2, 0x80000);
  d.SetW(0x351C, present_interval);
  const u32 flags2 = d.W(0x5DAC);
  d.SetW(0x5DAC, (behavior_flags2 & 1) ? (flags2 | 1) : (flags2 & ~1u));
  d.SetW(native::off::PredicationSet, 0);
  native::UpdateTilePredicated(d);
  d.SetW(native::off::Predication, ~0u);
  d.SetW(native::off::RunPredicationState, 0);
  d.SetW(native::off::TilePredication, 0);
  d.SetW(native::off::RunPredication, 0);
  if (!(d.B(native::off::Flags) & native::kFlagsNoHardware))
    native::SetShaderGPRAllocation(d, 0, 0, 0);
}

// sub_8265F060: the scaler parameters (D3DPRESENT_PARAMETERS +0x60) the
// device keeps. N&B's code then derives the default scaling for the video
// mode and passes it to VdCallGraphicsNotificationRoutines: the display's.
void SetScalerParameters(native::Device d, const be_u32 *scaler) {
  u32 copy[14] = {};
  for (u32 i = 0; i < 6; ++i)
    copy[i] = scaler[i];
  copy[6] = copy[10] = scaler[6] ? 3 : 0;
  for (u32 i = 0; i < 14; ++i)
    d.SetW(0x359C + i * 4, copy[i]);
  d.SetB(native::off::Flags2, d.B(native::off::Flags2) | 0x10);
}

void SetGammaRamp(native::Device d, const u16 *ramp);
void SetPWLGamma(native::Device d, const u16 *pwl);

// BOOL D3D::InitializePresentationParameters(CDevice*, D3DPRESENT_PARAMETERS*)
// [0x82659AA8]: the video mode, the automatic back/depth buffers and the
// presentation state. N&B's parameters (sub_823ED7D0) disable the automatic
// front buffer and depth buffer and ask for the back buffer.
bool InitializePresentationParameters(native::Device d, u32 parameters_va) {
  const auto *p = GuestPtr<const be_u32>(parameters_va);
  if (!p)
    return false;
  const u32 width = p[0];
  const u32 height = p[1];
  const u32 back_format = p[2];
  const u32 multisample = p[4];
  const u32 depth_format = p[10];
  u32 front_format = p[16];
  // The front buffer format, as the scanout reads it.
  if (front_format == 0 || front_format == 0x28280186u)
    front_format = 0x28280106u;
  else if (front_format == 0x18280186u)
    front_format = 0x18280106u;
  else if (front_format == 0x282801B6u)
    front_format = 0x28280136u;
  else if (front_format == 0x182801B6u)
    front_format = 0x18280136u;

  rex::system::X_VIDEO_MODE mode{};
  rex::kernel::xboxkrnl::VdQueryVideoMode(&mode);
  d.SetW(0x5428, u32(mode.display_width));
  d.SetW(0x5430, u32(mode.display_width));
  d.SetW(0x5434, u32(i64(float(mode.refresh_rate) + 0.5f)));
  d.SetW(0x542C, u32(mode.display_height));

  if (!p[15])  // DisableAutoFrontBuffer
    RGPU_ERROR("InitializePresentationParameters: an automatic front buffer is not supported");
  if (!p[14]) {  // DisableAutoBackBuffer
    const u32 surface = native::CreateSurface(width, height, back_format, multisample, 0);
    if (!surface)
      return false;
    d.SetW(native::off::AutoBackBuffer, surface);
    native::SetRenderTarget(d, 0, surface);
  }
  if (p[9]) {  // EnableAutoDepthStencil
    const u32 surface = native::CreateSurface(width, height, depth_format, multisample, 0);
    if (!surface)
      return false;
    d.SetW(native::off::AutoDepthStencil, surface);
    native::SetDepthStencilSurface(d, surface);
  }
  for (u32 i = 0; i < 0x7C / 4; ++i)
    d.SetW(0x34E8 + i * 4, p[i]);
  if ((front_format & 0x3FFC0000u) != 0x24900000u)
    d.SetW(0x3528, (front_format & 0x3F) | 0x28280100u);
  SetScalerParameters(d, p + 0x60 / 4);
  // The default gamma: linear, as a piecewise-linear ramp for the front
  // buffer formats 7 and 0x36 (0x32 counts as 6).
  u32 gamma_format = front_format & 0x3F;
  if (gamma_format == 0x32)
    gamma_format = 6;
  else if (gamma_format == 7)
    gamma_format = 0x36;
  u16 ramp[768];
  if (gamma_format == 7 || gamma_format == 0x36) {
    for (u32 k = 0; k < 128; ++k) {
      const u16 base = u16((0xFFFFu * k) / 0x7F);
      const u16 delta = u16((0xFFFFu * (k + 1)) / 0x7F - base);
      for (u32 c = 0; c < 3; ++c) {
        ramp[c * 256 + k * 2] = base;
        ramp[c * 256 + k * 2 + 1] = delta;
      }
    }
    SetPWLGamma(d, ramp);
  } else {
    for (u32 i = 0; i < 256; ++i) {
      const u16 value = u16((((0x3FFu * i) / 0xFF) & 0x3FF) << 6);
      ramp[i] = ramp[256 + i] = ramp[512 + i] = value;
    }
    SetGammaRamp(d, ramp);
  }
  d.SetW(0x4144, ~0u);
  return true;
}

// The hardware path (D3D__InitializeHardwareDevice 0x826598B8) minus the GPU:
// the device becomes the one D3D internals find through VdGlobalDevice, and
// gets the presentation state and per-device fields they read.
bool InitializeTitleDevice(native::Device d, u32 present_parameters) {
  RtlInitializeCriticalSection(d.va + kDeviceOffsetCriticalSection0);
  RtlInitializeCriticalSection(d.va + kDeviceOffsetCriticalSection1);
  d.SetW(17104, 0);  /* ME3 DisplayLock (Lazarus/ME2: 16712; the Dunwall tree kept ME2's) */

  // D3D reads the device through the kernel's VdGlobalDevice from any thread
  // (resource locks, blockers).
  if (const u32 global = LoadGuestU32(kVdGlobalDeviceImportSlot))
    *GuestPtr<be_u32>(global) = d.va;

  const float frequency = float(KeQueryPerformanceFrequency());
  const float period = frequency > 0.0f ? 1.0f / frequency : 0.0f;
  d.SetF(kDeviceOffsetPerfFrequency, frequency);
  d.SetF(kDeviceOffsetPerfFrequency + 4, period);
  for (u32 i = 0; i < 41; ++i)
    d.SetW(kDeviceOffsetTitleMinusOne + i * 4, 0xFFFFFFFFu);

  return !present_parameters || InitializePresentationParameters(d, present_parameters);
}

// D3D's CDevice teardown (0x82659B20) for our devices: they carry the
// no-hardware flag, which skips everything but unbinding. The side buffer is
// part of our device block, and N&B never gives a device a query block.
void UninitializeDevice(native::Device d) {
  if (d.W(native::off::Ring))
    native::UnsetAll(d);
}

// HRESULT Direct3D_CreateDevice(UINT Adapter, D3DDEVTYPE DeviceType, void *pUnused,
//     DWORD BehaviorFlags, D3DPRESENT_PARAMETERS *pPresentParameters,
//     IDirect3DDevice9 **ppReturnedDeviceInterface)   [0x8264DAC0]
// N&B creates two: type 1 (the title's rendering device) and type 2 (D3D's
// own no-hardware device, which N&B keeps alongside).
u32 Direct3D_CreateDevice_hook(u32 /*adapter*/, u32 device_type, u32 /*unused*/,
                               u32 behavior_flags, u32 present_parameters,
                               mapped_u32 out_device) {
  if (out_device)
    *out_device = 0u;

  // Every D3D object the renderer creates from here on lives in this heap.
  if (!records::Init())
    return kE_OUTOFMEMORY;

  // The device, its side buffer and fence word share one block of our own
  // guest memory (64 KiB aligned, so each part keeps its 0x80 alignment).
  static_assert(d3d::kDeviceAllocSize % d3d::kDeviceAlignment == 0);
  constexpr u32 kFenceOffset = d3d::kDeviceAllocSize + ((kSideBufferSize + 0x7F) & ~0x7Fu);
  constexpr u32 kBlockSize = kFenceOffset + 0x80;
  u32 block_va = 0;
  {
    std::lock_guard lock(g_free_devices_mutex);
    if (!g_free_devices.empty()) {
      block_va = g_free_devices.back();
      g_free_devices.pop_back();
    }
  }
  if (!block_va)
    block_va = records::AllocPhysicalBlock(kBlockSize);
  const u32 device_va = block_va;
  const u32 side_buffer_va = block_va ? device_va + d3d::kDeviceAllocSize : 0;
  const u32 fence_va = block_va ? device_va + kFenceOffset : 0;
  if (!g_ring_sink)
    g_ring_sink = records::AllocPhysicalBlock(kRingSinkSize);
  if (!g_ring_data)
    g_ring_data = records::AllocPhysicalBlock(kRingDataSize);
  if (!device_va || !g_ring_sink || !g_ring_data) {
    RGPU_ERROR("Direct3D_CreateDevice: guest allocation failed");
    return kE_OUTOFMEMORY;
  }
  std::memset(GuestPtr<u8>(device_va), 0, kBlockSize);
  std::memset(GuestPtr<u8>(g_ring_sink), 0, kRingSinkSize);

  const native::Device d = native::DeviceAt(device_va);
  auto *device = GuestPtr<d3d::Device>(device_va);
  auto *bytes = d.bytes;
  const bool title_device = device_type != kDeviceTypeNoHardware;
  device->m_ReferenceCount = 1u;
  // Fields every device gets.
  WriteU32(bytes, kDeviceOffsetGlobalQword, LoadGuestU32(kGlobalQwordVa));
  WriteU32(bytes, kDeviceOffsetGlobalQword + 4, LoadGuestU32(kGlobalQwordVa + 4));
  WriteU32(bytes, d3d::kDeviceOffsetCreationThreadId, GuestGetCurrentThreadId());
  WriteU32(bytes, d3d::kDeviceOffsetIsTitleProcess, 0);  // KeGetCurrentProcessType() != 2
  WriteU32(bytes, kDeviceOffsetSideBuffer, side_buffer_va);
  WriteU32(bytes, kDeviceOffsetFenceCompletion, fence_va);
  if (title_device) {
    // The original's default when no ring configuration is requested.
    if (!(behavior_flags & 0x100) && !(behavior_flags & 0x3F000000))
      behavior_flags |= 0xC000000;
    WriteU32(bytes, d3d::kDeviceOffsetBehaviorFlags, behavior_flags);
    WriteU32(bytes, 21952, 0xFFFFFFFFu);  /* ME3 (Lazarus/ME2: 21560; the Dunwall tree kept ME2's) */
    WriteU32(bytes, 21956, 0xFFFFFFFFu);  /* ME3 (Lazarus/ME2: 21564) */
  } else {
    for (u32 offset : kDeviceOffsetsMinusOne)
      WriteU32(bytes, offset, 0xFFFFFFFFu);
  }
  // Both run without GPU hardware: no hardware setup in the API state, and
  // fences complete as they are written.
  bytes[kDeviceOffsetFlags] |= kDeviceFlagNoHardware;
  bytes[kDeviceOffsetFlags2] |= kDeviceFlagImmediateFences;
  native::RewindRing(d);

  XenonGpuInitialize(d);
  if (title_device && !InitializeTitleDevice(d, present_parameters)) {
    RGPU_ERROR("Direct3D_CreateDevice: InitializePresentationParameters failed");
    return kE_OUTOFMEMORY;
  }
  InitializeApiState(d);
  if (title_device)
    native::ResetAllState(d);
  native::RewindRing(d);
  // From here the title device's fences complete on the render thread
  // (KickFence). The no-hardware device only records command buffers.
  if (title_device)
    bytes[kDeviceOffsetFlags2] &= u8(~kDeviceFlagImmediateFences);

  if (out_device)
    *out_device = device_va;
  if (title_device)
    Video::SetGuestDevice(device_va);
  RGPU_INFO("Guest D3D device (type {}) created at {:#010x}", device_type, device_va);
  return 0;  // S_OK
}

// ULONG D3DDevice_Release(D3DDevice*) [0x8264DC18]
// As the original, but on the last release the device block goes back to our
// free list instead of N&B's heap (the original frees the side buffer and the
// raw allocation Direct3D_CreateDevice kept at device - 4).
u32 D3DDevice_Release_hook(u32 device_va) {
  auto *device = GuestPtr<d3d::Device>(device_va);
  if (!device)
    return 0;
  const u32 count = device->m_ReferenceCount;
  if (count != 1) {
    device->m_ReferenceCount = count - 1;
    return count - 1;
  }
  FlushDeferredVertices(device_va);
  UninitializeDevice(native::DeviceAt(device_va));
  device->m_ReferenceCount = 0u;
  RGPU_INFO("Guest D3D device at {:#010x} released", device_va);
  // The title device stays the renderer's until another replaces it.
  if (device_va != Video::GuestDevice()) {
    std::lock_guard lock(g_free_devices_mutex);
    g_free_devices.push_back(device_va);
  }
  return 0;
}

// The GPU starts on the kicked draws: the guest buffers they read are read
// then (FlushVertexFillsLocked), before the fence tells the game it may reuse
// them. Memexport results reach guest memory later, once the GPU has finished
// the frame (detail::CompleteMemExportsLocked); draws that read them sooner
// wait for them (DrawStateLocked).
void KickDevice(d3d::Device *device, u32 device_va) {
  FlushDeferredVertices(device_va);
  // banjo-nx (package 27c): the texture fills too (they were read at the submit, after this fence had let the game
  // rewrite them).
  banjo::renut_gpu::checks::QueueKickFlush();
  KickFence(reinterpret_cast<u8 *>(device));
}

// PRING CDevice::KickOff() [0x82210AB0]: hand the ring to the GPU. Nothing
// consumes it here, so rewind it and return the new write pointer. A device
// recording a command buffer (N&B records on worker threads with no-hardware
// devices) would chain its segment into the buffer; its draws are recorded on
// the host (command_buffers.h), so it only rewinds.
u32 KickOff_hook(u32 device_va) {
  auto *device = GuestPtr<d3d::Device>(device_va);
  if (!device)
    return 0;
  if (!IsRecordingCommandBuffer(device_va)) {
    RunReadyCallbacks();
    KickDevice(device, device_va);
  }
  native::RewindRing(native::DeviceAt(device_va));
  return device->m_pRing;
}

// void CDevice::KickOffSegment() [0x822106C8]
void KickOffSegment_hook(u32 device_va) {
  auto *device = GuestPtr<d3d::Device>(device_va);
  if (!device)
    return;
  if (!IsRecordingCommandBuffer(device_va))
    KickDevice(device, device_va);
  native::RewindRing(native::DeviceAt(device_va));
}

// PRING CDevice::BeginRingBig(DWORD Count) [0x821F8E10]: room for Count
// dwords, kicking when the segment is full.
u32 BeginRingBig_hook(u32 device_va, u32 count) {
  const native::Device d = native::DeviceAt(device_va);
  if (!d)
    return 0;
  if (d.W(native::off::Ring) + count * 4 > d.W(native::off::RingLimit))
    native::RewindRing(d);
  return d.W(native::off::Ring);
}

// PRING CDevice::BeginRingManual() [0x82A1C088]
u32 BeginRingManual_hook(u32 device_va) {
  const native::Device d = native::DeviceAt(device_va);
  return d ? d.W(native::off::Ring) : 0;
}

// Inline data space (vertex data of inline draws, clear rects): scratch that
// nothing reads, handed out in a circle.
u32 RingData(u32 bytes, u32 alignment) {
  if (!g_ring_data || bytes > kRingDataSize / 2)
    return 0;
  if (alignment < 4 || (alignment & (alignment - 1)))
    alignment = 4;
  u32 offset = g_ring_data_offset.fetch_add(bytes + alignment, std::memory_order_relaxed);
  offset %= kRingDataSize / 2;
  offset = (offset + alignment - 1) & ~(alignment - 1);
  return g_ring_data + offset;
}

// void *D3D::RingBufferDeviceAllocate(CDevice*, DWORD Flags, DWORD *pSize,
//     DWORD Alignment) [0x8222D3E0]
u32 RingBufferDeviceAllocate_hook(u32 /*device*/, u32 /*flags*/, mapped_u32 size, u32 alignment) {
  return size ? RingData(u32(*size), alignment) : 0;
}

// void *CDevice inline data allocation (sub_8222D8A0): from the ring, or from
// the allocator of the command buffer being recorded.
u32 AllocateInlineData_hook(u32 /*device*/, u32 dwords, u32 alignment) {
  return RingData(dwords * 4, alignment);
}

// HRESULT D3DDevice_SetRingBufferParameters(D3DDevice*,
//     const D3DRING_BUFFER_PARAMETERS*) [0x82656F28]: would replace the ring
// (and our sink) with a freshly allocated one.
u32 D3DDevice_SetRingBufferParameters_hook(u32 /*device*/, u32 /*parameters*/) {
  return 0;  // S_OK
}

// void CDevice::BlockOnFence(DWORD Fence, CBlocker::Type, BOOL NoKick)
// [0x8228F558]: every fence wait (D3DDevice_BlockOnFence, resource locks and
// destruction, InvalidateConstants). As the original: kick the fence if no
// KickOff has covered it yet, then wait for it, here for the render thread to
// complete it (KickFence).
// The original polls through CBlocker::Check, which after 5 s without
// progress dumps the GPU's registers and traps.
u32 BlockOnFence_hook(u32 device_va, u32 fence, u32 /*type*/, u32 /*no_kick*/) {
  banjo::renut_gpu::CountFenceQuery();  // banjo-nx (package 27c): the stream checks' design
  auto *bytes = GuestPtr<u8>(device_va);
  if (!bytes || !FencePending(bytes, fence))
    return 0;
  // Devices with immediate fences (the command buffer recorders) complete
  // theirs as they write them; the original returns at once for them too.
  if (bytes[kDeviceOffsetFlags2] & kDeviceFlagImmediateFences)
    return 0;
  const bool covered =
      int32_t(fence - g_queued_fence.load(std::memory_order_acquire)) <= 0;
  if (!covered) {
    if (*reinterpret_cast<const be_u32 *>(bytes + kDeviceOffsetInKickOff))
      return 0;
    KickOff_hook(device_va);
  }
  // The fence may wait for callbacks, which this thread runs as the render
  // thread reaches them.
  const auto waiting = std::chrono::steady_clock::now();
  static const bool snapshot = REXCVAR_GET(renut_fence_wait_snapshot);  // port 563 (fnv-nx)
  for (;;) {
    // Port 563: the count before the check, so a completion between the check and the wait is seen.
    const uint64_t progress = snapshot ? render_thread::FenceProgress() : 0;
    RunReadyCallbacks();
    if (!FencePending(bytes, fence))
      break;
    const bool running = snapshot ? render_thread::WaitForFenceProgress(progress, std::chrono::milliseconds(2))
                                  : render_thread::WaitForFenceProgress(std::chrono::milliseconds(2));
    if (!running)
      break;  // no render thread: nothing would complete it
  }
  renut::frame_stats::OnGameThreadWait(
      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - waiting).count());
  return 0;
}

// BOOL D3DDevice_IsFencePending(DWORD Fence) [0x8228F650]: on the device D3D
// finds through VdGlobalDevice; the current fence is kicked first. Games
// poll it, and the fence may be waiting for callbacks only a guest thread can
// run.
u32 IsFencePending_hook(u32 fence) {
  banjo::renut_gpu::CountFenceQuery();  // banjo-nx (package 27c): the stream checks' design
  RunReadyCallbacks();
  if (!fence)
    return 0;
  const u32 device_va = native::GlobalDevice();
  auto *bytes = GuestPtr<u8>(device_va);
  if (!bytes)
    return 0;
  if (fence == *reinterpret_cast<const be_u32 *>(bytes + d3d::kDeviceOffsetFenceTag))
    KickOff_hook(device_va);
  return FencePending(bytes, fence) ? 1 : 0;
}

// BOOL CBlocker::Check() [0x8264D868]: one poll of a D3D wait for the GPU
// (ring space, fence markers, streaming). Fence waits no longer come here
// (BlockOnFence_hook); nothing on the host advances the others.
u32 CBlocker_Check_hook(u32 /*blocker*/) {
  return 0;
}

// ---------------------------------------------------------------------------
// Command buffers
// ---------------------------------------------------------------------------

// D3DCommandBuffer fields.
constexpr u32 kBufferFence = 0x08;
constexpr u32 kBufferInheritTags = 0x18;  // D3DTAGCOLLECTION
constexpr u32 kBufferSetTags = 0x40;      // its copy
constexpr u32 kBufferFlags = 0x6C;        // low nibble: state (2 recording, 1 done, 7 out of memory)
constexpr u32 kBufferFixedMemory = 0x98;  // memory the caller gave it, or 0 for its allocator
constexpr u32 kBufferAllocatorSize = 0xA8;

// D3D::ConfigureForOnePassZPass(CDevice*, BOOL, DWORD TileCount, DWORD Width)
// [0x82658238]: the EDRAM layout of a buffer recorded for a one-pass Z pass.
void ConfigureForOnePassZPass(native::Device d, bool flag, u32 tile_count, u32 width) {
  u8 flags3 = d.B(native::off::Flags3) | 0x20;
  if (flag)
    flags3 |= 0x10;
  d.SetB(native::off::Flags3, flags3);
  const u32 msaa = d.H(native::off::SurfaceInfo) & 3;
  u32 tile_height = 8, tile_width = 32, unit = 80;
  if (msaa == 0) {
    tile_height = 16;
  } else if (msaa != 1) {
    tile_width = 16;
    unit = 40;
  }
  const u32 pitch = (tile_width + width - 1) & ~(tile_width - 1);
  const u32 tiles_per_row = pitch / tile_width;
  for (u32 i = 0; i < tile_count; ++i) {
    const u32 x = d.W(native::off::TileOrigins + i * 8);
    const u32 y = d.W(native::off::TileOrigins + i * 8 + 4);
    d.SetW(0x3340/*NB:0x3338*/ + i * 4, (y / tile_height) * tiles_per_row + x / tile_width);
  }
  d.SetW(0x337C/*NB:0x3374*/, pitch);
  d.SetW(native::off::SurfaceInfo, native::Insert(d.W(native::off::SurfaceInfo), pitch, 18, 14));
  d.Dirty(2, 0x100);
  d.SetW(0x3380/*NB:0x3378*/, ((unit + width - 1) / unit) * unit);
  u64 predicated = d.Q(native::off::PredicatedPending2);
  if ((d.B(native::off::Flags3) & 0x20) || (d.W(0x2E54/*NB:0x2E4C*/) & 0xE0000) != 0x40000)
    predicated |= 0x100;
  else
    predicated &= ~u64(0x100);
  d.SetQ(native::off::PredicatedPending2, predicated);
}

// HRESULT D3DDevice_BeginCommandBuffer(D3DDevice*, D3DCommandBuffer*, DWORD Flags,
//     const D3DTAGCOLLECTION *pInheritTags, ..., const D3DRECT *pTilingRects,
//     DWORD TileCount) [0x826576D0]
// The device records into the buffer: the draws on the host (command_buffers.h),
// so the buffer's segments and the reset of their allocator are left out.
u32 D3DDevice_BeginCommandBuffer_hook(u32 device_va, u32 command_buffer, u32 flags,
                                      u32 inherit_tags, u32 /*unused*/, u32 tiling_rects,
                                      u32 tile_count) {
  // A Begin*Vertices draw recorded into the previous buffer.
  FlushDeferredVertices(device_va);
  native::Device d = native::DeviceAt(device_va);
  auto *buffer = GuestPtr<be_u32>(command_buffer);
  if (!d || !buffer)
    return 0;
  auto bw = [buffer](u32 offset) -> be_u32 & { return buffer[offset / 4]; };
  bw(kBufferFlags) = native::Insert(bw(kBufferFlags), 2, 0, 4);
  if (const u32 fence = bw(kBufferFence)) {
    native::BlockOnFence(native::GlobalDevice(), fence);
    bw(kBufferFence) = 0u;
  }
  d.SetW(native::off::CommandBuffer, command_buffer);
  bw(kBufferFlags) = u32(bw(kBufferFlags)) & ~0x70u;
  for (u32 offset : {0x7Cu, 0x80u, 0x84u, 0x70u, 0x90u, 0x74u, 0x78u})
    bw(offset) = 0u;
  d.SetW(0x3A50, 8);
  d.SetB(native::off::Flags1, d.B(native::off::Flags1) & 0xDF);
  d.SetW(0x3A44, 0);
  d.SetW(0x3A40, bw(kBufferAllocatorSize));
  for (u32 offset = 0x34D0; offset <= 0x34E4; offset += 4)
    d.SetW(offset, 0);
  native::RewindRing(d);

  // The tags the buffer inherits (none set unless given) and its copy.
  auto *tags = GuestPtr<const be_u64>(inherit_tags);
  auto *own = reinterpret_cast<be_u64 *>(reinterpret_cast<u8 *>(buffer) + kBufferInheritTags);
  auto *own_copy = reinterpret_cast<be_u64 *>(reinterpret_cast<u8 *>(buffer) + kBufferSetTags);
  for (u32 i = 0; i < 5; ++i) {
    own[i] = tags ? u64(tags[i]) : 0;
    own_copy[i] = u64(own[i]);
  }
  u32 buffer_flags = bw(kBufferFlags);
  buffer_flags &= ~0x80u;
  buffer_flags &= ~0x8000u;
  buffer_flags |= (((flags << 3) & 0x100) | ((flags >> 4) & 1)) << 7;
  if (flags & 8) {
    d.SetW(native::off::CommandBufferTagMask, ~0u);
    buffer_flags |= 0x400;
  } else {
    d.SetW(native::off::CommandBufferTagMask, 0x400000);
    buffer_flags &= ~0x400u;
  }
  bw(0x78) = 0u;
  buffer_flags &= ~0x21800u;
  bw(kBufferFlags) = buffer_flags;
  d.SetQ(native::off::PredicatedPending2, 0);
  d.SetB(native::off::Flags3, d.B(native::off::Flags3) & 0xCF);
  d.SetB(native::off::Flags, d.B(native::off::Flags) & 0x87);

  if (flags & 3) {
    if (flags & 2) {
      bw(kBufferFlags) = u32(bw(kBufferFlags)) | 0x800;
      d.SetB(native::off::Flags, d.B(native::off::Flags) | 8);
    } else {
      // Its ring allocation list (0x33C0) is the GPU's.
      bw(kBufferFlags) = u32(bw(kBufferFlags)) | 0x1000;
    }
    d.SetW(native::off::TileCount, tile_count);
    d.SetB(native::off::Flags, d.B(native::off::Flags) | 0x30);
    u32 extent_x = 0, extent_y = 0;
    const auto *rects = GuestPtr<const be_u32>(tiling_rects);
    for (u32 i = 0; rects && i < tile_count; ++i) {
      const u32 x1 = rects[i * 4], y1 = rects[i * 4 + 1];
      const u32 x2 = rects[i * 4 + 2], y2 = rects[i * 4 + 3];
      if (extent_x <= x2)
        extent_x = x2;
      if (extent_y <= y2)
        extent_y = y2;
      d.SetW(native::off::TileRects + i * 16, x1);
      d.SetW(native::off::TileRects + i * 16 + 4, y1);
      d.SetW(native::off::TileRects + i * 16 + 8, x2);
      d.SetW(native::off::TileRects + i * 16 + 12, y2);
      d.SetW(native::off::TileOrigins + i * 8, x1 & ~31u);
      d.SetW(native::off::TileOrigins + i * 8 + 4, y1 & ~31u);
    }
    d.SetW(native::off::TilingExtent, extent_x);
    d.SetW(native::off::TilingExtent + 4, extent_y);
    d.SetW(0x338C/*NB:0x3384*/, 0);
    d.SetW(0x31B8/*NB:0x31B0*/, 2);
    if (flags & 0x40) {
      ConfigureForOnePassZPass(d, (flags >> 7) & 1, tile_count, extent_x);
      bw(kBufferFlags) = u32(bw(kBufferFlags)) | 0x20000;
    }
  }
  if (flags & 4) {
    d.SetB(native::off::Flags, d.B(native::off::Flags) | 0x40);
    d.SetW(0x31A8/*NB:0x31A0*/, native::Extract(d.W(native::off::DepthControl), 4, 3));
    if (d.B(native::off::Flags3) & 0x20) {
      u64 predicated = d.Q(native::off::PredicatedPending2) | (u64(1) << 37);
      if (d.W(0x3380/*NB:0x3378*/) != (d.W(native::off::SurfaceInfo) & 0x3FFF))
        predicated |= u64(1) << 57;
      d.SetQ(native::off::PredicatedPending2, predicated);
    }
  }
  d.SetW(native::off::PredicationSet, 0);
  native::UpdateTilePredicated(d);
  d.SetW(native::off::Predication, ~0u);
  d.SetW(native::off::RunPredicationState, 0);
  d.SetW(native::off::TilePredication, 0);
  d.SetW(native::off::RunPredication, 0);
  // The buffer starts with no fetch constants, and dirty in everything it does
  // not inherit.
  std::memset(d.bytes + native::off::TextureFetch, 0, 0x300);
  for (u32 i = 0; i < 5; ++i)
    d.SetPending(i, ~u64(own[i]));

  BeginRecording(device_va, command_buffer);
  return 0;
}

// HRESULT D3DDevice_EndCommandBuffer(D3DDevice*) [0x82657CC0]
// The state left dirty would be written into the buffer (Flags bit 5 at
// Begin); then everything is unbound, and the device is pointed at its side
// buffer until the next Begin.
u32 D3DDevice_EndCommandBuffer_hook(u32 device_va) {
  FlushDeferredVertices(device_va);
  native::Device d = native::DeviceAt(device_va);
  if (!d)
    return 0;
  auto *buffer = GuestPtr<be_u32>(d.W(native::off::CommandBuffer));
  if (buffer && (u32(buffer[kBufferFlags / 4]) & 0x8000)) {
    for (u32 i = 0; i < 5; ++i)
      d.SetPending(i, 0);
  }
  native::UnsetAll(d);
  // A buffer in fixed memory reports running out of it here; recorded on the
  // host, it does not.
  if (buffer) {
    if (u32(buffer[kBufferFlags / 4]) & 0x1000)
      buffer[0x78 / 4] = 0u;  // its ring allocation list: none
  }
  d.SetW(native::off::CommandBuffer, 0);
  if (buffer) {
    const u32 end = d.W(native::off::Ring) + 4;
    buffer[0x88 / 4] = end;
    buffer[0x8C / 4] = d.W(native::off::RingLimit);
    buffer[0x90 / 4] = native::GpuAddress(end) - 0x40000000u;
  }
  const bool out_of_memory = (d.B(native::off::Flags1) & 0x20) != 0;
  if (buffer)
    buffer[kBufferFlags / 4] = native::Insert(buffer[kBufferFlags / 4], out_of_memory ? 7 : 1, 0, 4);
  // CDevice::MarkAsOutOfMemory: the device writes nowhere until the next Begin.
  native::RewindRing(d);
  d.SetB(native::off::Flags1, d.B(native::off::Flags1) | 0x20);
  return out_of_memory ? kE_OUTOFMEMORY : 0;
}

// void D3DDevice_RunCommandBuffer(D3DDevice*, D3DCommandBuffer*,
//     DWORD PredicationSelect) [0x82222888]
// Replaces the original, which would send the buffer's packets to the GPU
// (and on a no-hardware device append to a buffer being recorded).
void D3DDevice_RunCommandBuffer_hook(u32 device_va, u32 command_buffer,
                                     u32 /*predication_select*/) {
  if (!command_buffer)
    return;
  if (IsRecordingCommandBuffer(device_va)) {
    RecordRun(device_va, command_buffer);
  } else {
    RunReadyCallbacks();
    QueueRunCommandBuffer(device_va, command_buffer);
  }
}

// void D3DDevice_Swap(D3DDevice *pDevice, D3DBaseTexture *pFrontBuffer,
//     const D3DVIDEO_SCALER_PARAMETERS *pParameters) [0x82287590]
// The frame goes to the render thread, which presents it; the game thread
// goes on with the next one, waiting only when it is more than
// render_thread::kMaxFramesAhead ahead.
constexpr u32 kSa2DeviceOffsetGammaRamp = 15392;  /* ME3 (Lazarus/ME2: 15004) */ // me2: N&B 0x3A9C  // sa2-nx: SA2's +0x3A9C (the +404 block)

// sa2-nx (2026-10-20): the SDK's core layout (system/xthread.cpp).
// ME2 (2026-10-26): off. It pins the thread that calls Swap to core 0, which in SA2 is the game-and-drawing thread; in
// ME2 a light D3D thread calls Swap, so core 0 went to a thread at ~1 % while UE3's game and render threads shared
// cores 1-2 with Renut's render thread. ME2's own layout is me2_core_layout (app/me2_src/me2_crowd_cpu.cpp).
REXCVAR_DEFINE_BOOL(sa2_renut_core_layout, false, "SA2/Renderer",
                    "Renut's renderer on the Switch: at the first Swap the guest main thread (SA2's game and drawing "
                    "thread) is pinned to core 0 and every other guest thread gets cores 1-2 (the render thread is on "
                    "core 1), so no game thread time-slices with it. Off: every guest thread on any core, as before")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

void D3DDevice_Swap_hook(u32 device_va, u32 front_buffer, u32 /*parameters*/) {
  // sa2-nx (2026-10-20, sa2_renut_core_layout, the Switch): once, the guest main thread (SA2's game and drawing thread,
  // about a core of work in City Escape) alone on core 0, the other guest threads on cores 1-2 (preferring 2: the
  // render thread is pinned to core 1 at a higher priority). Before, every guest thread could run on any core, and at
  // their priority (0x3B) Horizon time-slices the threads of a core in 10 ms slices.
  static bool core_layout_done = false;
  if (!core_layout_done) {
    core_layout_done = true;
#if REX_PLATFORM_SWITCH
    if (REXCVAR_GET(sa2_renut_core_layout)) {
      const uint32_t moved = RexSetGuestThreadCoreLayout(0, 0x6, 2);
      RGPU_INFO("[renut] sa2_renut_core_layout: the guest main thread on core 0, the other guest threads on cores "
                  "1-2 ({} threads set)", moved);
    }
#endif
  }
  // sa2-nx: the console's vertical blank paced SA2's frames (its game speed follows them): sa2_renut_pacing.cpp.
  sa2::renut::PaceSwap(device_va);
  // sa2-nx: SA2's game frame count (src/sa2_d3d_trace.cpp: the flip, which only the GPU's vblank interrupt reaches).
  const uint64_t game_frame = g_sa2_game_frames.fetch_add(1, std::memory_order_relaxed) + 1;
  // sa2-nx (1.0.3.1): the PC's docked / handheld test toggles (sa2_render_test_toggle_at; nothing on the Switch).
  sa2::render::OnPresented(game_frame);
  // sa2-nx: a lockstep recording (sa2_capture.cpp) takes this very frame: asked before it is queued.
  const uint64_t capture_ticket = sa2::capture::RenutLockstepOn() ? RequestFrameCapture() : 0;
  renut::frame_stats::OnGameFrame();
  rex::latency::NoteGuestSwap();  // banjo-nx (2026-10-19, input latency): the probe
  const uint64_t swap_ordinal = rex::latency::SwapCount();
  FlushDeferredVertices(device_va);
  SnapshotDeltasNewFrame();  // sa2-nx (2026-10-20, sa2_renut_snapshot_deltas)

  // What the original does after handing the frame to the video hardware:
  // count the swap, record the frame's fence tag, and end the frame with a
  // KickOff, whose fence completes once the render thread gets there.
  auto *device = GuestPtr<u8>(device_va);
  u32 completed_swap = 0;
  if (device) {
    auto word = [device](u32 offset) -> be_u32 & {
      return *reinterpret_cast<be_u32 *>(device + offset);
    };
    completed_swap = u32(word(d3d::kDeviceOffsetSwapCount)) + 1;
    word(d3d::kDeviceOffsetSwapCount) = completed_swap;
    const u32 fence_tag = word(d3d::kDeviceOffsetFenceTag);
    word(d3d::kDeviceOffsetSwapFenceTag) = fence_tag;
    word(d3d::kDeviceOffsetPresentFenceTag) = fence_tag;
    device[d3d::kDeviceOffsetSwapFlags] &= u8(~d3d::kSwapFlagPending);
    // sa2-nx (2026-10-20): the display gamma ramp SA2's SetGammaRamp keeps in the device (sub_825520D0: +15408, 768
    // words; N&B's +0x3A9C), which the original Swap writes to the display controller's table, goes to the
    // scan-out (backend/present.cpp, sa2_renut_gamma_ramp).
    if (REXCVAR_GET(sa2_renut_gamma_ramp))
      Video::SetGammaRamp(device + kSa2DeviceOffsetGammaRamp);
    // banjo-nx (package 27c): the frame's last vertex and texture fills are read here, before the Swap's fence
    // completes. They were read at the present, after it: the game, told the frame was done, could rewrite a dynamic
    // buffer for the next frame first, and the frame's last draws (the composite, the HUD) took the new bytes.
    banjo::renut_gpu::checks::QueueKickFlush();
    KickFence(device);
    // sa2-nx: banjo-nx's banjo_renut_game_gamma (N&B's +0x3A9C) is not taken; SA2's ramp goes to the present above
    // (sa2_renut_gamma_ramp).
  }

  // me2-nx-deko (me2_hold_image): this frame's draws, and whether UE3 has rendering suspended (a blocking load).
  static uint64_t me2_draws_before = 0;
  const uint64_t me2_draws_now = g_me2_draws_total.load(std::memory_order_relaxed);
  const uint64_t frame_draws = me2_draws_now - me2_draws_before;
  me2_draws_before = me2_draws_now;
  const bool suspended = g_me2_d3d_suspended.load(std::memory_order_relaxed);
  // ME3 (2026-12-13): the game's own draw calls a frame (DrawVertices / DrawIndexedVertices, counted at the hook, before
  // the renderer), every 300 swaps: tells "the game never issued it" from "the renderer dropped it" (the menu's 3D
  // scene is missing on the Switch: PC capture ~49 scene draws, Ryujinx none).
  {
    static uint64_t window_swaps = 0, window_draws = 0, window_min = ~0ull, window_max = 0;
    ++window_swaps;
    window_draws += frame_draws;
    window_min = std::min<uint64_t>(window_min, frame_draws);
    window_max = std::max<uint64_t>(window_max, frame_draws);
    if (window_swaps >= 300) {
      RGPU_INFO("[game-draws] {} swaps: {:.1f} game draws a frame (min {}, max {}), swap {}", window_swaps,
                double(window_draws) / double(window_swaps), window_min, window_max, swap_ordinal);
      window_swaps = window_draws = window_max = 0;
      window_min = ~0ull;
    }
  }

  render_thread::QueueFrame([front_buffer, swap_ordinal, device_va, completed_swap, frame_draws, suspended] {
    PresentImage image;
    {
      std::lock_guard lock(State().mutex);
      image = FrontBufferImageLocked(front_buffer);
      // me2-nx-deko (diagnostic): what the Swap shows, every 120 frames.
      static uint32_t me2_swaps = 0;
      if (me2_swaps++ % 120 == 0)
        RGPU_INFO("[me2-present] swap {}: front buffer {:#010x} -> {} ({}x{})", me2_swaps, front_buffer,
                  image.texture ? "host texture" : "NOT FOUND", image.width, image.height);
      if (image.texture)
        State().last_front_buffer = front_buffer;
      AdvanceTextureFrameLocked();
      AdvanceStreamCacheFrameLocked();
      LatchResolutionScaleLocked();
    }
    MaybeReportMemory();
    // The front buffer is the texture the game resolved the frame into.
    Video::NotePresentingSwap(swap_ordinal);  // banjo-nx (2026-10-20): the probe's "input -> GPU done"
    if (!Me2HoldFrame(frame_draws, suspended, image.texture != nullptr))
      Video::Present(image.texture ? &image : nullptr);
    // MGR's engine polls sub_826B2848: submitted (+16968) - displayed (+16976).
    // The Xbox vblank handler advanced the latter. With no GPU interrupt, publish
    // completion here, after this frame has consumed its buffers and presented.
    if (completed_swap) {
      if (auto *displayed = GuestPtr<be_u32>(device_va + 16960 /*me2: displayed swaps, flip handler sub_82AA4A38*/))  /* ME3 (Lazarus/ME2: 16568) */
        *displayed = completed_swap;
    }
    {
      std::lock_guard lock(State().mutex);
      ::renut::gpu::SyncPipelineListLocked();  // banjo-nx (2026-10-20): the list's new records to the card
    }
    rex::latency::NotePresented(swap_ordinal);  // banjo-nx (2026-10-19, input latency)
    banjo::display_sync::NotePresented(swap_ordinal);  // banjo-nx (2026-10-19, latency batch 3)
  });
  RunReadyCallbacks();

  if (capture_ticket) {
    rex::ui::RawImage image;
    const bool ok = WaitFrameCapture(capture_ticket, image, 2000);
    sa2::capture::RenutLockstepFrame(game_frame, ok ? &image : nullptr);
  }

  // sa2-nx: no ResetAllState (N&B's dirty masks; nothing reads them here: the draws read the device's state, and
  // SA2's own setters keep marking it).
  if (device)
    native::RewindRing(native::DeviceAt(device_va));
}

// void D3DDevice_InsertCallback(D3DDevice*, D3DCALLBACKTYPE, D3DCALLBACK pCallback,
//                               DWORD Context) [0x821FC880]
// The GPU would call pCallback(Context) on reaching this point in the ring,
// and the caller may reuse whatever the preceding work reads once it runs: it
// runs once the render thread has read that work's data (callbacks.h). N&B's
// callers: EndTiling (D3D's WorkerDpc) and the XMV renderer
// (CCalVideoRenderer::Render 0x82A18918, which counts frames in flight until
// IXMediaXmvPlayer_Resume and frees itself after the last).
void D3DDevice_InsertCallback_hook(u32 device, u32 /*type*/, u32 callback, u32 context) {
  if (!callback)
    return;
  FlushDeferredVertices(device);
  RunReadyCallbacks();
  InsertCallback(callback, context);
}

// ---------------------------------------------------------------------------
// Device queries, thread ownership, presentation state
// ---------------------------------------------------------------------------

constexpr u32 kDeviceOffsetReferenceCount = 0x3C;
constexpr u32 kDeviceOffsetOwnerThread = 0x2A88;
// me3-nx: both stale N&B addresses, not looked up: GetDeviceCaps / IsFusion are not hooked in ME3.
constexpr u32 kDeviceCapsVa = 0x821838C8;  // N&B's constant D3DCAPS9
constexpr u32 kDeviceCapsSize = 0x130;
constexpr u32 kFusionVa = 0x82F6954C;      // non-zero on a Fusion GPU

// ULONG D3DDevice_AddRef(D3DDevice*) [0x8264DC00]
u32 D3DDevice_AddRef_hook(u32 device_va) {
  native::Device d = native::DeviceAt(device_va);
  if (!d)
    return 0;
  const u32 count = d.W(kDeviceOffsetReferenceCount) + 1;
  d.SetW(kDeviceOffsetReferenceCount, count);
  return count;
}

// void D3DDevice_AcquireThreadOwnership(D3DDevice*) [0x8264DC70]
void D3DDevice_AcquireThreadOwnership_hook(u32 device_va) {
  native::Device d = native::DeviceAt(device_va);
  if (d)
    d.SetW(kDeviceOffsetOwnerThread, GuestGetCurrentThreadId());
}

// void D3DDevice_ReleaseThreadOwnership(D3DDevice*) [0x8264DCB0]
void D3DDevice_ReleaseThreadOwnership_hook(u32 device_va) {
  native::Device d = native::DeviceAt(device_va);
  std::atomic_thread_fence(std::memory_order_seq_cst);  // eieio
  if (d)
    d.SetW(kDeviceOffsetOwnerThread, 0);
}

// void D3DDevice_GetDeviceCaps(D3DDevice*, D3DCAPS9*) [0x82658368]
void D3DDevice_GetDeviceCaps_hook(u32 /*device*/, u32 caps_va) {
  auto *caps = GuestPtr<u8>(caps_va);
  const auto *source = GuestPtr<const u8>(kDeviceCapsVa);
  if (caps && source)
    std::memcpy(caps, source, kDeviceCapsSize);
}

// void D3DDevice_GetDisplayMode(D3DDevice*, UINT iSwapChain, D3DDISPLAYMODE*)
// [0x82658380]: width, height, refresh rate, format.
void D3DDevice_GetDisplayMode_hook(u32 device_va, u32 /*swap_chain*/, mapped_u32 mode) {
  const native::Device d = native::DeviceAt(device_va);
  if (!d || !mode)
    return;
  mode[0] = d.W(0x34E8);
  mode[1] = d.W(0x34EC);
  mode[2] = d.W(0x5434);
  mode[3] = d.W(0x34F0);
}

// void D3DDevice_BlockOnFence(DWORD Fence) [0x8228F3B0]: on the device D3D
// finds through VdGlobalDevice.
void D3DDevice_BlockOnFence_hook(u32 fence) {
  if (fence)
    native::BlockOnFence(native::GlobalDevice(), fence);
}

// void D3D::SynchronizeToPresentationInterval(CDevice*, BOOL) [0x8228A748]:
// its swap callback (SwapCallback) and the waits around it go into the ring;
// the swap is then pending.
void D3D_SynchronizeToPresentationInterval_hook(u32 device_va, u32 /*immediate*/) {
  native::Device d = native::DeviceAt(device_va);
  if (!d)
    return;
  native::SetPredication(d, 0);
  d.SetB(native::off::Flags1, d.B(native::off::Flags1) | d3d::kSwapFlagPending);
}

// void D3DResource_GetDevice(D3DResource*, D3DDevice**) [0x826547B8]: the
// device D3D finds through VdGlobalDevice, referenced.
void D3DResource_GetDevice_hook(u32 /*resource*/, mapped_u32 out_device) {
  const u32 device = native::GlobalDevice();
  if (device)
    D3DDevice_AddRef_hook(device);
  if (out_device)
    *out_device = device;
}

// BOOL D3D::IsFusion() [0x82B7BCC0]
u32 D3D_IsFusion_hook() {
  return LoadGuestU32(kFusionVa) != 0 ? 1 : 0;
}

// D3D's gamma tables (sub_82658B60, _Gamma_sRGB 0x82658AB0): 1024 entries
// taking a 10-bit value through the display's gamma (VdGetCurrentDisplayGamma).
// Inverse goes from the display's curve to linear. D3D caches the table per
// display gamma (unk_82FC2348); it is computed per call here.
float Fmsubs(float a, float b, float c) {
  return std::fmaf(a, b, -c);
}

float Bits(u32 bits) {
  return std::bit_cast<float>(bits);
}

float GammaSRGB(float v, bool inverse) {
  if (inverse) {
    return v > 0.04045 ? float(std::pow(double((v + Bits(0x3D6147AE)) * Bits(0x3F72A76F)), 2.4000000953674316))
                       : v * Bits(0x3D9E8391);
  }
  return v > 0.0031308 ? Fmsubs(float(std::pow(double(v), 0.4166666567325592)), Bits(0x3F870A3D),
                                Bits(0x3D6147AE))
                       : v * Bits(0x414EB852);
}

std::array<u16, 1024> GammaTable(bool inverse) {
  // Guest words for the kernel's outputs.
  static const u32 scratch = [] {
    void *host = records::AllocRaw(8);
    return host ? REX_KERNEL_MEMORY()->HostToGuestVirtual(host) : 0u;
  }();
  u32 type = 0;
  float gamma = 0.0f;
  if (scratch) {
    VdGetCurrentDisplayGamma(scratch, scratch + 4);
    type = LoadGuestU32(scratch);
    gamma = std::bit_cast<float>(LoadGuestU32(scratch + 4));
  }
  std::array<u16, 1024> table{};
  for (u32 i = 0; i < 1024; ++i) {
    float v = float(i) * Bits(0x3A802008);  // flt_8219F788, 1 / 1023
    if (!inverse) {
      v = v > 0.04045 ? float(std::pow(double((v + Bits(0x3D6147AE)) * Bits(0x3F72A76F)), 2.4000000953674316))
                      : v * Bits(0x3D9E8391);
    }
    float out;
    if (type == 1) {
      out = GammaSRGB(v, inverse);
    } else if (type == 3) {
      out = float(std::pow(double(v), double(inverse ? gamma : 1.0f / gamma)));
    } else if (inverse) {
      out = v < 0.0812 ? v * Bits(0x3E638E39)
                       : float(std::pow(double((v + Bits(0x3DCAC083)) * Bits(0x3F68F065)), 2.222222328186035));
    } else {
      out = v < 0.018 ? v * 4.5f
                      : Fmsubs(float(std::pow(double(v), 0.44999998807907104)), Bits(0x3F8CAC08),
                               Bits(0x3DCAC083));
    }
    if (inverse) {
      out = out > 0.0031308 ? Fmsubs(float(std::pow(double(out), 0.4166666567325592)), Bits(0x3F870A3D),
                                     Bits(0x3D6147AE))
                            : out * Bits(0x414EB852);
    }
    const i32 value = native::TruncateToI32(std::fma(double(out), 1023.0, 0.5));
    table[i] = u16(std::clamp(value, 0, 0x3FF));
  }
  return table;
}

// The device's gamma (+0x3A9C, red, green, blue: 256 words each) for the
// display to pick up; the renderer presents without it.
constexpr u32 kDeviceOffsetGammaRamp = 0x3A9C;

void StoreGamma(native::Device d, const be_u16 (&corrected)[768]) {
  if (std::memcmp(corrected, d.bytes + kDeviceOffsetGammaRamp, sizeof(corrected)) == 0)
    return;
  if (KeGetCurrentProcessType() != 2) {
    // The display's pending copy takes the previous ramp first.
    const u32 pending = d.W(0x5D90);
    if (pending && !(d.W(0x5D94) & 0x80000000u)) {
      if (auto *dest = GuestPtr<u8>(pending))
        std::memcpy(dest, d.bytes + kDeviceOffsetGammaRamp, sizeof(corrected));
    }
    d.SetW(0x5D94, d.W(0x5D94) | 0x80000000u);
  }
  std::memcpy(d.bytes + kDeviceOffsetGammaRamp, corrected, sizeof(corrected));
  d.SetW(0x4144, d.W(0x4144) | 2);
}

// D3DDevice_SetGammaRamp's work: the ramp (D3DGAMMARAMP, 3 x 256 words)
// through the gamma table (GammaRampCorrected 0x82658E18).
void SetGammaRamp(native::Device d, const u16 *ramp) {
  const std::array<u16, 1024> table = GammaTable(false);
  be_u16 corrected[768];
  for (u32 i = 0; i < 768; ++i)
    corrected[i] = u16((table[ramp[i] >> 6] & 0x3FF) << 6);
  StoreGamma(d, corrected);
}

// D3DDevice_SetPWLGamma's: D3DPWLGAMMA (3 x 128 {base, delta}) through the
// table (sub_82658EB0), each segment's end clamped to 0x3FF.
void SetPWLGamma(native::Device d, const u16 *pwl) {
  const std::array<u16, 1024> table = GammaTable(false);
  be_u16 corrected[768];
  for (u32 c = 0; c < 3; ++c) {
    for (u32 i = 0; i < 128; ++i) {
      const u32 at = c * 256 + i * 2;
      const u32 base = pwl[at] >> 6;
      const u32 end = std::min(base + (pwl[at + 1] >> 6), 0x3FFu);
      corrected[at] = u16((table[base] & 0x3FF) << 6);
      corrected[at + 1] = u16(((table[end] - table[base]) & 0x3FF) << 6);
    }
  }
  StoreGamma(d, corrected);
}

void ReadRamp(u32 ramp_va, u16 (&ramp)[768]) {
  const auto *guest = GuestPtr<const be_u16>(ramp_va);
  for (u32 i = 0; i < 768; ++i)
    ramp[i] = guest ? u16(guest[i]) : 0;
}

// void D3DDevice_SetGammaRamp(D3DDevice*, DWORD Flags, const D3DGAMMARAMP*)
// [0x8264D4E0]
void D3DDevice_SetGammaRamp_hook(u32 device_va, u32 /*flags*/, u32 ramp_va) {
  native::Device d = native::DeviceAt(device_va);
  if (!d || !ramp_va)
    return;
  u16 ramp[768];
  ReadRamp(ramp_va, ramp);
  SetGammaRamp(d, ramp);
}

// void D3DDevice_SetPWLGamma(D3DDevice*, DWORD Flags, const D3DPWLGAMMA*)
// [0x8264D5B0]
void D3DDevice_SetPWLGamma_hook(u32 device_va, u32 /*flags*/, u32 pwl_va) {
  native::Device d = native::DeviceAt(device_va);
  if (!d || !pwl_va)
    return;
  u16 pwl[768];
  ReadRamp(pwl_va, pwl);
  SetPWLGamma(d, pwl);
}

// The D3D internals Direct3D_CreateDevice and D3DDevice_Release run, for any
// other caller.
void D3D_XenonGpu_Initialize_hook(u32 device) {
  XenonGpuInitialize(native::DeviceAt(device));
}
void D3D_InitializeApiState_hook(u32 device) {
  InitializeApiState(native::DeviceAt(device));
}
u32 D3D_InitializePresentationParameters_hook(u32 device, u32 parameters) {
  return InitializePresentationParameters(native::DeviceAt(device), parameters) ? 1 : 0;
}
void D3D_CDevice_Uninitialize_hook(u32 device) {
  UninitializeDevice(native::DeviceAt(device));
}

} // namespace

namespace renut::gpu::native {

void RewindRing(Device device) {
  if (!device || !g_ring_sink)
    return;
  device.SetW(off::Ring, g_ring_sink);
  device.SetW(off::RingLimit, g_ring_sink + kRingSinkSize);
  device.SetW(off::RingGuarantee, g_ring_sink + kRingSinkSize - kRingSinkGuaranteeMargin);
}

u32 KickOff(u32 device_va) {
  return KickOff_hook(device_va);
}

void BlockOnFence(u32 device_va, u32 fence) {
  BlockOnFence_hook(device_va, fence, 0, 0);
}

u32 GlobalDevice() {
  const u32 global = LoadGuestU32(kVdGlobalDeviceImportSlot);
  return global ? LoadGuestU32(global) : 0;
}

void Swap(u32 device_va, u32 front_buffer, u32 parameters) {
  D3DDevice_Swap_hook(device_va, front_buffer, parameters);
}

// CDevice::SetFence (0x82278528): with immediate fences the device writes the
// completion itself (unless +0x541C is set); otherwise the fence completes on
// the render thread, as a KickOff's. A device recording a command buffer
// would put it into the buffer, which runs on the host.
void SetFence(u32 device_va) {
  auto *bytes = GuestPtr<u8>(device_va);
  if (!bytes)
    return;
  if (bytes[kDeviceOffsetFlags2] & kDeviceFlagImmediateFences) {
    Device d = DeviceAt(device_va);
    const u32 fence = d.W(off::FenceTag);
    if (!d.W(0x541C)) {
      if (auto *completion = GuestPtr<be_u32>(d.W(off::FenceCompletion))) {
        completion[0] = fence;
        completion[1] = (d.W(0x3A48) & 3) | d.W(off::Ring);
      }
    }
    d.SetW(off::FenceTag, fence + 2);
    return;
  }
  if (!IsRecordingCommandBuffer(device_va))
    KickDevice(GuestPtr<d3d::Device>(device_va), device_va);
}

} // namespace renut::gpu::native

// ---------------------------------------------------------------------------
// me2-nx-deko (2026-10-25): Mass Effect 2's hooks (XDK 2.0.8955; N&B's addresses in brackets, MGR's in braces)
// ---------------------------------------------------------------------------
// ME2's Direct3D is N&B's code with N&B's private layout but for the block N&B 0x2E30-0x3387, which lies 8 bytes later
// (d3d.h, d3d_native.h, tools/me2_layout_port.py; each field read from ME2's code: docs/d3d-map.md, base-game
// addresses). The ring, fence and swap hooks above run as they are at ME2's addresses. What differs:
//   - Creation: ME2 links a Direct3D_CreateDevice of one argument (the presentation parameters) that always builds the
//     title device, runs D3D's hardware path (sub_82AA8A20) and stores the device in D3D's global pointer 0x833D074C.
//     Me2CreateDevice does the same without the GPU: the device and its side buffer from the game's own allocator, the
//     fields the creation sets, then the hardware path's steps that only build device state (the PM4 snippets, the
//     deferred-work queue and its thread, the shader GPR buffers, XenonGpu_Initialize, InitializePresentationParameters,
//     InitializeApiState, the viewport) and natively what touches the kernel's GPU (critical sections, VdGlobalDevice,
//     the timer frequency); left out: the GPU interrupt callback, the ring buffer setup, the display's notification
//     routines and the GPU's swap setup (sub_82AB2C48).
//   - The state setters, Clear's and Resolve's device work and the Present stay ME2's code, as in MGR: they write the
//     device's shadows, which the draws read, and their packets go into the ring sink.
//   - No public D3DDevice_InsertCallback: D3D's own callbacks (the swap's, the tiling worker's) go through the ring
//     writer sub_82AA0DA0 (device, ring, type, callback, context) -> ring.

REX_EXTERN(__imp__sub_8314AB38);  /* ME3 (Lazarus/ME2: sub_82C4B240) */ // ME2's physical allocator (size, flags) -> address, as Direct3D_CreateDevice calls it
REX_EXTERN(__imp__sub_831473D8);  /* ME3 (Lazarus/ME2: sub_82C47188) */ // GetCurrentThreadId, as Direct3D_CreateDevice calls it
REX_EXTERN(__imp__sub_82E814C0);  /* ME3 (Lazarus/ME2: sub_82A8FAA0) */ // hardware path: the device's PM4 snippets (+23988..+23996)
REX_EXTERN(__imp__sub_82E98E80);  /* ME3 (Lazarus/ME2: sub_82AAAD90) */ // hardware path: D3D's deferred-work queue and its thread (sub_82AAA768)
REX_EXTERN(__imp__sub_82E89E40);  /* ME3 (Lazarus/ME2: sub_82A92AC0) */ // hardware path: the shader GPR / constant buffers (+13780.., +14816)
REX_EXTERN(__imp__sub_82E99240);  /* ME3 (Lazarus/ME2: sub_82AAB0E0) */ // D3D::XenonGpu_Initialize (CDevice*)
REX_EXTERN(__imp__sub_82E95B30);  /* ME3 (Lazarus/ME2: sub_82AA85C8) */ // D3D::InitializePresentationParameters (CDevice*, D3DPRESENT_PARAMETERS*)
REX_EXTERN(__imp__sub_82E95850);  /* ME3 (Lazarus/ME2: sub_82AA82E8) */ // D3D::InitializeApiState (CDevice*)
REX_EXTERN(__imp__sub_82E84330);  /* ME3 (Lazarus/ME2: sub_82A9B0F0) */ // the default viewport and window scissor (CDevice*, BOOL)

namespace {

constexpr u32 kMe2GlobalDevice = 0x83A5F1A8;  /* ME3 Direct3D_CreateDevice's device pointer (Lazarus/ME2: 0x833D074C) */    // D3D's device pointer (166 loads in 126 functions)
constexpr u32 kMe2DeviceFlags3 = 11070;  /* ME3 = Dunwall (Lazarus/ME2: 10942) */         // the hardware path sets 0x04
constexpr u32 kMe2DeviceSwapScratch = 11028;  /* ME3 = Dunwall (Lazarus/ME2: 10900) */    // the swap's scratch word (SynchronizeToPresentationInterval) [10900] {11028}
constexpr u32 kMe2DeviceDisplayLock = 17104;  /* ME3 (Lazarus/ME2: 16712; Dunwall 17120) */    // the hardware path zeroes it
constexpr u32 kMe2DeviceTitleMinusOne = 23776;  /* ME3 (Lazarus/ME2: 23380; Dunwall 23792) */  // the hardware path's 41 words of -1

u32 Me2GuestCall(PPCContext &ctx, uint8_t *base, void (*fn)(PPCContext &, uint8_t *), u32 r3, u32 r4 = 0) {
  ctx.r3.u64 = r3;
  ctx.r4.u64 = r4;
  fn(ctx, base);
  return ctx.r3.u32;
}

// HRESULT Direct3D_CreateDevice(D3DPRESENT_PARAMETERS*) [sub_82A8FC18; N&B 0x8264DAC0; MGR 0x826B1CA0]
void Me2CreateDevice(PPCContext &ctx, uint8_t *base) {
  static const bool guest_code_matches = [base] {
    for (const auto &guard : me2::kGuestCodeGuards) {
      uint32_t hash = 2166136261u;
      for (uint32_t i = 0; i < guard.bytes; ++i)
        hash = (hash ^ base[guard.address + i]) * 16777619u;
      if (hash != guard.fnv32) {
        RGPU_ERROR("ME2 XDK hook validation failed: {} at {:#010x}; expected {:08x}, got {:08x}", guard.name,
                   guard.address, guard.fnv32, hash);
        // me2-nx-deko-tu2: this executable is recompiled from Title Update 2 (v0.0.2.1). The loaded image only matches
        // when the runtime applied the TU2 patch, i.e. default.xexp sits beside default.xex (or in the overlay root).
        RGPU_ERROR("This build needs Mass Effect 2 Title Update 2: put the TU's default.xexp (disc001) beside "
                   "default.xex in the game folder (the log's 'XEX patch applied' line shows version 0.0.2.1)");
        return false;
      }
    }
    RGPU_INFO("ME3 XDK 20764 (TU6): all {} guest interface guards match", std::size(me2::kGuestCodeGuards));
    return true;
  }();
  if (!guest_code_matches) {
    ctx.r3.u64 = 0x80004005u;
    return;
  }
  const u32 present_parameters = ctx.r3.u32;
  if (!records::Init()) {
    ctx.r3.u64 = kE_OUTOFMEMORY;
    return;
  }
  if (!g_ring_sink)
    g_ring_sink = records::AllocPhysicalBlock(kRingSinkSize);
  if (!g_ring_data)
    g_ring_data = records::AllocPhysicalBlock(kRingDataSize);
  const u32 fence_va = records::AllocPhysicalBlock(0x80 + 0x20);
  if (!g_ring_sink || !g_ring_data || !fence_va) {
    RGPU_ERROR("Direct3D_CreateDevice: guest allocation failed");
    ctx.r3.u64 = kE_OUTOFMEMORY;
    return;
  }
  std::memset(GuestPtr<u8>(g_ring_sink), 0, kRingSinkSize);
  std::memset(GuestPtr<u8>(fence_va), 0, 0x80 + 0x20);

  // As ME2's Direct3D_CreateDevice: the block from its allocator, 128-aligned, the raw address before the device.
  const u32 raw = Me2GuestCall(ctx, base, __imp__sub_8314AB38, d3d::kDeviceAllocSize + 128, 0x24800000u);  /* ME3 (Lazarus/ME2: sub_82C4B240) */
  if (!raw) {
    ctx.r3.u64 = kE_OUTOFMEMORY;
    return;
  }
  const u32 device_va = (raw + 131) & ~127u;
  *GuestPtr<be_u32>(device_va - 4) = raw;
  std::memset(GuestPtr<u8>(device_va), 0, d3d::kDeviceAllocSize);
  native::Device d = native::DeviceAt(device_va);
  u8 *bytes = d.bytes;
  WriteU32(bytes, 60, 1);  // m_ReferenceCount
  WriteU32(bytes, kDeviceOffsetGlobalQword, LoadGuestU32(kGlobalQwordVa));
  WriteU32(bytes, kDeviceOffsetGlobalQword + 4, LoadGuestU32(kGlobalQwordVa + 4));
  WriteU32(bytes, d3d::kDeviceOffsetCreationThreadId, Me2GuestCall(ctx, base, __imp__sub_831473D8, 0));  /* ME3 (Lazarus/ME2: sub_82C47188) */
  WriteU32(bytes, d3d::kDeviceOffsetIsTitleProcess, KeGetCurrentProcessType() == 2 ? 1 : 0);
  const u32 side_buffer = Me2GuestCall(ctx, base, __imp__sub_8314AB38, kSideBufferSize, 0xB5800000u);  /* ME3 (Lazarus/ME2: sub_82C4B240) */
  if (!side_buffer) {
    ctx.r3.u64 = kE_OUTOFMEMORY;
    return;
  }
  WriteU32(bytes, kDeviceOffsetSideBuffer, side_buffer);
  WriteU32(bytes, d3d::kDeviceOffsetBehaviorFlags, 0x0C000001u);

  // The hardware path (sub_82AA8A20), without the GPU.
  RtlInitializeCriticalSection(device_va + kDeviceOffsetCriticalSection0);
  RtlInitializeCriticalSection(device_va + kDeviceOffsetCriticalSection1);
  bytes[kMe2DeviceFlags3] |= 0x04;
  WriteU32(bytes, kMe2DeviceDisplayLock, 0);
  if (const u32 global = LoadGuestU32(kVdGlobalDeviceImportSlot))
    *GuestPtr<be_u32>(global) = device_va;
  // Fences complete as they are written until the title device is set up; then on the render thread.
  bytes[kDeviceOffsetFlags2] |= kDeviceFlagImmediateFences;
  WriteU32(bytes, kDeviceOffsetFenceCompletion, fence_va);
  WriteU32(bytes, kMe2DeviceSwapScratch, fence_va + 0x80);
  native::RewindRing(d);
  bool ok = Me2GuestCall(ctx, base, __imp__sub_82E814C0, device_va) != 0;  /* ME3 (Lazarus/ME2: sub_82A8FAA0) */
  ok = ok && Me2GuestCall(ctx, base, __imp__sub_82E98E80, device_va) != 0;  /* ME3 (Lazarus/ME2: sub_82AAAD90) */
  ok = ok && Me2GuestCall(ctx, base, __imp__sub_82E89E40, device_va) != 0;  /* ME3 (Lazarus/ME2: sub_82A92AC0) */
  if (!ok) {
    RGPU_ERROR("Direct3D_CreateDevice: a hardware-path allocation failed");
    ctx.r3.u64 = kE_OUTOFMEMORY;
    return;
  }
  for (u32 offset : {kDeviceOffsetsMinusOne[0], kDeviceOffsetsMinusOne[1]})
    WriteU32(bytes, offset, 0xFFFFFFFFu);
  Me2GuestCall(ctx, base, __imp__sub_82E99240, device_va);  /* ME3 (Lazarus/ME2: sub_82AAB0E0) */
  if (present_parameters && !Me2GuestCall(ctx, base, __imp__sub_82E95B30, device_va, present_parameters)) {  /* ME3 (Lazarus/ME2: sub_82AA85C8) */
    RGPU_ERROR("Direct3D_CreateDevice: InitializePresentationParameters failed");
    ctx.r3.u64 = kE_OUTOFMEMORY;
    return;
  }
  Me2GuestCall(ctx, base, __imp__sub_82E95850, device_va);  /* ME3 (Lazarus/ME2: sub_82AA82E8) */
  native::RewindRing(d);
  const float frequency = float(KeQueryPerformanceFrequency());
  d.SetF(kDeviceOffsetPerfFrequency, frequency);
  // ME2 divides flt_82066FAC (1.0) by it.
  d.SetF(kDeviceOffsetPerfFrequency + 4, frequency > 0.0f ? 1.0f / frequency : 0.0f);
  Me2GuestCall(ctx, base, __imp__sub_82E84330, device_va, 0);  /* ME3 (Lazarus/ME2: sub_82A9B0F0) */
  if (KeGetCurrentProcessType() != 2) {
    for (u32 i = 0; i < 41; ++i)
      WriteU32(bytes, kMe2DeviceTitleMinusOne + i * 4, 0xFFFFFFFFu);
  }
  native::RewindRing(d);
  bytes[kDeviceOffsetFlags2] &= u8(~kDeviceFlagImmediateFences);
  *GuestPtr<be_u32>(kMe2GlobalDevice) = device_va;
  Video::SetGuestDevice(device_va);
  RGPU_INFO("Guest D3D device created at {:#010x}", device_va);
  ctx.r3.u64 = 0;  // S_OK
}

// ME2's ring segment allocator (sub_82AA0160 (CDevice*, DWORD Dwords); N&B's, {MGR sub_826B3E30}): KickOffSegment,
// BeginRingBig and Swap call it for a new segment. The sink again; non-zero: the callers retry the ring.
u32 Me2NewSegment_hook(u32 device_va, u32 /*dwords*/) {
  native::Device d = native::DeviceAt(device_va);
  if (!d)
    return 0;
  d.SetB(kDeviceOffsetFlags2, d.B(kDeviceOffsetFlags2) & u8(~0x20));
  native::RewindRing(d);
  return d.W(native::off::Ring) + 4;
}

// D3D::SynchronizeToPresentationInterval(CDevice*, BOOL) [sub_82AA4D00; N&B 0x8228A748]: its packets (the swap
// callback sub_82AA4B50 and the waits) are the GPU's; the swap is pending (+10941 |= 0x10, as the original).
void Me2SynchronizeToPresentationInterval_hook(u32 device_va, u32 /*immediate*/) {
  native::Device d = native::DeviceAt(device_va);
  if (d)
    d.SetB(d3d::kDeviceOffsetSwapFlags, d.B(d3d::kDeviceOffsetSwapFlags) | d3d::kSwapFlagPending);
}

// PRING D3D's ring callback writer (CDevice*, PRING, D3DCALLBACKTYPE, D3DCALLBACK, DWORD Context) [sub_82AA0DA0]:
// the callback runs once the render thread has read the work before it (D3DDevice_InsertCallback_hook).
u32 Me2InsertCallback_hook(u32 device_va, u32 ring, u32 type, u32 callback, u32 context) {
  D3DDevice_InsertCallback_hook(device_va, type, callback, context);
  return ring;
}

}  // namespace

BANJO_RENUT_HOOK_RAW(sub_82E817E8) {  /* ME3 (Lazarus/ME2: sub_82A8FC18) */ // Direct3D_CreateDevice [0x8264DAC0] {826B1CA0}
  Me2CreateDevice(ctx, base);
}
BANJO_RENUT_HOOK(sub_82E8D968, Me2InsertCallback_hook);  /* ME3 (Lazarus/ME2: sub_82AA0DA0) */ // ring callback writer {D3DDevice_InsertCallback 826B5120}
BANJO_RENUT_HOOK(sub_82E91A60, Me2SynchronizeToPresentationInterval_hook);  /* ME3 (Lazarus/ME2: sub_82AA4D00) */ // [0x8228A748] {826B28D8}
BANJO_RENUT_HOOK(sub_82E8D770, KickOff_hook);  /* ME3 (Lazarus/ME2: sub_82AA0BA8) */ // D3D_CDevice_KickOff [0x82210AB0] {826B4DF8}
BANJO_RENUT_HOOK(sub_82E8D330, KickOffSegment_hook);  /* ME3 (Lazarus/ME2: sub_82AA0950) */ // D3D_CDevice_KickOffSegment [0x822106C8] {826B52F0}
BANJO_RENUT_HOOK(sub_82E8C180, BeginRingBig_hook);  /* ME3 (Lazarus/ME2: sub_82A9F9E8) */ // D3D_CDevice_BeginRingBig [0x821F8E10] {826B5030}
BANJO_RENUT_HOOK(sub_82E8C548, RingBufferDeviceAllocate_hook);  /* ME3 (Lazarus/ME2: sub_82A9FD90) */ // D3D_RingBufferDeviceAllocate [0x8222D3E0] {826B3900}
BANJO_RENUT_HOOK(sub_82E8C778, AllocateInlineData_hook);  /* ME3 (Lazarus/ME2: sub_82A9FFC0) */ // D3D_CDevice_AllocateInlineData [0x8222D8A0] {826B3D48}
BANJO_RENUT_HOOK(sub_82E8C918, Me2NewSegment_hook);  /* ME3 (Lazarus/ME2: sub_82AA0160) */ // the ring segment allocator {826B3E30}
BANJO_RENUT_HOOK(sub_82E8DD90, D3DDevice_SetRingBufferParameters_hook);  /* ME3 (Lazarus/ME2: sub_82AA1168) */ // [0x82656F28] {826B5178}
BANJO_RENUT_HOOK_SHARED(sub_82E92790, D3DDevice_Swap_hook);  /* ME3 (Lazarus/ME2: sub_82AA5238) */ // D3DDevice_Swap [0x82287590] {826B2D98}
BANJO_RENUT_HOOK(sub_82E8D870, BlockOnFence_hook);  /* ME3 (Lazarus/ME2: sub_82AA0CA8) */ // D3D_CDevice_BlockOnFence [0x8228F558] {826B3B30}
BANJO_RENUT_HOOK(sub_82E813E8, CBlocker_Check_hook);  /* ME3 (Lazarus/ME2: sub_82A8F9C8) */ // D3D_CBlocker_Check [0x8264D868] {826B1510}
BANJO_RENUT_HOOK(sub_82E8DD00, IsFencePending_hook);  /* ME3 (Lazarus/ME2: sub_82AA10D8) */ // D3DDevice_IsFencePending [0x8228F650] {826B4F38}
