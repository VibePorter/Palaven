/**
 * @file    gpu/render/draw.cpp
 */
#include "renut_engine/gpu/render/draw.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <atomic>
#include <bit>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <cstdlib>
#include <vector>

#include <plume_render_interface.h>

#include <fmt/format.h>
#include <xxhash.h>

#include <rex/memory/utils.h>
#include <rex/system/xmemory.h>

#include "renut_engine/gpu/backend/backend.h"
#include "renut_engine/gpu/backend/gpu_profile.h"
#include "renut_engine/gpu/guest/command_buffers.h"
#include "renut_engine/gpu/d3d/d3d.h"
#include "renut_engine/gpu/render/card_blocks.h"  // ME3 (2026-12-24)
#include "renut_engine/gpu/render/format.h"
#include "renut_engine/gpu/render/resolve_conversion.h"
#include "renut_engine/gpu/render/tile_rules.h"  // port 546
#include "renut_engine/gpu/guest/guest_memory.h"
#include "renut_engine/gpu/sa2_line_compare.h"
#include "renut_engine/gpu/guest/guest_records.h"
#include "renut_engine/gpu/log.h"
#include "renut_engine/gpu/render/pipeline.h"
#include "renut_engine/gpu/guest/resources.h"
#include "renut_engine/gpu/render/shader_library.h"  // banjo-nx: ShaderBoolSpecMask
#include "renut_engine/gpu/render/surfaces.h"
#include "renut_engine/gpu/render/textures.h"
#include "renut_engine/gpu/render/vertex_format.h"
#include "renut_engine/gpu/backend/video_internal.h"
#include "renut_engine/gpu/banjo_renut_tuning.h"
#if defined(PLUME_DEKO3D)
#include <plume_deko3d.h>  // banjo-nx (2026-10-17): Deko3DBindMemExport
#endif
#include "renut_engine/gpu/banjo_renut_record.h"  // banjo-nx (package 28b)
#include <rex/cvar.h>
#include <rex/latched_switch.h>  // ME3 (2026-12-13, port 37)

// banjo-nx (2026-10-17, a diagnostic for the deko3d renderer's missing river water): draws that read memexport results
// as vertices take them through the CPU path (wait for the export, read it back) instead of stream_convert_cs.
// me2-nx-deko (2026-11-01, run 6 GPU profile: the final pass's FSR 1 EASU upscale took ~4.2 ms of 22 ms a frame at
// 614 MHz, 853x480 -> 1280x720; it was booked as "draws 1280x720 color" because binding the target relabelled it):
// the upscale of me2_renut_ui_tonemap_low's path, 0 = FSR 1 EASU, 1 = bilinear (the present shader). With
// me2_renut_ui_upscale_ab_s > 0 the two alternate every that many seconds, for a GPU-time and picture A/B in one run
// ("final pass EASU" / "final pass bilinear" in the GPU profile, a "[me2-ui]" line at each switch).
// 2026-11-01: default bilinear (run 8 A/B: 2.9 ms of GPU a frame saved, fewer late frames; the user found the
// difference barely noticeable on the console).
REXCVAR_DEFINE_INT32(me2_renut_ui_upscale, 1, "ME2/Renderer",
                     "Final pass upscale with me2_renut_ui_tonemap_low: 0 = FSR 1 EASU, 1 = bilinear")
    .range(0, 1)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(me2_renut_ui_upscale_ab_s, 0, "ME2/Renderer",
                     "A/B: alternate me2_renut_ui_upscale with the other upscale every this many seconds; 0 = off")
    .range(0, 3600)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// Port 546 (fnxf_xiii-2, 2026-11-10; hardened): a one-tile draw with the viewport transform off.
// Ports 19 and 07 (the zero stream in BindStreams; CullBothSkipLocked).
REXCVAR_DEFINE_BOOL(renut_missing_input_w1, true, "Renut",
                    "A vertex shader input the declaration does not provide reads (0, 0, 0, 1), D3D's default for a "
                    "missing element (port 19). false: (0, 0, 0, 0), as before")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// ME3 (2026-12-23): UE3's null colour stream (BindStreams).
REXCVAR_DEFINE_BOOL(me3_renut_one_vertex_streams, false, "ME3/Renderer",
                    "A vertex stream whose buffer holds one vertex (UE3's null colour buffer, one white colour set with "
                    "stride 0) gives that vertex to every index. false: the vertices after the first read whatever "
                    "follows the upload (flickering rocks in London)");
// ME3 (2026-12-24, A/B 276): PagesClean 16 pages at a time (render/card_blocks.h).
REXCVAR_DEFINE_BOOL(me3_card_blocks, false, "ME3/Renderer",
                    "The store cards of a cached copy's pages (banjo_renut_store_cards) are read 16 pages at a time, with "
                    "one written-at interval for 16 pages in front of the pages' own. The same answers. Off: page by page")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_card_blocks_check, false, "ME3/Renderer",
                    "Check: every answer of me3_card_blocks held against the page by page one ([card-blocks] lines), and "
                    "every texture me3_zero_level_cards would not read is read all the same ([levels]). Slow")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// ME3 (2026-12-12, ultimate base port 106): the 7e3 clamp (render/pipeline.h kKeyClamp7e3Mask).
REXCVAR_DEFINE_BOOL(me3_renut_clamp_7e3, true, "ME3/Renderer",
                    "A pixel shader drawing into a 7e3 target (EDRAM format 3 or 12, exponent bias 0) has its output "
                    "clamped to the 7e3 range as the Xenos stores it: NaN to 0, colour 0..31.875, alpha 0..1 "
                    "(dishonored-nx: negative light passes made black walls, highlights washed the frame out). false: "
                    "the output as the shader computes it, kept by the 16-bit float host target")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_renut_fetch_lead_bytes, true, "ME3/Renderer",
                    "A vertex fetch buffer is copied with the 256 bytes of guest memory before it and its slot moved "
                    "past them, so a fetch at a small negative index reads what the console reads (port 406, Fable 2 "
                    "NX's particle trails). false: the buffer alone, as before")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// ME3 (2026-12-13, port 37; the base's sasrt_renut_texture_memo_fetch_only / _verify): FillTextures' memo for slots
// bound by their fetch constant alone (me3_renut_headerless_textures: the Bink planes, the post-process resolves).
REXCVAR_DEFINE_BOOL(me3_renut_texture_memo_fetch_only, true, "ME3/Renderer",
                    "A texture slot bound by its fetch constant alone (no texture object: me3_renut_headerless_textures) "
                    "is answered by the texture memo, keyed by its fetch words, instead of a bind at every draw (and "
                    "the chain's texture reuse takes it). Same words (the verify switch below). false: every such slot "
                    "bound at every draw, as before")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_renut_texture_memo_fetch_only_verify, false, "ME3/Diagnostics",
                    "Diagnostics (me3_renut_texture_memo_fetch_only): every memo answer for a slot without a texture "
                    "object is bound again and its words compared; the counts are logged every 262,144 answers and the "
                    "first differences in full")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_renut_clear_split_small_depth, true, "ME3/Renderer",
                    "A clear whose depth target is smaller than its colour target is made one target at a time (a "
                    "framebuffer cannot be larger than an attachment: Vulkan lost the device; port 465, from rr6-nx). "
                    "false: one framebuffer, as before")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(renut_skip_cull_both, true, "Renut",
                    "A triangle draw culling both faces (PA_SU_SC_MODE_CNTL bits 0 and 1) that exports no memory is "
                    "left out, as the console draws nothing for it (port 07). false: drawn with no culling, as before")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(renut_resolve_clears_both, true, "Renut",
                    "A resolve's clear flags clear the device's other target too (the depth after a colour resolve, "
                    "render target 0 after a depth one), as D3D's Resolve does (port 05). false: only the resolved "
                    "surface, as before")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(renut_depth_covers_colour, true, "Renut",
                    "A depth target smaller than the colour target drawn over it grows to the colour's size (what it "
                    "held is lost; the game clears it next), as the console's shared pitch allows (port 17). false: "
                    "left smaller, as before (D3D12 cuts the draws, Maxwell raises a ZT width violation)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(renut_tile_window_coords, true, "Renut",
                    "Renut's renderer, predicated tiling: a draw predicated to one tile with the viewport transform off "
                    "(PA_CL_VTE_CNTL's scale and offset bits all 0) keeps its positions as screen coordinates: they are "
                    "window coordinates, which the GPU's per-tile window offset already places. Off: moved by its tile's "
                    "corner as a tile-local draw (FF XIII-2's post passes showed the left half of the picture twice)");
REXCVAR_DEFINE_BOOL(banjo_renut_diag_no_stream_convert, false, "Banjo/Renut",
                    "Diagnostic: exported streams reach their draws through the CPU (no stream_convert_cs)");
// banjo-nx (2026-10-17, a diagnostic for the depth of field that banjo_gpu_blend_skip breaks): pixel shaders (their
// 16-digit hashes, comma separated) left out of the blend skip.
REXCVAR_DEFINE_STRING(banjo_renut_diag_stream_dump_vs, "", "Banjo/Renut",
                      "Diagnostic: log the vertex streams of draws with this vertex shader (hex hash): guest and "
                      "converted words of the first vertices ([streamdump], first 16 binds)");
REXCVAR_DEFINE_INT32(banjo_renut_diag_draw_log_s, 0, "Banjo/Renut",
                     "Diagnostic: this many seconds after the first draw, log every draw of the next two frames "
                     "([drawlog]: shaders, counts, target, state; 0 = off)");
REXCVAR_DEFINE_INT32(mgr_renut_diag_raster_override, 0, "MGR/Diagnostics",
                    "Diagnostic only: 1 no depth, 2 no culling, 4 no stencil, 8 skip prepasses, 16 clear depth before colour, 32 colour depth func always, 64 depth-only func always")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_STRING(banjo_renut_diag_blend_skip_exclude, "", "Banjo/Renut",
                      "Diagnostic: pixel shader hashes (hex, comma separated) banjo_gpu_blend_skip leaves alone");
// ME2 (2026-11-12, backported from the Dunwall port / sa2-nx 2026-10-28 / naruto-nx 7509546): see ClearTargets.
REXCVAR_DEFINE_BOOL(sa2_renut_clear_repeat, true, "SA2/Renderer",
                    "Renut's renderer: a whole clear of a target that holds exactly that clear already (its last whole "
                    "clear had the same values, and nothing has drawn into it, written its EDRAM through another view "
                    "or replaced its image since) is not sent to the GPU. The same pixels. Off: every clear sent")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me2_renut_msaa4x_downsample, true, "ME2/Renderer",
                    "Resolve a 4x view of EDRAM that nothing drew to from the single-sample view over the same memory, "
                    "2x2 averaged, as the Xbox 360 does (ME2's half-size scene for the depth of field)");
REXCVAR_DEFINE_BOOL(me2_renut_edram_7e3_alias, true, "ME2/Renderer",
                    "Carry what the game writes through a 2_10_10_10 view of EDRAM into the 2_10_10_10_FLOAT (7e3) "
                    "view over the same memory (UE3 restores its HDR scene that way after each shadowed light)");
REXCVAR_DEFINE_BOOL(me2_renut_msaa_viewport_fix, true, "ME2/Renderer",
                    "Undo the Xbox 360 Direct3D's quarter-pixel viewport shift of 2x MSAA targets, so the game's 2x "
                    "scene and its 1x lighting passes rasterise at the same positions (half-black faces)");
REXCVAR_DEFINE_BOOL(me2_renut_depth_resolve_average, true, "ME2/Renderer",
                    "Resolve a multisampled depth target to the mean of its samples (the pixel centre's depth) "
                    "instead of sample 0: ME2 lights its 2x scene in 1x against that depth (half-black faces)");
// ME2 (2026-11-12, backported from the Dunwall port, where the cvar was born with this name: the rats, 3-11 fps):
// UE3's polygon offsets change with distance (shadow depths, decals: 6e-6, 1.6e-5, 1.9e-5, 2.1e-5, 3.1e-5 ...), and each
// value in the pipeline key made a pipeline of its own: hundreds of new pipelines every 10 s for as long as the scene
// lasted, each one built on the render thread and a pipeline list record written to the SD card. On deko3d the offset is
// dynamic state instead (dkCmdBufSetDepthBias before the draw): one pipeline for every value (key.reserved bit 2,
// kKeyDynamicBias).
REXCVAR_DEFINE_BOOL(me2_renut_poly_offset_dynamic, true, "ME2/Renderer",
                    "deko3d: the game's polygon offset is set per draw (dynamic depth bias), not part of the pipeline: "
                    "no new pipeline for every offset value")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me2_renut_poly_offset, true, "ME2/Renderer",
                    "Apply the game's polygon offset (depth bias, slope-scaled depth bias) to draws: UE3's shadow "
                    "depths need it");
REXCVAR_DEFINE_BOOL(me2_renut_resolve_exp_bias, true, "ME2/Renderer",
                    "Resolves apply their exponent bias (D3DRESOLVE Flags bits 26-31; UE3's HDR scene resolves use -3)");
// ME2 (2026-11-14, from the Dunwall port; Dunwall: the background black instead of blurred when a sword hits
// the player): 16_16 / 16_16_16_16 (fixed point) targets hold -32...32 on the Xenos; Renut keeps them in SNORM images
// (-1...1) and applied a resolve's exponent bias alone (Dunwall's -5 gave 1/32 a resolve). The resolve now takes the
// target's -32...32 range first: 5 is added to the bias, as the SDK's emulated renderer does (sdk/src/graphics/util/
// draw.cpp GetResolveInfo). "[resolve-range]" logs the first few such resolves.
REXCVAR_DEFINE_BOOL(me2_renut_fixed16_resolve_range, true, "ME2/Renderer",
                    "Resolves of 16_16 / 16_16_16_16 (fixed point) targets take the target's -32...32 range: 5 is "
                    "added to the exponent bias. Off = the bias alone (as before 2026-11-14)");
REXCVAR_DEFINE_BOOL(me2_renut_resolve_fuse_exp_bias, true, "ME2/Renderer",
                    "Apply exponent bias during compatible single-sample deko3d color resolves, avoiding the "
                    "scratch copy and second draw. Off restores separate passes")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// me2-nx-deko (2026-10-25, the white frame): which pass makes it, by leaving passes out.
// me2-nx-deko (2026-10-25, the user's call): UE3 scales a lens flare by its source's occlusion query, which Renut
// answers "visible" (it has no occlusion queries; me2_hooks.cpp), so the flares shone through whatever hid their lights
// (a white ellipse through a character's head). Their four pixel shaders (matched in capture 6035: the core and its
// ghosts, two halos, the blue streak) are left out unless this is on.
// ME3 (2026-12-13, occlusion queries port): the four hashes (where skip_ps is built, below) are ME2's shaders; ME3's
// flare shaders hash differently, so ME3's flares are always drawn, scaled by the real counts of
// me3_src/me3_occlusion_queries.cpp. The list is left as it is.
REXCVAR_DEFINE_BOOL(me2_renut_color_handover, false, "ME2/Renderer",
                    "Colour hand-over: a resolve of a whole single-sample colour target into a texture of its size and "
                    "format (no exponent bias, one level) is not copied; the texture samples the target's image until "
                    "the target is written, and a whole clear of the target gives the texture that image outright (no "
                    "copy at all). Any other write draws the copy first ('[color-handover]' lines every 10 s; A/B kind "
                    "color_handover)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me2_renut_gpu_profile_quads, true, "ME2/Diagnostics",
                    "With renut_gpu_profile: draws of at most 6 vertices (full-screen passes) get their own kind in the "
                    "GPU profile by pixel shader ('quads ...'); only the frames the profile times are affected")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me2_renut_lens_flares, false, "ME2/Renderer",
                    "Draw the lens flares (always at full strength: the light's occlusion is not known)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_STRING(me2_renut_diag_skip_ps, "", "ME2/Diagnostics",
                      "Diagnostic: draws with these pixel shaders (16-digit hex hashes, comma separated) are not drawn");

// sa2-nx (2026-10-20): see DrawStateLocked.
REXCVAR_DEFINE_BOOL(sa2_renut_chain_reuse, true, "SA2/Renderer",
                    "Renut's renderer (with sa2_renut_snapshot_deltas): a draw of the delta chain takes the previous "
                    "draw's pipeline key when nothing the key is made from changed (the device's render state chunks, "
                    "the shaders, the declaration, the targets, the primitive) instead of making it again")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(sa2_renut_chain_reuse_verify, false, "SA2/Renderer",
                    "Tests (sa2_renut_chain_reuse): the key is made anyway and compared with the one taken; a "
                    "difference is logged and the made one used")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// ME2 (2026-10-28): Umbra's query boxes (~4,500 a frame in busy places, me2_occlusion_umbra_defer replays them on the
// render thread) are chain draws whose device is the previous draw's: only the box's own vertices and its query differ.
// Such a draw (no float constant and no device chunk changed, the same command list, pipeline, framebuffer, surfaces
// and textures' epochs; no memexport, vertex fetch by address, tessellation or points) records only its geometry, the
// query and the draw: the shaders, constants, textures, viewport, key and pipeline stay bound from the previous draw.
REXCVAR_DEFINE_BOOL(me2_renut_repeat_draws, false, "ME2/Renderer",
                    "Renut's renderer: a chain draw on the same device as the previous draw (Umbra's query boxes) "
                    "binds only its geometry and draws, keeping the rest of the previous draw's state")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// ME2 (2026-11-12, from the Dunwall port's dh_renut_draw_fastpath, after naruto-nx 7509546): see DrawFastPathState.
REXCVAR_DEFINE_BOOL(me2_renut_draw_fastpath, true, "ME2/Renderer",
                    "deko3d: a chain draw whose device changed only in its vertex streams, index buffer, vertex fetch "
                    "constants and declaration chunks (their other bytes the same) binds only its geometry, pushes its "
                    "float constants and draws on the previous draw's state. Off: the full path for every draw")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(sa2_renut_inline_line_compare, true, "SA2/Renderer",
                    "Renut's renderer on deko3d: the pushed shared constants' 64-byte lines are compared with what the "
                    "GPU holds by inline loads instead of a memcmp call per line (21 a draw). Off: memcmp")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(sa2_renut_stream_mask, true, "SA2/Renderer",
                    "Renut's renderer: a draw's vertex streams are walked by the layout's mask of used streams instead "
                    "of a check of all 16")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// ME2 (2026-10-27, console stacks on the Normandy: BindStreams 23 % of the render thread): banjo_renut_exact_streams
// hashed every cached vertex / index copy whole at its first use after every kick, 1.9 GB per 10 s (~16 MB a frame, ~10
// kicks a frame) with not one stale copy caught. A copy found unchanged by full checks in 8 frames is then proven by 16
// sampled 64-byte lines spread over its range (1 KB) at each kick, and checked whole again every 16 frames and whenever
// the lines differ. A rewrite of the whole buffer or memory reused for another mesh changes the lines at once; a rewrite
// of a part between the lines draws from the old copy for at most 16 frames. false = every check whole, as before.
REXCVAR_DEFINE_BOOL(me2_renut_sparse_checks, true, "ME2/Renderer",
                    "Cached vertex / index copies trusted after 8 frames unchanged are checked at each kick by 16 "
                    "sampled lines (1 KB) instead of whole, and whole every 16 frames or when the lines differ")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// ME2 (2026-10-28): how often a trusted copy is still hashed whole. Console log (Omega, 02:26): ~1.5 GB per 300 frames
// proven by the sampled lines, 0 line mismatches; the content hashes were ~14 % of Renut's render thread. Larger = less
// hashing; a rewrite of only the parts between the sampled lines then draws from the old copy for up to this many frames.
REXCVAR_DEFINE_INT32(me2_renut_sparse_full_frames, 16, "ME2/Renderer",
                     "me2_renut_sparse_checks: a trusted copy is hashed whole once every this many frames")
    .range(4, 256)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(sa2_renut_texture_defaults_copy, true, "SA2/Renderer",
                    "Renut's renderer: a draw's default texture and sampler words are one copy of a block made once")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(sa2_renut_fetch_slots_skip, true, "SA2/Renderer",
                    "Renut's renderer on deko3d: a draw without vertex fetches skips the compare of the shared "
                    "constants' fetch slots when the last push had none either (both zero)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(sa2_renut_fetch_data_unread, true, "SA2/Renderer",
                    "Renut's renderer on deko3d: a draw whose shaders fetch nothing by address gets fetch data address "
                    "and size 0 (they never read them) instead of a new allocation's, and no fetch binding")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(sa2_renut_shared_partial_clear, true, "SA2/Renderer",
                    "Renut's renderer: a draw's shared constants are zeroed from the booleans on (848 of 1,360 bytes); "
                    "the texture and sampler words before them are all written by FillTextures. Off: all zeroed")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(sa2_renut_lean_diagnostics, true, "SA2/Renderer",
                    "Renut's renderer: the per-draw counts only the 10 s log lines read (the draw kinds, the fetch "
                    "alignment census) are kept only while those lines are logged (log_level info or lower), and the "
                    "draw and stream dumps' checks are made once instead of a call per draw")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DECLARE(bool, me3_instancing_base);  // ME3 (2026-12-22): backend/queued.cpp
REXCVAR_DECLARE(bool, sa2_renut_neon_compare);  // sa2-nx (2026-10-20): backend/queued.cpp

namespace renut::gpu {
static u32 g_diagnostic_scene_depth = 0;
u32 DiagnosticSceneDepthTextureLocked() { return g_diagnostic_scene_depth; }

ChainHint g_chain_hint;  // sa2-nx (2026-10-20): draw.h
void ForgetRepeatLocked();  // ME2 (2026-10-28, me2_renut_repeat_draws): before DrawStateLocked

namespace {

// sa2_renut_clear_repeat: once, and the count of clears not sent (render thread), logged every 3,000.
bool ClearRepeatOn() {
  static const bool on = REXCVAR_GET(sa2_renut_clear_repeat);
  return on;
}
void CountRepeatedClear() {
  static uint64_t count = 0;
  if (++count % 3000 == 1)
    RGPU_INFO("[renut] clears of a target that held that clear already, not sent: {} (sa2_renut_clear_repeat)", count);
}

// sa2-nx (2026-10-20, sa2_renut_lean_diagnostics): whether the per-draw diagnostic counts are kept (their lines are
// logged), once.
bool DiagCountsOn() {
  static const bool on = [] {
    if (!REXCVAR_GET(sa2_renut_lean_diagnostics))
      return true;
    auto *logger = ::rex::GetLoggerRaw(::rex::log::core());
    return logger && logger->should_log(spdlog::level::info);
  }();
  return on;
}

// banjo_renut_diag_blend_skip_exclude: the pixel shader's hash is in the list (read once).
bool BlendSkipExcluded(const void *pixel_shader) {
  static const std::unordered_set<uint64_t> excluded = [] {
    std::unordered_set<uint64_t> set;
    const std::string list = REXCVAR_GET(banjo_renut_diag_blend_skip_exclude);
    size_t at = 0;
    while (at < list.size()) {
      const size_t comma = list.find(',', at);
      const std::string item = list.substr(at, comma == std::string::npos ? std::string::npos : comma - at);
      if (!item.empty())
        set.insert(std::strtoull(item.c_str(), nullptr, 16));
      if (comma == std::string::npos)
        break;
      at = comma + 1;
    }
    return set;
  }();
  const auto *entry = static_cast<const ShaderCacheEntry *>(pixel_shader);
  return entry && !excluded.empty() && excluded.count(entry->hash);
}

constexpr u32 kMaxDrawVertices = 1u << 21;
constexpr u32 kMaxDrawIndices = 1u << 22;
constexpr u32 kMaxFetchCopyBytes = 32u << 20;
constexpr u32 kUpEndian = 2;  // Begin*Vertices fetch constants use 8in32

// Xenos primitive types (D3DPRIMITIVETYPE).
enum Primitive : u32 {
  kPointList = 1,
  kLineList = 2,
  kLineStrip = 3,
  kTriangleList = 4,
  kTriangleFan = 5,
  kTriangleStrip = 6,
  kRectangleList = 8,
  kLineLoop = 12,
  kQuadList = 13,
  kTrianglePatch = 17,  // tessellated draws only
  kQuadPatch = 18,
};

// SharedConstants as shader_common.h lays it out for RENUT_RECOMP (both the
// SPIR-V raw loads and the DXIL cbuffer packoffsets).
struct SharedConstants {
  u32 texture_indices[3][32];  // 0: [2D, 3D, cube][fetch constant]
  u32 sampler_indices[32];     // 384
  u32 booleans[8];             // 512: VS bools 0-127, PS bools 128-255
  // 544 / 568: screen-space draws (screen_space): what the Xenos viewport
  // transform left of scale and offset, per axis, in pixels (see
  // ComputeViewport).
  float screen_offset[2];      // 544
  float alpha_threshold;       // 552
  u32 alpha_test_func;         // 556: CompareFunction, 7 (always) when disabled
  uint64_t vertex_fetch_data;  // 560: device address of this draw's fetch copies (SPIR-V)
  float screen_scale[2];       // 568
  u32 vertex_fetch_slots[96];  // 576: per fetch index, copy offset | endian
  uint64_t memexport_address;  // 960: device address of the export buffer (SPIR-V)
  // 968: 1 when the vertex shader's positions are in pixels (the viewport
  // transform off) and it maps them to clip space itself; 0 when the host
  // viewport does it.
  u32 screen_space;
  // 972, banjo-nx (package 27; was padding): the byte size of the fetch data from vertex_fetch_data, the bound of
  // vfetchMemoryClamped (shader_common.h): the predicated-block pass runs bone fetches unconditionally in that form.
  u32 vertex_fetch_bytes;
  // 976: memexport windows: guest byte address, size, byte offset in the
  // export buffer. None yet, so memExport stores nothing.
  u32 memexport_streams[4][4];
  // 1040: tessellated draws: patch kind (0 none, 1 triangles, 2 quads),
  // segments per edge, first patch index; other draws: [3] what the host vertex
  // ID lacks of the guest vertex index (renutVertexRegisters).
  u32 tessellation[4];
  // 1056: per vertex input the shader reads with vfetchBound, its element as the
  // bound declaration describes it: stream fetch index, offset and stride in
  // dwords, D3DDECLTYPE (see DescribeBoundFetches).
  u32 bound_fetch[16][4];
  // 1312: point sprites (point_sprite_gs.hlsl): the render state's point width
  // and height, minimum and maximum size, in pixels (PA_SU_POINT_SIZE holds
  // half the size in 12.4 fixed point, PA_SU_POINT_MINMAX the size).
  float point_state[4];
  // 1328: the size in guest pixels of what clip space spans (the host
  // viewport, which is 'resolution_scale' times that), and padding.
  float viewport_size[2];
  float resolution_scale;  // 1336: of the render targets (ResolutionScale)
  // 1340, banjo-nx: FLT_MAX, the Xenos clamps' bound the SPIR-V shaders read here (shader_common.h; was padding).
  float flt_max;
  // 1344 (Renut upstream 574b488, Beta-Nut 4: "fixed an issue where jinjo bingo would show a black square instead of
  // the silhouette"; banjo-nx 2026-10-19): in guest pixels, what the pixel position is relative to: a draw predicated
  // to one tile has the tile's corner (ViewportState::pixel_origin).
  float pixel_origin[2];
  float pad_1352[2];
};
static_assert(offsetof(SharedConstants, sampler_indices) == 384);
static_assert(offsetof(SharedConstants, booleans) == 512);
static_assert(offsetof(SharedConstants, screen_offset) == 544);
static_assert(offsetof(SharedConstants, screen_scale) == 568);
static_assert(offsetof(SharedConstants, screen_space) == 968);
static_assert(offsetof(SharedConstants, alpha_test_func) == 556);
static_assert(offsetof(SharedConstants, vertex_fetch_data) == 560);
static_assert(offsetof(SharedConstants, vertex_fetch_slots) == 576);
static_assert(offsetof(SharedConstants, memexport_address) == 960);
static_assert(offsetof(SharedConstants, memexport_streams) == 976);
static_assert(offsetof(SharedConstants, tessellation) == 1040);
static_assert(offsetof(SharedConstants, bound_fetch) == 1056);
static_assert(offsetof(SharedConstants, point_state) == 1312);
static_assert(offsetof(SharedConstants, viewport_size) == 1328);
static_assert(offsetof(SharedConstants, resolution_scale) == 1336);
static_assert(offsetof(SharedConstants, pixel_origin) == 1344);
static_assert(sizeof(SharedConstants) == 1360);
static_assert(sizeof(SharedConstants) == kSharedConstantsUboBytes);

// The guest D3DDevice a draw reads its state from: the live device, or a
// recorded copy of its first kDeviceSnapshotSize bytes.
class GuestDevice {
public:
  explicit GuestDevice(const u8 *bytes) : bytes_(bytes) {}
  bool valid() const { return bytes_ != nullptr; }
  const d3d::Device &dev() const { return *reinterpret_cast<const d3d::Device *>(bytes_); }
  u32 U32(u32 offset) const { return *reinterpret_cast<const be_u32 *>(bytes_ + offset); }
  u8 U8(u32 offset) const { return bytes_[offset]; }
  float F32(u32 offset) const {
    const u32 bits = U32(offset);
    float value;
    std::memcpy(&value, &bits, 4);
    return value;
  }
  // Xenos fetch constant 'index' (0-95) word 0/1 as a vertex fetch constant.
  u32 VertexFetchWord(u32 index, u32 word) const {
    return U32(u32(offsetof(d3d::Device, m_Constants)) + index * 8 + word * 4);
  }

private:
  const u8 *bytes_;
};

// A shader stage's last float constant upload: the guest bytes of the registers
// it holds, reused while the next draw's shader reads only registers it holds
// with the same bytes.
struct ConstantUpload {
  UploadAllocation alloc;
  u32 valid[8] = {};  // registers written to alloc, bit i = register i
  // ME3 (2026-12-13, ultimate port 316, deadpool_push_constants_gpu_valid; pushed models only, untouched with the key
  // off): the registers whose bytes in the pushed buffer are 'bytes' (set by a group's push, cleared by a literal pushed
  // over it). 'valid' is a subset: a replay's unsure groups leave 'valid' but stay here, so they are compared, not
  // pushed again. Reset with the list (Bound), as 'valid'. Beside 'valid', ahead of the 4 KB of 'bytes' (one line).
  u32 gpu_valid[8] = {};
  u8 bytes[256 * 16];  // their guest (big-endian) bytes
  // The replay (ReplayConstants::replay) whose draw last made 'valid' match
  // its constants, since when that replay's dirty groups are the only ones
  // that can differ; 0 for none.
  uint64_t replay = 0;
  // banjo-nx (banjo_gpu_literals_cbuf): the shader whose literal registers alloc holds (UploadFloatConstants).
  const ShaderCacheEntry *literals = nullptr;
  // banjo-nx (2026-10-19, banjo_deko3d_push_constants): the registers of the pushed uniform buffer that hold
  // 'literals''s literal values (cleared where a group update overwrites one).
  u32 literal_regs[8] = {};
};

// State bound on the current command list, reset whenever a new one begins.
struct Bound {
  uint64_t generation = UINT64_MAX;
  const plume::RenderFramebuffer *framebuffer = nullptr;
  const plume::RenderPipeline *pipeline = nullptr;
  bool layout = false;
  UploadAllocation zero_stream;
  ConstantUpload vs_constants, ps_constants;
  // banjo-nx (2026-10-19, banjo_deko3d_push_constants): the models of the pushed uniform buffers, apart from the ring
  // uploads' (point-sprite draws keep those, and the two must not share one model: emulator verify run 60).
  ConstantUpload pushed_vs, pushed_ps;
  bool blend_constant_set = false;
  float blend_constant[4] = {};

  // State as the draws last set it on the list, which most draws in a row
  // share (the viewport, the zero stream, the memexport buffer): setting it
  // again cost a driver call each. Both backends keep all of it across
  // pipeline and framebuffer changes; D3D12 root descriptors are dropped with
  // the root signature, so they go with 'layout'.
  bool viewport_set = false;
  plume::RenderViewport viewport;
  plume::RenderRect scissor;
  uint32_t viewport_count = 0;  // viewports and scissors set (SetViewport)
  bool root_set[kDrawRootMemExport + 1] = {};
  plume::RenderBufferReference roots[kDrawRootMemExport + 1];
  struct Stream {
    bool set = false;
    plume::RenderVertexBufferView view;
    plume::RenderInputSlot slot;
  };
  Stream streams[kZeroStreamSlot + 1];
  bool index_set = false;
  plume::RenderIndexBufferView index;
  // banjo-nx (banjo_renut_shared_dedupe): the last SharedConstants upload and its bytes, which a draw with the same
  // bytes reuses (no upload, and set 7 stays bound).
  UploadAllocation shared_alloc;
  bool shared_valid = false;
  SharedConstants shared_bytes;
  // banjo-nx (2026-10-19, banjo_deko3d_push_constants): what the pushed shared uniform buffer holds (valid once the
  // list's first pushed draw sent it whole), and whether plume reads bound textures from it.
  bool pushed_shared_valid = false;
  bool shared_words_set = false;
  SharedConstants pushed_shared;
  // banjo-nx: the uniform buffer sets 5-7 last bound (Vulkan), and their offsets.
  const plume::RenderDescriptorSet *constant_sets[3] = {};
  uint32_t constant_offsets[3] = {};
};
Bound g_bound;

// banjo-nx: binds a constant upload's uniform buffer set at its offset (Vulkan), unless it is bound there already:
// most draws in a row reuse the vertex shader's constants, and many the pixel shader's.
void BindConstantSet(plume::RenderCommandList *cmd, uint32_t set_index, plume::RenderDescriptorSet *set,
                     uint64_t offset) {
  const uint32_t slot = set_index - kVertexConstantsSet;
  const uint32_t offset32 = uint32_t(offset);
  if (g_bound.constant_sets[slot] == set && g_bound.constant_offsets[slot] == offset32)
    return;
  cmd->setGraphicsDescriptorSetDynamic(set, set_index, &offset32, 1);
  g_bound.constant_sets[slot] = set;
  g_bound.constant_offsets[slot] = offset32;
}

// The last declaration a draw looked up by VA (otherwise a registry lookup
// under its lock per draw): draws in a row mostly use the same one. Cleared
// when a declaration goes (ForgetVertexDeclarationLocked).
u32 g_last_declaration_va = 0;
VertexDeclarationRecord *g_last_declaration = nullptr;

bool SameReference(const plume::RenderBufferReference &a, const plume::RenderBufferReference &b) {
  return a.ref == b.ref && a.offset == b.offset;
}

// plume's Vulkan pipelines have one viewport and scissor per color target
// (all dynamic), each of which a draw must have set; they all get the same.
void SetViewport(plume::RenderCommandList *cmd, const plume::RenderViewport &viewport,
                 const plume::RenderRect &scissor, uint32_t color_count) {
  // Every index set so far is rewritten, so none keeps an older value.
  uint32_t count = std::clamp(color_count, 1u, uint32_t(d3d::kMaxRenderTargets));
  if (g_bound.viewport_set)
    count = std::max(count, g_bound.viewport_count);
  const plume::RenderViewport &v = g_bound.viewport;
  const plume::RenderRect &r = g_bound.scissor;
  const bool more = count > g_bound.viewport_count;
  if (!g_bound.viewport_set || more || v.x != viewport.x || v.y != viewport.y ||
      v.width != viewport.width || v.height != viewport.height ||
      v.minDepth != viewport.minDepth || v.maxDepth != viewport.maxDepth) {
    const plume::RenderViewport viewports[d3d::kMaxRenderTargets] = {viewport, viewport, viewport,
                                                                     viewport};
    cmd->setViewports(viewports, count);
    g_bound.viewport = viewport;
  }
  if (!g_bound.viewport_set || more || r.left != scissor.left || r.top != scissor.top ||
      r.right != scissor.right || r.bottom != scissor.bottom) {
    const plume::RenderRect scissors[d3d::kMaxRenderTargets] = {scissor, scissor, scissor, scissor};
    cmd->setScissors(scissors, count);
    g_bound.scissor = scissor;
  }
  if (!g_bound.viewport_set || more)
    g_bound.viewport_count = count;
  g_bound.viewport_set = true;
}

void SetRootDescriptor(plume::RenderCommandList *cmd, const plume::RenderBufferReference &ref,
                       uint32_t index) {
  if (g_bound.root_set[index] && SameReference(g_bound.roots[index], ref))
    return;
  cmd->setGraphicsRootDescriptor(ref, index);
  g_bound.roots[index] = ref;
  g_bound.root_set[index] = true;
}

void SetVertexBuffer(plume::RenderCommandList *cmd, const plume::RenderVertexBufferView &view,
                     const plume::RenderInputSlot &slot) {
  Bound::Stream &b = g_bound.streams[slot.index];
  if (b.set && SameReference(b.view.buffer, view.buffer) && b.view.size == view.size &&
      b.slot.stride == slot.stride && b.slot.classification == slot.classification)
    return;
  cmd->setVertexBuffers(slot.index, &view, 1, &slot);
  b.set = true;
  b.view = view;
  b.slot = slot;
}

void SetIndexBuffer(plume::RenderCommandList *cmd, const plume::RenderIndexBufferView &view) {
  const plume::RenderIndexBufferView &b = g_bound.index;
  if (g_bound.index_set && SameReference(b.buffer, view.buffer) && b.size == view.size &&
      b.format == view.format)
    return;
  cmd->setIndexBuffer(&view);
  g_bound.index = view;
  g_bound.index_set = true;
}

// The blend constant (RB_BLEND_RED..ALPHA) the draw's blend controls read, or
// false if none reads it. The host has a single constant for BLEND_FACTOR, so a
// colour factor that reads the constant alpha gets the alpha in rgb as well.
bool DrawBlendConstant(const d3d::Device &dev, const PipelineKey &key, float rgba[4]) {
  constexpr u32 kConstantColor = u32(D3DBlend::BlendFactor);
  constexpr u32 kOneMinusConstantAlpha = u32(D3DBlend::InvConstantAlpha);
  constexpr u32 kConstantAlpha = u32(D3DBlend::ConstantAlpha);
  bool used = false, color_reads_color = false, color_reads_alpha = false;
  for (u32 i = 0; i < key.color_count; ++i) {
    // RB_BLENDCONTROL factors: colour src 0, colour dst 8, alpha src 16, alpha dst 24.
    for (u32 shift : {0u, 8u, 16u, 24u}) {
      const u32 factor = (key.blend_control[i] >> shift) & 0x1F;
      if (factor < kConstantColor || factor > kOneMinusConstantAlpha)
        continue;
      used = true;
      if (shift < 16)
        (factor >= kConstantAlpha ? color_reads_alpha : color_reads_color) = true;
    }
  }
  if (!used)
    return false;
  const d3d::ValuesPacket &v = dev.m_ValuesPacket;
  const float alpha = v.BlendAlpha;
  const bool replicate_alpha = color_reads_alpha && !color_reads_color;
  if (color_reads_alpha && color_reads_color) {
    static bool logged = false;
    if (!logged) {
      logged = true;
      RGPU_WARN("Blend control {:08X} reads both the constant colour and alpha; the host uses the colour",
                key.blend_control[0]);
    }
  }
  rgba[0] = replicate_alpha ? alpha : float(v.BlendRed);
  rgba[1] = replicate_alpha ? alpha : float(v.BlendGreen);
  rgba[2] = replicate_alpha ? alpha : float(v.BlendBlue);
  rgba[3] = alpha;
  return true;
}

std::vector<u32> g_indices;  // scratch for index reads

// SetTilesLocked / SetReplayPredicationLocked.
std::vector<ClearRect> g_tiles;
u32 g_replay_predication = ~0u;

// A vertex stream as a draw reads it: guest vertices through a host layout.
struct StreamKey {
  const u8 *guest;
  uint64_t layout_hash;
  u32 stream, stride, count, endian;
  bool operator==(const StreamKey &) const = default;
};
struct StreamKeyHash {
  size_t operator()(const StreamKey &k) const {
    uint64_t h = uint64_t(reinterpret_cast<uintptr_t>(k.guest)) * 0x9E3779B97F4A7C15ull;
    h ^= k.layout_hash + 0x632BE59BD9B4E019ull + (h << 6) + (h >> 2);
    h ^= (uint64_t(k.stream) << 48 | uint64_t(k.endian) << 40 | k.stride) + (h << 6) + (h >> 2);
    h ^= uint64_t(k.count) * 0xFF51AFD7ED558CCDull + (h << 6) + (h >> 2);
    return size_t(h);
  }
};

// Vertex data a draw reads from guest buffers, read when the ring is kicked
// off (FlushVertexFillsLocked) rather than at the draw call: the GPU starts on
// a draw only after the kick, and the game may still write the buffers the
// draw uses until then.
struct PendingStreamFill {
  HostVertexStream stream;
  const u8 *guest = nullptr;
  u32 stride = 0, count = 0, endian = 0;
  u8 *host = nullptr;
  StreamKey key{};   // cacheable: the g_stream_cache entry
  bool cacheable = false;
};
struct PendingCopy {
  const u8 *src = nullptr;
  u8 *dst = nullptr;
  u32 size = 0;
};
std::vector<PendingStreamFill> g_stream_fills;
std::vector<PendingCopy> g_copy_fills;

// Fetch data copies (UploadVertexFetchData) queued since the last flush, by
// guest bytes: they all read memory at the flush, so a later draw that reads
// the same bytes takes the queued copy rather than another. Where in its
// upload chunk the copy is (the draw's fetch slots count from the chunk's
// start). A generation, bumped at each flush, retires them all at once.
struct FetchCopy {
  const u8 *src = nullptr;
  u32 size = 0;
  uint64_t generation = 0;
  const plume::RenderBuffer *buffer = nullptr;
  u32 offset = 0;
};
constexpr u32 kFetchCopyBits = 8;
FetchCopy g_fetch_copies[1u << kFetchCopyBits];
uint64_t g_fetch_copy_generation = 1;

FetchCopy &FetchCopyFor(const u8 *src, u32 size) {
  const uint64_t key = uint64_t(reinterpret_cast<uintptr_t>(src)) ^ (uint64_t(size) << 40);
  return g_fetch_copies[(key * 0x9E3779B97F4A7C15ull) >> (64 - kFetchCopyBits)];
}

// Streams queued in g_stream_fills since the last flush. The fills all read
// guest memory at the flush, so a later draw that reads the same guest
// vertices through the same host layout draws from the upload already queued.
// banjo-nx (2026-10-19, render-thread proposal 20): an open-addressed table with a generation (no node allocated per
// stream and freed at each flush); a stream that finds no free slot within kQueuedProbe is converted again (as without
// the table: only slower).
struct QueuedStream {
  StreamKey key{};
  UploadAllocation alloc;
  uint64_t generation = 0;
};
constexpr uint32_t kQueuedStreamSlots = 2048;  // a power of two
constexpr uint32_t kQueuedProbe = 16;
std::vector<QueuedStream> g_queued_streams(kQueuedStreamSlots);
uint64_t g_queued_generation = 1;

const UploadAllocation *FindQueuedStream(const StreamKey &key) {
  const size_t h = StreamKeyHash{}(key);
  for (uint32_t i = 0; i < kQueuedProbe; ++i) {
    const QueuedStream &q = g_queued_streams[(h + i) & (kQueuedStreamSlots - 1)];
    if (q.generation != g_queued_generation)
      return nullptr;
    if (q.key == key)
      return &q.alloc;
  }
  return nullptr;
}

void AddQueuedStream(const StreamKey &key, const UploadAllocation &alloc) {
  const size_t h = StreamKeyHash{}(key);
  for (uint32_t i = 0; i < kQueuedProbe; ++i) {
    QueuedStream &q = g_queued_streams[(h + i) & (kQueuedStreamSlots - 1)];
    if (q.generation != g_queued_generation || q.key == key) {
      q.key = key;
      q.alloc = alloc;
      q.generation = g_queued_generation;
      return;
    }
  }
}

// Converted streams (and index ranges, below) kept across frames. Most are
// geometry the game never rewrites, which every draw would otherwise convert
// again. A stream whose guest bytes hash the same at kStableFlushes flushes in
// a row gets a persistent converted copy, which draws bind while the bytes
// still hash the same, checked off the render thread once every
// kCacheVerifyFrames frames a draw reads it: hashing every copy every frame
// cost more than any other part of a draw. A stream the game rewrites
// kMaxCacheDrops times is never cached again. A copy no draw has read for
// kStreamCacheIdleFrames goes: turning back to a scene within that converts
// nothing again.
constexpr u32 kStableFlushes = 3;
constexpr uint64_t kCacheVerifyFrames = 4;
constexpr u32 kMaxCacheDrops = 3;
constexpr uint64_t kStreamCacheIdleFrames = 3600;
constexpr uint64_t kStreamCacheMaxBytes = 768ull << 20;
uint64_t g_stream_cache_bytes = 0;
uint64_t g_stream_cache_frame = 0;
// banjo-nx (2026-10-17): FlushVertexFillsLocked's calls (every kick, and the end of every command list): the points
// after which the game may learn the GPU is done with what the draws before read, and write those buffers again.
// banjo_renut_exact_streams proves a cached copy once per interval between two of them.
uint64_t g_flush_serial = 0;
// banjo-nx (package 28, banjo_renut_diag_resolve_trace): draws since the last change of targets.
uint32_t g_trace_draws = 0;

// A cached copy's memory: part of one of the pool's buffers.
struct PoolSpan {
  plume::RenderBuffer *buffer = nullptr;
  u8 *cpu = nullptr;
  u32 chunk = 0;
  uint64_t offset = 0;
  u32 size = 0;
  explicit operator bool() const { return buffer != nullptr; }
  plume::RenderBufferReference Ref() const { return plume::RenderBufferReference(buffer, offset); }
};

// Where the cached copies live: a few large upload buffers, mapped once, that
// copies are carved from. A buffer of its own per copy cost a driver
// allocation each, and a scene coming into view made hundreds of copies in a
// frame. A freed span is reused once the frame slot it was freed in has
// finished on the GPU (DrainSlot), as retired resources are. A chunk left
// with nothing in it is released (the first one stays): the copies of a
// scene the game has left go after kStreamCacheIdleFrames, and their memory
// with them.
class CopyPool {
public:
  PoolSpan Allocate(u32 size) {
    const uint64_t need = (uint64_t(size) + kAlign - 1) & ~(kAlign - 1);
    for (u32 i = 0; i < chunks_.size(); ++i) {
      if (PoolSpan span = Take(i, need); span)
        return span;
    }
    const u32 index = AddChunk(need);
    if (index == UINT32_MAX)
      return {};
    return Take(index, need);
  }

  void Free(const PoolSpan &span) {
    if (span)
      deferred_[State().frame].push_back(span);
  }

  // The slot's lists have finished: what was freed while it recorded is free.
  void ReleaseSlot(uint32_t slot) {
    for (const PoolSpan &span : deferred_[slot]) {
      Chunk &chunk = chunks_[span.chunk];
      Insert(chunk, span.offset, span.size);
      // Spans hold their chunk's index, so the entry stays for AddChunk to
      // reuse. The other slot may still draw from it: retired, not freed.
      // ME3 (2026-12-13, port 397): empty is all of it but the guard (kChunkGuard).
      if (span.chunk != 0 && chunk.free.size() == 1 && chunk.free.begin()->second == chunk.size - kChunkGuard) {
        Video::RetireLocked(std::move(chunk.buffer));
        chunk.cpu = nullptr;
        chunk.free.clear();
        chunk.size = 0;
      }
    }
    deferred_[slot].clear();
  }

  // The size of the buffer a span is part of.
  u32 ChunkBytes(const PoolSpan &span) const { return u32(std::min<uint64_t>(chunks_[span.chunk].size, 0xFFFFFFF0ull)); }

  // Host memory the chunks hold.
  uint64_t Bytes() const {
    uint64_t bytes = 0;
    for (const Chunk &chunk : chunks_)
      bytes += chunk.size;
    return bytes;
  }

private:
  static constexpr uint64_t kChunkSize = 64ull << 20;
  static constexpr uint64_t kAlign = 256;
  // ME3 (2026-12-13, port 397; fable2-nx 2026-11-19): each chunk's first 64 KB stay unused, as the upload ring's
  // (upload_ring.cpp, kChunkGuard): a vertex shader's fetch at a small negative offset from a chunk's start read the
  // unmapped page below it (GPU MMU fault, the queue lost).
  static constexpr uint64_t kChunkGuard = 64ull << 10;

  struct Chunk {
    std::unique_ptr<plume::RenderBuffer> buffer;  // null once released
    u8 *cpu = nullptr;
    uint64_t size = 0;
    std::map<uint64_t, uint64_t> free;  // offset -> size, adjacent ranges merged
  };

  // The index of a new chunk of at least 'min_size' bytes, or UINT32_MAX.
  u32 AddChunk(uint64_t min_size) {
    const uint64_t size = std::max(kChunkSize, min_size + kChunkGuard);  // ME3 (2026-12-13, port 397): + the guard
    auto buffer = State().device->createBuffer(plume::RenderBufferDesc::UploadBuffer(
        size, plume::RenderBufferFlag::VERTEX | plume::RenderBufferFlag::INDEX |
                  // ME3 (me3_instancing_base): read by address too (CONSTANT: plume's Vulkan buffer gets an address)
                  (REXCVAR_GET(me3_instancing_base)
                       ? plume::RenderBufferFlag::CONSTANT | plume::RenderBufferFlag::DEVICE_ADDRESSABLE
                       : plume::RenderBufferFlag::NONE)));
    void *mapped = buffer ? buffer->map() : nullptr;
    if (!mapped)
      return UINT32_MAX;
    u32 index = 0;
    while (index < chunks_.size() && chunks_[index].buffer)
      ++index;
    if (index == chunks_.size())
      chunks_.emplace_back();
    buffer->setName("renut stream cache #" + std::to_string(index));
    Chunk &chunk = chunks_[index];
    chunk.buffer = std::move(buffer);
    chunk.cpu = static_cast<u8 *>(mapped);
    chunk.size = size;
    chunk.free.emplace(kChunkGuard, size - kChunkGuard);  // ME3 (2026-12-13, port 397): see kChunkGuard
    return index;
  }

  // First fit in chunk 'index'.
  PoolSpan Take(u32 index, uint64_t size) {
    Chunk &chunk = chunks_[index];
    for (auto it = chunk.free.begin(); it != chunk.free.end(); ++it) {
      if (it->second < size)
        continue;
      const uint64_t offset = it->first, left = it->second - size;
      chunk.free.erase(it);
      if (left)
        chunk.free.emplace(offset + size, left);
      PoolSpan span;
      span.buffer = chunk.buffer.get();
      span.cpu = chunk.cpu + offset;
      span.chunk = index;
      span.offset = offset;
      span.size = u32(size);
      return span;
    }
    return {};
  }

  static void Insert(Chunk &chunk, uint64_t offset, uint64_t size) {
    auto next = chunk.free.lower_bound(offset);
    if (next != chunk.free.begin()) {
      auto prev = std::prev(next);
      if (prev->first + prev->second == offset) {
        offset = prev->first;
        size += prev->second;
        chunk.free.erase(prev);
      }
    }
    if (next != chunk.free.end() && offset + size == next->first) {
      size += next->second;
      chunk.free.erase(next);
    }
    chunk.free.emplace(offset, size);
  }

  std::vector<Chunk> chunks_;
  std::vector<PoolSpan> deferred_[kFramesInFlight];
};
CopyPool g_copy_pool;

// A direct-mapped memo of a node map's entries by key hash, in front of the
// stream and index caches: draws look up the same keys every frame, and the
// map's bucket and node chain were cache misses each time (a tenth of the
// render thread). Here a repeat is one line and the entry itself, which the
// draw reads anyway. The entries stay where they are until erased (the map is
// node-based, a rehash moves none), so the memo is cleared whenever the map
// erases any.
template <typename Map, typename Hash, u32 kBits>
class EntryMemo {
public:
  using Entry = typename Map::value_type;

  // banjo-nx (2026-10-19, render-thread proposal 9): the slot holds the key itself, so a hit compares it in the slot's
  // line (no read of the node's key, a second cache miss: the node is read after for its fields only).
  Entry *Find(const typename Map::key_type &key, size_t hash) const {
    const Slot &slot = slots_[Index(hash)];
    return slot.entry && slot.hash == hash && slot.key == key ? slot.entry : nullptr;
  }

  // The map's entry for 'key', made if 'make' (else null when it has none).
  Entry *Get(Map &map, const typename Map::key_type &key, bool make) {
    const size_t hash = Hash{}(key);
    if (Entry *entry = Find(key, hash))
      return entry;
    auto it = map.find(key);
    if (it == map.end()) {
      if (!make)
        return nullptr;
      it = map.try_emplace(key).first;
    }
    slots_[Index(hash)] = {hash, &*it, key};
    return &*it;
  }

  void Clear() { std::fill(std::begin(slots_), std::end(slots_), Slot{}); }

private:
  struct Slot {
    size_t hash = 0;
    Entry *entry = nullptr;
    typename Map::key_type key{};
  };
  static u32 Index(size_t hash) {
    return u32((uint64_t(hash) * 0x9E3779B97F4A7C15ull) >> (64 - kBits));
  }
  Slot slots_[1u << kBits];
};

// ME2 (2026-10-27): me2_renut_sparse_checks (see the cvar). Per cached copy: full checks found equal in how many frames,
// the frame of the last one, and the sampled lines' hash then.
struct SparseTrust {
  u32 trusted = 0;
  uint64_t full_frame = UINT64_MAX;
  uint64_t sparse = 0;
};
constexpr u32 kSparseTrustFrames = 8;
constexpr size_t kSparseLine = 64, kSparseLines = 16;

// 16 lines of 64 bytes evenly spread, the first and the last included; a range of up to 2 KB whole.
uint64_t SparseHash(const u8 *p, size_t n) {
  if (n <= kSparseLine * kSparseLines * 2)
    return banjo::renut_gpu::ContentHash64(p, n);
  const size_t step = (n - kSparseLine) / (kSparseLines - 1);
  uint64_t h = n;
  for (size_t i = 0; i < kSparseLines; ++i)
    h = banjo::renut_gpu::ContentHash64(p + i * step, kSparseLine, h);
  return h;
}

struct SparseStats {
  uint64_t proofs = 0, bytes_saved = 0, misses = 0, last_log_frame = 0;
};
SparseStats g_sparse_stats;

// True: the copy is proven for this interval by its sampled lines (no full hash needed now).
bool SparseProves(SparseTrust &t, const u8 *data, size_t n, uint64_t frame) {
  static const bool on = REXCVAR_GET(me2_renut_sparse_checks);
  static const uint64_t full_frames = uint64_t(REXCVAR_GET(me2_renut_sparse_full_frames));
  if (!on || t.trusted < kSparseTrustFrames || frame - t.full_frame >= full_frames)
    return false;
  SparseStats &st = g_sparse_stats;
  if (frame - st.last_log_frame >= 300) {
    if (st.proofs || st.misses)
      RGPU_INFO("[sparse] {} copies proven by sampled lines ({:.1f} MB not hashed), {} line mismatches checked whole "
                "(me2_renut_sparse_checks, last {} frames)",
                st.proofs, double(st.bytes_saved) / (1024.0 * 1024.0), st.misses, frame - st.last_log_frame);
    st = {0, 0, 0, frame};
  }
  if (SparseHash(data, n) == t.sparse) {
    ++st.proofs;
    st.bytes_saved += n;
    return true;
  }
  ++st.misses;
  return false;
}

// After a full check: equal -> one more trusted frame and the lines' hash; changed -> no trust.
void SparseAfterFull(SparseTrust &t, bool same, const u8 *data, size_t n, uint64_t frame) {
  if (!same) {
    t = {};
    return;
  }
  if (t.full_frame != frame) {
    ++t.trusted;
    t.full_frame = frame;
  }
  t.sparse = SparseHash(data, n);
}

struct CachedStream {
  uint64_t hash = 0;  // guest bytes at the last conversion, or of the copy
  u32 stable = 0;     // flushes in a row that converted the same bytes
  u32 drops = 0;      // copies dropped because the guest bytes changed
  bool dynamic = false;
  PoolSpan copy;
  u32 bytes = 0;
  uint64_t last_used = 0;               // g_stream_cache_frame
  uint64_t checked_frame = UINT64_MAX;  // g_stream_cache_frame the copy was last checked in
  uint64_t proven_flush = UINT64_MAX;   // banjo-nx: g_flush_serial the copy was last hashed equal in
  uint64_t exact_frame = UINT64_MAX;    // banjo-nx: g_stream_cache_frame of its last exact check (repeat count)
  SparseTrust trust;                    // ME2: me2_renut_sparse_checks
};
using StreamCache = std::unordered_map<StreamKey, CachedStream, StreamKeyHash>;
StreamCache g_stream_cache;
EntryMemo<StreamCache, StreamKeyHash, 12> g_stream_memo;  // banjo-nx: 4,096 slots of a key each (proposal 9)

// Whether a cached copy last checked in 'checked_frame' is due a check now.
bool CacheCheckDue(uint64_t checked_frame) {
  return checked_frame == UINT64_MAX || g_stream_cache_frame - checked_frame >= kCacheVerifyFrames;
}

// banjo-nx (package 27c): banjo_renut_exact_streams' checks, through a memo of the ranges hashed in this interval
// (between two kicks): a buffer cached under several stream keys (layouts, stream slots) or index keys is read once.
// Exact as the checks themselves: they hash at the first use in the interval, and so does the memo's first.
struct IntervalHash {
  const void *data = nullptr;
  size_t size = 0;
  uint64_t serial = UINT64_MAX;
  uint64_t hash = 0;
};
IntervalHash g_interval_hashes[4096];

// banjo-nx (2026-10-19, CPU proposal 1, banjo_renut_store_cards): the store cards (rex/system/xmemory.h,
// tools/store_cards.py). Every guest store outside the stack zeroes the card of its page (the byte at its guest page
// number in the first MB of the guest window), and so does every host writer of guest memory. A copy's check reads the
// cards of its pages, sets those it finds written back to 1 and records the interval (g_flush_serial) it found them in;
// the copy is current when no page of it was found written in or after the interval it was last proven in. A write
// whose card the check reads before its data is visible is found in that interval, so the copy is hashed again in the
// next one, when the data has long landed: the cards never answer for an interval in which they were cleared.
//
// A physical page's cards are those of the views the guest writes it through: 0xA0000000, 0xC0000000, 0xE0000000
// (4 KB lower: guest 0xE0000000 is physical 0x1000) and, in the first 16 MB, 0x7F000000. A store marks its first
// byte's page only, so an unaligned store that runs into the next page leaves that page's cards clean: a page also
// counts as written when the page before it was.
uint32_t g_page_serial[0x20000];
uint32_t g_block_serial[kCardPages / kCardBlockPages];  // ME3 (2026-12-24): the newest of 16 pages (card_blocks.h)

// banjo_renut_store_cards_verify (PC): what the checks found. [0] pages read, [1] found written, [2..5] by the view
// 0xA0000000 / 0xC0000000 / 0xE0000000 / 0x7F000000, [6] copies written only through the page before theirs,
// [7] copies hashed after a written page whose bytes had not changed, [8] copies not in physical memory.
uint64_t g_card_diag[9];
uint32_t g_card_samples[8];
uint32_t g_card_sample_count;

bool LogLimited(uint32_t &counter, uint32_t limit);

// The cards: the guest window's first MB (rex::memory::g_store_cards, a runtime variable this file cannot link to on
// Windows, where the runtime is a DLL).
u8 *StoreCards() {
  static u8 *const cards = REX_KERNEL_MEMORY()->virtual_membase();
  return cards;
}

// The physical address of the guest memory at 'data' (a pointer into the raw physical view, or into the guest window at
// a guest address of one of the views of physical memory: a vertex or index buffer's CPU address, where the game wrote
// it), or UINT32_MAX for anything else.
u32 PhysicalOf(const u8 *data) {
  static const u8 *const physical = GuestPhysicalPtr<const u8>(0);
  const uintptr_t raw = uintptr_t(data) - uintptr_t(physical);
  if (raw < 0x20000000u)
    return u32(raw);
  const uint64_t window = uint64_t(uintptr_t(data) - uintptr_t(StoreCards()));
  if (window >= 0x100000000ull)
    return UINT32_MAX;
  u32 va = u32(window);
  if (rex::memory::detail::PhysicalHostOffset(va) && va >= 0xE0001000u)
    va -= 0x1000u;  // the PC's host offset of the 0xE0000000 view
  if (va >= 0xA0000000u)
    return (va & 0x1FFFFFFFu) + (va >= 0xE0000000u ? 0x1000u : 0u);
  if (va >= 0x7F000000u && va < 0x80000000u)
    return va - 0x7F000000u;
  return UINT32_MAX;
}

// ME3 (2026-12-24, me3_card_blocks_check): the new check held against the loop's answer, worked out before it without
// changing anything. 'missed': the loop found a page written, the new check did not (never allowed). 'newer': the other
// way round (a write that landed between the two).
bool CheckCardRange(u8 *cards, u32 first, u32 last, u32 serial, u32 proven) {
  static uint64_t checks = 0, pages = 0, dirty = 0, missed = 0, newer = 0;
  bool before = true;
  for (u32 page = first; page <= last; ++page) {
    const u8 *a = cards + 0xA0000u + page;
    const bool written = !*a || !cards[0xC0000u + page] || (page && !cards[0xE0000u + page - 1]) ||
                         (page < 0x1000u && !cards[0x7F000u + page]);
    before &= !(written ? serial >= proven : g_page_serial[page] >= proven);
  }
  const bool clean = CardRangeClean(cards, g_page_serial, g_block_serial, first, last, serial, proven);
  ++checks, pages += last - first + 1, dirty += !clean;
  if (clean && !before && missed++ < 16)
    RGPU_WARN("[card-blocks] pages {:X}-{:X}: a written page was missed (interval {}, proven {})", first, last, serial,
              proven);
  newer += !clean && before;
  if ((checks & 0x7FFF) == 0)
    RGPU_INFO("[card-blocks] {} checks of {} pages, {} with a page written; missed {}, newer {} (me3_card_blocks_check)",
              checks, pages, dirty, missed, newer);
  return clean;
}

bool PagesClean(const u8 *data, size_t bytes, uint64_t proven) {
  u8 *cards = StoreCards();
  const u32 offset = cards && bytes ? PhysicalOf(data) : UINT32_MAX;
  const bool diag = banjo::renut_gpu::StoreCardsVerifyOn();
  if (offset == UINT32_MAX || bytes > 0x20000000u - offset) {
    if (diag)
      ++g_card_diag[7 + 1];  // not physical memory
    return false;
  }
  const u32 serial = u32(g_flush_serial);
  const u32 last = u32((uint64_t(offset) + bytes - 1) >> 12);
  u32 page = offset >> 12;
  page -= page != 0;
  if (!diag) {
    // Some 3,000 calls a frame: one switch to read, and the A/B half asked for once an interval.
    static const int mode = REXCVAR_GET(me3_card_blocks_check) ? 2 : REXCVAR_GET(me3_card_blocks) ? 1 : 0;
    static u32 asked = 0;
    static bool on = false;
    if (mode == 2) [[unlikely]]
      return CheckCardRange(cards, page, last, serial, u32(proven));
    if (mode && asked != serial) {
      asked = serial;
      on = banjo::renut_gpu::Me3AbTargetOn(276);
    }
    if (on)
      return CardRangeClean(cards, g_page_serial, g_block_serial, page, last, serial, u32(proven));
  }
  bool clean = true;
  const u32 own_first = offset >> 12;
  bool own_written = false;
  for (; page <= last; ++page) {
    u8 *a = cards + 0xA0000u + page, *c = cards + 0xC0000u + page;
    u8 *e = page ? cards + 0xE0000u + page - 1 : a, *f = page < 0x1000u ? cards + 0x7F000u + page : a;
    if (diag) {
      ++g_card_diag[0];
      const bool va = !*a, vc = !*c, ve = !*e, vf = !*f;
      if (va || vc || ve || vf) {
        ++g_card_diag[1];
        g_card_diag[2] += va;
        g_card_diag[3] += vc;
        g_card_diag[4] += ve;
        g_card_diag[5] += vf;
        own_written |= page >= own_first;
        if (g_card_sample_count < 8)
          g_card_samples[g_card_sample_count++] = page | (va ? 1u << 28 : 0) | (vc ? 1u << 29 : 0) |
                                                  (ve ? 1u << 30 : 0) | (vf ? 1u << 31 : 0);
      }
    }
    if (!__atomic_load_n(a, __ATOMIC_RELAXED) || !__atomic_load_n(c, __ATOMIC_RELAXED) ||
        !__atomic_load_n(e, __ATOMIC_RELAXED) || !__atomic_load_n(f, __ATOMIC_RELAXED)) {
      __atomic_store_n(a, u8(1), __ATOMIC_RELAXED);
      __atomic_store_n(c, u8(1), __ATOMIC_RELAXED);
      __atomic_store_n(e, u8(1), __ATOMIC_RELAXED);
      __atomic_store_n(f, u8(1), __ATOMIC_RELAXED);
      g_page_serial[page] = serial;
      g_block_serial[page / kCardBlockPages] = serial;
    }
    if (g_page_serial[page] >= u32(proven))
      clean = false;
  }
  if (diag && !clean && !own_written && own_first != 0 && g_page_serial[own_first - 1] >= u32(proven))
    ++g_card_diag[6];
  return clean;
}

// The diagnostics' 10 s line (banjo_renut_tuning.cpp calls it in verify mode).
extern "C" uint64_t RexStoreCardsHostBytes(int which);

// Whether the cards prove a cached copy last proven in interval 'proven' (UINT64_MAX: never, made at a flush) whose
// guest bytes hashed 'hash' then. The cards are read, and cleared, before any hash of the range in this interval.
bool CardsProve(const u8 *data, size_t bytes, uint64_t proven, uint64_t hash) {
  if (!banjo::renut_gpu::StoreCardsOn())
    return false;
  const bool clean = PagesClean(data, bytes, proven) && proven != UINT64_MAX;
  if (clean && banjo::renut_gpu::StoreCardsVerifyOn() && banjo::renut_gpu::ContentHash64(data, bytes) != hash) {
    static uint32_t logged = 0;
    if (LogLimited(logged, 32)) {
      static const u8 *const physical = GuestPhysicalPtr<const u8>(0);
      RGPU_WARN("[cards] physical {:08X}-{:08X} ({} bytes) changed under clean cards: a writer of guest memory that "
                "marks none (banjo_renut_store_cards_verify)",
                u32(data - physical), u32(data - physical + bytes - 1), bytes);
    }
    banjo::renut_gpu::CountCardsMissed(bytes);
    return false;
  }
  banjo::renut_gpu::CountCards(bytes, clean);
  return clean;
}

uint64_t ExactHash(const void *data, size_t size) {
  const uintptr_t k = (reinterpret_cast<uintptr_t>(data) >> 4) ^ (uintptr_t(size) * 0x9E3779B1u);
  IntervalHash &e = g_interval_hashes[(k ^ (k >> 12)) & 4095];
  if (e.serial == g_flush_serial && e.data == data && e.size == size) {
    banjo::renut_gpu::CountExactMemoHit(size);
    return e.hash;
  }
  e = {data, size, g_flush_serial, banjo::renut_gpu::ContentHash64(data, size)};
  return e.hash;
}

uint64_t HashGuestStream(const StreamKey &key) {
  // banjo-nx: banjo_renut_pmull_hash (the PMULL CRC-64 on ARM).
  return banjo::renut_gpu::ContentHash64(key.guest, size_t(key.count) * key.stride);
}

// The cached copies' checks, hashed off the render thread: every copy's guest
// bytes each kCacheVerifyFrames frames was a twentieth of its time. A copy
// found stale is dropped when the render thread takes the results, at the next
// frame (AdvanceStreamCacheFrameLocked), so a rewritten range can draw from
// its old copy for about a frame longer than the check interval alone allows.
template <typename Key, uint64_t (*Hash)(const Key &)>
class ContentVerifier {
public:
  struct Check {
    Key key;
    uint64_t hash;  // the copy's hash when submitted
  };

  ~ContentVerifier() {
    {
      std::lock_guard lock(mutex_);
      stop_ = true;
    }
    wake_.notify_one();
    if (thread_.joinable())
      thread_.join();
  }

  // Render thread. Collected until the frame's Flush: waking the worker for
  // each check was a system call per draw.
  void Submit(const Key &key, uint64_t hash) { submitted_.push_back({key, hash}); }

  // Render thread, once a frame: hands the frame's checks to the worker.
  void Flush() {
    if (submitted_.empty())
      return;
    {
      std::lock_guard lock(mutex_);
      if (!thread_.joinable())
        thread_ = std::thread([this] { Run(); });
      pending_.insert(pending_.end(), submitted_.begin(), submitted_.end());
    }
    submitted_.clear();
    wake_.notify_one();
  }

  // Render thread: the checks whose bytes no longer hash as submitted.
  void TakeStale(std::vector<Check> &out) {
    std::lock_guard lock(mutex_);
    out.swap(stale_);
    stale_.clear();
  }

private:
  void Run() {
    // banjo-nx: the background core and priority on the Switch (banjo_renut_tuning.h).
    banjo::renut_gpu::OnBackgroundThreadStart("content verifier");
    std::vector<Check> batch;
    std::unique_lock lock(mutex_);
    for (;;) {
      wake_.wait(lock, [this] { return stop_ || !pending_.empty(); });
      if (stop_)
        return;
      batch.swap(pending_);
      lock.unlock();
      // Guest memory stays mapped; a read torn by a game write only fails
      // the check, which converts the range again.
      std::erase_if(batch, [](const Check &c) { return Hash(c.key) == c.hash; });
      lock.lock();
      stale_.insert(stale_.end(), batch.begin(), batch.end());
      batch.clear();
    }
  }

  std::vector<Check> submitted_;  // render thread only
  std::mutex mutex_;
  std::condition_variable wake_;
  std::vector<Check> pending_, stale_;
  bool stop_ = false;
  std::thread thread_;
};
ContentVerifier<StreamKey, HashGuestStream> g_stream_verifier;

void DropCachedCopy(CachedStream &c) {
  if (!c.copy)
    return;
  g_stream_cache_bytes -= c.bytes;
  g_copy_pool.Free(c.copy);
  c.copy = {};
  c.bytes = 0;
}

// After a flush converted 'f': count how long its bytes have held, and give a
// stream that has held long enough its persistent copy.
void TrackConvertedStream(const PendingStreamFill &f) {
  auto it = g_stream_cache.find(f.key);
  if (it == g_stream_cache.end())
    return;
  CachedStream &c = it->second;
  if (c.dynamic || c.copy)
    return;
  const uint64_t hash = HashGuestStream(f.key);
  c.stable = hash == c.hash ? c.stable + 1 : 0;
  c.hash = hash;
  const u32 bytes = f.count * f.stream.host_stride;
  if (c.stable + 1 < kStableFlushes ||
      g_stream_cache_bytes + bytes > banjo::renut_gpu::StreamCacheMaxBytes(kStreamCacheMaxBytes))  // banjo-nx
    return;
  const PoolSpan copy = g_copy_pool.Allocate(bytes);
  if (!copy)
    return;
  // Converted again rather than copied from f.host: upload memory is
  // write-combined, slow to read back.
  ConvertVertices(f.stream, f.guest, f.stride, f.count, f.endian, copy.cpu);
  c.copy = copy;
  c.bytes = bytes;
  c.checked_frame = g_stream_cache_frame;
  c.proven_flush = UINT64_MAX;  // banjo-nx: made at a flush; proven again at its first use after it
  g_stream_cache_bytes += bytes;
}

void SyncBound(VideoState &s) {
  if (g_bound.generation != s.list_generation) {
    g_bound = Bound{};
    g_bound.generation = s.list_generation;
  }
}

bool LogLimited(uint32_t &counter, uint32_t limit = 8) {
  return counter++ < limit;
}

// Guest VA or GPU physical address to a host pointer.
const u8 *AddressPtr(u32 address) {
  if (address < 0x20000000u)
    return GuestPhysicalPtr<const u8>(address);
  return GuestPtr<const u8>(address);
}

plume::RenderPrimitiveTopology Topology(u32 primitive) {
  switch (primitive) {
  case kPointList:
    return plume::RenderPrimitiveTopology::POINT_LIST;
  case kLineList:
    return plume::RenderPrimitiveTopology::LINE_LIST;
  case kLineStrip:
  case kLineLoop:
    return plume::RenderPrimitiveTopology::LINE_STRIP;
  case kTriangleStrip:
    return plume::RenderPrimitiveTopology::TRIANGLE_STRIP;
  default:  // lists, and fans / quads expanded to lists
    return plume::RenderPrimitiveTopology::TRIANGLE_LIST;
  }
}

// ---------------------------------------------------------------------------
// Render targets
// ---------------------------------------------------------------------------

struct Targets {
  HostSurface *colors[d3d::kMaxRenderTargets] = {};
  uint32_t color_count = 0;
  HostSurface *depth = nullptr;
  // In guest pixels, as everything the draws and clears work out; host
  // viewports, scissors and rects are 'scale' times that (HostSurface::scale).
  uint32_t width = 0, height = 0;
  RenderScale scale;
  // The size the guest surface header gives; smaller than width x height for
  // a target grown for tiling (SetTilingExtentLocked).
  uint32_t guest_width = 0, guest_height = 0;
};

// banjo-nx (2026-10-19, banjo_deko3d_depth_handover; "Depth hand-over" below): the targets of the draw whose textures
// FillTextures binds (a destination is not sampled from the image of a target of its own draw), and what is done
// before a depth target is bound again.
const Targets *g_handover_targets = nullptr;
void DepthHandOverBeforeBindLocked(HostSurface *surface, const plume::RenderRect *clear_rect, u32 clear_flags);
// me2-nx-deko (2026-11-06, me2_renut_color_handover; "Colour hand-over" below).
void ColorHandOverBeforeBindLocked(HostSurface *surface, bool take);
bool ColorMaterialiseLocked(HostTexture &d, int reason);
uint32_t ColorHandOverSlotLocked(HostTexture &d, const plume::RenderComponentMapping &mapping, BindEffects *fx);
// Whether 's' is a colour or the depth target of 't' (a destination is not sampled from the image of its draw's target).
inline bool SurfaceIsDrawTarget(const HostSurface *s, const Targets *t) {
  if (!s || !t)
    return false;
  if (t->depth == s)
    return true;
  for (uint32_t i = 0; i < t->color_count; ++i)
    if (t->colors[i] == s)
      return true;
  return false;
}

// A rect in guest pixels as host pixels of targets 'scale' times the size.
plume::RenderRect ScaleRect(const plume::RenderRect &rect, RenderScale scale) {
  return plume::RenderRect(scale.Coord(rect.left), scale.Coord(rect.top), scale.Coord(rect.right),
                           scale.Coord(rect.bottom));
}

bool GatherTargets(const GuestDevice &device, Targets &t) {
  for (u32 i = 0; i < d3d::kMaxRenderTargets; ++i) {
    const u32 va = device.U32(d3d::kDeviceOffsetRenderTargets + i * 4);
    if (!va)
      break;
    HostSurface *surface = GetHostSurfaceLocked(va);
    if (!surface || surface->depth)
      break;
    t.colors[t.color_count++] = surface;
  }
  const u32 depth_va = device.U32(d3d::kDeviceOffsetDepthStencil);
  HostSurface *depth = GetHostSurfaceLocked(depth_va);
  if (depth && depth->depth) {
    // Port 17 (rr6-nx 2026-11-02, rr6_depth_covers_colour): a colour target larger than the depth surface under it.
    static const bool grow = REXCVAR_GET(renut_depth_covers_colour);
    if (grow && t.color_count && depth->scale == t.colors[0]->scale &&
        (depth->width < t.colors[0]->width || depth->height < t.colors[0]->height)) [[unlikely]]
      depth = GrowDepthToColourLocked(depth_va, depth, t.colors[0]->width, t.colors[0]->height);
    t.depth = depth;
  }
  if (!t.color_count && !t.depth)
    return false;
  const HostSurface *first = t.color_count ? t.colors[0] : t.depth;
  t.width = first->width;
  t.height = first->height;
  t.scale = first->scale;
  // A pass over targets rendered at different scales (graphics_options) would
  // address them alike; the options pick only targets drawn on their own. The
  // post-processing buffers render at 1x with the scene's depth still bound,
  // untested (on the console too its pitch is not theirs), so only colors count.
  bool mixed = false;
  for (uint32_t i = 1; i < t.color_count; ++i)
    mixed = mixed || t.colors[i]->scale != t.scale;
  if (mixed) {
    static uint32_t logged = 0;
    if (LogLimited(logged, 8)) {
      RGPU_WARN("Draw binds color targets of different render scales ({}x{} at {:.3g}x)",
                first->width, first->height, t.scale.Factor());
    }
  }
  t.guest_width = d3d::SurfaceWidth(first->size_word);
  t.guest_height = d3d::SurfaceHeight(first->size_word);
  // sa2-nx (2026-10-20, diagnostic): a depth target smaller than the colour targets. The draw area and scissor follow
  // the first colour target; a pixel past the depth target's edge is undefined on D3D12 and a "ZT width violation"
  // GPU exception on Maxwell (the PC's GPU reset at 04:45 with it, from some process). Counted for the report.
  if (t.depth && t.color_count && (t.depth->width < t.width || t.depth->height < t.height)) {
    static uint32_t logged = 0;
    if (logged++ < 8)
      RGPU_WARN("Draw binds a depth target smaller than its colour target: colour {:08X} {}x{}, depth {:08X} {}x{}",
                t.colors[0]->guest_va, t.width, t.height, t.depth->guest_va, t.depth->width, t.depth->height);
  }
  return true;
}

// gpu_profile: draws into 't', by their host size and attachments.
uint32_t TargetsProfileLabel(const Targets &t) {
  HostSurface *first = t.color_count ? t.colors[0] : t.depth;
  const uint32_t variant = t.color_count ? (t.depth ? 1 : 0) : 2;
  uint32_t &label = first->profile_labels[variant];
  if (label == UINT32_MAX) {
    static const char *const kKinds[3] = {"color", "color+depth", "depth"};
    label = gpu_profile::Label(fmt::format("draws {}x{} {}", first->scale.Size(first->width),
                                           first->scale.Size(first->height), kKinds[variant]));
  }
  return label;
}

// banjo-nx (banjo_renut_diag_gpu_shaders, package 28b): the draw's pass split by its pixel shader and blending.
// me2-nx-deko (2026-11-06, 'quad'): the same split under "quads ..." for me2_renut_gpu_profile_quads.
uint32_t ShaderProfileLabel(const Targets &t, const ShaderRecord *ps, const PipelineKey &key, bool quad = false) {
  const uint32_t target = TargetsProfileLabel(t);
  // RB_BLENDCONTROL ONE / ZERO / ADD for colour and alpha (BlendDesc's no-blend case).
  const bool blended = key.color_count && (key.blend_control[0] & 0x1FFF1FFF) != 0x00010001;
  const uint64_t k = (uint64_t(target) << 44) ^ (ps ? ps->hash : 0x5A5A5A5Au) ^ (blended ? (1ull << 63) : 0) ^
                     (quad ? (1ull << 62) : 0);
  static std::unordered_map<uint64_t, uint32_t> labels;
  if (auto it = labels.find(k); it != labels.end())
    return it->second;
  const char *prefix = quad ? "quads " : "";
  const std::string name = ps ? fmt::format("{}{} | PS {:016X}{}", prefix, gpu_profile::Name(target), ps->hash,
                                            blended ? " blended" : "")
                              : fmt::format("{}{} | no pixel shader", prefix, gpu_profile::Name(target));
  const uint32_t label = gpu_profile::Label(name);
  labels.emplace(k, label);
  return label;
}

// me2-nx-deko (2026-11-06, GPU profile): while set, the kind BindTargets marks instead of the targets' "draws" one.
// Clears and the 7e3 alias sync marked their kind and then bound their targets, which re-marked "draws WxH": their
// GPU time was reported as draws (and "clears" / "EDRAM 7e3 alias sync" stayed near zero).
uint32_t g_profile_hold = 0;
struct ProfileHold {
  uint32_t previous;
  explicit ProfileHold(uint32_t label) : previous(g_profile_hold) { g_profile_hold = label; }
  ~ProfileHold() { g_profile_hold = previous; }
};

// me2-nx-deko (2026-11-06, me2_renut_gpu_profile_quads): the GPU profile's kind of a draw. With the cvar, draws of at
// most 6 vertices (full-screen passes: UE3's EDRAM restores, deferred light / shadow projections, post, copies) get a
// kind by pixel shader ("quads ..."), the other draws keep their target's; a timestamp only where the kind changes.
uint32_t DrawProfileLabel(const DrawCall &call, const Targets &t, const ShaderRecord *ps, const PipelineKey &key) {
  if (banjo::renut_gpu::DiagGpuShadersOn())
    return ShaderProfileLabel(t, ps, key);
  static const bool quads = REXCVAR_GET(me2_renut_gpu_profile_quads);
  const u32 n = call.up_vertices ? call.up_vertex_count : call.count;
  if (quads && !call.tessellation && n && n <= 6)
    return ShaderProfileLabel(t, ps, key, true);
  return TargetsProfileLabel(t);
}

// me2-nx-deko (2026-11-07, me2_deko3d_zcull_invalidate): a console-only halo around characters after a docked/handheld
// switch (render scale 0.75x <-> 0.667x): gone with zcull off (banjo_deko3d_zcull = false) but the GPU time doubled
// (46 ms vs ~20). deko3d drops its Zcull data only when a depth target of another GPU address is bound (MME
// ConditionalZcullInvalidate on the IOVA): a depth image of another size can keep culling with stale data. Modes (after
// a framebuffer bind with a depth target, deko3d only): 0 never, 1 once after each render-scale change, 2 at the first
// depth bind of every frame, 3 at every depth bind.
REXCVAR_DEFINE_INT32(me2_deko3d_zcull_invalidate, 0, "ME2/Renderer",
                     "deko3d Zcull data dropped: 0 never, 1 once after a render-scale change (docked/handheld switch), "
                     "2 at the first depth bind of each frame, 3 at every depth bind")
    .range(0, 3)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace {
void ZcullAfterDepthBindLocked(plume::RenderCommandList *cmd) {
#if defined(PLUME_DEKO3D)
  static const int32_t mode = REXCVAR_GET(me2_deko3d_zcull_invalidate);
  if (!mode || !IsDeko3D() || !cmd || !banjo::renut_gpu::Deko3DZcullOn())
    return;
  static uint64_t seen_changes = 0, last_frame = ~uint64_t(0), invalidations = 0;
  bool now = mode == 3;
  const uint64_t changes = ResolutionChangesLocked();
  if (changes != seen_changes) {
    seen_changes = changes;
    now = true;
    RGPU_WARN("[zcull] render scale changed: Zcull data dropped (me2_deko3d_zcull_invalidate {}, {} so far)", mode,
              invalidations + 1);
  }
  if (mode == 2) {
    const uint64_t frame = TextureFrameLocked();
    if (frame != last_frame) {
      last_frame = frame;
      now = true;
    }
  }
  if (now) {
    ++invalidations;
    banjo::renut_gpu::record::Deko3DInvalidateZcull(cmd);
  }
#else
  (void)cmd;
#endif
}
}  // namespace

bool BindTargets(const Targets &t) {
  if (t.depth && t.depth->handed)
    DepthHandOverBeforeBindLocked(t.depth, nullptr, 0);  // banjo-nx (2026-10-19, banjo_deko3d_depth_handover)
  for (uint32_t i = 0; i < t.color_count; ++i)  // me2-nx-deko (2026-11-06, me2_renut_color_handover)
    if (t.colors[i] && t.colors[i]->handed)
      ColorHandOverBeforeBindLocked(t.colors[i], false);
  // banjo-nx: with banjo_renut_diag_gpu_shaders the draw marks its own label (ShaderProfileLabel), the pass's name
  // in it, which saves a timestamp a draw.
  if (!banjo::renut_gpu::DiagGpuShadersOn() && gpu_profile::Timed())
    gpu_profile::Mark(State(), g_profile_hold ? g_profile_hold : TargetsProfileLabel(t));
  for (uint32_t i = 0; i < t.color_count; ++i)
    TransitionSurfaceLocked(t.colors[i], plume::RenderTextureLayout::COLOR_WRITE);
  if (t.depth)
    TransitionSurfaceLocked(t.depth, plume::RenderTextureLayout::DEPTH_WRITE);
  // sa2-nx (2026-10-20, sa2_renut_chain_reuse): the last bind's framebuffer again for the same surfaces while no target
  // was built, retired or rebound (their generations with it) and no framebuffer retired: GetFramebufferLocked would
  // find that one.
  struct FramebufferReuse {
    HostSurface *colors[d3d::kMaxRenderTargets] = {};
    uint32_t count = 0;
    HostSurface *depth = nullptr;
    uint64_t surface_epoch = 0, framebuffer_epoch = 0;
    plume::RenderFramebuffer *framebuffer = nullptr;
  };
  static FramebufferReuse last;
  static const bool fb_reuse = REXCVAR_GET(sa2_renut_chain_reuse);
  static const bool fb_verify = fb_reuse && REXCVAR_GET(sa2_renut_chain_reuse_verify);
  const uint64_t surface_epoch = SurfaceEpochLocked(), framebuffer_epoch = FramebufferEpochLocked();
  bool same = fb_reuse && last.framebuffer && last.count == t.color_count && last.depth == t.depth &&
              last.surface_epoch == surface_epoch && last.framebuffer_epoch == framebuffer_epoch;
  for (uint32_t i = 0; same && i < t.color_count; ++i)
    same = last.colors[i] == t.colors[i];
  plume::RenderFramebuffer *framebuffer = nullptr;
  if (same) {
    framebuffer = last.framebuffer;
    if (fb_verify) {
      plume::RenderFramebuffer *made = GetFramebufferLocked(t.colors, t.color_count, t.depth);
      if (made != framebuffer) {
        static uint32_t logged = 0;
        if (logged++ < 8)
          RGPU_WARN("sa2_renut_chain_reuse_verify: the reused framebuffer differs from the one looked up");
        framebuffer = made;
      }
    }
  } else {
    framebuffer = GetFramebufferLocked(t.colors, t.color_count, t.depth);
    if (fb_reuse) {
      for (uint32_t i = 0; i < d3d::kMaxRenderTargets; ++i)
        last.colors[i] = i < t.color_count ? t.colors[i] : nullptr;
      last.count = t.color_count;
      last.depth = t.depth;
      last.surface_epoch = SurfaceEpochLocked();
      last.framebuffer_epoch = FramebufferEpochLocked();
      last.framebuffer = framebuffer;
    }
  }
  if (!framebuffer)
    return false;
  if (banjo::renut_gpu::ResolveTraceOn() && g_bound.framebuffer != framebuffer) {
    RGPU_INFO("[trace] targets: {} draws before; now {} colour {:08X} {:08X} ({}x{} fmt {} samples {}), depth {:08X} "
              "({}x{} samples {})",
              g_trace_draws, t.color_count, t.color_count ? t.colors[0]->guest_va : 0,
              t.color_count > 1 ? t.colors[1]->guest_va : 0, t.color_count ? t.colors[0]->width : 0,
              t.color_count ? t.colors[0]->height : 0, t.color_count ? u32(t.colors[0]->format) : 0,
              t.color_count ? u32(t.colors[0]->samples) : 0, t.depth ? t.depth->guest_va : 0,
              t.depth ? t.depth->width : 0, t.depth ? t.depth->height : 0, t.depth ? u32(t.depth->samples) : 0);
    g_trace_draws = 0;
  }
  if (g_bound.framebuffer != framebuffer) {
    State().command_list->setFramebuffer(framebuffer);
    g_bound.framebuffer = framebuffer;
    if (t.depth)
      ZcullAfterDepthBindLocked(State().command_list);
  }
  return true;
}

// A draw's host viewport and scissor. The game's D3D sets the viewport one of
// two ways (N&B database):
// - D3DDevice_SetViewport (0x82222F20) writes scale w/2, -h/2, maxZ - minZ
//   and offset x + w/2, y + h/2, minZ, all enabled in PA_CL_VTE_CNTL: the
//   host viewport is that rectangle, and the shaders pass positions through.
// - D3DRS_VIEWPORTENABLE false (SetRenderState_ViewportEnable, 0x82205A80)
//   disables the transform (and clipping): the vertices are in pixels. The
//   host viewport then covers the target, and the vertex shader maps the
//   pixels to clip space itself (screen_space; any enabled part of the
//   transform comes along as screen_scale / screen_offset).
struct ViewportState {
  // Host pixels (Targets::scale).
  plume::RenderViewport viewport;
  plume::RenderRect scissor;
  // The viewport's size in guest pixels, which screen-space positions and
  // point sizes are in.
  float guest_size[2] = {};
  bool screen_space = false;
  float screen_scale[2] = {1.0f, 1.0f};
  float screen_offset[2] = {0.0f, 0.0f};
  // Guest pixels (Renut upstream 574b488): the pixel position (VPOS) the GPU gives the pixel shader is in the
  // coordinates of the EDRAM it renders to. While tiling that is one tile, and N&B adds the tile's corner back from a
  // per-tile constant (the deferred shadow pass, vs_f6965212d74a7552 / ps_d86a35e4f2b956b3: c0.x = 384 in the lower
  // tile). The host renders every tile into one target, so a draw predicated to one tile has its position made
  // relative to that tile.
  float pixel_origin[2] = {0.0f, 0.0f};
};

// The screen rect of the one tile a draw is predicated to while tiling
// (SetTilesLocked); false for a draw that runs in more tiles, or none.
bool PredicatedTile(const GuestDevice &device, ClearRect &rect) {
  if (g_tiles.size() < 2)
    return false;
  u32 mask = device.U32(d3d::kDeviceOffsetPredication);
  mask = (mask ? mask : ~0u) & g_replay_predication;
  int32_t tile = -1;
  for (size_t i = 0; i < g_tiles.size() && i < 16; ++i) {
    if (!(mask & (3u << (2 * i))))
      continue;
    if (tile >= 0)
      return false;
    tile = int32_t(i);
  }
  if (tile < 0)
    return false;
  rect = g_tiles[tile];
  return true;
}

ViewportState ComputeViewportSlow(const GuestDevice &device, const Targets &t);

// banjo-nx (2026-10-19, render-thread proposal 8): the last draw's viewport again when everything ComputeViewportSlow
// reads is the same: the device words (VteControl, the six viewport values, ModeControl, WindowOffset, the window
// scissor, 0x29C0), the predicated tile (worked out first: it reads the replay's predication and the tiles), the
// targets' sizes and scale, and the half-pixel switch.
#if defined(MGR_RENUT_RENDERER)
// Diagnostic (mgr_renut_diag_raster_override 4096): from the first draw of vertex shader 8EB53C95985A1F5F in a frame
// past 1500, the colour target's lit pixels and the depth range at each change of depth control (up to 12 checkpoints),
// read back a few frames later.
void MgrDepthProbe(uint64_t vs_hash, u32 depth_control, HostSurface *depth, HostSurface *color) {
  constexpr int kSlots = 12;
  static int stage = 0, used = 0;
  static uint64_t frame = 0;
  static u32 last_dc = 0;
  struct Slot {
    std::unique_ptr<plume::RenderBuffer> depth, colour;
    u32 dw = 0, dh = 0, drow = 0, cw = 0, ch = 0, crow = 0, dc = 0, draw = 0;
  };
  static Slot slots[kSlots];
  static u32 draws = 0;
  auto &s = State();
  auto copy = [&](Slot &k) {
    k.dc = depth_control;
    k.draw = draws;
    k.dw = depth->scale.Size(depth->width);
    k.dh = depth->scale.Size(depth->height);
    k.drow = (k.dw + 63) & ~63u;
    k.depth = s.device->createBuffer(plume::RenderBufferDesc::ReadbackBuffer(uint64_t(k.drow) * k.dh * 4));
    TransitionSurfaceLocked(depth, plume::RenderTextureLayout::COPY_SOURCE);
    s.command_list->copyTextureRegion(
        plume::RenderTextureCopyLocation::PlacedFootprint(k.depth.get(), plume::RenderFormat::R32_FLOAT, k.dw, k.dh, 1, k.drow),
        plume::RenderTextureCopyLocation::Subresource(depth->texture.get()));
    if (color && plume::RenderFormatSize(color->format) == 4) {
      k.cw = color->scale.Size(color->width);
      k.ch = color->scale.Size(color->height);
      k.crow = (k.cw + 63) & ~63u;
      k.colour = s.device->createBuffer(plume::RenderBufferDesc::ReadbackBuffer(uint64_t(k.crow) * k.ch * 4));
      TransitionSurfaceLocked(color, plume::RenderTextureLayout::COPY_SOURCE);
      s.command_list->copyTextureRegion(
          plume::RenderTextureCopyLocation::PlacedFootprint(k.colour.get(), color->format, k.cw, k.ch, 1, k.crow),
          plume::RenderTextureCopyLocation::Subresource(color->texture.get()));
    }
  };
  if (stage == 0 && vs_hash == 0x8EB53C95985A1F5Full && TextureFrameLocked() > 1500) {
    stage = 1;
    frame = TextureFrameLocked();
  }
  if (stage == 1) {
    ++draws;
    if (TextureFrameLocked() != frame || used == kSlots) {
      stage = 2;
    } else if (used == 0 || depth_control != last_dc) {
      last_dc = depth_control;
      copy(slots[used++]);
    }
  }
  if (stage == 2 && TextureFrameLocked() >= frame + 6) {
    stage = 3;
    for (int i = 0; i < used; ++i) {
      Slot &k = slots[i];
      u32 zero = 0, lit = 0;
      float lo = 1e30f, hi = -1e30f;
      if (const auto *f = static_cast<const float *>(k.depth->map())) {
        for (u32 y = 0; y < k.dh; ++y)
          for (u32 x = 0; x < k.dw; ++x) {
            const float v = f[size_t(y) * k.drow + x];
            if (v == 0.0f) ++zero;
            lo = std::min(lo, v);
            hi = std::max(hi, v);
          }
        k.depth->unmap();
      }
      if (k.colour) {
        if (const auto *c = static_cast<const uint8_t *>(k.colour->map())) {
          for (u32 y = 0; y < k.ch; ++y)
            for (u32 x = 0; x < k.cw; ++x) {
              const uint8_t *px = c + (size_t(y) * k.crow + x) * 4;
              if (px[0] > 8 || px[1] > 8 || px[2] > 8)
                ++lit;
            }
          k.colour->unmap();
        }
      }
      RGPU_INFO("[mgr-probe] before draw +{} dc {:08X}: depth zero {} min {} max {}; colour {}x{} lit {}", k.draw - 1,
                k.dc, zero, lo, hi, k.cw, k.ch, lit);
    }
  }
}
#endif

// me2-nx-deko: the guest's MSAA mode of the draw's targets (RB_SURFACE_INFO bits 16-17: 0 1x, 1 2x, 2 4x), whatever the
// host draws them with (me2_renut_no_game_msaa).
u32 GuestMsaaOf(const Targets &t) {
  const HostSurface *first = t.color_count ? t.colors[0] : t.depth;
  return first ? (first->info_word >> 16) & 3 : 0;
}

uint64_t g_edram_write_seq = 0;
// ME2 (2026-10-28): the newest write_seq given to a colour surface of each EDRAM format (color_info bits 16-19). Lets
// SyncEdramAliasLocked return before walking every target twice (ColorAliasesLocked) on each draw into the HDR scene:
// no surface of the other view's format written after the target = nothing to carry over. Console: 4.8 % of Renut.
uint64_t g_format_write_seq[16] = {};
inline void NoteWriteSeq(const HostSurface *surface) {
  uint64_t &newest = g_format_write_seq[(surface->color_info >> 16) & 0xF];
  newest = std::max(newest, surface->write_seq);
}

// me2-nx-deko (2026-10-25, me2_renut_edram_7e3_alias): ME2 (UE3) keeps its HDR scene in EDRAM as 2_10_10_10_FLOAT (7e3).
// Before each shadowed light it resolves the scene, draws the light's shadows into the same EDRAM through an 8888 view
// (cleared white), then writes the scene back through a 2_10_10_10 view: the shader stores the resolved 7e3 bits as
// unorm, and the next lights blend onto the float view, which reads those bits as 7e3. Renut keeps a host target per
// format, so the restore went to the unorm one and the lights drew onto the white clear: the main menu washed out.
// The resolve before the shadows reads the scene through that 2_10_10_10 view too (its 7e3 bits, which the restore
// writes back). So before either view is drawn to or resolved, the other one's content over the same EDRAM, when
// written later, is carried over: 2_10_10_10 decoded into 7e3, 7e3 encoded into 2_10_10_10.
void SyncEdramAliasLocked(HostSurface *target) {
  const u32 target_format = target ? (target->color_info >> 16) & 0xF : 0;
  if (!target || target->depth || (target_format != 2 && target_format != 3) ||
      target->samples != plume::RenderSampleCount::COUNT_1 || !REXCVAR_GET(me2_renut_edram_7e3_alias))
    return;
  const u32 source_format = target_format == 3 ? 2 : 3;
  if (g_format_write_seq[source_format] <= target->write_seq)
    return;  // no surface of the other view's format written after this one
  static std::vector<HostSurface *> found;
  ColorAliasesLocked(target, found);
  HostSurface *source = nullptr;
  uint64_t newest = target->write_seq;
  for (HostSurface *alias : found) {
    if (alias->write_seq > newest) {
      newest = alias->write_seq;
      source = alias;
    }
  }
  // Only when the newest content is the other view's (a clear reaches every view with the same order).
  if (!source || ((source->color_info >> 16) & 0xF) != source_format ||
      source->samples != plume::RenderSampleCount::COUNT_1 ||
      source->scale.code != target->scale.code)
    return;
  auto &s = State();
  const uint32_t slot = SurfaceSampleSlotLocked(source);
  if (slot == kInvalidDescriptor || !s.resolve_copy_ps)
    return;
  static const uint32_t kProfileLabel = gpu_profile::Label("EDRAM 7e3 alias sync");  // me2-nx-deko (2026-10-28)
  gpu_profile::Mark(s, kProfileLabel);
  auto &pipeline = s.resolve_copy_pipelines[uint32_t(target->format)];
  if (!pipeline) {
    plume::RenderGraphicsPipelineDesc desc;
    desc.pipelineLayout = s.utility_layout.get();
    desc.vertexShader = s.present_vs.get();
    desc.pixelShader = s.resolve_copy_ps.get();
    desc.primitiveTopology = plume::RenderPrimitiveTopology::TRIANGLE_LIST;
    desc.cullMode = plume::RenderCullMode::NONE;
    desc.renderTargetCount = 1;
    desc.renderTargetFormat[0] = target->format;
    desc.renderTargetBlend[0] = plume::RenderBlendDesc::Copy();
    desc.depthTargetFormat = plume::RenderFormat::UNKNOWN;
    pipeline = s.device->createGraphicsPipeline(desc);
    if (!pipeline)
      return;
    pipeline->setName("renut resolve copy");
  }
  TransitionSurfaceLocked(source, plume::RenderTextureLayout::SHADER_READ);
  Targets t;
  t.colors[t.color_count++] = target;
  t.width = std::min(target->width, source->width);
  t.height = std::min(target->height, source->height);
  t.scale = target->scale;
  {
    const ProfileHold hold(kProfileLabel);  // me2-nx-deko (2026-11-06)
    if (!BindTargets(t))
      return;
  }
  plume::RenderCommandList *cmd = s.command_list;
  const plume::RenderRect host = ScaleRect(plume::RenderRect(0, 0, int32_t(t.width), int32_t(t.height)), t.scale);
  cmd->setViewports(plume::RenderViewport(0.0f, 0.0f, float(host.right), float(host.bottom)));
  cmd->setScissors(host);
  cmd->setGraphicsPipelineLayout(s.utility_layout.get());
  cmd->setPipeline(pipeline.get());
  cmd->setGraphicsDescriptorSet(s.texture_set.get(), 0);
  cmd->setGraphicsDescriptorSet(s.sampler_set.get(), 1);
  UtilityPush push{};
  push.scale[0] = push.scale[1] = 1.0f;
  push.texture_index = slot;
  push.sampler_index = kPointClampSamplerSlot;
  push.param1 = target_format == 3 ? 1.0f : 2.0f;  // resolve_copy_ps: decode 7e3 from the unorm bits, or encode
  cmd->setGraphicsPushConstants(0, &push, 0, sizeof(push));
  cmd->drawInstanced(3, 1, 0, 0);
  ++target->writes;
  target->write_seq = source->write_seq;
  NoteWriteSeq(target);
  static uint32_t logged = 0;
  if (logged++ < 4)
    RGPU_INFO("[me2] EDRAM {:08X}: {} ({}x{})", target->color_info,
              target_format == 3 ? "2_10_10_10 content decoded into the 7e3 view" : "7e3 content encoded into the "
              "2_10_10_10 view", t.width, t.height);
  g_bound.framebuffer = nullptr;
  g_bound.pipeline = nullptr;
  g_bound.layout = false;
  g_bound.viewport_set = false;
}

}  // namespace

// me2-nx-deko (2026-10-28, me2_renut_ui_tonemap_low, surfaces.cpp UiPendingFlushLocked): the final pass's target of a
// surface ('high') filled from what the tonemap drew into its scene-scale target ('low'): FXAA at the scene's size into
// a texture of exactly that size, then FSR 1 EASU over it into 'high'. The HUD / menus then draw over 'high'.
bool UiUpscaleSurfaceLocked(HostSurface *low, HostSurface *high) {
  auto &s = State();
  if (!low || !high || low == high || low->depth || high->depth || !s.fsr_easu_ps || !s.present_vs)
    return false;
  TransitionSurfaceLocked(low, plume::RenderTextureLayout::SHADER_READ);
  const uint32_t low_slot = SurfaceSampleSlotLocked(low);
  if (low_slot == kInvalidDescriptor)
    return false;
  const uint32_t low_w = low->scale.Size(low->width), low_h = low->scale.Size(low->height);
  static const uint32_t kProfileLabel = gpu_profile::Label("final pass FXAA");
  gpu_profile::Mark(s, kProfileLabel);
  HostTexture *aa = UiFxaaSurfaceLocked(low_slot, low->format, low_w, low_h, low->scale);
  if (!aa)
    return false;
  TransitionTextureLocked(aa, plume::RenderTextureLayout::SHADER_READ);
  // me2_renut_ui_upscale(_ab_s): EASU or bilinear for this frame.
  static const int32_t upscale_cvar = REXCVAR_GET(me2_renut_ui_upscale);
  static const int32_t upscale_ab_s = REXCVAR_GET(me2_renut_ui_upscale_ab_s);
  bool bilinear = upscale_cvar == 1 || !s.present_ps;
  if (upscale_ab_s > 0 && s.present_ps) {
    static const auto ab_start = std::chrono::steady_clock::now();
    const auto secs = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - ab_start).count();
    if ((secs / upscale_ab_s) & 1)
      bilinear = !bilinear;
  }
  static int last_mode = -1;
  if (int(bilinear) != last_mode) {
    last_mode = int(bilinear);
    RGPU_INFO("[me2-ui] final pass upscale now {} (me2_renut_ui_upscale {}, me2_renut_ui_upscale_ab_s {})",
              bilinear ? "bilinear" : "FSR 1 EASU", upscale_cvar, upscale_ab_s);
  }
  static const uint32_t kEasuProfileLabel = gpu_profile::Label("final pass EASU");
  static const uint32_t kBilinearProfileLabel = gpu_profile::Label("final pass bilinear");
  static std::unordered_map<uint32_t, std::unique_ptr<plume::RenderPipeline>> pipelines;
  auto &pipeline = pipelines[uint32_t(high->format) | (bilinear ? 0x80000000u : 0u)];
  if (!pipeline) {
    plume::RenderGraphicsPipelineDesc desc;
    desc.pipelineLayout = s.utility_layout.get();
    desc.vertexShader = s.present_vs.get();
    desc.pixelShader = bilinear ? s.present_ps.get() : s.fsr_easu_ps.get();
    desc.primitiveTopology = plume::RenderPrimitiveTopology::TRIANGLE_LIST;
    desc.cullMode = plume::RenderCullMode::NONE;
    desc.renderTargetCount = 1;
    desc.renderTargetFormat[0] = high->format;
    desc.renderTargetBlend[0] = plume::RenderBlendDesc::Copy();
    desc.depthTargetFormat = plume::RenderFormat::UNKNOWN;
    pipeline = s.device->createGraphicsPipeline(desc);
    if (!pipeline)
      return false;
    pipeline->setName(bilinear ? "renut final pass tonemap (bilinear)" : "renut final pass tonemap (FSR 1 EASU)");
  }
  Targets t;
  t.colors[t.color_count++] = high;
  t.width = high->width;
  t.height = high->height;
  t.scale = high->scale;
  if (!BindTargets(t))
    return false;
  // After the bind: binding the target marks the pass's own label ("draws WxH color"), which took this time before.
  gpu_profile::Mark(s, bilinear ? kBilinearProfileLabel : kEasuProfileLabel);
  plume::RenderCommandList *cmd = s.command_list;
  const plume::RenderRect host = ScaleRect(plume::RenderRect(0, 0, int32_t(t.width), int32_t(t.height)), t.scale);
  cmd->setViewports(plume::RenderViewport(0.0f, 0.0f, float(host.right), float(host.bottom)));
  cmd->setScissors(host);
  cmd->setGraphicsPipelineLayout(s.utility_layout.get());
  cmd->setPipeline(pipeline.get());
  cmd->setGraphicsDescriptorSet(s.texture_set.get(), 0);
  cmd->setGraphicsDescriptorSet(s.sampler_set.get(), 1);
  UtilityPush push{};
  push.scale[0] = push.scale[1] = 1.0f;
  push.texture_index = aa->slot;
  push.sampler_index = kLinearClampSamplerSlot;
  push.param0 = float(host.right);
  push.param1 = float(host.bottom);
  if (bilinear) {
    // present_ps: one bilinear sample; param0 = 1 (no output gamma), param1 = 0 (no gamma ramp).
    push.param0 = 1.0f;
    push.param1 = 0.0f;
    cmd->setGraphicsPushConstants(0, &push, 0, sizeof(push));
  } else {
    const EasuPush easu{push, MakeEasuConstants(aa->alloc_width, aa->alloc_height,
                                              uint32_t(host.right), uint32_t(host.bottom))};
    cmd->setGraphicsPushConstants(0, &easu, 0, sizeof(easu));
  }
  cmd->drawInstanced(3, 1, 0, 0);
  ++high->writes;
  high->write_seq = ++g_edram_write_seq;
  NoteWriteSeq(high);
  TakeUtilityPassDrawnLocked();  // the FXAA pass's flag: the state is reset here
  g_bound.framebuffer = nullptr;
  g_bound.pipeline = nullptr;
  g_bound.layout = false;
  g_bound.viewport_set = false;
  static uint32_t logged = 0;
  if (logged++ < 4)
    RGPU_INFO("[me2-ui] tonemap at {}x{}, FXAA + FSR 1 EASU -> {}x{} for the HUD (me2_renut_ui_tonemap_low)", low_w,
              low_h, host.right, host.bottom);
  return true;
}

namespace {

ViewportState ComputeViewport(const GuestDevice &device, const Targets &t) {
  const d3d::Device &dev = device.dev();
  const d3d::ValuesPacket &v = dev.m_ValuesPacket;
  ClearRect tile{};
  const bool one_tile = PredicatedTile(device, tile);
  u32 key[24];
  key[0] = dev.m_ControlPacket.VteControl;
  std::memcpy(&key[1], &v.VportXScale, 4);
  std::memcpy(&key[2], &v.VportXOffset, 4);
  std::memcpy(&key[3], &v.VportYScale, 4);
  std::memcpy(&key[4], &v.VportYOffset, 4);
  std::memcpy(&key[5], &v.VportZScale, 4);
  std::memcpy(&key[6], &v.VportZOffset, 4);
  key[7] = u32(dev.m_ControlPacket.ModeControl);
  key[8] = dev.m_WindowPacket.WindowOffset;
  key[9] = dev.m_WindowPacket.WindowScissorTL;
  key[10] = dev.m_WindowPacket.WindowScissorBR;
  key[11] = device.U32(0x29C0);
  key[12] = u32(one_tile) | (banjo::renut_gpu::HalfPixelOffsetOn() ? 2u : 0u);
  key[13] = one_tile ? u32(tile.x1) : 0;
  key[14] = one_tile ? u32(tile.y1) : 0;
  key[15] = one_tile ? u32(tile.x2) : 0;
  key[16] = one_tile ? u32(tile.y2) : 0;
  key[17] = t.width;
  key[18] = t.height;
  key[19] = t.guest_width;
  key[20] = t.guest_height;
  key[21] = t.scale.code;
  key[22] = GuestMsaaOf(t) | (REXCVAR_GET(me2_renut_msaa_viewport_fix) ? 4u : 0u);
  key[23] = 0;
  static u32 last_key[24];
  static ViewportState last;
  static bool valid = false;
  if (valid && std::memcmp(key, last_key, sizeof(key)) == 0)
    return last;
  last = ComputeViewportSlow(device, t);
  std::memcpy(last_key, key, sizeof(key));
  valid = true;
  return last;
}

ViewportState ComputeViewportSlow(const GuestDevice &device, const Targets &t) {
  const d3d::Device &dev = device.dev();
  const u32 vte = dev.m_ControlPacket.VteControl;
  const d3d::ValuesPacket &v = dev.m_ValuesPacket;
  const float xs = (vte & 0x01) ? float(v.VportXScale) : 1.0f;
  float xo = (vte & 0x02) ? float(v.VportXOffset) : 0.0f;
  const float ys = (vte & 0x04) ? float(v.VportYScale) : 1.0f;
  float yo = (vte & 0x08) ? float(v.VportYOffset) : 0.0f;
  const float zs = (vte & 0x10) ? float(v.VportZScale) : 1.0f;
  const float zo = (vte & 0x20) ? float(v.VportZOffset) : 0.0f;

  // PA_SU_SC_MODE_CNTL.vtx_window_offset_enable adds PA_SC_WINDOW_OFFSET.
  int32_t wx = 0, wy = 0;
  if (u32(dev.m_ControlPacket.ModeControl) & 0x10000) {
    const u32 offset = dev.m_WindowPacket.WindowOffset;
    wx = int32_t(offset << 17) >> 17;
    wy = int32_t(offset << 1) >> 17;
    xo += float(wx);
    yo += float(wy);
  }
  // A draw predicated to one tile renders into that tile's EDRAM only, which
  // the GPU resolves to the tile's rect of the screen: it is cut to the rect.
  // Most such draws are in the tile's own coordinates, a viewport the size of
  // the tile-sized surface (N&B's per-tile scene command buffers: the vehicle
  // parts), which the host offsets to the rect. A viewport larger than that
  // surface addresses the whole screen (N&B's water, sub_823BA228, drawn once
  // per tile with a full-screen viewport and that tile's constants): it stays.
  ClearRect tile_rect{};
  const bool one_tile = PredicatedTile(device, tile_rect);
  const bool screen_wide = one_tile && (vte & 0x0F) == 0x0F && t.guest_width && t.guest_height &&
                           (2.0f * xs > float(t.guest_width) + 0.5f ||
                            -2.0f * ys > float(t.guest_height) + 0.5f);
  // Port 546 (fnxf_xiii-2, 2026-11-10, renut_tile_window_coords): with the transform off altogether (vte & 0x0F == 0) the
  // positions are window coordinates whatever the viewport holds; on the console the per-tile window offset moves each
  // tile's window by its corner, so the same full-screen quad lands in every tile. FF XIII-2's post passes (1280x720, two
  // tiles) left the tile-sized surface's viewport set; taken as tile-local, the second tile's quad moved by the tile's
  // corner and the left half of the picture showed in both halves of the screen.
  static const bool window_coords_on = REXCVAR_GET(renut_tile_window_coords);
  const bool window_coords = TileWindowCoords(one_tile, screen_wide, window_coords_on, vte);  // tile_rules.h
  if (window_coords) {
    static std::atomic<uint32_t> told{0};
    if (told.fetch_add(1, std::memory_order_relaxed) < 4)
      RGPU_INFO("[tiles] a one-tile draw with the viewport transform off (vte {:#x}, tile at {},{}) kept in screen "
                "coordinates (renut_tile_window_coords)", vte, tile_rect.x1, tile_rect.y1);
  }
  const bool tile_local = one_tile && !screen_wide && !window_coords;
  int32_t tx = 0, ty = 0;
  if (tile_local) {
    tx = tile_rect.x1;
    ty = tile_rect.y1;
  }
  xo += float(tx);
  yo += float(ty);

  ViewportState vs;
  if (one_tile) {  // Renut upstream 574b488 (the Jinjo Bingo silhouette)
    vs.pixel_origin[0] = float(tile_rect.x1);
    vs.pixel_origin[1] = float(tile_rect.y1);
  }
  const float min_z = std::clamp(zo, 0.0f, 1.0f), max_z = std::clamp(zo + zs, 0.0f, 1.0f);
  // banjo-nx (2026-10-18, banjo_renut_half_pixel_offset): PA_SU_VTX_CNTL.pix_center (device 0x29C0 bit 0, which
  // D3DRS_HALFPIXELOFFSET sets) 0 puts the pixel centres at integer window coordinates (D3D9's), so the GPU's window
  // positions are the host's plus half a pixel, as Xenia offsets the viewport (draw_util). Without it everything drew
  // half a pixel up-left; the depth of field's 320x180 passes, whose blur taps are one-sided, shifted their result a
  // whole texel: the orange halo above Kazooie's crest. Not in the scissor (whole pixels).
  const float pixel_center = (banjo::renut_gpu::HalfPixelOffsetOn() && !(device.U32(0x29C0) & 1)) ? 0.5f : 0.0f;
  // me2-nx-deko (2026-10-25, me2_renut_msaa_viewport_fix): the Xbox 360's Direct3D moves the viewport of a 2x target by
  // (-1/4, +1/4) pixel, for the Xenos's own 2x sample positions (captured: ME2's base pass at 0.25, 0.75 where its 1x
  // passes are at 0.5, 0.5). The host's samples are elsewhere, so the 2x scene landed a quarter pixel off the 1x
  // lighting passes that test GREATER_EQUAL against its depth: on every slope one side of a face failed (half-black
  // faces, shadows on walls). Moved back, the 2x draws rasterise where the 1x ones do.
  float msaa_x = 0.0f, msaa_y = 0.0f;
  if (GuestMsaaOf(t) == 1 && REXCVAR_GET(me2_renut_msaa_viewport_fix)) {
    msaa_x = 0.25f;
    msaa_y = -0.25f;
  }
  xo += msaa_x;
  yo += msaa_y;
  // SetViewport's rectangle back from its scale and offset: x = offset - scale
  // and width = 2 * scale; y = offset + scale and height = -2 * scale (the
  // scale is negative: y goes down).
  vs.screen_space = (vte & 0x0F) != 0x0F || !(xs > 0.0f) || !(ys < 0.0f);
  if (!vs.screen_space) {
    vs.viewport = plume::RenderViewport(xo + pixel_center - xs, yo + pixel_center + ys, 2.0f * xs, -2.0f * ys,
                                        min_z, max_z);
  } else {
    vs.viewport = plume::RenderViewport(0.0f, 0.0f, float(t.width), float(t.height), min_z, max_z);
    vs.screen_scale[0] = xs;
    vs.screen_scale[1] = ys;
    vs.screen_offset[0] = xo + pixel_center;
    vs.screen_offset[1] = yo + pixel_center;
  }

  // PA_SC_WINDOW_SCISSOR_TL/BR: x 0-14, y 16-30.
  const u32 tl = dev.m_WindowPacket.WindowScissorTL;
  const u32 br = dev.m_WindowPacket.WindowScissorBR;
  int32_t sx1 = int32_t(tl & 0x7FFF) + wx + tx, sy1 = int32_t((tl >> 16) & 0x7FFF) + wy + ty;
  int32_t sx2 = int32_t(br & 0x7FFF) + wx + tx, sy2 = int32_t((br >> 16) & 0x7FFF) + wy + ty;
  // A target grown for tiling: D3D bounds the window scissor by the tile-sized
  // surface, and the GPU applies it per tile in window coordinates, so across
  // the tiles that bound covers the whole target (a one-tile draw is cut to
  // its tile below; one in tile coordinates has the bound offset there).
  if (!tile_local && t.guest_width && t.width > t.guest_width && sx2 >= int32_t(t.guest_width))
    sx2 = int32_t(t.width);
  if (!tile_local && t.guest_height && t.height > t.guest_height &&
      sy2 >= int32_t(t.guest_height))
    sy2 = int32_t(t.height);
  // A screen-space draw's clip space spans the whole target: what a partly
  // enabled transform would clip is cut by the scissor instead.
  if (vs.screen_space && (vte & 0x0F) == 0x0F) {
    sx1 = std::max(sx1, int32_t(std::floor(xo - std::fabs(xs))));
    sx2 = std::min(sx2, int32_t(std::ceil(xo + std::fabs(xs))));
    sy1 = std::max(sy1, int32_t(std::floor(yo - std::fabs(ys))));
    sy2 = std::min(sy2, int32_t(std::ceil(yo + std::fabs(ys))));
  }
  if (one_tile) {
    sx1 = std::max(sx1, tile_rect.x1);
    sy1 = std::max(sy1, tile_rect.y1);
    sx2 = std::min(sx2, tile_rect.x2);
    sy2 = std::min(sy2, tile_rect.y2);
  }
  sx1 = std::clamp(sx1, 0, int32_t(t.width));
  sy1 = std::clamp(sy1, 0, int32_t(t.height));
  sx2 = std::clamp(sx2, sx1, int32_t(t.width));
  sy2 = std::clamp(sy2, sy1, int32_t(t.height));

  // All of the above is in guest pixels; the host targets are t.scale times
  // that. Depth is not scaled.
  vs.guest_size[0] = vs.viewport.width;
  vs.guest_size[1] = vs.viewport.height;
  const float scale = t.scale.Factor();
  vs.viewport.x *= scale;
  vs.viewport.y *= scale;
  vs.viewport.width *= scale;
  vs.viewport.height *= scale;
  vs.scissor = ScaleRect(plume::RenderRect(sx1, sy1, sx2, sy2), t.scale);
  return vs;
}

// ---------------------------------------------------------------------------
// Constants
// ---------------------------------------------------------------------------

// Where a draw's float constant registers are (ReplayConstants).
struct FloatConstants {
  const u8 *state = nullptr;
  const u8 *running = nullptr;  // null: all in 'state'
  uint64_t set = 0;
  u32 offset = 0;  // of VertexShaderF or PixelShaderF in the device layout
  uint64_t *dirty = nullptr;    // ReplayConstants::vs_dirty / ps_dirty
  uint64_t replay = 0;

  const u8 *Register(u32 r) const {
    const bool own = !running || ((set >> (63 - r / 4)) & 1);
    return (own ? state : running) + offset + r * 16;
  }
};

FloatConstants DrawFloatConstants(const u8 *state, const ReplayConstants *replay, bool pixel) {
  FloatConstants c;
  c.state = state;
  c.offset = u32(offsetof(d3d::Device, m_Constants)) +
             u32(pixel ? offsetof(d3d::Constants, PixelShaderF) : offsetof(d3d::Constants, VertexShaderF));
  if (replay) {
    c.running = replay->running;
    c.set = pixel ? replay->ps_set : replay->vs_set;
    c.dirty = pixel ? replay->ps_dirty : replay->vs_dirty;
    c.replay = c.dirty ? replay->replay : 0;
  }
  return c;
}

// Float constants go by groups of four registers (64 bytes): the unit m_Pending
// marks dirty, and the one a replayed draw takes from its snapshot or from the
// running device (FloatConstants::Register), so a group's bytes are contiguous.
// Bit 63 - group, as in m_Pending.
constexpr u32 kConstantGroupBytes = 4 * 16;

// The groups holding a register the shader reads.
uint64_t UsedGroups(const u32 used[8]) {
  uint64_t groups = 0;
  for (u32 word = 0; word < 8; ++word) {
    for (u32 bits = used[word]; bits;) {
      const u32 k = u32(std::countr_zero(bits)) / 4;
      groups |= uint64_t(1) << (63 - (word * 8 + k));
      bits &= ~(0xFu << (k * 4));
    }
  }
  return groups;
}

// banjo-nx (2026-10-19, render-thread proposal 12): UsedGroups and the registers of those groups (an upload's 'valid')
// once per shader: 'used' is a shader's ShaderCacheEntry::floatConstants (static) or one of the two static masks, so
// its address names it.
struct GroupSummary {
  const u32 *used = nullptr;
  uint64_t groups = 0;
  u32 valid[8] = {};
  // banjo-nx (2026-10-19, render-thread proposal 10): the bytes an upload must hold for the shader: all 257 registers
  // (with the zero register 256 that indexed reads past the end reach) when it indexes (every register marked used),
  // else up to its last group.
  uint32_t bytes = 0;
};
GroupSummary g_group_summaries[512];

const GroupSummary &SummaryOf(const u32 used[8]) {
  const uintptr_t a = reinterpret_cast<uintptr_t>(used);
  GroupSummary &g = g_group_summaries[((a >> 3) ^ (a >> 12)) & 511];
  if (g.used != used) {
    g.groups = UsedGroups(used);
    for (u32 word = 0; word < 8; ++word) {
      const u32 word_groups = u32(g.groups >> (56 - word * 8)) & 0xFFu;  // group word * 8 at bit 7
      u32 valid = 0;
      for (u32 k = 0; k < 8; ++k) {
        if ((word_groups >> (7 - k)) & 1)
          valid |= 0xFu << (k * 4);
      }
      g.valid[word] = valid;
    }
    bool all = true;
    for (u32 word = 0; word < 8; ++word)
      all &= used[word] == ~0u;
    g.bytes = all ? kFloatConstantsUboBytes
          : g.groups ? (64u - u32(std::countr_zero(g.groups))) * u32(kConstantGroupBytes)  // last group + 1
                     : 16u;
    g.used = used;
  }
  return g;
}

// The registers of a group the shader reads, bit i = the group's register i.
u32 GroupRegisters(const u32 used[8], u32 group) {
  return (used[group / 8] >> (group % 8 * 4)) & 0xFu;
}

// The registers a shader reads ('used', ShaderCacheEntry::floatConstants) as a
// little-endian upload of all 256, reusing the last upload on this command list
// when it holds them with the same bytes. Only the groups holding a register
// the shader reads are written, whole: fixed-size copies the compiler keeps
// inline, where a run of registers at a time cost a branch per register.
UploadAllocation UploadFloatConstants(const FloatConstants &constants, const u32 used[8],
                                      ConstantUpload &last, const ShaderCacheEntry *entry) {
  // banjo-nx (banjo_gpu_literals_cbuf): the shader's literal registers it reads from the constant buffer hold its
  // literal values, as the console's Direct3D loads them at SetShader. An upload holding another shader's (or none) is
  // not reused for it.
  const ShaderCacheEntry *literals = entry && entry->literalCount ? entry : nullptr;
  bool reuse = bool(last.alloc) && (!literals || last.literals == literals);
  for (u32 word = 0; reuse && word < 8; ++word)
    reuse = !(used[word] & ~last.valid[word]);
  // Within the replay that last matched 'last', only groups written since can
  // differ (the running device is the same throughout a replay).
  const bool tracked = constants.replay && last.replay == constants.replay;
  const uint64_t dirty = tracked ? *constants.dirty : ~uint64_t(0);
  const GroupSummary &summary = SummaryOf(used);  // banjo-nx (2026-10-19, render-thread proposal 12)
  const uint64_t groups = summary.groups;
  // Only the registers the shader reads count: the rest of a group may be
  // another shader's, and differ.
  for (uint64_t check = reuse ? groups & dirty : 0; reuse && check; check &= check - 1) {
    const u32 group = 63 - u32(std::countr_zero(check));
    const u32 registers = GroupRegisters(used, group);
    const u8 *cached = last.bytes + group * kConstantGroupBytes;
    const u8 *guest = constants.Register(group * 4);
    uint64_t diff = 0;
    for (u32 i = 0; i < 4; ++i) {
      if (!((registers >> i) & 1))
        continue;
      uint64_t a[2], b[2];
      std::memcpy(a, cached + i * 16, 16);
      std::memcpy(b, guest + i * 16, 16);
      diff |= (a[0] ^ b[0]) | (a[1] ^ b[1]);
    }
    reuse = diff == 0;
  }
  if (reuse) {
    if (constants.replay && !tracked) {
      // Every register the draw reads now matches: keep just those, and
      // track the replay's writes from here.
      std::memcpy(last.valid, used, sizeof(last.valid));
      last.replay = constants.replay;
      *constants.dirty = 0;
    }
    return last.alloc;
  }

  // banjo-nx (2026-10-19, render-thread proposal 10): only the bytes the shader reads (its groups, its literal
  // registers; all of them when it indexes) are allocated, so only those are cleaned at the submit; the uniform buffer
  // stays bound at its full size, which the allocation keeps room for in the chunk. The registers past what is
  // allocated are never read by this shader (it reads only those in floatConstants, all of them when it indexes).
  uint32_t need = summary.bytes;
  if (literals) {
    for (u32 i = 0; i < literals->literalCount; ++i) {
      const ShaderLiteral &l = g_shaderLiterals[literals->literalOffset + i];
      if (l.reg < 256)
        need = std::max(need, (l.reg + 1) * 16u);
    }
  }
  UploadAllocation alloc = Video::UploadsLocked().AllocateWithRoom(need, kFloatConstantsUboBytes, 256);
  if (!alloc)
    return alloc;
  auto *out = static_cast<u8 *>(alloc.cpu);
  // banjo-nx (2026-10-18): register 256, zero (pass bonerow of tools/deko3d_glsl_opt.py), for a shader that indexes.
  if (need > 256 * 16)
    std::memset(out + 256 * 16, 0, kFloatConstantsUboBytes - 256 * 16);
  // The upload memory is write-combined: written in order, never read.
  for (uint64_t remaining = groups; remaining;) {
    const u32 group = u32(std::countl_zero(remaining));
    remaining &= ~(uint64_t(1) << (63 - group));
    u32 lanes[kConstantGroupBytes / 4];
    std::memcpy(lanes, constants.Register(group * 4), kConstantGroupBytes);
    std::memcpy(last.bytes + group * kConstantGroupBytes, lanes, kConstantGroupBytes);
    for (u32 &lane : lanes)
      lane = std::byteswap(lane);
    std::memcpy(out + group * kConstantGroupBytes, lanes, kConstantGroupBytes);
  }
  // Every register of those groups is in the upload, with the bytes it has
  // now.
  std::memcpy(last.valid, summary.valid, sizeof(last.valid));
  // banjo-nx (banjo_gpu_literals_cbuf): the literal registers, after the groups (a group may hold one). They are not
  // the device's values: out of 'valid', so a shader reading them as registers takes a new upload.
  last.literals = literals;
  if (literals) {
    for (u32 i = 0; i < literals->literalCount; ++i) {
      const ShaderLiteral &l = g_shaderLiterals[literals->literalOffset + i];
      if (l.reg >= 256)
        continue;
      std::memcpy(out + l.reg * 16, l.value, 16);
      last.valid[l.reg / 32] &= ~(1u << (l.reg % 32));
    }
  }
  last.alloc = alloc;
  last.replay = constants.replay;
  if (constants.replay)
    *constants.dirty = 0;
  return alloc;
}

// ME3 (2026-12-13, ultimate port 316; deadpool-nx 8c90b5ca's deadpool_push_constants_gpu_valid): PushFloatConstants
// below. ME3's model dropped a register from 'valid' when a replay (the delta chain is one) might have written its group
// since, and then pushed the whole group again at the next draw that read it, though the pushed buffer still held the
// bytes 'bytes' has: 'gpu_valid' keeps what the buffer holds apart, so such a group is compared with the device (NEON,
// the selected registers only) and pushed only when it differs. A draw with every register held and no literal to put
// back returns at once. PushFloatConstants + PushSharedConstants were 10.9 % of Renut's render thread in the b31 console
// profile. Exact (banjo_deko3d_push_constants_verify checks either path). Defined outside the deko3d block so the key
// exists in every build (only deko3d pushes constants).
REXCVAR_DEFINE_BOOL(deadpool_push_constants_gpu_valid, true, "Banjo/Enhancements",
                    "deadpool-nx (exact; deko3d pushed constants; ME3 port of the ultimate base's 316): the model keeps "
                    "which registers the pushed buffer still holds (gpu_valid) apart from those known to be the "
                    "device's (valid), so a register a replay made unsure is compared, not pushed again; a draw with "
                    "nothing to push returns at once; a group is compared with NEON. false: as before "
                    "(banjo_deko3d_push_constants_verify checks either)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
inline bool GpuValidOn() {
  static const bool on = REXCVAR_GET(deadpool_push_constants_gpu_valid);
  return on;
}
// Whether the selected registers (bits 0-3) of a 64-byte group differ: the plain loop PushFloatConstants had, and
// deadpool-nx's NEON form (the same answer, without a branch a register).
[[gnu::always_inline]] inline bool ConstantGroupDiffersPlain(const u8 *cached, const u8 *guest, u32 registers) {
  uint64_t diff = 0;
  for (u32 i = 0; i < 4; ++i) {
    if (!((registers >> i) & 1))
      continue;
    uint64_t a[2], b[2];
    std::memcpy(a, cached + i * 16, 16);
    std::memcpy(b, guest + i * 16, 16);
    diff |= (a[0] ^ b[0]) | (a[1] ^ b[1]);
  }
  return diff != 0;
}
[[gnu::always_inline]] inline bool ConstantGroupDiffers(const u8 *cached, const u8 *guest, u32 registers) {
#if defined(__aarch64__)
  if (!registers)
    return false;
  if (registers == 0xFu)
    return sa2::renut::Line64Differs(cached, guest, true);
  if ((registers & (registers - 1)) == 0) {
    const u32 off = u32(std::countr_zero(registers)) * 16;
    const uint8x16_t d = veorq_u8(vld1q_u8(cached + off), vld1q_u8(guest + off));
    return vmaxvq_u32(vreinterpretq_u32_u8(d)) != 0;
  }
  const uint8x16x4_t a = vld1q_u8_x4(cached);
  const uint8x16x4_t b = vld1q_u8_x4(guest);
  const uint32x4_t sel = vtstq_u32(vdupq_n_u32(registers), uint32x4_t{1u, 2u, 4u, 8u});
  const uint32x4_t d0 = vandq_u32(vreinterpretq_u32_u8(veorq_u8(a.val[0], b.val[0])), vdupq_laneq_u32(sel, 0));
  const uint32x4_t d1 = vandq_u32(vreinterpretq_u32_u8(veorq_u8(a.val[1], b.val[1])), vdupq_laneq_u32(sel, 1));
  const uint32x4_t d2 = vandq_u32(vreinterpretq_u32_u8(veorq_u8(a.val[2], b.val[2])), vdupq_laneq_u32(sel, 2));
  const uint32x4_t d3 = vandq_u32(vreinterpretq_u32_u8(veorq_u8(a.val[3], b.val[3])), vdupq_laneq_u32(sel, 3));
  return vmaxvq_u32(vorrq_u32(vorrq_u32(d0, d1), vorrq_u32(d2, d3))) != 0;
#else
  return ConstantGroupDiffersPlain(cached, guest, registers);
#endif
}

// ---------------------------------------------------------------------------
// Pushed constants (banjo-nx, 2026-10-19, banjo_deko3d_push_constants; render-thread proposals 2 and 5)
// ---------------------------------------------------------------------------
// On deko3d the vertex shader's float constants, the pixel shader's and SharedConstants live in three fixed uniform
// buffers (zeroed once, so register 256 stays zero), bound at the bindings the game shaders read (0, 1, 2) and updated
// with pipelined constant-buffer updates (plume::Deko3DPushUniform: dkCmdBufPushConstants; a draw reads the values
// pushed before it in command order). ConstantUpload is then a model of what the GPU's buffer holds after the list's
// updates so far (valid: registers holding the device's bytes in 'bytes'; literal_regs: registers holding 'literals''s
// literal values), reset with each list (Bound). A draw pushes each 64-byte group holding a register the shader reads
// that is not valid or whose guest bytes differ; within a command buffer replay, a valid group the replay has not
// written since (its dirty mask) needs no compare. Then the shader's literal registers, unless they hold them already.
// Every register a shader reads holds what UploadFloatConstants would have written: the device's bytes, byte-swapped,
// or the literal. SharedConstants: the 64-byte lines that differ from what the buffer holds; plume reads bound
// textures from the renderer's copy (Deko3DSetSharedWords). Draws whose point_sprite_gs reads SharedConstants through
// its address keep the ring uploads (an update is ordered for constant-bank reads, not for memory reads).
#if defined(PLUME_DEKO3D)
struct PushedBuffers {
  std::unique_ptr<plume::RenderBuffer> buffer;
  uint64_t address = 0;
};
PushedBuffers g_pushed_buffers;
constexpr uint64_t kPushedFloatStride = (kFloatConstantsUboBytes + 255u) & ~uint64_t(255);
constexpr uint64_t kPushedSharedOffset = 2 * kPushedFloatStride;

bool EnsurePushedBuffers() {
  if (g_pushed_buffers.address)
    return true;
  auto &s = State();
  const uint64_t size = kPushedSharedOffset + ((sizeof(SharedConstants) + 255u) & ~uint64_t(255));
  g_pushed_buffers.buffer = s.device->createBuffer(plume::RenderBufferDesc::UploadBuffer(size));
  if (!g_pushed_buffers.buffer)
    return false;
  if (void *cpu = g_pushed_buffers.buffer->map()) {
    std::memset(cpu, 0, size);  // register 256 (and everything not pushed yet) zero
    g_pushed_buffers.buffer->unmap();
  }
  g_pushed_buffers.address = g_pushed_buffers.buffer->getDeviceAddress();
  return g_pushed_buffers.address != 0;
}

// The registers of the groups in a byte of a group mask (group word * 8 + k at bit 7 - k, as SummaryOf takes them),
// as a 'valid' word.
constexpr std::array<u32, 256> kGroupByteRegisters = [] {
  std::array<u32, 256> t{};
  for (u32 b = 0; b < 256; ++b) {
    for (u32 k = 0; k < 8; ++k) {
      if ((b >> (7 - k)) & 1)
        t[b] |= 0xFu << (k * 4);
    }
  }
  return t;
}();

// One stage's float constants (see above); 'ubo' its buffer's address.
void PushFloatConstants(plume::RenderCommandList *cmd, const FloatConstants &constants, const u32 used[8],
                        ConstantUpload &last, const ShaderCacheEntry *entry, uint64_t ubo) {
  const GroupSummary &summary = SummaryOf(used);
  const ShaderCacheEntry *literals = entry && entry->literalCount ? entry : nullptr;
  // The shader's literal registers, when the buffer holds them (literal_regs is exactly one shader's): a shader that
  // indexes reads every register, its literal ones included, and those hold the literal, not the device's bytes.
  const u32 *own_literals = literals && last.literals == literals ? last.literal_regs : nullptr;
  const bool tracked = constants.replay && last.replay == constants.replay;
  const uint64_t dirty = tracked ? *constants.dirty : ~uint64_t(0);
  // The groups to update (bit 63 - group, as UsedGroups).
  uint64_t push = 0;
  // sa2-nx (2026-10-20, sa2_renut_snapshot_deltas_constants): within a tracked replay (the chain's draws are one) with
  // none of the shader's groups dirty, a group is pushed only for a register the buffer does not hold: when every
  // register the shader reads (but its own literal ones) is held, the loop below would push nothing. Word by word.
  bool all_held = tracked && (dirty & summary.groups) == 0;
  for (u32 w = 0; all_held && w < 8; ++w)
    all_held = (used[w] & ~(own_literals ? own_literals[w] : 0u) & ~last.valid[w]) == 0;
  const bool gv = GpuValidOn();  // ME3 (2026-12-13, ultimate port 316): deadpool_push_constants_gpu_valid
  // ME3 (2026-12-13, ultimate port 316, deadpool_push_constants_gpu_valid): nothing to push and no literal to put back:
  // only the replay's bookkeeping, exactly what the rest of this function does with push == 0 (the unsure groups are
  // the dirty ones; 'all_held' means none of them holds a register this shader reads). Not with the verify on, which
  // checks the model at the end.
  if (gv && all_held && (!literals || last.literals == literals) && !banjo::renut_gpu::PushConstantsVerifyOn()) {
    for (u32 word = 0; dirty && word < 8; ++word)
      last.valid[word] &= ~kGroupByteRegisters[u32(dirty >> (56 - word * 8)) & 0xFFu] | used[word];
    last.replay = constants.replay;  // (tracked: already this replay)
    *constants.dirty = 0;
    banjo::renut_gpu::CountPushedConstants(0, 0);
    return;
  }
  for (uint64_t check = all_held ? 0 : summary.groups; check; check &= check - 1) {
    const u32 bit = u32(std::countr_zero(check));
    const u32 group = 63 - bit;
    const u32 lits = own_literals ? (own_literals[group / 8] >> (group % 8 * 4)) & 0xFu : 0u;
    const u32 registers = GroupRegisters(used, group) & ~lits;
    const u32 held = (last.valid[group / 8] >> (group % 8 * 4)) & 0xFu;
    if (gv) {
      // ME3 (2026-12-13, ultimate port 316, deadpool_push_constants_gpu_valid): a register the pushed buffer does not
      // hold is pushed; one it holds that 'valid' lost (a replay may have written it since) is compared with the device,
      // and valid again when the same.
      if (!registers)
        continue;
      const u32 gpu_held = (last.gpu_valid[group / 8] >> (group % 8 * 4)) & 0xFu;
      if (registers & ~gpu_held) {
        push |= uint64_t(1) << bit;
        continue;
      }
      if (!(registers & ~held) && !((dirty >> bit) & 1))
        continue;  // valid, and the replay has not written it since
      if (ConstantGroupDiffers(last.bytes + group * kConstantGroupBytes, constants.Register(group * 4), registers))
        push |= uint64_t(1) << bit;
      else
        last.valid[group / 8] |= registers << (group % 8 * 4);
      continue;
    }
    if (registers & ~held) {
      push |= uint64_t(1) << bit;
      continue;
    }
    if (!((dirty >> bit) & 1))
      continue;  // valid, and the replay has not written it since
    const u8 *cached = last.bytes + group * kConstantGroupBytes;
    const u8 *guest = constants.Register(group * 4);
    uint64_t diff = 0;
    for (u32 i = 0; i < 4; ++i) {
      if (!((registers >> i) & 1))
        continue;
      uint64_t a[2], b[2];
      std::memcpy(a, cached + i * 16, 16);
      std::memcpy(b, guest + i * 16, 16);
      diff |= (a[0] ^ b[0]) | (a[1] ^ b[1]);
    }
    if (diff)
      push |= uint64_t(1) << bit;
  }
  // The updates, a run of consecutive groups at a time.
  uint64_t pushed_bytes = 0;
  bool overwrote_literal = false;
  for (uint64_t remaining = push; remaining;) {
    const u32 first = u32(std::countl_zero(remaining));  // the lowest group left
    u32 count = 0;
    while (first + count < 64 && ((remaining >> (63 - (first + count))) & 1))
      ++count;
    alignas(16) u32 lanes[64 * kConstantGroupBytes / 4];
    for (u32 k = 0; k < count; ++k) {
      const u32 group = first + k;
      const u8 *guest = constants.Register(group * 4);
      std::memcpy(last.bytes + group * kConstantGroupBytes, guest, kConstantGroupBytes);
      std::memcpy(lanes + k * (kConstantGroupBytes / 4), guest, kConstantGroupBytes);
      last.valid[group / 8] |= 0xFu << (group % 8 * 4);
      if (gv)  // ME3 (2026-12-13, ultimate port 316, deadpool_push_constants_gpu_valid): the buffer holds 'bytes' here
        last.gpu_valid[group / 8] |= 0xFu << (group % 8 * 4);
      const u32 lits = (last.literal_regs[group / 8] >> (group % 8 * 4)) & 0xFu;
      if (lits) {
        overwrote_literal = true;
        last.literal_regs[group / 8] &= ~(0xFu << (group % 8 * 4));
      }
      remaining &= ~(uint64_t(1) << (63 - group));
    }
    for (u32 k = 0; k < count * (kConstantGroupBytes / 4); ++k)
      lanes[k] = std::byteswap(lanes[k]);
    banjo::renut_gpu::record::Deko3DPushUniform(cmd, ubo, kFloatConstantsUboBytes, first * kConstantGroupBytes, lanes,
                             count * kConstantGroupBytes);
    pushed_bytes += count * kConstantGroupBytes;
  }
  // The literal registers: after the groups (a group may hold one, and its update overwrote it).
  if (overwrote_literal && last.literals != literals)
    last.literals = nullptr;  // another shader's literals, no longer all in place
  if (literals && (last.literals != literals || overwrote_literal)) {
    if (last.literals != literals) {
      // Another shader's literal registers left in the buffer are out of 'valid' already; literal_regs is this one's.
      for (u32 &word : last.literal_regs)
        word = 0;
    }
    for (u32 i = 0; i < literals->literalCount; ++i) {
      const ShaderLiteral &l = g_shaderLiterals[literals->literalOffset + i];
      if (l.reg >= 256)
        continue;
      banjo::renut_gpu::record::Deko3DPushUniform(cmd, ubo, kFloatConstantsUboBytes, l.reg * 16, l.value, 16);
      pushed_bytes += 16;
      last.valid[l.reg / 32] &= ~(1u << (l.reg % 32));
      if (gv)  // ME3 (2026-12-13, ultimate port 316, deadpool_push_constants_gpu_valid): a literal there now
        last.gpu_valid[l.reg / 32] &= ~(1u << (l.reg % 32));
      last.literal_regs[l.reg / 32] |= 1u << (l.reg % 32);
    }
    last.literals = literals;
  }
  // The replay's writes from here: the next draw of this replay skips a valid group the replay has not written since,
  // so 'valid' keeps only registers that hold the device's bytes now: those of the groups pushed, those this draw
  // compared, and (tracked) those of groups the replay has not written since this replay's last draw. A register of a
  // group compared for another (a shader reads some of a group's registers) is not known (emulator verify run 61: 8 %
  // of the draws read one stale).
  if (constants.replay) {
    const uint64_t unsure = (tracked ? dirty : ~uint64_t(0)) & ~push;
    // sa2-nx (2026-10-20): with no group unsure (a chain draw whose groups are all clean) the loop changes nothing.
    for (u32 word = 0; unsure && word < 8; ++word)
      last.valid[word] &= ~kGroupByteRegisters[u32(unsure >> (56 - word * 8)) & 0xFFu] | used[word];
    last.replay = constants.replay;
    *constants.dirty = 0;
  } else {
    last.replay = 0;
  }
  banjo::renut_gpu::CountPushedConstants(pushed_bytes, 0);
  if (banjo::renut_gpu::PushConstantsVerifyOn()) {
    bool ok = true;
    const u32 *literal_regs = literals && last.literals == literals ? last.literal_regs : nullptr;
    for (u32 r = 0; r < 256 && ok; ++r) {
      if (!((used[r / 32] >> (r % 32)) & 1))
        continue;
      if (literal_regs && ((literal_regs[r / 32] >> (r % 32)) & 1))
        continue;  // the literal (checked below)
      ok = ((last.valid[r / 32] >> (r % 32)) & 1) &&
           std::memcmp(last.bytes + r * 16, constants.Register(r), 16) == 0;
    }
    if (literals) {
      for (u32 i = 0; i < literals->literalCount && ok; ++i) {
        const u32 reg = g_shaderLiterals[literals->literalOffset + i].reg;
        ok = reg >= 256 || (last.literals == literals && ((last.literal_regs[reg / 32] >> (reg % 32)) & 1));
      }
    }
    if (!ok) {
      static uint32_t logged = 0;
      if (logged++ < 16)
        RGPU_WARN("[pushed] a register the shader reads is not what the model says the GPU holds (banjo_deko3d_push_"
                  "constants_verify)");
      banjo::renut_gpu::CountPushedConstants(1, 3);
    }
  }
}

// SharedConstants: the lines that differ from what the buffer holds.
// sa2-nx (2026-10-20, sa2_renut_inline_line_compare): whether a line of the shared constants differs from the held
// one: a whole 64-byte line as fixed-size loads the compiler keeps inline (a memcmp call per line before: 21 calls a
// draw, the render thread's memcmp of the first console profile); the 16-byte tail by memcmp.
inline bool SharedLineDiffers(const u8 *a, const u8 *b, u32 n) {
  static const bool inline_on = REXCVAR_GET(sa2_renut_inline_line_compare);
  static const bool neon = REXCVAR_GET(sa2_renut_neon_compare);  // sa2-nx (2026-10-20): sa2_line_compare.h
  if (n != 64 || !inline_on)
    return std::memcmp(a, b, n) != 0;
  return sa2::renut::Line64Differs(a, b, neon);
}

// sa2-nx (2026-10-20, sa2_renut_chain_reuse): the pushes counted; 'equal_lines' (bit i = 64-byte line i) are lines the
// buffer holds already: the texture words of a chain draw that are the previous draw's when it pushed last, and the
// vertex fetch slots a draw without fetches leaves zero when the last push's were zero too.
uint64_t g_shared_pushes = 0;
bool g_held_fetch_slots_zero = false;  // the buffer's vertex fetch slots (lines 9-14) are zero
constexpr u32 kTextureLines = 0xFFu;      // lines 0-7: the texture and sampler words
constexpr u32 kFetchSlotLines = 0x7E00u;  // lines 9-14: vertex_fetch_slots
static_assert(offsetof(SharedConstants, vertex_fetch_slots) == 9 * 64 &&
              sizeof(SharedConstants::vertex_fetch_slots) == 6 * 64);

void PushSharedConstants(plume::RenderCommandList *cmd, const SharedConstants &sc, u32 equal_lines = 0) {
  constexpr u32 kLine = 64;
  constexpr u32 kSize = u32(sizeof(SharedConstants));
  ++g_shared_pushes;
  const uint64_t ubo = g_pushed_buffers.address + kPushedSharedOffset;
  const u8 *now = reinterpret_cast<const u8 *>(&sc);
  u8 *held = reinterpret_cast<u8 *>(&g_bound.pushed_shared);
  uint64_t pushed_bytes = 0;
  if (!g_bound.pushed_shared_valid) {
    banjo::renut_gpu::record::Deko3DPushUniform(cmd, ubo, kSize, 0, now, kSize);
    std::memcpy(held, now, kSize);
    g_bound.pushed_shared_valid = true;
    pushed_bytes = kSize;
  } else {
    // ME2 (2026-11-02, from naruto-nx 337d96e): each line compared once into a mask (the loop before compared the
    // line that ended a run twice), then one push per run of differing lines.
    constexpr u32 kLines = (kSize + kLine - 1) / kLine;
    static_assert(kLines <= 32);
    u32 diff = 0;
    for (u32 i = 0; i < kLines; ++i) {
      if ((equal_lines >> i) & 1u)
        continue;
      const u32 at = i * kLine;
      if (SharedLineDiffers(held + at, now + at, std::min(kLine, kSize - at)))
        diff |= 1u << i;
    }
    while (diff) {
      const u32 first = u32(std::countr_zero(diff));
      const u32 run = u32(std::countr_one(diff >> first));
      const u32 at = first * kLine;
      const u32 end = std::min(kSize, (first + run) * kLine);
      banjo::renut_gpu::record::Deko3DPushUniform(cmd, ubo, kSize, at, now + at, end - at);
      std::memcpy(held + at, now + at, end - at);
      pushed_bytes += end - at;
      diff &= run >= 32 ? 0u : ~(((1u << run) - 1u) << first);
    }
  }
  banjo::renut_gpu::CountPushedConstants(pushed_bytes, 1);
}
#endif  // PLUME_DEKO3D

TextureFetch DeviceTextureFetch(const d3d::Device &dev, u32 r) {
  return TextureFetch::FromGuest(dev.m_Constants.TextureFetch[r]);
}

// banjo-nx (deko3d renderer, docs/deko3d-renderer.md): the sampler words hold the sampler id where a texture handle has
// it (bit 20 up), so the deko3d shaders make the handle as (texture word & 0xFFFFF) | (sampler word & 0xFFF00000): no
// shift, and the form Ryujinx's shader translator follows back to the constant buffer (the emulator tests).
inline u32 SamplerWord(u32 slot) { return IsDeko3D() ? slot << 20 : slot; }

// banjo-nx (2026-10-19, CPU proposal 2, banjo_renut_cpu_memos): FillTextures' answer per fetch slot (the shared-constant
// index and sampler words), keyed by the texture address, the device's fetch constant and the guest header's words,
// valid for the frame (the first bind of a frame runs the content check) while g_texture_epoch is unchanged. A hit does
// the bind's transitions and counters again.
struct TextureSlotMemo {
  u32 va = 0;
  u32 device[6] = {};
  u32 header[6] = {};
  uint64_t frame = 0;
  uint64_t epoch = 0;
  uint64_t depth_epoch = 0;  // banjo-nx (2026-10-19, render-thread proposal 3): for binds through depth words
  u32 dim = 0;
  u32 index = 0;
  u32 sampler = 0;
  BindEffects fx;
};
// banjo-nx (2026-10-19, render-thread proposal 3): by texture (its header address and the fetch constant's first
// words), not by fetch slot: a texture bound earlier in the frame, through any slot, is a hit.
constexpr uint32_t kTextureMemoEntries = 512;
TextureSlotMemo g_texture_slot_memo[kTextureMemoEntries];

// me2-nx-deko (2026-11-07, me2_renut_diag_stale_scale): the console-only halo after a docked/handheld switch (the
// render scale 0.75x -> 0.667x; same scale in both modes = no halo; Ryujinx never shows it). Every texture bind whose
// descriptor carries a scale (index bits 26-28, HostTexture::scale) that is neither the scene's nor the final pass's
// now is logged once per texture and scale ('[stale-scale]'), with a count every 10 s. Code 0 (1x) cannot be told
// from an ordinary texture's and is not checked.
REXCVAR_DEFINE_BOOL(me2_renut_diag_stale_scale, false, "ME2/Diagnostics",
                    "Log textures sampled at another render scale than the scene's and the final pass's "
                    "('[stale-scale]' lines; the halo after a docked/handheld switch)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace {
struct StaleScaleDiag {
  std::unordered_map<uint64_t, uint32_t> seen;  // (va << 3 | code) -> binds
  uint64_t binds = 0, logged = 0;
  std::chrono::steady_clock::time_point report_at{};
};
StaleScaleDiag g_stale_scale;

inline void NoteTextureScaleLocked(u32 texture_va, u32 index, u32 slot, bool from_target) {
  static const bool on = REXCVAR_GET(me2_renut_diag_stale_scale);
  if (!on || (index & kStackedTextureBit))
    return;
  const u32 code = (index >> kResolutionScaleShift) & 7u;
  if (!code && !from_target)  // 1x: only a GPU-drawn texture's is a render scale (an ordinary texture's is 1x too)
    return;
  const RenderScale scene = ResolutionScale(), ui = UiScaleLocked();
  if (code == scene.code || code == ui.code)
    return;
  StaleScaleDiag &d = g_stale_scale;
  ++d.binds;
  uint32_t &n = d.seen[(uint64_t(texture_va) << 3) | code];
  if (n++ == 0 && d.logged < 200) {
    ++d.logged;
    RenderScale old{code};
    RGPU_WARN("[stale-scale] texture {:08X} sampled at {:.3g}x (fetch slot {}{}) while the scene is {:.3g}x and the "
              "final pass {:.3g}x (final pass now: {}), frame {}",
              texture_va, old.Factor(), slot, from_target ? ", GPU-drawn" : "", scene.Factor(), ui.Factor(),
              UiPhaseLocked() ? "yes" : "no", TextureFrameLocked());
  }
  const auto now = std::chrono::steady_clock::now();
  if (now >= d.report_at) {
    d.report_at = now + std::chrono::seconds(10);
    RGPU_WARN("[stale-scale] so far: {} binds of {} textures at another scale than the scene's", d.binds,
              d.seen.size());
  }
}
}  // namespace

// ME3 (2026-12-13, port 37; the base's SlotHeader, sasrt_renut_texture_memo_fetch_only): a slot's guest header, or for a
// slot bound by its fetch constant alone (address 0) a zero header standing in for it: the memo and the chain's reuse
// answer it by its fetch words, which both compare too (the bind of such a slot reads nothing else).
// (At namespace scope, not a function-local static: no guard at every call.)
const d3d::BaseTexture g_no_header{};
std::atomic<int8_t> g_memo_fetch_only_latch{0};
const d3d::BaseTexture *SlotHeader(u32 va) {
  if (va)
    return GuestPtr<const d3d::BaseTexture>(va);
  return ::rex::LatchedFlag(g_memo_fetch_only_latch,
                            [] { return bool(REXCVAR_GET(me3_renut_texture_memo_fetch_only)); })
             ? &g_no_header
             : nullptr;
}

// ME3 (2026-12-13, port 37): a bound slot's words (the dimension's table, the texture word, the sampler word), as
// FillTextures writes them.
void BindingWords(const TextureBinding &binding, const TextureFetch &fetch, u32 &dim, u32 &index, u32 &sampler) {
  dim = binding.dimension == TextureDimension::Tex3D  ? 1
        : binding.dimension == TextureDimension::Cube ? 2
                                                      : 0;
  // Stacked textures go through the 3D fetches, flagged (tfetchStacked in
  // shader_common.h), with the fetch constant's filter between layers and
  // its Z address mode.
  index = binding.slot | binding.scale.code << kResolutionScaleShift;
  // ME2 (2026-11-12, backported from the Dunwall port): the fetch constant's exponent adjust, applied by the shader
  // (renutExpScale in shader_common.h, bits 20-25). The Xbox's FXAA reads one image through fetch constants with
  // adjusts 0, -1 and -2 (Dunwall: bright outlines on every edge without it); any texture read with an adjust was
  // 2^n off before.
  if (const i32 exp_adjust = fetch.ExpAdjust())
    index |= (u32(exp_adjust) & 0x3Fu) << kExpAdjustShift;
  if (binding.stacked) {
    index |= kStackedTextureBit;
    if (fetch.VolumeMagFilter() != TextureFilter::Point ||
        fetch.VolumeMinFilter() != TextureFilter::Point) {
      index |= kStackedLayerLinearBit;
    }
    if (fetch.Address(2) == TextureAddress::Wrap)
      index |= kStackedLayerWrapBit;
  }
  sampler = SamplerWord(SamplerSlotLocked(fetch, binding.lod_scale, binding.min_level, binding.smooth_minify));
}

// ME3 (2026-12-13, port 37; me3_renut_texture_memo_fetch_only_verify): a memo answer for a slot without a texture
// object against a bind now.
void VerifyFetchOnlyAnswer(const TextureFetch &fetch, u32 dim, u32 index, u32 sampler) {
  static std::atomic<int8_t> latch{0};
  if (!::rex::LatchedFlag(latch, [] { return bool(REXCVAR_GET(me3_renut_texture_memo_fetch_only_verify)); }))
    [[likely]]
    return;
  static uint64_t checked = 0, differ = 0;
  BindEffects fx;
  u32 vdim, vindex, vsampler;
  BindingWords(BindTextureLocked(0, fetch, &fx), fetch, vdim, vindex, vsampler);
  if ((++checked & 0x3FFFF) == 0)
    RGPU_INFO("[renut] me3_renut_texture_memo_fetch_only_verify: {} memo answers bound again, {} differ", checked,
              differ);
  if (vdim == dim && vindex == index && vsampler == sampler)
    return;
  ++differ;
  static uint32_t logged = 0;
  if (logged++ < 16)
    RGPU_WARN("me3_renut_texture_memo_fetch_only_verify: the memo's words {}/{:X}/{:X}, a bind now {}/{:X}/{:X} "
              "(fetch {:08X} {:08X} {:08X} {:08X} {:08X} {:08X})", dim, index, sampler, vdim, vindex, vsampler,
              fetch.dword[0], fetch.dword[1], fetch.dword[2], fetch.dword[3], fetch.dword[4], fetch.dword[5]);
}

// sa2-nx (2026-10-20, sa2_renut_chain_reuse): 'slot_fx' (32 entries, or null) receives each bound slot's effects (its
// memo entry's on a hit, the bind's otherwise) and 'all_memo' whether every bound slot went through the memo (a
// texture header to key it), for the chain's reuse of the next draw.
void FillTextures(const GuestDevice &device, u32 fetch_mask, SharedConstants &sc, BindEffects *slot_fx = nullptr,
                  bool *all_memo = nullptr) {
  if (all_memo)
    *all_memo = banjo::renut_gpu::CpuMemosOn();
  // sa2-nx (2026-10-20, sa2_renut_texture_defaults_copy): the null words as one copy of a block made once (160 stores a
  // draw before).
  struct DefaultWords {
    u32 indices[3][32];
    u32 samplers[32];
  };
  static const DefaultWords kDefaults = [] {
    DefaultWords w{};
    for (u32 r = 0; r < 32; ++r) {
      w.indices[0][r] = kNullTextureSlot;
      w.indices[1][r] = kNullTexture3DSlot;
      w.indices[2][r] = kNullTextureCubeSlot;
      w.samplers[r] = SamplerWord(kLinearClampSamplerSlot);
    }
    return w;
  }();
  static const bool defaults_copy = REXCVAR_GET(sa2_renut_texture_defaults_copy);
  if (defaults_copy) {
    std::memcpy(sc.texture_indices, kDefaults.indices, sizeof(sc.texture_indices));
    std::memcpy(sc.sampler_indices, kDefaults.samplers, sizeof(sc.sampler_indices));
  } else {
    for (u32 r = 0; r < 32; ++r) {
      sc.texture_indices[0][r] = kNullTextureSlot;
      sc.texture_indices[1][r] = kNullTexture3DSlot;
      sc.texture_indices[2][r] = kNullTextureCubeSlot;
      sc.sampler_indices[r] = SamplerWord(kLinearClampSamplerSlot);
    }
  }
  const d3d::Device &dev = device.dev();
  for (u32 r = 0; r < d3d::kTextureFetchSlots; ++r) {
    if (!(fetch_mask & (1u << r)))
      continue;
    const TextureFetch fetch = DeviceTextureFetch(dev, r);
    const u32 texture_va = device.U32(d3d::kDeviceOffsetTextures + r * 4);
    const auto *header = SlotHeader(texture_va);  // ME3 (2026-12-13, port 37): a zero header for a fetch-only slot
    TextureSlotMemo &m =
        g_texture_slot_memo[((texture_va ^ (fetch.dword[0] * 0x85EBCA6Bu) ^ fetch.dword[1]) * 0x9E3779B1u) >> 23];
    const bool memo = banjo::renut_gpu::CpuMemosOn() && header;
    if (all_memo && !memo)
      *all_memo = false;
    if (memo && m.frame == TextureFrameLocked() && m.epoch == g_texture_epoch && m.va == texture_va &&
        (!m.fx.depth_source || m.depth_epoch == g_depth_epoch) &&
        std::memcmp(m.device, fetch.dword, sizeof(m.device)) == 0 &&
        std::memcmp(m.header, &header->Format, sizeof(m.header)) == 0 &&
        !SurfaceIsDrawTarget(m.fx.handover_surface, g_handover_targets)) {  // me2-nx-deko: colour targets too
      for (HostTexture *t : m.fx.transition)
        if (t)
          TransitionTextureLocked(t, plume::RenderTextureLayout::SHADER_READ);
      // banjo-nx (2026-10-19, banjo_deko3d_depth_handover): the target image it was sampled through.
      if (m.fx.handover_surface)
        TransitionSurfaceLocked(m.fx.handover_surface, plume::RenderTextureLayout::SHADER_READ);
      if (m.fx.handover_image)
        TransitionDepthImageLocked(*m.fx.handover_image, plume::RenderTextureLayout::SHADER_READ);
      if (m.fx.float_sampled)
        banjo::renut_gpu::CountDepthFloatSampled();
      if (m.fx.words_viewed)
        banjo::renut_gpu::CountDepthWords(true);
      if (!texture_va) [[unlikely]]  // ME3 (2026-12-13, port 37): me3_renut_texture_memo_fetch_only_verify
        VerifyFetchOnlyAnswer(fetch, m.dim, m.index, m.sampler);
      sc.texture_indices[m.dim][r] = m.index;
      sc.sampler_indices[r] = m.sampler;
      NoteTextureScaleLocked(texture_va, m.index, r, false);
      if (slot_fx)
        slot_fx[r] = m.fx;
      continue;
    }
    BindEffects fx;
    const TextureBinding binding = BindTextureLocked(texture_va, fetch, &fx);
    // ME3 (2026-12-10, RenderDoc: the Bink planes and the tonemap's scene texture bound Renut's 1x1 null texture, so the
    // movies drew green and the menu black): one line per distinct texture that falls back to the null slot, with what
    // the bind had to go on (the device's pointer, the header's fetch words beside the device's), at most 64 lines.
    if (binding.slot == kNullTextureSlot || binding.slot == kNullTexture3DSlot || binding.slot == kNullTextureCubeSlot) {
      static std::mutex null_mutex;
      static std::unordered_set<uint64_t> null_seen;
      const uint64_t key = (uint64_t(texture_va) << 32) ^ fetch.dword[1] ^ (uint64_t(fetch.dword[0]) << 7);
      std::lock_guard<std::mutex> lock(null_mutex);
      if (null_seen.size() < 64 && null_seen.insert(key).second) {
        u32 hd[6] = {};
        if (header)
          std::memcpy(hd, &header->Format, sizeof(hd));
        RGPU_WARN("[null-tex] slot {} va {:08X} header {}: device fetch {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} "
                  "(type {} format {} base {:08X} {}x{}), header fetch {:08X} {:08X} {:08X} {:08X} {:08X} {:08X}",
                  r, texture_va, texture_va && header ? "yes" : "no", fetch.dword[0], fetch.dword[1], fetch.dword[2],
                  fetch.dword[3], fetch.dword[4], fetch.dword[5], fetch.Type(), fetch.dword[1] & 0x3F, fetch.BasePage() << 12,
                  (fetch.dword[2] & 0x1FFF) + 1, ((fetch.dword[2] >> 13) & 0x1FFF) + 1, rex::byte_swap(hd[0]),
                  rex::byte_swap(hd[1]), rex::byte_swap(hd[2]), rex::byte_swap(hd[3]), rex::byte_swap(hd[4]),
                  rex::byte_swap(hd[5]));
      }
    }
    if (slot_fx)
      slot_fx[r] = fx;
    // ME3 (2026-12-13, port 37): the words as before, through BindingWords (shared with the fetch-only verify).
    u32 dim, index, sampler;
    BindingWords(binding, fetch, dim, index, sampler);
    sc.texture_indices[dim][r] = index;
    NoteTextureScaleLocked(texture_va, index, r, binding.from_target);
    sc.sampler_indices[r] = sampler;
    if (memo) {
      m.va = texture_va;
      std::memcpy(m.device, fetch.dword, sizeof(m.device));
      std::memcpy(m.header, &header->Format, sizeof(m.header));
      m.frame = TextureFrameLocked();
      m.epoch = g_texture_epoch;  // after the bind (its own bumps)
      m.depth_epoch = g_depth_epoch;
      m.dim = dim;
      m.index = index;
      m.sampler = sc.sampler_indices[r];
      m.fx = fx;
    }
  }
}

// ---------------------------------------------------------------------------
// Geometry
// ---------------------------------------------------------------------------

struct Geometry {
  bool indexed = false;
  u32 index_count = 0;
  plume::RenderIndexBufferView index_view;  // indices from first_vertex
  u32 vertex_count = 0;  // non-indexed host draw count
  u32 first_vertex = 0;  // first guest vertex converted
  u32 vertex_range = 0;  // vertices converted per stream
  // Tessellated draws: one instance per patch, the streams per instance.
  u32 instance_count = 1;
  bool per_instance = false;
};

// Reads 'count' guest indices into g_indices.
// mgr-nx-deko (2026-10-22): the guest index that restarts a strip (PrepareGeometry), UINT32_MAX - 1 (no index is
// that) for the other primitives.
u32 g_index_reset = UINT32_MAX - 1;

u32 RestartIndexValue(u32 primitive, bool is32) {
  if (primitive != kTriangleStrip && primitive != kLineStrip)
    return UINT32_MAX - 1;
  return is32 ? 0xFFFFFFFFu : 0xFFFFu;
}

// g_indices less 'lo' into 'dest' (32-bit when 'wide'), the reset index as the host's restart value.
void WriteHostIndices(void *dest, bool wide, u32 lo) {
  const u32 reset = g_index_reset;
  if (wide) {
    auto *out = static_cast<u32 *>(dest);
    for (size_t i = 0; i < g_indices.size(); ++i)
      out[i] = g_indices[i] == reset ? 0xFFFFFFFFu : g_indices[i] - lo;
  } else {
    auto *out = static_cast<uint16_t *>(dest);
    for (size_t i = 0; i < g_indices.size(); ++i)
      out[i] = g_indices[i] == reset ? uint16_t(0xFFFF) : uint16_t(g_indices[i] - lo);
  }
}

bool ReadIndices(const u8 *src, u32 count, bool is32, u32 endian) {
  if (!src || count > kMaxDrawIndices)
    return false;
  g_indices.resize(count);
  if (is32) {
    SwapEndian(endian, src, g_indices.data(), size_t(count) * 4);
  } else {
    const bool swap = endian == 1 || endian == 2;
    for (u32 i = 0; i < count; ++i) {
      uint16_t v;
      std::memcpy(&v, src + i * 2, 2);
      g_indices[i] = swap ? uint16_t((v >> 8) | (v << 8)) : v;
    }
  }
  return true;
}

// Rewrites g_indices for fans and quads as triangle lists.
void ExpandIndices(u32 primitive) {
  // banjo-nx (2026-10-19, render-thread proposal 20): a scratch vector kept between draws (swapped with g_indices, so
  // both keep their capacity), not a new one per fan or quad draw.
  static std::vector<u32> out;
  if (primitive == kTriangleFan) {
    const size_t n = g_indices.size() > 2 ? g_indices.size() - 2 : 0;
    out.resize(n * 3);
    for (size_t i = 2, o = 0; i < g_indices.size(); ++i, o += 3) {
      out[o] = g_indices[0];
      out[o + 1] = g_indices[i - 1];
      out[o + 2] = g_indices[i];
    }
    g_indices.swap(out);
  } else if (primitive == kQuadList) {
    const size_t n = g_indices.size() / 4;
    out.resize(n * 6);
    for (size_t i = 0, o = 0; i + 3 < g_indices.size(); i += 4, o += 6) {
      const u32 a = g_indices[i], b = g_indices[i + 1], c = g_indices[i + 2], d = g_indices[i + 3];
      out[o] = a;
      out[o + 1] = b;
      out[o + 2] = c;
      out[o + 3] = a;
      out[o + 4] = c;
      out[o + 5] = d;
    }
    g_indices.swap(out);
  }
}

// Guest index ranges kept across frames, rebased and in the host format, like
// the vertex streams (g_stream_cache): most draws read index buffers the game
// never rewrites. A range that hashes the same in kStableFlushes frames in a
// row gets a persistent copy, which draws use while the range still hashes the
// same, checked like the streams' (CacheCheckDue, off the render thread), and
// a range rewritten kMaxCacheDrops times is never cached again.
struct IndexKey {
  const u8 *src;
  u32 count, primitive, endian;
  bool is32;
  bool operator==(const IndexKey &) const = default;
};
struct IndexKeyHash {
  size_t operator()(const IndexKey &k) const {
    uint64_t h = uint64_t(reinterpret_cast<uintptr_t>(k.src)) * 0x9E3779B97F4A7C15ull;
    h ^= (uint64_t(k.count) << 16 | k.primitive << 3 | k.endian << 1 | u32(k.is32)) +
         0x632BE59BD9B4E019ull + (h << 6) + (h >> 2);
    return size_t(h);
  }
};
struct CachedIndices {
  uint64_t hash = 0;
  u32 stable = 0;  // frames in a row the range hashed the same
  u32 drops = 0;   // copies dropped because the guest range changed
  bool dynamic = false;
  PoolSpan copy;
  u32 bytes = 0, index_count = 0, lo = 0, max_index = 0;
  bool wide = false;
  uint64_t last_used = 0;               // g_stream_cache_frame
  uint64_t checked_frame = UINT64_MAX;  // frame the range was last hashed or checked in
  uint64_t proven_flush = UINT64_MAX;   // banjo-nx: g_flush_serial the copy was last hashed equal in
  uint64_t exact_frame = UINT64_MAX;    // banjo-nx: g_stream_cache_frame of its last exact check (repeat count)
  SparseTrust trust;                    // ME2: me2_renut_sparse_checks
};
using IndexCache = std::unordered_map<IndexKey, CachedIndices, IndexKeyHash>;
IndexCache g_index_cache;
EntryMemo<IndexCache, IndexKeyHash, 11> g_index_memo;  // banjo-nx: 2,048 slots of a key each (proposal 9)

uint64_t HashIndices(const IndexKey &key) {
  return banjo::renut_gpu::ContentHash64(key.src, size_t(key.count) * (key.is32 ? 4 : 2));  // banjo-nx
}

ContentVerifier<IndexKey, HashIndices> g_index_verifier;

void DropCachedIndices(CachedIndices &c) {
  if (!c.copy)
    return;
  g_stream_cache_bytes -= c.bytes;
  g_copy_pool.Free(c.copy);
  c.copy = {};
  c.bytes = 0;
}

// The draw's indices from the cache, if it has a copy of the guest range.
bool CachedIndexDraw(const IndexKey &key, const DrawCall &call, Geometry &g) {
  auto *entry = g_index_memo.Get(g_index_cache, key, false);
  if (!entry || !entry->second.copy)
    return false;
  CachedIndices &c = entry->second;
  c.last_used = g_stream_cache_frame;
  if (banjo::renut_gpu::ExactStreamsOn()) {
    // banjo-nx (2026-10-17): banjo_renut_exact_streams, as for streams. A changed range is dropped and the draw reads
    // it itself (TrackIndices hashes it again).
    if (c.proven_flush != g_flush_serial &&
        CardsProve(key.src, size_t(key.count) * (key.is32 ? 4 : 2), c.proven_flush, c.hash)) {
      c.proven_flush = g_flush_serial;  // banjo-nx: banjo_renut_store_cards
    } else if (c.proven_flush != g_flush_serial &&
               SparseProves(c.trust, static_cast<const u8 *>(key.src), size_t(key.count) * (key.is32 ? 4 : 2),
                            g_stream_cache_frame)) {
      c.proven_flush = g_flush_serial;  // ME2: me2_renut_sparse_checks
    } else if (c.proven_flush != g_flush_serial) {
      const bool same = ExactHash(key.src, size_t(key.count) * (key.is32 ? 4 : 2)) == c.hash;
      SparseAfterFull(c.trust, same, static_cast<const u8 *>(key.src), size_t(key.count) * (key.is32 ? 4 : 2),
                      g_stream_cache_frame);
      g_card_diag[7] += same && c.proven_flush != UINT64_MAX && banjo::renut_gpu::StoreCardsVerifyOn();
      banjo::renut_gpu::CountExactCheck(uint64_t(key.count) * (key.is32 ? 4 : 2), !same,
                                        c.exact_frame == g_stream_cache_frame);
      c.exact_frame = g_stream_cache_frame;
      if (!same) {
        DropCachedIndices(c);
        c.stable = 0;
        c.checked_frame = UINT64_MAX;
        c.dynamic = ++c.drops >= kMaxCacheDrops;
        return false;
      }
      c.proven_flush = g_flush_serial;
    }
  } else if (CacheCheckDue(c.checked_frame)) {
    c.checked_frame = g_stream_cache_frame;
    g_index_verifier.Submit(key, c.hash);
  }
  g.first_vertex = u32(int64_t(call.base_vertex) + c.lo);
  g.vertex_range = c.max_index + 1;
  g.indexed = true;
  g.index_count = c.index_count;
  g.index_view = plume::RenderIndexBufferView(
      c.copy.Ref(), c.bytes,
      c.wide ? plume::RenderFormat::R32_UINT : plume::RenderFormat::R16_UINT);
  return true;
}

// After a draw read the range into g_indices: count how long it has held, and
// give a range that has held long enough its persistent copy.
void TrackIndices(const IndexKey &key, u32 lo, u32 max_index) {
  CachedIndices &c = g_index_memo.Get(g_index_cache, key, true)->second;
  c.last_used = g_stream_cache_frame;
  if (c.dynamic || c.copy || c.checked_frame == g_stream_cache_frame)
    return;
  c.checked_frame = g_stream_cache_frame;
  const uint64_t hash = HashIndices(key);
  c.stable = hash == c.hash ? c.stable + 1 : 0;
  c.hash = hash;
  const bool wide = max_index > 0xFFFE;
  const u32 bytes = u32(g_indices.size()) * (wide ? 4 : 2);
  if (c.stable + 1 < kStableFlushes ||
      g_stream_cache_bytes + bytes > banjo::renut_gpu::StreamCacheMaxBytes(kStreamCacheMaxBytes))  // banjo-nx
    return;
  const PoolSpan copy = g_copy_pool.Allocate(bytes);
  if (!copy)
    return;
  WriteHostIndices(copy.cpu, wide, lo);
  c.copy = copy;
  c.bytes = bytes;
  c.index_count = u32(g_indices.size());
  c.lo = lo;
  c.max_index = max_index;
  c.wide = wide;
  g_stream_cache_bytes += bytes;
}

bool PrepareGeometry(const GuestDevice &device, const DrawCall &call, Geometry &g) {
  g_index_reset = UINT32_MAX - 1;
  const bool expand = call.primitive == kTriangleFan || call.primitive == kQuadList;
  static uint32_t rect_logged = 0;
  if (call.primitive == kRectangleList && !State().rectangle_list_gs && LogLimited(rect_logged, 1))
    RGPU_WARN("Rectangle lists are drawn as triangle lists");

  u32 lo = 0, max_index = 0;  // host indices are g_indices - lo, the largest max_index
  IndexKey index_key{};
  bool cacheable_indices = false;
  if (call.indexed) {
    const u8 *src = nullptr;
    bool is32 = false;
    u32 endian = 0;
    if (call.up_indices) {
      is32 = call.up_indices_32;
      endian = is32 ? 2 : 1;
      src = call.up_indices + size_t(call.start_index) * (is32 ? 4 : 2);
    } else {
      const auto *ib = GuestPtr<const d3d::IndexBuffer>(device.U32(d3d::kDeviceOffsetIndexBuffer));
      if (!ib)
        return false;
      const u32 common = ib->resource.Common;
      is32 = (common & d3d::kIndexBufferCommon32Bit) != 0;
      endian = d3d::IndexBufferEndian(common);
      const u8 *base = AddressPtr(ib->Address);
      if (!base)
        return false;
      src = base + size_t(call.start_index) * (is32 ? 4 : 2);
      // Draw*IndexedPrimitiveUP indices are the game's own memory, only valid
      // during the call; these are an index buffer's.
      index_key = IndexKey{src, call.count, call.primitive, endian, is32};
      cacheable_indices = call.count <= kMaxDrawIndices;
      if (cacheable_indices && CachedIndexDraw(index_key, call, g))
        return true;
    }
    if (!ReadIndices(src, call.count, is32, endian))
      return false;
    if (expand)
      ExpandIndices(call.primitive);
    if (g_indices.empty())
      return false;
    // mgr-nx-deko (2026-10-22): a strip's reset index (0xFFFF, or 0xFFFFFFFF for 32-bit indices) restarts it; it
    // is not a vertex, so it stays out of the range and is written as the host's restart value (RestartIndex), not
    // rebased. Rebased with the others, it became a vertex: MGR's title sword joined its strips into triangles that
    // covered the screen at 0.4 m and failed every later depth test.
    const u32 reset = RestartIndexValue(call.primitive, is32);
    lo = UINT32_MAX;
    u32 hi = 0;
    for (u32 index : g_indices) {
      if (index == reset)
        continue;
      lo = std::min(lo, index);
      hi = std::max(hi, index);
    }
    if (lo == UINT32_MAX)
      return false;
    g_index_reset = reset;
    if (hi - lo >= kMaxDrawVertices)
      return false;
    g.first_vertex = u32(int64_t(call.base_vertex) + lo);
    g.vertex_range = hi - lo + 1;
    max_index = hi - lo;
  } else {
    if (!call.count || call.count > kMaxDrawVertices)
      return false;
    g.first_vertex = call.start_vertex;
    g.vertex_range = call.count;
    if (expand) {
      g_indices.resize(call.count);
      for (u32 i = 0; i < call.count; ++i)
        g_indices[i] = i;
      ExpandIndices(call.primitive);
      if (g_indices.empty())
        return false;
      max_index = call.count - 1;
    } else {
      g.vertex_count = call.count;
    }
  }

  if (call.indexed || expand) {
    // The host indices are rebased to the range rather than drawn with a base
    // vertex of -lo: D3D12's SV_VertexID leaves the base vertex out (Vulkan's
    // vertex index includes it), and vertex shaders that fetch by address
    // take the guest index from the vertex ID (renutVertexRegisters).
    // 16-bit when every index fits, like the guest's own format mostly is.
    const bool wide = max_index > 0xFFFE;
    const u32 bytes = u32(g_indices.size()) * (wide ? 4 : 2);
    UploadAllocation alloc = Video::UploadsLocked().Allocate(bytes, 16);
    if (!alloc)
      return false;
    WriteHostIndices(alloc.cpu, wide, lo);
    g.indexed = true;
    g.index_count = u32(g_indices.size());
    g.index_view = plume::RenderIndexBufferView(
        alloc.ref, bytes, wide ? plume::RenderFormat::R32_UINT : plume::RenderFormat::R16_UINT);
    if (cacheable_indices)
      TrackIndices(index_key, lo, max_index);
  }
  return true;
}

// banjo-nx (banjo_gpu_tess_grid, package 27): the index list of a tessellation grid, made once per kind and level: the
// triangles renutVertexRegisters' kinds 1 and 2 place, in their order, with their corners, each corner as its grid
// vertex's number (kinds 3 and 4 there). Render thread; the buffers live as long as the device.
struct TessellationGrid {
  std::unique_ptr<plume::RenderBuffer> buffer;
  u32 index_count = 0;
  bool wide = false;
};
std::map<u32, TessellationGrid> g_tess_grids;  // key: triangles << 8 | level

const TessellationGrid *TessellationGridFor(bool triangles, u32 level) {
  TessellationGrid &grid = g_tess_grids[(triangles ? 1u : 0u) << 8 | level];
  if (grid.buffer)
    return &grid;
  std::vector<u32> indices;
  if (triangles) {
    auto number = [](u32 a, u32 b) { return a * (a + 1) / 2 + b; };
    for (u32 t = 0; t < level * level; ++t) {
      u32 row = u32(std::sqrt(double(t)));
      while (row * row > t)
        --row;
      while ((row + 1) * (row + 1) <= t)
        ++row;
      const u32 k = t - row * row, b = k / 2;
      if ((k & 1) == 0) {
        indices.insert(indices.end(), {number(row, b), number(row + 1, b), number(row + 1, b + 1)});
      } else {
        indices.insert(indices.end(), {number(row, b), number(row + 1, b + 1), number(row, b + 1)});
      }
    }
  } else {
    auto number = [level](u32 u, u32 v) { return v * (level + 1) + u; };
    for (u32 t = 0; t < 2 * level * level; ++t) {
      const u32 cell = t / 2, u = cell % level, v = cell / level;
      if ((t & 1) == 0)
        indices.insert(indices.end(), {number(u, v), number(u + 1, v), number(u + 1, v + 1)});
      else
        indices.insert(indices.end(), {number(u, v), number(u + 1, v + 1), number(u, v + 1)});
    }
  }
  const u32 points = triangles ? (level + 1) * (level + 2) / 2 : (level + 1) * (level + 1);
  grid.wide = points > 0xFFFF;
  const size_t bytes = indices.size() * (grid.wide ? 4 : 2);
  auto buffer = State().device->createBuffer(
      plume::RenderBufferDesc::UploadBuffer(bytes, plume::RenderBufferFlag::INDEX));
  void *mapped = buffer ? buffer->map() : nullptr;
  if (!mapped)
    return nullptr;
  if (grid.wide) {
    std::memcpy(mapped, indices.data(), bytes);
  } else {
    auto *out = static_cast<uint16_t *>(mapped);
    for (size_t i = 0; i < indices.size(); ++i)
      out[i] = uint16_t(indices[i]);
  }
  buffer->unmap();
  buffer->setName(fmt::format("banjo-nx tessellation grid {} {}", triangles ? "triangles" : "quads", level));
  grid.buffer = std::move(buffer);
  grid.index_count = u32(indices.size());
  return &grid;
}

// Tessellated draws (DrawCall::tessellation): the patches become instances of a
// grid the vertex shader places (renutVertexRegisters in shader_common.h), at
// one level for the whole draw, the highest any patch edge asks for.
bool PrepareTessellation(const GuestDevice &device, const DrawCall &call, Geometry &g,
                         u32 tessellation[4]) {
  const bool triangles = call.primitive == kTrianglePatch;
  if (!triangles && call.primitive != kQuadPatch) {
    static uint32_t logged = 0;
    if (LogLimited(logged, 1))
      RGPU_WARN("Tessellated primitive {} not drawn", call.primitive);
    return false;
  }
  // Segments per edge are the tessellation level plus one.
  const float min_level = std::max(device.F32(d3d::kDeviceOffsetMinTessellationLevel), 0.0f) + 1.0f;
  const float max_level =
      std::max(device.F32(d3d::kDeviceOffsetMaxTessellationLevel) + 1.0f, min_level);
  float level = max_level;
  // The count is the patch count. (N&B's water: each section's patch stream is
  // sized 36 bytes x the count it draws, and its factor pass exports one
  // patch's edge factors per invocation.)
  const u32 patches = call.count;
  if ((device.U32(d3d::kDeviceOffsetTessellationControl) & 3) == 2) {
    // Adaptive: the index buffer holds each patch's edge factors (floats), from
    // the start index on. When a memexport draw in flight writes them, these
    // are from a frame or two before (DrawNeedsExportFlush does not wait for
    // them).
    const u32 edges = triangles ? 3 : 4;
    // Without them, the maximum level.
    const auto *ib = GuestPtr<const d3d::IndexBuffer>(device.U32(d3d::kDeviceOffsetIndexBuffer));
    const u8 *base = ib ? AddressPtr(ib->Address) : nullptr;
    if (base && ReadIndices(base + size_t(call.start_index) * 4, patches * edges, true,
                            d3d::IndexBufferEndian(ib->resource.Common))) {
      float highest = 0.0f;
      for (u32 bits : g_indices) {
        float factor;
        std::memcpy(&factor, &bits, 4);
        if (factor > highest && factor < 1024.0f)
          highest = factor;
      }
      level = std::clamp(highest + 1.0f, min_level, max_level);
    }
  }
  if (!patches || patches > kMaxDrawVertices)
    return false;
  constexpr u32 kMaxTessellatedVertices = 1u << 22;
  u32 segments = std::clamp(u32(std::ceil(level)), 1u, 64u);
  const u32 per_segment = triangles ? 3 : 6;  // vertices per segment^2
  while (segments > 1 &&
         uint64_t(patches) * segments * segments * per_segment > kMaxTessellatedVertices)
    --segments;

  g.vertex_count = segments * segments * per_segment;
  g.instance_count = patches;
  g.per_instance = true;
  g.first_vertex = u32(call.base_vertex);
  g.vertex_range = patches;
  tessellation[0] = triangles ? 1 : 2;
  tessellation[1] = segments;
  tessellation[2] = u32(call.base_vertex);
  // banjo-nx (banjo_gpu_tess_grid): the same triangles, indexed by grid vertex.
  if (banjo::renut_gpu::TessGridOn()) {
    if (const TessellationGrid *grid = TessellationGridFor(triangles, segments)) {
      g.indexed = true;
      g.index_count = grid->index_count;
      g.index_view = plume::RenderIndexBufferView(plume::RenderBufferReference(grid->buffer.get()),
                                                  grid->index_count * (grid->wide ? 4 : 2),
                                                  grid->wide ? plume::RenderFormat::R32_UINT
                                                             : plume::RenderFormat::R16_UINT);
      tessellation[0] = triangles ? 3 : 4;
      banjo::renut_gpu::CountTessGrid(uint64_t(patches) * g.vertex_count,
                                      uint64_t(patches) * (triangles ? (segments + 1) * (segments + 2) / 2
                                                                     : (segments + 1) * (segments + 1)));
    }
  }
  return true;
}

struct StreamSource {
  const u8 *data = nullptr;  // guest vertex 0 of the stream
  u32 stride = 0;
  u32 endian = 0;
  u32 vertex_count = 0;      // vertices available from data
  u32 cpu_address = 0;       // guest VA of data, when read through the vertex buffer
};

// 'shader_strides': the strides in the vertex shader's microcode when the draw
// fetches as the shader was bound (or baked), with no declaration set on the
// device. The GPU uses those, whatever SetStreamSource was given; D3D patches
// the stream strides in only when it binds the shader to a device
// declaration.
StreamSource GetStreamSource(const GuestDevice &device, const DrawCall &call,
                             const ShaderRecord &vs, const u32 *shader_strides, u32 stream) {
  StreamSource src;
  if (stream == 0 && call.up_vertices) {
    src.data = call.up_vertices;
    src.stride = call.up_stride;
    src.endian = kUpEndian;
    src.vertex_count = call.up_vertex_count;
    return src;
  }
  const u32 fetch_index = d3d::kFirstVertexFetchIndex + d3d::StreamFetchIndex(stream);
  const u32 w0 = device.VertexFetchWord(fetch_index, 0);
  const u32 w1 = device.VertexFetchWord(fetch_index, 1);
  if (shader_strides)
    src.stride = shader_strides[stream];
  if (!src.stride)
    src.stride = u32(device.U8(d3d::kDeviceOffsetStreamStrides + stream)) * 4;
  if (!src.stride)
    src.stride = vs.bound_strides[stream];  // SetStreamSource(..., 0): the Bind stride
  if (!src.stride)
    src.stride = vs.fetch_strides[stream];  // or the one the shader's vfetch encodes
  src.endian = w1 & 3;
  const u32 size = w1 & 0x3FFFFFCu;
  const u32 gpu_address = w0 & ~3u;
  src.data = gpu_address ? GuestPhysicalPtr<const u8>(gpu_address) : nullptr;
  // Read through the vertex buffer's CPU address, where the game wrote it,
  // when the fetch constant is the one SetStreamSource made from that buffer
  // (its GPU address plus the stream offset).
  if (const auto *vb = GuestPtr<const d3d::VertexBuffer>(
          device.U32(d3d::kDeviceOffsetStreamSources + stream * 4))) {
    const u32 cpu_base = u32(vb->Format.dword[0]) & ~3u;
    const u32 gpu_base = d3d::CpuToGpuAddress(cpu_base);
    if (cpu_base >= 0x20000000u && gpu_address >= gpu_base &&
        gpu_address - gpu_base < (u32(vb->Format.dword[1]) & 0x3FFFFFCu)) {
      src.cpu_address = cpu_base + (gpu_address - gpu_base);
      src.data = GuestPtr<const u8>(src.cpu_address);
    }
  }
  src.vertex_count = src.stride ? size / src.stride : (size ? 1 : 0);
  return src;
}

// Host vertices of the draw's streams built on the GPU from export windows
// (ConvertExportedStreamsLocked), from its first vertex; 'bytes' 0 for the
// others.
struct GpuStreams {
  plume::RenderBufferReference ref[kMaxVertexStreams];
  u32 bytes[kMaxVertexStreams] = {};
};

// banjo-nx (2026-10-18, the deko3d water): banjo_renut_diag_stream_dump_vs names a vertex shader (hex hash); its draws'
// streams are logged (first 16): the guest source, the first two vertices as the guest has them and as converted for
// the host, and whether a cached copy is bound.
bool StreamDumpLog(const ShaderRecord &vs, u32 stream, const StreamSource &src, const HostVertexStream &hs,
                   const u8 *guest, u32 first, u32 count, const DrawCall &call) {
  static const uint64_t want = [] {
    const std::string v = REXCVAR_GET(banjo_renut_diag_stream_dump_vs);
    return v.empty() ? 0ull : uint64_t(std::strtoull(v.c_str(), nullptr, 16));
  }();
  if (!want || vs.hash != want)
    return false;
  static uint32_t seen = 0;
  if (seen++ >= 16 && seen % 64 != 0)  // the first 16, then every 64th
    return false;
  std::string guest_words, host_words;
  if (guest && count) {
    const u32 n = std::min<u32>(src.stride / 4, 16);
    for (u32 v = 0; v < std::min<u32>(count, 2); ++v) {
      for (u32 i = 0; i < n; ++i) {
        u32 w;
        std::memcpy(&w, guest + size_t(v) * src.stride + i * 4, 4);
        guest_words += fmt::format("{:08X} ", w);
      }
      guest_words += "| ";
    }
    std::vector<u8> host(size_t(hs.host_stride) * 2 + 16);
    ConvertVertices(hs, guest, src.stride, std::min<u32>(count, 2), src.endian, host.data());
    for (u32 i = 0; i < std::min<u32>(hs.host_stride * 2 / 4, 32); ++i) {
      u32 w;
      std::memcpy(&w, host.data() + i * 4, 4);
      host_words += fmt::format("{:08X} ", w);
    }
  }
  RGPU_INFO("[streamdump] vs {:016X} stream {} cpu {:08X} stride {} host stride {} endian {} first {} count {} prim {} "
            "draw count {}: guest {}host {}",
            vs.hash, stream, src.cpu_address, src.stride, hs.host_stride, src.endian, first, count, call.primitive,
            call.count, guest_words, host_words);
  return true;
}

// Checks a stream's cached copy against the guest's bytes (once an interval) and drops one that is out of date.
[[gnu::always_inline]] inline void ProveCachedStream(CachedStream &cached, const StreamKey &key) {
  if (cached.copy && banjo::renut_gpu::ExactStreamsOn()) {
    // banjo-nx (2026-10-17): banjo_renut_exact_streams. The copy's guest bytes hashed whole on its first use
    // after each kick; changed, it is dropped and the stream converted below, as an uncached one.
    if (cached.proven_flush != g_flush_serial &&
        CardsProve(key.guest, size_t(key.count) * key.stride, cached.proven_flush, cached.hash)) {
      cached.proven_flush = g_flush_serial;  // banjo-nx: banjo_renut_store_cards
    } else if (cached.proven_flush != g_flush_serial &&
               SparseProves(cached.trust, key.guest, size_t(key.count) * key.stride, g_stream_cache_frame)) {
      cached.proven_flush = g_flush_serial;  // ME2: me2_renut_sparse_checks
    } else if (cached.proven_flush != g_flush_serial) {
      const bool same = ExactHash(key.guest, size_t(key.count) * key.stride) == cached.hash;
      SparseAfterFull(cached.trust, same, key.guest, size_t(key.count) * key.stride, g_stream_cache_frame);
      g_card_diag[7] += same && cached.proven_flush != UINT64_MAX && banjo::renut_gpu::StoreCardsVerifyOn();
      banjo::renut_gpu::CountExactCheck(uint64_t(key.count) * key.stride, !same,
                                        cached.exact_frame == g_stream_cache_frame);
      cached.exact_frame = g_stream_cache_frame;
      if (same) {
        cached.proven_flush = g_flush_serial;
      } else {
        DropCachedCopy(cached);
        cached.stable = 0;
        cached.checked_frame = UINT64_MAX;
        cached.dynamic = ++cached.drops >= kMaxCacheDrops;
      }
    }
  } else if (cached.copy && CacheCheckDue(cached.checked_frame)) {
    cached.checked_frame = g_stream_cache_frame;
    g_stream_verifier.Submit(key, cached.hash);
  }
}

bool BindStreams(const GuestDevice &device, const DrawCall &call, const ShaderRecord &vs,
                 const u32 *shader_strides, const HostVertexLayout &layout, uint64_t layout_hash,
                 const Geometry &g, const GpuStreams &gpu_streams) {
  plume::RenderCommandList *cmd = State().command_list;
  // sa2-nx (2026-10-20, sa2_renut_stream_mask): the used streams by their mask, in the same order (16 checks a draw
  // before, 1.3 % of the render thread in the second console run).
  static const bool stream_mask = REXCVAR_GET(sa2_renut_stream_mask);
  for (u32 left = stream_mask ? layout.used_mask : (1u << kMaxVertexStreams) - 1u; left; left &= left - 1) {
    const u32 stream = u32(std::countr_zero(left));
    const HostVertexStream &hs = layout.streams[stream];
    if (!hs.used)
      continue;
    if (gpu_streams.bytes[stream]) {
      {
        static const uint64_t want = [] {
          const std::string v = REXCVAR_GET(banjo_renut_diag_stream_dump_vs);
          return v.empty() ? 0ull : uint64_t(std::strtoull(v.c_str(), nullptr, 16));
        }();
        static uint32_t seen = 0;
        if (want && vs.hash == want && (seen++ < 16 || seen % 64 == 0))
          RGPU_INFO("[streamdump] vs {:016X} stream {}: the GPU-converted exported stream ({} bytes)", vs.hash, stream,
                    gpu_streams.bytes[stream]);
      }
      const plume::RenderVertexBufferView view(gpu_streams.ref[stream], gpu_streams.bytes[stream]);
      const plume::RenderInputSlot slot(
          stream, hs.host_stride,
          g.per_instance ? plume::RenderInputSlotClassification::PER_INSTANCE_DATA
                         : plume::RenderInputSlotClassification::PER_VERTEX_DATA);
      SetVertexBuffer(cmd, view, slot);
      continue;
    }
    StreamSource src = GetStreamSource(device, call, vs, shader_strides, stream);
    // ME3 (2026-12-23, me3_renut_one_vertex_streams): a buffer of one vertex, bound by the game with stride 0. Both
    // back ends take the stride from the pipeline (the layout's, not 0), so the draw read past the upload. The vertex
    // is written out for every index instead. The
    // count is rounded up so that the meshes of a frame share the few uploads (FindQueuedStream).
    const bool repeat = src.data && src.vertex_count == 1 && !(stream == 0 && call.up_vertices) &&
                        uint64_t(g.first_vertex) + g.vertex_range > 1 && REXCVAR_GET(me3_renut_one_vertex_streams);
    if (repeat) {
      static std::vector<uint64_t> told;
      if (told.size() < 12 && std::find(told.begin(), told.end(), vs.hash) == told.end()) {
        told.push_back(vs.hash);
        u32 word = 0;
        std::memcpy(&word, src.data, 4);
        RGPU_INFO("[one-vertex] vs {:016X} stream {}: stride {} (device {}, bound {}, shader {}), data {:08X}, {} vertices "
                  "from {} wanted", vs.hash, stream, src.stride,
                  u32(device.U8(d3d::kDeviceOffsetStreamStrides + stream)) * 4, vs.bound_strides[stream],
                  vs.fetch_strides[stream], word, g.vertex_range, g.first_vertex);
      }
      src.stride = 0;
      src.vertex_count = std::bit_ceil(std::max<u32>(g.vertex_range, 256));
    }
    // A zero stride repeats one vertex for every index.
    const bool constant = src.stride == 0;
    const u32 first = constant ? 0 : g.first_vertex;
    u32 count = repeat ? src.vertex_count : constant ? 1 : g.vertex_range;
    if (first < src.vertex_count)
      count = std::min(count, src.vertex_count - first);
    else
      count = src.data ? 0 : count;
    const u32 bytes = std::max<u32>(count, 1) * hs.host_stride;
    const bool fills = src.data && count;
    const u8 *guest = fills ? src.data + size_t(first) * src.stride : nullptr;
    const bool queued = fills && !(stream == 0 && call.up_vertices);
    const StreamKey key{guest, layout_hash, stream, src.stride, count, src.endian};
    // sa2-nx (2026-10-20, sa2_renut_lean_diagnostics): the dump's check once, not a call per stream.
    static const bool stream_dump = !REXCVAR_GET(sa2_renut_lean_diagnostics) ||
                                    !REXCVAR_GET(banjo_renut_diag_stream_dump_vs).empty();
    const bool dumped = stream_dump && StreamDumpLog(vs, stream, src, hs, guest, first, count, call);
    CachedStream *cached = nullptr;
    if (queued && src.stride) {
      cached = &g_stream_memo.Get(g_stream_cache, key, true)->second;
      cached->last_used = g_stream_cache_frame;
      ProveCachedStream(*cached, key);
      if (cached->copy) {
        if (dumped)
          RGPU_INFO("[streamdump] stream {}: bound the cached copy ({} bytes)", stream, cached->bytes);
        const plume::RenderVertexBufferView view(cached->copy.Ref(), cached->bytes);
        const plume::RenderInputSlot slot(
            stream, hs.host_stride,
            g.per_instance ? plume::RenderInputSlotClassification::PER_INSTANCE_DATA
                           : plume::RenderInputSlotClassification::PER_VERTEX_DATA);
        SetVertexBuffer(cmd, view, slot);
        continue;
      }
    }
    const UploadAllocation *queued_alloc = queued ? FindQueuedStream(key) : nullptr;
    const bool reused = queued_alloc != nullptr;
    UploadAllocation alloc = reused ? *queued_alloc : Video::UploadsLocked().Allocate(bytes, 16);
    if (!alloc)
      return false;
    // Conversion writes every vertex; only an unfilled buffer needs zeros.
    if (!fills)
      std::memset(alloc.cpu, 0, bytes);
    if (fills && !reused) {
      if (call.up_vertices && stream == 0) {
        // A copy taken at the call (queued.cpp).
        ConvertVertices(hs, guest, src.stride, count, src.endian, static_cast<u8 *>(alloc.cpu));
      } else {
        PendingStreamFill fill;
        fill.stream = hs;
        fill.guest = guest;
        fill.stride = src.stride;
        fill.count = count;
        fill.endian = src.endian;
        fill.host = static_cast<u8 *>(alloc.cpu);
        fill.key = key;
        fill.cacheable = cached && !cached->dynamic;
        g_stream_fills.push_back(std::move(fill));
        AddQueuedStream(key, alloc);
      }
    }
    const plume::RenderVertexBufferView view(alloc.ref, bytes);
    const plume::RenderInputSlot slot(stream, constant && !repeat ? 0 : hs.host_stride,
                                      g.per_instance
                                          ? plume::RenderInputSlotClassification::PER_INSTANCE_DATA
                                          : plume::RenderInputSlotClassification::PER_VERTEX_DATA);
    SetVertexBuffer(cmd, view, slot);
  }

  if (!g_bound.zero_stream) {
    g_bound.zero_stream = Video::UploadsLocked().Allocate(kZeroStreamSize, 16);
    if (!g_bound.zero_stream)
      return false;
    // Port 19 (keflings-nx 2026-10-30, keflings_renut_missing_input_w1): what an input the declaration does not
    // provide reads (vertex_format.cpp binds every such input to this stream as R32G32B32A32_FLOAT). D3D's rule for
    // missing components, which Renut already follows for a short format (0 for y and z, 1 for w), gives a wholly
    // missing element (0, 0, 0, 1); it was (0, 0, 0, 0). false: zeros, as before.
    static const bool w1 = REXCVAR_GET(renut_missing_input_w1);
    const float values[4] = {0.0f, 0.0f, 0.0f, w1 ? 1.0f : 0.0f};
    static_assert(sizeof(values) == kZeroStreamSize);
    std::memcpy(g_bound.zero_stream.cpu, values, sizeof(values));
  }
  const plume::RenderVertexBufferView zero_view(g_bound.zero_stream.ref, kZeroStreamSize);
  const plume::RenderInputSlot zero_slot(kZeroStreamSlot, 0);
  SetVertexBuffer(cmd, zero_view, zero_slot);
  return true;
}

// The vertex inputs the shader reads from its declaration by an index other
// than the vertex index (vfetchBound): each described from the declaration's
// element for it. Returns the fetch constants (bit i = index 64 + i) whose
// buffers those reads need copied.
u32 DescribeBoundFetches(const GuestDevice &device, const DrawCall &call, const ShaderRecord &vs,
                         const VertexDeclarationRecord &declaration, const u32 *shader_strides,
                         SharedConstants &sc) {
  if (!vs.entry)
    return 0;
  const ShaderVertexInput *inputs = g_shaderVertexInputs + vs.entry->vertexInputOffset;
  const u32 count = std::min<u32>(vs.entry->vertexInputCount, kMaxBoundFetches);
  // banjo-nx (2026-10-19, render-thread proposal 21): whether the shader has any input fetched by another index, once
  // per shader entry (static): most have none, and their draws skip the scan of cold input records.
  struct BoundSummary {
    const ShaderCacheEntry *entry = nullptr;
    bool any = false;
  };
  static BoundSummary summaries[256];
  const uintptr_t a = reinterpret_cast<uintptr_t>(vs.entry);
  BoundSummary &summary = summaries[((a >> 3) ^ (a >> 11)) & 255];
  if (summary.entry != vs.entry) {
    summary.any = false;
    for (u32 i = 0; i < count; ++i)
      summary.any |= (inputs[i].flags & kVertexInputBoundFetch) != 0;
    summary.entry = vs.entry;
  }
  if (!summary.any)
    return 0;
  u32 mask = 0;
  for (u32 i = 0; i < count; ++i) {
    if (!(inputs[i].flags & kVertexInputBoundFetch))
      continue;
    for (const GuestVertexElement &e : declaration.elements) {
      if (e.Usage != inputs[i].usage || e.UsageIndex != inputs[i].usageIndex)
        continue;
      const u32 stream = e.Stream;
      if (stream >= kMaxVertexStreams)
        break;
      const u32 fetch_index = d3d::kFirstVertexFetchIndex + d3d::StreamFetchIndex(stream);
      const StreamSource src = GetStreamSource(device, call, vs, shader_strides, stream);
      sc.bound_fetch[i][0] = fetch_index;
      sc.bound_fetch[i][1] = u32(e.Offset) / 4;
      sc.bound_fetch[i][2] = src.stride / 4;
      sc.bound_fetch[i][3] = BoundDeclType(u32(e.Type)) & 0x3FFFFFu;
      mask |= 1u << (fetch_index - 64);
      break;
    }
  }
  return mask;
}

bool FetchFromExportWindow(const GuestDevice &device, const DrawCall &call, u32 fetch_index,
                           u32 &slot, uint64_t &offset);
bool EnsureBuffer(std::unique_ptr<plume::RenderBuffer> &buffer, uint64_t &capacity, uint64_t size,
                  const plume::RenderBufferDesc &desc_template, const char *name);

// Copies the buffers of the fetch constants the vertex shader reads by address
// into one allocation and fills their SharedConstants slots. A buffer whose
// newest data is in a pending export's window comes from there instead: then
// the whole fetch data is put together on the GPU, in the slot's
// gpu_fetch_data, and the returned allocation's ref and gpu_address point
// there. Records copies: before the framebuffer is bound.
// banjo-nx (2026-10-18, the deko3d water): set by DrawStateLocked for draws of banjo_renut_diag_stream_dump_vs's vertex
// shader; UploadVertexFetchData then logs its fetch copies.
bool g_dump_fetch = false;

UploadAllocation UploadVertexFetchData(const GuestDevice &device, const DrawCall &call, u32 mask,
                                       SharedConstants &sc) {
  struct Copy {
    u32 index;
    const u8 *src;
    u32 size;
    u32 endian;
    bool exported;        // from the export window below
    u32 export_slot;
    uint64_t export_offset;
    u32 lead;             // ME3 port 406: bytes before the buffer copied with it (the slot is moved past them)
  };
  Copy copies[32];
  u32 copy_count = 0;
  u32 total = 16;
  bool any_exported = false;
  static const bool fetch_lead = REXCVAR_GET(me3_renut_fetch_lead_bytes);
  const u32 up_fetch_index = d3d::kFirstVertexFetchIndex + d3d::StreamFetchIndex(0);
  for (u32 bit = 0; bit < 32; ++bit) {
    if (!(mask & (1u << bit)))
      continue;
    const u32 index = 64 + bit;
    Copy c{index, nullptr, 0, 0, false, 0, 0, 0};
    if (index == up_fetch_index && call.up_vertices) {
      c.src = call.up_vertices;
      c.size = call.up_vertex_count * call.up_stride;
      c.endian = kUpEndian;
    } else {
      const u32 w0 = device.VertexFetchWord(index, 0);
      const u32 w1 = device.VertexFetchWord(index, 1);
      c.src = (w0 & ~3u) ? GuestPhysicalPtr<const u8>(w0 & ~3u) : nullptr;
      c.size = w1 & 0x3FFFFFCu;
      c.endian = w1 & 3;
    }
    if (!c.src)
      c.size = 0;
    c.size = std::min(c.size, kMaxFetchCopyBytes);
    if (c.size && FetchFromExportWindow(device, call, index, c.export_slot, c.export_offset))
      any_exported = c.exported = true;
    // ME3 (2026-12-12, ultimate base port 406, Fable 2 NX's renut_fetch_lead_bytes): the 256 bytes of guest memory just
    // before the buffer too (guest physical memory is one mapping), so a fetch at a small negative index reads what the
    // console reads there (Fable 2's particle trails read the point before a segment: its "laser beams"). Not for a
    // Draw*UP stream or an export's window.
    if (fetch_lead && c.size && !c.exported && !(index == up_fetch_index && call.up_vertices)) {
      constexpr u32 kFetchLeadBytes = 256;
      const u32 guest = device.VertexFetchWord(index, 0) & ~3u;
      if (guest >= kFetchLeadBytes && c.size + kFetchLeadBytes <= kMaxFetchCopyBytes) {
        c.src -= kFetchLeadBytes;
        c.size += kFetchLeadBytes;
        c.lead = kFetchLeadBytes;
      }
    }
    copies[copy_count++] = c;
    total += (c.size + 15u) & ~15u;
  }

  // Without exports the slots count from the start of the upload chunk, so a
  // buffer an earlier draw has queued a copy of in the same chunk is read
  // there (FetchCopy) and not copied again.
  const bool shared = !any_exported;
  // banjo-nx (2026-10-19, render-thread proposal 10): room only for the copies to make: those already queued in the
  // chunk the allocation goes to are read there (before, their room was taken anyway, and cleaned at the submit). If
  // the allocation lands in another chunk, none is (that chunk has none of them): then room for all.
  bool reused[32] = {};
  // 2026-11-18 (meshes exploded for one frame): the offset each reused copy was found at, taken here.
  // The copy loop below overwrites g_fetch_copies entries for the copies it queues, and the table is direct-mapped: two
  // fetches of one draw whose keys share an entry made the reused one look the entry up again after the other had
  // replaced it, and read the other's data (RenderDoc: two vertex fetch slots of one draw at one offset).
  u32 reused_offset[32] = {};
  u32 needed = total;
  const plume::RenderBuffer *chunk = shared ? Video::UploadsLocked().CurrentBuffer() : nullptr;
  if (shared && chunk) {
    needed = 16;
    for (u32 i = 0; i < copy_count; ++i) {
      const Copy &c = copies[i];
      if (c.size && !c.exported && !(c.index == up_fetch_index && call.up_vertices)) {
        const FetchCopy &known = FetchCopyFor(c.src, c.size);
        reused[i] = known.generation == g_fetch_copy_generation && known.src == c.src && known.size == c.size &&
                    known.buffer == chunk;
        reused_offset[i] = known.offset;
      }
      if (!reused[i])
        needed += (c.size + 15u) & ~15u;
    }
  }
  UploadAllocation alloc = Video::UploadsLocked().Allocate(needed, 256);
  if (alloc && shared && chunk && alloc.ref.ref != chunk) {
    std::fill(std::begin(reused), std::end(reused), false);
    if (needed < total)
      alloc = Video::UploadsLocked().Allocate(total, 256);
  }
  if (!alloc)
    return alloc;
  const uint64_t chunk_offset = shared ? alloc.ref.offset : 0;
  u32 offset = 0;
  for (u32 i = 0; i < copy_count; ++i) {
    const Copy &c = copies[i];
    u8 *dst = static_cast<u8 *>(alloc.cpu) + offset;
    u32 at = u32(chunk_offset) + offset;
    if (reused[i]) {
      // Queued in this chunk by an earlier draw: read there, no room here.
      sc.vertex_fetch_slots[c.index] = (reused_offset[i] + c.lead) | c.endian;  // port 406: past the lead bytes
      continue;
    }
    if (c.size && !c.exported) {
      if (c.index == up_fetch_index && call.up_vertices) {
        std::memcpy(dst, c.src, c.size);
      } else if (shared) {
        FetchCopy &known = FetchCopyFor(c.src, c.size);
        if (known.generation == g_fetch_copy_generation && known.src == c.src &&
            known.size == c.size && known.buffer == alloc.ref.ref) {
          at = known.offset;
        } else {
          g_copy_fills.push_back({c.src, dst, c.size});
          known = {c.src, c.size, g_fetch_copy_generation, alloc.ref.ref, at};
        }
      } else {
        g_copy_fills.push_back({c.src, dst, c.size});
      }
    }
    sc.vertex_fetch_slots[c.index] = (at + c.lead) | c.endian;  // port 406: past the lead bytes
    if (g_dump_fetch) {
      static uint32_t logged = 0;
      if (logged++ < 48) {
        u32 w[4] = {};
        if (c.src && c.size >= 16)
          std::memcpy(w, c.src, 16);
        RGPU_INFO("[fetchdump] fetch {} src {} size {} endian {} exported {} (slot {} offset {}) shared {} at {} chunk "
                  "offset {} guest {:08X} {:08X} {:08X} {:08X}",
                  c.index, fmt::ptr(c.src), c.size, c.endian, c.exported, c.export_slot, c.export_offset, shared, at,
                  chunk_offset, w[0], w[1], w[2], w[3]);
      }
    }
    offset += (c.size + 15u) & ~15u;
  }
  if (shared) {
    alloc.ref.offset = 0;
    alloc.gpu_address = alloc.gpu_address ? alloc.gpu_address - chunk_offset : 0;
    sc.vertex_fetch_data = alloc.gpu_address;
    // banjo-nx: the whole chunk from its start (the base), all of it allocated memory: the same for every draw of the
    // chunk, so draws keep the same SharedConstants (banjo_renut_shared_dedupe). 0 for a draw with no copies (its
    // shaders fetch nothing from memory).
    sc.vertex_fetch_bytes = copy_count ? u32(std::min<uint64_t>(alloc.chunk_size, 0xFFFFFFF0ull)) : 0u;
    return alloc;
  }
  sc.vertex_fetch_data = alloc.gpu_address;
  sc.vertex_fetch_bytes = copy_count ? total : 0u;  // banjo-nx: the region below, from its start

  // The guest buffers' copies from the upload, the exported ones from their
  // windows (raw bytes, as guest memory would hold them), each into its own
  // part of the region.
  auto &s = State();
  uint64_t &used = s.gpu_fetch_data_used[s.frame];
  if (!s.gpu_fetch_data[s.frame] || used + total > s.gpu_fetch_data_capacity[s.frame]) {
    // The draws before still read the old buffer, retired with the slot.
    if (!EnsureBuffer(s.gpu_fetch_data[s.frame], s.gpu_fetch_data_capacity[s.frame], used + total,
                      plume::RenderBufferDesc::DefaultBuffer(0, AddressableBufferFlags()),
                      "renut gpu fetch data")) {
      return UploadAllocation{};
    }
    used = 0;
  }
  plume::RenderBuffer *dest = s.gpu_fetch_data[s.frame].get();
  const uint64_t region = used;
  used = (used + total + 255u) & ~uint64_t(255);
  plume::RenderCommandList *cmd = s.command_list;
  plume::RenderBufferBarrier to_copy[kFramesInFlight + 1];
  u32 barrier_count = 0;
  to_copy[barrier_count++] = plume::RenderBufferBarrier(dest, plume::RenderBufferAccess::WRITE);
  for (u32 slot = 0; slot < kFramesInFlight; ++slot) {
    if (s.memexport_buffer[slot]) {
      to_copy[barrier_count++] =
          plume::RenderBufferBarrier(s.memexport_buffer[slot].get(), plume::RenderBufferAccess::READ);
    }
  }
  cmd->barriers(plume::RenderBarrierStage::COPY, to_copy, barrier_count);
  offset = 0;
  for (u32 i = 0; i < copy_count; ++i) {
    const Copy &c = copies[i];
    if (c.size) {
      const plume::RenderBufferReference to(dest, region + offset);
      if (c.exported) {
        cmd->copyBufferRegion(
            to, plume::RenderBufferReference(s.memexport_buffer[c.export_slot].get(), c.export_offset),
            c.size);
      } else {
        cmd->copyBufferRegion(
            to, plume::RenderBufferReference(alloc.ref.ref, alloc.ref.offset + offset), c.size);
      }
    }
    offset += (c.size + 15u) & ~15u;
  }
  // Read by the vertex shader (as a root SRV on D3D12).
  to_copy[0] = plume::RenderBufferBarrier(dest, plume::RenderBufferAccess::READ);
  for (u32 i = 1; i < barrier_count; ++i)
    to_copy[i].accessBits = plume::RenderBufferAccess::WRITE;
  cmd->barriers(plume::RenderBarrierStage::GRAPHICS_AND_COMPUTE, to_copy, 1);
  if (barrier_count > 1)
    cmd->barriers(plume::RenderBarrierStage::GRAPHICS, to_copy + 1, barrier_count - 1);
  g_bound.framebuffer = nullptr;  // the copies end any render pass
  alloc.ref = plume::RenderBufferReference(dest, region);
  alloc.gpu_address = UsesVulkanBindings() ? dest->getDeviceAddress() + region : 0;  // banjo-nx: and deko3d
  sc.vertex_fetch_data = alloc.gpu_address;
  return alloc;
}

// ---------------------------------------------------------------------------

// banjo-nx (banjo_gpu_bool_spec): the bools a shader's SPIR-V specialises, read once.
const u32 *BoolSpecMask(const ShaderRecord *r) {
  if (!r->bool_spec_read) {
    r->bool_spec_read = true;
    if (r->entry)
      ShaderBoolSpecMask(*r->entry, r->bool_spec_mask);
  }
  return r->bool_spec_mask;
}

// me2_renut_poly_offset_dynamic: the polygon offset of the key MakeKey made last (render thread), set per draw.
struct DynamicBias {
  int32_t units = 0;
  u32 clamp = 0, slope = 0;  // float bits
};
DynamicBias g_key_bias;

PipelineKey MakeKey(const GuestDevice &device, const ShaderRecord *vs, const ShaderRecord *ps,
                    const VertexDeclarationRecord *declaration, const Targets &t, u32 primitive,
                    bool per_instance, const u32 *booleans, u32 alpha_test_func) {
  PipelineKey key;
  std::memset(&key, 0, sizeof(key));
  // banjo-nx (banjo_gpu_bool_spec): the draw's values of the bools its shaders specialise (the same words the shaders
  // read at run time, SharedConstants.booleans).
  if (banjo::renut_gpu::BoolSpecOn()) {
    const u32 *vm = BoolSpecMask(vs);
    const u32 *pm = ps ? BoolSpecMask(ps) : nullptr;
    bool any = false;
    for (u32 w = 0; w < 8; ++w) {
      key.bool_mask[w] = vm[w] | (pm ? pm[w] : 0u);
      key.bool_values[w] = booleans[w] & key.bool_mask[w];
      any |= key.bool_mask[w] != 0;
    }
    if (any)
      banjo::renut_gpu::CountBoolSpec(banjo::renut_gpu::BoolSpecEvent::kDraw);
  }
  const d3d::Device &dev = device.dev();
  key.vertex_shader = vs->entry;
  key.pixel_shader = ps ? ps->entry : nullptr;
  key.layout_hash = declaration->layout_hash;
  key.topology = Topology(primitive);
  key.color_count = t.color_count;
  for (uint32_t i = 0; i < t.color_count; ++i)
    key.color_formats[i] = t.colors[i]->format;
  key.depth_format = t.depth ? t.depth->format : plume::RenderFormat::UNKNOWN;
  const HostSurface *first = t.color_count ? t.colors[0] : t.depth;
  key.samples = uint32_t(first->samples);
  const d3d::ControlPacket &cp = dev.m_ControlPacket;
  key.blend_control[0] = cp.BlendControl0;
  key.blend_control[1] = cp.BlendControl1;
  key.blend_control[2] = cp.BlendControl2;
  key.blend_control[3] = cp.BlendControl3;
  key.color_mask = u32(dev.m_ValuesPacket.ColorMask) & 0xFFFF;
  key.depth_control = t.depth ? u32(cp.DepthControl) : 0;
  key.stencil_ref_mask = t.depth ? u32(dev.m_ValuesPacket.StencilRefMask) & 0xFFFFFF : 0;
  key.stencil_ref_mask_bf = t.depth ? u32(dev.m_ValuesPacket.StencilRefMaskBF) & 0xFFFFFF : 0;
  key.mode_control = u32(cp.ModeControl) & 0x7;
  // me2-nx-deko (2026-10-25): the guest's polygon offset (SetRenderState DEPTHBIAS / SLOPESCALEDEPTHBIAS: the device's
  // point packet holds front scale, front offset, back scale, back offset at +0x2A50; ModeControl bits 11 / 12 enable
  // them). UE3 draws its shadow depths with it; without it the shadowed side of a character fell in its own shadow
  // (blocky dark patches on faces, shadows on walls). The face that is not culled, as Xenia's
  // GetPreferredFacePolygonOffset; units as Xenia's: offset * 2^24, slope in 1/16 pixels times the resolution scale.
  // Not for a draw whose depth test always passes (2026-10-26): there the offset only moves the depth it writes, and
  // UE3's depth restore (a full-screen draw writing the resolved depth from its pixel shader) inherits the DEPTHBIAS of
  // the decals before it. Neither the Xbox 360 nor Vulkan offsets a depth the shader writes, but deko3d did, Ryujinx
  // and the console alike: the scene's depth moved 2e-5 toward the camera, and on an animated face in a cutscene the
  // lighting passes failed it triangle by triangle (black patches jumping from frame to frame).
  g_key_bias = {};
  if (t.depth && REXCVAR_GET(me2_renut_poly_offset) && ((u32(cp.DepthControl) >> 4) & 7) != 7) {
    const u32 mode = u32(cp.ModeControl);
    const auto *po = reinterpret_cast<const be_f32 *>(dev.m_PointPacket);
    int face = -1;
    if (!(mode & 1) && (mode & (1u << 11)))
      face = 0;
    else if (!(mode & 2) && (mode & (1u << 12)))
      face = 1;
    if (face >= 0) {
      const float scale = float(po[face * 2]), offset = float(po[face * 2 + 1]);
      const float slope = scale * (1.0f / 16.0f) * t.scale.Factor();
      // The offset is a depth difference (D3D9's DEPTHBIAS), but a float depth buffer's bias unit is 2^-23 of the
      // primitive's own exponent: with ME2's reversed depth most surfaces are near 0.016, where offset * 2^24 units
      // were a 30th of it (decals on walls fell behind them: the Cerberus logo cut and flickering). As MGR's colour
      // bias: units enough for any depth, clamped to the offset itself.
      key.depth_bias = int32_t(std::clamp<double>(double(offset) * 1099511627776.0, -1073741824.0, 1073741824.0));
      key.depth_bias_clamp = std::bit_cast<u32>(offset);
      key.depth_bias_slope = std::bit_cast<u32>(slope);
      static const bool dynamic = IsDeko3D() && REXCVAR_GET(me2_renut_poly_offset_dynamic);
      if (dynamic && (key.depth_bias || key.depth_bias_slope)) {
        g_key_bias = {key.depth_bias, key.depth_bias_clamp, key.depth_bias_slope};
        key.depth_bias = 0;
        key.depth_bias_clamp = 0;
        key.depth_bias_slope = 0;
        key.reserved |= kKeyDynamicBias;
      }
      static unsigned logged = 0;
      if (logged < 8 && (offset != 0.0f || scale != 0.0f)) {
        ++logged;
        RGPU_INFO("[me2] polygon offset: {} face, scale {} offset {} -> host bias {} slope {} (mode {:08X})",
                  face ? "back" : "front", scale, offset, key.depth_bias, slope, mode);
      }
    }
  }
  const u32 raster_override = REXCVAR_GET(mgr_renut_diag_raster_override);
  if (raster_override & 1) key.depth_control &= ~6u;
  if (raster_override & 2) key.mode_control &= ~3u;
  if (raster_override & 4) key.depth_control &= ~1u;
  if ((raster_override & 32) && key.color_mask) key.depth_control |= 0x70u;
  if ((raster_override & 64) && !key.color_mask) key.depth_control |= 0x70u;
  if ((raster_override & 65536) && key.color_mask && (key.depth_control & 4)) key.depth_control |= 0x70u;
  if ((raster_override & 131072) && key.color_mask && !(key.depth_control & 4)) key.depth_control &= ~2u;
  if ((raster_override & 262144) && key.color_mask && (key.depth_control & 0xFFF) == 0x767) key.depth_control |= 0x70u;
  if ((raster_override & 524288) && key.color_mask && (key.depth_control & 0xFFF) == 0x766) key.depth_control |= 0x70u;
  if ((raster_override & 128) && key.color_mask && ((key.depth_control >> 4) & 7) == 6)
    key.depth_control = (key.depth_control & ~0x70u) | 0x30u;
  if ((raster_override & 2048) && key.color_mask && ((key.depth_control >> 4) & 7) == 6)
    key.depth_control = (key.depth_control & ~0x70u) | 0x30u;
  if ((raster_override & 256) && key.color_mask && ((key.depth_control >> 4) & 7) == 6)
    key.depth_control = (key.depth_control & ~0x70u) | 0x50u;
  key.alpha_to_coverage = (u32(cp.ColorControl) >> 4) & 1;
  if (primitive == kRectangleList) {
    if (State().rectangle_list_gs)
      key.rectangle_list = 1;
    // Rectangles are not culled. N&B's D3D clears through rectangles
    // (ClearRects_D3D, 0x822043D8) whose corners run clockwise on screen, under
    // whatever cull mode the game left set: with back faces culled and
    // counterclockwise front faces (after hitting some enemies) the clear of
    // the post-process surface was culled, so its resolve took the previous
    // frame's final image back into the bloom, which grew to white.
    key.mode_control &= ~3u;
  }
  if (primitive == kPointList && State().point_sprite_gs)
    key.point_sprite = 1;
  if (per_instance) {
    key.per_instance_streams = 1;
    // Which way the tessellated grid winds depends on how the shader weights
    // the control points, so it is not culled.
    key.mode_control &= ~3u;
  }
  // banjo-nx (banjo_gpu_blend_skip): from the fields above.
  // banjo-nx (2026-10-19, render-thread proposal 6): both masks again for the same fields they read (a one-entry memo:
  // OutputTrimMask built a BlendDesc per target at every draw). The fields: whether there is a pixel shader, the
  // targets' count and formats, their blend controls and write mask, alpha to coverage, the depth format and control.
  {
    struct MaskInputs {
      u32 has_ps, color_count, color_mask, alpha_to_coverage, depth_control;
      plume::RenderFormat color_formats[d3d::kMaxRenderTargets];
      plume::RenderFormat depth_format;
      u32 blend_control[d3d::kMaxRenderTargets];
    };
    MaskInputs in;
    std::memset(&in, 0, sizeof(in));
    in.has_ps = key.pixel_shader != nullptr;
    in.color_count = key.color_count;
    in.color_mask = key.color_mask;
    in.alpha_to_coverage = key.alpha_to_coverage;
    in.depth_control = key.depth_control;
    std::memcpy(in.color_formats, key.color_formats, sizeof(in.color_formats));
    in.depth_format = key.depth_format;
    std::memcpy(in.blend_control, key.blend_control, sizeof(in.blend_control));
    static MaskInputs last_in;
    static u32 last_skip = 0, last_trim = 0;
    static bool last_valid = false;
    if (!last_valid || std::memcmp(&in, &last_in, sizeof(in)) != 0) {
      last_skip = BlendSkipMode(key);
      last_trim = OutputTrimMask(key);
      last_in = in;
      last_valid = true;
    }
    if (banjo::renut_gpu::BlendSkipOn() && !BlendSkipExcluded(key.pixel_shader))
      key.blend_skip = last_skip;
    // banjo-nx (banjo_gpu_output_trim, package 28): from the fields above too (the same pipelines: they differ by them).
    if (banjo::renut_gpu::OutputTrimOn())
      key.output_trim = last_trim;
  }
  // banjo-nx (banjo_deko3d_alpha_spec, 2026-10-18): the alpha test's function as the pixel shader's constant 903 (+1):
  // without the test (7) no compare and no discard, and the GPU tests depth before the pixel shader.
  if (ps && banjo::renut_gpu::AlphaSpecOn())
    key.alpha_func = alpha_test_func + 1;
  // banjo-nx (2026-10-20, in-run A/B targets 15 / 16): in the off half of banjo_deko3d_light_branch's or
  // banjo_deko3d_gpr32's A/B the pipelines are built without its constant (911 / 910): keys of their own (reserved
  // bits 0 / 1), so both halves' pipelines stay built. 0 otherwise (the keys as before).
  if (ps) {
    const int ab_off = banjo::renut_gpu::g_ab_off.load(std::memory_order_relaxed);
    if (ab_off == 15 && banjo::renut_gpu::LightBranchOn())
      key.reserved |= 1u;
    else if (ab_off == 16 && banjo::renut_gpu::Gpr32On())
      key.reserved |= 2u;
    // ME3 (2026-12-12, port 106, me3_renut_clamp_7e3): the 7e3 targets with exponent bias 0 (RB_COLOR_INFO: format
    // bits 16-19, bias 20-25). With a bias the Xenos clamps the biased value, which Renut applies only at the resolve:
    // left as it was, as dishonored-nx does.
    static const bool clamp_7e3 = REXCVAR_GET(me3_renut_clamp_7e3);
    if (clamp_7e3) {
      for (uint32_t i = 0; i < t.color_count && i < 4; ++i) {
        const u32 ci = t.colors[i]->color_info;
        const u32 fmt = (ci >> 16) & 0xF;
        if (fmt != 3 && fmt != 12)
          continue;
        const u32 bias = (ci >> 20) & 0x3F;
        if (bias == 0)
          key.reserved |= 1u << (kKeyClamp7e3Shift + i);
        // Said for the first targets of each kind, so a run shows whether the clamp engages at all.
        static uint32_t said_on = 0, said_bias = 0;
        uint32_t &said = bias == 0 ? said_on : said_bias;
        if (said < 8) {
          ++said;
          RGPU_INFO("[7e3] colour target {} at {:08X} ({}x{}, EDRAM format {}, exponent bias {}): {}", i,
                    t.colors[i]->guest_va, t.colors[i]->width, t.colors[i]->height, fmt, bias,
                    bias == 0 ? "output clamped to the 7e3 range (me3_renut_clamp_7e3)"
                              : "not clamped (a biased 7e3 target)");
        }
      }
    }
  }
  return key;
}

// ---------------------------------------------------------------------------
// Memexport. N&B fills vertex buffers (and other data) from vertex shaders that
// write to memory: `mad eA, index, const0100, stream` then eM# (see memExport in
// shader_common.h). A draw whose shaders do gets a window in the export buffer
// per stream constant it uses, seeded from guest memory so unwritten bytes keep
// their value; after the draw the windows are copied to the readback buffer,
// and before anything reads that memory (a draw that reads it, a kickoff or
// present) the list is submitted and waited, and the
// results are written to guest memory, where every other path reads them from.
// Waiting at every draw instead cost a GPU round trip per export draw.

struct MemExportStream {
  u32 base = 0;  // guest physical byte address
  u32 size = 0;  // bytes
  u32 format = 0;      // color format (MemExportElementSize)
  u32 endian = 0;      // Endian128
  u32 num_format = 0;  // SurfaceNumberFormat
};

// Bytes per element of a memexport format: the game's bits per pixel for a
// format of single texels in whole dwords, which is what the shaders write
// (memExport in shader_common.h); 0 for any other.
u32 MemExportElementSize(u32 format) {
  const GpuTextureFormat f = GpuTextureFormat(format & 0x3F);
  u32 block_width, block_height;
  FormatBlockSize(f, block_width, block_height);
  const u32 bpp = FormatBitsPerPixel(f);
  return block_width == 1 && block_height == 1 && bpp % 32 == 0 && bpp <= 128 && bpp != 96
             ? bpp / 8
             : 0;
}

constexpr u32 kMaxMemExportStreams = 4;
constexpr u32 kMaxMemExportBytes = 64u << 20;

// The streams the shader's stream constants describe, laid out as N&B's own
// export passes build them (sub_82316960 before D3DDevice_EndExport): x the
// GPU address in dwords (bits 0-29) tagged 01 in bits 30-31, z the endian in
// bits 0-2, the format in 8-13 and the number format in 16-18, w the element
// count in bits 0-22 (y, z and w carry 0x4B high bits to stay floats).
void GatherMemExportStreams(const ShaderCacheEntry *entry, const FloatConstants &constants,
                            MemExportStream *streams, u32 &count) {
  if (!entry)
    return;
  // banjo-nx (2026-10-19, render-thread proposal 4): whether the shader exports at all, once per entry (static): the
  // 99 % of shaders without exports no longer read their eight cold memExportConstants words at every draw.
  struct ExportSummary {
    const ShaderCacheEntry *entry = nullptr;
    bool any = false;
  };
  static ExportSummary summaries[512];
  const uintptr_t a = reinterpret_cast<uintptr_t>(entry);
  ExportSummary &summary = summaries[((a >> 3) ^ (a >> 12)) & 511];
  if (summary.entry != entry) {
    u32 any = 0;
    for (u32 word = 0; word < 8; ++word)
      any |= entry->memExportConstants[word];
    summary.any = any != 0;
    summary.entry = entry;
  }
  if (!summary.any)
    return;
  // Only the registers the shader exports through (most draws have none).
  for (u32 word = 0; word < 8; ++word) {
    for (u32 bits = entry->memExportConstants[word]; bits; bits &= bits - 1) {
      const u32 r = word * 32 + u32(std::countr_zero(bits));
      const auto *words = reinterpret_cast<const be_u32 *>(constants.Register(r));
      const u32 x = words[0], z = words[2], w = words[3];
      const u32 element = MemExportElementSize((z >> 8) & 0x3F);
      const u32 elements = w & 0x7FFFFF;
      if ((x >> 30) != 1 || !element || !elements) {
        static uint32_t logged = 0;
        if ((x >> 30) == 1 && LogLimited(logged, 8)) {
          RGPU_WARN("Memexport stream in c{} not exported: {:08X} {:08X} {:08X} {:08X} (format "
                    "{}, {} elements)",
                    r, x, u32(words[1]), z, w, (z >> 8) & 0x3F, elements);
        }
        continue;
      }
      MemExportStream stream;
      stream.base = (x & 0x3FFFFFFF) * 4;
      stream.size = std::min(elements * element, kMaxMemExportBytes);
      stream.format = (z >> 8) & 0x3F;
      stream.endian = z & 7;
      stream.num_format = (z >> 16) & 7;
      if (stream.base >= 0x20000000u)
        continue;
      stream.size = std::min(stream.size, 0x20000000u - stream.base);
      bool known = false;
      for (u32 i = 0; i < count; ++i)
        known |= streams[i].base == stream.base && streams[i].size == stream.size;
      if (!known && count < kMaxMemExportStreams)
        streams[count++] = stream;
    }
  }
}

struct PendingExport {
  u32 base = 0;
  u32 size = 0;
  // Its window in the slot's export buffer, and its copy in the slot's
  // readback buffer (the same offset in both).
  uint64_t offset = 0;
};
// The exports a slot's lists made. They reach guest memory once the slot's
// fence is waited (detail::CompleteMemExportsLocked), a frame later; until
// then their windows stay in the slot's export buffer, where the next frame's
// draws seed from them on the GPU (SeedFromPendingExportsLocked).
struct SlotExports {
  std::vector<PendingExport> pending;
  uint64_t used = 0;
};
SlotExports g_exports[kFramesInFlight];

// The 64 KiB granules of physical memory any pending export writes: most
// ranges a draw reads touch none, and skip the lists (PendingExportSlots runs
// for every draw's streams and textures while exports are pending, which is
// always).
constexpr u32 kExportGranuleShift = 16;
constexpr u32 kExportGranules = 0x20000000u >> kExportGranuleShift;
uint64_t g_export_granules[kExportGranules / 64];

void MarkExportGranules(u32 base, u32 size) {
  if (!size)
    return;
  const u32 first = (base & 0x1FFFFFFFu) >> kExportGranuleShift;
  const u32 last = std::min((((base & 0x1FFFFFFFu) + size - 1) >> kExportGranuleShift),
                            kExportGranules - 1);
  for (u32 g = first; g <= last; ++g)
    g_export_granules[g / 64] |= uint64_t(1) << (g % 64);
}

void RebuildExportGranules() {
  std::memset(g_export_granules, 0, sizeof(g_export_granules));
  for (const SlotExports &slot : g_exports) {
    for (const PendingExport &p : slot.pending)
      MarkExportGranules(p.base, p.size);
  }
}

// A word of the bitmap at a time: the bits of the first and last words that
// are in the range, the words between whole.
bool ExportGranulesTouched(u32 base, u32 size) {
  const u32 first = (base & 0x1FFFFFFFu) >> kExportGranuleShift;
  const u32 last = std::min((((base & 0x1FFFFFFFu) + size - 1) >> kExportGranuleShift),
                            kExportGranules - 1);
  if (last < first)
    return false;
  const u32 first_word = first / 64, last_word = last / 64;
  const uint64_t first_mask = ~uint64_t(0) << (first % 64);
  const uint64_t last_mask = ~uint64_t(0) >> (63 - last % 64);
  if (first_word == last_word)
    return (g_export_granules[first_word] & first_mask & last_mask) != 0;
  if (g_export_granules[first_word] & first_mask)
    return true;
  for (u32 w = first_word + 1; w < last_word; ++w) {
    if (g_export_granules[w])
      return true;
  }
  return (g_export_granules[last_word] & last_mask) != 0;
}

bool AnyPendingExports() {
  for (const SlotExports &slot : g_exports) {
    if (!slot.pending.empty())
      return true;
  }
  return false;
}

// A GPU physical address, or a guest VA in the physical windows, as a physical
// address (other VAs come out as unrelated addresses, which at worst flush the
// exports early).
u32 PhysicalAddress(u32 address) {
  return address >= 0x20000000u ? d3d::CpuToGpuAddress(address) & 0x1FFFFFFFu : address;
}

// The slots (a mask) with a pending export that will write memory overlapping
// [address, address + size).
u32 PendingExportSlots(u32 address, u32 size) {
  if (!size)
    return 0;
  const u32 base = PhysicalAddress(address);
  if (!ExportGranulesTouched(base, size))
    return 0;
  u32 slots = 0;
  for (u32 slot = 0; slot < kFramesInFlight; ++slot) {
    for (const PendingExport &p : g_exports[slot].pending) {
      if (base < p.base + p.size && p.base < base + size) {
        slots |= 1u << slot;
        break;
      }
    }
  }
  return slots;
}

// The pending export window holding the newest data of all of [base, base +
// size) (physical): the newest pending export overlapping it, if it covers it
// whole. Its slot and the offset of 'base' in that slot's export buffer.
bool FindExportWindow(u32 base, u32 size, u32 &slot, uint64_t &offset) {
  const auto &s = State();
  // Oldest slot first, and a slot's exports in the order they were drawn.
  const PendingExport *newest = nullptr;
  u32 newest_slot = 0;
  for (u32 k = 1; k <= kFramesInFlight; ++k) {
    const u32 at = (s.frame + k) % kFramesInFlight;
    for (const PendingExport &p : g_exports[at].pending) {
      if (base < p.base + p.size && p.base < base + size) {
        newest = &p;
        newest_slot = at;
      }
    }
  }
  if (!newest || base < newest->base || base + size > newest->base + newest->size)
    return false;
  slot = newest_slot;
  offset = newest->offset + (base - newest->base);
  return true;
}

// Whether UploadVertexFetchData copies the buffer of fetch constant
// 'fetch_index' (read by vfetchMemory / vfetchBound) from a pending export's
// window on the GPU, which it does when the window holds all of it.
bool FetchFromExportWindow(const GuestDevice &device, const DrawCall &call, u32 fetch_index,
                           u32 &slot, uint64_t &offset) {
  if (call.up_vertices && fetch_index == d3d::kFirstVertexFetchIndex + d3d::StreamFetchIndex(0))
    return false;
  const u32 base = device.VertexFetchWord(fetch_index, 0) & ~3u;
  const u32 size = std::min(device.VertexFetchWord(fetch_index, 1) & 0x3FFFFFCu, kMaxFetchCopyBytes);
  return base && size && PendingExportSlots(base, size) && FindExportWindow(base, size, slot, offset);
}

// A vertex stream built on the GPU from the export window that holds its
// newest data (ConvertExportedStreamsLocked).
struct ExportedStream {
  u32 slot = 0;          // whose export buffer holds the window
  uint64_t offset = 0;   // of the stream's first byte there
  u32 stride = 0;        // guest
  u32 host_stride = 0;
  u32 vertex_count = 0;  // in the stream's buffer
  u32 element_count = 0;
  u32 elements[2 * kStreamConvertMaxElements] = {};  // StreamConvertPush::elements
};

// Whether a draw can read vertex stream 'stream' from a pending export's
// window instead of guest memory: the window holds the newest data of all of
// the stream's buffer (FindExportWindow), and stream_convert_cs can build its
// host layout (word-aligned elements, few enough of them). Shader reads
// through vfetchBound get the window's bytes too (UploadVertexFetchData).
bool FindExportedStream(const GuestDevice &device, const DrawCall &call, const ShaderRecord &vs,
                        const u32 *shader_strides, const VertexDeclarationRecord &declaration,
                        u32 stream, ExportedStream &out) {
  const auto &s = State();
  if (!s.stream_convert_pipeline || stream >= kMaxVertexStreams || (stream == 0 && call.up_vertices))
    return false;
  const HostVertexStream &hs = declaration.layout.streams[stream];
  if (!hs.used)
    return false;
  const u32 fetch_index = d3d::kFirstVertexFetchIndex + d3d::StreamFetchIndex(stream);
  const u32 base = device.VertexFetchWord(fetch_index, 0) & ~3u;
  const u32 size = device.VertexFetchWord(fetch_index, 1) & 0x3FFFFFCu;
  if (!base || !size || !PendingExportSlots(base, size))
    return false;
  const StreamSource src = GetStreamSource(device, call, vs, shader_strides, stream);
  if (!src.stride || src.stride % 4 || src.stride / 4 > kStreamConvertMaxStrideWords ||
      hs.host_stride % 4 || hs.elements.size() > kStreamConvertMaxElements) {
    return false;
  }
  u32 elements[2 * kStreamConvertMaxElements] = {};
  for (size_t i = 0; i < hs.elements.size(); ++i) {
    const HostVertexElement &e = hs.elements[i];
    if (e.guest_offset % 4 || e.guest_offset + 4 > src.stride)
      return false;
    const bool expand = e.conversion == ElementConversion::ExpandFloat;
    // As ConvertVertices: swapping the halves too is the endian mode ^ 3.
    const u32 endian = !expand && e.swap_halves ? src.endian ^ 3 : src.endian;
    u32 type = e.type.format | (e.type.is_signed ? 1u << 8 : 0u) | (e.type.is_integer ? 1u << 9 : 0u);
    for (u32 c = 0; c < 4; ++c)
      type |= u32(e.type.swizzle[c] & 7) << (10 + 3 * c);
    elements[2 * i] = (e.guest_offset / 4) | (e.host_offset / 4) << 8 | endian << 16 |
                      (expand ? 1u : 0u) << 18 | (e.host_size / 4 & 7) << 19;
    elements[2 * i + 1] = type;
  }
  if (!FindExportWindow(base, size, out.slot, out.offset))
    return false;
  out.stride = src.stride;
  out.host_stride = hs.host_stride;
  out.vertex_count = size / src.stride;
  out.element_count = u32(hs.elements.size());
  std::memcpy(out.elements, elements, sizeof(elements));
  return true;
}

// Why a draw needs the pending exports in guest memory first (see
// DrawNeedsExportFlush).
enum class ExportRead : u32 {
  None,
  Stream,    // a declared vertex stream
  Fetch,     // a vertex fetch by address (vfetchMemory)
  Index,     // the index buffer
  Texture,
  Capacity,  // its exports would not fit the readback buffer beside theirs
};

// Whether pending exports must reach guest memory before a draw, and whose
// ('slots', a mask): it reads memory they write (its vertex streams, bound or
// read by address, indices or textures), or its exports would not fit this
// slot's buffers beside theirs (growing them would lose their windows). Any
// other draw can be recorded while they are still on the GPU, and so can one
// whose streams are built from the export windows (FindExportedStream) or
// whose own exports are seeded from them (SeedFromPendingExportsLocked).
ExportRead DrawNeedsExportFlush(const GuestDevice &device, const DrawCall &call,
                                const ShaderRecord &vs, const ShaderRecord *ps,
                                const VertexDeclarationRecord &declaration,
                                const u32 *shader_strides, const MemExportStream *exports, u32 count,
                                u32 &slots) {
  const u32 current = 1u << State().frame;
  auto fetch_slots = [&](u32 fetch_index) {
    const u32 w0 = device.VertexFetchWord(fetch_index, 0);
    const u32 w1 = device.VertexFetchWord(fetch_index, 1);
    return PendingExportSlots(w0 & ~3u, w1 & 0x3FFFFFCu);
  };
  auto found = [&](ExportRead read, u32 found_slots) {
    slots = found_slots;
    return read;
  };
  u32 streams_checked = 0;
  for (const GuestVertexElement &e : declaration.elements) {
    const u32 stream = u16(e.Stream);
    if (stream >= kMaxVertexStreams || (streams_checked & (1u << stream)))
      continue;
    streams_checked |= 1u << stream;
    // A Begin/DrawVerticesUP draw's stream 0 is its own vertices, whatever
    // buffer the fetch constant still names: nothing of it is read from
    // memory.
    if (stream == 0 && call.up_vertices)
      continue;
    const u32 fetch_index = d3d::kFirstVertexFetchIndex + d3d::StreamFetchIndex(stream);
    if (const u32 found_slots = fetch_slots(fetch_index)) {
      // A stream the host layout reads is built from the export window; one it
      // does not (no host input) is read only by vfetchBound, whose copy the
      // window supplies (UploadVertexFetchData).
      ExportedStream exported;
      u32 slot;
      uint64_t offset;
      const bool on_gpu =
          declaration.layout.streams[stream].used
              ? FindExportedStream(device, call, vs, shader_strides, declaration, stream, exported)
              : FetchFromExportWindow(device, call, fetch_index, slot, offset);
      if (!on_gpu)
        return found(ExportRead::Stream, found_slots);
    }
  }
  if (vs.entry) {
    for (u32 bits = vs.entry->vertexFetchMemoryMask; bits; bits &= bits - 1) {
      const u32 fetch_index = 64 + u32(std::countr_zero(bits));
      if (const u32 found_slots = fetch_slots(fetch_index)) {
        u32 slot;
        uint64_t offset;
        if (!FetchFromExportWindow(device, call, fetch_index, slot, offset))
          return found(ExportRead::Fetch, found_slots);
      }
    }
  }
  // A tessellated draw's "indices" are only adaptive edge factors, which set
  // its level (PrepareTessellation): the ones in guest memory, from a frame
  // before, set it as well. N&B's water computes them with memexport before
  // each draw, and waiting for them was two GPU round trips a frame.
  if (call.indexed && !call.up_indices && !call.tessellation) {
    const auto *ib = GuestPtr<const d3d::IndexBuffer>(device.U32(d3d::kDeviceOffsetIndexBuffer));
    if (ib) {
      if (const u32 found_slots = PendingExportSlots(ib->Address, ib->Size))
        return found(ExportRead::Index, found_slots);
    }
  }
  const u32 texture_mask =
      (vs.entry ? vs.entry->textureFetchMask : 0) | (ps && ps->entry ? ps->entry->textureFetchMask : 0);
  for (u32 bits = texture_mask; bits; bits &= bits - 1) {
    u32 pages[2], sizes[2];
    TextureGuestExtent(DeviceTextureFetch(device.dev(), u32(std::countr_zero(bits))), pages, sizes);
    for (u32 i = 0; i < 2; ++i) {
      if (!pages[i])
        continue;
      if (const u32 found_slots = PendingExportSlots(pages[i] << 12, sizes[i]))
        return found(ExportRead::Texture, found_slots);
    }
  }
  // banjo-nx (2026-10-19, render-thread proposal 4): the draw's exports, gathered once (DrawStateLocked).
  uint64_t bytes = 0;
  for (u32 i = 0; i < count; ++i)
    bytes += (exports[i].size + 255u) & ~255u;
  const auto &s = State();
  const uint64_t used = g_exports[s.frame].used;
  if (bytes && used &&
      used + bytes > std::min(s.memexport_capacity[s.frame], s.memexport_readback_capacity[s.frame])) {
    return found(ExportRead::Capacity, current);
  }
  return ExportRead::None;
}

// Recreates 'buffer' with at least 'size' bytes when it is smaller.
bool EnsureBuffer(std::unique_ptr<plume::RenderBuffer> &buffer, uint64_t &capacity, uint64_t size,
                  const plume::RenderBufferDesc &desc_template, const char *name) {
  if (buffer && capacity >= size)
    return true;
  uint64_t grown = std::max<uint64_t>(capacity * 2, 4u << 20);
  while (grown < size)
    grown *= 2;
  plume::RenderBufferDesc desc = desc_template;
  desc.size = grown;
  if (buffer)
    Video::RetireLocked(std::move(buffer));
  buffer = State().device->createBuffer(desc);
  capacity = buffer ? grown : 0;
  if (buffer)
    buffer->setName(name);
  return buffer != nullptr;
}

// The current slot's export buffer, in its unordered-access state (created on
// first use).
plume::RenderBuffer *MemExportBufferLocked(VideoState &s, uint64_t size = 256) {
  auto &buffer = s.memexport_buffer[s.frame];
  const bool had = buffer && s.memexport_capacity[s.frame] >= size;
  if (!EnsureBuffer(buffer, s.memexport_capacity[s.frame], size,
                    plume::RenderBufferDesc::DefaultBuffer(
                        0, StorageBufferFlags() | AddressableBufferFlags()),
                    "renut memexport buffer")) {
    return nullptr;
  }
  if (!had) {
    s.command_list->barriers(plume::RenderBarrierStage::GRAPHICS,
                             plume::RenderBufferBarrier(buffer.get(),
                                                        plume::RenderBufferAccess::WRITE));
  }
  return buffer.get();
}

// A part of a draw's export window whose seed comes from a pending export's
// window instead of guest memory.
struct SeedPiece {
  u32 slot = 0;
  uint64_t source = 0;  // in the slot's export buffer
  uint64_t dest = 0;    // in the current slot's export buffer
  u32 size = 0;
};

// Guest memory lacks what the pending exports will write there, the older
// slots' and this slot's own earlier draws': copies their windows over the
// parts of the draw's windows they overlap, each byte from the newest export
// of it (the copies of one batch are unordered, so no two overlap). Waiting
// for this slot's instead cost a GPU round trip per such draw, the whole
// frame's GPU work so far. A slot's own windows pass through its scratch
// buffer, as a buffer cannot be copied into itself. The copies wait for the
// guest seed through the buffer's unordered-access state in between.
bool SeedFromPendingExportsLocked(VideoState &s, plume::RenderBuffer *buffer,
                                  const MemExportStream *streams, u32 count, const u32 *offsets) {
  static std::vector<SeedPiece> pieces;
  static std::vector<std::pair<u32, u32>> covered;  // [begin, end), newer exports
  static std::vector<std::pair<u32, u32>> parts;
  pieces.clear();
  for (u32 i = 0; i < count; ++i) {
    const u32 stream_begin = streams[i].base, stream_end = streams[i].base + streams[i].size;
    covered.clear();
    // Newest first: this slot's latest draw, back to the oldest slot's first.
    for (u32 k = kFramesInFlight; k >= 1; --k) {
      const u32 slot = (s.frame + k) % kFramesInFlight;
      if (!s.memexport_buffer[slot])
        continue;
      const auto &pending = g_exports[slot].pending;
      for (auto p = pending.rbegin(); p != pending.rend(); ++p) {
        const u32 begin = std::max(p->base, stream_begin);
        const u32 end = std::min(p->base + p->size, stream_end);
        if (begin >= end)
          continue;
        // What of [begin, end) no newer export covers.
        parts.assign(1, {begin, end});
        for (const auto &[cb, ce] : covered) {
          for (size_t j = 0; j < parts.size();) {
            const auto [pb, pe] = parts[j];
            if (ce <= pb || pe <= cb) {
              ++j;
              continue;
            }
            parts.erase(parts.begin() + j);
            if (pb < cb)
              parts.insert(parts.begin() + j++, {pb, cb});
            if (ce < pe)
              parts.insert(parts.begin() + j++, {ce, pe});
          }
        }
        for (const auto &[pb, pe] : parts) {
          pieces.push_back({slot, p->offset + (pb - p->base),
                            offsets[i] + uint64_t(pb - stream_begin), pe - pb});
        }
        covered.push_back({begin, end});
      }
    }
  }
  if (pieces.empty())
    return true;

  // This slot's own pieces go to the scratch buffer first.
  uint64_t own_bytes = 0;
  for (const SeedPiece &piece : pieces) {
    if (piece.slot == s.frame)
      own_bytes += piece.size;
  }
  plume::RenderBuffer *scratch = nullptr;
  uint64_t scratch_offset = 0;
  if (own_bytes) {
    uint64_t &used = s.memexport_scratch_used[s.frame];
    if (!s.memexport_scratch[s.frame] || used + own_bytes > s.memexport_scratch_capacity[s.frame]) {
      // Copies recorded before still use the old one, retired with the slot.
      if (!EnsureBuffer(s.memexport_scratch[s.frame], s.memexport_scratch_capacity[s.frame],
                        used + own_bytes, plume::RenderBufferDesc::DefaultBuffer(0),
                        "renut memexport scratch")) {
        return false;
      }
      used = 0;
    }
    scratch = s.memexport_scratch[s.frame].get();
    scratch_offset = used;
    used += own_bytes;
  }

  plume::RenderCommandList *cmd = s.command_list;
  plume::RenderBufferBarrier barriers[kFramesInFlight + 1];
  u32 barrier_count = 0;
  if (scratch) {
    barriers[0] = plume::RenderBufferBarrier(buffer, plume::RenderBufferAccess::READ);
    barriers[1] = plume::RenderBufferBarrier(scratch, plume::RenderBufferAccess::WRITE);
    cmd->barriers(plume::RenderBarrierStage::COPY, barriers, 2);
    uint64_t at = scratch_offset;
    for (const SeedPiece &piece : pieces) {
      if (piece.slot != s.frame)
        continue;
      cmd->copyBufferRegion(plume::RenderBufferReference(scratch, at),
                            plume::RenderBufferReference(buffer, piece.source), piece.size);
      at += piece.size;
    }
    barriers[barrier_count++] = plume::RenderBufferBarrier(scratch, plume::RenderBufferAccess::READ);
  }
  barriers[barrier_count++] = plume::RenderBufferBarrier(buffer, plume::RenderBufferAccess::WRITE);
  for (u32 k = 1; k < kFramesInFlight; ++k) {
    const u32 slot = (s.frame + k) % kFramesInFlight;
    if (s.memexport_buffer[slot]) {
      barriers[barrier_count++] =
          plume::RenderBufferBarrier(s.memexport_buffer[slot].get(), plume::RenderBufferAccess::READ);
    }
  }
  cmd->barriers(plume::RenderBarrierStage::COPY, barriers, barrier_count);
  uint64_t at = scratch_offset;
  for (const SeedPiece &piece : pieces) {
    if (piece.slot == s.frame) {
      cmd->copyBufferRegion(plume::RenderBufferReference(buffer, piece.dest),
                            plume::RenderBufferReference(scratch, at), piece.size);
      at += piece.size;
    } else {
      cmd->copyBufferRegion(plume::RenderBufferReference(buffer, piece.dest),
                            plume::RenderBufferReference(s.memexport_buffer[piece.slot].get(),
                                                         piece.source),
                            piece.size);
    }
  }
  // Back to unordered access, as the other export buffers were.
  barrier_count = 0;
  for (u32 slot = 0; slot < kFramesInFlight; ++slot) {
    if (s.memexport_buffer[slot]) {
      barriers[barrier_count++] =
          plume::RenderBufferBarrier(s.memexport_buffer[slot].get(), plume::RenderBufferAccess::WRITE);
    }
  }
  cmd->barriers(plume::RenderBarrierStage::GRAPHICS, barriers, barrier_count);
  return true;
}

// Seeds the draw's export windows from guest memory (and the older slots'
// pending exports) and fills its stream table. The windows follow the slot's
// earlier ones in its export buffer, which keeps them for later draws' seeds;
// returns their offsets.
bool PrepareMemExportLocked(VideoState &s, const MemExportStream *streams, u32 count,
                            SharedConstants &sc, u32 *offsets) {
  const uint64_t used = g_exports[s.frame].used;
  uint64_t total = used;
  for (u32 i = 0; i < count; ++i) {
    offsets[i] = u32(total);
    total += (streams[i].size + 255u) & ~255u;
  }
  plume::RenderBuffer *buffer = MemExportBufferLocked(s, total);
  if (!buffer || !EnsureBuffer(s.memexport_readback[s.frame], s.memexport_readback_capacity[s.frame],
                               total, plume::RenderBufferDesc::ReadbackBuffer(0),
                               "renut memexport readback")) {
    return false;
  }
  plume::RenderCommandList *cmd = s.command_list;
  cmd->barriers(plume::RenderBarrierStage::COPY,
                plume::RenderBufferBarrier(buffer, plume::RenderBufferAccess::WRITE));
  for (u32 i = 0; i < count; ++i) {
    UploadAllocation seed = Video::UploadsLocked().Allocate(streams[i].size, 256);
    const u8 *guest = GuestPhysicalPtr<const u8>(streams[i].base);
    if (!seed || !guest)
      return false;
    std::memcpy(seed.cpu, guest, streams[i].size);
    cmd->copyBufferRegion(plume::RenderBufferReference(buffer, offsets[i]), seed.ref,
                          streams[i].size);
    sc.memexport_streams[i][0] = streams[i].base;
    sc.memexport_streams[i][1] = streams[i].size;
    sc.memexport_streams[i][2] = offsets[i];
  }
  cmd->barriers(plume::RenderBarrierStage::GRAPHICS,
                plume::RenderBufferBarrier(buffer, plume::RenderBufferAccess::WRITE));
  return SeedFromPendingExportsLocked(s, buffer, streams, count, offsets);
}

// After the draw: copies its windows to the slot's readback buffer, pending
// until the slot's fence is waited.
void FinishMemExportLocked(VideoState &s, const MemExportStream *streams, u32 count,
                           const u32 *offsets) {
  plume::RenderCommandList *cmd = s.command_list;
  plume::RenderBuffer *buffer = s.memexport_buffer[s.frame].get();
  plume::RenderBuffer *readback = s.memexport_readback[s.frame].get();
  SlotExports &slot = g_exports[s.frame];
  cmd->barriers(plume::RenderBarrierStage::COPY,
                plume::RenderBufferBarrier(buffer, plume::RenderBufferAccess::READ));
  for (u32 i = 0; i < count; ++i) {
    cmd->copyBufferRegion(plume::RenderBufferReference(readback, offsets[i]),
                          plume::RenderBufferReference(buffer, offsets[i]), streams[i].size);
    slot.pending.push_back({streams[i].base, streams[i].size, offsets[i]});
    MarkExportGranules(streams[i].base, streams[i].size);
    slot.used = offsets[i] + ((streams[i].size + 255u) & ~255u);
  }
  cmd->barriers(plume::RenderBarrierStage::GRAPHICS,
                plume::RenderBufferBarrier(buffer, plume::RenderBufferAccess::WRITE));
}

// Brings the pending exports of 'slots' to guest memory, with those of every
// older slot (so a later export of the same memory lands last): waits for the
// older slots' fences, and submits the open list and waits for it when the
// current slot is one of them.
void WaitForExportsLocked(u32 slots) {
  auto &s = State();
  u32 last = 0;  // in age order: 1 is the oldest slot, kFramesInFlight the current one
  for (u32 k = 1; k <= kFramesInFlight; ++k) {
    if (slots & (1u << ((s.frame + k) % kFramesInFlight)))
      last = k;
  }
  for (u32 k = 1; k <= last; ++k) {
    const u32 slot = (s.frame + k) % kFramesInFlight;
    if (g_exports[slot].pending.empty())
      continue;
    if (slot == s.frame)
      detail::SubmitAndWaitLocked(s);
    else
      detail::WaitSlotLocked(s, slot);
    detail::CompleteMemExportsLocked(slot);
  }
}

// Builds the host vertices of the draw's streams whose newest data is in a
// pending export's window (FindExportedStream; DrawNeedsExportFlush did not
// wait for those) with stream_convert_cs, into the slot's stream buffer.
// Records dispatches: before the framebuffer is bound.
bool ConvertExportedStreamsLocked(VideoState &s, const GuestDevice &device, const DrawCall &call,
                                  const ShaderRecord &vs, const u32 *shader_strides,
                                  const VertexDeclarationRecord &declaration, const Geometry &g,
                                  GpuStreams &out) {
  if (!s.stream_convert_pipeline || !AnyPendingExports() || REXCVAR_GET(banjo_renut_diag_no_stream_convert))
    return true;
  struct Job {
    u32 stream;
    ExportedStream src;
    u32 first, count;
  };
  // banjo-nx (2026-10-19, render-thread proposal 4): storage only (ExportedStream's member initialisers zeroed all 16
  // jobs, about 1.8 KB, at every draw while exports were pending); a job is made for each stream that has one.
  alignas(Job) unsigned char job_storage[sizeof(Job) * kMaxVertexStreams];
  Job *jobs = reinterpret_cast<Job *>(job_storage);
  u32 job_count = 0;
  uint64_t total = 0;
  for (u32 stream = 0; stream < kMaxVertexStreams; ++stream) {
    if (!declaration.layout.streams[stream].used)
      continue;
    const u32 fetch_index = d3d::kFirstVertexFetchIndex + d3d::StreamFetchIndex(stream);
    const u32 base = device.VertexFetchWord(fetch_index, 0) & ~3u;
    const u32 size = device.VertexFetchWord(fetch_index, 1) & 0x3FFFFFCu;
    if (!PendingExportSlots(base, size))
      continue;
    Job &job = *new (&jobs[job_count]) Job{stream};  // made in place, kept by the ++job_count below
    if (!FindExportedStream(device, call, vs, shader_strides, declaration, stream, job.src))
      continue;
    // The vertices BindStreams would convert.
    job.first = g.first_vertex;
    if (job.first >= job.src.vertex_count)
      continue;
    job.count = std::min(g.vertex_range, job.src.vertex_count - job.first);
    if (!job.count)
      continue;
    total += (uint64_t(job.count) * job.src.host_stride + 255u) & ~uint64_t(255);
    ++job_count;
  }
  if (!job_count)
    return true;

  // A buffer too small is replaced; the draws before still read the old one,
  // retired with the slot.
  uint64_t &used = s.exported_streams_used[s.frame];
  if (!s.exported_streams[s.frame] || used + total > s.exported_streams_capacity[s.frame]) {
    if (!EnsureBuffer(s.exported_streams[s.frame], s.exported_streams_capacity[s.frame],
                      used + total,
                      plume::RenderBufferDesc::DefaultBuffer(
                          0, StorageBufferFlags() | plume::RenderBufferFlag::VERTEX),
                      "renut exported streams")) {
      return false;
    }
    used = 0;
  }
  plume::RenderBuffer *dest = s.exported_streams[s.frame].get();
  const plume::RenderBuffer *buffers[kStreamConvertBuffers];
  for (u32 slot = 0; slot < kFramesInFlight; ++slot)
    buffers[slot] = s.memexport_buffer[slot] ? s.memexport_buffer[slot].get() : dest;
  buffers[kFramesInFlight] = dest;
  if (!s.stream_convert_set ||
      std::memcmp(buffers, s.stream_convert_set_buffers, sizeof(buffers)) != 0) {
    // Dispatches recorded before still use the old set.
    Video::RetireLocked(std::move(s.stream_convert_set));
    s.stream_convert_set = detail::CreateStreamConvertSet(s);
    if (!s.stream_convert_set)
      return false;
    for (u32 i = 0; i < kStreamConvertBuffers; ++i)
      s.stream_convert_set->setBuffer(i, buffers[i]);
    std::memcpy(s.stream_convert_set_buffers, buffers, sizeof(buffers));
  }

  plume::RenderCommandList *cmd = s.command_list;
  plume::RenderBufferBarrier barriers[kFramesInFlight + 1];
  u32 barrier_count = 0;
  barriers[barrier_count++] = plume::RenderBufferBarrier(dest, plume::RenderBufferAccess::WRITE);
  for (u32 slot = 0; slot < kFramesInFlight; ++slot) {
    if (s.memexport_buffer[slot]) {
      barriers[barrier_count++] =
          plume::RenderBufferBarrier(s.memexport_buffer[slot].get(), plume::RenderBufferAccess::WRITE);
    }
  }
  static const uint32_t kProfileLabel = gpu_profile::Label("exported stream conversion");
  gpu_profile::Mark(s, kProfileLabel);
  cmd->barriers(plume::RenderBarrierStage::COMPUTE, barriers, barrier_count);
  cmd->setComputePipelineLayout(s.stream_convert_layout.get());
  cmd->setPipeline(s.stream_convert_pipeline.get());
  cmd->setComputeDescriptorSet(s.stream_convert_set.get(), 0);
  for (u32 i = 0; i < job_count; ++i) {
    const Job &job = jobs[i];
    const u32 bytes = job.count * job.src.host_stride;
    StreamConvertPush push{};
    push.source = job.src.slot;
    push.source_offset = u32(job.src.offset + uint64_t(job.first) * job.src.stride);
    push.dest_offset = u32(used);
    push.vertices = job.count;
    push.guest_stride_words = job.src.stride / 4;
    push.host_stride_words = job.src.host_stride / 4;
    push.element_count = job.src.element_count;
    std::memcpy(push.elements, job.src.elements, sizeof(push.elements));
    cmd->setComputePushConstants(0, &push, 0, sizeof(push));  // banjo-nx: the size (the record worker copies it)
    cmd->dispatch((job.count * job.src.element_count + 63) / 64, 1, 1);
    out.ref[job.stream] = plume::RenderBufferReference(dest, used);
    out.bytes[job.stream] = bytes;
    used += (uint64_t(bytes) + 255u) & ~uint64_t(255);
  }
  barriers[0] = plume::RenderBufferBarrier(dest, plume::RenderBufferAccess::READ);
  cmd->barriers(plume::RenderBarrierStage::GRAPHICS, barriers, barrier_count);
  // The compute pipeline replaced the graphics one (D3D12), and the barriers
  // end any render pass.
  g_bound.pipeline = nullptr;
  g_bound.framebuffer = nullptr;
  return true;
}

// Stands in for a null vertex declaration: the vertex shader fetches its data
// by address (vfetchMemory), and any input it declares reads the zero stream.
VertexDeclarationRecord &NoDeclaration() {
  static VertexDeclarationRecord record = [] {
    VertexDeclarationRecord r;
    r.layout = BuildHostVertexLayout(nullptr, 0);
    r.layout_hash = 0x4E4F44454300ull;  // any value no FNV hash of a real layout hits
    return r;
  }();
  return record;
}

} // namespace

namespace detail {

void FinishRecordingLocked(VideoState &) {
  FlushVertexFillsLocked();
  FlushTextureFillsLocked();
}

} // namespace detail

namespace {
// ME2 (2026-11-12, backported from the Dunwall port: a console crash at the main menu during a load): a queued fill
// read guest memory that was no longer mapped (the start of a page: a vertex buffer freed, or a stream sized past its
// allocation, between the draw and this flush, there a forced submit for a memexport draw). The render thread faulted.
// Each fill's guest pages are checked first; one that cannot be read is converted from zeros and logged.
bool GuestRangeReadableUncached(const u8 *guest, size_t bytes);

// 2026-11-21 (Switch: GuestRangeReadable + QueryRegionInfo 4-10 % of the render
// thread): the same ranges are checked at every flush of every frame. A range found readable is remembered until the
// guest heaps change what is mapped (Memory::release_generation: any Decommit, Release, or Protect without read
// access); then every range is checked again. A direct-mapped table of exact ranges (render thread only). Code default
// off; renut_readable_memo = true in the toml.
REXCVAR_DEFINE_BOOL(renut_readable_memo, false, "Nuts&Bolts/Renderer",
                    "The deferred vertex fills' check that guest memory is still mapped remembers a readable range "
                    "until the guest heaps decommit, release or read-protect any memory")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
struct ReadableMemo {
  const u8 *guest = nullptr;
  size_t bytes = 0;
  uint64_t generation = 0;  // release_generation + 1 when it was found readable (0: empty)
};
ReadableMemo g_readable_memo[4096];
uint64_t g_readable_memo_hits = 0, g_readable_memo_checks = 0;
uint64_t g_release_kinds_seen[3] = {};

bool GuestRangeReadable(const u8 *guest, size_t bytes) {
  if (!guest || !bytes)
    return true;
  static const bool memo_on = REXCVAR_GET(renut_readable_memo);
  auto *memory = memo_on ? REX_KERNEL_MEMORY() : nullptr;
  if (!memory)
    return GuestRangeReadableUncached(guest, bytes);
  const uint64_t generation = memory->release_generation() + 1;
  const uint64_t key = uint64_t(reinterpret_cast<uintptr_t>(guest)) ^ (uint64_t(bytes) << 36);
  ReadableMemo &m = g_readable_memo[(key * 0x9E3779B97F4A7C15ull) >> 52];
  ++g_readable_memo_checks;
  if ((g_readable_memo_checks & 4095) == 0) {  // [readable-memo]
    static auto window = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    if (now - window >= std::chrono::seconds(10)) {
      window = now;
      uint64_t kinds[3];
      for (int k = 0; k < 3; ++k)
        kinds[k] = memory->release_kind_count(k);
      RGPU_INFO("[readable-memo] 10 s: {} of {} checks memoized; heap releases decommit {} release {} protect {} "
                "(renut_readable_memo)",
                g_readable_memo_hits, g_readable_memo_checks, kinds[0] - g_release_kinds_seen[0],
                kinds[1] - g_release_kinds_seen[1], kinds[2] - g_release_kinds_seen[2]);
      std::copy(std::begin(kinds), std::end(kinds), std::begin(g_release_kinds_seen));
      g_readable_memo_hits = 0;
      g_readable_memo_checks = 1;
    }
  }
  if (m.generation == generation && m.guest == guest && m.bytes == bytes) {
    ++g_readable_memo_hits;
    return true;
  }
  // By physical page as well (2026-11-19: the exact ranges answered 57 %, with no release at all: draws read other
  // vertex ranges of the same buffers): a range of physical memory whose 4 KB pages were all found readable at this
  // generation. u32 generations (0: never; a wrap after 4 billion releases would only give stale "unknown").
  static std::vector<u32> page_generation(0x20000u, 0u);
  const u32 generation32 = u32(generation) ? u32(generation) : 1u;
  // Only pointers into the raw physical view (all of physical memory, one host mapping): the guest's virtual views of it
  // (0xA0000000...) are protected per view, so a page readable through one is not proven readable through another.
  static const uintptr_t physical_base = reinterpret_cast<uintptr_t>(memory->physical_membase());
  const uintptr_t raw = reinterpret_cast<uintptr_t>(guest) - physical_base;
  const u32 physical = physical_base && raw < 0x20000000u ? u32(raw) : UINT32_MAX;
  const bool paged = physical != UINT32_MAX && bytes <= 0x20000000u - physical;
  const u32 first_page = paged ? physical >> 12 : 0, last_page = paged ? u32((uint64_t(physical) + bytes - 1) >> 12) : 0;
  if (paged) {
    bool all = true;
    for (u32 page = first_page; page <= last_page && all; ++page)
      all = page_generation[page] == generation32;
    if (all) {
      ++g_readable_memo_hits;
      m = {guest, bytes, generation};
      return true;
    }
  }
  if (!GuestRangeReadableUncached(guest, bytes))
    return false;
  m = {guest, bytes, generation};  // the generation read before the check: a release during it misses the memo
  if (paged)
    std::fill(page_generation.begin() + first_page, page_generation.begin() + last_page + 1, generation32);
  return true;
}

bool GuestRangeReadableUncached(const u8 *guest, size_t bytes) {
  // The host mapping itself (the Switch's guest memory core tracks it; VirtualQuery / mincore elsewhere), not the
  // guest heap's page table: Renut's own blocks (the Begin*Vertices scratch, records::AllocPhysicalBlock) are mapped
  // without being in it (2026-11-09: 16,000 false "not mapped" in 3 minutes, their vertices drawn as zeros).
  if (!guest || !bytes)
    return true;
  // 2026-11-17 (1 fps in the world: 77 % of the render thread here, in VirtualQuery): the write tracking
  // protects single pages, so a large stream's span is one VirtualQuery per 4 KB page. First the guest heap's own page
  // table (no system call; a freed or decommitted page reads as no access there): readable there is readable. Only a
  // range it does not vouch for (Renut's own blocks are in no heap's table, or memory really gone) takes the host
  // mapping walk below.
  if (auto *memory = REX_KERNEL_MEMORY()) {
    const uintptr_t membase = reinterpret_cast<uintptr_t>(memory->virtual_membase());
    const uintptr_t at = reinterpret_cast<uintptr_t>(guest);
    // Whether the physical heap has [phys, phys + bytes) committed (all of physical memory is one host view, so
    // committed there is readable through every view of it).
    auto physical_committed = [&](uint64_t phys) {
      auto *physical = memory->GetPhysicalHeap();
      const uint64_t high_phys = phys + bytes - 1;
      if (!physical || high_phys > 0x1FFFFFFFull)
        return false;
      u32 at_phys = u32(phys) & ~0xFFFu;
      for (int i = 0; i < 64 && uint64_t(at_phys) <= high_phys; ++i) {
        rex::memory::HeapAllocationInfo info{};
        if (!physical->QueryRegionInfo(at_phys, &info) || !(info.state & rex::memory::kMemoryAllocationCommit) ||
            !info.region_size)
          return false;
        if (uint64_t(at_phys) + info.region_size > high_phys)
          return true;
        at_phys += info.region_size;
      }
      return false;
    };
    // 2026-11-17 (still 1 fps in the world with the fast paths below: 98 % of the render thread in the
    // walk at the end, and no [readable-slow] line): the stream pointers are in the host's *physical* view
    // (physical_membase, TranslatePhysical), which the checks below (the virtual view) never saw.
    {
      const uintptr_t physbase = reinterpret_cast<uintptr_t>(memory->physical_membase());
      if (physbase && at >= physbase && at - physbase < 0x20000000u) {
        if (physical_committed(at - physbase))
          return true;
        static std::atomic<uint32_t> slow_phys{0};
        const uint32_t n = slow_phys.fetch_add(1, std::memory_order_relaxed);
        if (n < 8 || (n & (n - 1)) == 0)
          RGPU_INFO("[readable-slow] physical #{}: {:08X} + {:#x} bytes: not committed in the physical heap", n + 1,
                    u32(at - physbase), bytes);
      }
    }
    if (at >= membase && at - membase + bytes <= (uint64_t(1) << 32)) {
      const u32 low = memory->HostToGuestVirtual(guest);
      const uint64_t high = uint64_t(low) + bytes - 1;
      if (high <= 0xFFFFFFFFull) {
        auto *heap = memory->LookupHeap(low);
        const bool same_heap = heap && heap == memory->LookupHeap(u32(high));
        if (same_heap && heap->QueryRangeAccess(low, u32(high)) != rex::memory::PageAccess::kNoAccess)
          return true;
        // The physical heaps (0xC0000000's 16 MB pages: vertex data at 0xD8xxxxxx) keep no read bit in
        // the pages' protection, so the walk below ran for them, and one VirtualQuery over the guest's large file
        // view costs milliseconds (it scans the view's page tables to size the region: a core spent at 1 fps). A
        // committed guest page is mapped readable on the host: the regions' commit state, still from the table.
        if (same_heap) {
          const u32 shift = u32(std::countr_zero(heap->page_size()));
          u32 at_page = heap->heap_base() + (((low - heap->heap_base()) >> shift) << shift);
          for (int i = 0; i < 64 && uint64_t(at_page) <= high; ++i) {
            rex::memory::HeapAllocationInfo info{};
            if (!heap->QueryRegionInfo(at_page, &info) || !(info.state & rex::memory::kMemoryAllocationCommit) ||
                !info.region_size)
              break;
            if (uint64_t(at_page) + info.region_size > high)
              return true;
            at_page += info.region_size;
          }
        }
        // 2026-11-17 (still 1 fps in the world, 98 % of the render thread in the walk below): the game
        // allocates its vertex data through another view of physical memory (0xA0000000's 64 KB pages or 0xE0000000's
        // 4 KB ones) and Renut addresses it through 0xC0000000, whose own page table has no record of it. Every
        // physical view's allocation is made in the physical heap (PhysicalHeap delegates to its parent), and all of
        // physical memory is one host view: committed there is readable here.
        if (same_heap && low >= 0xA0000000u &&
            physical_committed((low & 0x1FFFFFFFu) + (low >= 0xE0000000u ? 0x1000u : 0u)))  // the 4 KB view: +1 page
          return true;
        // Bring-up: what still takes the slow walk below (the first ones, then every power of two).
        static std::atomic<uint32_t> slow{0};
        const uint32_t n = slow.fetch_add(1, std::memory_order_relaxed);
        if (n < 8 || (n & (n - 1)) == 0)
          RGPU_INFO("[readable-slow] #{}: guest {:08X} + {:#x} bytes: {}", n + 1, low, bytes,
                    !heap ? "no guest heap" : !same_heap ? "spans two heaps" : "the heap's page table says no access");
      }
    }
  }
  static const size_t page = rex::memory::page_size();
  size_t off = 0;
  while (off < bytes) {
    u8 *at = const_cast<u8 *>(guest + off);
    size_t len = bytes - off + page;
    rex::memory::PageAccess access = rex::memory::PageAccess::kNoAccess;
    if (!rex::memory::QueryProtect(at, len, access) || access == rex::memory::PageAccess::kNoAccess)
      return false;
    const size_t in_page = reinterpret_cast<uintptr_t>(at) & (page - 1);  // len counts from the page's start
    if (len <= in_page)
      return false;
    off += len - in_page;
  }
  return true;
}

std::atomic<u32> g_unreadable_fills{0};

void LogUnreadableFill(const char *kind, const u8 *guest, size_t bytes, u32 stride, u32 count) {
  const u32 n = g_unreadable_fills.fetch_add(1, std::memory_order_relaxed);
  if (n < 16 || (n & (n - 1)) == 0)
    RGPU_WARN("[vertex-fill] {} #{}: guest {:08X} + {} bytes (stride {}, {} vertices) is not mapped any more: zeros "
              "instead", kind, n + 1, REX_KERNEL_MEMORY()->HostToGuestVirtual(guest), bytes, stride, count);
}
} // namespace

void FlushVertexFillsLocked() {
  ++g_flush_serial;  // banjo-nx: banjo_renut_exact_streams' intervals
  banjo::renut_gpu::CountKick();
  for (const PendingStreamFill &f : g_stream_fills) {
    const size_t span = f.count ? size_t(f.count - 1) * f.stride + std::max<u32>(f.stride, 4) : 0;
    if (!GuestRangeReadable(f.guest, span)) {
      LogUnreadableFill("stream", f.guest, span, f.stride, f.count);
      std::memset(f.host, 0, size_t(std::max<u32>(f.count, 1)) * f.stream.host_stride);
      continue;  // not cached either
    }
    ConvertVertices(f.stream, f.guest, f.stride, f.count, f.endian, f.host);
    if (f.cacheable)
      TrackConvertedStream(f);
  }
  g_stream_fills.clear();
  ++g_queued_generation;  // banjo-nx (2026-10-19): the table emptied
  for (const PendingCopy &c : g_copy_fills) {
    if (!GuestRangeReadable(c.src, c.size)) {
      LogUnreadableFill("copy", c.src, c.size, 0, 0);
      std::memset(c.dst, 0, c.size);
      continue;
    }
    std::memcpy(c.dst, c.src, c.size);
  }
  g_copy_fills.clear();
  ++g_fetch_copy_generation;
}

void SetTilesLocked(const ClearRect *rects, u32 count) {
  ForgetRepeatLocked();  // ME2 (me2_renut_repeat_draws)
  g_tiles.assign(rects, rects + (rects ? count : 0));
}

u32 SetReplayPredicationLocked(u32 mask) {
  ForgetRepeatLocked();  // ME2 (me2_renut_repeat_draws)
  const u32 previous = g_replay_predication;
  g_replay_predication = mask;
  return previous;
}

// banjo-nx (banjo_gpu_depth_only, package 28; Unleashed / Marathon's depth-only pipelines): a draw that writes no
// colour, into a depth target, without the alpha test or alpha to coverage, keeps nothing of its pixel shader unless the
// shader kills pixels, writes depth or exports to memory (ShaderCacheEntry::shaderFlags, which the translator checks
// against the shader's own text, and memExportConstants): it is drawn without it. Depth and stencil come from the
// rasterizer either way (no SV_Depth), so the targets get the same values; the shader's constants and textures are not
// set up, and its draws share one pipeline per vertex shader and state, whose vertex outputs NVK drops (linked stages).
bool DrawsWithoutPixelShader(const GuestDevice &device, const Targets &t, const ShaderRecord &ps) {
  if (!t.depth || !ps.entry || !banjo::renut_gpu::DepthOnlyOn())
    return false;
  // sa2-nx (2026-10-20): the colour mask first (every SA2 draw writes colour: one word instead of the shader's export
  // constants); all the checks only read, so their order does not change the answer.
  const d3d::Device &dev = device.dev();
  const u32 color_mask = u32(dev.m_ValuesPacket.ColorMask) & 0xFFFF;  // MakeKey's; 4 bits per target
  if (t.color_count && (color_mask & ((1u << (4 * t.color_count)) - 1u)))
    return false;
  const ShaderCacheEntry &e = *ps.entry;
  if (e.shaderFlags & (kShaderFlagPixelKill | kShaderFlagPixelDepth))
    return false;
  for (const u32 m : e.memExportConstants) {
    if (m)
      return false;
  }
  const u32 color_control = dev.m_ControlPacket.ColorControl;
  if ((color_control & 8) && (color_control & 7) != 7)  // the alpha test, as sc.alpha_test_func
    return false;
  return ((color_control >> 4) & 1) == 0;  // alpha to coverage, as MakeKey's
}

// banjo-nx (2026-10-18, matching RenderDoc captures of Ryujinx to the game's shaders): banjo_renut_diag_draw_log_s
// seconds after the first draw, every draw of the next two frames: its shaders, counts, target and state, in order.
void DrawLog(const DrawCall &call, const Geometry &geometry, const ShaderRecord *vs, const ShaderRecord *ps,
             const Targets &targets, const PipelineKey &key, const SharedConstants &sc, u32 export_count) {
  static const int32_t at = REXCVAR_GET(banjo_renut_diag_draw_log_s);
  if (at <= 0)
    return;
  static const auto start = std::chrono::steady_clock::now();
  static uint64_t first_frame = 0;
  static uint32_t ordinal = 0;
  static uint64_t ordinal_frame = 0;
  const uint64_t frame = TextureFrameLocked();
  if (!first_frame) {
    if (std::chrono::steady_clock::now() - start < std::chrono::seconds(at))
      return;
    first_frame = frame + 1;  // from the next whole frame
  }
  if (frame < first_frame || frame > first_frame + 1)
    return;
  if (frame != ordinal_frame) {
    ordinal_frame = frame;
    ordinal = 0;
  }
  const HostSurface *c0 = targets.color_count ? targets.colors[0] : nullptr;
  RGPU_INFO("[drawlog] frame {} draw {}: vs {:016X} ps {:016X} prim {} count {} -> {} {} inst {}{} target {}x{} fmt {} "
            "x{} depth {} dc {:08X} blend {:08X} mask {:X} a2c {} vfetch {} bytes, exports {}",
            frame, ordinal++, vs ? vs->hash : 0, ps ? ps->hash : 0, call.primitive, call.count,
            geometry.indexed ? "indices" : "vertices", geometry.indexed ? geometry.index_count : geometry.vertex_count,
            geometry.instance_count, call.tessellation ? " tess" : "", c0 ? c0->width : 0, c0 ? c0->height : 0,
            c0 ? int(c0->format) : -1, targets.color_count, targets.depth ? int(targets.depth->format) : -1,
            key.depth_control, key.blend_control[0], key.color_mask, key.alpha_to_coverage, sc.vertex_fetch_bytes,
            export_count);
}

// sa2-nx (2026-10-20, sa2_renut_chain_reuse): the previous chain draw's targets and viewport (DrawStateLocked).
struct TargetsReuse {
  uint64_t seq = 0, epoch = 0;
  u32 va[d3d::kMaxRenderTargets + 1] = {};       // the device's render target words and its depth word
  u32 desc[d3d::kMaxRenderTargets + 1][3] = {};  // each one's Size, SurfaceInfo, Format (GetHostSurfaceLocked's)
  Targets targets;
};
TargetsReuse g_targets_reuse;
struct ViewportReuse {
  uint64_t seq = 0;
  u32 width = 0, height = 0, guest_width = 0, guest_height = 0, scale = 0, predication = 0;
  size_t tiles = 0;
  ViewportState viewport;
};
ViewportReuse g_viewport_reuse;

// sa2-nx (2026-10-20, sa2_renut_chain_reuse): the previous chain draw's texture words, key, pipeline and texture push
// (DrawStateLocked). ME2 (2026-11-12, me2_renut_draw_fastpath, from the Dunwall port): at file scope, so that a draw
// on the fast path (or a repeat, me2_renut_repeat_draws) can carry their seq on to the next draw (they were statics
// inside DrawStateLocked).
struct TexturesReuse {
  uint64_t seq = 0, frame = 0, epoch = 0, depth_epoch = 0;
  u32 mask = 0;
  const HostSurface *depth = nullptr;
  u32 header[32][6] = {};
  BindEffects fx[32];
  u32 indices[3][32] = {};
  u32 samplers[32] = {};
};
TexturesReuse g_treuse;
struct KeyReuse {
  uint64_t seq = 0;
  const ShaderCacheEntry *vs_entry = nullptr, *ps_entry = nullptr;
  uint64_t layout_hash = 0, surface_epoch = 0;
  u32 primitive = 0, alpha_test_func = 0, color_count = 0;
  bool per_instance = false;
  int ab_off = 0;
  HostSurface *colors[d3d::kMaxRenderTargets] = {};
  HostSurface *depth = nullptr;
  PipelineKey key{};
  DynamicBias bias;  // me2_renut_poly_offset_dynamic
};
KeyReuse g_key_reuse;
struct PipelineReuse {
  uint64_t seq = 0, lookups = 0, epoch = 0;
  plume::RenderPipeline *pipeline = nullptr;
};
PipelineReuse g_pipe_reuse;
uint64_t g_texture_push_seq = 0, g_texture_push_count = 0;

#if defined(PLUME_DEKO3D)
// ME2 (2026-11-12, me2_renut_draw_fastpath; from the Dunwall port, after naruto-nx 7509546's
// naruto_renut_draw_fastpath): the state a chain draw keeps from the full draw before it when the device changed only in
// the chunks of its vertex streams, index buffer, vertex fetch constants and vertex declaration word, and the bytes of
// those chunks that are not stream, stride or index words read the same. Such a draw prepares and binds its geometry,
// pushes the float constants and draws; the targets, textures, shared constants, viewport, key and pipeline stay bound
// from the draw before. Every other byte of the allowed chunks is compared with a copy, the per-instance flag must
// agree, and the shared constants' first vertex (the guest's vertex index) is pushed again when it differs.
// ME2's device (XDK 8955; Dunwall's XDK 21076 numbers in brackets): chunk 27-29 the texture fetch slots 24-25 and the
// vertex fetch constants (the same), chunk 56 the vertex declaration word at 11824 [chunk 63, 12224], chunks 66-69 the
// index buffer, targets, streams, strides and textures, 12416-12671 [72-75, 12800-13055]. The shader pointers (12700,
// 12704) are past them: a new shader is a changed chunk, the full path.
constexpr u32 kFastHeadFirst = 1728, kFastHeadCount = 48;    // chunk 27's texture fetch slots 24-25, before the vertex fetches
// ME3 (2026-12-10, XDK 20764, out/d3d/me3_device_layout.txt): the vertex declaration word at 12216 is in chunk 62
// (12160-12223); the index buffer (12788) starts chunk 71 (12736), and the 26 texture slots (12896-12999) end in chunk
// 75 (12992-13055), which also holds the scissor (13028) and the shader pointers (13044, 13048). The tail is chunks
// 71-75: FastPathBytesSame compares every tail byte from the textures to 13055, so a new shader or scissor still
// differs from the last full draw's copy and takes the full path. (ME2: chunks 56, 66-69; Dunwall: 63, 72-75.)
constexpr u32 kFastDeclFirst = 12160, kFastDeclCount = 64;   // chunk 62 whole (the vertex declaration word is in it)
constexpr u32 kFastTailFirst = 12736, kFastTailCount = 320;  // chunks 71-75: index buffer, targets, streams, strides, textures
constexpr u32 kFastStreamsGap = 12876;  // the 4 bytes between the stream sources and the strides
static_assert(ChainChunkOf(1727) == 26 && ChainChunkOf(kFastHeadFirst) == 27 && ChainChunkOf(1919) == 29 &&
              kChainHeadChunks == 30);
static_assert(ChainChunkOf(kFastDeclFirst) == 62 && ChainChunkOf(kFastDeclFirst + kFastDeclCount - 1) == 62 &&
              ChainChunkOf(kFastDeclFirst - 1) == 61 && ChainChunkOf(kFastDeclFirst + kFastDeclCount) == 63);
static_assert(ChainChunkOf(kFastTailFirst) == 71 && ChainChunkOf(kFastTailFirst - 1) == 70 &&
              ChainChunkOf(kFastTailFirst + kFastTailCount - 1) == 75 &&
              ChainChunkOf(kFastTailFirst + kFastTailCount) == 76);
static_assert(d3d::kDeviceOffsetVertexDeclaration >= kFastDeclFirst &&
              d3d::kDeviceOffsetVertexDeclaration + 4 <= kFastDeclFirst + kFastDeclCount);
static_assert(d3d::kDeviceOffsetIndexBuffer == 12788 && d3d::kDeviceOffsetRenderTargets == 12792 &&
              d3d::kDeviceOffsetDepthStencil == 12808 && d3d::kDeviceOffsetStreamSources == 12812 &&
              d3d::kDeviceOffsetStreamSources + 4 * 16 == kFastStreamsGap && d3d::kDeviceOffsetStreamStrides == 12880 &&
              d3d::kDeviceOffsetTextures == 12896 &&
              d3d::kDeviceOffsetIndexBuffer >= kFastTailFirst &&
              d3d::kDeviceOffsetTextures + 4 * d3d::kTextureFetchSlots <= kFastTailFirst + kFastTailCount &&
              // ME3: the shader pointers are inside the tail's last chunk, after the textures: FastPathBytesSame
              // compares them (from kDeviceOffsetTextures to the tail's end), so a new shader is the full path.
              d3d::kDeviceOffsetPixelShader >= d3d::kDeviceOffsetTextures + 4 * d3d::kTextureFetchSlots &&
              d3d::kDeviceOffsetVertexShader + 4 <= kFastTailFirst + kFastTailCount);
constexpr uint64_t kFastAllowed0 = (1ull << 27) | (1ull << 28) | (1ull << 29) | (1ull << 62);
constexpr uint64_t kFastAllowed1 = (1ull << (71 - 64)) | (1ull << (72 - 64)) | (1ull << (73 - 64)) | (1ull << (74 - 64)) |
                                   (1ull << (75 - 64));

struct DrawFastPathState {
  uint64_t seq = 0;
  uint64_t surface_epoch = 0, framebuffer_epoch = 0, texture_epoch = 0, depth_epoch = 0, texture_frame = 0;
  uint64_t shared_pushes = 0;  // g_shared_pushes after the last push of 'sc': the buffer's texture lines are its
  u32 primitive = 0;
  bool per_instance = false;
  bool instanced = false;  // ME3 (me3_instancing): 'vs' is an instanced copy
  const ShaderRecord *vs = nullptr, *ps = nullptr;  // ps as drawn (none for a depth-only draw)
  uint64_t ps_hash = 0;                             // the draw's pixel shader (the final-pass check reads it)
  const u32 *vs_used = nullptr, *ps_used = nullptr;
  const VertexDeclarationRecord *declaration = nullptr;
  const u32 *shader_strides = nullptr;
  Targets targets;
  PipelineKey key{};
  plume::RenderPipeline *pipeline = nullptr;
  const plume::RenderFramebuffer *framebuffer = nullptr;
  SharedConstants sc{};
  u32 profile_label = 0, color_writes = 0;
  bool depth_writes = false, stencil_used = false, depth_only = false;
  u8 head_bytes[kFastHeadCount] = {};
  u8 decl_bytes[kFastDeclCount] = {};
  u8 tail_bytes[kFastTailCount] = {};
};
DrawFastPathState g_fastpath;
std::atomic<uint64_t> g_fastpath_draws{0}, g_fastpath_refused{0};
#endif  // PLUME_DEKO3D

// The memos of the last full draw hold for the next draw too after a draw that kept its state (the fast path, a
// repeat): their seq moves on from 'was' to 'now'.
void CarryChainMemos(uint64_t was, uint64_t now) {
  if (g_targets_reuse.seq == was)
    g_targets_reuse.seq = now;
  if (g_viewport_reuse.seq == was)
    g_viewport_reuse.seq = now;
  if (g_treuse.seq == was)
    g_treuse.seq = now;
  if (g_texture_push_seq == was)
    g_texture_push_seq = now;
  if (g_key_reuse.seq == was)
    g_key_reuse.seq = now;
  if (g_pipe_reuse.seq == was)
    g_pipe_reuse.seq = now;
#if defined(PLUME_DEKO3D)
  if (g_fastpath.seq == was)
    g_fastpath.seq = now;
#endif
}

// The descriptor words GetHostSurfaceLocked reads for a surface word of the device (0 0 0 for none).
void SurfaceDescWords(u32 va, u32 out[3]) {
  out[0] = out[1] = out[2] = 0;
  if (!va)
    return;
  if (const auto *desc = GuestPtr<const d3d::SurfaceDesc>(va + sizeof(d3d::Resource))) {
    out[0] = desc->Size;
    out[1] = desc->SurfaceInfo;
    out[2] = desc->Format;
  }
}

bool SameTargets(const Targets &a, const Targets &b) {
  if (a.color_count != b.color_count || a.depth != b.depth || a.width != b.width || a.height != b.height ||
      a.scale.code != b.scale.code || a.guest_width != b.guest_width || a.guest_height != b.guest_height)
    return false;
  for (u32 i = 0; i < a.color_count; ++i)
    if (a.colors[i] != b.colors[i])
      return false;
  return true;
}

// ME2 (2026-10-28, me2_renut_repeat_draws): what the last draw left bound that a repeat of it (the same device) keeps.
struct RepeatDraw {
  bool valid = false;
  uint64_t seq = 0;
  const u8 *device = nullptr;
  const ShaderRecord *vs = nullptr;
  const u32 *shader_strides = nullptr;
  const VertexDeclarationRecord *declaration = nullptr;
  uint64_t generation = 0, surface_epoch = 0, framebuffer_epoch = 0, texture_epoch = 0, depth_epoch = 0,
           texture_frame = 0;
  const plume::RenderPipeline *pipeline = nullptr;
  const plume::RenderFramebuffer *framebuffer = nullptr;
  u32 primitive = 0, first_vertex = 0, profile_label = 0;
  Targets targets;
  u32 color_writes = 0;  // the targets' indices the draw writes
  bool depth_writes = false, stencil_used = false, depth_only = false;
};
RepeatDraw g_repeat;

// ME3 (2026-12-12, ultimate base port 345, dmc_devil-nx e3cbf45e "readonly stencil test does not dirty depth target"):
// whether a draw writes its depth target's stencil. Every draw with STENCIL_ENABLE and a write mask counted; but
// RB_DEPTHCONTROL's operations (bits 11-19 the front face's fail, z-pass and z-fail, bits 23-31 the back face's, used with
// BACKFACE_ENABLE, bit 7) all KEEP change no stencil value (render/pipeline.cpp's early-Z test takes the same rule). Such a
// draw no longer counts as a write of the target, so a later resolve of the unchanged target can be skipped
// (banjo_renut_resolve_skip). Exact: nothing the GPU stores changes. false: as before.
REXCVAR_DEFINE_BOOL(me3_renut_stencil_keep_readonly, true, "ME3/Renderer",
                    "A draw whose stencil test keeps every value (all operations KEEP) does not count as writing its "
                    "depth target (port 345, from dmc_devil-nx). The same pixels. false: any enabled stencil with a write "
                    "mask counts, as before")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
[[gnu::always_inline]] inline bool StencilWrites(u32 depth_control, u32 stencil_ref_mask) {
  static const bool exact = REXCVAR_GET(me3_renut_stencil_keep_readonly);
  const bool enabled_with_mask = (depth_control & 1) && ((stencil_ref_mask >> 16) & 0xFF) != 0;
  if (!exact || !enabled_with_mask)
    return enabled_with_mask;
  return ((depth_control >> 11) & 0x1FFu) != 0u || ((depth_control & 0x80u) && ((depth_control >> 23) & 0x1FFu) != 0u);
}

void ForgetRepeatLocked() { g_repeat.valid = false; }

// Port 11 (sasrt-nx 2026-10-20): the bound framebuffer and viewport forgotten (surfaces.cpp's clear of a new target).
void ForgetBoundTargetsLocked() {
  g_bound.framebuffer = nullptr;
  g_bound.viewport_set = false;
}

bool RepeatDrawLocked(VideoState &s, const u8 *device_state, const DrawCall &call) {
  const ChainHint &chain = g_chain_hint;
  RepeatDraw &r = g_repeat;
  if (!r.valid || !chain.seq || chain.seq != r.seq + 1 || chain.changed[0] || chain.changed[1] ||
      chain.consts_changed || device_state != r.device || call.primitive != r.primitive || call.tessellation ||
      AnyPendingExports() || UiPendingLocked())
    return false;
  if (!Video::EnsureCommandListLocked())
    return false;
  if (g_bound.generation != s.list_generation || g_bound.pipeline != r.pipeline || g_bound.framebuffer != r.framebuffer ||
      !g_bound.layout || SurfaceEpochLocked() != r.surface_epoch || FramebufferEpochLocked() != r.framebuffer_epoch ||
      g_texture_epoch != r.texture_epoch || g_depth_epoch != r.depth_epoch || TextureFrameLocked() != r.texture_frame ||
      (r.targets.depth && r.targets.depth->handed))
    return false;
  const GuestDevice device(device_state);
  Geometry geometry;
  if (!PrepareGeometry(device, call, geometry) || geometry.per_instance || geometry.first_vertex != r.first_vertex)
    return false;  // (the full draw prepares it again)
  const GpuStreams gpu_streams;  // none: no exports pending
  if (!BindStreams(device, call, *r.vs, r.shader_strides, r.declaration->layout, r.declaration->layout_hash, geometry,
                   gpu_streams))
    return false;
  CarryChainMemos(r.seq, chain.seq);  // ME2 (2026-11-12): the state stays the last draw's (me2_renut_draw_fastpath)
  r.seq = chain.seq;
  if (gpu_profile::Timed()) {
    gpu_profile::Mark(s, r.profile_label);  // me2-nx-deko (2026-11-06): no-op unless another kind came between
    gpu_profile::CountDraw(s, r.profile_label);
  }
  for (u32 i = 0; i < r.targets.color_count; ++i)
    if (r.color_writes & (1u << i))
      ++r.targets.colors[i]->writes, r.targets.colors[i]->write_seq = ++g_edram_write_seq,
          NoteWriteSeq(r.targets.colors[i]);
  if (r.targets.depth) {
    if (r.depth_writes)
      ++r.targets.depth->writes;
    if (r.stencil_used)
      r.targets.depth->stencil_used = true;
  }
  if (r.depth_only)
    banjo::renut_gpu::CountDepthOnly();
  banjo::renut_gpu::CountSharedConstants(true);
  Video::NoteDrawLocked();
  plume::RenderCommandList *cmd = s.command_list;
  if (geometry.indexed)
    SetIndexBuffer(cmd, geometry.index_view);
  const uint32_t occlusion = g_occlusion_before_draw ? g_occlusion_before_draw(cmd) : UINT32_MAX;
  if (geometry.indexed)
    cmd->drawIndexedInstanced(geometry.index_count, geometry.instance_count, 0, 0, 0);
  else
    cmd->drawInstanced(geometry.vertex_count, geometry.instance_count, 0, 0);
  if (occlusion != UINT32_MAX)
    g_occlusion_after_draw(cmd, occlusion);
  g_repeat_draws.fetch_add(1, std::memory_order_relaxed);
  return true;
}

// ME3 (2026-12-22, me3_instancing; backend/queued.cpp DrawFollowersLocked): copies of one mesh in one draw.
namespace {
// The registers a draw of n copies reads: c0-c3 and n matrices from kInstanceRegister (SummaryOf keeps them by address).
const u32 *InstancedRegisters(u32 n) {
  static const auto table = [] {
    std::array<std::array<u32, 8>, kMaxMeshInstances + 1> t{};
    for (u32 k = 0; k <= kMaxMeshInstances; ++k) {
      t[k][0] = 0xFu;
      for (u32 r = kInstanceRegister; r < kInstanceRegister + 4 * k; ++r)
        t[k][r / 32] |= 1u << (r % 32);
    }
    return t;
  }();
  return table[std::min(n, kMaxMeshInstances)].data();
}
// me3_instancing_base: c0-c4 and kBaseInstanceRegisters registers a copy.
const u32 *BaseInstancedRegisters(u32 n) {
  static const auto table = [] {
    std::array<std::array<u32, 8>, kMaxBaseInstances + 1> t{};
    for (u32 k = 0; k <= kMaxBaseInstances; ++k) {
      t[k][0] = 0x1Fu;
      for (u32 r = kInstanceRegister; r < kInstanceRegister + kBaseInstanceRegisters * k; ++r)
        t[k][r / 32] |= 1u << (r % 32);
    }
    return t;
  }();
  return table[std::min(n, kMaxBaseInstances)].data();
}
const u32 *InstancedRegisters(const DrawCall &call) {
  return call.instance_buffer ? BaseInstancedRegisters(call.instances) : InstancedRegisters(call.instances);
}
constexpr u32 kPrepassCopyRegisters = 0xFFFF000Fu, kBaseCopyRegisters = 0xFFFF001Fu, kBaseDirectionCopy = 0x8000u;  // XenosRecomp main.cpp, MakeInstanced
// The declaration a draw without one set fetches with, as DrawStateLocked takes it.
const VertexDeclarationRecord *DrawDeclaration(const GuestDevice &device, ShaderRecord &vs, const u32 *&strides) {
  strides = nullptr;
  if (const u32 va = device.U32(d3d::kDeviceOffsetVertexDeclaration)) {
    const VertexDeclarationRecord *d = FindRecord<VertexDeclarationRecord>(va, RecordKind::VertexDeclaration);
    return d ? d : FindGuestDeclarationLocked(va);
  }
  if (vs.bound_declaration) {
    strides = vs.bound_strides;
    return vs.bound_declaration.get();
  }
  strides = vs.fetch_strides;
  return ShaderFetchDeclarationLocked(vs);
}
// The shader's instanced copy, kept for good (a handful); nullptr: none. Requires State().mutex.
ShaderRecord *InstancedShader(const ShaderRecord &vs) {
  static std::unordered_map<uint64_t, std::unique_ptr<ShaderRecord>> copies;
  const auto [it, made] = copies.try_emplace(vs.hash);
  if (made) {
    if (const ShaderCacheEntry *entry = FindInstancedEntry(vs.hash)) {
      it->second = std::make_unique<ShaderRecord>();
      it->second->hash = entry->hash;
      it->second->entry = entry;
    }
  }
  return it->second && it->second->entry ? it->second.get() : nullptr;
}
}  // namespace
std::string DescribeDrawShadersLocked(const u8 *device_state, bool elements) {
  const GuestDevice device(device_state);
  const ShaderRecord *vs = FindShaderLocked(device.U32(d3d::kDeviceOffsetVertexShader), RecordKind::VertexShader);
  const ShaderRecord *ps = FindShaderLocked(device.U32(d3d::kDeviceOffsetPixelShader), RecordKind::PixelShader);
  if (!elements)
    return fmt::format("{:016X} {:016X}", vs ? vs->hash : 0, ps ? ps->hash : 0);
  std::string out;
  const u32 *strides = nullptr;
  if (const VertexDeclarationRecord *d = vs ? DrawDeclaration(device, *const_cast<ShaderRecord *>(vs), strides) : nullptr)
    for (const GuestVertexElement &e : d->elements)
      out += fmt::format(" s{}+{} type {:X} usage {}.{};", u32(e.Stream), u32(e.Offset), u32(e.Type), u32(e.Usage),
                         u32(e.UsageIndex));
  return out;
}
bool InstancedShaderReadyLocked(const u8 *device_state) {
  const ShaderRecord *vs =
      FindShaderLocked(GuestDevice(device_state).U32(d3d::kDeviceOffsetVertexShader), RecordKind::VertexShader);
  ShaderRecord *copy = vs ? InstancedShader(*vs) : nullptr;
  return copy && copy->entry->floatConstants[0] == kPrepassCopyRegisters && GetHostShader(copy);
}

bool InstanceLightMaps::Open(const u8 *device_state, const DrawCall &call, u32 stream) {
  if (!UsesVulkanBindings() || !banjo::renut_gpu::ExactStreamsOn())
    return false;
  const GuestDevice device(device_state);
  ShaderRecord *vs = FindShaderLocked(device.U32(d3d::kDeviceOffsetVertexShader), RecordKind::VertexShader);
  ShaderRecord *copy = vs ? InstancedShader(*vs) : nullptr;
  if (!copy || (copy->entry->floatConstants[0] & ~kBaseDirectionCopy) != kBaseCopyRegisters || !GetHostShader(copy))
    return false;
  const VertexDeclarationRecord *declaration = DrawDeclaration(device, *vs, strides_);
  if (!declaration || stream >= kMaxVertexStreams)
    return false;
  // The stream the shader's copy reads by itself (XenosRecomp main.cpp): TEXCOORD5 a BGRA word, TEXCOORD6 another or, for the
  // kind with a direction, four floats.
  const bool direction = (copy->entry->floatConstants[0] & kBaseDirectionCopy) != 0;
  const HostVertexStream &hs = declaration->layout.streams[stream];
  bool fits = hs.used && hs.host_stride == (direction ? 20u : 8u) && hs.elements.size() == 2;
  for (const HostVertexElement &e : hs.elements)
    fits = fits && e.usage == 5 && (e.usage_index == 5 || e.usage_index == 6) && e.host_offset == (e.usage_index - 5u) * 4 &&
           e.host_format == (direction && e.usage_index == 6 ? plume::RenderFormat::R32G32B32A32_FLOAT
                                                             : plume::RenderFormat::B8G8R8A8_UNORM);
  if (!fits) {
    static uint32_t logged = 0;
    if (LogLimited(logged, 8)) {
      std::string text;
      for (const HostVertexElement &e : hs.elements)
        text += fmt::format(" usage {}.{} at {} format {} conversion {};", e.usage, e.usage_index, e.host_offset,
                            u32(e.host_format), u32(e.conversion));
      RGPU_WARN("[instancing] vs {:016X} stream {}: not the light map the shader's copy reads (stride {}:{})", vs->hash,
                stream, hs.host_stride, text);
    }
    return false;
  }
  Geometry geometry;
  if (!PrepareGeometry(device, call, geometry) || geometry.per_instance)
    return false;
  vs_ = vs;
  declaration_ = declaration;
  stream_ = stream;
  first_vertex_ = geometry.first_vertex;
  vertex_range_ = geometry.vertex_range;
  return true;
}

// The key and the checks are BindStreams' own. A copy without a host copy yet is drawn by itself, which makes it one.
bool InstanceLightMaps::Find(const u8 *device_state, const DrawCall &call, InstanceLightMap &out) {
  const GuestDevice device(device_state);
  const auto &declaration = *static_cast<const VertexDeclarationRecord *>(declaration_);
  const StreamSource src =
      GetStreamSource(device, call, *static_cast<const ShaderRecord *>(vs_), strides_, stream_);
  // All of the range, or the shader would read past the copy's end.
  if (!src.data || !src.stride || uint64_t(first_vertex_) + vertex_range_ > src.vertex_count)
    return false;
  const StreamKey key{src.data + size_t(first_vertex_) * src.stride, declaration.layout_hash, stream_, src.stride,
                      vertex_range_, src.endian};
  auto *entry = g_stream_memo.Get(g_stream_cache, key, false);
  if (!entry || !entry->second.copy)
    return false;
  CachedStream &cached = entry->second;
  cached.last_used = g_stream_cache_frame;
  ProveCachedStream(cached, key);
  if (!cached.copy || (cached.copy.offset & 255u))
    return false;
  out.buffer = cached.copy.buffer;
  out.buffer_bytes = g_copy_pool.ChunkBytes(cached.copy);
  out.block = u32(cached.copy.offset >> 8);
  return true;
}

#if defined(PLUME_DEKO3D)
namespace {
// Whether no diagnostic that reads every draw in full is on (once).
bool FastPathDiagnosticsOff() {
  return REXCVAR_GET(me2_renut_diag_skip_ps).empty() && REXCVAR_GET(mgr_renut_diag_raster_override) == 0 &&
         banjo::renut_gpu::FurShellEvery() <= 1 && banjo::renut_gpu::PortraitFurShellEvery() <= 1 &&
         REXCVAR_GET(sa2_renut_lean_diagnostics) && REXCVAR_GET(banjo_renut_diag_draw_log_s) <= 0;
}

// The bytes of the allowed chunks that are not stream sources, strides or the index buffer: as the last full draw's.
inline bool FastPathBytesSame(const u8 *d) {
  const DrawFastPathState &f = g_fastpath;
  constexpr u32 t = kFastTailFirst;
  return std::memcmp(d + kFastHeadFirst, f.head_bytes, kFastHeadCount) == 0 &&
         std::memcmp(d + kFastDeclFirst, f.decl_bytes, kFastDeclCount) == 0 &&
         std::memcmp(d + t, f.tail_bytes, d3d::kDeviceOffsetIndexBuffer - t) == 0 &&
         std::memcmp(d + d3d::kDeviceOffsetRenderTargets, f.tail_bytes + (d3d::kDeviceOffsetRenderTargets - t),
                     d3d::kDeviceOffsetStreamSources - d3d::kDeviceOffsetRenderTargets) == 0 &&
         std::memcmp(d + kFastStreamsGap, f.tail_bytes + (kFastStreamsGap - t),
                     d3d::kDeviceOffsetStreamStrides - kFastStreamsGap) == 0 &&
         std::memcmp(d + d3d::kDeviceOffsetTextures, f.tail_bytes + (d3d::kDeviceOffsetTextures - t),
                     t + kFastTailCount - d3d::kDeviceOffsetTextures) == 0;
}

// The draw on the fast path; false when something else changed too (the full path follows, and prepares it again).
bool FastPathDrawLocked(VideoState &s, const GuestDevice &device, const u8 *device_state, const DrawCall &call,
                        const ReplayConstants *replay) {
  DrawFastPathState &f = g_fastpath;
  if (!Video::EnsureCommandListLocked() || g_bound.generation != s.list_generation || !g_bound.layout ||
      g_bound.pipeline != f.pipeline || g_bound.framebuffer != f.framebuffer || !g_bound.viewport_set ||
      !g_bound.shared_words_set || !g_bound.pushed_shared_valid || f.surface_epoch != SurfaceEpochLocked() ||
      f.framebuffer_epoch != FramebufferEpochLocked() || f.texture_epoch != g_texture_epoch ||
      f.depth_epoch != g_depth_epoch || f.texture_frame != TextureFrameLocked())
    return false;
  // The final pass may start at this draw (the surface and texture epochs move: the full path then, which asks again;
  // the second ask finds the pass started and does nothing more).
  UiPhaseBeforeDrawLocked(device.U32(d3d::kDeviceOffsetRenderTargets), f.ps_hash);
  if (f.surface_epoch != SurfaceEpochLocked() || f.texture_epoch != g_texture_epoch)
    return false;
  const Targets &targets = f.targets;
  for (uint32_t i = 0; i < targets.color_count; ++i)
    SyncEdramAliasLocked(targets.colors[i]);
  if (TakeUtilityPassDrawnLocked()) {
    // As the full path: whatever drew binds its own targets, layout, pipeline and viewport again.
    g_bound.framebuffer = nullptr;
    g_bound.pipeline = nullptr;
    g_bound.layout = false;
    g_bound.viewport_set = false;
    return false;
  }
  if (g_bound.framebuffer != f.framebuffer || g_bound.pipeline != f.pipeline || !g_bound.layout)
    return false;  // the alias sync drew
  Geometry geometry;
  if (!PrepareGeometry(device, call, geometry) || geometry.per_instance != f.per_instance)
    return false;
  if (call.instances)
    geometry.instance_count = call.instances;
  plume::RenderCommandList *cmd = s.command_list;
  const FloatConstants vs_constants = DrawFloatConstants(device_state, replay, false);
  const FloatConstants ps_constants = DrawFloatConstants(device_state, replay, true);
  const bool vs_dirty = !replay || !replay->vs_dirty || *replay->vs_dirty != 0;
  const bool ps_dirty = !replay || !replay->ps_dirty || *replay->ps_dirty != 0;
  if (vs_dirty)
    PushFloatConstants(cmd, vs_constants, call.instances ? InstancedRegisters(call) : f.vs_used, g_bound.pushed_vs,
                       f.vs->entry, g_pushed_buffers.address);
  if (ps_dirty)
    PushFloatConstants(cmd, ps_constants, f.ps_used, g_bound.pushed_ps, f.ps ? f.ps->entry : nullptr,
                       g_pushed_buffers.address + kPushedFloatStride);
  g_bound.vs_constants.replay = 0;
  g_bound.ps_constants.replay = 0;
  banjo::renut_gpu::CountPushedConstants(1, (vs_dirty ? 1 : 0) + (ps_dirty ? 1 : 0));
  // The shared constants carry the draw's first vertex (the guest's vertex index): pushed again when it differs (the
  // buffer holds 'sc' from the last push: only that line goes).
  if (f.sc.tessellation[3] != geometry.first_vertex) {
    f.sc.tessellation[3] = geometry.first_vertex;
    const bool lines_held = f.shared_pushes == g_shared_pushes;
    PushSharedConstants(cmd, f.sc,
                        lines_held ? kTextureLines | (g_held_fetch_slots_zero ? kFetchSlotLines : 0u) : 0u);
    f.shared_pushes = g_shared_pushes;
    if (lines_held && g_texture_push_seq == f.seq)
      g_texture_push_count = g_shared_pushes;  // the texture lines are still the last full draw's
  }
  banjo::renut_gpu::CountSharedConstants(true);
  GpuStreams gpu_streams;  // none: no exports pending
  if (!BindStreams(device, call, *f.vs, f.shader_strides, f.declaration->layout, f.declaration->layout_hash, geometry,
                   gpu_streams))
    return false;
  if (gpu_profile::Timed()) {
    gpu_profile::Mark(s, f.profile_label);
    gpu_profile::CountDraw(s, f.profile_label);
  }
  for (u32 i = 0; i < targets.color_count; ++i)
    if (f.color_writes & (1u << i))
      ++targets.colors[i]->writes, targets.colors[i]->write_seq = ++g_edram_write_seq, NoteWriteSeq(targets.colors[i]);
  if (targets.depth) {
    if (f.depth_writes)
      ++targets.depth->writes;
    if (f.stencil_used)
      targets.depth->stencil_used = true;
  }
  if (f.depth_only)
    banjo::renut_gpu::CountDepthOnly();
  UiNoteDrawLocked(targets.color_count ? targets.colors[0] : nullptr, f.ps_hash);
  Video::NoteDrawLocked();
  if (geometry.indexed)
    SetIndexBuffer(cmd, geometry.index_view);
  const uint32_t occlusion = g_occlusion_before_draw ? g_occlusion_before_draw(cmd) : UINT32_MAX;
  if (geometry.indexed)
    cmd->drawIndexedInstanced(geometry.index_count, geometry.instance_count, 0, 0, 0);
  else
    cmd->drawInstanced(geometry.vertex_count, geometry.instance_count, 0, 0);
  if (occlusion != UINT32_MAX)
    g_occlusion_after_draw(cmd, occlusion);
  // The full path's memos of the last full draw hold for the next draw too: their seq moves on with this one.
  CarryChainMemos(f.seq, g_chain_hint.seq);
  const uint64_t n = g_fastpath_draws.fetch_add(1, std::memory_order_relaxed) + 1;
  if ((n & 0x3FFFF) == 0)  // every 262,144 fast draws
    RGPU_INFO("[fastpath] {} draws on the fast path so far, {} chain draws it refused (me2_renut_draw_fastpath)", n,
              g_fastpath_refused.load(std::memory_order_relaxed));
  return true;
}
}  // namespace
#endif  // PLUME_DEKO3D

// Port 07 (ultimate base: kameo-nx's banjo_renut_cull_both + sasrt-nx's sasrt_gpu_skip_cull_both, port 82):
// PA_SU_SC_MODE_CNTL with both cull bits culls every face, so the console draws nothing; the pipeline maps both bits to
// NONE (plume has no FRONT_AND_BACK and D3D12 none at all), which drew every face. Such a draw is left out instead when
// neither shader exports memory (an export draw's vertex shader still runs). Only triangle kinds: points have no
// facing, lines are not culled, and MakeKey draws rectangle lists and tessellated draws unculled. Exact on every back
// end. false: drawn unculled, as before.

[[gnu::noinline]] bool CullBothSkipLocked(const GuestDevice &device, const DrawCall &call) {
  if (call.tessellation || (call.primitive != kTriangleList && call.primitive != kTriangleFan &&
                            call.primitive != kTriangleStrip && call.primitive != kQuadList))
    return false;
  if (REXCVAR_GET(mgr_renut_diag_raster_override) & 2)  // the diagnostic's culling off
    return false;
  const auto exports = [](const ShaderRecord *r) {
    if (!r->entry)
      return true;
    for (const u32 m : r->entry->memExportConstants)
      if (m)
        return true;
    return false;
  };
  const ShaderRecord *vs = FindShaderLocked(device.U32(d3d::kDeviceOffsetVertexShader), RecordKind::VertexShader);
  if (!vs || exports(vs))
    return false;
  if (const u32 ps_va = device.U32(d3d::kDeviceOffsetPixelShader)) {
    const ShaderRecord *ps = FindShaderLocked(ps_va, RecordKind::PixelShader);
    if (!ps || exports(ps))
      return false;
  }
  static uint64_t skipped = 0;  // render thread only
  if (++skipped == 1)
    RGPU_INFO("[renut] port 07: first draw culling both faces left out (VS {:08X})",
              device.U32(d3d::kDeviceOffsetVertexShader));
  return true;
}

// ME3 (2026-12-12, ultimate base port 32, kameo-nx fbbcdd3a; me3_renut_split_frame_mb): a frame's upload ring is only
// recycled when the frame ends, and a level's first frames can upload hundreds of MB in one frame (Kameo's big battle
// level ran the console out of memory in seconds; ME3's level loads are large). So a frame that has written this much
// of its ring is ended on the GPU here, as a frame with nowhere to present ends (SubmitAndAdvance): the wait for the
// next slot holds this thread back while the GPU catches up, and that slot's ring is free. Commands still run in order,
// on the same targets; nothing is presented. The repeat and fast paths' kept state names the old list (its generation)
// and goes. deko3d only (a PC's rings grow in memory it has).
REXCVAR_DEFINE_INT32(me3_renut_split_frame_mb, 192, "ME3/Renderer",
                     "deko3d: a frame that has written this much of its upload ring is split: what it drew so far "
                     "finishes on the GPU and the next ring slot takes over, nothing presented. The same picture. 0: "
                     "off (a big level's first frames can run the console out of memory)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
uint64_t g_frame_splits = 0;
[[gnu::cold, gnu::noinline]] void SplitLongFrameLocked(VideoState &s) {
  if (!s.list_open)
    return;
  const uint32_t draws = s.list_draws;
  detail::SubmitAndAdvance(s, nullptr, nullptr);
  if (!Video::EnsureCommandListLocked())
    return;
  SyncBound(s);
  ForgetRepeatLocked();
#if defined(PLUME_DEKO3D)
  g_fastpath.seq = 0;
#endif
  ++g_frame_splits;
  if (g_frame_splits <= 4 || g_frame_splits % 256 == 0)
    RGPU_INFO("[renut] long frame split (me3_renut_split_frame_mb): {} draws in the list submitted, {} splits so far",
              draws, g_frame_splits);
}

// ME3 (2026-12-13, ultimate port 619; FNV-NX f3b177e1 by way of f3-nx v1.0.2): a command list that has recorded this
// many draws since it began is ended and handed to the GPU now, so the GPU starts on a heavy frame's first part while
// the render thread records the rest (the b31 console run: the render thread and the GPU take turns in slow scenes, GPU
// 27-33 ms a frame at ~22 fps). ADAPTED: the reference splits as a long frame does (SubmitAndAdvance: the next ring
// slot, and a wait for that slot's previous frame), and counts the list's draws since its last kick, so with
// banjo_deko3d_kick_submit on (every 200 draws; 100 eager) a larger limit never fires there. ME3 has the kick submits
// on with the eager kicks (lists of 100+ draws at the game's kicks, up to 6 a frame), yet its log shows only ~2.7 kick
// submissions a frame for ~900 draws: UE3 kicks rarely, so long stretches between kicks reach the GPU only at the next
// kick or the present. Here the split is Umbra's forced kick (Video::KickLocked(true), me2_occlusion.cpp): the open list
// ends and is submitted at once, the frame stays in its ring slot (no slot wait, nothing presented), and the count
// starts again with each list (the game's kick lists reset it too). The pending stream and copy fills land first (the
// GPU reads them), as at a game kick (QueueKickFlush). A split takes one of the slot's VideoState::kKickLists (16) kick
// lists; it leaves the last kSplitDrawsReserve to Umbra's forced kicks and stops for the frame when only those are left.
// Unlike a game kick, a split can fall inside a render-thread item: in a command buffer's replay (Replay keeps no
// command list across its ops; its predication and tiles are globals), or in Umbra's held-back boxes drawn from
// ResolveStateLocked's g_before_depth_resolve (the resolve takes s.command_list only after it, after SyncBound). The
// occlusion queries open and close around each host draw, after this point. The count is the draws recorded into the
// list by every path (repeat, fast and full: Video::NoteDrawLocked).
// Each split costs a submission and the cleaner's wait for the list's upload ranges. Same commands in the same order:
// the same pixels. 0 (the reference's default, F3NX's own: "no extra GPU kicks and fence waits"): off.
// Row 251 (the deko3d command stage on core 3, ported after this) moves submissions to its stage: KickLocked's submit
// path then covers this split too (it calls nothing else that submits).
// ME3 (2026-12-13, ultimate port 251): as ported, the stage keeps the submits on the render thread (the base's
// banjo_deko3d_stage_submit was not taken): KickLocked drains the stage (record::Drain) before it ends the list, so a
// split is a drain, the end and the submit, as at any kick; the next list goes through the stage again (Wrap).
REXCVAR_DEFINE_INT32(fnv_deko3d_split_draws, 0, "FNV/Diagnostics",
                     "deko3d (ME3 port of the ultimate base's 619, adapted): a command list that has recorded this many "
                     "draws (64 to 4096; smaller values count as 64) is ended and submitted mid-frame as a forced kick "
                     "(the frame keeps its ring slot), so the GPU starts sooner. 0 = off. Try 128-256 where the render "
                     "thread and the GPU take turns")
    .range(0, 4096)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
constexpr uint32_t kSplitDrawsReserve = 2;  // kick lists left to Umbra's forced kicks
uint64_t g_draw_splits = 0;
uint64_t g_query_kicks = 0;  // ME3 (2026-12-14, me3_occlusion_queries_kick)
// ME3 (2026-12-14): a query kick needs this many draws in the list (a batch of queries with plain draws between them
// would otherwise end a list at every gap).
constexpr uint32_t kQueryKickMinDraws = 32;
[[gnu::cold, gnu::noinline]] void SplitDrawsLocked(VideoState &s, bool query_kick = false) {
  if (!s.list_open)
    return;
  const uint32_t draws = s.list_draws;
  const uint64_t generation = s.list_generation;
  FlushVertexFillsLocked();
  FlushTextureFillsLocked();
  Video::KickLocked(true);  // ends the open list, submits it (and one ended at an earlier kick) now
  if (s.list_generation == generation)
    return;  // no kick list was free: the list goes on
  SyncBound(s);
  ForgetRepeatLocked();
#if defined(PLUME_DEKO3D)
  g_fastpath.seq = 0;
#endif
  if (query_kick) {  // ME3 (2026-12-14)
    ++g_query_kicks;
    if (g_query_kicks <= 4 || g_query_kicks % 4096 == 0)
      RGPU_INFO("[renut] query kick (me3_occlusion_queries_kick): {} draws in the list submitted after its occlusion "
                "queries, {} such kicks so far",
                draws, g_query_kicks);
    return;
  }
  ++g_draw_splits;
  if (g_draw_splits <= 4 || g_draw_splits % 1024 == 0)
    RGPU_INFO("[renut] long list split (fnv_deko3d_split_draws): {} draws in the list submitted at once, {} splits so "
              "far",
              draws, g_draw_splits);
}

bool DrawStateLocked(const u8 *device_state, const DrawCall &call, const ReplayConstants *replay) {
  ++g_trace_draws;
  auto &s = State();
  static const size_t split_chunks = [] {
    const int32_t mb = REXCVAR_GET(me3_renut_split_frame_mb);
    const uint64_t chunk_mb = UploadRing::kChunkSize >> 20;
    return mb > 0 && IsDeko3D() ? std::max<size_t>(size_t(uint64_t(mb) / chunk_mb), 1) : ~size_t(0);
  }();
  if (Video::UploadsLocked().CurrentChunk() >= split_chunks) [[unlikely]]
    SplitLongFrameLocked(s);  // port 32
  // ME3 (2026-12-13, ultimate port 619, fnv_deko3d_split_draws): a long list ended and submitted before this draw.
  static const uint32_t split_draws = [] {
    const int32_t n = REXCVAR_GET(fnv_deko3d_split_draws);
    return n > 0 && IsDeko3D() ? uint32_t(std::max<int32_t>(n, 64)) : 0u;
  }();
  // ME3 (2026-12-14): both early submits stop in the off half of the in-run A/B target 183 (EarlySubmitOn); the query
  // kick (g_occlusion_kick_wanted, me3_occlusion_queries.cpp) ends the list after a batch of occlusion queries.
  if (s.kick_lists_used[s.frame] + kSplitDrawsReserve < VideoState::kKickLists) {
    if (split_draws && s.list_draws >= split_draws && banjo::renut_gpu::EarlySubmitOn()) [[unlikely]]
      SplitDrawsLocked(s);
    else if (g_occlusion_kick_wanted && s.list_draws >= kQueryKickMinDraws && g_occlusion_kick_wanted() &&
             banjo::renut_gpu::EarlySubmitOn()) [[unlikely]]
      SplitDrawsLocked(s, true);
  }
  static const bool repeat_on = REXCVAR_GET(me2_renut_repeat_draws);
  if (repeat_on) {
    if (!call.instances && RepeatDrawLocked(s, device_state, call))
      return true;
    g_repeat.valid = false;  // made again below when this draw can be repeated
  }
  const GuestDevice device(device_state);
  if (!device.valid())
    return false;

  // ME2 (2026-11-12, me2_renut_draw_fastpath): a chain draw with only new geometry, on the previous draw's state.
#if defined(PLUME_DEKO3D)
  static const bool fastpath_on = REXCVAR_GET(me2_renut_draw_fastpath) && IsDeko3D() && FastPathDiagnosticsOff();
  {
    const ChainHint &fp_chain = g_chain_hint;
    if (fastpath_on && fp_chain.seq && fp_chain.seq == g_fastpath.seq + 1 && !call.tessellation &&
        call.primitive == g_fastpath.primitive && call.primitive != kPointList &&
        (call.instances != 0) == g_fastpath.instanced && !call.instance_buffer &&
        (fp_chain.changed[0] & ~kFastAllowed0) == 0 && (fp_chain.changed[1] & ~kFastAllowed1) == 0 &&
        !AnyPendingExports() && !UiPendingLocked() && FastPathBytesSame(device_state)) {
      if (FastPathDrawLocked(s, device, device_state, call, replay))
        return true;
      g_fastpath_refused.fetch_add(1, std::memory_order_relaxed);
    }
  }
  // Whatever leaves this draw early leaves nothing for the next one to take.
  struct FastPathInvalidator {
    bool armed = true;
    ~FastPathInvalidator() {
      if (armed)
        g_fastpath.seq = 0;
    }
  } fp_guard;
#else
  constexpr bool fastpath_on = false;
#endif
  // Port 07: after the fast path's guard, so the next draw finds no kept state of this one (the repeat path's and the
  // fast path's sequence numbers no longer follow on): the full path.
  static const bool skip_cull_both = REXCVAR_GET(renut_skip_cull_both);
  if (skip_cull_both && (u32(device.dev().m_ControlPacket.ModeControl) & 3u) == 3u &&
      CullBothSkipLocked(device, call)) [[unlikely]]
    return true;

  const u32 vs_va = device.U32(d3d::kDeviceOffsetVertexShader);
  auto *vs = FindShaderLocked(vs_va, RecordKind::VertexShader);
  const u32 declaration_va = device.U32(d3d::kDeviceOffsetVertexDeclaration);
  auto *ps = FindShaderLocked(device.U32(d3d::kDeviceOffsetPixelShader), RecordKind::PixelShader);
  const uint64_t draw_ps_hash = ps ? ps->hash : 0;  // me2_renut_draw_fastpath: before a depth-only draw drops it
  // Without a declaration set, the shader fetches as D3DVertexShader_Bind
  // bound it, or else as its own vfetches describe (bundle meshes).
  const VertexDeclarationRecord *declaration = nullptr;
  const u32 *shader_strides = nullptr;  // see GetStreamSource
  if (declaration_va) {
    if (declaration_va != g_last_declaration_va) {
      g_last_declaration =
          FindRecord<VertexDeclarationRecord>(declaration_va, RecordKind::VertexDeclaration);
      // sa2-nx: or one the game's own Direct3D created (shader.cpp).
      if (!g_last_declaration)
        g_last_declaration = const_cast<VertexDeclarationRecord *>(FindGuestDeclarationLocked(declaration_va));
      g_last_declaration_va = g_last_declaration ? declaration_va : 0;
    }
    declaration = g_last_declaration_va == declaration_va ? g_last_declaration : nullptr;
  } else if (vs && vs->bound_declaration) {
    declaration = vs->bound_declaration.get();
    shader_strides = vs->bound_strides;
  } else if (const VertexDeclarationRecord *fetch = vs ? ShaderFetchDeclarationLocked(*vs) : nullptr) {
    declaration = fetch;
    shader_strides = vs->fetch_strides;
  } else {
    declaration = &NoDeclaration();
  }
  if (call.instances && vs)
    vs = InstancedShader(*vs);  // ME3 (me3_instancing)
  // banjo-nx (2026-10-19, render-thread proposal 16): the records this draw reads next, fetched while the code between
  // runs (the shader entries' first lines, the declaration): first touches were most of the draw's sampled loads.
  if (vs && vs->entry) {
    __builtin_prefetch(vs->entry);
    __builtin_prefetch(reinterpret_cast<const char *>(vs->entry) + 64);
  }
  if (ps && ps->entry) {
    __builtin_prefetch(ps->entry);
    __builtin_prefetch(reinterpret_cast<const char *>(ps->entry) + 64);
  }
  if (declaration)
    __builtin_prefetch(declaration);
  // me2-nx-deko (the white frame, diagnostic): which kind of declaration the draws get.
  {
    static uint32_t logged = 0;
    if (declaration && logged < 12) {
      static u32 last_va = 1;
      if (declaration_va != last_va) {
        last_va = declaration_va;
        ++logged;
        RGPU_INFO("[me2-decl] draw: declaration word {:08X} -> {} ({} elements, used mask {:X}), vs {:016X}",
                  declaration_va,
                  declaration == &NoDeclaration() ? "none"
                  : declaration_va && declaration == g_last_declaration ? "guest object" : "shader's own",
                  declaration->elements.size(), declaration->layout.used_mask, vs ? vs->hash : 0);
      }
    }
  }
  if (!vs || !declaration) {
    static uint32_t logged = 0;
    // ME3 (2026-12-12, ultimate base port 625, nier-nx 02e3da6f): every such draw counted, not only the 16 logged ones
    // (a report of 16 where thousands were dropped). The total is logged after the 16th and at each 1,000.
    static uint64_t dropped_total = 0;
    ++dropped_total;
    if (dropped_total == 17 || dropped_total % 1000 == 0)
      RGPU_WARN("Draws dropped for an unknown vertex shader or declaration: {} so far", dropped_total);
    if (LogLimited(logged, 16)) {
      const u32 va = vs ? declaration_va : vs_va;
      const auto *words = GuestPtr<const be_u32>(va);
      RGPU_WARN("Draw dropped: {} {:08X} is not one the renderer knows (words {:08X} {:08X})",
                vs ? "vertex declaration" : "vertex shader", va, words ? u32(words[0]) : 0,
                words ? u32(words[1]) : 0);
    }
    return false;
  }
  // Earlier memexport results reach guest memory before this draw reads them
  // (WaitForExportsLocked may submit the list: before anything is recorded).
  const FloatConstants vs_constants = DrawFloatConstants(device_state, replay, false);
  const FloatConstants ps_constants = DrawFloatConstants(device_state, replay, true);
  // banjo-nx (2026-10-19, render-thread proposal 4): the draw's memexport streams, gathered once here (they were
  // gathered for each pass of the loop below and again for the draw: the same constants each time).
  MemExportStream exports[kMaxMemExportStreams];
  u32 export_count = 0;
  GatherMemExportStreams(vs->entry, vs_constants, exports, export_count);
  if (ps)
    GatherMemExportStreams(ps->entry, ps_constants, exports, export_count);
  // Waiting for an older slot's results leaves the current slot's, which the
  // draw may need as well: another pass checks (none are left after it).
  while (AnyPendingExports()) {
    u32 slots = 0;
    const ExportRead read = DrawNeedsExportFlush(device, call, *vs, ps, *declaration,
                                                 shader_strides, exports, export_count, slots);
    if (read == ExportRead::None)
      break;
    static uint32_t wait_logged = 0;
    if (LogLimited(wait_logged)) {
      static constexpr const char *kReadNames[] = {"none",    "vertex stream", "vertex fetch", "indices",
                                                   "texture", "capacity"};
      RGPU_WARN("Draw waits for memexport results ({}; VS {:016X}, PS {:016X}{})",
                kReadNames[u32(read)], vs->hash, ps ? ps->hash : 0,
                (slots & (1u << s.frame)) ? ", this frame's: GPU round trip" : "");
    }
    WaitForExportsLocked(slots);
  }
#if defined(PLUME_DEKO3D)
  plume::Deko3DBreadcrumbTag(vs->hash, ps ? ps->hash : 0);  // ME2 (2026-11-14, from the Dunwall port): me2_gpu_breadcrumbs
#endif
  if (!Video::EnsureCommandListLocked())
    return false;
  SyncBound(s);

  plume::RenderShader *host_vs = GetHostShader(vs);
  plume::RenderShader *host_ps = ps ? GetHostShader(ps) : nullptr;
  if (!host_vs || (ps && !host_ps))
    return false;  // missing from the shader cache (captured for the next build)

  // sa2-nx (2026-10-20, sa2_renut_chain_reuse): the previous chain draw's targets when the device's target words (bytes
  // 12816-12835) did not change, no target was built, retired or rebound since (the surface epoch), and the targets'
  // descriptor words (which GetHostSurfaceLocked reads in guest memory) are the same.
  // me2-nx-deko (me2_renut_ui_height_*): the final pass may start here (it moves the surface epoch: no reuse below).
  UiPhaseBeforeDrawLocked(device.U32(d3d::kDeviceOffsetRenderTargets), ps ? ps->hash : 0);
  static const bool targets_reuse_on = REXCVAR_GET(sa2_renut_chain_reuse);
  static const bool targets_verify = targets_reuse_on && REXCVAR_GET(sa2_renut_chain_reuse_verify);
  const ChainHint &chain = g_chain_hint;
  Targets targets;
  bool targets_reused = false;
  if (targets_reuse_on && chain.seq && chain.seq == g_targets_reuse.seq + 1 && !ChainChanged(chain, 12792, 12811) /*me2: RenderTargets+DepthStencil*/ &&  /* ME3 (Lazarus/ME2: 12448 12467) */
      g_targets_reuse.epoch == SurfaceEpochLocked()) {
    targets_reused = true;
    for (u32 i = 0; targets_reused && i <= d3d::kMaxRenderTargets; ++i) {
      u32 words[3];
      SurfaceDescWords(g_targets_reuse.va[i], words);
      targets_reused = std::memcmp(words, g_targets_reuse.desc[i], sizeof(words)) == 0;
    }
  }
  if (targets_reused) {
    targets = g_targets_reuse.targets;
    if (targets_verify) {
      Targets made;
      if (!GatherTargets(device, made) || !SameTargets(made, targets)) {
        static uint32_t logged = 0;
        if (logged++ < 8)
          RGPU_WARN("sa2_renut_chain_reuse_verify: the reused targets differ from those gathered");
        targets = made;
      }
    }
  } else {
    if (!GatherTargets(device, targets)) {
      g_targets_reuse.seq = 0;
      return false;
    }
  }
  if (targets_reuse_on) {
    g_targets_reuse.seq = chain.seq;
    g_targets_reuse.epoch = SurfaceEpochLocked();
    if (!targets_reused) {
      for (u32 i = 0; i <= d3d::kMaxRenderTargets; ++i) {
        g_targets_reuse.va[i] = device.U32(i < d3d::kMaxRenderTargets ? d3d::kDeviceOffsetRenderTargets + i * 4
                                                                       : d3d::kDeviceOffsetDepthStencil);
        SurfaceDescWords(g_targets_reuse.va[i], g_targets_reuse.desc[i]);
      }
      g_targets_reuse.targets = targets;
    }
  }
  UiNoteDrawLocked(targets.color_count ? targets.colors[0] : nullptr, ps ? ps->hash : 0);
  // banjo-nx (2026-10-20, NOT exact, banjo_renut_fur_shells = N > 1, the user's call): the fur family's meshes are drawn
  // once a shell, shell by shell (each shell draws every part of the body: RenderDoc of Ryujinx shows the same four
  // parts repeating); of each part's draws in a frame (the same shaders and index range) every Nth is drawn, the first
  // always (tools/nullps_shaders.txt: Banjo's fur and the dialogue portrait's).
  // banjo_renut_portrait_fur_shells: the same for draws into a target of 128 x 128 or less (the dialogue portrait,
  // 96 x 96: 21 shells there cost ~2.5 ms of the heaviest frames, mostly vertex work).
  const bool portrait = targets.width <= 128 && targets.height <= 128;
  if (const uint32_t every = portrait ? banjo::renut_gpu::PortraitFurShellEvery() : banjo::renut_gpu::FurShellEvery();
      every > 1 && ps) {
    const uint64_t h = ps->hash;
    if (h == 0x2F36770769087F99ull || h == 0xC92BA80672FB9774ull || h == 0xB3C10F3D80EF61E2ull ||
        h == 0xD40EBF0336F89333ull) {
      struct ShellPart {
        uint64_t frame = 0;
        const void *vs = nullptr, *ps = nullptr;
        u32 start_index = 0, start_vertex = 0, count = 0;
        i32 base_vertex = 0;
        bool indexed = false;
        bool portrait = false;
        u32 n = 0;
      };
      static ShellPart parts[64];
      const uint64_t frame = TextureFrameLocked();
      ShellPart *part = nullptr, *free_part = nullptr;
      for (ShellPart &p : parts) {
        if (p.frame != frame) {
          if (!free_part)
            free_part = &p;
          continue;
        }
        if (p.vs == vs && p.ps == ps && p.start_index == call.start_index && p.start_vertex == call.start_vertex &&
            p.count == call.count && p.base_vertex == call.base_vertex && p.indexed == call.indexed &&
            p.portrait == portrait) {
          part = &p;
          break;
        }
      }
      bool draw = true;
      if (part) {
        draw = ++part->n % every == 0;
      } else if (free_part) {
        *free_part = {frame, vs, ps, call.start_index, call.start_vertex, call.count, call.base_vertex, call.indexed,
                      portrait, 0};
      }
      banjo::renut_gpu::CountFurShell(draw);
      if (!draw)
        return true;
    }
  }

  // banjo-nx (banjo_gpu_depth_only): before anything of the pixel shader is set up.
  bool depth_only_draw = false;  // ME2 (me2_renut_repeat_draws)
  if (ps && DrawsWithoutPixelShader(device, targets, *ps)) {
    depth_only_draw = true;
    ps = nullptr;
    host_ps = nullptr;
    banjo::renut_gpu::CountDepthOnly();
  }
#if defined(MGR_RENUT_RENDERER)
  // Diagnostic (mgr_renut_diag_raster_override 32768): depth-tested colour draws without their pixel shader.
  if ((REXCVAR_GET(mgr_renut_diag_raster_override) & 32768) && ps && targets.depth &&
      (u32(device.dev().m_ControlPacket.DepthControl) & 2)) {
    ps = nullptr;
    host_ps = nullptr;
  }
#endif

  // Everything that records copies or barriers comes before the framebuffer.
  SharedConstants sc;
  // sa2-nx (2026-10-20, sa2_renut_shared_partial_clear): FillTextures writes all 128 texture and 32 sampler words (its
  // first loop, or the chain's copy of a previous draw's), so only what follows them is zeroed (848 of 1,360 bytes).
  static_assert(offsetof(SharedConstants, booleans) == sizeof(sc.texture_indices) + sizeof(sc.sampler_indices));
  static const bool partial_clear = REXCVAR_GET(sa2_renut_shared_partial_clear);
  if (partial_clear)
    std::memset(&sc.booleans, 0, sizeof(sc) - offsetof(SharedConstants, booleans));
  else
    std::memset(&sc, 0, sizeof(sc));
  sc.flt_max = std::numeric_limits<float>::max();  // banjo-nx: 0x7F7FFFFF, the clamps' bound (shader_common.h)
  const u32 texture_mask =
      (vs->entry ? vs->entry->textureFetchMask : 0) | (ps && ps->entry ? ps->entry->textureFetchMask : 0);
  g_handover_targets = &targets;  // banjo-nx (2026-10-19, banjo_deko3d_depth_handover)
  // sa2-nx (2026-10-20, sa2_renut_chain_reuse): the previous chain draw's texture and sampler words when FillTextures'
  // memo would answer every bound slot as it did then: the device's fetch constants and texture words unchanged
  // (bytes 1152-1775, 12920-13023), the same slots, frame, texture and depth epochs and depth target, and each bound
  // texture's header words the same. The memo hit's work is done again for each slot (its transitions and counters).
  TexturesReuse &treuse = g_treuse;  // ME2 (me2_renut_draw_fastpath): at file scope, the fast path moves its seq
  bool textures_reused = targets_reuse_on && chain.seq && chain.seq == treuse.seq + 1 && treuse.mask == texture_mask &&
                         !ChainChanged(chain, 1152, 1775) && !ChainChanged(chain, 12896, 12999) /*me2: Textures[26]*/ &&  /* ME3 (Lazarus/ME2: 12552 12655) */
                         treuse.frame == TextureFrameLocked() && treuse.epoch == g_texture_epoch &&
                         treuse.depth_epoch == g_depth_epoch && treuse.depth == targets.depth;
  for (u32 r = 0; textures_reused && r < d3d::kTextureFetchSlots; ++r) {
    if (!(texture_mask & (1u << r)))
      continue;
    const u32 va = device.U32(d3d::kDeviceOffsetTextures + r * 4);
    const auto *header = SlotHeader(va);  // ME3 (2026-12-13, port 37): a fetch-only slot by its fetch words (above)
    textures_reused = header && std::memcmp(treuse.header[r], &header->Format, sizeof(treuse.header[r])) == 0 &&
                      !SurfaceIsDrawTarget(treuse.fx[r].handover_surface, &targets);  // me2-nx-deko (2026-11-06)
  }
  if (textures_reused) {
    for (u32 r = 0; r < 32; ++r) {
      sc.texture_indices[0][r] = treuse.indices[0][r];
      sc.texture_indices[1][r] = treuse.indices[1][r];
      sc.texture_indices[2][r] = treuse.indices[2][r];
      sc.sampler_indices[r] = treuse.samplers[r];
    }
    for (u32 r = 0; r < d3d::kTextureFetchSlots; ++r) {
      if (!(texture_mask & (1u << r)))
        continue;
      const BindEffects &fx = treuse.fx[r];
      for (HostTexture *tex : fx.transition)
        if (tex)
          TransitionTextureLocked(tex, plume::RenderTextureLayout::SHADER_READ);
      if (fx.handover_surface)
        TransitionSurfaceLocked(fx.handover_surface, plume::RenderTextureLayout::SHADER_READ);
      if (fx.handover_image)
        TransitionDepthImageLocked(*fx.handover_image, plume::RenderTextureLayout::SHADER_READ);
      if (fx.float_sampled)
        banjo::renut_gpu::CountDepthFloatSampled();
      if (fx.words_viewed)
        banjo::renut_gpu::CountDepthWords(true);
    }
    if (targets_verify) {
      SharedConstants made{};
      FillTextures(device, texture_mask, made);
      if (std::memcmp(made.texture_indices, sc.texture_indices, sizeof(sc.texture_indices)) != 0 ||
          std::memcmp(made.sampler_indices, sc.sampler_indices, sizeof(sc.sampler_indices)) != 0) {
        static uint32_t logged = 0;
        if (logged++ < 8)
          RGPU_WARN("sa2_renut_chain_reuse_verify: the reused texture words differ from those filled");
        std::memcpy(sc.texture_indices, made.texture_indices, sizeof(sc.texture_indices));
        std::memcpy(sc.sampler_indices, made.sampler_indices, sizeof(sc.sampler_indices));
      }
    }
  } else {
    bool all_memo = false;
    FillTextures(device, texture_mask, sc, targets_reuse_on ? treuse.fx : nullptr,
                 targets_reuse_on ? &all_memo : nullptr);
    if (targets_reuse_on) {
      // Kept for the next draw only when every slot is one the memo keys (a header), as it then answers them all.
      treuse.seq = all_memo ? chain.seq : 0;
      treuse.mask = texture_mask;
      treuse.frame = TextureFrameLocked();
      treuse.epoch = g_texture_epoch;
      treuse.depth_epoch = g_depth_epoch;
      treuse.depth = targets.depth;
      for (u32 r = 0; r < d3d::kTextureFetchSlots; ++r) {
        if (!(texture_mask & (1u << r)))
          continue;
        const u32 va = device.U32(d3d::kDeviceOffsetTextures + r * 4);
        const auto *header = SlotHeader(va);  // ME3 (2026-12-13, port 37)
        if (header)
          std::memcpy(treuse.header[r], &header->Format, sizeof(treuse.header[r]));
      }
      for (u32 r = 0; r < 32; ++r) {
        treuse.indices[0][r] = sc.texture_indices[0][r];
        treuse.indices[1][r] = sc.texture_indices[1][r];
        treuse.indices[2][r] = sc.texture_indices[2][r];
        treuse.samplers[r] = sc.sampler_indices[r];
      }
    }
  }
  if (textures_reused && targets_reuse_on)
    treuse.seq = chain.seq;
  g_handover_targets = nullptr;

  const d3d::Device &dev = device.dev();
  const u8 *bools = reinterpret_cast<const u8 *>(&dev.m_Constants.VertexShaderB[0]);
  // banjo-nx (2026-10-19, render-thread proposal 22): SwapEndian(2, ...) (8in32) inline: eight byte swaps, vectorised.
  for (u32 i = 0; i < 8; ++i) {
    u32 word;
    std::memcpy(&word, bools + 4 * i, 4);
    sc.booleans[i] = __builtin_bswap32(word);
  }
  const u32 color_control = dev.m_ControlPacket.ColorControl;
  sc.alpha_test_func = (color_control & 8) ? (color_control & 7) : 7;
  sc.alpha_threshold = dev.m_ValuesPacket.AlphaRef;
  if (sc.alpha_test_func == 7 && ((color_control >> 4) & 1) && banjo::renut_gpu::AlphaToMaskTestOn()) {
    // banjo-nx (banjo_renut_alpha_to_mask_test, 2026-10-18): alpha to coverage on a single-sample target is an alpha
    // test at 0.5 (MakeKey leaves the pipeline's alpha to coverage off for it). NVIDIA GPUs dither alpha to coverage
    // without samples: the checker-patterned grass, fur and foliage edges of the console and Ryujinx runs.
    const HostSurface *first = targets.color_count ? targets.colors[0] : targets.depth;
    if (ps && first && first->samples == plume::RenderSampleCount::COUNT_1) {
      sc.alpha_test_func = 6;  // >=
      sc.alpha_threshold = 0.5f;
    }
  }
  // sa2-nx (2026-10-20, sa2_renut_chain_reuse): the previous chain draw's viewport when nothing ComputeViewport reads
  // changed: the window, values and control packets (bytes 10432-10599), the word at 0x29C0, the predication, the
  // targets' sizes and scale, the tiles and the replay's predication.
  ViewportState viewport;
  const bool viewport_reused =
      targets_reuse_on && chain.seq && chain.seq == g_viewport_reuse.seq + 1 && !ChainChanged(chain, 10432, 10599) &&
      !ChainChanged(chain, 0x29C0, 0x29C3) && !ChainChanged(chain, d3d::kDeviceOffsetPredication,
                                                          d3d::kDeviceOffsetPredication + 3) &&
      g_viewport_reuse.width == targets.width && g_viewport_reuse.height == targets.height &&
      g_viewport_reuse.guest_width == targets.guest_width && g_viewport_reuse.guest_height == targets.guest_height &&
      g_viewport_reuse.scale == targets.scale.code && g_viewport_reuse.tiles == g_tiles.size() &&
      g_viewport_reuse.predication == g_replay_predication;
  if (viewport_reused) {
    viewport = g_viewport_reuse.viewport;
    if (targets_verify) {
      const ViewportState made = ComputeViewport(device, targets);
      if (std::memcmp(&made, &viewport, sizeof(made)) != 0) {
        static uint32_t logged = 0;
        if (logged++ < 8)
          RGPU_WARN("sa2_renut_chain_reuse_verify: the reused viewport differs from the one computed");
        viewport = made;
      }
    }
  } else {
    viewport = ComputeViewport(device, targets);
  }
  if (targets_reuse_on) {
    g_viewport_reuse.seq = chain.seq;
    g_viewport_reuse.width = targets.width;
    g_viewport_reuse.height = targets.height;
    g_viewport_reuse.guest_width = targets.guest_width;
    g_viewport_reuse.guest_height = targets.guest_height;
    g_viewport_reuse.scale = targets.scale.code;
    g_viewport_reuse.tiles = g_tiles.size();
    g_viewport_reuse.predication = g_replay_predication;
    g_viewport_reuse.viewport = viewport;
  }
  sc.screen_space = viewport.screen_space ? 1 : 0;
  std::memcpy(sc.screen_scale, viewport.screen_scale, sizeof(sc.screen_scale));
  std::memcpy(sc.screen_offset, viewport.screen_offset, sizeof(sc.screen_offset));
  sc.viewport_size[0] = viewport.guest_size[0];
  sc.viewport_size[1] = viewport.guest_size[1];
  sc.resolution_scale = targets.scale.Factor();
  std::memcpy(sc.pixel_origin, viewport.pixel_origin, sizeof(sc.pixel_origin));  // Renut upstream 574b488
  if (call.primitive == kPointList) {
    // PA_SU_POINT_SIZE: height 0-15, width 16-31, half the size in 12.4 fixed
    // point (SetRenderState_PointSize 0x8264C048 stores the size * 8);
    // PA_SU_POINT_MINMAX: minimum 0-15, maximum 16-31, the size in 12.4
    // (SetRenderState_PointSizeMin 0x8264C0A8 stores the minimum * 16).
    const auto *tessellator = reinterpret_cast<const be_u32 *>(dev.m_TessellatorPacket);
    const u32 point_size = tessellator[0], point_min_max = tessellator[1];
    sc.point_state[0] = float(point_size >> 16) / 8.0f;
    sc.point_state[1] = float(point_size & 0xFFFF) / 8.0f;
    // banjo-nx (2026-10-18, the depth of field's bokeh sprites): the minimum and maximum are radii in 12.4 as well, as
    // the hardware (and Xenia, the emulated renderer: point_vertex_diameter_min/max = value * 2 / 16) reads them; / 16
    // halved the largest sprites.
    const float minmax_scale = banjo::renut_gpu::PointMinMaxRadiusOn() ? 8.0f : 16.0f;
    sc.point_state[2] = float(point_min_max & 0xFFFF) / minmax_scale;
    sc.point_state[3] = float(point_min_max >> 16) / minmax_scale;
  }

  Geometry geometry;
  if (call.tessellation ? !PrepareTessellation(device, call, geometry, sc.tessellation)
                        : !PrepareGeometry(device, call, geometry)) {
    return false;
  }
  // The host draws the vertex range in use from vertex 0 (indices rebased to
  // it in PrepareGeometry); the guest's r0.x is the vertex index itself.
  if (!call.tessellation)
    sc.tessellation[3] = geometry.first_vertex;
  if (call.instances)
    geometry.instance_count = call.instances;
  GpuStreams gpu_streams;
  if (!ConvertExportedStreamsLocked(s, device, call, *vs, shader_strides, *declaration, geometry,
                                    gpu_streams)) {
    return false;
  }

  const u32 fetch_mask = (vs->entry ? vs->entry->vertexFetchMemoryMask : 0) |
                         DescribeBoundFetches(device, call, *vs, *declaration, shader_strides, sc);
  {
    static const uint64_t want = [] {
      const std::string v = REXCVAR_GET(banjo_renut_diag_stream_dump_vs);
      return v.empty() ? 0ull : uint64_t(std::strtoull(v.c_str(), nullptr, 16));
    }();
    g_dump_fetch = want && vs->hash == want;
  }
  UploadAllocation fetch_alloc = UploadVertexFetchData(device, call, fetch_mask, sc);
  if (call.instance_buffer)
    sc.vertex_fetch_data = call.instance_buffer->getDeviceAddress();
  if (g_dump_fetch) {
    static uint32_t logged = 0;
    if (logged++ < 24)
      RGPU_INFO("[fetchdump] draw: mask {:08X} fetch data {:X} bytes {} prim {} count {} tess {}", fetch_mask,
                sc.vertex_fetch_data, sc.vertex_fetch_bytes, call.primitive, call.count, call.tessellation);
  }
  g_dump_fetch = false;
#if defined(PLUME_DEKO3D)
  // banjo-nx (deko3d renderer): the vertex shaders read the fetch data through a storage binding of its range alone,
  // indexed by the address's low word (shader_common.h, g_DkAddressWindow): the binding starts at the address rounded
  // down to 256 bytes, and the word becomes the offset from there. One binding over every buffer (runs 14-15) cost
  // Ryujinx ~12 s a frame: it brings a storage binding's whole range up to date with guest memory at each draw.
  // sa2-nx (2026-10-20, sa2_renut_fetch_data_unread): a draw whose shaders fetch nothing by address (fetch_mask 0:
  // the vertex shader's memory fetches and its bound fetches) never reads the fetch data's address or size: they stay
  // 0 instead of this draw's new allocation, so the shared constants' line with them does not change at every draw,
  // and no binding is made.
  static const bool fetch_data_unread = REXCVAR_GET(sa2_renut_fetch_data_unread);
  if (IsDeko3D() && call.instance_buffer) {
    // ME3 (me3_instancing_base): the pool's buffer from its start, for the copies' baked light.
    banjo::renut_gpu::record::Deko3DBindFetchData(s.command_list, call.instance_buffer->getDeviceAddress(),
                                                  call.instance_buffer_bytes);
    sc.vertex_fetch_data = 0;
    sc.vertex_fetch_bytes = 0;
  } else if (IsDeko3D() && fetch_mask == 0 && fetch_data_unread) {
    sc.vertex_fetch_data = 0;
    sc.vertex_fetch_bytes = 0;
  } else if (IsDeko3D() && sc.vertex_fetch_data) {
    const uint64_t address = sc.vertex_fetch_data;
    const uint64_t base = address & ~uint64_t(0xFF);
    banjo::renut_gpu::record::Deko3DBindFetchData(s.command_list, base, u32(address - base) + sc.vertex_fetch_bytes);
    sc.vertex_fetch_data = address - base;
    // banjo-nx (2026-10-20): the 16-byte multiples tools/deko3d_glsl_opt.py's aw4 pass relies on.
    if (DiagCountsOn()) {  // sa2-nx (2026-10-20, sa2_renut_lean_diagnostics)
      u32 bits = u32(sc.vertex_fetch_data) | sc.vertex_fetch_bytes;
      for (u32 m = fetch_mask; m; m &= m - 1)
        bits |= sc.vertex_fetch_slots[64 + std::countr_zero(m)] & ~3u;
      banjo::renut_gpu::CountFetchAlignment((bits & 15u) == 0);
    }
  }
#endif
#if defined(PLUME_DEKO3D)
  const bool repeat_fetch_ok = !IsDeko3D() || fetch_data_unread;  // ME2 (me2_renut_repeat_draws)
#else
  constexpr bool repeat_fetch_ok = true;
#endif
  static constexpr u32 kAllRegisters[8] = {~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u};
  static constexpr u32 kNoRegisters[8] = {};
  const u32 *vs_used = call.instances ? InstancedRegisters(call)
                       : vs->entry    ? vs->entry->floatConstants
                                      : kAllRegisters;
  const u32 *ps_used = !ps ? kNoRegisters : ps->entry ? ps->entry->floatConstants : kAllRegisters;
  // banjo-nx (2026-10-19, banjo_deko3d_push_constants): pushed, except for draws point_sprite_gs expands (it reads
  // SharedConstants through its address).
#if defined(PLUME_DEKO3D)
  const bool pushed = IsDeko3D() && banjo::renut_gpu::PushConstantsOn() &&
                      !(call.primitive == kPointList && s.point_sprite_gs) && EnsurePushedBuffers();
#else
  constexpr bool pushed = false;
#endif
  UploadAllocation vs_alloc, ps_alloc;
  if (pushed) {
#if defined(PLUME_DEKO3D)
    plume::RenderCommandList *cmd = s.command_list;
    PushFloatConstants(cmd, vs_constants, vs_used, g_bound.pushed_vs, vs->entry, g_pushed_buffers.address);
    PushFloatConstants(cmd, ps_constants, ps_used, g_bound.pushed_ps, ps ? ps->entry : nullptr,
                       g_pushed_buffers.address + kPushedFloatStride);
    // The replay's dirty masks were cleared for the pushed models: the ring uploads' tracking of them no longer holds.
    g_bound.vs_constants.replay = 0;
    g_bound.ps_constants.replay = 0;
    banjo::renut_gpu::CountPushedConstants(1, 2);
#endif
  } else {
    vs_alloc = UploadFloatConstants(vs_constants, vs_used, g_bound.vs_constants, vs->entry);
    ps_alloc = UploadFloatConstants(ps_constants, ps_used, g_bound.ps_constants, ps ? ps->entry : nullptr);
    // banjo-nx (2026-10-19): and the other way round: the uploads cleared the dirty masks the pushed models track.
    g_bound.pushed_vs.replay = 0;
    g_bound.pushed_ps.replay = 0;
  }
  u32 export_offsets[kMaxMemExportStreams] = {};
  if (export_count &&!PrepareMemExportLocked(s, exports, export_count, sc, export_offsets)) {
    export_count = 0;
    std::memset(sc.memexport_streams, 0, sizeof(sc.memexport_streams));
  }
  plume::RenderBuffer *memexport = MemExportBufferLocked(s);
  if (memexport && UsesVulkanBindings())  // banjo-nx: and deko3d
    sc.memexport_address = memexport->getDeviceAddress();
#if defined(PLUME_DEKO3D)
  // banjo-nx (deko3d renderer): the deko3d shaders write memexport through a binding of the buffer itself.
  if (memexport && IsDeko3D())
    banjo::renut_gpu::record::Deko3DBindMemExport(s.command_list, memexport);
#endif
  UploadAllocation sc_alloc;
  if (pushed) {
#if defined(PLUME_DEKO3D)
    // sa2-nx (2026-10-20, sa2_renut_chain_reuse): a chain draw whose texture words are the previous draw's, when that
    // draw pushed last (no push since, the same command list's buffer): its first 512 bytes are held already.
    uint64_t &texture_push_seq = g_texture_push_seq;  // ME2 (me2_renut_draw_fastpath): at file scope
    uint64_t &texture_push_count = g_texture_push_count;
    const bool texture_lines_held = textures_reused && !targets_verify && chain.seq &&
                                    texture_push_seq + 1 == chain.seq && texture_push_count == g_shared_pushes &&
                                    g_bound.pushed_shared_valid;
    // sa2-nx (2026-10-20, sa2_renut_fetch_slots_skip): no fetches in this draw and none in the last push: both have
    // the fetch slots zero (sc is zeroed there; only UploadVertexFetchData writes them, for the fetch mask's bits).
    static const bool fetch_slots_skip = REXCVAR_GET(sa2_renut_fetch_slots_skip);
    const bool fetch_slots_equal = fetch_slots_skip && fetch_mask == 0 && g_held_fetch_slots_zero &&
                                   g_bound.pushed_shared_valid;
    PushSharedConstants(s.command_list, sc,
                        (texture_lines_held ? kTextureLines : 0u) | (fetch_slots_equal ? kFetchSlotLines : 0u));
    g_held_fetch_slots_zero = fetch_mask == 0;  // the buffer holds this draw's now
    texture_push_seq = chain.seq;
    texture_push_count = g_shared_pushes;
#endif
    // The 10 s line's draw count is the uploads plus the reuses: a pushed draw counts as an upload (package 35 logged
    // about 2,800 draws where there were 250,000).
    banjo::renut_gpu::CountSharedConstants(false);
  } else if (g_bound.shared_valid && banjo::renut_gpu::SharedDedupeOn() &&
      std::memcmp(&g_bound.shared_bytes, &sc, sizeof(sc)) == 0) {
    sc_alloc = g_bound.shared_alloc;  // banjo-nx: the same bytes are in this list's last upload
    banjo::renut_gpu::CountSharedConstants(true);
  } else {
    sc_alloc = Video::UploadsLocked().Upload(&sc, sizeof(sc), 256);
    if (sc_alloc) {
      g_bound.shared_alloc = sc_alloc;
      std::memcpy(&g_bound.shared_bytes, &sc, sizeof(sc));
      g_bound.shared_valid = true;
    }
    banjo::renut_gpu::CountSharedConstants(false);
  }
  if (!fetch_alloc || (!pushed && (!vs_alloc || !ps_alloc || !sc_alloc)) || !memexport)
    return false;

  // sa2-nx (2026-10-20, sa2_renut_chain_reuse): a chain draw takes the previous draw's key when nothing MakeKey reads
  // changed: the device's bool constants and render state packets (bytes 10112-10599: VertexShaderB / PixelShaderB,
  // the clip planes, the destination, window, values and control packets), m_PointPacket's polygon-offset values,
  // the shaders' cache entries, the
  // declaration's layout, the primitive, the instancing, the alpha test, the targets (their surfaces and the surface
  // epoch, which every target built, retired or rebound bumps) and the in-run A/B half.
  KeyReuse &reuse = g_key_reuse;  // ME2 (me2_renut_draw_fastpath): at file scope, the fast path moves its seq
  static const bool reuse_on = REXCVAR_GET(sa2_renut_chain_reuse);
  static const bool reuse_verify = reuse_on && REXCVAR_GET(sa2_renut_chain_reuse_verify);
  const ChainHint &hint = chain;
  const ShaderCacheEntry *const ps_entry = ps ? ps->entry : nullptr;
  const int ab_off = banjo::renut_gpu::g_ab_off.load(std::memory_order_relaxed);
  const uint64_t surface_epoch = SurfaceEpochLocked();
  bool reused = reuse_on && hint.seq && hint.seq == reuse.seq + 1 && !PipelineKeyStateChanged(hint) &&
                reuse.vs_entry == vs->entry && reuse.ps_entry == ps_entry &&
                reuse.layout_hash == declaration->layout_hash && reuse.primitive == call.primitive &&
                reuse.per_instance == geometry.per_instance && reuse.alpha_test_func == sc.alpha_test_func &&
                reuse.color_count == targets.color_count && reuse.depth == targets.depth &&
                reuse.surface_epoch == surface_epoch && reuse.ab_off == ab_off;
  for (u32 i = 0; reused && i < targets.color_count; ++i)
    reused = reuse.colors[i] == targets.colors[i];
  PipelineKey key;
  DynamicBias bias;
  if (reused) {
    key = reuse.key;
    bias = reuse.bias;
    if (reuse_verify) {
      const PipelineKey made = MakeKey(device, vs, ps, declaration, targets, call.primitive, geometry.per_instance,
                                       sc.booleans, sc.alpha_test_func);
      if (std::memcmp(&made, &key, sizeof(key)) != 0) {
        static uint32_t logged = 0;
        if (logged++ < 8)
          RGPU_WARN("sa2_renut_chain_reuse_verify: the reused pipeline key differs from the one made (VS {:016X})",
                    vs->hash);
        key = made;
      }
      bias = g_key_bias;
    }
  } else {
    key = MakeKey(device, vs, ps, declaration, targets, call.primitive, geometry.per_instance, sc.booleans,
                  sc.alpha_test_func);
    bias = g_key_bias;
  }
  if (reuse_on) {
    reuse.bias = bias;
    reuse.seq = hint.seq;
    reuse.vs_entry = vs->entry;
    reuse.ps_entry = ps_entry;
    reuse.layout_hash = declaration->layout_hash;
    reuse.surface_epoch = surface_epoch;
    reuse.primitive = call.primitive;
    reuse.alpha_test_func = sc.alpha_test_func;
    reuse.color_count = targets.color_count;
    reuse.per_instance = geometry.per_instance;
    reuse.ab_off = ab_off;
    for (u32 i = 0; i < d3d::kMaxRenderTargets; ++i)
      reuse.colors[i] = i < targets.color_count ? targets.colors[i] : nullptr;
    reuse.depth = targets.depth;
    if (!reused)
      reuse.key = key;
  }
  if (DiagCountsOn()) {  // sa2-nx (2026-10-20, sa2_renut_lean_diagnostics)
    // banjo-nx (package 28, a census): draws that write no colour, nothing at all, or part of a target's channels.
    const u32 used_mask = key.color_count ? key.color_mask & ((1u << (4 * key.color_count)) - 1u) : 0u;
    const bool no_colour = used_mask == 0;
    const u32 dc = key.depth_control;
    const bool depth = key.depth_format != plume::RenderFormat::UNKNOWN;
    const bool depth_writes = depth && (dc & 2) && (dc & 4);
    const u32 stencil_write_mask = (key.stencil_ref_mask >> 16) & 0xFF;
    const bool stencil_ops = ((dc >> 11) & 0x1FF) != 0 || ((dc >> 20) & 0x1FF) != 0;
    const bool stencil_writes = depth && (dc & 1) && stencil_write_mask && stencil_ops;
    bool partial = false;
    for (u32 i = 0; i < key.color_count; ++i) {
      const u32 m = (key.color_mask >> (4 * i)) & 0xF;
      partial |= m != 0 && m != 0xF;
    }
    const bool exports = (vs->entry && vs->entry->memExportConstants[0]) || (ps && ps->entry && ps->entry->memExportConstants[0]);
    banjo::renut_gpu::CountDrawKind(no_colour && depth, no_colour && depth && sc.alpha_test_func == 7 &&
                                    !key.alpha_to_coverage && ps != nullptr,
                                    no_colour && !depth_writes && !stencil_writes && !exports, partial);
  }
  // sa2-nx (2026-10-20, sa2_renut_chain_reuse): the previous draw's pipeline for its key again when no lookup was made
  // since and no prebuilt pipeline came in (PipelineLookupsLocked): GetPipelineLocked would answer the same.
  PipelineReuse &preuse = g_pipe_reuse;  // ME2 (me2_renut_draw_fastpath): at file scope
  plume::RenderPipeline *pipeline = nullptr;
  // The prebuild epoch read once, before the test and the lookup (found by banjo-nx's verify run): a prebuild worker
  // finishing a specialised pipeline between this draw's lookup (which returned the generic one) and a later read
  // would put its bump into the stored epoch, and the next draw would reuse the generic pipeline.
  const uint64_t prebuild_epoch = PrebuildEpochLocked();
  if (reused && preuse.pipeline && preuse.seq + 1 == hint.seq && preuse.lookups == PipelineLookupsLocked() &&
      preuse.epoch == prebuild_epoch) {
    pipeline = preuse.pipeline;
    if (reuse_verify) {
      plume::RenderPipeline *made = GetPipelineLocked(key, {host_vs, host_ps, &declaration->layout});
      if (made != pipeline) {
        static uint32_t logged = 0;
        if (logged++ < 8)
          RGPU_WARN("sa2_renut_chain_reuse_verify: the reused pipeline differs from the one looked up");
        pipeline = made;
      }
    }
  } else {
    pipeline = GetPipelineLocked(key, {host_vs, host_ps, &declaration->layout});
  }
  if (reuse_on)
    preuse = {hint.seq, PipelineLookupsLocked(), prebuild_epoch, pipeline};
#if defined(MGR_RENUT_RENDERER)
  if ((REXCVAR_GET(mgr_renut_diag_raster_override) & 4096) && targets.depth)
    MgrDepthProbe(vs->hash, key.depth_control, targets.depth, targets.color_count ? targets.colors[0] : nullptr);
#endif
  for (uint32_t i = 0; i < targets.color_count; ++i)
    SyncEdramAliasLocked(targets.colors[i]);
  // me2-nx-deko (2026-10-27, me2_renut_ui_fsr): FillTextures drew the scene's FSR copy (textures.cpp): the draw binds its
  // own targets, layout, pipeline and viewport again.
  if (TakeUtilityPassDrawnLocked()) {
    g_bound.framebuffer = nullptr;
    g_bound.pipeline = nullptr;
    g_bound.layout = false;
    g_bound.viewport_set = false;
  }
  if (!pipeline || !BindTargets(targets))
    return false;
  if ((REXCVAR_GET(mgr_renut_diag_raster_override) & 8192) && !key.color_mask && vs->hash == 0x5E06916125D5D16Eull)
    return true;
  if ((REXCVAR_GET(mgr_renut_diag_raster_override) & 1048576) && (call.count == 2648 || call.count == 1135))
    return true;
  if ((REXCVAR_GET(mgr_renut_diag_raster_override) & 8) && !key.color_mask &&
      (key.depth_control & 6) == 6)
    return true;
  plume::RenderCommandList *cmd = s.command_list;
  if ((REXCVAR_GET(mgr_renut_diag_raster_override) & 16) && targets.depth && key.color_mask &&
      call.indexed && call.count > 100 && (key.depth_control & 2)) {
    static uint64_t cleared = UINT64_MAX;
    if (cleared != TextureFrameLocked()) {
      cleared = TextureFrameLocked();
      cmd->clearDepthStencil(true, false, (REXCVAR_GET(mgr_renut_diag_raster_override) & 2048) ? 1.0f : 0.0f, 0);
      RGPU_INFO("[mgr-depth] reset depth before colour frame {}", cleared);
    }
  }
  if ((REXCVAR_GET(mgr_renut_diag_raster_override) & 1024) && key.color_mask && (key.depth_control & 2)) {
    plume::RenderViewport fixed = viewport.viewport;
    fixed.minDepth = fixed.maxDepth = 0.5f;
    SetViewport(cmd, fixed, viewport.scissor, targets.color_count);
  } else
  if ((REXCVAR_GET(mgr_renut_diag_raster_override) & 2048) && key.color_mask && (key.depth_control & 2)) {
    plume::RenderViewport fixed = viewport.viewport;
    fixed.minDepth = 0.0f;
    fixed.maxDepth = 1.0f;
    SetViewport(cmd, fixed, viewport.scissor, targets.color_count);
  } else
  SetViewport(cmd, viewport.viewport, viewport.scissor, targets.color_count);

  if (!g_bound.layout) {
    cmd->setGraphicsPipelineLayout(s.draw_layout.get());
    cmd->setGraphicsDescriptorSet(s.texture_set.get(), 0);
    cmd->setGraphicsDescriptorSet(s.texture_set.get(), 1);
    cmd->setGraphicsDescriptorSet(s.texture_set.get(), 2);
    cmd->setGraphicsDescriptorSet(s.sampler_set.get(), 3);
    cmd->setGraphicsDescriptorSet(s.texture_set.get(), 4);
    g_bound.layout = true;
    g_bound.pipeline = nullptr;
    std::fill(std::begin(g_bound.root_set), std::end(g_bound.root_set), false);
    std::fill(std::begin(g_bound.constant_sets), std::end(g_bound.constant_sets), nullptr);
  }
  if (g_bound.pipeline != pipeline) {
    // banjo-nx: NVK's prefetch hint (the Switch); the record worker gives it itself, on the core that binds.
    if (!banjo::renut_gpu::record::IsProxy(cmd))
      banjo::renut_gpu::BeforePipelineBind(pipeline);
    cmd->setPipeline(pipeline);
    g_bound.pipeline = pipeline;
    // Vulkan: a pipeline without the constant as dynamic state overwrites it.
    if (IsVulkan())
      g_bound.blend_constant_set = false;
  }
  // me2_renut_poly_offset_dynamic: the draw's own polygon offset (the pipeline leaves the bias to the draw).
  if (key.reserved & kKeyDynamicBias)
    cmd->setDepthBias(float(bias.units), std::bit_cast<float>(bias.clamp), std::bit_cast<float>(bias.slope));
  float blend_constant[4];
  if (DrawBlendConstant(dev, key, blend_constant) &&
      !(g_bound.blend_constant_set &&
        std::memcmp(blend_constant, g_bound.blend_constant, sizeof(blend_constant)) == 0)) {
    if (SetBlendConstant(cmd, blend_constant)) {
      std::memcpy(g_bound.blend_constant, blend_constant, sizeof(blend_constant));
      g_bound.blend_constant_set = true;
    } else {
      static bool logged = false;
      if (!logged) {
        logged = true;
        RGPU_WARN("Draws blend with the blend constant, which this backend cannot set");
      }
    }
  }
  if (UsesVulkanBindings()) {  // banjo-nx: and deko3d
    // banjo-nx (banjo_renut_push_point_only): with the constants in uniform buffers only point_sprite_gs reads the
    // push constant, so the other draws do not push it (NVK: a root-table upload a draw less).
    if (key.point_sprite || !banjo::renut_gpu::PushPointOnly()) {
      const DrawPushConstants push{vs_alloc.gpu_address, ps_alloc.gpu_address, sc_alloc.gpu_address};
      cmd->setGraphicsPushConstants(0, &push, 0, sizeof(push));
    }
    // banjo-nx: what the guest shaders read.
    if (pushed) {
#if defined(PLUME_DEKO3D)
      // banjo-nx (2026-10-19, banjo_deko3d_push_constants): the three fixed buffers (bindings 0, 1, 2), and bound
      // textures read from the renderer's copy of the shared constants.
      banjo::renut_gpu::record::Deko3DBindUniform(cmd, 0, g_pushed_buffers.address, kFloatConstantsUboBytes);
      banjo::renut_gpu::record::Deko3DBindUniform(cmd, 1, g_pushed_buffers.address + kPushedFloatStride, kFloatConstantsUboBytes);
      banjo::renut_gpu::record::Deko3DBindUniform(cmd, 2, g_pushed_buffers.address + kPushedSharedOffset, u32(sizeof(SharedConstants)));
      std::fill(std::begin(g_bound.constant_sets), std::end(g_bound.constant_sets), nullptr);  // rebind after
      if (!g_bound.shared_words_set) {
        banjo::renut_gpu::record::Deko3DSetSharedWords(cmd, &g_bound.pushed_shared, u32(sizeof(SharedConstants)));
        g_bound.shared_words_set = true;
      }
#endif
    } else {
#if defined(PLUME_DEKO3D)
      if (g_bound.shared_words_set) {
        banjo::renut_gpu::record::Deko3DSetSharedWords(cmd, nullptr, 0);
        g_bound.shared_words_set = false;
      }
#endif
      BindConstantSet(cmd, kVertexConstantsSet, vs_alloc.float_constants_set, vs_alloc.ref.offset);
      BindConstantSet(cmd, kPixelConstantsSet, ps_alloc.float_constants_set, ps_alloc.ref.offset);
      BindConstantSet(cmd, kSharedConstantsSet, sc_alloc.shared_constants_set, sc_alloc.ref.offset);
    }
  } else {
    SetRootDescriptor(cmd, vs_alloc.ref, kDrawRootVertexConstants);
    SetRootDescriptor(cmd, ps_alloc.ref, kDrawRootPixelConstants);
    SetRootDescriptor(cmd, sc_alloc.ref, kDrawRootSharedConstants);
    SetRootDescriptor(cmd, fetch_alloc.ref, kDrawRootVertexFetchData);
    SetRootDescriptor(cmd, plume::RenderBufferReference(memexport), kDrawRootMemExport);
  }

  if (!BindStreams(device, call, *vs, shader_strides, declaration->layout,
                   declaration->layout_hash, geometry, gpu_streams)) {
    return false;
  }
  if (gpu_profile::Timed()) {
    // banjo-nx (package 28b): the GPU profile's draws a frame, and with banjo_renut_diag_gpu_shaders its label.
    // banjo-nx (2026-10-19, render-thread proposal 7): only in the frames the profile times.
    // me2-nx-deko (2026-11-06): marked always (Mark writes only on a change of kind): a "quads" kind and the draws after
    // it (me2_renut_gpu_profile_quads).
    const uint32_t label = DrawProfileLabel(call, targets, ps, key);
    gpu_profile::Mark(s, label);
    gpu_profile::CountDraw(s, label);
  }
  // sa2-nx (2026-10-20, sa2_renut_lean_diagnostics): the draw log's check once, not a call per draw.
  static const bool draw_log = !REXCVAR_GET(sa2_renut_lean_diagnostics) ||
                               REXCVAR_GET(banjo_renut_diag_draw_log_s) > 0;
  if (draw_log)
    DrawLog(call, geometry, vs, ps, targets, key, sc, export_count);
  // me2-nx-deko (me2_renut_diag_skip_ps): the listed pixel shaders' draws are left out.
  static const std::vector<uint64_t> skip_ps = [] {
    std::vector<uint64_t> out;
    const std::string list = REXCVAR_GET(me2_renut_diag_skip_ps);
    for (size_t i = 0; i < list.size();) {
      const size_t end = std::min(list.find(',', i), list.size());
      if (end > i)
        out.push_back(std::strtoull(list.substr(i, end - i).c_str(), nullptr, 16));
      i = end + 1;
    }
    // ME3 (2026-12-13, occlusion queries port): ME2's lens-flare pixel shader hashes (no ME3 shader matches them).
    if (!REXCVAR_GET(me2_renut_lens_flares))
      out.insert(out.end(), {0x6FE9DE47097ABDFBull, 0x11CB8CA15A328CDAull, 0x9F1330362CE33099ull, 0x6A1130C0B8509D69ull});
    return out;
  }();
  if (ps && !skip_ps.empty() && std::find(skip_ps.begin(), skip_ps.end(), ps->hash) != skip_ps.end())
    return true;
#if defined(MGR_RENUT_RENDERER)
  // Opt-in integration diagnostics: compare the guest's first depth-pass
  // matrix, clip state and host viewport without changing the draw.
  if (draw_log && vs->hash == 0x5E06916125D5D16Eull) {
    static unsigned samples = 0;
    if (samples++ < 4) {
      const auto &v = viewport.viewport;
      RGPU_INFO("[mgr-state] vte {:08X} clip {:08X} mode {:08X} viewport {},{} {}x{} z {},{} scissor {},{} {},{} screen {}",
                u32(dev.m_ControlPacket.VteControl), u32(dev.m_ControlPacket.ClipControl),
                u32(dev.m_ControlPacket.ModeControl), v.x, v.y, v.width, v.height, v.minDepth, v.maxDepth,
                viewport.scissor.left, viewport.scissor.top, viewport.scissor.right, viewport.scissor.bottom,
                sc.screen_space);
      for (u32 r : {4u,5u,6u,7u,20u,21u,22u,23u}) {
        const auto *c = reinterpret_cast<const be_f32 *>(vs_constants.Register(r));
        RGPU_INFO("[mgr-state] c{} = {} {} {} {}", r, float(c[0]), float(c[1]), float(c[2]), float(c[3]));
      }
    }
  }
  if (draw_log && (key.depth_control & 2) && vs->hash == 0xCE7BDD444A82951Dull && TextureFrameLocked() > 1000) {
    static unsigned samples[2] = {};
    if (samples[0]++ < 3) {
      const auto &v = viewport.viewport;
      const auto *bias = reinterpret_cast<const be_f32 *>(device_state + 0x2A50);
      RGPU_INFO("[mgr-colour] vs {:016X} vte {:08X} mode {:08X} viewport {},{} {}x{} z {},{} bias {},{} {},{}",
                vs->hash, u32(dev.m_ControlPacket.VteControl), u32(dev.m_ControlPacket.ModeControl),
                v.x, v.y, v.width, v.height, v.minDepth, v.maxDepth,
                float(bias[0]), float(bias[1]), float(bias[2]), float(bias[3]));
      RGPU_INFO("[mgr-colour] frame {} vs {:016X} count {} dc {:08X}", TextureFrameLocked(), vs->hash, call.count, key.depth_control);
      for (u32 r : {0u,1u,2u,3u,16u,17u,18u,19u,20u,21u,22u,23u}) {
        const auto *c = reinterpret_cast<const be_f32 *>(vs_constants.Register(r));
        RGPU_INFO("[mgr-colour] c{} = {} {} {} {}", r, float(c[0]), float(c[1]), float(c[2]), float(c[3]));
      }
    }
  }
#endif
  // banjo-nx (2026-10-19, banjo_renut_resolve_skip): the targets this draw can write.
  for (u32 i = 0; i < targets.color_count && i < key.color_count; ++i)
    if ((key.color_mask >> (4 * i)) & 0xF)
      ++targets.colors[i]->writes, targets.colors[i]->write_seq = ++g_edram_write_seq, NoteWriteSeq(targets.colors[i]);
  if (targets.depth) {
    const u32 dc = key.depth_control;
    const bool depth_writes = (dc & 2) && (dc & 4);
    const bool stencil_writes = StencilWrites(dc, key.stencil_ref_mask);  // port 345
    if (depth_writes || stencil_writes)
      ++targets.depth->writes;
    if (dc & 1)
      targets.depth->stencil_used = true;  // banjo-nx (2026-10-19, banjo_deko3d_depth_handover)
  }
  // ME2 (2026-10-28, me2_renut_repeat_draws): what a repeat of this draw keeps bound.
  if (repeat_on && chain.seq && !call.instances && !export_count && !call.tessellation && call.primitive != kPointList &&
      fetch_mask == 0 && !geometry.per_instance && repeat_fetch_ok &&
      banjo::renut_gpu::FurShellEvery() <= 1 && banjo::renut_gpu::PortraitFurShellEvery() <= 1 &&
      g_bound.generation == s.list_generation && g_bound.pipeline == pipeline) {
    RepeatDraw &r = g_repeat;
    r.valid = true;
    r.seq = chain.seq;
    r.device = device_state;
    r.vs = vs;
    r.shader_strides = shader_strides;
    r.declaration = declaration;
    r.generation = s.list_generation;
    r.surface_epoch = SurfaceEpochLocked();
    r.framebuffer_epoch = FramebufferEpochLocked();
    r.texture_epoch = g_texture_epoch;
    r.depth_epoch = g_depth_epoch;
    r.texture_frame = TextureFrameLocked();
    r.pipeline = pipeline;
    r.framebuffer = g_bound.framebuffer;
    r.primitive = call.primitive;
    r.first_vertex = geometry.first_vertex;
    r.profile_label = gpu_profile::Timed() ? DrawProfileLabel(call, targets, ps, key) : 0;
    r.targets = targets;
    r.color_writes = 0;
    for (u32 i = 0; i < targets.color_count && i < key.color_count; ++i)
      if ((key.color_mask >> (4 * i)) & 0xF)
        r.color_writes |= 1u << i;
    const u32 dc = key.depth_control;
    r.depth_writes = ((dc & 2) && (dc & 4)) || StencilWrites(dc, key.stencil_ref_mask);  // port 345
    r.stencil_used = (dc & 1) != 0;
    r.depth_only = depth_only_draw;
  }
  Video::NoteDrawLocked();  // banjo-nx (2026-10-19, banjo_deko3d_kick_submit): the open list's draws
  if (geometry.indexed)
    SetIndexBuffer(cmd, geometry.index_view);
  // ME2 (2026-10-27, me2_occlusion_queries): a guest occlusion query open around this draw.
  const uint32_t occlusion = g_occlusion_before_draw ? g_occlusion_before_draw(cmd) : UINT32_MAX;
  if (geometry.indexed) {
    // banjo-nx: instanced for a tessellation grid (banjo_gpu_tess_grid); 1 for every other indexed draw.
    cmd->drawIndexedInstanced(geometry.index_count, geometry.instance_count, 0, 0, 0);
  } else {
    cmd->drawInstanced(geometry.vertex_count, geometry.instance_count, 0, 0);
  }
  if (occlusion != UINT32_MAX)
    g_occlusion_after_draw(cmd, occlusion);
  if (export_count) {
    FinishMemExportLocked(s, exports, export_count, export_offsets);
    g_bound.framebuffer = nullptr;  // the copies end any render pass
  }
#if defined(PLUME_DEKO3D)
  // ME2 (me2_renut_draw_fastpath): what a chain draw with only new geometry keeps from this one.
  if (fastpath_on && chain.seq && !call.tessellation && call.primitive != kPointList && !export_count &&
      fetch_mask == 0 && !call.instance_buffer && pushed && g_bound.generation == s.list_generation && g_bound.pipeline == pipeline &&
      g_bound.framebuffer && g_bound.layout && g_bound.viewport_set && g_bound.shared_words_set &&
      g_bound.pushed_shared_valid && !(targets.depth && targets.depth->handed)) {
    DrawFastPathState &f = g_fastpath;
    f.seq = chain.seq;
    f.surface_epoch = SurfaceEpochLocked();
    f.framebuffer_epoch = FramebufferEpochLocked();
    f.texture_epoch = g_texture_epoch;
    f.depth_epoch = g_depth_epoch;
    f.texture_frame = TextureFrameLocked();
    f.shared_pushes = g_shared_pushes;
    f.primitive = call.primitive;
    f.per_instance = geometry.per_instance;
    f.instanced = call.instances != 0;
    f.vs = vs;
    f.ps = ps;
    f.ps_hash = draw_ps_hash;
    f.vs_used = vs_used;
    f.ps_used = ps_used;
    f.declaration = declaration;
    f.shader_strides = shader_strides;
    f.targets = targets;
    f.key = key;
    f.pipeline = pipeline;
    f.framebuffer = g_bound.framebuffer;
    f.sc = sc;
    f.profile_label = gpu_profile::Timed() ? DrawProfileLabel(call, targets, ps, key) : 0;
    f.color_writes = 0;
    for (u32 i = 0; i < targets.color_count && i < key.color_count; ++i)
      if ((key.color_mask >> (4 * i)) & 0xF)
        f.color_writes |= 1u << i;
    const u32 dc = key.depth_control;
    f.depth_writes = ((dc & 2) && (dc & 4)) || StencilWrites(dc, key.stencil_ref_mask);  // port 345
    f.stencil_used = (dc & 1) != 0;
    f.depth_only = depth_only_draw;
    std::memcpy(f.head_bytes, device_state + kFastHeadFirst, kFastHeadCount);
    std::memcpy(f.decl_bytes, device_state + kFastDeclFirst, kFastDeclCount);
    std::memcpy(f.tail_bytes, device_state + kFastTailFirst, kFastTailCount);
    fp_guard.armed = false;
  }
#endif
  return true;
}


uint32_t (*g_occlusion_before_draw)(plume::RenderCommandList *cmd) = nullptr;
void (*g_occlusion_after_draw)(plume::RenderCommandList *cmd, uint32_t query) = nullptr;
bool (*g_occlusion_kick_wanted)() = nullptr;  // ME3 (2026-12-14)
std::atomic<uint64_t> g_repeat_draws{0};
bool (*g_defer_draws)() = nullptr;
void (*g_defer_push)(std::function<void(bool draw, u32 retarget_depth_va)> replay, u32 depth_va) = nullptr;
void (*g_before_depth_resolve)(u32 depth_va) = nullptr;
void (*g_frame_end)() = nullptr;
bool (*g_delta_raw_ab_off)() = nullptr;  // me2-nx-deko (2026-11-06): me2_ab_cycle "delta_raw" (queued.cpp WatchRawOn)
bool (*g_color_handover_ab_off)() = nullptr;  // me2-nx-deko (2026-11-06): me2_ab_cycle "color_handover"

namespace detail {

void ReleaseCacheCopiesLocked(uint32_t slot) {
  g_copy_pool.ReleaseSlot(slot);
}

void CompleteMemExportsLocked(uint32_t slot) {
  SlotExports &exports = g_exports[slot];
  if (exports.pending.empty())
    return;
  auto &s = State();
  plume::RenderBuffer *readback = s.memexport_readback[slot].get();
  if (const auto *data = readback ? static_cast<const u8 *>(readback->map()) : nullptr) {
    for (const PendingExport &p : exports.pending) {
      if (u8 *guest = GuestPhysicalPtr<u8>(p.base)) {
        std::memcpy(guest, data + p.offset, p.size);
        // ME2 (2026-10-28): the store cards (tools/store_cards.py, rex/system/xmemory.h) are on, as in mk9-nx: a
        // memexport result written into guest memory marks its pages as a guest store would.
        rex::memory::MarkStoreCardsAt(StoreCards(), 0xA0000000u + (p.base & 0x1FFFFFFFu), p.size);
      }
    }
    readback->unmap();
  }
  exports.pending.clear();
  exports.used = 0;
  RebuildExportGranules();
  // banjo-nx (2026-10-17): guest memory changed under the draws: cached copies are proven again
  // (banjo_renut_exact_streams), as after a kick.
  ++g_flush_serial;
}

} // namespace detail

void ForgetVertexDeclarationLocked(u32 declaration_va) {
  if (declaration_va == g_last_declaration_va) {
    g_last_declaration_va = 0;
    g_last_declaration = nullptr;
  }
}

void AdvanceStreamCacheFrameLocked() {
  banjo::renut_gpu::ResolveTraceFrameStart();
  // banjo-nx (2026-10-19): banjo_renut_store_cards_verify's diagnostics, every 10 s.
  if (banjo::renut_gpu::StoreCardsVerifyOn()) {
    static auto last = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    if (now - last >= std::chrono::seconds(10)) {
      last = now;
      uint64_t host[3] = {};
#if !defined(__SWITCH__)
      for (int i = 0; i < 3; ++i)
        host[i] = RexStoreCardsHostBytes(i);
#endif
      // Written cards in each view's part of the table (0: written): A, C, E (512 MB each) and 7F (16 MB).
      uint32_t zero[4] = {};
      if (const u8 *cards = StoreCards()) {
        for (u32 i = 0; i < 0x20000u; ++i) {
          zero[0] += cards[0xA0000u + i] == 0;
          zero[1] += cards[0xC0000u + i] == 0;
          zero[2] += cards[0xE0000u + i] == 0;
        }
        for (u32 i = 0; i < 0x1000u; ++i)
          zero[3] += cards[0x7F000u + i] == 0;
      }
      std::string samples = fmt::format(" (written cards now: A {} C {} E {} 7F {} of 131072/131072/131072/4096)",
                                        zero[0], zero[1], zero[2], zero[3]);
      for (uint32_t i = 0; i < g_card_sample_count; ++i)
        samples += fmt::format(" {:05X}{}{}{}{}", g_card_samples[i] & 0xFFFFFFF, (g_card_samples[i] >> 28) & 1 ? "a" : "",
                               (g_card_samples[i] >> 29) & 1 ? "c" : "", (g_card_samples[i] >> 30) & 1 ? "e" : "",
                               (g_card_samples[i] >> 31) & 1 ? "f" : "");
      RGPU_INFO("[cards] 10 s: {} pages read, {} found written (view A {}, C {}, E {}, 7F {}); {} copies written only "
                "through the page before; {} hashed after a written page with their bytes unchanged; host writers "
                "marked {:.1f} MB of the physical views and {:.1f} MB elsewhere in {} calls; {} checks of memory outside the "
                "physical views; first pages:{}",
                g_card_diag[0], g_card_diag[1], g_card_diag[2], g_card_diag[3], g_card_diag[4], g_card_diag[5],
                g_card_diag[6], g_card_diag[7], double(host[0]) / double(1u << 20), double(host[1]) / double(1u << 20),
                host[2], g_card_diag[8], samples);
      std::fill(std::begin(g_card_diag), std::end(g_card_diag), 0);
      g_card_sample_count = 0;
    }
  }
  g_trace_draws = 0;
  // Copies whose guest bytes changed (ContentVerifier), unless made again
  // since they were checked.
  static std::vector<decltype(g_stream_verifier)::Check> stale;
  g_stream_verifier.Flush();
  g_stream_verifier.TakeStale(stale);
  for (const auto &check : stale) {
    auto it = g_stream_cache.find(check.key);
    if (it == g_stream_cache.end())
      continue;
    CachedStream &c = it->second;
    if (!c.copy || c.hash != check.hash)
      continue;
    DropCachedCopy(c);
    c.stable = 0;
    c.checked_frame = UINT64_MAX;
    c.dynamic = ++c.drops >= kMaxCacheDrops;
    banjo::renut_gpu::CountLateStale(1);  // banjo-nx: drawn from its old copy until now
  }
  stale.clear();

  static std::vector<decltype(g_index_verifier)::Check> stale_indices;
  g_index_verifier.Flush();
  g_index_verifier.TakeStale(stale_indices);
  for (const auto &check : stale_indices) {
    auto it = g_index_cache.find(check.key);
    if (it == g_index_cache.end())
      continue;
    CachedIndices &c = it->second;
    if (!c.copy || c.hash != check.hash)
      continue;
    DropCachedIndices(c);
    c.stable = 0;
    c.checked_frame = UINT64_MAX;  // hashed again by TrackIndices
    c.dynamic = ++c.drops >= kMaxCacheDrops;
    banjo::renut_gpu::CountLateStale(1);  // banjo-nx: drawn from its old copy until now
  }
  stale_indices.clear();

  if (++g_stream_cache_frame % 60)
    return;
  // The memos may hold entries about to go.
  g_stream_memo.Clear();
  g_index_memo.Clear();
  // banjo-nx: banjo_renut_memory_policy's idle time (Renut's kStreamCacheIdleFrames without it).
  uint64_t idle_frames = banjo::renut_gpu::StreamCacheIdleFrames(kStreamCacheIdleFrames);
  // 2026-11-21 (Switch: 263,000 stream cache entries after 90 s in the world, +2,800 a
  // second): the policy's idle time is seconds counted as frames at 30 fps, so at 5-8 fps an entry lived 4-6 times
  // longer. The frames of the idle time at the frame rate measured since the last sweep (60 frames ago), never more
  // than at 30 fps.
  {
    static auto last_sweep = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(now - last_sweep).count();
    last_sweep = now;
    if (seconds > 0.0) {
      const double fps = 60.0 / seconds;
      if (fps < 30.0)
        idle_frames = std::max<uint64_t>(60, uint64_t(double(idle_frames) * fps / 30.0));
    }
  }
  std::erase_if(g_stream_cache, [idle_frames](auto &entry) {
    if (g_stream_cache_frame - entry.second.last_used < idle_frames)
      return false;
    DropCachedCopy(entry.second);
    return true;
  });
  std::erase_if(g_index_cache, [idle_frames](auto &entry) {
    if (g_stream_cache_frame - entry.second.last_used < idle_frames)
      return false;
    DropCachedIndices(entry.second);
    return true;
  });
}

StreamCacheMemory StreamCacheMemoryLocked() {
  StreamCacheMemory usage;
  usage.pool_bytes = g_copy_pool.Bytes();
  usage.cached_bytes = g_stream_cache_bytes;
  usage.streams = g_stream_cache.size();
  usage.index_ranges = g_index_cache.size();
  return usage;
}

namespace {

// Clears on explicit targets (framebuffer bound as for a draw). A color clear
// reaches the targets over the same EDRAM in other host formats too
// (ColorAliasesLocked): on the console the clear writes the memory, whatever
// format a surface reads it as. N&B's paint shop clears its glow buffer
// through the 8-bit view of that EDRAM, then adds the glow particles through a
// 16-bit float view; the float target kept the frames before, and the glow
// piled up into drips.
// me2-nx-deko (2026-11-06): 'profile_label' = the caller's GPU profile kind, held through BindTargets; the copies onto
// the other formats' views go to "clears: other-format views of the EDRAM".
void ClearTargets(const Targets &t, u32 flags, const plume::RenderRect &rect, const float color[4],
                  float depth, u32 stencil, uint32_t profile_label) {
  if (banjo::renut_gpu::ResolveTraceOn()) {
    RGPU_INFO("[trace] clear {:X} rect ({},{})-({},{}) of {}x{} depth {} stencil {} colour ({}, {}, {}, {}) target {:08X}",
              flags, rect.left, rect.top, rect.right, rect.bottom, t.width, t.height, depth, stencil, color[0],
              color[1], color[2], color[3], t.color_count ? t.colors[0]->guest_va : 0);
  }
  if (rect.right <= rect.left || rect.bottom <= rect.top)
    return;
  // ME3 (2026-12-12, ultimate base port 465, rr6-nx's renut_clear_split_small_depth): a depth target smaller than the
  // colour target (Ridge Racer 6 clears its 1440x800 buffer, flags 0x3F, with the 1280x720 depth bound): a framebuffer
  // cannot be larger than an attachment, and Vulkan lost the device. Cleared one target at a time: the same pixels.
  static const bool split_small_depth = REXCVAR_GET(me3_renut_clear_split_small_depth);
  if (split_small_depth && t.depth && t.color_count &&
      (t.depth->width < t.width || t.depth->height < t.height)) {
    Targets colors = t;
    colors.depth = nullptr;
    if (flags & 0xF)
      ClearTargets(colors, flags & 0xF, rect, color, depth, stencil, profile_label);
    if (flags & 0x30) {
      Targets d;
      d.depth = t.depth;
      d.width = t.depth->width;
      d.height = t.depth->height;
      d.scale = t.depth->scale;
      d.guest_width = d3d::SurfaceWidth(t.depth->size_word);
      d.guest_height = d3d::SurfaceHeight(t.depth->size_word);
      const plume::RenderRect depth_rect(
          std::min(rect.left, int32_t(d.width)), std::min(rect.top, int32_t(d.height)),
          std::min(rect.right, int32_t(d.width)), std::min(rect.bottom, int32_t(d.height)));
      ClearTargets(d, flags & 0x30, depth_rect, color, depth, stencil, profile_label);
    }
    static uint32_t said = 0;
    if (said++ < 4)
      RGPU_INFO("[clear] {}x{} colour with a {}x{} depth cleared one target at a time "
                "(me3_renut_clear_split_small_depth)", t.width, t.height, t.depth->width, t.depth->height);
    return;
  }
  // banjo-nx (2026-10-19, banjo_deko3d_depth_handover): before the target is bound for the clear.
  if (t.depth && t.depth->handed)
    DepthHandOverBeforeBindLocked(t.depth, &rect, flags);
  if (t.depth && (flags & 0x20))
    t.depth->stencil_used = true;
  // me2-nx-deko (2026-11-06, me2_renut_color_handover): before BindTargets, which would draw the copies.
  for (uint32_t i = 0; i < t.color_count; ++i) {
    HostSurface *c = t.colors[i];
    if (c && c->handed)
      ColorHandOverBeforeBindLocked(c, (flags & (1u << i)) && rect.left <= 0 && rect.top <= 0 &&
                                           rect.right >= int32_t(c->width) && rect.bottom >= int32_t(c->height));
  }
  {
    const ProfileHold hold(profile_label);
    if (!BindTargets(t))
      return;
  }
  plume::RenderCommandList *cmd = State().command_list;
  const plume::RenderRect host_rect = ScaleRect(rect, t.scale);
  const plume::RenderColor clear_color(color[0], color[1], color[2], color[3]);
  // banjo-nx (2026-10-19, render-thread proposal 20): scratch vectors kept between clears (render thread only).
  static std::vector<HostSurface *> aliases;
  static std::vector<HostSurface *> found;
  aliases.clear();
  const uint64_t clear_seq = ++g_edram_write_seq;
  // ME2 (2026-11-12, sa2_renut_clear_repeat, backported from the Dunwall port / sa2-nx / naruto-nx 7509546): a whole
  // clear of a target that holds exactly that clear already (its last whole clear had the same values, and neither a
  // write nor a new image since: writes and generation as that clear left them) is not sent; everything else about it is
  // as before. Draws and clears are what count a target's writes; a hand-over or a rebuild changes its generation. Also
  // no later write of its EDRAM through another view (an alias's write order newer than the target's, which
  // SyncEdramAliasLocked copies in at a draw), and not while its image is handed over.
  const bool repeat_on = ClearRepeatOn();
  const auto whole = [&](const HostSurface *s) {
    return rect.left <= 0 && rect.top <= 0 && rect.right >= int32_t(s->width) && rect.bottom >= int32_t(s->height);
  };
  for (uint32_t i = 0; i < t.color_count; ++i) {
    if (!(flags & (1u << i)))
      continue;
    HostSurface *c = t.colors[i];
    ColorAliasesLocked(c, found);
    bool repeat = repeat_on && !c->handed && whole(c) && c->clear_known && c->clear_generation == c->generation &&
                  c->clear_writes == c->writes && c->clear_write_seq == c->write_seq &&
                  std::memcmp(c->clear_color, color, sizeof(c->clear_color)) == 0;
    for (HostSurface *alias : found)
      if (alias->write_seq > c->write_seq)
        repeat = false;
    ++c->writes;  // banjo-nx (banjo_renut_resolve_skip)
    c->write_seq = clear_seq;  // me2-nx-deko: the clear writes the memory of every view over it
    NoteWriteSeq(c);
    if (repeat)
      CountRepeatedClear();
    else
      cmd->clearColor(i, clear_color, &host_rect, 1);
    c->clear_known = whole(c);
    c->clear_generation = c->generation;
    c->clear_writes = c->writes;
    c->clear_write_seq = c->write_seq;
    std::memcpy(c->clear_color, color, sizeof(c->clear_color));
    for (HostSurface *alias : found) {
      if (std::find(aliases.begin(), aliases.end(), alias) == aliases.end() &&
          std::find(t.colors, t.colors + t.color_count, alias) == t.colors + t.color_count)
        aliases.push_back(alias);
    }
  }
  if (t.depth && (flags & 0x30)) {
    HostSurface *d = t.depth;
    const bool zc = (flags & 0x10) != 0, sc = (flags & 0x20) != 0;
    const bool same = whole(d) && d->clear_generation == d->generation && d->clear_writes == d->writes;
    const bool repeat = repeat_on && !d->handed && same &&
                        (!zc || (d->clear_depth_known && std::memcmp(&d->clear_depth, &depth, sizeof(depth)) == 0)) &&
                        (!sc || (d->clear_stencil_known && d->clear_stencil == (stencil & 0xFF)));
    ++d->writes;  // banjo-nx (banjo_renut_resolve_skip)
    if (repeat)
      CountRepeatedClear();
    else
      cmd->clearDepthStencil(zc, sc, depth, stencil & 0xFF, &host_rect, 1);
    // sa2_renut_clear_repeat: what the target holds now; a part it did not clear keeps what was known of it only while
    // the image and its writes are the ones that knowledge was of.
    if (!whole(d)) {
      d->clear_depth_known = d->clear_stencil_known = false;
    } else {
      if (!same)
        d->clear_depth_known = d->clear_stencil_known = false;
      if (zc) {
        d->clear_depth_known = true;
        d->clear_depth = depth;
      }
      if (sc) {
        d->clear_stencil_known = true;
        d->clear_stencil = stencil & 0xFF;
      }
    }
    d->clear_generation = d->generation;
    d->clear_writes = d->writes;
  }
  static const uint32_t kAliasLabel = gpu_profile::Label("clears: other-format views of the EDRAM");
  const ProfileHold alias_hold(kAliasLabel);
  for (HostSurface *alias : aliases) {
    Targets a;
    a.colors[a.color_count++] = alias;
    a.width = alias->width;
    a.height = alias->height;
    a.scale = alias->scale;
    const plume::RenderRect alias_rect(
        std::min(rect.left, int32_t(alias->width)), std::min(rect.top, int32_t(alias->height)),
        std::min(rect.right, int32_t(alias->width)), std::min(rect.bottom, int32_t(alias->height)));
    if (alias_rect.right <= alias_rect.left || alias_rect.bottom <= alias_rect.top || !BindTargets(a))
      continue;
    const plume::RenderRect alias_host = ScaleRect(alias_rect, a.scale);
    ++alias->writes;  // banjo-nx (banjo_renut_resolve_skip)
    alias->write_seq = clear_seq;
    NoteWriteSeq(alias);
    alias->clear_known = false;  // sa2_renut_clear_repeat: not followed through aliases
    cmd->clearColor(0, clear_color, &alias_host, 1);
  }
}

// Depth resolve (shaders/host/depth_resolve.hlsli): 'src' of the depth target
// to ('dest_x', 'dest_y') of the destination and of its guest words, in guest
// pixels (the destination is of the surface's scale).
bool ResolveDepth(HostSurface *surface, HostTexture *dest, const ClearRect &src, i32 dest_x,
                  i32 dest_y, bool words = true) {
  const RenderScale scale = surface->scale;
  auto &s = State();
  const uint32_t variant = surface->samples != plume::RenderSampleCount::COUNT_1 ? 1 : 0;
  const uint32_t source_slot = SurfaceSampleSlotLocked(surface);
  if (!s.depth_resolve_float_pipeline[variant])
    words = true;  // banjo-nx (banjo_renut_depth_words_lazy): no depth-only pipeline
  if (source_slot == kInvalidDescriptor || !dest->depth_framebuffer ||
      !s.depth_resolve_pipeline[variant]) {
    return false;
  }
  plume::RenderCommandList *cmd = s.command_list;
  static const uint32_t kProfileLabel = gpu_profile::Label("depth resolves");
  gpu_profile::Mark(s, kProfileLabel);
  TransitionSurfaceLocked(surface, plume::RenderTextureLayout::SHADER_READ);
  TransitionTextureLocked(dest, plume::RenderTextureLayout::COLOR_WRITE);
  TransitionTextureLocked(dest->words.get(), plume::RenderTextureLayout::COLOR_WRITE);
  cmd->setFramebuffer(dest->depth_framebuffer.get());
  // Pixel coordinates are destination texels.
  cmd->setViewports(plume::RenderViewport(0.0f, 0.0f, float(dest->alloc_width),
                                          float(dest->alloc_height)));
  cmd->setScissors(ScaleRect(plume::RenderRect(dest_x, dest_y, dest_x + (src.x2 - src.x1),
                                               dest_y + (src.y2 - src.y1)),
                             surface->scale));
  cmd->setGraphicsPipelineLayout(s.utility_layout.get());
  cmd->setPipeline(words ? s.depth_resolve_pipeline[variant].get() : s.depth_resolve_float_pipeline[variant].get());
  cmd->setGraphicsDescriptorSet(s.texture_set.get(), 0);
  cmd->setGraphicsDescriptorSet(s.sampler_set.get(), 1);
  cmd->setGraphicsDescriptorSet(s.texture_set.get(), 2);  // banjo-nx: the stencil view, read as uint
  UtilityPush push{};
  push.scale[0] = push.scale[1] = 1.0f;
  push.translate[0] = float(scale.Coord(src.x1) - scale.Coord(dest_x));
  push.translate[1] = float(scale.Coord(src.y1) - scale.Coord(dest_y));
  push.texture_index = source_slot;
  push.sampler_index = kPointClampSamplerSlot;
  // banjo-nx (2026-10-18, banjo_renut_depth_words_stencil): the stencil in the words' low byte (depth_resolve.hlsli),
  // which N&B's depth of field reads to keep the characters sharp. The resolve reads no sampler: the index is the
  // stencil view's slot.
  if (banjo::renut_gpu::DepthWordsStencilOn() && words) {
    if (const uint32_t stencil_slot = SurfaceStencilSlotLocked(surface); stencil_slot != kInvalidDescriptor) {
      push.sampler_index = stencil_slot;
      push.param1 = 1.0f;
    }
  }
  // D3DFMT_D24FS8 (GPU texture format 24_8_FLOAT) stores 20e4 float depth.
  push.param0 = GpuTextureFormat(surface->format_word & 0x3F) == GpuTextureFormat::Fmt24_8_Float
                    ? 1.0f
                    : 0.0f;
  // me2-nx-deko (2026-10-25, me2_renut_depth_resolve_average): bit 1, a multisampled source's mean depth.
  if (surface->samples != plume::RenderSampleCount::COUNT_1 && REXCVAR_GET(me2_renut_depth_resolve_average))
    push.param0 += float(2u | (u32(surface->samples) << 2));
  cmd->setGraphicsPushConstants(0, &push, 0, sizeof(push));
  cmd->drawInstanced(3, 1, 0, 0);
  TransitionTextureLocked(dest, plume::RenderTextureLayout::SHADER_READ);

  // The draw path binds its own layout, pipeline, targets and viewport again.
  g_bound.framebuffer = nullptr;
  g_bound.pipeline = nullptr;
  g_bound.layout = false;
  g_bound.viewport_set = false;
  return true;
}

// ---------------------------------------------------------------------------
// Depth hand-over (banjo-nx, 2026-10-19, banjo_deko3d_depth_handover)
// ---------------------------------------------------------------------------
// A depth resolve of a whole single-sampled depth target into a destination of its size, without the words
// (banjo_renut_depth_words_lazy), is not drawn: the destination's content stays in the target's image (handed_from,
// with the generation and writes it had), and a bind of the destination samples that image through a depth view with
// the destination's component mapping. The float the resolve writes is the depth it loads (depth_resolve.hlsli), so the
// shaders read the same values. Before the target is bound again (a draw or a clear: BindTargets), or goes, the
// resolve is drawn after all (MaterialiseLocked), from the image still unchanged; so is it for a draw that has the
// target as its own depth target. A clear of the target's whole depth (and its stencil, or of a target whose stencil
// nothing uses) instead gives the image to the destination (held) and the destination's previous one, or a new one,
// to the target, which the clear then fills. The shadow maps are resolved once a frame, sampled by the scene and
// cleared whole at the start of the next frame's shadow pass: they are never copied.

std::vector<HostTexture *> g_handed;  // destinations whose content is a target's current image

void UnhandLocked(HostTexture &d) {
  if (!d.handed_from)
    return;
  if (d.handed_from->handed)
    --d.handed_from->handed;
  d.handed_from = nullptr;
  std::erase(g_handed, &d);
}

// Draws the resolve left out into the destination's own targets, from where its content is.
bool MaterialiseLocked(HostTexture &d, bool words) {
  if (d.color_handover)
    return ColorMaterialiseLocked(d, 3);  // me2-nx-deko (2026-11-06): the target goes (DepthHandOverBeforeRetireLocked)
  ++g_texture_epoch;
  const ClearRect src{d.last_src[0], d.last_src[1], d.last_src[2], d.last_src[3]};
  if (HostSurface *source = d.handed_from) {
    const bool same = source->texture && source->generation == d.handed_generation &&
                      source->writes == d.handed_writes;
    UnhandLocked(d);
    if (same && ResolveDepth(source, &d, src, d.last_dest_x, d.last_dest_y, words)) {
      d.words_current = words;
      banjo::renut_gpu::CountHandOver(3);
      return true;
    }
    banjo::renut_gpu::CountHandOver(5);
    return false;
  }
  if (!d.held || !d.held_current)
    return false;
  d.held_current = false;
  // The taken image as the target it was taken from, for ResolveDepth.
  HostSurface image;
  image.width = d.width;
  image.height = d.height;
  image.scale = d.scale;
  image.depth = true;
  image.format = d.held->format;
  image.samples = d.held->samples;
  image.format_word = d.held->format_word;
  SwapDepthImageLocked(image, *d.held);
  const bool ok = ResolveDepth(&image, &d, src, d.last_dest_x, d.last_dest_y, words);
  SwapDepthImageLocked(image, *d.held);
  if (ok) {
    d.words_current = words;
    banjo::renut_gpu::CountHandOver(3);
    banjo::renut_gpu::CountHandOver(4);
  } else {
    banjo::renut_gpu::CountHandOver(5);
  }
  return ok;
}

// A resolve into 'd' left in the target's image when it can be (true). Otherwise (false, the resolve is drawn) a
// destination still holding other content gets it first when the resolve does not cover it.
bool HandOverResolveLocked(HostSurface *s, HostTexture *d, const ClearRect &src, i32 dest_x, i32 dest_y,
                           bool words) {
  const bool whole = src.x1 == 0 && src.y1 == 0 && src.x2 == int32_t(s->width) && src.y2 == int32_t(s->height) &&
                     dest_x == 0 && dest_y == 0;
  const bool can = IsDeko3D() && banjo::renut_gpu::DepthHandOverOn() && !words && whole && s->texture &&
                   s->samples == plume::RenderSampleCount::COUNT_1 && d->width == s->width &&
                   d->height == s->height && d->scale == s->scale && d->alloc_width == s->scale.Size(s->width) &&
                   d->alloc_height == s->scale.Size(s->height) && d->dimension == TextureDimension::Tex2D &&
                   !d->stacked && d->extra_levels == 0 && d->mip_levels == 1;
  if (!can) {
    if (d->handed_from || d->held_current) {
      const bool covers = dest_x == 0 && dest_y == 0 && src.x2 - src.x1 >= int32_t(d->width) &&
                          src.y2 - src.y1 >= int32_t(d->height);
      if (covers) {
        UnhandLocked(*d);
        d->held_current = false;
      } else {
        MaterialiseLocked(*d, false);
      }
    }
    return false;
  }
  UnhandLocked(*d);  // what it held is overwritten
  d->held_current = false;
  d->handed_from = s;
  d->handed_generation = s->generation;
  d->handed_writes = s->writes;
  ++s->handed;
  g_handed.push_back(d);
  ++g_texture_epoch;
  banjo::renut_gpu::CountHandOver(0);
  return true;
}

// The destination takes the target's image; the target takes the destination's previous one (or a new one).
bool TakeImageLocked(HostTexture &d, HostSurface &s) {
  if (d.held && (d.held->host_width != s.scale.Size(s.width) || d.held->host_height != s.scale.Size(s.height) ||
                 d.held->format != s.format || d.held->samples != s.samples)) {
    RetireDepthImageLocked(*d.held);
    d.held.reset();
  }
  if (!d.held) {
    auto image = std::make_shared<DepthImage>();
    if (!MakeDepthImageLocked(s, *image))
      return false;
    d.held = std::move(image);
  }
  UnhandLocked(d);
  SwapDepthImageLocked(s, *d.held);
  d.held_current = true;
  ++g_texture_epoch;
  banjo::renut_gpu::CountHandOver(2);
  return true;
}

void DepthHandOverBeforeBindLocked(HostSurface *surface, const plume::RenderRect *clear_rect, u32 clear_flags) {
  if (!surface || !surface->handed)
    return;
  bool take = clear_rect && (clear_flags & 0x10) && ((clear_flags & 0x20) || !surface->stencil_used) &&
              clear_rect->left <= 0 && clear_rect->top <= 0 && clear_rect->right >= int32_t(surface->width) &&
              clear_rect->bottom >= int32_t(surface->height);
  std::vector<HostTexture *> holders;
  for (HostTexture *d : g_handed)
    if (d->handed_from == surface)
      holders.push_back(d);
  // The last resolve's destination takes the image; any other is drawn.
  // Port 279 (sa2-nx 2026-11-24, its 1.0.8; the user there: the characters' shadows missing or not updating on the
  // console): the others are drawn FIRST, from the image as their resolves read it, and only then does the last one
  // take it. The taker used to go first: taking swaps the target's image (and with it its generation) for the
  // destination's old one, so every other destination's materialise found the target changed and lost its resolve,
  // keeping an old frame's content. The same pixels as the resolves drawn; the taker takes no copy.
  HostTexture *taker = nullptr;
  if (take) {
    for (size_t i = holders.size(); i-- > 0;) {
      if (surface->generation == holders[i]->handed_generation && surface->writes == holders[i]->handed_writes) {
        taker = holders[i];
        break;
      }
    }
  }
  for (HostTexture *d : holders)
    if (d != taker)
      MaterialiseLocked(*d, false);
  if (taker && !TakeImageLocked(*taker, *surface))
    MaterialiseLocked(*taker, false);
}

// banjo-nx (2026-10-18, banjo_deko3d_draw_resolves): a single-sampled colour resolve drawn into the destination
// (shaders/host/resolve_copy_ps.hlsl) rather than copied. deko3d copies images on the copy engine, which plume_deko3d
// fences with a full barrier before and after (the 3D engine idle for the whole copy); a draw is ordered by the usual
// fragment barriers and overlaps the work around it. Same format both sides, 2D level 0, slice 0: every texel is written
// back bit for bit. 'rect' is the source rect and (host_x, host_y) its place in the destination, in host pixels.
bool DrawResolveCopy(HostSurface *surface, HostTexture *dest, const plume::RenderRect &rect, uint32_t host_x,
                     uint32_t host_y, float exponent_scale = 1.0f) {
  auto &s = State();
  if (!s.resolve_copy_ps || !dest->texture || !dest->render_target || dest->host_format != surface->format ||
      dest->dimension != TextureDimension::Tex2D || dest->stacked)
    return false;
  switch (surface->format) {  // formats a texel load gives back exactly when written as a colour
  case plume::RenderFormat::R8G8B8A8_UNORM:
  case plume::RenderFormat::B8G8R8A8_UNORM:
  case plume::RenderFormat::R16G16B16A16_UNORM:
  case plume::RenderFormat::R16G16B16A16_FLOAT:
  case plume::RenderFormat::R16G16_UNORM:
  case plume::RenderFormat::R8G8_UNORM:
  case plume::RenderFormat::R8_UNORM:
  case plume::RenderFormat::R16_UNORM:
  case plume::RenderFormat::R16_FLOAT:
  case plume::RenderFormat::R16G16_FLOAT:
  case plume::RenderFormat::R32_FLOAT:
  case plume::RenderFormat::R32G32_FLOAT:
  case plume::RenderFormat::R32G32B32A32_FLOAT:
    break;
  default:
    return false;
  }
  const uint32_t source_slot = SurfaceSampleSlotLocked(surface);
  if (source_slot == kInvalidDescriptor)
    return false;
  auto &pipeline = s.resolve_copy_pipelines[uint32_t(surface->format)];
  if (!pipeline) {
    plume::RenderGraphicsPipelineDesc desc;
    desc.pipelineLayout = s.utility_layout.get();
    desc.vertexShader = s.present_vs.get();
    desc.pixelShader = s.resolve_copy_ps.get();
    desc.primitiveTopology = plume::RenderPrimitiveTopology::TRIANGLE_LIST;
    desc.cullMode = plume::RenderCullMode::NONE;
    desc.renderTargetCount = 1;
    desc.renderTargetFormat[0] = surface->format;
    desc.renderTargetBlend[0] = plume::RenderBlendDesc::Copy();
    desc.depthTargetFormat = plume::RenderFormat::UNKNOWN;
    pipeline = s.device->createGraphicsPipeline(desc);
    if (!pipeline)
      return false;
    pipeline->setName("renut resolve copy");
  }
  if (!dest->copy_framebuffer) {
    const plume::RenderTexture *targets[] = {dest->texture.get()};
    dest->copy_framebuffer = s.device->createFramebuffer(plume::RenderFramebufferDesc(targets, 1));
    if (!dest->copy_framebuffer)
      return false;
  }
  plume::RenderCommandList *cmd = s.command_list;
  if (exponent_scale != 1.0f) {
    static const uint32_t kBiasLabel = gpu_profile::Label("resolves: fused exponent bias");
    gpu_profile::Mark(s, kBiasLabel);
  }
  TransitionSurfaceLocked(surface, plume::RenderTextureLayout::SHADER_READ);
  TransitionTextureLocked(dest, plume::RenderTextureLayout::COLOR_WRITE);
  cmd->setFramebuffer(dest->copy_framebuffer.get());
  cmd->setViewports(plume::RenderViewport(0.0f, 0.0f, float(dest->alloc_width), float(dest->alloc_height)));
  cmd->setScissors(plume::RenderRect(int32_t(host_x), int32_t(host_y), int32_t(host_x) + (rect.right - rect.left),
                                     int32_t(host_y) + (rect.bottom - rect.top)));
  cmd->setGraphicsPipelineLayout(s.utility_layout.get());
  cmd->setPipeline(pipeline.get());
  cmd->setGraphicsDescriptorSet(s.texture_set.get(), 0);
  cmd->setGraphicsDescriptorSet(s.sampler_set.get(), 1);
  UtilityPush push{};
  push.scale[0] = push.scale[1] = 1.0f;
  push.translate[0] = float(rect.left - int32_t(host_x));
  push.translate[1] = float(rect.top - int32_t(host_y));
  push.texture_index = source_slot;
  push.sampler_index = kPointClampSamplerSlot;
  push.param0 = exponent_scale;
  cmd->setGraphicsPushConstants(0, &push, 0, sizeof(push));
  cmd->drawInstanced(3, 1, 0, 0);
  banjo::renut_gpu::CountDrawnResolve();
  // The draw path binds its own layout, pipeline, targets and viewport again.
  g_bound.framebuffer = nullptr;
  g_bound.pipeline = nullptr;
  g_bound.layout = false;
  g_bound.viewport_set = false;
  return true;
}

// me2-nx-deko (2026-10-25, me2_renut_msaa4x_downsample): the Xbox 360's Direct3D downsamples by resolving a 4x view
// of a single-sample surface's EDRAM (a 4x pixel is a 2x2 quad of it, so the resolve averages each quad). ME2 makes its
// half-size scene for the depth of field that way (640x360 4x over the 1280x720 7e3 scene). Renut keeps the 4x view as a
// host target of its own nothing draws to: the resolve gave zeros, and the menu's out-of-focus background came out
// black. A 4x view no draw wrote since the single-sample one did is resolved from that one, 2x2 averaged.
bool ResolveFromMsaa4xBackingLocked(HostSurface *surface, HostTexture *dest, const plume::RenderRect &rect,
                                    uint32_t host_x, uint32_t host_y) {
  auto &s = State();
  if (!REXCVAR_GET(me2_renut_msaa4x_downsample) || !s.resolve_copy_ps || !dest->texture || !dest->render_target ||
      dest->dimension != TextureDimension::Tex2D || dest->stacked)
    return false;
  HostSurface *backing = Msaa4xBackingLocked(surface);
  if (!backing || backing->write_seq <= surface->write_seq || backing->format != dest->host_format)
    return false;
  SyncEdramAliasLocked(backing);
  const uint32_t source_slot = SurfaceSampleSlotLocked(backing);
  if (source_slot == kInvalidDescriptor)
    return false;
  static const uint32_t kProfileLabel = gpu_profile::Label("resolves: 4x downsample");  // me2-nx-deko (2026-10-28)
  gpu_profile::Mark(s, kProfileLabel);
  auto &pipeline = s.resolve_copy_pipelines[uint32_t(dest->host_format)];
  if (!pipeline) {
    plume::RenderGraphicsPipelineDesc desc;
    desc.pipelineLayout = s.utility_layout.get();
    desc.vertexShader = s.present_vs.get();
    desc.pixelShader = s.resolve_copy_ps.get();
    desc.primitiveTopology = plume::RenderPrimitiveTopology::TRIANGLE_LIST;
    desc.cullMode = plume::RenderCullMode::NONE;
    desc.renderTargetCount = 1;
    desc.renderTargetFormat[0] = dest->host_format;
    desc.renderTargetBlend[0] = plume::RenderBlendDesc::Copy();
    desc.depthTargetFormat = plume::RenderFormat::UNKNOWN;
    pipeline = s.device->createGraphicsPipeline(desc);
    if (!pipeline)
      return false;
    pipeline->setName("renut resolve copy");
  }
  if (!dest->copy_framebuffer) {
    const plume::RenderTexture *targets[] = {dest->texture.get()};
    dest->copy_framebuffer = s.device->createFramebuffer(plume::RenderFramebufferDesc(targets, 1));
    if (!dest->copy_framebuffer)
      return false;
  }
  plume::RenderCommandList *cmd = s.command_list;
  TransitionSurfaceLocked(backing, plume::RenderTextureLayout::SHADER_READ);
  TransitionTextureLocked(dest, plume::RenderTextureLayout::COLOR_WRITE);
  cmd->setFramebuffer(dest->copy_framebuffer.get());
  cmd->setViewports(plume::RenderViewport(0.0f, 0.0f, float(dest->alloc_width), float(dest->alloc_height)));
  cmd->setScissors(plume::RenderRect(int32_t(host_x), int32_t(host_y), int32_t(host_x) + (rect.right - rect.left),
                                     int32_t(host_y) + (rect.bottom - rect.top)));
  cmd->setGraphicsPipelineLayout(s.utility_layout.get());
  cmd->setPipeline(pipeline.get());
  cmd->setGraphicsDescriptorSet(s.texture_set.get(), 0);
  cmd->setGraphicsDescriptorSet(s.sampler_set.get(), 1);
  UtilityPush push{};
  push.scale[0] = push.scale[1] = 1.0f;
  push.translate[0] = float(rect.left - int32_t(host_x));
  push.translate[1] = float(rect.top - int32_t(host_y));
  push.texture_index = source_slot;
  push.sampler_index = kPointClampSamplerSlot;
  push.param1 = 3.0f;  // resolve_copy_ps: the 2x2 quad of the single-sample view
  cmd->setGraphicsPushConstants(0, &push, 0, sizeof(push));
  cmd->drawInstanced(3, 1, 0, 0);
  static uint32_t logged = 0;
  if (logged++ < 4)
    RGPU_INFO("[me2] resolve of 4x view {:08X} ({}x{}) taken from the single-sample view {:08X} ({}x{}), 2x2 averaged",
              surface->guest_va, surface->width, surface->height, backing->guest_va, backing->width, backing->height);
  g_bound.framebuffer = nullptr;
  g_bound.pipeline = nullptr;
  g_bound.layout = false;
  g_bound.viewport_set = false;
  return true;
}

plume::RenderRect ClampRect(const ClearRect *rect, uint32_t width, uint32_t height) {
  if (!rect)
    return plume::RenderRect(0, 0, int32_t(width), int32_t(height));
  const int32_t x1 = std::clamp(rect->x1, 0, int32_t(width));
  const int32_t y1 = std::clamp(rect->y1, 0, int32_t(height));
  const int32_t x2 = std::clamp(rect->x2, x1, int32_t(width));
  const int32_t y2 = std::clamp(rect->y2, y1, int32_t(height));
  return plume::RenderRect(x1, y1, x2, y2);
}

} // namespace

void ClearStateLocked(const u8 *device_state, u32 flags, const ClearRect *rect,
                      const float color[4], float depth, u32 stencil) {
  ForgetRepeatLocked();  // ME2 (me2_renut_repeat_draws)
  auto &s = State();
  if (!Video::EnsureCommandListLocked())
    return;
  SyncBound(s);
  UiPendingFlushLocked();  // me2-nx-deko (me2_renut_ui_tonemap_low): the final pass's targets from here on
  const GuestDevice device(device_state);
  if (!device.valid())
    return;
  Targets targets;
  if (!GatherTargets(device, targets))
    return;

  // D3D clamps clears to the viewport (CDevice viewport floats at 0x3168).
  ClearRect r = rect ? *rect : ClearRect{0, 0, int32_t(targets.width), int32_t(targets.height)};
  float vx = device.F32(0x3168), vy = device.F32(0x316C);
  float vw = device.F32(0x3170), vh = device.F32(0x3174);
  // ME2 (2026-11-12, backported from the Dunwall port, RenderDoc 2513 / 2622 there: characters' shadows came and went
  // with the camera): UE3 draws up to three characters' shadows into regions of one depth target, clearing each region
  // (Clear without rects: the viewport) before drawing it. The CDevice floats read above are N&B's offset (0x3168), which
  // ME2's layout does not promise (0x2E30..0x3387 are 8 bytes later there) and XDK 21076 does not hold either. The
  // viewport registers (PA_CL_VPORT_*, as ComputeViewport reads them) are the viewport whatever the XDK; the window
  // scissor bounds the GPU's clear as well. The device floats stay the fallback when the registers hold no viewport.
  // "[clear] viewport from the registers" logs where the two differ.
  {
    const d3d::Device &dev = device.dev();
    const u32 vte = dev.m_ControlPacket.VteControl;
    const d3d::ValuesPacket &vp = dev.m_ValuesPacket;
    const float xs = std::fabs(float(vp.VportXScale)), ys = std::fabs(float(vp.VportYScale));
    if ((vte & 0x0F) == 0x0F && xs >= 0.5f && ys >= 0.5f) {
      const float rx = float(vp.VportXOffset) - xs, ry = float(vp.VportYOffset) - ys;
      static uint32_t logged = 0;
      if (logged < 8 && (std::fabs(rx - vx) > 0.5f || std::fabs(2.0f * xs - vw) > 0.5f)) {
        ++logged;
        RGPU_INFO("[clear] viewport from the registers {},{} {}x{} (device floats {},{} {}x{}), target {}x{}", rx, ry,
                  2.0f * xs, 2.0f * ys, vx, vy, vw, vh, targets.guest_width, targets.guest_height);
      }
      vx = rx;
      vy = ry;
      vw = 2.0f * xs;
      vh = 2.0f * ys;
    }
    const u32 tl = dev.m_WindowPacket.WindowScissorTL, br = dev.m_WindowPacket.WindowScissorBR;
    const int32_t sx1 = int32_t(tl & 0x7FFF), sy1 = int32_t((tl >> 16) & 0x7FFF);
    const int32_t sx2 = int32_t(br & 0x7FFF), sy2 = int32_t((br >> 16) & 0x7FFF);
    // Not for a target grown for tiling (the scissor is then the tile-sized surface's, see ComputeViewport).
    if (targets.width <= targets.guest_width && targets.height <= targets.guest_height && sx2 > sx1 && sy2 > sy1 &&
        (sx1 || sy1 || sx2 < int32_t(targets.guest_width) || sy2 < int32_t(targets.guest_height))) {
      r.x1 = std::max(r.x1, sx1);
      r.y1 = std::max(r.y1, sy1);
      r.x2 = std::min(r.x2, sx2);
      r.y2 = std::min(r.y2, sy2);
    }
  }
  if (vw > 0.0f && vh > 0.0f) {
    int32_t vx2 = int32_t(vx + vw), vy2 = int32_t(vy + vh);
    // A target grown for tiling: D3D bounds the viewport by the tile-sized
    // surface, which covers the whole target across the tiles (as for the
    // scissor in ComputeViewport).
    if (targets.width > targets.guest_width && vx2 >= int32_t(targets.guest_width))
      vx2 = int32_t(targets.width);
    if (targets.height > targets.guest_height && vy2 >= int32_t(targets.guest_height))
      vy2 = int32_t(targets.height);
    r.x1 = std::max(r.x1, int32_t(vx));
    r.y1 = std::max(r.y1, int32_t(vy));
    r.x2 = std::min(r.x2, vx2);
    r.y2 = std::min(r.y2, vy2);
  }
  const plume::RenderRect clear_rect = ClampRect(&r, targets.width, targets.height);
  if (clear_rect.right <= clear_rect.left || clear_rect.bottom <= clear_rect.top)
    return;
  // me2-nx-deko (2026-10-28, GPU profile): clears had no kind and went to whatever was marked before (often "resolves").
  static const uint32_t kProfileLabel = gpu_profile::Label("clears");
  gpu_profile::Mark(s, kProfileLabel);
  ClearTargets(targets, flags, clear_rect, color, depth, stencil, kProfileLabel);
}

// banjo-nx (2026-10-19, banjo_renut_depth_words_lazy): a destination's first resolves write the words either way.
constexpr uint32_t kDepthWordsProbe = 300;

void EnsureDepthWordsLocked(HostTexture &dest) {
  if (!banjo::renut_gpu::DepthWordsLazyOn())
    return;
  dest.words_wanted = true;
  if (dest.words_current)
    return;
  // banjo-nx (2026-10-19, banjo_deko3d_depth_handover): left in a target's image: drawn now, with the words.
  if (dest.handed_from || dest.held_current) {
    banjo::renut_gpu::CountLazyWords(MaterialiseLocked(dest, true) ? 1 : 2);
    return;
  }
  HostSurface *surface = SurfaceByGenerationLocked(dest.last_source_generation);
  if (surface && surface->writes == dest.last_source_writes) {
    const ClearRect src{dest.last_src[0], dest.last_src[1], dest.last_src[2], dest.last_src[3]};
    if (ResolveDepth(surface, &dest, src, dest.last_dest_x, dest.last_dest_y, true)) {
      dest.words_current = true;
      banjo::renut_gpu::CountLazyWords(1);
      return;
    }
  }
  // The source has changed since: these words are older ones. From now on this destination writes them each time.
  banjo::renut_gpu::CountLazyWords(2);
}

// banjo-nx (2026-10-19, banjo_deko3d_depth_handover): see "Depth hand-over".
uint32_t DepthHandOverSlotLocked(HostTexture &d, const plume::RenderComponentMapping &mapping, BindEffects *fx) {
  if (d.color_handover)
    return ColorHandOverSlotLocked(d, mapping, fx);  // me2-nx-deko (2026-11-06, me2_renut_color_handover)
  if (HostSurface *source = d.handed_from) {
    if (!source->texture || source->generation != d.handed_generation || source->writes != d.handed_writes) {
      UnhandLocked(d);
      banjo::renut_gpu::CountHandOver(5);
      return UINT32_MAX;
    }
    // Not the image of a target of the draw: its resolve is drawn after all.
    if (g_handover_targets && g_handover_targets->depth == source) {
      MaterialiseLocked(d, false);
      return UINT32_MAX;
    }
    const uint32_t slot =
        DepthImageViewSlotLocked(source->texture.get(), source->format, source->handover_views, mapping);
    if (slot == kInvalidDescriptor) {
      MaterialiseLocked(d, false);
      return UINT32_MAX;
    }
    TransitionSurfaceLocked(source, plume::RenderTextureLayout::SHADER_READ);
    if (fx)
      fx->handover_surface = source;
    banjo::renut_gpu::CountHandOver(1);
    return slot;
  }
  if (!d.held || !d.held_current)
    return UINT32_MAX;
  DepthImage &image = *d.held;
  const uint32_t slot = DepthImageViewSlotLocked(image.texture.get(), image.format, image.views, mapping);
  if (slot == kInvalidDescriptor) {
    MaterialiseLocked(d, false);
    return UINT32_MAX;
  }
  TransitionDepthImageLocked(image, plume::RenderTextureLayout::SHADER_READ);
  if (fx)
    fx->handover_image = &image;
  banjo::renut_gpu::CountHandOver(1);
  return slot;
}

void DepthHandOverForgetLocked(HostTexture &d) {
  UnhandLocked(d);
  d.held_current = false;
  if (d.held) {
    RetireDepthImageLocked(*d.held);
    d.held.reset();
  }
}

void DepthHandOverBeforeRetireLocked(HostSurface *surface) {
  if (!surface || !surface->handed)
    return;
  const bool list = Video::EnsureCommandListLocked();
  std::vector<HostTexture *> holders;
  for (HostTexture *d : g_handed)
    if (d->handed_from == surface)
      holders.push_back(d);
  for (HostTexture *d : holders) {
    if (list) {
      MaterialiseLocked(*d, false);
    } else {
      UnhandLocked(*d);
      banjo::renut_gpu::CountHandOver(5);
    }
  }
}

// Colour hand-over (me2-nx-deko, 2026-11-06, me2_renut_color_handover)
// ---------------------------------------------------------------------------
// The depth hand-over's scheme for colour resolves. A resolve of a whole single-sample colour target into a texture of
// the target's size and format (level 0 of a single-level 2D texture, no exponent bias, no reinterpreting view) is not
// drawn: the destination's content stays in the target's image (handed_from, with the generation and writes it had),
// and a bind of the destination samples that image through a view with the destination's component mapping. Before the
// target is bound again (a draw, a clear, an alias sync: BindTargets), goes, or is a target of a draw that samples the
// destination, the copy is drawn after all (ColorMaterialiseLocked) from the image still unchanged - the cost of the
// resolve, only later. A whole clear of the target instead gives the image to the destination ('held') and the
// destination's previous one (or a new one) to the target, which the clear then fills: on the Xbox 360 the resolve and
// the clear both happen in EDRAM, here neither copies anything. Code that reads a destination's own texture
// (the final pass's FXAA / upscale) materialises it first (HandOverMaterialiseLocked).

namespace {

struct ColorHandOverStats {
  uint64_t considered = 0;                    // colour resolves that fit their destination
  uint64_t handed = 0, handed_bytes = 0;      // left in the target's image
  uint64_t taken = 0, taken_bytes = 0;        // ... and given to the destination at a whole clear: copies saved
  uint64_t drawn[5] = {}, drawn_bytes = 0;    // drawn after all: 0 target written, 1 sampled by a draw into the target,
                                              // 2 partial resolve into the destination, 3 target gone, 4 read directly
  uint64_t lost = 0;                          // the target changed unseen: the destination kept stale content
  uint64_t skip[8] = {}, skip_bytes[8] = {};  // not handed: 0 off, 1 multisampled, 2 part of the target or of the
                                              // texture, 3 size or scale, 4 format or view, 5 levels / dimension /
                                              // not a render target, 6 exponent bias, 7 4x view of a 1x backing
};
ColorHandOverStats g_chs;

uint64_t HostBytes(const HostTexture &d) {
  return uint64_t(d.alloc_width) * d.alloc_height * plume::RenderFormatSize(d.host_format);
}

bool ColorHandOverOn() {
  static const bool on = REXCVAR_GET(me2_renut_color_handover);
  return on && !(g_color_handover_ab_off && g_color_handover_ab_off());
}

void ColorHandOverReportLocked() {
  static auto last = std::chrono::steady_clock::now();
  static uint64_t last_frame = TextureFrameLocked();
  const auto now = std::chrono::steady_clock::now();
  if (now - last < std::chrono::seconds(10))
    return;
  const double secs = std::chrono::duration<double>(now - last).count();
  const uint64_t frames = std::max<uint64_t>(1, TextureFrameLocked() - last_frame);
  last = now;
  last_frame = TextureFrameLocked();
  static const bool on = REXCVAR_GET(me2_renut_color_handover);
  if (!on && !g_chs.considered)
    return;
  const auto mb = [frames](uint64_t bytes) { return double(bytes) / double(frames) / 1e6; };
  const uint64_t drawn = g_chs.drawn[0] + g_chs.drawn[1] + g_chs.drawn[2] + g_chs.drawn[3] + g_chs.drawn[4];
  RGPU_INFO("[color-handover] {:.0f} s, {} frames: {:.1f} colour resolves a frame; handed {:.1f}/f ({:.2f} MB/f); COPIES "
            "SAVED at a whole clear {:.1f}/f ({:.2f} MB/f); drawn after all {:.1f}/f ({:.2f} MB/f: target written {}, "
            "sampled while a target {}, partial resolve over it {}, target gone {}, read directly {}); lost {}; not "
            "handed (count, MB/f): off {} {:.2f}, MSAA {} {:.2f}, part {} {:.2f}, size {} {:.2f}, format {} {:.2f}, "
            "levels {} {:.2f}, bias {} {:.2f}, 4x {} {:.2f}",
            secs, frames, double(g_chs.considered) / double(frames), double(g_chs.handed) / double(frames),
            mb(g_chs.handed_bytes), double(g_chs.taken) / double(frames), mb(g_chs.taken_bytes),
            double(drawn) / double(frames), mb(g_chs.drawn_bytes), g_chs.drawn[0], g_chs.drawn[1], g_chs.drawn[2],
            g_chs.drawn[3], g_chs.drawn[4], g_chs.lost, g_chs.skip[0], mb(g_chs.skip_bytes[0]), g_chs.skip[1],
            mb(g_chs.skip_bytes[1]), g_chs.skip[2], mb(g_chs.skip_bytes[2]), g_chs.skip[3], mb(g_chs.skip_bytes[3]),
            g_chs.skip[4], mb(g_chs.skip_bytes[4]), g_chs.skip[5], mb(g_chs.skip_bytes[5]), g_chs.skip[6],
            mb(g_chs.skip_bytes[6]), g_chs.skip[7], mb(g_chs.skip_bytes[7]));
  g_chs = ColorHandOverStats{};
}

// The copy a resolve left out: the whole of 'from' (a target, or a held image as one) into d's own texture.
bool ColorCopyLocked(HostSurface *from, HostTexture &d) {
  const plume::RenderRect rect(0, 0, int32_t(d.alloc_width), int32_t(d.alloc_height));
  bool ok = DrawResolveCopy(from, &d, rect, 0, 0);
  if (!ok) {
    plume::RenderCommandList *cmd = State().command_list;
    if (!cmd || !from->texture || !d.texture)
      return false;
    TransitionSurfaceLocked(from, plume::RenderTextureLayout::COPY_SOURCE);
    TransitionTextureLocked(&d, plume::RenderTextureLayout::COPY_DEST);
    const plume::RenderBox box(0, 0, rect.right, rect.bottom);
    cmd->copyTextureRegion(plume::RenderTextureCopyLocation::Subresource(d.texture.get(), 0, 0),
                           plume::RenderTextureCopyLocation::Subresource(from->texture.get()), 0, 0, 0, &box);
    ok = true;
  }
  TransitionTextureLocked(&d, plume::RenderTextureLayout::SHADER_READ);
  return ok;
}

// The destination takes the target's image; the target takes the destination's previous one (or a new one).
bool ColorTakeImageLocked(HostTexture &d, HostSurface &s) {
  if (d.held && (d.held->host_width != s.scale.Size(s.width) || d.held->host_height != s.scale.Size(s.height) ||
                 d.held->format != s.format || d.held->samples != s.samples)) {
    RetireDepthImageLocked(*d.held);
    d.held.reset();
  }
  if (!d.held) {
    auto image = std::make_shared<DepthImage>();
    if (!MakeDepthImageLocked(s, *image))
      return false;
    d.held = std::move(image);
  }
  UnhandLocked(d);
  SwapDepthImageLocked(s, *d.held);
  d.held_current = true;
  ++g_texture_epoch;
  ++g_chs.taken;
  g_chs.taken_bytes += HostBytes(d);
  return true;
}

// Whether the resolve was left in the target's image (true); otherwise (false) the caller draws it, and a destination
// still holding other content gets it first when the resolve does not cover it.
bool ColorHandOverResolveLocked(HostSurface *surface, HostTexture *dest, const ClearRect &src, i32 dest_x, i32 dest_y,
                                u32 dest_level, u32 slice, u32 z, int32_t bias) {
  ColorHandOverReportLocked();
  ++g_chs.considered;
  const bool whole = src.x1 == 0 && src.y1 == 0 && src.x2 == int32_t(surface->width) &&
                     src.y2 == int32_t(surface->height) && dest_x == 0 && dest_y == 0 && dest_level == 0 &&
                     slice == 0 && z == 0;
  int reason = -1;
  if (!ColorHandOverOn())
    reason = 0;
  else if (surface->samples != plume::RenderSampleCount::COUNT_1)
    reason = 1;
  else if (!whole)
    reason = 2;
  else if (dest->width != surface->width || dest->height != surface->height || !(dest->scale == surface->scale) ||
           dest->alloc_width != surface->scale.Size(surface->width) ||
           dest->alloc_height != surface->scale.Size(surface->height))
    reason = 3;
  else if (dest->host_format != surface->format || dest->view_desc.format != surface->format || dest->words)
    reason = 4;
  else if (dest->dimension != TextureDimension::Tex2D || dest->stacked || dest->extra_levels || dest->mip_levels != 1 ||
           !dest->render_target || !dest->texture || !surface->texture)
    reason = 5;
  else if (bias)
    reason = 6;
  else if (Msaa4xBackingLocked(surface))
    reason = 7;
  if (reason >= 0) {
    ++g_chs.skip[reason];
    g_chs.skip_bytes[reason] += HostBytes(*dest);
    if (dest->handed_from || dest->held_current) {
      const bool covers = dest_x == 0 && dest_y == 0 && dest_level == 0 && slice == 0 && z == 0 &&
                          src.x2 - src.x1 >= int32_t(dest->width) && src.y2 - src.y1 >= int32_t(dest->height);
      if (covers) {
        UnhandLocked(*dest);
        dest->held_current = false;
        ++g_texture_epoch;
      } else {
        ColorMaterialiseLocked(*dest, 2);
      }
    }
    return false;
  }
  UnhandLocked(*dest);  // what it held is overwritten
  dest->held_current = false;
  dest->color_handover = true;
  dest->handed_from = surface;
  dest->handed_generation = surface->generation;
  dest->handed_writes = surface->writes;
  ++surface->handed;
  g_handed.push_back(dest);
  ++g_texture_epoch;
  ++g_chs.handed;
  g_chs.handed_bytes += HostBytes(*dest);
  return true;
}

bool ColorMaterialiseLocked(HostTexture &d, int reason) {
  ++g_texture_epoch;
  bool ok = false;
  if (HostSurface *source = d.handed_from) {
    const bool same = source->texture && source->generation == d.handed_generation &&
                      source->writes == d.handed_writes;
    UnhandLocked(d);
    ok = same && ColorCopyLocked(source, d);
  } else if (d.held && d.held_current) {
    d.held_current = false;
    // The held image as the target it was taken from, for the copy.
    HostSurface image;
    image.width = d.width;
    image.height = d.height;
    image.scale = d.scale;
    image.format = d.held->format;
    image.samples = d.held->samples;
    image.format_word = d.held->format_word;
    SwapDepthImageLocked(image, *d.held);
    ok = ColorCopyLocked(&image, d);
    SwapDepthImageLocked(image, *d.held);
  } else {
    return false;
  }
  if (ok) {
    ++g_chs.drawn[std::clamp(reason, 0, 4)];
    g_chs.drawn_bytes += HostBytes(d);
  } else {
    ++g_chs.lost;
  }
  return ok;
}

void ColorHandOverBeforeBindLocked(HostSurface *surface, bool take) {
  if (!surface || !surface->handed)
    return;
  std::vector<HostTexture *> holders;
  for (HostTexture *d : g_handed)
    if (d->handed_from == surface)
      holders.push_back(d);
  // The last resolve's destination takes the image at a whole clear; any other is drawn.
  // Port 279 (sa2-nx 2026-11-24, its 1.0.8; the user there: the characters' shadows missing or not updating on the
  // console): the others are drawn FIRST, from the image as their resolves read it, and only then does the last one
  // take it. The taker used to go first: taking swaps the target's image (and with it its generation) for the
  // destination's old one, so every other destination's materialise found the target changed and lost its resolve,
  // keeping an old frame's content. The same pixels as the resolves drawn; the taker takes no copy.
  HostTexture *taker = nullptr;
  if (take) {
    for (size_t i = holders.size(); i-- > 0;) {
      if (surface->generation == holders[i]->handed_generation && surface->writes == holders[i]->handed_writes) {
        taker = holders[i];
        break;
      }
    }
  }
  for (HostTexture *d : holders)
    if (d != taker)
      ColorMaterialiseLocked(*d, 0);
  if (taker && !ColorTakeImageLocked(*taker, *surface))
    ColorMaterialiseLocked(*taker, 0);
}

uint32_t ColorHandOverSlotLocked(HostTexture &d, const plume::RenderComponentMapping &mapping, BindEffects *fx) {
  if (HostSurface *source = d.handed_from) {
    if (!source->texture || source->generation != d.handed_generation || source->writes != d.handed_writes) {
      UnhandLocked(d);
      ++g_chs.lost;
      ++g_texture_epoch;
      return UINT32_MAX;
    }
    // Not the image of a target of the draw: the copy is drawn after all.
    if (SurfaceIsDrawTarget(source, g_handover_targets)) {
      ColorMaterialiseLocked(d, 1);
      return UINT32_MAX;
    }
    const uint32_t slot =
        DepthImageViewSlotLocked(source->texture.get(), source->format, source->handover_views, mapping);
    if (slot == kInvalidDescriptor) {
      ColorMaterialiseLocked(d, 4);
      return UINT32_MAX;
    }
    TransitionSurfaceLocked(source, plume::RenderTextureLayout::SHADER_READ);
    if (fx)
      fx->handover_surface = source;
    return slot;
  }
  if (!d.held || !d.held_current)
    return UINT32_MAX;
  DepthImage &image = *d.held;
  const uint32_t slot = DepthImageViewSlotLocked(image.texture.get(), image.format, image.views, mapping);
  if (slot == kInvalidDescriptor) {
    ColorMaterialiseLocked(d, 4);
    return UINT32_MAX;
  }
  TransitionDepthImageLocked(image, plume::RenderTextureLayout::SHADER_READ);
  if (fx)
    fx->handover_image = &image;
  return slot;
}

}  // namespace

void HandOverMaterialiseLocked(HostTexture &d) {
  if (!d.handed_from && !d.held_current)
    return;
  if (d.color_handover)
    ColorMaterialiseLocked(d, 4);
  else
    MaterialiseLocked(d, false);
}

// banjo-nx (2026-10-19, banjo_renut_resolve_skip): what a resolve wrote into its destination: the source surface (its
// identity, rebuilds and writes), the rectangle and the place. Never 0.
static uint64_t ResolveSignature(const HostSurface *surface, const ClearRect &src, i32 dest_x, i32 dest_y,
                                 u32 level, u32 slice, int32_t exponent_bias = 0) {
  uint64_t h = 0xcbf29ce484222325ull;
  auto mix = [&h](uint64_t v) {
    h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    h *= 0x100000001b3ull;
  };
  mix(uint64_t(uintptr_t(surface)));
  mix(surface->generation);
  mix(surface->writes);
  mix(surface->format_word);
  mix(uint64_t(uint32_t(src.x1)) | uint64_t(uint32_t(src.y1)) << 32);
  mix(uint64_t(uint32_t(src.x2)) | uint64_t(uint32_t(src.y2)) << 32);
  mix(uint64_t(uint32_t(dest_x)) | uint64_t(uint32_t(dest_y)) << 32);
  mix(uint64_t(level) | uint64_t(slice) << 32);
  // The same unchanged source resolved with another bias has different pixels.
  if (exponent_bias)
    mix(uint32_t(exponent_bias));
  return h ? h : 1;
}


// ME2 (2026-10-28, me2_occlusion_umbra_cpu): see draw.h OcclusionDepthGrid.
bool g_occlusion_depth_on = false;
uint32_t g_occlusion_grid_w = 128, g_occlusion_grid_h = 72;
uint32_t g_occlusion_capture_resolve = 1;
namespace {
struct OcclusionDepthSlot {
  std::unique_ptr<plume::RenderBuffer> output, readback;
  std::unique_ptr<plume::RenderDescriptorSet> set;
  bool pending = false;
  uint64_t frame = 0;
  float view_projection[16] = {};
};
OcclusionDepthSlot g_occlusion_depth_slots[kFramesInFlight];
float g_occlusion_vp[16] = {};
uint64_t g_occlusion_vp_frame = 0;
uint32_t g_occlusion_resolves_in_frame = 0;  // full-size depth resolves since the frame's view was noted
std::mutex g_occlusion_depth_publish;
std::shared_ptr<const OcclusionDepthGrid> g_occlusion_depth_latest;
std::atomic<uint64_t> g_occlusion_depth_captures{0};

void OcclusionDepthCaptureLocked(HostSurface *surface) {
  auto &s = State();
  if (!g_occlusion_depth_on || !s.occlusion_depth_pipeline || !g_occlusion_vp_frame ||
      surface->samples != plume::RenderSampleCount::COUNT_1)
    return;
  // ME2 (2026-10-28 21:0x): only the frame's N-th full-size depth resolve (0 = each, the last kept). The first comes
  // right after UE3's depth prepass: static occluders only, no characters (the player's own depth, which turns with
  // the camera, broke the reprojection in the middle of the screen).
  ++g_occlusion_resolves_in_frame;
  if (g_occlusion_capture_resolve && g_occlusion_resolves_in_frame != g_occlusion_capture_resolve)
    return;
  OcclusionDepthSlot &slot = g_occlusion_depth_slots[s.frame];
  static const uint32_t kOcclusionGridW = g_occlusion_grid_w, kOcclusionGridH = g_occlusion_grid_h;
  static const uint64_t kBytes = uint64_t(kOcclusionGridW) * kOcclusionGridH * 8;
  if (!slot.output) {
    slot.output = s.device->createBuffer(plume::RenderBufferDesc::DefaultBuffer(kBytes, StorageBufferFlags()));
    slot.readback = s.device->createBuffer(plume::RenderBufferDesc::ReadbackBuffer(kBytes));
    slot.set = detail::CreateTargetReadbackSet(s);
    if (!slot.output || !slot.readback || !slot.set) {
      slot.output.reset();
      return;
    }
    slot.set->setBuffer(0, slot.output.get());
  }
  const uint32_t source_slot = SurfaceSampleSlotLocked(surface);
  if (source_slot == kInvalidDescriptor)
    return;
  static const uint32_t kProfileLabel = gpu_profile::Label("occlusion depth grid");
  gpu_profile::Mark(s, kProfileLabel);
  plume::RenderCommandList *cmd = s.command_list;
  g_bound.framebuffer = nullptr;
  TransitionSurfaceLocked(surface, plume::RenderTextureLayout::SHADER_READ);
  const plume::RenderBufferBarrier write(slot.output.get(), plume::RenderBufferAccess::WRITE);
  cmd->barriers(plume::RenderBarrierStage::COMPUTE, &write, 1, nullptr, 0);
  cmd->setComputePipelineLayout(s.target_readback_layout.get());
  cmd->setPipeline(s.occlusion_depth_pipeline.get());
  cmd->setComputeDescriptorSet(s.texture_set.get(), 0);
  cmd->setComputeDescriptorSet(slot.set.get(), 1);
  TargetReadbackPush push{};
  push.texture_index = source_slot;
  push.width = kOcclusionGridW;
  push.height = kOcclusionGridH;
  push.scale_numerator = surface->scale.Size(surface->width);     // the source's host size (occlusion_depth_cs)
  push.scale_denominator = surface->scale.Size(surface->height);
  cmd->setComputePushConstants(0, &push, 0, sizeof(push));
  cmd->dispatch((kOcclusionGridW + 7) / 8, (kOcclusionGridH + 7) / 8, 1);
  cmd->barriers(plume::RenderBarrierStage::COPY,
                plume::RenderBufferBarrier(slot.output.get(), plume::RenderBufferAccess::READ));
  cmd->copyBufferRegion(plume::RenderBufferReference(slot.readback.get()),
                        plume::RenderBufferReference(slot.output.get()), kBytes);
  g_bound.pipeline = nullptr;
  g_bound.layout = false;
  g_bound.viewport_set = false;
  slot.pending = true;
  slot.frame = g_occlusion_vp_frame;
  std::memcpy(slot.view_projection, g_occlusion_vp, sizeof(g_occlusion_vp));
  g_occlusion_depth_captures.fetch_add(1, std::memory_order_relaxed);
}
}  // namespace

void OcclusionDepthViewLocked(const float view_projection[16], uint64_t frame) {
  std::memcpy(g_occlusion_vp, view_projection, sizeof(g_occlusion_vp));
  g_occlusion_vp_frame = frame;
  g_occlusion_resolves_in_frame = 0;
}

void OcclusionDepthCollectLocked(uint32_t index) {
  OcclusionDepthSlot &slot = g_occlusion_depth_slots[index];
  if (!slot.pending)
    return;
  slot.pending = false;
  const auto *data = static_cast<const float *>(slot.readback->map());
  if (!data)
    return;
  static const uint32_t kOcclusionGridW = g_occlusion_grid_w, kOcclusionGridH = g_occlusion_grid_h;
  auto grid = std::make_shared<OcclusionDepthGrid>();
  grid->frame = slot.frame;
  grid->width = kOcclusionGridW;
  grid->height = kOcclusionGridH;
  std::memcpy(grid->view_projection, slot.view_projection, sizeof(grid->view_projection));
  grid->cells.assign(data, data + size_t(kOcclusionGridW) * kOcclusionGridH * 2);
  slot.readback->unmap();
  std::lock_guard<std::mutex> lock(g_occlusion_depth_publish);
  g_occlusion_depth_latest = std::move(grid);
}

std::shared_ptr<const OcclusionDepthGrid> OcclusionDepthLatest() {
  std::lock_guard<std::mutex> lock(g_occlusion_depth_publish);
  return g_occlusion_depth_latest;
}

uint64_t OcclusionDepthCaptures() { return g_occlusion_depth_captures.load(std::memory_order_relaxed); }

void ResolveStateLocked(const u8 *device_state, u32 flags, const ClearRect *source_rect,
                        u32 dest_texture_va, const d3d::TextureFetchConstant *dest_format,
                        i32 dest_x, i32 dest_y, u32 dest_level, u32 dest_slice,
                        const float clear_color[4], float clear_depth, u32 clear_stencil) {
  ForgetRepeatLocked();  // ME2 (me2_renut_repeat_draws)
  auto &s = State();
  static const uint32_t kProfileLabel = gpu_profile::Label("resolves");
  gpu_profile::Mark(s, kProfileLabel);
  // Pending memexport results stay on the GPU: a resolve writes host textures
  // only, and a clear reads no memory.
  if (!Video::EnsureCommandListLocked())
    return;
  // ME2 (2026-10-28, me2_occlusion_umbra_defer): Umbra's held-back query boxes are drawn into this depth target now,
  // before it is read (draw.h g_before_depth_resolve).
  if ((flags & 7) == 4 && g_before_depth_resolve) {
    const GuestDevice pre(device_state);
    if (pre.valid())
      g_before_depth_resolve(pre.U32(d3d::kDeviceOffsetDepthStencil));
    // ME3 (2026-12-13, ultimate port 619): the held-back boxes are draws, and a draw may end and submit the list
    // (fnv_deko3d_split_draws, me3_renut_split_frame_mb); the resolve records into an open one. A no-op otherwise.
    if (!Video::EnsureCommandListLocked())
      return;
  }
  SyncBound(s);
  UiPendingFlushLocked();  // me2-nx-deko (me2_renut_ui_tonemap_low): the final pass's targets from here on
  const GuestDevice device(device_state);
  if (!device.valid())
    return;

  const u32 source = flags & 7;
  const u32 source_va = source == 4 ? device.U32(d3d::kDeviceOffsetDepthStencil)
                                    : device.U32(d3d::kDeviceOffsetRenderTargets + source * 4);
  HostSurface *surface = GetHostSurfaceLocked(source_va);
  if (surface && !surface->depth)
    SyncEdramAliasLocked(surface);  // me2-nx-deko: content another format wrote over its EDRAM later
  gpu_profile::Mark(s, kProfileLabel);  // me2-nx-deko (2026-10-28): back from the helpers' own kinds
  if (banjo::renut_gpu::ResolveTraceOn() && surface) {
    const ClearRect r = source_rect ? *source_rect : ClearRect{0, 0, -1, -1};
    RGPU_INFO("[trace] resolve {} {:08X} ({}x{} fmt {} samples {}) -> texture {:08X} at ({},{}) level {} slice {}, "
              "rect ({},{})-({},{}), flags {:X} ({}{})",
              surface->depth ? "depth" : "colour", source_va, surface->width, surface->height, u32(surface->format),
              u32(surface->samples), dest_texture_va, dest_x, dest_y, dest_level, dest_slice, r.x1, r.y1, r.x2, r.y2,
              flags, (flags & 0x100) ? "clear colour after " : "", (flags & 0x200) ? "clear depth after" : "");
    // me2-nx-deko (the white frame): the EDRAM view the source names and the host target it got (its first surface).
    if (const auto *desc = GuestPtr<const d3d::SurfaceDesc>(source_va + sizeof(d3d::Resource)))
      RGPU_INFO("[trace]   source view: info {:08X} color_info {:08X} format {:08X} size {:08X} -> host target of "
                "{:08X} (scale {}, format {}, writes {})",
                u32(desc->SurfaceInfo), u32(desc->ColorInfo), u32(desc->Format), u32(desc->Size), surface->guest_va,
                u32(surface->scale.code), u32(surface->format), surface->writes);
  }
  plume::RenderCommandList *cmd = s.command_list;
  static uint32_t depth_logged = 0;

  // The source rect within the target and the destination level.
  auto fit = [&](const HostTexture *dest, ClearRect &src) {
    const uint32_t level_w = std::max(1u, dest->width >> dest_level);
    const uint32_t level_h = std::max(1u, dest->height >> dest_level);
    src = source_rect ? *source_rect : ClearRect{0, 0, int32_t(level_w), int32_t(level_h)};
    src.x1 = std::clamp(src.x1, 0, int32_t(surface->width));
    src.y1 = std::clamp(src.y1, 0, int32_t(surface->height));
    src.x2 = std::clamp(src.x2, src.x1, int32_t(surface->width));
    src.y2 = std::clamp(src.y2, src.y1, int32_t(surface->height));
    dest_x = std::clamp(dest_x, 0, int32_t(level_w));
    dest_y = std::clamp(dest_y, 0, int32_t(level_h));
    src.x2 = std::min(src.x2, src.x1 + int32_t(level_w) - dest_x);
    src.y2 = std::min(src.y2, src.y1 + int32_t(level_h) - dest_y);
    return src.x2 > src.x1 && src.y2 > src.y1;
  };

  if (surface && dest_texture_va) {
    if (surface->depth) {
      HostTexture *dest =
          dest_level == 0 && dest_slice == 0
              ? GetDepthResolveTextureLocked(dest_texture_va, surface->scale, dest_format)
              : nullptr;
      ClearRect src;
      if (!dest) {
        if (LogLimited(depth_logged, 2)) {
          RGPU_WARN("Depth resolve into {:08X} (level {}, slice {}) not done", dest_texture_va,
                    dest_level, dest_slice);
        }
      } else if (fit(dest, src)) {
        if (surface->width == 1280 && surface->height == 720) {
          g_diagnostic_scene_depth = dest_texture_va;
          OcclusionDepthCaptureLocked(surface);  // ME2 (me2_occlusion_umbra_cpu)
          gpu_profile::Mark(s, kProfileLabel);
        }
        // banjo-nx (2026-10-19, banjo_renut_resolve_skip): the same resolve of an unchanged source is in dest already.
        const uint64_t sig = ResolveSignature(surface, src, dest_x, dest_y, dest_level, dest_slice);
        // banjo-nx (2026-10-19, banjo_renut_depth_words_lazy): the words only where something reads them (or while
        // probing a new destination).
        const bool lazy = banjo::renut_gpu::DepthWordsLazyOn();
        const bool words = !lazy || dest->words_wanted || dest->words_probe < kDepthWordsProbe;
        if (banjo::renut_gpu::ResolveSkipOn() && dest->resolve_signature == sig) {
          banjo::renut_gpu::CountSkippedResolve(true);
        } else if (HandOverResolveLocked(surface, dest, src, dest_x, dest_y, words) ||
                   ResolveDepth(surface, dest, src, dest_x, dest_y, words)) {
          dest->resolve_signature = sig;
          dest->words_current = words;
          if (!dest->words_wanted && dest->words_probe < kDepthWordsProbe)
            ++dest->words_probe;
          if (!words)
            banjo::renut_gpu::CountLazyWords(0);
          dest->last_source_generation = surface->generation;
          dest->last_source_writes = surface->writes;
          dest->last_src[0] = src.x1;
          dest->last_src[1] = src.y1;
          dest->last_src[2] = src.x2;
          dest->last_src[3] = src.y2;
          dest->last_dest_x = dest_x;
          dest->last_dest_y = dest_y;
        } else {
          dest->resolve_signature = 0;
        }
      }
    } else if (HostTexture *dest = GetResolveTextureLocked(dest_texture_va, surface->format,
                                                           surface->scale, dest_format)) {
      ClearRect src;
      // A volume's slices are depth; stacked textures and cubes have layers.
      const bool volume = dest->dimension == TextureDimension::Tex3D && !dest->stacked;
      const uint32_t slice = volume ? 0 : dest_slice;
      const uint32_t z = volume ? dest_slice : 0;
      const bool fits = fit(dest, src);
      int32_t bias = REXCVAR_GET(me2_renut_resolve_exp_bias) ? ResolveExponentBias(flags) : 0;
      // ME2 (2026-11-14, me2_renut_fixed16_resolve_range): a 16_16 / 16_16_16_16 target (the only SNORM host targets)
      // resolves from its -32...32 range: 2^5 over the bias.
      if (REXCVAR_GET(me2_renut_fixed16_resolve_range) &&
          (surface->format == plume::RenderFormat::R16G16B16A16_SNORM ||
           surface->format == plume::RenderFormat::R16G16_SNORM)) {
        static uint32_t logged = 0;
        if (LogLimited(logged, 4))
          RGPU_INFO("[resolve-range] 16-bit fixed target resolved into {:08X}: exponent bias {} -> {}",
                    dest_texture_va, bias, bias + 5);
        bias += 5;
      }
      uint64_t sig = fits ? ResolveSignature(surface, src, dest_x, dest_y, dest_level, dest_slice, bias) : 0;
      // me2-nx-deko: a 4x view resolved from its single-sample backing changes with the backing's writes.
      if (const HostSurface *backing = Msaa4xBackingLocked(surface); fits && backing && REXCVAR_GET(me2_renut_msaa4x_downsample))
        sig = sig * 1099511628211ull ^ backing->write_seq;
      if (fits && banjo::renut_gpu::ResolveSkipOn() && dest->resolve_signature == sig) {
        // banjo-nx (2026-10-19, banjo_renut_resolve_skip): the same resolve of an unchanged source is in dest already.
        banjo::renut_gpu::CountSkippedResolve(false);
      } else if (fits && ColorHandOverResolveLocked(surface, dest, src, dest_x, dest_y, dest_level, slice, z, bias)) {
        // me2-nx-deko (2026-11-06, me2_renut_color_handover): the copy is left out (see "Colour hand-over").
        dest->resolve_signature = sig;
      } else if (fits) {
        dest->resolve_signature = sig;
        g_bound.framebuffer = nullptr;
        // The destination is of the surface's scale.
        plume::RenderRect rect =
            ScaleRect(plume::RenderRect(src.x1, src.y1, src.x2, src.y2), surface->scale);
        const uint32_t host_x = uint32_t(surface->scale.Coord(dest_x));
        const uint32_t host_y = uint32_t(surface->scale.Coord(dest_y));
        // At a fractional scale the source rect, rounded at its own edges, can
        // pass the destination's host size by a texel.
        rect.right = std::min(rect.right, rect.left + int32_t(dest->alloc_width - host_x));
        rect.bottom = std::min(rect.bottom, rect.top + int32_t(dest->alloc_height - host_y));
        const plume::RenderRect dest_rect(int32_t(host_x), int32_t(host_y),
                                          int32_t(host_x) + (rect.right - rect.left),
                                          int32_t(host_y) + (rect.bottom - rect.top));
        const bool multisampled = surface->samples != plume::RenderSampleCount::COUNT_1;
        // Only texels already represented in the destination's format may
        // skip the intermediate store/load. MSAA/2x2 averaging keeps its
        // quantization before bias, including half-float underflow/overflow.
        const bool fuse_bias = bias && !multisampled && dest_level == 0 && slice == 0 && z == 0 &&
                               CanFuseResolveExponentBias(surface->format) &&
                               REXCVAR_GET(me2_renut_resolve_fuse_exp_bias);
        bool bias_fused = false;
        if (slice == 0 && z == 0 && ResolveFromMsaa4xBackingLocked(surface, dest, rect, host_x, host_y)) {
          // me2-nx-deko: a 4x view's resolve from the single-sample view over its EDRAM (see there).
          gpu_profile::Mark(s, kProfileLabel);
        } else if (multisampled && dest->extra_levels && IsVulkan()) {
          // A destination with host levels takes it through a single-level
          // target (ResolveStagingLocked): plume's Vulkan resolve writes every
          // level of its destination (D3D12's writes level 0 only, and
          // resolves in place below). Without one (device lost) nothing of
          // the resolve lands.
          if (HostTexture *staging = ResolveStagingLocked(dest)) {
            TransitionSurfaceLocked(surface, plume::RenderTextureLayout::RESOLVE_SOURCE);
            TransitionTextureLocked(staging, plume::RenderTextureLayout::RESOLVE_DEST);
            cmd->resolveTextureRegion(staging->texture.get(), host_x, host_y,
                                      surface->texture.get(), &rect);
            TransitionTextureLocked(staging, plume::RenderTextureLayout::COPY_SOURCE);
            TransitionTextureLocked(dest, plume::RenderTextureLayout::COPY_DEST);
            const plume::RenderBox box(dest_rect.left, dest_rect.top, dest_rect.right,
                                       dest_rect.bottom);
            cmd->copyTextureRegion(
                plume::RenderTextureCopyLocation::Subresource(dest->texture.get(), 0, slice),
                plume::RenderTextureCopyLocation::Subresource(staging->texture.get()), host_x,
                host_y, z, &box);
          }
        } else if (multisampled) {
          TransitionSurfaceLocked(surface, plume::RenderTextureLayout::RESOLVE_SOURCE);
          TransitionTextureLocked(dest, plume::RenderTextureLayout::RESOLVE_DEST);
          cmd->resolveTextureRegion(dest->texture.get(), host_x, host_y, surface->texture.get(),
                                    &rect);
        } else if (IsDeko3D() && banjo::renut_gpu::DrawResolvesOn() && slice == 0 && z == 0 &&
                   DrawResolveCopy(surface, dest, rect, host_x, host_y,
                                   fuse_bias ? std::ldexp(1.0f, bias) : 1.0f)) {
          // banjo-nx (2026-10-18): drawn, not copied (deko3d).
          bias_fused = fuse_bias;
        } else {
          TransitionSurfaceLocked(surface, plume::RenderTextureLayout::COPY_SOURCE);
          TransitionTextureLocked(dest, plume::RenderTextureLayout::COPY_DEST);
          const plume::RenderBox box(rect.left, rect.top, rect.right, rect.bottom);
          cmd->copyTextureRegion(
              plume::RenderTextureCopyLocation::Subresource(dest->texture.get(), 0, slice),
              plume::RenderTextureCopyLocation::Subresource(surface->texture.get()), host_x,
              host_y, z, &box);
        }
        // me2-nx-deko (2026-10-25): the resolve's exponent bias (Flags bits 26-31, signed; ME2's Resolve reads them
        // `rlwinm r9,r24,6,26,31`): the copy holds source * 2^bias. UE3 resolves its HDR scene with -3 and its
        // shaders scale back up; unapplied, the scene came out 8x too bright (overexposed).
        if (bias) {
          static uint32_t logged = 0;
          const bool scaled = bias_fused ||
              (slice == 0 && z == 0 && ScaleTextureRegionLocked(dest, dest_rect, std::ldexp(1.0f, bias)));
          if (LogLimited(logged, 4))
            RGPU_INFO("[me2] resolve exponent bias {} into {:08X} ({}x{} format {}){}", bias, dest_texture_va,
                      dest->alloc_width, dest->alloc_height, int(dest->host_format),
                      bias_fused ? " (fused with resolve)" :
                      scaled ? "" : ": NOT applied (not a single 2D render-target level)");
          if (scaled) {
            gpu_profile::Mark(s, kProfileLabel);
            g_bound.framebuffer = nullptr;
            g_bound.pipeline = nullptr;
            g_bound.layout = false;
            g_bound.viewport_set = false;
          }
        }
        TransitionTextureLocked(dest, plume::RenderTextureLayout::SHADER_READ);
        if (dest->extra_levels) {
          UpdateResolveMipsLocked(dest, dest_rect);
          // The draw path binds its own layout, pipeline and viewport again.
          g_bound.pipeline = nullptr;
          g_bound.layout = false;
          g_bound.viewport_set = false;
        }
      }
    }
  }

  // Resolve-and-clear.
  if ((flags & 0x300) && surface) {
    Targets t;
    if (surface->depth)
      t.depth = surface;
    else
      t.colors[t.color_count++] = surface;
    t.width = surface->width;
    t.height = surface->height;
    t.scale = surface->scale;
    const plume::RenderRect rect = ClampRect(source_rect, t.width, t.height);
    static const uint32_t kClearLabel = gpu_profile::Label("resolves: clear after");
    gpu_profile::Mark(s, kClearLabel);
    static const float kBlack[4] = {0, 0, 0, 0};
    const u32 clear_flags = ((flags & 0x100) ? 1u : 0u) | ((flags & 0x200) ? 0x30u : 0u);
    ClearTargets(t, clear_flags, rect, clear_color ? clear_color : kBlack, clear_depth,
                 clear_stencil, kClearLabel);
    // Port 05 (kameo-nx 2026-11-04, banjo_renut_resolve_clears_both): the flags name what to clear whichever surface
    // was resolved, and the other one is the device's (render target 0 for a depth resolve, the depth for a colour
    // one). Kameo's imposters resolve each model's colour with both flags so the next starts clean; with only the
    // colour cleared each was depth-tested against the last one's depth. Noted by Kameo: RePowered (MaxDeadBear,
    // BiRabittoh; MIT). false: only the resolved surface, as before.
    static const bool both = REXCVAR_GET(renut_resolve_clears_both);
    const u32 other_flags = surface->depth ? clear_flags & 1u : clear_flags & 0x30u;
    if (both && other_flags) {
      const u32 other_va = surface->depth ? device.U32(d3d::kDeviceOffsetRenderTargets)
                                          : device.U32(d3d::kDeviceOffsetDepthStencil);
      HostSurface *other = other_va ? GetHostSurfaceLocked(other_va) : nullptr;
      if (other && other != surface) {
        Targets o;
        if (other->depth)
          o.depth = other;
        else
          o.colors[o.color_count++] = other;
        o.width = other->width;
        o.height = other->height;
        o.scale = other->scale;
        ClearTargets(o, other_flags, ClampRect(source_rect, o.width, o.height), clear_color ? clear_color : kBlack,
                     clear_depth, clear_stencil, kClearLabel);
      }
    }
  }
}

bool ReadRenderTargetLocked(const u8 *device_state, u32 source, u32 &width, u32 &height,
                            std::vector<u32> &words) {
  auto &s = State();
  if (!s.target_readback_pipeline || !Video::EnsureCommandListLocked())
    return false;
  SyncBound(s);
  const GuestDevice device(device_state);
  if (!device.valid() || source >= d3d::kMaxRenderTargets)
    return false;
  HostSurface *surface =
      GetHostSurfaceLocked(device.U32(d3d::kDeviceOffsetRenderTargets + source * 4));
  if (!surface || surface->depth || !surface->texture)
    return false;
  width = std::min(width, surface->width);
  height = std::min(height, surface->height);
  if (!width || !height)
    return false;
  static const uint32_t kProfileLabel = gpu_profile::Label("render target readback");
  gpu_profile::Mark(s, kProfileLabel);

  // A single-sampled copy of the rect, which the shader reads by its slot.
  const RenderScale scale = surface->scale;
  const plume::RenderRect rect(0, 0, int32_t(scale.Size(width)), int32_t(scale.Size(height)));
  plume::RenderTextureDesc desc = plume::RenderTextureDesc::Texture2D(
      uint32_t(rect.right), uint32_t(rect.bottom), 1, surface->format);
  desc.flags |= plume::RenderTextureFlag::RENDER_TARGET;
  std::unique_ptr<plume::RenderTexture> copy = s.device->createTexture(desc);
  if (!TextureCreated(copy.get()))
    return false;
  std::unique_ptr<plume::RenderTextureView> view =
      copy->createTextureView(plume::RenderTextureViewDesc::Texture2D(surface->format));
  const uint64_t bytes = uint64_t(width) * height * 4;
  std::unique_ptr<plume::RenderBuffer> output = s.device->createBuffer(
      plume::RenderBufferDesc::DefaultBuffer(bytes, StorageBufferFlags()));
  std::unique_ptr<plume::RenderBuffer> readback =
      s.device->createBuffer(plume::RenderBufferDesc::ReadbackBuffer(bytes));
  std::unique_ptr<plume::RenderDescriptorSet> set = detail::CreateTargetReadbackSet(s);
  const uint32_t slot = view ? Video::AllocateTextureSlotLocked() : kInvalidDescriptor;
  if (!view || !output || !readback || !set || slot == kInvalidDescriptor)
    return false;
  Video::SetTextureSlotLocked(slot, copy.get(), view.get());
  set->setBuffer(0, output.get());

  plume::RenderCommandList *cmd = s.command_list;
  g_bound.framebuffer = nullptr;
  if (surface->samples != plume::RenderSampleCount::COUNT_1) {
    TransitionSurfaceLocked(surface, plume::RenderTextureLayout::RESOLVE_SOURCE);
    cmd->barriers(plume::RenderBarrierStage::COPY,
                  plume::RenderTextureBarrier(copy.get(), plume::RenderTextureLayout::RESOLVE_DEST));
    cmd->resolveTextureRegion(copy.get(), 0, 0, surface->texture.get(), &rect);
  } else {
    TransitionSurfaceLocked(surface, plume::RenderTextureLayout::COPY_SOURCE);
    cmd->barriers(plume::RenderBarrierStage::COPY,
                  plume::RenderTextureBarrier(copy.get(), plume::RenderTextureLayout::COPY_DEST));
    const plume::RenderBox box(rect.left, rect.top, rect.right, rect.bottom);
    cmd->copyTextureRegion(plume::RenderTextureCopyLocation::Subresource(copy.get()),
                           plume::RenderTextureCopyLocation::Subresource(surface->texture.get()),
                           0, 0, 0, &box);
  }
  const plume::RenderTextureBarrier read(copy.get(), plume::RenderTextureLayout::SHADER_READ);
  const plume::RenderBufferBarrier write(output.get(), plume::RenderBufferAccess::WRITE);
  cmd->barriers(plume::RenderBarrierStage::COMPUTE, &write, 1, &read, 1);
  cmd->setComputePipelineLayout(s.target_readback_layout.get());
  cmd->setPipeline(s.target_readback_pipeline.get());
  cmd->setComputeDescriptorSet(s.texture_set.get(), 0);
  cmd->setComputeDescriptorSet(set.get(), 1);
  TargetReadbackPush push{};
  push.texture_index = slot;
  push.width = width;
  push.height = height;
  push.scale_numerator = RenderScale::kNumerators[scale.code];
  push.scale_denominator = RenderScale::kDenominators[scale.code];
  cmd->setComputePushConstants(0, &push, 0, sizeof(push));  // banjo-nx: the size (the record worker copies it)
  cmd->dispatch((width + 7) / 8, (height + 7) / 8, 1);
  cmd->barriers(plume::RenderBarrierStage::COPY,
                plume::RenderBufferBarrier(output.get(), plume::RenderBufferAccess::READ));
  cmd->copyBufferRegion(plume::RenderBufferReference(readback.get()),
                        plume::RenderBufferReference(output.get()), bytes);
  // The compute pipeline replaced the graphics one (D3D12), and the barriers
  // ended any render pass.
  g_bound.pipeline = nullptr;
  g_bound.layout = false;

  detail::SubmitAndWaitLocked(s);
  bool read_back = false;
  if (const auto *data = static_cast<const u32 *>(readback->map())) {
    words.assign(data, data + size_t(width) * height);
    readback->unmap();
    read_back = true;
  }
  Video::FreeTextureSlotLocked(slot);
  Video::RetireLocked(std::move(view));
  Video::RetireLocked(std::move(copy));
  Video::RetireLocked(std::move(set));
  Video::RetireLocked(std::move(output));
  Video::RetireLocked(std::move(readback));
  return read_back;
}

bool FrontBufferWrittenLocked(u32 texture_va) {
  const HostTexture *texture = FindHostTextureLocked(texture_va);
  return texture && texture->texture && texture->gpu_written;
}

PresentImage FrontBufferImageLocked(u32 texture_va) {
  PresentImage image;
  HostTexture *texture = FindHostTextureLocked(texture_va);
  if (!texture || !texture->texture || texture->slot == UINT32_MAX)
    return image;
  image.texture = texture->texture.get();
  image.layout = &texture->layout;
  image.descriptor = texture->slot;
  image.width = texture->alloc_width;
  image.height = texture->alloc_height;
  image.source_width = texture->scale.Size(texture->width);
  image.source_height = texture->scale.Size(texture->height);
  return image;
}

// banjo-nx (2026-10-19, render-thread proposal 1): see draw.h.
bool GuestRangeCardsClean(const u8 *data, size_t bytes, uint64_t proven) {
  return PagesClean(data, bytes, proven);
}

uint64_t CardsInterval() {
  return g_flush_serial;
}

} // namespace renut::gpu
