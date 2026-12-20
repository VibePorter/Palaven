/**
 * @file    gpu/render/surfaces.cpp
 */
#include "renut_engine/gpu/render/surfaces.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <string>
#include <unordered_map>
#include <vector>

#include <rex/cvar.h>
#include <rex/platform.h>

#include "renut_engine/gpu/backend/backend.h"
#include "renut_engine/gpu/banjo_renut_tuning.h"
#include "renut_engine/gpu/d3d/d3d.h"
#include "renut_engine/gpu/render/format.h"
#include "renut_engine/gpu/render/graphics_options.h"
#include "renut_engine/gpu/render/textures.h"
#include "renut_engine/gpu/guest/guest_memory.h"
#include "renut_engine/gpu/guest/widescreen.h"
#include "renut_engine/gpu/log.h"
#include "renut_engine/gpu/backend/video.h"
#include "me/sa2_render_mode.h"  // sa2-nx (1.0.3.1): the console's mode and the heights set for it
#if defined(PLUME_DEKO3D)
#include <plume_deko3d.h>                             // sa2-nx (1.0.3.1): Deko3DSetSwapChainSize
#include "renut_engine/gpu/banjo_renut_deko3d.h"     // sa2-nx (1.0.3.1): PackageScales
#endif

// sa2-nx (2026-10-20, 1.0.3.1, the user's request: 1920x1080 docked, as the native renderer drew it up to 1.0.2.1):
// the render resolution follows the console's mode (sa2::render::Docked: libnx's operation mode, Reverse-NX obeyed; the
// PC's simulated one, F9) at the next frame, at the heights the native renderer's keys set. On deko3d the swapchain
// takes the display's size with it (1920x1080 docked), and a GLSL package made for 1x only keeps 1280x720.
// me2-nx-deko (2026-11-07): see LatchResolutionScaleLocked (the console-only halo after a docked/handheld switch).
REXCVAR_DEFINE_BOOL(me2_renut_scale_switch_reset, false, "ME2/Renderer",
                    "At a render-scale change (docked/handheld switch): drop every target image, GPU-drawn texture "
                    "and resolve spare made at the old scale ('[scale-switch]' line); false = keep them as before")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(sa2_renut_dock_resolution, true, "SA2/Renderer",
                    "Renut's renderer: render at sa2_render_height_docked (1080 = 1920x1080) when docked and at "
                    "sa2_render_height_handheld (720 = the game's 1280x720) in handheld mode, switching at the next "
                    "frame (the PC: sa2_render_docked, F9). Heights of 480, 720, 1080, 1440 or 2160. Off: "
                    "renut_resolution");

REXCVAR_DEFINE_STRING(renut_resolution, "720p", "Nuts&Bolts/Graphics",
                      "Internal render resolution, by its height: 360p, 480p, 720p (the game's own), "
                      "1080p, 1440p or 4K (2160 lines). Applies from the next frame.")
    .allowed({"360p", "480p", "720p", "1080p", "1440p", "4K"});
// sa2-nx (2026-10-20, the user's request: MSAA for the final build, 2x): SA2 makes every render target single-sample,
// so Renut's multisampling (N&B's targets are multisampled: banjo-nx's resolves, depth resolves and readbacks of them)
// never ran. The game's single-sample targets get this many samples on the host, as the native renderer's sa2_msaa did;
// the game's resolves downsample them. Its 4x surfaces (Direct3D's fast Clear aliases) stay as they are.
// sa2-nx (1.0.3.1, the user's call: 2x cost the console a little too much CPU): off by default again.
REXCVAR_DEFINE_INT32(sa2_renut_msaa, 0, "SA2/Renderer",
                     "Renut's renderer: multisample anti-aliasing of the game's single-sample render targets: 0 = off "
                     "(the game's own, default), 2 = 2x, 4 = 4x, 8 = 8x. Smoother edges; each step costs more GPU and "
                     "CPU time and memory (8x: about 30 MB more for each 1280x720 target). Read at start")
    .range(0, 8)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// me2-nx-deko (2026-10-25, the user's request): ME2 draws its scene into 2x targets (the Xbox 360 game's own MSAA, in
// two predicated tiles). On the Switch that is GPU time and memory spent on smoother edges; this draws them single-sample
// on the host (the game's resolves then copy instead of averaging). Its 4x surfaces (fast Clear aliases) stay.
REXCVAR_DEFINE_BOOL(me2_renut_no_game_msaa, false, "ME2/Renderer",
                    "Draw the game's own 2x MSAA targets single-sample (less GPU time and memory, rougher edges). "
                    "Read at start")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// me2-nx-deko (2026-10-26, the user's request: readable UI text at 360p): the frame's last pass (the tonemap into the
// screen's LDR target, the HUD / menus Scaleform draws over it, the resolve to the front buffer) renders at this height
// while the scene keeps the render resolution. RenderDoc of the PC switch-like build (title, main menu, combat, pause):
// every frame ends with one run of draws into that target, from the tonemap on; Scaleform clears the stencil itself.
REXCVAR_DEFINE_INT32(me2_renut_ui_height_handheld, 720, "ME2/Renderer",
                     "Height the frame's final pass (tonemap + HUD / menus) renders at in handheld mode when the scene "
                     "renders lower (sa2_render_height_handheld): 720 or 1080; 0 = the scene's resolution");
REXCVAR_DEFINE_INT32(me2_renut_ui_height_docked, 720, "ME2/Renderer",
                     "As me2_renut_ui_height_handheld, docked (1080 = the swapchain's 1920x1080)");
// me2-nx-deko (2026-10-28): the final pass's first draw (UE3's tonemap / uber post-process, a fullscreen shader that
// reads bloom, DOF and the HDR scene) drew at the final pass's scale, 4x the pixels of the 360p scene. With this on it
// draws at the scene's scale; before the next draw, clear or resolve of the frame the final pass's target of the same
// surface is filled from it with FXAA (scene size) and FSR 1 EASU (the LDR result, as AMD recommends), and the HUD /
// menus draw over that at the final pass's scale (text as sharp as before). Off: the tonemap at the final pass's scale
// over the HDR scene's FXAA + EASU copy (me2_renut_ui_fsr, me2_renut_fxaa).
REXCVAR_DEFINE_BOOL(me2_renut_ui_tonemap_low, true, "ME2/Renderer",
                    "The final pass's tonemap draws at the scene's resolution and its LDR result is upscaled with FXAA "
                    "+ FSR 1 EASU for the HUD; off = the tonemap at the HUD's resolution. Read at start")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// me2-nx-deko (2026-10-29, the user's request: Bink movies at native resolution): a movie frame is one fullscreen draw
// of the Bink YUV(A) pixel shader into the screen target, so it becomes the final pass's starter and, with
// me2_renut_ui_tonemap_low, drew at 360p and went through FXAA + EASU. These starters skip that: the final pass starts
// at its own scale with them (the movie's 1280x720 frames at full size; nothing reads the HDR scene, so no upscale).
// 6056A9EA495B443E: the movie shader (samples fetch constants 0-3: Y, Cr, Cb, alpha; sa2_native_shaders.cpp).
REXCVAR_DEFINE_STRING(me2_renut_ui_native_starters, "6056A9EA495B443E", "ME2/Renderer",
                      "Pixel shaders (hex hashes, comma-separated) that start the final pass at its own resolution "
                      "instead of the scene's (Bink movies); empty = off. Read at start")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// ME2 (2026-11-12, backported from the Dunwall port): see g_ui_not_starters below.
REXCVAR_DEFINE_BOOL(me2_renut_ui_starter_check, true, "ME2/Renderer",
                    "A final-pass starter whose pass is followed by draws into another target is dropped (and never "
                    "learned again); off = starters stay once learned")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// Dunwall (2026-11-10, console: the HUD at 360p for the rest of the run): one frame at the level's start went on from
// the gameplay final pass's starter into the HDR scene target, and the pair was dropped for good, while every later
// frame's final pass began with it. A dropped starter is learned again once it has been the frame's last run (the final
// pass) this many frames in a row without its pass going on; each further drop doubles the wait (up to 16x), so a shader
// that keeps flipping stays out.
REXCVAR_DEFINE_INT32(me2_renut_ui_starter_relearn_frames, 60, "ME2/Renderer",
                     "Frames a dropped final-pass starter must end the frame (without its pass going on) before it is "
                     "learned again; doubled at each further drop; 0 = dropped for good")
    .range(0, 100000)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// Port 11 (sasrt-nx 2026-10-20, sasrt_renut_deko3d_clear_new).
REXCVAR_DEFINE_BOOL(renut_deko3d_clear_new, true, "Renut",
                    "deko3d: a new colour target is cleared to 0 once when made, so it does not start with whatever "
                    "the memory held (port 11). false: left as allocated, as before")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace renut::gpu {

void ForgetBoundTargetsLocked();  // port 11: render/draw.cpp

namespace {

// ResolutionScale, once latched.
RenderScale g_resolution_scale;
bool g_resolution_latched = false;

// me2-nx-deko (me2_renut_ui_height_*): the final pass's scale (== g_resolution_scale: off), whether the frame is in it,
// and what the frame's current run of draws into one colour target began with (the run left at Swap is the final
// pass; its first pixel shader starts the pass in the next frames).
RenderScale g_ui_scale;
bool g_ui_phase = false;
struct UiRun {
  const HostSurface *surface = nullptr;
  uint64_t ps = 0;
  bool screen = false;
  u32 va = 0;  // ME2 (from the Dunwall port): the device's colour target 0 (the surface header) at the run's first draw
};
UiRun g_ui_run;
u32 g_ui_draw_color0_va = 0;  // UiPhaseBeforeDrawLocked's, for UiNoteDrawLocked of the same draw
// me2_renut_ui_tonemap_low: the screen surface whose final pass started at the scene's scale (its first draw); the
// switch to the final pass's scale waits for the next draw, clear or resolve (UiPendingFlushLocked).
u32 g_ui_pending_va = 0;
constexpr uint32_t kUiStarters = 8;
uint64_t g_ui_starters[kUiStarters] = {};
uint32_t g_ui_starter_next = 0;
// ME2 (2026-11-12, backported from the Dunwall port; console there: textures switching between sharp and blurry every
// frame): a learned starter that UE3 also uses earlier in the frame (into a screen-size target, then other targets
// follow) turned the rest of the scene to the final pass's scale on some frames only; every target flipped between the
// two scales. A starter is the pair (pixel shader, the colour target it drew into on the frame's last run): a shader UE3
// also runs mid-frame draws into another target there and does not match. When the final pass it started then goes on
// to a target the final pass cannot draw into, the pair leaves the starters (g_ui_not_starters) until it has ended
// me2_renut_ui_starter_relearn_frames frames in a row again. "[me2-ui] ... not a final-pass starter there any more".
uint64_t UiStarterKey(uint64_t ps_hash, u32 color0_va) {
  return ps_hash ? ps_hash ^ (uint64_t(color0_va) * 0x9E3779B97F4A7C15ull) : 0;
}
uint64_t g_ui_trigger_ps = 0;   // the starter that began this frame's final pass (0: none)
uint64_t g_ui_trigger_key = 0;  // ... its UiStarterKey
u32 g_ui_trigger_va = 0;        // ME2 (2026-11-14, from the Dunwall port): ... the colour target it drew into
// ME2 (2026-11-14, from the Dunwall port 2026-11-13; Dunwall console: the HUD dropped to the scene's resolution
// for a moment, e.g. leaving water): after the tonemap a screen effect draws into a quarter-screen buffer (320x180) and
// comes back to the same screen target for the HUD. That detour dropped the starter (1-16 frames of low-resolution
// HUD, over and over). A detour into a small buffer is now judged at the end: the pass coming back to its starter's
// target in the same frame keeps the starter; not coming back by the frame's end drops it as before. Big / HDR targets
// drop at once.
struct UiDetour {
  bool pending = false;
  uint64_t key = 0, ps = 0;
  u32 run_va = 0, target_va = 0, width = 0, height = 0;
};
UiDetour g_ui_detour;
constexpr uint32_t kUiNotStarters = 32;
struct UiNotStarter {
  uint64_t key = 0;
  uint32_t streak = 0;  // frames in a row ending with this pair since its last drop
  uint32_t drops = 0;
  bool active = false;  // dropped right now (inactive: learned again, the drop count kept)
};
UiNotStarter g_ui_not_starters[kUiNotStarters] = {};
uint32_t g_ui_not_starter_next = 0;
UiNotStarter *FindNotStarter(uint64_t key) {
  for (UiNotStarter &n : g_ui_not_starters)
    if (key && n.key == key)
      return &n;
  return nullptr;
}
bool DroppedStarter(uint64_t key) {
  const UiNotStarter *n = FindNotStarter(key);
  return n && n->active;
}

// The pair 'bad' started a final pass that went on (me2_renut_ui_starter_check): out of the starters.
void DropUiStarter(uint64_t bad, uint64_t bad_ps, u32 run_va, u32 target_va, u32 width, u32 height) {
  for (uint64_t &starter : g_ui_starters)
    if (starter == bad)
      starter = 0;
  if (UiNotStarter *n = FindNotStarter(bad)) {
    n->active = true;
    n->streak = 0;
    ++n->drops;
  } else {
    g_ui_not_starters[g_ui_not_starter_next++ % kUiNotStarters] = {bad, 0, 1, true};
  }
  static uint32_t logged = 0;
  if (logged++ < 32)
    RGPU_INFO("[me2-ui] pixel shader {:016X} (into {:08X}) started a final pass that went on to another target "
              "{:08X} ({}x{}): not a final-pass starter there any more", bad_ps, run_va, target_va, width, height);
}

// A colour target the final pass may draw into: the game's screen size, single-sample, 8-bit or 10-bit unorm.
bool UiScreenTarget(u32 size_word, u32 info_word, u32 color_info) {
  const auto format = GpuColorFormat((color_info >> 16) & 0xF);
  return d3d::SurfaceWidth(size_word) == GuestScreenWidth() && d3d::SurfaceHeight(size_word) == 720 &&
         ((info_word >> 16) & 3) == 0 &&
         (format == GpuColorFormat::Fmt8_8_8_8 || format == GpuColorFormat::Fmt8_8_8_8_Gamma ||
          format == GpuColorFormat::Fmt2_10_10_10);
}

// me2_renut_ui_native_starters: the final pass starts at its own scale with this pixel shader (Bink movies).
bool UiNativeStarter(uint64_t ps_hash);
}  // namespace (re-opened below)
std::atomic<uint64_t> g_me2_movie_draws{0};  // draws with a movie pixel shader (render thread)
std::atomic<uint64_t> g_me2_renderer_draws{0};  // every draw the renderer replays (render thread): Bink's included
namespace {
bool UiNativeStarter(uint64_t ps_hash) {
  static const std::vector<uint64_t> hashes = [] {
    std::vector<uint64_t> out;
    const std::string list = REXCVAR_GET(me2_renut_ui_native_starters);
    size_t at = 0;
    while (at < list.size()) {
      size_t end = list.find(',', at);
      if (end == std::string::npos)
        end = list.size();
      std::string item = list.substr(at, end - at);
      item.erase(std::remove_if(item.begin(), item.end(), [](char c) { return c == ' ' || c == '\t'; }), item.end());
      if (!item.empty()) {
        char *stop = nullptr;
        const uint64_t hash = std::strtoull(item.c_str(), &stop, 16);
        if (stop && *stop == '\0' && hash)
          out.push_back(hash);
        else
          RGPU_WARN("me2_renut_ui_native_starters: '{}' is not a hex shader hash", item);
      }
      at = end + 1;
    }
    return out;
  }();
  if (std::find(hashes.begin(), hashes.end(), ps_hash) == hashes.end())
    return false;
  static uint32_t logged = 0;
  if (logged++ < 4)
    RGPU_INFO("[me2-ui] final pass from pixel shader {:016X} (movie) at the final pass's scale", ps_hash);
  return true;
}

struct FramebufferKey {
  const HostSurface *colors[d3d::kMaxRenderTargets] = {};
  uint64_t color_generations[d3d::kMaxRenderTargets] = {};
  const HostSurface *depth = nullptr;
  uint64_t depth_generation = 0;

  bool operator==(const FramebufferKey &o) const {
    for (uint32_t i = 0; i < d3d::kMaxRenderTargets; ++i) {
      if (colors[i] != o.colors[i] || color_generations[i] != o.color_generations[i])
        return false;
    }
    return depth == o.depth && depth_generation == o.depth_generation;
  }
};

struct CachedFramebuffer {
  FramebufferKey key;
  std::unique_ptr<plume::RenderFramebuffer> framebuffer;
};

// A D3DSurface is a view of EDRAM: its base tile (RB_COLOR_INFO /
// RB_DEPTH_INFO bits 0-11), pitch (RB_SURFACE_INFO bits 0-13) and sample
// count. Surface objects over the same EDRAM with the same layout see the same
// pixels on the GPU, and N&B relies on it: the depth surface its after-effects
// pass binds is a second object over the scene's depth buffer (the character
// holograms test against it), and each hologram renders through surfaces of
// its own at the same EDRAM bases. So host targets belong to the EDRAM view,
// shared by every surface object over it, as long as they also agree on the
// host format and render scale: graphics_options renders some surfaces at
// another scale (the post-processing buffers at 1x), and a view used by
// surfaces of both kinds would otherwise be rebuilt at every switch.
uint64_t TargetKey(const d3d::SurfaceDesc &desc, bool depth, plume::RenderFormat format,
                   RenderScale scale) {
  const u32 info = desc.SurfaceInfo;
  return uint64_t(u32(desc.ColorInfo) & 0xFFF) | uint64_t(info & 0x3FFF) << 12 |
         uint64_t((info >> 16) & 3) << 26 | uint64_t(depth) << 28 |
         uint64_t(scale.code & 7) << 29 | uint64_t(u32(format)) << 32;
}

std::unordered_map<uint64_t, std::unique_ptr<HostSurface>> g_targets;
// Surface VA -> its target's key, and how many surfaces use each target.
// me2-nx-deko: keyed by SurfaceSlotKey (the VA, and whether in the final pass: a surface keeps a target of each scale).
std::unordered_map<uint64_t, uint64_t> g_surface_keys;
uint64_t SurfaceSlotKey(u32 surface_va, bool ui_phase) {
  return uint64_t(surface_va) | uint64_t(ui_phase) << 32;
}
std::unordered_map<uint64_t, uint32_t> g_target_users;
std::vector<CachedFramebuffer> g_framebuffers;
// banjo-nx (2026-10-19, render-thread proposal 8): the last framebuffers looked up, checked before the search of every
// framebuffer made (a linear search with an 80-byte compare at every draw's BindTargets); emptied whenever a cached
// framebuffer is retired (g_framebuffer_epoch).
struct RecentFramebuffer {
  FramebufferKey key;
  plume::RenderFramebuffer *framebuffer = nullptr;
  uint64_t epoch = 0;
};
RecentFramebuffer g_recent_framebuffers[4];
uint64_t g_framebuffer_epoch = 1;
uint64_t g_next_generation = 1;
// banjo-nx (2026-10-19, banjo_deko3d_depth24): the D3D depth formats each EDRAM depth view has been bound as (1 D24S8,
// 2 D24FS8). The host format is part of a target's key, so a view used as both would get two targets where the console
// has one memory: once a view has been bound as D24FS8, every surface over it takes the 32-bit float format.
std::unordered_map<uint64_t, uint8_t> g_depth_view_formats;
// SetTilingExtentLocked; 0 x 0 when not tiling.
uint32_t g_tiling_width = 0;
uint32_t g_tiling_height = 0;

// Drops cached framebuffers that reference 'surface'.
void ForgetFramebuffers(const HostSurface *surface) {
  for (size_t i = 0; i < g_framebuffers.size();) {
    const FramebufferKey &key = g_framebuffers[i].key;
    bool uses = key.depth == surface;
    for (const HostSurface *color : key.colors)
      uses = uses || color == surface;
    if (uses) {
      Video::RetireLocked(std::move(g_framebuffers[i].framebuffer));
      g_framebuffers[i] = std::move(g_framebuffers.back());
      g_framebuffers.pop_back();
      ++g_framebuffer_epoch;
    } else {
      ++i;
    }
  }
}

// Retires the target and everything made over it (deferred past in-flight
// frames).
// banjo-nx (2026-10-19, CPU proposal 8, banjo_renut_cpu_memos): GetHostSurfaceLocked's result per surface VA and the
// three descriptor words it reads, valid while nothing it reads has changed (g_surface_epoch: bumped by every target
// built, retired, unused or rebound, the resolution scale latched and the tiling extent set).
struct SurfaceMemo {
  // Port 161 (from fnxf_xiii, its note of 2026-11-11 from FNXF XIII-LR): color_info (the EDRAM base) too. A surface
  // object pointed, the same size, pitch and format, at another EDRAM base gave the memo's target of the old base,
  // where the slow path's TargetKey keys on ColorInfo.
  u32 va = 0, size = 0, info = 0, format = 0, color_info = 0;
  uint64_t epoch = 0;
  HostSurface *surface = nullptr;
};
SurfaceMemo g_surface_memo[64];  // banjo-nx (2026-10-19, render-thread proposal 8): 64, indexed by a hash of the VA
uint64_t g_surface_epoch = 1;

void FreeDepthViews(std::vector<DepthImage::View> &views) {
  for (DepthImage::View &v : views) {
    if (v.slot != UINT32_MAX && v.slot != kInvalidDescriptor)
      Video::FreeTextureSlotLocked(v.slot);
    Video::RetireLocked(std::move(v.view));
  }
  views.clear();
}

void RetireTarget(HostSurface &surface) {
  // me2-nx-deko (2026-11-06, me2_renut_color_handover): colour targets hand their image over too.
  if (surface.handed)
    DepthHandOverBeforeRetireLocked(&surface);  // banjo-nx (2026-10-19, banjo_deko3d_depth_handover)
  FreeDepthViews(surface.handover_views);
  surface.stencil_used = false;
  ++g_surface_epoch;
  ForgetFramebuffers(&surface);
  if (surface.sample_slot != UINT32_MAX)
    Video::FreeTextureSlotLocked(surface.sample_slot);
  surface.sample_slot = UINT32_MAX;
  Video::RetireLocked(std::move(surface.sample_view));
  if (surface.stencil_slot != UINT32_MAX && surface.stencil_slot != kInvalidDescriptor)
    Video::FreeTextureSlotLocked(surface.stencil_slot);
  surface.stencil_slot = UINT32_MAX;
  Video::RetireLocked(std::move(surface.stencil_view));
  Video::RetireLocked(std::move(surface.texture));
}

plume::RenderSampleCounts SampleCount(u32 info_word) {
  switch ((info_word >> 16) & 3) {
  case 1:
    return plume::RenderSampleCount::COUNT_2;
  case 2:
    return plume::RenderSampleCount::COUNT_4;
  default:
    return plume::RenderSampleCount::COUNT_1;
  }
}

// At least 'min_width' x 'min_height' (see SetTilingExtentLocked), at 'scale'.
bool BuildTarget(HostSurface &surface, const d3d::SurfaceDesc &desc, uint32_t min_width,
                 uint32_t min_height, RenderScale scale) {
  surface.size_word = desc.Size;
  surface.info_word = desc.SurfaceInfo;
  surface.format_word = desc.Format;
  surface.color_info = desc.ColorInfo;
  surface.width = std::max(d3d::SurfaceWidth(surface.size_word), min_width);
  surface.height = std::max(d3d::SurfaceHeight(surface.size_word), min_height);
  surface.scale = scale;
  std::fill(std::begin(surface.profile_labels), std::end(surface.profile_labels), UINT32_MAX);
  const uint32_t host_width = surface.scale.Size(surface.width);
  const uint32_t host_height = surface.scale.Size(surface.height);
  surface.depth = d3d::IsDepthFormat(surface.format_word);
  surface.samples = SampleCount(surface.info_word);
  static const bool no_game_msaa = REXCVAR_GET(me2_renut_no_game_msaa);
  if (no_game_msaa && u32(surface.samples) == 2) {
    surface.samples = plume::RenderSampleCounts(plume::RenderSampleCount::COUNT_1);
    static uint32_t logged = 0;
    if (logged++ < 4)
      RGPU_INFO("[me2] {:08X}: the game's 2x target drawn single-sample (me2_renut_no_game_msaa)", u32(desc.SurfaceInfo));
  }
  if (surface.samples == plume::RenderSampleCount::COUNT_1) {
    // sa2-nx (2026-10-20, sa2_renut_msaa): the game's single-sample targets multisampled on the host.
    static const plume::RenderSampleCounts forced = [] {
      const int32_t n = REXCVAR_GET(sa2_renut_msaa);
      return n >= 8 ? plume::RenderSampleCounts(plume::RenderSampleCount::COUNT_8)
             : n >= 4 ? plume::RenderSampleCounts(plume::RenderSampleCount::COUNT_4)
             : n >= 2 ? plume::RenderSampleCounts(plume::RenderSampleCount::COUNT_2)
                      : plume::RenderSampleCounts(plume::RenderSampleCount::COUNT_1);
    }();
    surface.samples = forced;
  }
  if (surface.depth) {
    surface.format = DepthTargetFormat(surface.format_word);  // banjo-nx (2026-10-19, banjo_deko3d_depth24)
    if (banjo::renut_gpu::Depth24On()) {
      // As GetHostSurfaceSlow keys it: a view ever bound as D24FS8 is 32-bit float for every surface over it.
      const auto it = g_depth_view_formats.find(TargetKey(desc, true, plume::RenderFormat::UNKNOWN, scale));
      if (it != g_depth_view_formats.end() && (it->second & 2))
        surface.format = DepthTargetFormat();
    }
    if (surface.format != DepthTargetFormat()) {
      static uint32_t logged = 0;
      if (logged++ < 16)
        RGPU_INFO("Depth target {:08X}: {}x{} x{} samples, 24-bit unorm depth with stencil (banjo_deko3d_depth24)",
                  surface.guest_va, surface.width, surface.height, u32(surface.samples));
    }
  } else {
    surface.format = SurfaceColorFormat(desc);
  }

  plume::RenderDevice *device = Video::Device();
  const plume::RenderMultisampling multisampling(surface.samples);
  // Sampled too: resolves read them, and so does scan-out of a bound target.
  if (surface.depth) {
    surface.texture = device->createTexture(plume::RenderTextureDesc::DepthTarget(
        host_width, host_height, surface.format, multisampling));
  } else {
    surface.texture = device->createTexture(plume::RenderTextureDesc::ColorTarget(
        host_width, host_height, surface.format, multisampling));
  }
  surface.layout = plume::RenderTextureLayout::UNKNOWN;
  surface.generation = g_next_generation++;
  if (!TextureCreated(surface.texture.get())) {
    surface.texture.reset();
    if (!ReportDeviceLost(device)) {
      RGPU_ERROR("Surface {:08X}: {}x{} {} target creation failed", surface.guest_va,
                 host_width, host_height, surface.depth ? "depth" : "color");
    }
    return false;
  }
  surface.texture->setName(surface.depth ? "renut depth surface" : "renut color surface");
#if defined(MGR_RENUT_RENDERER)
  static unsigned described = 0;
  if (described++ < 32)
    RGPU_INFO("[mgr-surface] {:08X}: {} {}x{} info {:08X} colour {:08X} format {:08X} host {} generation {}",
              surface.guest_va, surface.depth ? "depth" : "colour", surface.width, surface.height,
              u32(desc.SurfaceInfo), u32(desc.ColorInfo), u32(desc.Format), u32(surface.format), surface.generation);
#endif
  RGPU_DEBUG("Surface {:08X}: {}x{} (x{:.3g} scale) {} format {} x{} samples", surface.guest_va,
             surface.width, surface.height, surface.scale.Factor(), surface.depth ? "depth" : "color",
             u32(surface.format), u32(surface.samples));
  // Port 11 (sasrt-nx 2026-10-20, sasrt_renut_deko3d_clear_new): a new colour target starts at 0 on deko3d too. A
  // deko3d image is not cleared when made: partial draws and blends over a new target read whatever the memory held
  // (another image's leftovers). One clear per new target.
  static const bool clear_new = REXCVAR_GET(renut_deko3d_clear_new);
  if (clear_new && IsDeko3D() && !surface.depth) {
    if (plume::RenderCommandList *cmd = Video::CommandListLocked()) {
      HostSurface *self = &surface;
      if (plume::RenderFramebuffer *fb = GetFramebufferLocked(&self, 1, nullptr)) {
        TransitionSurfaceLocked(self, plume::RenderTextureLayout::COLOR_WRITE);
        cmd->setFramebuffer(fb);
        cmd->clearColor(0, plume::RenderColor(0.0f, 0.0f, 0.0f, 0.0f));
        ForgetBoundTargetsLocked();  // the draw binds its own targets again
      }
    }
  }
  return true;
}

} // namespace

// me2-nx-deko (2026-11-07): render-scale changes after the first latch (docked/handheld switches); draw.cpp's Zcull
// invalidation (me2_deko3d_zcull_invalidate) watches it.
uint64_t g_resolution_changes = 0;
uint64_t ResolutionChangesLocked() { return g_resolution_changes; }
uint64_t SurfaceEpochLocked() { return g_surface_epoch; }  // sa2-nx (2026-10-20, sa2_renut_chain_reuse)
uint64_t FramebufferEpochLocked() { return g_framebuffer_epoch; }  // sa2-nx (2026-10-20, sa2_renut_chain_reuse)

namespace {
std::atomic<int> g_startup_render_height{0};
std::atomic<bool> g_me3_title_render_active{false};
std::atomic<int> g_startup_handheld_height{0}, g_startup_docked_height{0};
}
void SetStartupRenderHeight(int height) {
  g_startup_render_height.store(height==480 || height==720 || height==1080 || height==1440 ? height : 0,
                                std::memory_order_relaxed);
}

void SetMe3TitleRenderActive(bool active) {
  g_me3_title_render_active.store(active,std::memory_order_release);
}

void SetStartupSwitchRenderHeights(int handheld,int docked) {
  const auto common=[](int height) { return height==360 || height==480 || height==540 || height==720; };
  g_startup_handheld_height.store(common(handheld)?handheld:0,std::memory_order_relaxed);
  g_startup_docked_height.store(common(docked) || docked==1080?docked:0,std::memory_order_relaxed);
}

RenderScale ResolutionScale() {
  return g_resolution_scale;
}

void LatchResolutionScaleLocked() {
  LatchGraphicsOptionsLocked();
  const std::string resolution = REXCVAR_GET(renut_resolution);
  // Codes of RenderScale.
  RenderScale scale{resolution == "360p"    ? 6u
                    : resolution == "480p"    ? 1u
                    : resolution == "1080p" ? 2u
                    : resolution == "1440p" ? 3u
                    : resolution == "4K"    ? 4u
                                            : 0u};
  // sa2-nx (2026-10-20, 1.0.3.1): the console's mode picks the resolution (sa2_renut_dock_resolution).
  static const bool follow_mode = REXCVAR_GET(sa2_renut_dock_resolution);
  const bool docked = follow_mode && sa2::render::Docked();
  if (follow_mode) {
    const int32_t height = sa2::render::RenderHeightOf(docked);
    RenderScale mode;
    // The render resolutions only (codes 0-4 and 6: 720p, 480p, 1080p, 1440p, 2160p, 360p; me2-nx-deko 2026-11-02:
    // on deko3d code 4 is 540p instead of 2160p, render_scale.h).
    if (height <= 0 || !RenderScale::FromRatio(uint32_t(height), 720, mode) || (mode.code > 4 && mode.code != 6)) {
      static bool logged = false;
      if (!logged) {
        logged = true;
        RGPU_WARN("sa2_render_height_{} = {} is not one of 360, 480, {}, 720, 1080, 1440: 720 (1280x720)",
                  docked ? "docked" : "handheld", height, IsDeko3D() ? 540 : 2160);
      }
      mode = {};
    }
    scale = mode;
  }
#if REX_PLATFORM_SWITCH
  // The chosen pair is loaded once. Existing mode selection chooses the active member.
  const int handheld=g_startup_handheld_height.load(std::memory_order_relaxed);
  const int tv=g_startup_docked_height.load(std::memory_order_relaxed);
  if (const int height=(handheld || tv)?((follow_mode?docked:sa2::render::Docked())?tv:handheld):0; height>0) {
    RenderScale requested;
    if (RenderScale::FromRatio(uint32_t(height),720,requested)) scale=requested;
  }
#elif REX_PLATFORM_WIN32
  // Menu preference replaces only the scene scale, not dock mode, HUD policy or window size.
  if (const int height=g_startup_render_height.load(std::memory_order_relaxed); height>0) {
    RenderScale requested;
    if (RenderScale::FromRatio(uint32_t(height),720,requested)) scale=requested;
  }
#endif
  // me3_title_hd (Windows and Switch): the main-menu 3D scene is drawn at 720p at least; the scale the options chose
  // returns when the title is left.
  const bool title=g_me3_title_render_active.load(std::memory_order_acquire);
  static bool previous_title=false;
  if (title!=previous_title) {
    previous_title=title;
    RGPU_INFO("[me3-title-hd] {} (ordinary scale {:.3g}x)",title?"title floor active (me3_title_hd_height)":"ordinary gameplay scale restored",scale.Factor());
  }
  if (title) {
    static const int floor_height = rex::cvar::Query<int32_t>("me3_title_hd_height");  // 720 = RenderScale{}
    RenderScale floor;
    if (!RenderScale::FromRatio(uint32_t(floor_height),720,floor)) floor=RenderScale{};
    if (scale.Factor()<floor.Factor()) scale=floor;
  }
  // banjo-nx (2026-10-18): the deko3d renderer drew at the console's resolution only; its shaders were made for it
  // (tools/deko3d_glsl_opt.py, pass scale1: no per-texture scale divisor, resolution_scale 1). sa2-nx (1.0.3.1): the
  // installer page's package is made without scale1 and fragscale, and draws at any scale; a package made with them
  // (1.0.3's) keeps 1x (deko3d::PackageScales logs it).
  if (IsDeko3D() && scale.code != 0) {
#if defined(PLUME_DEKO3D)
    const bool scales = banjo::renut_gpu::deko3d::PackageScales();
#else
    const bool scales = false;
#endif
    if (!scales)
      scale = {};
  }
#if defined(PLUME_DEKO3D)
  // sa2-nx (1.0.3.1): the swapchain at the display's size (1920x1080 docked, 1280x720 handheld): the present scales the
  // frame to it, and the console shows it as it is. Before, it stayed 1280x720 and the console scaled it to the TV.
  if (IsDeko3D() && follow_mode) {
    static int last_docked = -1;
    if (last_docked != int(docked)) {
      last_docked = int(docked);
      plume::Deko3DSetSwapChainSize(docked ? 1920u : 1280u, docked ? 1080u : 720u);
      RGPU_INFO("[renut] {} mode: the swapchain at {}", docked ? "docked" : "handheld",
                docked ? "1920x1080" : "1280x720");
    }
  }
#endif
  if (!g_resolution_latched || scale != g_resolution_scale) {
    RGPU_INFO("Render resolution {}x{} ({:.3g}x)", scale.Size(GuestScreenWidth()), scale.Size(720),
              scale.Factor());
    // me2-nx-deko (2026-11-07, me2_renut_scale_switch_reset): a console-only halo around characters after a
    // docked/handheld switch changes the render scale (same scale in both modes: none; Ryujinx: none; no texture is
    // sampled at an old scale). Experiment: everything drawn at the old scale goes at the switch (between frames: the
    // Swap latches) - every target's image (made again at its next use), every GPU-drawn texture and resolve spare.
    if (g_resolution_latched)
      ++g_resolution_changes;
    static const bool reset = REXCVAR_GET(me2_renut_scale_switch_reset);
    if (reset && g_resolution_latched) {
      size_t targets = 0, textures = 0, spares = 0;
      for (auto &[key, surface] : g_targets) {
        if (surface && surface->texture) {
          RetireTarget(*surface);
          ++targets;
        }
      }
      DropGpuDrawnTexturesLocked(&textures, &spares);
      RGPU_WARN("[scale-switch] {:.3g}x -> {:.3g}x: {} target images, {} GPU-drawn textures and {} resolve spares "
                "dropped (me2_renut_scale_switch_reset)",
                g_resolution_scale.Factor(), scale.Factor(), targets, textures, spares);
    }
    g_resolution_scale = scale;
    ++g_surface_epoch;
    g_resolution_latched = true;
  }
  // me2-nx-deko (me2_renut_ui_height_*): the final pass's scale, finer than the scene's or off; the frame's last run
  // names the pixel shader that starts the pass from the next frame on.
  {
    const int32_t ui_height = docked ? REXCVAR_GET(me2_renut_ui_height_docked) : REXCVAR_GET(me2_renut_ui_height_handheld);
    RenderScale ui = scale;
    // Only over a scaled scene: a deko3d package made for 1x (scale forced to 1x above) cannot draw another scale.
    if (ui_height > 0 && scale.code != 0 && RenderScale::FromRatio(uint32_t(ui_height), 720, ui) && ui.code <= 4 && ui.Factor() > scale.Factor()) {
      if (ui != g_ui_scale)
        RGPU_INFO("[me2-ui] final pass (tonemap, HUD, menus) at {}x{} over a {}x{} scene", ui.Size(GuestScreenWidth()),
                  ui.Size(720), scale.Size(GuestScreenWidth()), scale.Size(720));
    } else {
      ui = scale;
    }
    g_ui_scale = ui;
    // ME2 (2026-11-14, from the Dunwall port): a small detour that never came back to the starter's target: the
    // scene went on.
    if (g_ui_detour.pending) {
      DropUiStarter(g_ui_detour.key, g_ui_detour.ps, g_ui_detour.run_va, g_ui_detour.target_va, g_ui_detour.width,
                    g_ui_detour.height);
      g_ui_detour = {};
    }
    const uint64_t run_key = UiStarterKey(g_ui_run.ps, g_ui_run.va);
    // A dropped pair that ends the frame again: counted, and learned again after its wait.
    if (UiNotStarter *n = g_ui_run.screen && run_key ? FindNotStarter(run_key) : nullptr; n && n->active) {
      static const uint32_t relearn = uint32_t(std::max(REXCVAR_GET(me2_renut_ui_starter_relearn_frames), 0));
      const uint32_t wait = relearn << std::min<uint32_t>(n->drops ? n->drops - 1 : 0, 4);
      if (relearn && ++n->streak >= wait) {
        n->active = false;
        n->streak = 0;
        static uint32_t logged = 0;
        if (logged++ < 32)
          RGPU_INFO("[me2-ui] pixel shader {:016X} into {:08X} ended {} frames in a row: a final-pass starter again "
                    "(dropped {} times)", g_ui_run.ps, g_ui_run.va, wait, n->drops);
      }
    }
    if (g_ui_run.screen && run_key &&
        std::find(std::begin(g_ui_starters), std::end(g_ui_starters), run_key) == std::end(g_ui_starters) &&
        !DroppedStarter(run_key)) {
      g_ui_starters[g_ui_starter_next++ % kUiStarters] = run_key;
      static uint32_t logged = 0;
      if (logged++ < 32)
        RGPU_INFO("[me2-ui] the frame's final pass starts with pixel shader {:016X} into {:08X}", g_ui_run.ps,
                  g_ui_run.va);
    }
    g_ui_run = {};
    g_ui_pending_va = 0;
    g_ui_trigger_ps = 0;
    g_ui_trigger_key = 0;
    g_ui_trigger_va = 0;
    if (g_ui_phase) {
      g_ui_phase = false;
      ++g_surface_epoch;
    }
  }
}

bool UiPhaseLocked() {
  return g_ui_phase;
}

RenderScale UiScaleLocked() {
  return g_ui_scale;
}

bool UiPendingLocked() {
  return g_ui_pending_va != 0;
}

void UiPendingFlushLocked() {
  if (!g_ui_pending_va)
    return;
  const u32 va = g_ui_pending_va;
  g_ui_pending_va = 0;
  HostSurface *low = GetHostSurfaceLocked(va);  // the scene's scale: the tonemap drew there
  g_ui_phase = true;
  ++g_surface_epoch;
  BumpTextureEpochLocked();
  HostSurface *high = GetHostSurfaceLocked(va);  // the final pass's scale
  if (low && high && low != high && !UiUpscaleSurfaceLocked(low, high)) {
    static uint32_t logged = 0;
    if (logged++ < 8)
      RGPU_WARN("[me2-ui] the tonemap's {}x{} result could not be upscaled for the final pass (surface {:08X})",
                low->scale.Size(low->width), low->scale.Size(low->height), va);
  }
  if (high && g_ui_run.surface == low)
    g_ui_run.surface = high;  // the same run (its first pixel shader stays the pass's starter)
}

void UiPhaseBeforeDrawLocked(u32 color0_va, uint64_t ps_hash) {
  g_ui_draw_color0_va = color0_va;
  g_me2_renderer_draws.fetch_add(1, std::memory_order_relaxed);
  // me2-nx-deko (2026-11-01): draws of a Bink movie frame (the image hold in d3d hooks/device.cpp lets those frames
  // through: loading screens and cutscene movies are shown, never held).
  if (ps_hash && UiNativeStarter(ps_hash))
    g_me2_movie_draws.fetch_add(1, std::memory_order_relaxed);
  if (g_ui_pending_va) {
    UiPendingFlushLocked();
    return;
  }
  if (g_ui_phase || g_ui_scale == g_resolution_scale || !color0_va || !ps_hash ||
      std::find(std::begin(g_ui_starters), std::end(g_ui_starters), UiStarterKey(ps_hash, color0_va)) ==
          std::end(g_ui_starters))
    return;
  const auto *desc = GuestPtr<const d3d::SurfaceDesc>(color0_va + sizeof(d3d::Resource));
  if (!desc || d3d::IsDepthFormat(desc->Format) || !UiScreenTarget(desc->Size, desc->SurfaceInfo, desc->ColorInfo))
    return;
  static const bool tonemap_low = REXCVAR_GET(me2_renut_ui_tonemap_low);
  g_ui_trigger_ps = ps_hash;
  g_ui_trigger_key = UiStarterKey(ps_hash, color0_va);
  g_ui_trigger_va = color0_va;
  if (tonemap_low && !UiNativeStarter(ps_hash)) {
    g_ui_pending_va = color0_va;  // this draw (the tonemap) at the scene's scale
    return;
  }
  g_ui_phase = true;
  ++g_surface_epoch;
  BumpTextureEpochLocked();  // the final pass reads the scene through its own binding (me2_renut_ui_fsr)
}

void UiNoteDrawLocked(const HostSurface *color0, uint64_t ps_hash) {
  if (color0 == g_ui_run.surface)
    return;
  // me2_renut_ui_starter_check: the final pass went on to another colour target: its starter was not the frame's last
  // run. The rest of this frame stays as it is (its targets are made); the next frames do not start there. Only for a
  // target the final pass cannot draw into (HDR targets, small buffers: the scene going on); the HUD moving between
  // screen-size targets is the final pass.
  static const bool check = REXCVAR_GET(me2_renut_ui_starter_check);
  // ME2 (2026-11-14, from the Dunwall port): a pending small detour ends well when the pass comes back to its
  // starter's target.
  if (g_ui_detour.pending && color0 && g_ui_draw_color0_va == g_ui_trigger_va) {
    static uint32_t logged = 0;
    if (logged++ < 16)
      RGPU_INFO("[me2-ui] final pass from {:016X} went through {:08X} ({}x{}) and came back to {:08X}: a screen effect, "
                "the starter is kept", g_ui_detour.ps, g_ui_detour.target_va, g_ui_detour.width, g_ui_detour.height,
                g_ui_trigger_va);
    g_ui_detour = {};
  }
  if (check && g_ui_trigger_key && color0 && !color0->depth && g_ui_run.surface && (g_ui_phase || g_ui_pending_va) &&
      !UiScreenTarget(color0->size_word, color0->info_word, color0->color_info)) {
    const uint64_t bad = g_ui_trigger_key, bad_ps = g_ui_trigger_ps;
    // A quarter-screen buffer or smaller (not a tiny lookup target): judged at the frame's end (g_ui_detour).
    const bool small = color0->width > 64 && color0->width * 4 <= GuestScreenWidth() && color0->height * 4 <= 720;
    if (small && g_ui_trigger_va) {
      if (!g_ui_detour.pending)
        g_ui_detour = {true, bad, bad_ps, g_ui_run.va, g_ui_draw_color0_va, color0->width, color0->height};
    } else {
      g_ui_detour = {};  // a big / HDR target: the scene went on, whatever a small detour before it was
      g_ui_trigger_ps = 0;
      g_ui_trigger_key = 0;
      g_ui_trigger_va = 0;
      DropUiStarter(bad, bad_ps, g_ui_run.va, g_ui_draw_color0_va, color0->width, color0->height);
    }
  }
  g_ui_run.va = g_ui_draw_color0_va;
  g_ui_run.surface = color0;
  g_ui_run.ps = ps_hash;
  g_ui_run.screen = color0 && !color0->depth && UiScreenTarget(color0->size_word, color0->info_word, color0->color_info);
}

void SetTilingExtentLocked(uint32_t width, uint32_t height) {
  if (g_tiling_width != width || g_tiling_height != height)
    ++g_surface_epoch;
  g_tiling_width = width;
  g_tiling_height = height;
}

// A surface stops using its target (destroyed, or its header now describes
// another view); the last user retires it.
void UnuseTarget(uint64_t key) {
  auto users = g_target_users.find(key);
  if (users == g_target_users.end() || --users->second)
    return;
  g_target_users.erase(users);
  ++g_surface_epoch;
  if (auto it = g_targets.find(key); it != g_targets.end()) {
    RetireTarget(*it->second);
    g_targets.erase(it);
  }
}

HostSurface *FindHostSurfaceLocked(u32 surface_va) {
  auto key = g_surface_keys.find(SurfaceSlotKey(surface_va, g_ui_phase));
  if (key == g_surface_keys.end())
    return nullptr;
  auto it = g_targets.find(key->second);
  return it != g_targets.end() ? it->second.get() : nullptr;
}

void ColorAliasesLocked(const HostSurface *surface, std::vector<HostSurface *> &out) {
  out.clear();
  if (!surface || surface->depth)
    return;
  // TargetKey: the view in the low 32 bits, the host format above.
  constexpr uint64_t kViewMask = 0xFFFFFFFFull;
  uint64_t own = 0;
  bool found = false;
  for (const auto &[key, target] : g_targets) {
    if (target.get() == surface) {
      own = key;
      found = true;
      break;
    }
  }
  if (!found)
    return;
  for (const auto &[key, target] : g_targets) {
    if (target && target.get() != surface && target->texture && !target->depth &&
        (key & kViewMask) == (own & kViewMask))
      out.push_back(target.get());
  }
}

HostSurface *Msaa4xBackingLocked(const HostSurface *surface) {
  if (!surface || surface->depth || ((surface->info_word >> 16) & 3) != 2)
    return nullptr;
  HostSurface *best = nullptr;
  for (const auto &[key, target] : g_targets) {
    const HostSurface *t = target.get();
    if (!t || t == surface || t->depth || !t->texture || ((t->info_word >> 16) & 3) != 0 ||
        t->samples != plume::RenderSampleCount::COUNT_1 ||
        (t->color_info & 0xF0FFF) != (surface->color_info & 0xF0FFF) ||
        (t->info_word & 0x3FFF) != 2 * (surface->info_word & 0x3FFF) || t->scale.code != surface->scale.code)
      continue;
    if (!best || t->write_seq > best->write_seq)
      best = target.get();
  }
  return best;
}

HostSurface *GetHostSurfaceSlow(u32 surface_va, const d3d::SurfaceDesc *desc);

HostSurface *GetHostSurfaceLocked(u32 surface_va) {
  if (!surface_va)
    return nullptr;
  // Targets made before the first Swap are of the configured scale too.
  if (!g_resolution_latched)
    LatchResolutionScaleLocked();
  const auto *desc = GuestPtr<const d3d::SurfaceDesc>(surface_va + sizeof(d3d::Resource));
  if (!desc)
    return nullptr;

  const bool memo = banjo::renut_gpu::CpuMemosOn();
  SurfaceMemo &m = g_surface_memo[(surface_va * 0x9E3779B1u) >> 26];
  if (memo && m.epoch == g_surface_epoch && m.va == surface_va && m.size == desc->Size &&
      m.info == desc->SurfaceInfo && m.format == desc->Format && m.color_info == desc->ColorInfo) {
    // the same as the lookup's: the surface bound now
    m.surface->size_word = desc->Size;
    m.surface->info_word = desc->SurfaceInfo;
    m.surface->format_word = desc->Format;
    return m.surface;
  }
  HostSurface *result = GetHostSurfaceSlow(surface_va, desc);
  if (memo && result) {
    m.va = surface_va;
    m.size = desc->Size;
    m.info = desc->SurfaceInfo;
    m.format = desc->Format;
    m.color_info = desc->ColorInfo;  // port 161
    m.epoch = g_surface_epoch;
    m.surface = result;
  }
  return result;
}

HostSurface *GetHostSurfaceSlow(u32 surface_va, const d3d::SurfaceDesc *desc) {
  const bool depth = d3d::IsDepthFormat(desc->Format);
  plume::RenderFormat format = depth ? DepthTargetFormat(desc->Format) : SurfaceColorFormat(*desc);
  // The render resolution, or the finer one graphics_options gives it.
  // me2-nx-deko: or the final pass's (me2_renut_ui_height_*).
  const RenderScale scale = SurfaceRenderScale(*desc, g_ui_phase ? g_ui_scale : g_resolution_scale);
  if (depth && banjo::renut_gpu::Depth24On()) {
    // banjo-nx (2026-10-19, banjo_deko3d_depth24): one view, one format (g_depth_view_formats).
    uint8_t &seen = g_depth_view_formats[TargetKey(*desc, true, plume::RenderFormat::UNKNOWN, scale)];
    const uint8_t bit = (desc->Format & 0x3F) == 23 ? 2 : 1;
    if ((seen | bit) == 3 && seen != 3) {
      static uint32_t logged = 0;
      if (logged++ < 8)
        RGPU_WARN("Depth view of surface {:08X} bound as both D24S8 and D24FS8: 32-bit float from now on "
                  "(banjo_deko3d_depth24)", surface_va);
    }
    seen |= bit;
    if (seen & 2)
      format = DepthTargetFormat();
  }
  const uint64_t key = TargetKey(*desc, depth, format, scale);
  auto [bound, first_use] = g_surface_keys.try_emplace(SurfaceSlotKey(surface_va, g_ui_phase), key);
  if (first_use) {
    ++g_target_users[key];
    ++g_surface_epoch;
  } else if (bound->second != key) {
    ++g_surface_epoch;
    // The header was rewritten (or the VA reused without Destroy reaching
    // us): the surface is a view of other EDRAM now.
    UnuseTarget(bound->second);
    bound->second = key;
    ++g_target_users[key];
  }

  auto &slot = g_targets[key];
  // The view's target covers every surface over it, and every tile while
  // tiling (SetTilingExtentLocked).
  uint32_t min_width = std::max(g_tiling_width, d3d::SurfaceWidth(desc->Size));
  uint32_t min_height = std::max(g_tiling_height, d3d::SurfaceHeight(desc->Size));
  if (slot && slot->texture) {
    // The surface bound now: its guest size (Targets::guest_width) and D3D
    // format (D24S8 or D24FS8 for a depth resolve).
    slot->size_word = desc->Size;
    slot->info_word = desc->SurfaceInfo;
    slot->format_word = desc->Format;
    if (slot->width >= min_width && slot->height >= min_height && slot->scale == scale)
      return slot.get();
    // A larger surface over the view, or a larger tiling: grow it, keeping
    // the size the others gave it (what it held is lost). (Another scale is
    // another target: TargetKey.)
    min_width = std::max(min_width, slot->width);
    min_height = std::max(min_height, slot->height);
    RetireTarget(*slot);
  } else if (!slot) {
    slot = std::make_unique<HostSurface>();
    slot->guest_va = surface_va;
  }
  ++g_surface_epoch;
  if (!BuildTarget(*slot, *desc, min_width, min_height, scale))
    return nullptr;
  // No defined content yet; D3D12 wants a new target discarded (or cleared)
  // before anything else uses it, and a resolve may read it before any draw.
  if (plume::RenderCommandList *cmd = Video::CommandListLocked()) {
    TransitionSurfaceLocked(slot.get(), slot->depth ? plume::RenderTextureLayout::DEPTH_WRITE
                                                    : plume::RenderTextureLayout::COLOR_WRITE);
    cmd->discardTexture(slot->texture.get());
  }
  return slot.get();
}

// Port 17 (rr6-nx 2026-11-02, rr6_depth_covers_colour): RB_SURFACE_INFO's pitch is the same for every target and a depth
// surface's own size is only D3D's bookkeeping, so the console draws a colour target over a smaller depth surface. A host
// framebuffer can't: Direct3D 12 cuts the draws to the depth's size, Vulkan calls it an invalid framebuffer, and Maxwell
// raises a "ZT width violation" GPU exception. The target grows once, as for a larger surface over it in
// GetHostSurfaceSlow, and keeps that size. What it held is lost: the game clears it next.
HostSurface *GrowDepthToColourLocked(u32 surface_va, HostSurface *depth, uint32_t width, uint32_t height) {
  const auto *desc = GuestPtr<const d3d::SurfaceDesc>(surface_va + sizeof(d3d::Resource));
  if (!desc || FindHostSurfaceLocked(surface_va) != depth)
    return depth;
  const uint32_t min_width = std::max(width, depth->width), min_height = std::max(height, depth->height);
  RGPU_INFO("Depth target {:08X}: {}x{} grown to {}x{}, the colour target over it (port 17)", surface_va, depth->width,
            depth->height, min_width, min_height);
  RetireTarget(*depth);
  ++g_surface_epoch;
  if (!BuildTarget(*depth, *desc, min_width, min_height, depth->scale))
    return nullptr;
  if (plume::RenderCommandList *cmd = Video::CommandListLocked()) {
    TransitionSurfaceLocked(depth, plume::RenderTextureLayout::DEPTH_WRITE);
    cmd->discardTexture(depth->texture.get());
  }
  return depth;
}

HostSurface *SurfaceByGenerationLocked(uint64_t generation) {
  for (const auto &[key, surface] : g_targets)
    if (surface && surface->texture && surface->generation == generation)
      return surface.get();
  return nullptr;
}

void SurfaceMemoryLocked(size_t &targets, uint64_t &bytes) {
  targets = 0;
  bytes = 0;
  for (const auto &[key, surface] : g_targets) {
    if (!surface || !surface->texture)
      continue;
    ++targets;
    const uint64_t texel = plume::RenderFormatSize(surface->format);
    bytes += uint64_t(surface->scale.Size(surface->width)) * surface->scale.Size(surface->height) *
             texel * surface->samples;
  }
}

void ReleaseHostSurfaceLocked(u32 surface_va) {
  // me2-nx-deko: the surface's target of each pass (me2_renut_ui_height_*).
  for (const bool ui_phase : {false, true}) {
    auto it = g_surface_keys.find(SurfaceSlotKey(surface_va, ui_phase));
    if (it == g_surface_keys.end())
      continue;
    const uint64_t key = it->second;
    g_surface_keys.erase(it);
    ++g_surface_epoch;
    UnuseTarget(key);
  }
}

uint32_t SurfaceSampleSlotLocked(HostSurface *surface) {
  if (!surface || !surface->texture)
    return kInvalidDescriptor;
  if (surface->sample_slot != UINT32_MAX)
    return surface->sample_slot;
  // The depth format views the depth plane.
  surface->sample_view = surface->texture->createTextureView(
      plume::RenderTextureViewDesc::Texture2D(surface->format));
  if (!surface->sample_view)
    return kInvalidDescriptor;
  const uint32_t slot = Video::AllocateTextureSlotLocked();
  if (slot == kInvalidDescriptor)
    return kInvalidDescriptor;
  Video::SetTextureSlotLocked(slot, surface->texture.get(), surface->sample_view.get());
  surface->sample_slot = slot;
  return slot;
}

// banjo-nx (2026-10-18): the bindless slot of a depth/stencil target's stencil view (read as uint by the depth
// resolve), or kInvalidDescriptor (no stencil, D3D12, or no view). Tried once a surface.
uint32_t SurfaceStencilSlotLocked(HostSurface *surface) {
  if (!surface || !surface->texture || !UsesVulkanBindings() || !plume::RenderFormatIsStencil(surface->format))
    return kInvalidDescriptor;
  if (surface->stencil_slot != UINT32_MAX)
    return surface->stencil_slot;
  surface->stencil_slot = kInvalidDescriptor;
  surface->stencil_view = surface->texture->createTextureView(
      plume::RenderTextureViewDesc::Texture2D(plume::RenderFormat::S8_UINT));
  if (!surface->stencil_view)
    return kInvalidDescriptor;
  const uint32_t slot = Video::AllocateTextureSlotLocked();
  if (slot == kInvalidDescriptor)
    return kInvalidDescriptor;
  Video::SetTextureSlotLocked(slot, surface->texture.get(), surface->stencil_view.get());
  surface->stencil_slot = slot;
  return slot;
}

void TransitionSurfaceLocked(HostSurface *surface, plume::RenderTextureLayout layout) {
  if (!surface || !surface->texture || surface->layout == layout)
    return;
  // banjo-nx (2026-10-19, banjo_deko3d_barrier_lean): from one read layout to another: no barrier (textures.cpp).
  if (IsDeko3D() && banjo::renut_gpu::Deko3DBarrierLeanOn() && ReadOnlyLayout(surface->layout) &&
      ReadOnlyLayout(layout)) {
    surface->layout = layout;
    return;
  }
  plume::RenderCommandList *cmd = Video::CommandListLocked();
  if (!cmd)
    return;
  // Ultimate base port 587 (ds2-nx 4a53af4, ds2_depth_write_after_read_idle): read before the barrier is recorded,
  // whose layout change does not say it was a read.
  const bool depth_write_after_read = IsDeko3D() && layout == plume::RenderTextureLayout::DEPTH_WRITE &&
                                      ReadOnlyLayout(surface->layout) &&
                                      banjo::renut_gpu::DepthWriteAfterReadIdleOn();
  // ME3 (2026-12-12, port 10, me3_deko3d_copy_wait): leaving a copy layout waits for the copy engine (textures.cpp).
  const bool from_copy = IsDeko3D() && Deko3DCopyWaitOn() && IsCopyLayout(surface->layout);
  cmd->barriers(IsCopyLayout(layout) || from_copy
                    ? plume::RenderBarrierStage::COPY
                    : plume::RenderBarrierStage::GRAPHICS,
                plume::RenderTextureBarrier(surface->texture.get(), layout));
  // Port 587 (ds2-nx 4a53af4, 2026-11-22): a depth target that was read (a depth resolve sampled it) and is written
  // next (a clear, a draw) waits for the GPU to be idle of primitives, not for the fragments only (the layout's barrier,
  // DkBarrier_Fragments). With the fragments only, the clear that followed each face of ds2-nx's shadow cube reached
  // the depth before the resolve had read all of it: rows of the shadow atlas got the cleared depth. A COMPUTE-stage
  // barrier with no resources is a DkBarrier_Primitives in plume's deko3d back end (merged with the one above when
  // banjo_deko3d_barrier_merge is on). The DepthImage hand-over's transition is not covered (as in ds2-nx).
  if (depth_write_after_read)
    cmd->barriers(plume::RenderBarrierStage::COMPUTE, static_cast<const plume::RenderBufferBarrier *>(nullptr), 0u);
  surface->layout = layout;
}

void SwapDepthImageLocked(HostSurface &surface, DepthImage &image) {
  ++g_surface_epoch;
  std::swap(surface.texture, image.texture);
  std::swap(surface.layout, image.layout);
  std::swap(surface.generation, image.generation);
  std::swap(surface.sample_view, image.sample_view);
  std::swap(surface.sample_slot, image.sample_slot);
  std::swap(surface.stencil_view, image.stencil_view);
  std::swap(surface.stencil_slot, image.stencil_slot);
  std::swap(surface.handover_views, image.views);
  image.host_width = surface.scale.Size(surface.width);
  image.host_height = surface.scale.Size(surface.height);
  image.format = surface.format;
  image.samples = surface.samples;
  image.format_word = surface.format_word;
}

bool MakeDepthImageLocked(const HostSurface &surface, DepthImage &image) {
  plume::RenderDevice *device = Video::Device();
  const uint32_t w = surface.scale.Size(surface.width), h = surface.scale.Size(surface.height);
  // me2-nx-deko (2026-11-06, me2_renut_color_handover): a colour target's image as BuildTarget makes it.
  image.texture = device->createTexture(
      surface.depth
          ? plume::RenderTextureDesc::DepthTarget(w, h, surface.format, plume::RenderMultisampling(surface.samples))
          : plume::RenderTextureDesc::ColorTarget(w, h, surface.format, plume::RenderMultisampling(surface.samples)));
  if (!TextureCreated(image.texture.get())) {
    image.texture.reset();
    ReportDeviceLost(device);
    return false;
  }
  image.texture->setName(surface.depth ? "renut depth surface (hand-over)" : "renut color surface (hand-over)");
  image.layout = plume::RenderTextureLayout::UNKNOWN;
  image.generation = g_next_generation++;
  image.host_width = w;
  image.host_height = h;
  image.format = surface.format;
  image.samples = surface.samples;
  image.format_word = surface.format_word;
  return true;
}

void RetireDepthImageLocked(DepthImage &image) {
  // The framebuffers a surface made over this image (cached by its generation).
  // me2-nx-deko (2026-11-06, me2_renut_color_handover): or as a colour attachment (generations are unique).
  const auto uses = [&image](const FramebufferKey &key) {
    if (key.depth && key.depth_generation == image.generation)
      return true;
    for (uint32_t c = 0; c < d3d::kMaxRenderTargets; ++c)
      if (key.colors[c] && key.color_generations[c] == image.generation)
        return true;
    return false;
  };
  for (size_t i = 0; i < g_framebuffers.size();) {
    if (uses(g_framebuffers[i].key)) {
      Video::RetireLocked(std::move(g_framebuffers[i].framebuffer));
      g_framebuffers[i] = std::move(g_framebuffers.back());
      g_framebuffers.pop_back();
      ++g_framebuffer_epoch;
    } else {
      ++i;
    }
  }
  FreeDepthViews(image.views);
  if (image.sample_slot != UINT32_MAX && image.sample_slot != kInvalidDescriptor)
    Video::FreeTextureSlotLocked(image.sample_slot);
  image.sample_slot = UINT32_MAX;
  Video::RetireLocked(std::move(image.sample_view));
  if (image.stencil_slot != UINT32_MAX && image.stencil_slot != kInvalidDescriptor)
    Video::FreeTextureSlotLocked(image.stencil_slot);
  image.stencil_slot = UINT32_MAX;
  Video::RetireLocked(std::move(image.stencil_view));
  Video::RetireLocked(std::move(image.texture));
}

void TransitionDepthImageLocked(DepthImage &image, plume::RenderTextureLayout layout) {
  if (!image.texture || image.layout == layout)
    return;
  if (IsDeko3D() && banjo::renut_gpu::Deko3DBarrierLeanOn() && ReadOnlyLayout(image.layout) && ReadOnlyLayout(layout)) {
    image.layout = layout;
    return;
  }
  plume::RenderCommandList *cmd = Video::CommandListLocked();
  if (!cmd)
    return;
  cmd->barriers(plume::RenderBarrierStage::GRAPHICS, plume::RenderTextureBarrier(image.texture.get(), layout));
  image.layout = layout;
}

uint32_t DepthImageViewSlotLocked(plume::RenderTexture *texture, plume::RenderFormat format,
                                  std::vector<DepthImage::View> &views, const plume::RenderComponentMapping &mapping) {
  if (!texture)
    return kInvalidDescriptor;
  for (const DepthImage::View &v : views) {
    if (v.mapping.r == mapping.r && v.mapping.g == mapping.g && v.mapping.b == mapping.b && v.mapping.a == mapping.a)
      return v.slot;
  }
  // The depth format views the depth plane (deko3d samples it in the red channel), with the destination's mapping.
  plume::RenderTextureViewDesc desc = plume::RenderTextureViewDesc::Texture2D(format);
  desc.componentMapping = mapping;
  DepthImage::View v;
  v.mapping = mapping;
  v.view = texture->createTextureView(desc);
  if (!v.view)
    return kInvalidDescriptor;
  v.slot = Video::AllocateTextureSlotLocked();
  if (v.slot == kInvalidDescriptor) {
    Video::RetireLocked(std::move(v.view));
    return kInvalidDescriptor;
  }
  Video::SetTextureSlotLocked(v.slot, texture, v.view.get());
  views.push_back(std::move(v));
  return views.back().slot;
}

plume::RenderFramebuffer *GetFramebufferLocked(HostSurface *const *colors, uint32_t color_count,
                                               HostSurface *depth) {
  FramebufferKey key;
  for (uint32_t i = 0; i < color_count && i < d3d::kMaxRenderTargets; ++i) {
    key.colors[i] = colors[i];
    key.color_generations[i] = colors[i] ? colors[i]->generation : 0;
  }
  key.depth = depth;
  key.depth_generation = depth ? depth->generation : 0;
  // banjo-nx (2026-10-19, render-thread proposal 8): the recent ones first, the found one moved to the front.
  for (uint32_t i = 0; i < 4; ++i) {
    RecentFramebuffer &r = g_recent_framebuffers[i];
    if (r.epoch == g_framebuffer_epoch && r.framebuffer && r.key == key) {
      plume::RenderFramebuffer *found = r.framebuffer;
      if (i) {
        const RecentFramebuffer hit = r;
        for (uint32_t j = i; j > 0; --j)
          g_recent_framebuffers[j] = g_recent_framebuffers[j - 1];
        g_recent_framebuffers[0] = hit;
      }
      return found;
    }
  }
  auto remember = [&key](plume::RenderFramebuffer *framebuffer) {
    for (uint32_t j = 3; j > 0; --j)
      g_recent_framebuffers[j] = g_recent_framebuffers[j - 1];
    g_recent_framebuffers[0] = {key, framebuffer, g_framebuffer_epoch};
    return framebuffer;
  };
  for (auto &cached : g_framebuffers) {
    if (cached.key == key)
      return remember(cached.framebuffer.get());
  }

  const plume::RenderTexture *attachments[d3d::kMaxRenderTargets] = {};
  uint32_t count = 0;
  for (uint32_t i = 0; i < color_count && i < d3d::kMaxRenderTargets; ++i) {
    if (!colors[i] || !colors[i]->texture)
      break;  // host framebuffers need contiguous color attachments
    attachments[count++] = colors[i]->texture.get();
  }
  plume::RenderFramebufferDesc desc(attachments, count,
                                    depth && depth->texture ? depth->texture.get() : nullptr);
  auto framebuffer = Video::Device()->createFramebuffer(desc);
  if (!framebuffer) {
    RGPU_ERROR("Framebuffer creation failed ({} color targets, depth {})", count, depth != nullptr);
    return nullptr;
  }
  g_framebuffers.push_back({key, std::move(framebuffer)});
  return remember(g_framebuffers.back().framebuffer.get());
}

} // namespace renut::gpu
