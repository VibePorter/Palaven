// Mass Effect 3 - real GPU occlusion queries for UE3's own occlusion reads on Renut's renderer.
// ME3 (2026-12-13, occlusion queries port): a port of the UE3 half of Lazarus's (ME2's) app/me2_src/me2_occlusion.cpp.
//
// WHAT THE ENGINE DOES (ME3 TU6 v0.0.6.14, XDK 2.0.20764; work/me3_umbra_addresses.tsv, me3_umbra_notes.md)
//   IDirect3DQuery9::Issue = sub_82E81F80(query, flags): flags bit 1 = D3DISSUE_BEGIN, bit 0 = D3DISSUE_END. Query: +0
//   device, +4 type (9 = occlusion, 10 = screen extent, 8 = event), +0x18 fence, +0x94 tiles (as ME2's sub_82A90458).
//   GetData = sub_82E82230(query, pData, size, flags) (ME2 sub_82A906E0). UE3's RHIGetOcclusionQueryResult
//   sub_82B69928(query, &count, bWait) calls GetData once and, with bWait, polls it WITHOUT a cap while it answers
//   S_FALSE (ME2's had a 100000-poll cap), and it no longer divides the count by the samples a pixel: GetData's count
//   is the count UE3 uses. Its callers (the readers):
//     sub_82A12140  per-primitive occlusion history read (InitViews visibility loop 82A08D68, Umbra's cmd-3 glue
//                   82AC3E90); ME2 reader tag 2 (sub_82696410)
//     sub_82807130  ME3's second per-primitive reader (vtable method sub_82803390); no ME2 counterpart, tag "2b"
//     sub_82A05438  shadow occlusion read (IsShadowOccluded, also the per-light shadow setup in InitViews); ME2 reader
//                   tags 3 AND 4 (ME3 has no inlined tag-4 read: both go through this one)
//     sub_82AC4970  Umbra's command 6 (it also calls GetData directly first, when [0x839BE0F0] && ![0x83AFC938] &&
//                   the record's wait bit is set). Hooked by me3_occlusion_raster.cpp, so it is not tagged here: GetData
//                   has exactly two callers (82B69928, 82AC4970) and 82B69928 four (the three readers above + 82AC4970),
//                   so a GetData read with no reader tag IS Umbra's (tag "umbra").
//   ME2's reader tag 1 (sub_82695EE0, a list reader) has no ME3 counterpart (complete check of the callers above).
//
// WHY
//   Renut's renderer draws the query boxes but writes no counts, so me3_hooks.cpp answered every occlusion query
//   "visible" (100000): UE3's per-primitive and shadow occlusion culling were off, and UE3 scales each lens flare by its
//   light's count, so the flares shone through characters and walls.
//
// HOW (as ME2)
//   Issue (UE3's render thread) queues BEGIN / END to Renut's render thread in draw order (carried by the next render-
//   queue item: render_thread::CarryBegin / CarryEnd). While a query is open, each guest draw Renut records gets a host
//   occlusion query of its own (plume beginOcclusionQuery / endOcclusionQuery: VK_QUERY_TYPE_OCCLUSION on the PC,
//   deko3d SamplesPassed reports on the Switch), from one ring of kPoolSize; the guest count is the sum of its draws,
//   times guest pixels / host pixels (me3_occlusion_queries_scale). GetData answers from the host results when the GPU
//   has written them (waiting up to me3_occlusion_queries_wait_us for a query of an earlier frame); otherwise, or for a
//   query with no host draw, "visible" as before, so the picture can only lose culling, never objects. GetData never
//   answers S_FALSE: ME3's RHIGetOcclusionQueryResult would spin on it without a cap.
//
// UMBRA (me3_occlusion_cpu, me3_occlusion_raster.cpp)
//   Modes 0 / 1: Umbra's command 5 issues its tests through Issue (they get host queries here like any other) and its
//   command 6 reads them through GetData IN THE SAME resolveVisibility call. Those reads are never waited for (wait 0):
//   a ready GPU count is answered, else "visible" at once. Their queries are in the frame being built, which reaches
//   the GPU only at the Swap (the PC's Vulkan back end has no mid-frame submit: Video::KickLocked returns at once when
//   the back end is not deko3d), so on the PC they are expected to be "not ready, same frame" (answered visible), as
//   with the old stub; the [me3-queries] line counts them under "umbra", and tallies their real GPU counts when they
//   arrive a frame or more later ("umbra same-frame tests counted ... late", diagnostic only: Umbra's answers do not
//   change), the figure to set against me3_occlusion_raster.cpp's "would be occluded". Mode 2: command 5's original
//   is skipped (no Issue) and command 6's too (no GetData): nothing of Umbra reaches this file.
//   Left out of ME2's file on purpose (Umbra-only, and ME3 links UmbraOB 2.3 with a different command set): the latent
//   answers, retest_frames / retest_occluded, the deferred boxes, the forced submits / "not ready" polls (umbra_async),
//   the native visible set, ops 48 / 50 / 128-131 / 144, the CPU depth grid and the reader raster.
//
// me3_occlusion_queries (default on): the above. Off: every occlusion query answers "visible" (me3_hooks.cpp's stub).

#include <algorithm>
#include <array>
#include "me3_occlusion_audit.h"
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <limits>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/ppc.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

#include <fmt/format.h>

#include "renut_engine/gpu/banjo_renut_select.h"
#include "renut_engine/gpu/banjo_renut_tuning.h"  // ME3 (2026-12-14): EarlySubmitOn (A/B target 183)
#include "renut_engine/gpu/backend/backend.h"
#include "renut_engine/gpu/backend/queued.h"
#include "renut_engine/gpu/backend/render_thread.h"
#include "renut_engine/gpu/backend/video.h"
#include "renut_engine/gpu/guest/command_buffers.h"
#include "renut_engine/gpu/render/draw.h"
#include "renut_engine/gpu/render/surfaces.h"  // ResolutionScale (me3_occlusion_queries_scale 0)
#include "me2_src/me2_occlusion_view.h"         // ME2's camera-cut detector (header only)
#include "me2_src/me2_occlusion_bounds.h"       // ME3 (2026-12-22, me3_umbra_latent): ME2's test-box bounds (header only)

// ME3 (2026-12-13, occlusion queries port): the cvars (ME2's me2_occlusion_* of the same role, ME2's defaults).
REXCVAR_DEFINE_BOOL(me3_main_view_only, true, "ME3/Renderer",
                    "Occlusion answers: only the player's own view counts as the main view, never a reflection of it (Shepard's cabin); "
                    "false = any large view, as before 2026-12-25")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_occlusion_queries, true, "ME3/Occlusion",
                    "Real occlusion queries for UE3's occlusion reads (host queries around the query's draws; lens "
                    "flares, per-primitive and shadow occlusion culling); off = every occlusion query answers visible "
                    "(the old stub)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(me3_occlusion_queries_wait_us, 30000, "ME3/Occlusion",
                     "How long a read of an earlier frame's occlusion query waits for its GPU result before it answers "
                     "visible (us; Umbra's same-frame reads never wait)")
    .range(0, 1000000)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// ME3 (2026-12-13, port of ME2's me2_occlusion_nowait_visible / _nowait_shadows; ME2's release toml has the first
// on). Console run s2a_rastoff_1213: UE3's render thread waited a median 234 ms in 10 s (p90 950, max 1592; GetData
// sub_82E82230 10.3 % of the thread) for GPU results of last frame's per-primitive queries while the GPU was still on
// that frame: the render thread and the GPU took turns. A read that would wait answers at once from the previous
// frame's issue of the same query when that one has its result and found pixels ('visible' can only cost a draw,
// never hide anything); only a query whose previous answer was 'hidden' still waits. ME2's first version
// (me2_occlusion_previous) also reused HIDDEN answers and objects disappeared at random on the PC: not ported.
REXCVAR_DEFINE_BOOL(me3_occlusion_queries_nowait_visible, true, "ME3/Occlusion",
                    "A read that would wait for its GPU result answers 'visible' at once when the previous frame's "
                    "issue of the same query found pixels (no stall; at most a draw more). Off: waits as before")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_occlusion_queries_nowait_shadows, false, "ME3/Occlusion",
                    "A late shadow occlusion read (sub_82A05438) answers 'hidden' at once when the previous frame's "
                    "issue found the shadow hidden (a shadow coming into view can show a frame late). Off: waits")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// ME3 (2026-12-23, console run B85: with 238-250 on UE3's render thread runs up to 8.3 ms a frame into last frame's
// answers, one spinning wait a frame, and stands there until our draw thread and the GPU have caught up). A late answer is
// taken from what is known of the same OBJECT (the game's own history key: view state + primitive; view state + primitive +
// light for a shadow), never from the query handle: ME2's me2_occlusion_previous did that, the handles are pooled, and
// objects vanished with other objects' answers.
REXCVAR_DEFINE_BOOL(me3_occlusion_no_wait, false, "ME3/Occlusion",
                    "UE3's per-object and shadow occlusion reads never wait for the GPU: a late answer is the object's last "
                    "known one ('hidden' only when known twice, at most 4 frames old, with the camera nearly still and no cut "
                    "since; otherwise drawn). A/B 255");
// ME2 (2026-10-31): the guest's sample count is the host's times guest pixels / host pixels (UE3 scales a lens flare by
// its source's count: a partly hidden flare came out too bright at 480p with a fixed factor).
REXCVAR_DEFINE_INT32(me3_occlusion_queries_scale, 0, "ME3/Occlusion",
                     "Host samples are multiplied by this for the guest count; 0 = automatic: (1 / the scene's "
                     "resolution scale) squared")
    .range(0, 64)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// ME2 (2026-11-01, me2_occlusion_cut_visible_frames): UE3 draws an object or a projected shadow only if the query it
// issued for it in an earlier frame came back with pixels; after a camera cut those counts are from the old camera, so
// for this many frames UE3's own reads (not Umbra's) that say "no pixels" answer visible.
REXCVAR_DEFINE_INT32(me3_occlusion_queries_cut_visible_frames, 3, "ME3/Occlusion",
                     "After a camera cut, this many frames of UE3's own occlusion reads that say 'no pixels' answer "
                     "visible (shadows and objects hidden from the old camera); 0 = off")
    .range(0, 30)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_DOUBLE(me3_occlusion_queries_cut_rot, 1.0, "ME3/Occlusion",
                      "Camera cut detection: a view rotation element changing by more than this in ONE frame is a cut "
                      "(1.0 ~ 60 degrees a frame)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_DOUBLE(me3_occlusion_queries_cut_spike_factor, 4.0, "ME3/Occlusion",
                      "Camera cut detection: a camera change more than this many times the largest of the last 8 frames "
                      "(and over 0.15 rotation / 24 units) is a cut too; 0 = off")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_occlusion_queries_carry, true, "ME3/Occlusion",
                    "Occlusion query BEGIN / END are carried by the next render-queue item instead of items of their own")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// ME3 (2026-12-14, console run b32_1213: UE3's render thread waited 4.7 ms a frame for last frame's per-primitive
// query results, GetData sub_82E82230 30.8 % of its guest samples): the command list holding a batch of query draws is
// ended and handed to the GPU right after the batch (render/draw.cpp DrawStateLocked, as a 619 split: a forced kick, the
// frame keeps its ring slot), instead of at the game's next kick or the present, so the results are there sooner. Same
// commands in the same order. Off in the off half of the in-run A/B target 183 (banjo_renut_ab_target), with the splits.
REXCVAR_DEFINE_BOOL(me3_occlusion_queries_kick, true, "ME3/Occlusion",
                    "deko3d: the command list is submitted right after a batch of occlusion queries (at the first draw "
                    "outside a query once the list has 32 draws), so their GPU results arrive sooner")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(me3_occlusion_queries_report_s, 10, "ME3/Occlusion",
                     "Seconds between the '[me3-queries]' statistics lines; 0 = none")
    .range(0, 3600)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

// ME3 (2026-12-22, me3_umbra_latent): a port of Lazarus's (ME2's) me2_occlusion_umbra_latent (app/me2_src/
// me2_occlusion.cpp), which Lazarus ships on (config/profiles/*/me2.toml: key 3, latent_frames 10, rot 0.5, move 500,
// still_frames 0, confirm 2). Umbra reads its tests in the resolveVisibility call that issued them, before the GPU has
// drawn them, so every read here was "not ready, same frame" -> visible (99.1 % of 37.7 M reads, B72 console logs
// 2026-12-20/21) while the same tests' counts, tallied a frame or more later, said occluded for 71 % of them (82 % in the
// windows under 25 fps). With this on, each test is keyed by its box (the centre, 8 units, as Lazarus's key 3), its GPU
// count is collected when it arrives, and Umbra's read answers the newest count of the same key within the camera rules
// below, else 'visible'. The code defaults are Lazarus's shipped values (its code defaults differ: see me2_occlusion.cpp).
REXCVAR_DEFINE_INT32(me3_umbra_latent, 0, "ME3/Occlusion",
                     "Umbra's occlusion tests answered from earlier frames' GPU counts of the same test box (Lazarus's "
                     "me2_occlusion_umbra_latent): 0 = off, 1 = shadow (counted and audited, Umbra still gets "
                     "'visible'), 2 = answer Umbra. Needs me3_occlusion_queries; inert with me3_occlusion_cpu 2 and in "
                     "the off half of A/B target 190 / 208")
    .range(0, 2)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(me3_umbra_latent_frames, 10, "ME3/Occlusion",
                     "me3_umbra_latent: how many frames old a test box's GPU count may be to answer a read")
    .range(1, 60)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(me3_umbra_latent_confirm, 2, "ME3/Occlusion",
                     "me3_umbra_latent: fresh zero-count frames required to start hiding a box (at least 2); any "
                     "positive count makes it visible at once")
    .range(1, 8)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_DOUBLE(me3_umbra_latent_rot, 0.5, "ME3/Occlusion",
                      "me3_umbra_latent: an 'occluded' count is used only if no view rotation element changed by more "
                      "than this since its issue (Lazarus ships 0.5)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_DOUBLE(me3_umbra_latent_move, 500.0, "ME3/Occlusion",
                      "me3_umbra_latent: ... and the camera moved less than this (world units; Lazarus ships 500)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_umbra_latent_turn, true, "ME3/Occlusion",
                    "me3_umbra_latent: an 'occluded' count stays valid while the camera only turned (moved at most "
                    "me3_umbra_latent_move) if the box was wholly on screen at the count")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(me3_umbra_latent_turn_frames, 150, "ME3/Occlusion",
                     "me3_umbra_latent_turn: an 'occluded' count older than latent_frames stays valid up to this many "
                     "frames when the camera has not moved, the box was wholly on screen at the count and left the "
                     "screen since (turned away and back); 0 = off")
    .range(0, 250)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(me3_umbra_latent_still_frames, 0, "ME3/Occlusion",
                     "me3_umbra_latent: an 'occluded' count older than latent_frames still answers up to this many "
                     "frames while the camera stays within latent_still_rot / _move; <= latent_frames = off (Lazarus "
                     "ships 0)")
    .range(0, 250)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_DOUBLE(me3_umbra_latent_still_rot, 0.15, "ME3/Occlusion",
                      "me3_umbra_latent_still_frames: largest change of a view rotation element")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_DOUBLE(me3_umbra_latent_still_move, 200.0, "ME3/Occlusion",
                      "me3_umbra_latent_still_frames: largest camera movement (world units)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

// ME3 (2026-12-22, me3_umbra_latent 2): Lazarus's retest skips (me2_occlusion_umbra_retest_frames / _occluded; shipped
// 8 / 4: "+2-4 % fps, half the Umbra tests skipped, draws -11 %" in its 2026-11-03 console A/B). A skipped test draws no
// box (command 5 runs without it) and its read answers the key's latent count. A/B target 209.
REXCVAR_DEFINE_INT32(me3_umbra_retest_frames, 1, "ME3/Occlusion",
                     "me3_umbra_latent 2: a test box last counted VISIBLE is drawn once every this many frames (the "
                     "frame by its key); 1 = every frame")
    .range(1, 8)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(me3_umbra_retest_occluded, 1, "ME3/Occlusion",
                     "me3_umbra_latent 2: a test box last counted OCCLUDED (the very box, the camera within ~3 degrees "
                     "/ 50 units) is drawn once every this many frames; 1 = every frame")
    .range(1, 8)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// ME3 (2026-12-22): Lazarus's CPU depth grid (me2_occlusion_umbra_cpu with me2_occlusion_cpu_source 0 and _oldview).
REXCVAR_DEFINE_INT32(me3_umbra_shapes, 0, "ME3/Occlusion",
                     "me3_umbra_latent 2 for the tests that are not a plain box (flat, turned, other vertex counts), each known by "
                     "its exact vertices and indices: 0 = off (always visible), 1 = counted and audited, still visible, 2 = "
                     "answered while the camera stays, 3 = also in motion (single ones under wider camera limits; a group is hidden "
                     "when each of its boxes is). '[me3-umbra-shapes]' lines; A/B target 226")
    .range(0, 3)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(me3_umbra_shapes_age, 0, "ME3/Occlusion",
                     "me3_umbra_shapes: how many frames old an 'occluded' count of a single turned box may be while the camera "
                     "stays within ~3 degrees / 50 units (Umbra re-tests those every ~30 frames); 0 = me3_umbra_latent_frames")
    .range(0, 120)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_umbra_shapes_check, false, "ME3/Occlusion",
                    "me3_umbra_shapes: '[me3-shape-gaps]' statistics, and tests / draws a frame per half of A/B target 226")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(me3_umbra_cpu, 0, "ME3/Occlusion",
                     "me3_umbra_latent: Umbra's test boxes also tested on the CPU against the GPU's scene depth of an "
                     "earlier frame (a 128x72 grid, the box projected with that frame's camera): 0 = off, 1 = compare "
                     "with the GPU counts only, 2 = answer the tests it decides (no box drawn; A/B target 210)")
    .range(0, 2)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_umbra_cpu_reversed, true, "ME3/Occlusion",
                    "me3_umbra_cpu: the host depth runs 1 (near) -> 0 (far) (UE3 on the Xbox flips the viewport's depth "
                    "range; ME2: true)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_DOUBLE(me3_umbra_cpu_bias, 0.0, "ME3/Occlusion",
                      "me3_umbra_cpu: a box is occluded only if the occluders are nearer than its nearest point by more "
                      "than this (normalized depth)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(me3_umbra_cpu_max_age, 6, "ME3/Occlusion",
                     "me3_umbra_cpu: a depth grid older than this many frames is not used")
    .range(1, 60)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(me3_umbra_cpu_grid, 1, "ME3/Occlusion",
                     "me3_umbra_cpu: the grid: 0 = 64x36 cells, 1 = 128x72, 2 = 256x144")
    .range(0, 2)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_DOUBLE(me3_umbra_cpu_occluder_max, 30000.0, "ME3/Occlusion",
                      "me3_umbra_cpu: occluders farther than this (world units) are ignored (sky domes, backdrops)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(me3_umbra_cpu_capture, 1, "ME3/Occlusion",
                     "me3_umbra_cpu: which full-size depth resolve of a frame makes the grid: 1 = the first, N = the "
                     "N-th, 0 = the frame's last")
    .range(0, 8)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_DOUBLE(me3_umbra_cpu_rot, 0.15, "ME3/Occlusion",
                      "me3_umbra_cpu: the grid answers only while no view rotation element changed by more than this "
                      "since its frame (ME3; Lazarus's grid had no such rule)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_DOUBLE(me3_umbra_cpu_move, 200.0, "ME3/Occlusion",
                      "me3_umbra_cpu: ... and the camera moved less than this since its frame (world units)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

extern std::atomic<uint64_t> g_me2_draws_total;  // hooks/draw.cpp: the game's draws
extern std::atomic<uint64_t> g_sa2_game_frames;  // src/sa2_capture.cpp: counted at each guest Swap (d3d/hooks/device.cpp)

namespace banjo::renut_gpu {
bool Me3UmbraSkipOn();
void Me3UmbraVisible();
bool Me3AbTargetOn(int target);
bool Me3UmbraLatentAbOn();  // ME3 (2026-12-22): A/B target 208
bool Me3UmbraRetestAbOn();  // 209
bool Me3UmbraCpuAbOn();     // 210
}
bool Me3UmbraReadSkipped();
bool Me3BeginEarlyRaster(const uint8_t* base, uint32_t renderer);
void Me3EndEarlyRaster();

namespace {
using namespace renut::gpu;

constexpr uint32_t kPoolSize = 1u << 16;  // host queries, one a draw inside a guest query; reused after a wrap
constexpr uint32_t kRecords = 1u << 14;   // guest query issues kept for GetData
constexpr uint32_t kVisible = 0x100000u;  // the count answered "visible"

uint32_t LoadBE(const uint8_t* base, uint32_t va) {
  return __builtin_bswap32(*reinterpret_cast<const uint32_t*>(base + va));
}
float LoadF(const uint8_t* base, uint32_t va) {
  const uint32_t bits = LoadBE(base, va);
  float f;
  std::memcpy(&f, &bits, 4);
  return f;
}
bool Readable(uint32_t va, uint32_t len) {
  if (va < 0x00010000u || len == 0 || uint64_t(va) + len > 0xFFFF0000ull) return false;
  rex::memory::BaseHeap* heap = REX_KERNEL_MEMORY()->LookupHeap(va);
  return heap && (int(heap->QueryRangeAccess(va, va + len - 1)) & int(rex::memory::PageAccess::kReadOnly)) != 0;
}

// One issue (BEGIN..END) of a guest query. Written by Renut's render thread, read by GetData.
struct Record {
  std::atomic<uint64_t> seq{0};
  std::atomic<uint32_t> first{0}, count{0};
  std::atomic<uint32_t> state{0};  // kOpen, kClosed, kBroken
  std::atomic<uint64_t> frame{0};  // g_sa2_game_frames at BEGIN
  std::atomic<uint64_t> list_gen{0};  // ME3 (2026-12-14): Video::ListGenerationLocked() at END (its last host draw's list)
};
constexpr uint32_t kOpen = 0, kClosed = 1, kBroken = 2;
Record g_records[kRecords];

std::atomic<int> g_enabled{-1};
std::atomic<uint64_t> g_seq{0};
std::atomic<plume::RenderQueryPool*> g_pool{nullptr};
std::atomic<int> g_pool_state{0};  // 0 not tried yet, 1 created, 2 not available

// The latest issue of each guest query (ME2 2026-10-28: open addressing, never removed, the game's query objects are
// pooled; the map under g_map_mutex only when the table is full). 'previous' = the latest issue of an earlier frame
// (me3_occlusion_queries_nowait_*).
struct QuerySlot {
  std::atomic<uint32_t> query{0};
  std::atomic<uint64_t> latest{0}, previous{0};
};
constexpr uint32_t kQuerySlots = 1u << 14;
constexpr uint32_t kQueryProbes = 64;
QuerySlot g_query_slots[kQuerySlots];
std::mutex g_map_mutex;
std::unordered_map<uint32_t, uint64_t> g_latest;
std::unordered_map<uint32_t, uint64_t> g_previous;
std::atomic<bool> g_map_used{false};

QuerySlot* FindQuerySlot(uint32_t query, bool insert) {
  if (!query) return nullptr;
  const uint32_t h = ((query >> 2) * 2654435761u) >> (32 - 14);
  for (uint32_t i = 0; i < kQueryProbes; ++i) {
    QuerySlot& s = g_query_slots[(h + i) & (kQuerySlots - 1)];
    uint32_t q = s.query.load(std::memory_order_acquire);
    if (q == query) return &s;
    if (q == 0) {
      if (!insert) return nullptr;
      if (s.query.compare_exchange_strong(q, query, std::memory_order_acq_rel) || q == query) return &s;
    }
  }
  return nullptr;
}

// The latest issue of 'query' and the latest one of an earlier frame (0 = none).
void QueryIssues(uint32_t query, uint64_t& latest, uint64_t& previous) {
  latest = previous = 0;
  if (const QuerySlot* s = FindQuerySlot(query, false)) {
    previous = s->previous.load(std::memory_order_relaxed);
    latest = s->latest.load(std::memory_order_acquire);
    return;
  }
  if (!g_map_used.load(std::memory_order_acquire)) return;
  std::lock_guard<std::mutex> lock(g_map_mutex);
  auto it = g_latest.find(query);
  if (it != g_latest.end()) latest = it->second;
  auto ip = g_previous.find(query);
  if (ip != g_previous.end()) previous = ip->second;
}
uint64_t LatestIssue(uint32_t query) {
  uint64_t latest, previous;
  QueryIssues(query, latest, previous);
  return latest;
}

// (Issue, UE3's render thread.) The issue being replaced becomes 'previous' when it is of an earlier frame (a query
// issued twice in one frame keeps the older frame's).
void SetLatestIssue(uint32_t query, uint64_t seq) {
  const uint64_t frame = g_records[seq & (kRecords - 1)].frame.load(std::memory_order_relaxed);
  const auto older_frame = [frame](uint64_t latest) {
    const Record& old = g_records[latest & (kRecords - 1)];
    return old.seq.load(std::memory_order_relaxed) == latest && old.frame.load(std::memory_order_relaxed) < frame;
  };
  if (QuerySlot* slot = FindQuerySlot(query, true)) {
    const uint64_t latest = slot->latest.load(std::memory_order_relaxed);
    if (latest && older_frame(latest)) slot->previous.store(latest, std::memory_order_relaxed);
    slot->latest.store(seq, std::memory_order_release);
    return;
  }
  std::lock_guard<std::mutex> lock(g_map_mutex);
  g_map_used.store(true, std::memory_order_release);
  uint64_t& latest = g_latest[query];
  if (latest && older_frame(latest)) g_previous[query] = latest;
  latest = seq;
}

// Renut's render thread only (State().mutex held).
struct RenderSide {
  std::unique_ptr<plume::RenderQueryPool> pool;
  bool pool_failed = false;
  uint32_t next = 0;
  uint64_t open_seq = 0;  // 0 = none
  uint32_t open_first = 0, open_count = 0;
  bool open_broken = false;
  uint64_t last_closed_gen = 0;  // ME3 (2026-12-14, me3_occlusion_queries_kick): the list the last query closed in
} g_rs;

// ---- statistics (the [me3-queries] line) ----------------------------------------------------------------------------
// Readers. kTagUmbra = no reader tag: by elimination Umbra's command 6 (see the header).
constexpr int kTagUmbra = 0, kTagPrim = 1, kTagPrim2 = 2, kTagShadow = 3, kTags = 4;
constexpr const char* kTagNames[kTags] = {"umbra cmd 6 (untagged)", "82A12140 prim (tag 2)",
                                          "82807130 prim (tag 2b)", "82A05438 shadow (tags 3/4)"};
thread_local int t_tag = kTagUmbra;
// Outcomes of a read.
enum Outcome : int {
  kOutUnknown,   // no issue of the query known (never issued since start, or its record was reused)
  kOutNoDraws,   // closed with no host draw (nothing drawn between BEGIN and END)
  kOutBroken,    // BEGIN without END, ring wrap inside it, or no host pool
  kOutLateSame,  // not on the GPU yet, issued in the frame being built (never waited for)
  kOutLate,      // an earlier frame's, not ready within the wait
  kOutNonzero,   // a real GPU count > 0
  kOutZero,      // a real GPU count of 0 (occluded)
  kOutCount
};
std::atomic<uint64_t> st_tag[kTags][kOutCount];
std::atomic<uint64_t> st_tag_waits[kTags], st_tag_wait_us[kTags];
std::atomic<uint64_t> st_nowait_visible{0}, st_nowait_shadow{0};
std::atomic<uint64_t> st_begun{0}, st_ended{0}, st_draws{0}, st_cut_overrides{0}, st_init_views{0}, st_cuts{0};
std::atomic<uint64_t> st_age_ready[4];  // real answers by the query's age in frames (0, 1, 2, 3+)
// ME3 (2026-12-14, query-wait measurement): each wait by where its query was when the wait began: 0 its END not yet
// recorded by Renut's render thread, 1 recorded but its command list not handed to the GPU yet, 2 on the GPU (the GPU has
// not reached it); count and microseconds, by the half of the in-run A/B target 183 (0 off, 1 on: EarlySubmitOn) and
// per half the InitViews frames, for "ms waited a frame".
constexpr int kWaitWhere = 3;
std::atomic<uint64_t> st_wait_where[2][kWaitWhere], st_wait_where_us[2][kWaitWhere], st_half_frames[2];
std::atomic<bool> g_first_logged[kTags][2];  // the first real zero / nonzero count of each reader (one line each)
// ME3 (2026-12-13, occlusion queries port): Umbra's same-call reads cannot have a GPU result (see the header), so
// me3_occlusion_raster.cpp's mode-1 comparison would see only "visible". Diagnostic only (no answer changes): the issues
// of those reads are kept and their GPU counts tallied when they arrive (drained at InitViews, a frame or more later),
// for the [me3-queries] line's "umbra one frame late" figures. Outcomes: zero, nonzero, no host draw, broken or reused,
// still not ready after kUmbraLateFrames frames, dropped (ring full).
constexpr uint32_t kUmbraLateRing = 4096;
constexpr uint64_t kUmbraLateFrames = 8;
enum UmbraLate : int { kULZero, kULNonzero, kULNoDraws, kULBroken, kULNeverReady, kULDropped, kULCount };
std::mutex g_umbra_late_mutex;
std::vector<uint64_t> g_umbra_late;  // seqs waiting for their GPU result
std::atomic<uint64_t> st_umbra_late[kULCount];
// Only populated in shadow audit mode. Keep the issue serial with the bit,
// so a recycled handle or ring slot can never inherit a prediction.
struct Prediction {
  uint64_t serial;
  Me3BoxAudit box;
};
Prediction g_prediction[kUmbraLateRing]{};  // protected by g_umbra_late_mutex
std::atomic<uint64_t> g_border[2][2]{};  // [one pixel interior / extra tile][GPU nonzero]
unsigned g_misses = 0;
std::atomic<uint64_t> g_agreement[2][2]{};  // [CPU hidden][GPU nonzero]

bool Enabled() {
  int e = g_enabled.load(std::memory_order_relaxed);
  if (e < 0) {
    e = REXCVAR_GET(me3_occlusion_queries) ? 1 : 0;
    g_enabled.store(e, std::memory_order_relaxed);
    REXLOG_INFO("[me3-queries] me3_occlusion_queries {}: {}", e ? "on" : "off",
                e ? "UE3's occlusion queries get host GPU counts (wait " +
                        std::to_string(REXCVAR_GET(me3_occlusion_queries_wait_us)) + " us, cut visible frames " +
                        std::to_string(REXCVAR_GET(me3_occlusion_queries_cut_visible_frames)) + ")"
                  : std::string("every occlusion query answers visible (the old stub)"));
  }
  return e != 0;
}

// ---- Renut's render thread (State().mutex held) -----------------------------------------------------------------
void CloseOpenLocked(bool broken) {
  if (!g_rs.open_seq) return;
  Record& r = g_records[g_rs.open_seq & (kRecords - 1)];
  if (r.seq.load(std::memory_order_relaxed) == g_rs.open_seq) {
    r.first.store(g_rs.open_first, std::memory_order_relaxed);
    r.count.store(g_rs.open_count, std::memory_order_relaxed);
    r.list_gen.store(Video::ListGenerationLocked(), std::memory_order_relaxed);
    r.state.store(broken || g_rs.open_broken ? kBroken : kClosed, std::memory_order_release);
  }
  if (!broken && g_rs.open_count) g_rs.last_closed_gen = Video::ListGenerationLocked();
  g_rs.open_seq = 0;
}

// ME3 (2026-12-14, me3_occlusion_queries_kick; render/draw.cpp g_occlusion_kick_wanted): a query with host draws closed
// in the open list and no query is open now. A kick starts a new list (a new generation), so this is true once a batch.
bool KickWanted() {
  static const bool on = REXCVAR_GET(me3_occlusion_queries_kick) && IsDeko3D();
  return on && !g_rs.open_seq && g_rs.last_closed_gen != 0 && g_rs.last_closed_gen == Video::ListGenerationLocked();
}

void BeginLocked(uint64_t seq) {
  CloseOpenLocked(true);  // a BEGIN without END before it: that one is not answered from the GPU
  if (!g_rs.pool && !g_rs.pool_failed) {
    plume::RenderDevice* device = State().device.get();
    g_rs.pool = device ? device->createOcclusionQueryPool(kPoolSize) : nullptr;
    g_rs.pool_failed = !g_rs.pool;
    g_pool.store(g_rs.pool.get(), std::memory_order_release);
    g_pool_state.store(g_rs.pool ? 1 : 2, std::memory_order_relaxed);
    REXLOG_INFO("[me3-queries] host occlusion query pool ({} queries, back end {}): {}", kPoolSize,
                IsDeko3D() ? "deko3d" : "Vulkan/D3D12",
                g_rs.pool ? "created" : "NOT available (every occlusion query answers visible)");
  }
  g_rs.open_seq = seq;
  g_rs.open_first = g_rs.next;
  g_rs.open_count = 0;
  g_rs.open_broken = !g_rs.pool;
}

void EndLocked(uint64_t seq) {
  if (g_rs.open_seq == seq) CloseOpenLocked(false);
}

uint32_t BeforeDraw(plume::RenderCommandList* cmd) {
  if (!g_rs.open_seq || !g_rs.pool || g_rs.open_broken) return UINT32_MAX;
  uint32_t index = g_rs.next;
  if (index >= kPoolSize) {
    index = 0;
    if (g_rs.open_count)  // the issue's queries must be contiguous
      g_rs.open_broken = true;
    else
      g_rs.open_first = 0;
    if (g_rs.open_broken) return UINT32_MAX;
  }
  g_rs.next = index + 1;
  g_rs.pool->resetOcclusion(index, 1);
  cmd->beginOcclusionQuery(g_rs.pool.get(), index);
  ++g_rs.open_count;
  st_draws.fetch_add(1, std::memory_order_relaxed);
  return index;
}

void AfterDraw(plume::RenderCommandList* cmd, uint32_t index) { cmd->endOcclusionQuery(g_rs.pool.get(), index); }

// The render thread's half of a carried END / BEGIN (render_thread::SetCarriedOp; State().mutex held).
void CarriedOcclusion(uint64_t end_seq, uint64_t begin_seq) {
  if (end_seq) EndLocked(end_seq);
  if (begin_seq) BeginLocked(begin_seq);
}

// ---- the readers (UE3's render thread) ----------------------------------------------------------------------------
// A host sample count as the guest's (me3_occlusion_queries_scale): never 0 for a non-zero count (visible stays visible).
uint32_t GuestCount(uint64_t host_samples) {
  if (!host_samples) return 0;
  static const int32_t fixed = REXCVAR_GET(me3_occlusion_queries_scale);
  double k = double(fixed);
  if (fixed <= 0) {
    const double f = double(ResolutionScale().Factor());  // host size / guest size (2/3 at 480p)
    k = f > 0.0 ? 1.0 / (f * f) : 1.0;
  }
  const double guest = std::round(double(host_samples) * k);
  return uint32_t(std::clamp(guest, 1.0, double(0x7FFFFFFFu)));
}

void NoteWait(int tag, uint64_t us) {
  st_tag_waits[tag].fetch_add(1, std::memory_order_relaxed);
  st_tag_wait_us[tag].fetch_add(us, std::memory_order_relaxed);
}

// The GPU count of issue 'seq' if it is there now (no wait).
bool PreviousCount(uint64_t seq, uint32_t& count) {
  if (!seq) return false;
  const Record& r = g_records[seq & (kRecords - 1)];
  if (r.seq.load(std::memory_order_acquire) != seq || r.state.load(std::memory_order_acquire) != kClosed) return false;
  plume::RenderQueryPool* pool = g_pool.load(std::memory_order_acquire);
  const uint32_t first = r.first.load(std::memory_order_relaxed), n_all = r.count.load(std::memory_order_relaxed);
  if (!pool || n_all == 0) return false;
  uint64_t samples[64];
  uint64_t sum = 0;
  for (uint32_t done = 0; done < n_all;) {
    const uint32_t n = std::min<uint32_t>(n_all - done, 64);
    if (!pool->occlusionResults(first + done, n, samples)) return false;
    for (uint32_t i = 0; i < n; ++i) sum += samples[i];
    done += n;
  }
  if (r.seq.load(std::memory_order_acquire) != seq) return false;  // reused while reading (a ring wrap)
  count = GuestCount(sum);
  return true;
}

// ---- me3_occlusion_no_wait (ME3 2026-12-23) -----------------------------------------------------------------------
// What is known of each object the game asks about. UE3's render thread only (another thread's reads keep the wait).
struct ObjectKey {
  uint32_t a = 0, b = 0, c = 0;
  bool operator==(const ObjectKey& o) const { return a == o.a && b == o.b && c == o.c; }
};
struct ObjectKeyHash {
  size_t operator()(const ObjectKey& k) const {
    uint64_t h = (uint64_t(k.a) << 32 | k.b) * 0x9E3779B97F4A7C15ull;
    h = (h ^ (h >> 29) ^ k.c) * 0xBF58476D1CE4E5B9ull;
    return size_t(h ^ (h >> 32));
  }
};
struct ObjectSeen {
  struct Pending { uint64_t seq = 0; uint8_t given = 0; };  // given: 1 hidden, 2 visible
  Pending pending[4];        // the last issues answered without their counts (the GPU can be more than a frame behind)
  uint64_t issue_frame = 0;  // of the last known count
  uint64_t read_frame = 0;
  uint32_t count = 0;
  uint8_t zeros = 0;  // known zero counts in a row
  bool known = false;
};
std::unordered_map<ObjectKey, ObjectSeen, ObjectKeyHash> g_objects;
thread_local ObjectKey t_object;  // the object of the read now running (the reader hooks); a = 0: none
std::atomic<uint64_t> st_nw_visible{0}, st_nw_hidden{0}, st_nw_drawn{0};  // late answers: known visible / hidden / not known: drawn
std::atomic<uint64_t> st_nw_check[2][2];  // [given visible][the GPU's count > 0], when it came
std::atomic<uint64_t> st_nw_unchecked{0};

bool CameraNear(uint64_t then, uint64_t now, float rot, float move);
extern std::atomic<uint64_t> g_cut_frame;  // below

void ObjectKnown(ObjectSeen& o, uint32_t count, uint64_t issue_frame) {
  if (o.known && issue_frame <= o.issue_frame) return;  // read twice in a frame
  o.known = true;
  o.issue_frame = issue_frame;
  o.count = count;
  o.zeros = count ? 0 : uint8_t(std::min<int>(o.zeros + 1, 100));
}

ObjectSeen* ObjectOfRead(int tag) {
  static const bool on = REXCVAR_GET(me3_occlusion_no_wait);
  if (!on || tag == kTagUmbra || !t_object.a) return nullptr;
  static const std::thread::id owner = std::this_thread::get_id();
  if (std::this_thread::get_id() != owner) return nullptr;
  const uint64_t now = g_sa2_game_frames.load(std::memory_order_relaxed);
  if (g_objects.size() > 8192) {
    for (auto it = g_objects.begin(); it != g_objects.end();)
      it = now - it->second.read_frame > 120 ? g_objects.erase(it) : std::next(it);
    if (g_objects.size() > 8192) g_objects.clear();
  }
  ObjectSeen& o = g_objects[t_object];
  o.read_frame = now;
  return &o;
}

// The answer for a read whose count ('seq') is not there yet.
uint32_t LateAnswer(ObjectSeen& o, uint64_t seq, int tag, int& outcome) {
  // Oldest first: ObjectKnown takes only newer frames, and zeros count in order.
  ObjectSeen::Pending* slot = nullptr;
  for (;;) {
    ObjectSeen::Pending* oldest = nullptr;
    for (ObjectSeen::Pending& p : o.pending)
      if (p.seq && p.seq != seq && (!oldest || p.seq < oldest->seq)) oldest = &p;
    if (!oldest) break;
    const uint64_t frame = g_records[oldest->seq & (kRecords - 1)].frame.load(std::memory_order_relaxed);
    uint32_t count = 0;
    if (!PreviousCount(oldest->seq, count)) break;  // the later ones are not there either
    ObjectKnown(o, count, frame);
    st_nw_check[oldest->given == 2][count != 0].fetch_add(1, std::memory_order_relaxed);
    oldest->seq = 0;
  }
  for (ObjectSeen::Pending& p : o.pending) {
    if (p.seq == seq) { slot = &p; break; }
    if (!slot || p.seq < slot->seq) slot = &p;  // a free one (0) or the oldest
  }
  if (slot->seq && slot->seq != seq) st_nw_unchecked.fetch_add(1, std::memory_order_relaxed);
  slot->seq = seq;
  const uint64_t now = g_sa2_game_frames.load(std::memory_order_relaxed);
  const bool fresh = o.known && now - o.issue_frame <= 4;
  if (fresh && !o.count && o.zeros >= 2 && g_cut_frame.load(std::memory_order_relaxed) <= o.issue_frame &&
      CameraNear(o.issue_frame, now, 0.1f, 100.0f)) {
    slot->given = 1;
    outcome = kOutZero;
    st_nw_hidden.fetch_add(1, std::memory_order_relaxed);
    return 0;
  }
  slot->given = 2;
  outcome = kOutNonzero;
  if (fresh && o.count) {
    st_nw_visible.fetch_add(1, std::memory_order_relaxed);
    return o.count;
  }
  st_nw_drawn.fetch_add(1, std::memory_order_relaxed);
  // One sample: drawn, but a lens flare (scaled by its source's share of the screen) does not flash.
  return tag == kTagShadow ? kVisible : 1u;
}

// The guest count for the latest issue of 'query', or kVisible when it cannot be answered from the GPU. A query of the
// frame being built is never waited for; an earlier frame's up to wait_us (unless me3_occlusion_queries_nowait_*
// answers it from the previous frame's issue first).
uint32_t Answer(uint32_t query, int tag, int32_t wait_us, int& outcome, uint64_t& seq_out) {
  uint64_t seq = 0, previous = 0;
  QueryIssues(query, seq, previous);
  seq_out = seq;
  Record& r = g_records[seq & (kRecords - 1)];
  if (!seq || r.seq.load(std::memory_order_acquire) != seq) {
    outcome = kOutUnknown;
    return kVisible;
  }
  plume::RenderQueryPool* pool = g_pool.load(std::memory_order_acquire);
  const uint64_t age = g_sa2_game_frames.load(std::memory_order_relaxed) - r.frame.load(std::memory_order_relaxed);
  const uint32_t age_slot = uint32_t(std::min<uint64_t>(age, 3));
  ObjectSeen* const object = ObjectOfRead(tag);  // ME3 (2026-12-23, me3_occlusion_no_wait)
  std::chrono::steady_clock::time_point start{};
  bool waiting = false;
  int where = 0;  // ME3 (2026-12-14): the query's place when the wait began (st_wait_where)
  const int half = banjo::renut_gpu::EarlySubmitOn() ? 1 : 0;
  const auto note_wait = [&](uint64_t us) {
    NoteWait(tag, us);
    st_wait_where[half][where].fetch_add(1, std::memory_order_relaxed);
    st_wait_where_us[half][where].fetch_add(us, std::memory_order_relaxed);
  };
  uint64_t samples[64];
  for (;;) {
    const uint32_t state = r.state.load(std::memory_order_acquire);
    if (state == kBroken) {
      outcome = kOutBroken;
      return kVisible;
    }
    if (state == kClosed) {
      const uint32_t first = r.first.load(std::memory_order_relaxed), count = r.count.load(std::memory_order_relaxed);
      if (count == 0) {
        outcome = kOutNoDraws;
        return kVisible;
      }
      if (!pool) {
        outcome = kOutBroken;
        return kVisible;
      }
      uint64_t sum = 0;
      bool ready = true;
      for (uint32_t done = 0; ready && done < count;) {
        const uint32_t n = std::min<uint32_t>(count - done, 64);
        ready = pool->occlusionResults(first + done, n, samples);
        for (uint32_t i = 0; ready && i < n; ++i) sum += samples[i];
        done += n;
      }
      // The record may have been reused while reading (a ring wrap): then not trusted.
      if (ready && r.seq.load(std::memory_order_acquire) == seq) {
        st_age_ready[age_slot].fetch_add(1, std::memory_order_relaxed);
        if (waiting)
          note_wait(uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                                 std::chrono::steady_clock::now() - start).count()));
        const uint32_t guest = GuestCount(sum);
        outcome = guest ? kOutNonzero : kOutZero;
        if (object) {
          ObjectKnown(*object, guest, r.frame.load(std::memory_order_relaxed));
          for (ObjectSeen::Pending& p : object->pending) p.seq = 0;
        }
        if (!g_first_logged[tag][guest ? 1 : 0].exchange(true, std::memory_order_relaxed))
          REXLOG_INFO("[me3-queries] first real GPU count {} for reader {}: {} (host samples {} in {} host draws, "
                      "query {:08X}, age {} frames)",
                      guest ? "> 0" : "= 0", kTagNames[tag], guest, sum, count, query, age);
        return guest;
      }
    }
    if (wait_us <= 0 || age == 0) {
      outcome = age == 0 ? kOutLateSame : kOutLate;
      return kVisible;
    }
    if (object && !waiting && banjo::renut_gpu::Me3AbTargetOn(255)) return LateAnswer(*object, seq, tag, outcome);
    // ME3 (2026-12-13, me3_occlusion_queries_nowait_*): before the first wait, the previous frame's answer.
    if (!waiting) {
      static const bool nowait_visible = REXCVAR_GET(me3_occlusion_queries_nowait_visible);
      static const bool nowait_shadows = REXCVAR_GET(me3_occlusion_queries_nowait_shadows);
      uint32_t prev_count = 0;
      if ((nowait_visible || (nowait_shadows && tag == kTagShadow)) && PreviousCount(previous, prev_count)) {
        if (nowait_visible && prev_count) {
          st_nowait_visible.fetch_add(1, std::memory_order_relaxed);
          outcome = kOutNonzero;
          return prev_count;
        }
        if (nowait_shadows && tag == kTagShadow && prev_count == 0) {
          st_nowait_shadow.fetch_add(1, std::memory_order_relaxed);
          outcome = kOutZero;
          return 0;
        }
      }
    }
    const auto now = std::chrono::steady_clock::now();
    if (!waiting) {
      waiting = true;
      start = now;
      if (state == kClosed)
        where = Video::SubmittedGeneration() < r.list_gen.load(std::memory_order_relaxed) ? 1 : 2;
    } else if (now - start > std::chrono::microseconds(wait_us)) {
      note_wait(uint64_t(wait_us));
      outcome = kOutLate;
      return kVisible;
    }
    std::this_thread::yield();
  }
}

// ---- Umbra's same-call reads, tallied late (diagnostic; see g_umbra_late) --------------------------------------------
void UmbraLatePush(uint64_t seq) {
  std::lock_guard<std::mutex> lock(g_umbra_late_mutex);
  if (g_umbra_late.size() >= kUmbraLateRing) {
    st_umbra_late[kULDropped].fetch_add(1, std::memory_order_relaxed);
    return;
  }
  g_umbra_late.push_back(seq);
}

// UE3's render thread (InitViews): every kept issue whose GPU result has arrived is counted and dropped.
void UmbraLateDrain() {
  std::lock_guard<std::mutex> lock(g_umbra_late_mutex);
  if (g_umbra_late.empty()) return;
  plume::RenderQueryPool* pool = g_pool.load(std::memory_order_acquire);
  const uint64_t frames = g_sa2_game_frames.load(std::memory_order_relaxed);
  uint64_t samples[64];
  size_t keep = 0;
  for (size_t i = 0; i < g_umbra_late.size(); ++i) {
    const uint64_t seq = g_umbra_late[i];
    Record& r = g_records[seq & (kRecords - 1)];
    uint64_t sum = 0;
    int result = -1;  // -1: keep waiting
    if (r.seq.load(std::memory_order_acquire) != seq) {
      result = kULBroken;  // reused (a ring wrap)
    } else {
      const uint32_t state = r.state.load(std::memory_order_acquire);
      if (state == kBroken || (state == kClosed && !pool)) {
        result = kULBroken;
      } else if (state == kClosed) {
        const uint32_t first = r.first.load(std::memory_order_relaxed), count = r.count.load(std::memory_order_relaxed);
        if (count == 0) {
          result = kULNoDraws;
        } else {
          bool ready = true;
          for (uint32_t done = 0; ready && done < count;) {
            const uint32_t n = std::min<uint32_t>(count - done, 64);
            ready = pool->occlusionResults(first + done, n, samples);
            for (uint32_t k = 0; ready && k < n; ++k) sum += samples[k];
            done += n;
          }
          if (ready && r.seq.load(std::memory_order_acquire) == seq) result = sum ? kULNonzero : kULZero;
        }
      }
      if (result < 0 && frames - r.frame.load(std::memory_order_relaxed) > kUmbraLateFrames) result = kULNeverReady;
    }
    if (result < 0)
      g_umbra_late[keep++] = seq;
    else {
      st_umbra_late[result].fetch_add(1, std::memory_order_relaxed);
      if (result == kULZero || result == kULNonzero) {
        const auto& p = g_prediction[seq % kUmbraLateRing];
        if ((p.serial >> 1) != seq) continue;
        const bool hidden = p.serial & 1, visible = result == kULNonzero;
        g_agreement[hidden][visible].fetch_add(1, std::memory_order_relaxed);
        const auto& b = p.box;
        if (hidden && b.view) {
          if (b.interior) ++g_border[0][visible];
          if (b.ring) ++g_border[1][visible];
          if (visible && g_misses < 32) {
            ++g_misses;
            REXLOG_INFO("[me3-raster-miss] issue {} view {} GPU {} samples {} draws, rect {:.2f},{:.2f}..{:.2f},{:.2f} "
                        "W {:.2f} ratio {:.3f} verts {} tris {} interior {} ring {} worker {} early {}",
                        seq, b.view, sum, r.count.load(), b.left, b.top, b.right, b.bottom,
                        b.nearW, b.ratio, b.verts, b.tris, b.interior, b.ring, b.worker, b.early);
            if (b.owner_known)
              REXLOG_INFO("[me3-raster-miss-owner] issue {} mesh {:08X} id {} psi {:08X} list {} lod {} cull {} tris {} "
                          "world box ({:.1f},{:.1f},{:.1f})-({:.1f},{:.1f},{:.1f})",
                          seq, b.owner_mesh, b.owner_id, b.owner_psi, b.owner_list, int(b.owner_lod), b.owner_cull,
                          b.owner_tris, b.owner_lo[0], b.owner_lo[1], b.owner_lo[2], b.owner_hi[0], b.owner_hi[1],
                          b.owner_hi[2]);
          }
        }
      }
    }
  }
  g_umbra_late.resize(keep);
}

// ---- camera cuts (me3_occlusion_queries_cut_visible_frames; UE3's render thread, InitViews) --------------------------
std::atomic<uint64_t> g_cut_frame{0};  // the game frame of the last camera cut (0: none yet)
Me2OcclusionViewHistory g_view_history;
uint64_t g_observed_frame = ~uint64_t(0);
uint64_t g_half_frame_seen = ~uint64_t(0);  // ME3 (2026-12-14): UE3's render thread only
float g_main_area = 0.0f;
uint64_t g_main_area_frame = 0;

int32_t CutVisibleFrames() {
  static const int32_t n = REXCVAR_GET(me3_occlusion_queries_cut_visible_frames);
  return n;
}

void LatentNoteView(const Me2OcclusionView& v, uint64_t frame, bool cut);  // me3_umbra_latent (below)
int LatentMode();
void CpuNoteView(const uint8_t* base, uint32_t view, uint64_t frame, const Me2OcclusionView& current);

// ME3 (2026-12-25, Shepard's cabin): a reflection is drawn before the player's view, from the same scene and nearly as large (1024 x 720
// against 1280 x 720). Taken for the camera, it gave objects 'hidden' answers of the mirror (things vanished on slow turns), and two "main"
// views a frame could leave out both of Umbra's searches at once and stop the game. A mirrored view matrix has a negative determinant.
bool MirroredView(const uint8_t* base, uint32_t view) {
  float m[9];
  for (unsigned i = 0; i < 9; ++i) m[i] = LoadF(base, view + 0x60 + 4 * (i / 3 * 4 + i % 3));
  return m[0] * (m[4] * m[8] - m[5] * m[7]) - m[1] * (m[3] * m[8] - m[5] * m[6]) + m[2] * (m[3] * m[7] - m[4] * m[6]) < 0.0f;
}
bool OneMainView() {
  static const bool on = REXCVAR_GET(me3_main_view_only);
  return on;
}

// The renderer's first view (InitViews r3 = FSceneRenderer: views TArray +0x50 / +0x54, 0xFE0 bytes a view; view +0x60
// ViewMatrix, +0xA0 ProjectionMatrix, +0x3C / +0x40 SizeX / SizeY as floats, read so by sub_82A12140). Only the main
// view (the largest seen lately) and once a frame: scene captures (smaller views) would look like a cut every frame.
void ObserveCamera(const uint8_t* base, uint32_t renderer) {
  if ((CutVisibleFrames() <= 0 && !LatentMode()) || !Readable(renderer, 0x58)) return;
  const int32_t views = int32_t(LoadBE(base, renderer + 0x54));
  const uint32_t view = LoadBE(base, renderer + 0x50);
  if (views <= 0 || views > 16 || !Readable(view, 0xFE0)) return;
  const uint64_t frame = g_sa2_game_frames.load(std::memory_order_relaxed);
  if (frame == g_observed_frame) return;
  if (OneMainView() && MirroredView(base, view)) return;
  const float sx = LoadF(base, view + 0x3C), sy = LoadF(base, view + 0x40);
  const float area = sx * sy;
  if (!std::isfinite(area) || area <= 0.0f) return;
  if (area >= g_main_area || frame - g_main_area_frame > 120) {
    g_main_area = area;
  } else if (area < 0.5f * g_main_area) {
    return;  // a smaller view (scene capture, portrait): not the camera the player sees
  }
  g_main_area_frame = frame;
  g_observed_frame = frame;
  Me2OcclusionView current;
  for (unsigned i = 0; i < 16; ++i) {
    current.view[i] = LoadF(base, view + 0x60 + 4 * i);
    current.projection[i] = LoadF(base, view + 0xA0 + 4 * i);
  }
  static const float cut_rot = float(REXCVAR_GET(me3_occlusion_queries_cut_rot));
  static const float spike = float(REXCVAR_GET(me3_occlusion_queries_cut_spike_factor));
  g_view_history.rot_cut = cut_rot;
  g_view_history.spike_factor = spike;
  const unsigned reason = g_view_history.Observe(current, frame);
  LatentNoteView(current, frame, (reason & ~unsigned(Me2OcclusionViewHistory::kProjection)) != 0);  // ME3 (2026-12-22, me3_umbra_latent): the camera rules' view history
  CpuNoteView(base, view, frame, current);  // ME3 (2026-12-22, me3_umbra_cpu): the depth grid's camera
  // A cut is the camera turning or moving at once (or a frame gap), not a projection change alone (ME2 run 6: most
  // detections were zooms / FOV moves with the camera in place).
  if (reason & (Me2OcclusionViewHistory::kRotation | Me2OcclusionViewHistory::kPosition |
                Me2OcclusionViewHistory::kGap | Me2OcclusionViewHistory::kSpike)) {
    g_cut_frame.store(frame, std::memory_order_relaxed);
    st_cuts.fetch_add(1, std::memory_order_relaxed);
    static uint64_t window = 0;
    static unsigned lines = 0;
    if (window != frame / 300) {
      window = frame / 300;
      lines = 0;
    }
    if (lines++ < 10)
      REXLOG_INFO("[me3-queries-camera] frame {} camera cut (reason bits {}: 1 rotation, 2 position, 16 gap, 32 "
                  "spike): UE3's 'no pixels' reads answer visible for {} frames; {} so answered so far",
                  frame, reason, CutVisibleFrames(), st_cut_overrides.load(std::memory_order_relaxed));
  }
}

// ---- me3_umbra_latent (ME3 2026-12-22; a port of Lazarus's me2_occlusion_umbra_latent) ------------------------------
// Everything here runs on UE3's render thread: the probe logged commands 5 / 6, the per-view call and InitViews on
// 'RenderingThread', and Umbra's views loop sub_82AC56D0 is called only from InitViews sub_82A098C0, after the camera
// observer above (so this frame's view is kept before Umbra's first test). ME2 -> ME3: ME2 keyed each test at opcode 131
// (its geometry), queued it at 129 (END) and answered it at 130 (the read); ME3's command 5 (sub_82AC4760) issues the
// whole batch and command 6 reads it. So each batch is planned before command 5 (Me3UmbraLatentBefore: keys, retest /
// CPU skips) and its issues taken after it (Me3UmbraLatentAfter), from me3_occlusion_raster.cpp's hook; GetData finds
// the test again by its query object (issue record +1 holder -> [holder]; ME3's query objects are pooled, so only an
// issue made by this batch counts). Same key (Lazarus's key 3: the test box's centre, 8 units; every ME3 test seen so
// far is an 8-vertex 12-triangle box), same fixed slot table, same confirmation and camera rules, same Contains check.
//
// Skipped tests (me3_umbra_retest_frames / _occluded, me3_umbra_cpu 2): command 5 reads its count once
// (sub_82FF67A0: [impl+0x1B4]) and fetches record i at [impl+0x118C] + ([impl+0x1B8] + i) * 0x15 (sub_82FF6800); each
// test AddRefs its query, BEGINs it, draws the box, ENDs it and Releases it (kick every 10th). The kept records are
// copied to the front of the batch and the count lowered for the original, then the bytes and the count are put back
// before command 6 (which reads the result records [impl+0x1194], one per test, the same holders). A skipped test's
// query keeps its older issue (possibly another box's), so its read never goes to Answer(): it gets the answer kept here.
// Not ported: the CPU depth grid's reprojection into the current camera, hole filling, hull, hold and debounce
// (Lazarus's last grid tuning was me2_occlusion_cpu_oldview = true; it then shipped its rasterizer as the CPU source,
// which is ME3's me3_occlusion_cpu), the flip / wall / door traces.
int LatentMode() {
  static const int mode = [] {
    const int m = REXCVAR_GET(me3_umbra_latent);
    if (m && !Enabled()) {
      REXLOG_INFO("[me3-umbra-latent] me3_umbra_latent {} ignored: me3_occlusion_queries is off", m);
      return 0;
    }
    if (m)
      REXLOG_INFO("[me3-umbra-latent] mode {} ({}); frames {}, confirm {}, rot {}, move {}, turn {} ({} frames), still "
                  "{} frames ({} / {}); retest visible every {} frames, occluded every {}; CPU depth grid {} ({})",
                  m, m == 1 ? "shadow: Umbra still gets 'visible'" : "Umbra answered from earlier frames' GPU counts",
                  REXCVAR_GET(me3_umbra_latent_frames), REXCVAR_GET(me3_umbra_latent_confirm),
                  REXCVAR_GET(me3_umbra_latent_rot), REXCVAR_GET(me3_umbra_latent_move),
                  REXCVAR_GET(me3_umbra_latent_turn), REXCVAR_GET(me3_umbra_latent_turn_frames),
                  REXCVAR_GET(me3_umbra_latent_still_frames), REXCVAR_GET(me3_umbra_latent_still_rot),
                  REXCVAR_GET(me3_umbra_latent_still_move), REXCVAR_GET(me3_umbra_retest_frames),
                  REXCVAR_GET(me3_umbra_retest_occluded), REXCVAR_GET(me3_umbra_cpu),
                  REXCVAR_GET(me3_umbra_cpu) == 2   ? "answers its decided tests, no box drawn"
                  : REXCVAR_GET(me3_umbra_cpu) == 1 ? "compared with the GPU counts only"
                                                     : "off");
    return m;
  }();
  return mode;
}
int CpuMode() {
  static const int mode = LatentMode() ? REXCVAR_GET(me3_umbra_cpu) : 0;
  return mode;
}
// 2026-12-22 (second pass): in the off half of A/B 208 the whole feature is idle (no keys, no collection, no grid, no
// skips), so 208 measures the net gain. A batch planned in the on half keeps its answers if the half changes before its
// reads (the plan is latched per command-5 call).
bool LatentActive() {
  return LatentMode() && (LatentMode() != 2 || banjo::renut_gpu::Me3UmbraLatentAbOn());
}

// The main view of each frame (ObserveCamera), for the camera rules.
struct LatViewAt {
  uint64_t frame = ~uint64_t(0);
  uint64_t epoch = 0;
  uint64_t shot = 0;  // as the epoch, but a zoom (only the projection changed) does not begin a new one
  Me2OcclusionView v;
};
constexpr uint32_t kLatViewHist = 256;
LatViewAt g_lat_view[kLatViewHist];
uint64_t g_lat_view_latest = ~uint64_t(0);
uint64_t g_shot = 1;

void LatentNoteView(const Me2OcclusionView& v, uint64_t frame, bool cut) {
  g_shot += cut;
  LatViewAt& e = g_lat_view[frame & (kLatViewHist - 1)];
  e.frame = frame;
  e.epoch = g_view_history.epoch;
  e.shot = g_shot;
  e.v = v;
  g_lat_view_latest = frame;
}
const LatViewAt* LatViewEntry(uint64_t f) {
  const LatViewAt& e = g_lat_view[f & (kLatViewHist - 1)];
  return e.frame == f ? &e : nullptr;
}
const Me2OcclusionView* LatView(uint64_t f) {
  const LatViewAt* e = LatViewEntry(f);
  return e ? &e->v : nullptr;
}

// Is this the view kept for this frame (the player's)? The caller has checked that one was kept.
bool IsKeptView(const uint8_t* base, uint32_t view, uint64_t frame) {
  if (!OneMainView()) return true;
  const Me2OcclusionView* v = LatView(frame);
  if (!v) return false;
  for (unsigned i = 0; i < 16; ++i)
    if (LoadF(base, view + 0x60 + 4 * i) != v->view[i]) return false;
  return true;
}

// How far the camera of 'then' is from that of 'now': the largest change of a rotation element and the distance moved;
// false when either frame's view is not kept.
bool CameraDelta(uint64_t then, uint64_t now, float& rot, float& move) {
  const Me2OcclusionView* a = LatView(then);
  const Me2OcclusionView* b = LatView(now);
  if (!a || !b) return false;
  rot = 0.0f;
  for (int r = 0; r < 3; ++r)
    for (int c = 0; c < 3; ++c) rot = std::max(rot, std::fabs(a->view[r * 4 + c] - b->view[r * 4 + c]));
  float pa[3], pb[3];
  a->Position(pa);
  b->Position(pb);
  const float dx = pa[0] - pb[0], dy = pa[1] - pb[1], dz = pa[2] - pb[2];
  move = std::sqrt(dx * dx + dy * dy + dz * dz);
  return true;
}
bool CameraNear(uint64_t then, uint64_t now, float rot, float move) {
  float r, m;
  return CameraDelta(then, now, r, m) && r <= rot && m <= move;
}

// Whether the box was wholly inside the view of frame 'f' (row vectors: clip = (p, 1) x View x Projection): its GPU
// count then covered all of it, so turning the camera cannot reveal a part the test did not see.
bool BoxOnScreenAt(const Me2OcclusionBounds& b, uint64_t f) {
  if (!b.Valid()) return false;
  const Me2OcclusionView* v = LatView(f);
  if (!v) return false;
  for (unsigned corner = 0; corner < 8; ++corner) {
    const float p[3] = {(corner & 1) ? b.hi[0] : b.lo[0], (corner & 2) ? b.hi[1] : b.lo[1],
                        (corner & 4) ? b.hi[2] : b.lo[2]};
    float e[4], c[4];
    for (int j = 0; j < 4; ++j)
      e[j] = p[0] * v->view[0 * 4 + j] + p[1] * v->view[1 * 4 + j] + p[2] * v->view[2 * 4 + j] + v->view[3 * 4 + j];
    for (int j = 0; j < 4; ++j)
      c[j] = e[0] * v->projection[0 * 4 + j] + e[1] * v->projection[1 * 4 + j] + e[2] * v->projection[2 * 4 + j] +
             e[3] * v->projection[3 * 4 + j];
    if (!(c[3] > 0.0f) || std::fabs(c[0]) > c[3] || std::fabs(c[1]) > c[3]) return false;
  }
  return true;
}
// Whether the box left the screen at some frame after 'then' and before 'now' (8 frames sampled; a frame not kept counts
// as not known: false).
bool BoxLeftScreenSince(const Me2OcclusionBounds& b, uint64_t then, uint64_t now) {
  if (now <= then + 1) return false;
  for (uint64_t k = 1; k <= 8; ++k) {
    const uint64_t f = then + (now - then) * k / 9;
    if (f <= then || f >= now || !LatView(f)) continue;
    if (!BoxOnScreenAt(b, f)) return true;
  }
  return false;
}

// Lazarus's key 3: the box's centre quantized to 8 units (a symmetric conservative expansion keeps it). A lookup hint
// only: a zero count is reused only for a box its counted box contains (Me2OcclusionBounds::Contains).
uint64_t CentreKey(const Me2OcclusionBounds& bounds) {
  if (!bounds.Valid()) return 0;
  uint64_t key = uint64_t(3) << 62;
  for (uint32_t c = 0; c < 3; ++c) {
    const double cell = std::floor((double(bounds.lo[c]) + bounds.hi[c]) / 16.0 + 0.5);
    if (cell < -524288.0 || cell > 524287.0) return 0;  // no wrapping distant volumes onto one centre
    key ^= uint64_t(int64_t(cell) & 0xFFFFF) << (20 * c);
  }
  return key;
}

struct LatentResult {
  uint32_t pixels = 0;      // the answer: the count that last changed it or agreed with it
  uint64_t frame = 0;       // the frame of the newest issue counted
  uint32_t against = 0;     // independent fresh zero-count frames before starting occlusion
  uint64_t zero_frame = 0;  // the last frame counted toward that confirmation
  bool any = false;
  Me2OcclusionBounds bounds;  // the volume of the accepted count
  uint64_t epoch = 0;
  uint64_t issued = 0;  // the frame of the key's last test actually drawn (me3_umbra_retest_*)
};
// Lazarus (2026-10-28): a fixed table, no growth and no clear: a key probes kLatentProbe slots and a new key takes an empty
// one or the one used longest ago.
struct LatentSlot {
  uint64_t key = 0;
  uint64_t seen = 0;  // the frame of the key's last test
  LatentResult res;
  uint64_t skip_occluded = 0;  // the audit: the frame a skipped test of the key was last answered occluded
};
constexpr uint32_t kLatentBits = 15, kLatentProbe = 8;
LatentSlot g_lat_slots[1u << kLatentBits];
alignas(64) uint64_t g_lat_keys[1u << kLatentBits];  // each slot's key: a probe reads one line, not eight slots
uint32_t g_lat_used = 0;

uint32_t LatentHome(uint64_t key) { return uint32_t((key * 0x9E3779B97F4A7C15ull) >> (64 - kLatentBits)); }
uint64_t LatentLastUse(const LatentSlot& s) { return std::max(s.seen, s.res.frame); }
LatentSlot* LatentFind(uint64_t key) {
  const uint32_t home = LatentHome(key);
  for (uint32_t i = 0; i < kLatentProbe; ++i) {
    const uint32_t at = (home + i) & ((1u << kLatentBits) - 1);
    if (g_lat_keys[at] == key) return &g_lat_slots[at];
  }
  return nullptr;
}
LatentSlot& LatentClaim(uint64_t key) {
  const uint32_t home = LatentHome(key);
  if (LatentSlot* s = LatentFind(key)) return *s;
  LatentSlot* victim = nullptr;
  for (uint32_t i = 0; i < kLatentProbe; ++i) {
    LatentSlot& s = g_lat_slots[(home + i) & ((1u << kLatentBits) - 1)];
    if (!victim || (victim->key && (!s.key || LatentLastUse(s) < LatentLastUse(*victim)))) victim = &s;
  }
  if (!victim->key) ++g_lat_used;
  *victim = LatentSlot{};
  victim->key = key;
  g_lat_keys[victim - g_lat_slots] = key;
  return *victim;
}

// me3_umbra_shapes 3: the boxes of a group test (8 vertices each), in a ring; a group's own zero count is a zero of each.
struct ShapeMember {
  uint64_t key = 0;
  Me2OcclusionBounds bounds;
};
struct ShapeMembers {
  uint32_t first = 0, count = 0;
};
constexpr uint32_t kMemberRing = 1u << 15;  // ~10 boxes x ~11 groups x 8 frames are ~900
ShapeMember g_shape_members[kMemberRing];
uint32_t g_shape_member_next = 0;
struct LatentIssue {
  uint64_t seq, key, frame, epoch;  // epoch: the camera's at the issue
  Me2OcclusionBounds bounds;
  uint8_t cpu;  // the CPU depth grid's answer to the same test (me3_umbra_cpu; 7 occluded, 8 visible, else none)
  ShapeMembers members{};
};
std::deque<LatentIssue> g_lat_pending;
// Why a test was not drawn (command 5 skipped it).
enum LatSkip : uint8_t { kSkipNone, kSkipVisible, kSkipOccluded, kSkipCpu };
// The issue each query object got in this frame's batches (GetData finds the key by the query).
struct LatQuery {
  uint64_t batch = 0, frame = 0, seq = 0, key = 0;
  Me2OcclusionBounds bounds;
  uint8_t skip = kSkipNone;
  uint8_t cpu = 0;  // a skipped test's CPU answer (kSkipCpu: 7 occluded)
  uint64_t plan = 0;      // the batch that last planned this query (a second test of it in one batch: both 'visible')
  uint32_t plan_idx = 0;  // ... its plan index
  ShapeMembers members{};
};
std::unordered_map<uint32_t, LatQuery> g_lat_queries;
uint64_t g_lat_batch = 0;
// The audit: what a read answered for an issue (1 visible, 2 occluded), checked when that issue's own count arrives.
constexpr uint32_t kLatPred = 1u << 14;
struct LatPred {
  uint64_t seq = 0;
  uint8_t answer = 0;
};
LatPred g_lat_pred[kLatPred];

std::atomic<uint64_t> st_lat_tests{0}, st_lat_keyed{0}, st_lat_nokey{0}, st_lat_subview{0}, st_lat_noissue{0},
    st_lat_ambiguous{0}, st_lat_repeat{0}, st_lat_collected{0}, st_lat_held{0}, st_lat_dropped{0}, st_lat_reads{0},
    st_lat_unmatched{0}, st_lat_none{0}, st_lat_old{0}, st_lat_moved{0}, st_lat_bounds{0}, st_lat_turn_kept{0},
    st_lat_turn_old{0}, st_lat_still{0}, st_lat_visible{0}, st_lat_hidden{0}, st_lat_given{0}, st_lat_ab_off{0},
    st_lat_real{0};
std::atomic<uint64_t> st_lat_age[5], st_lat_audit[2][2];  // [answered occluded][GPU count nonzero]
// Why a collected count was not taken (ApplyLatentCount), and how many frames after its issue counts arrive.
enum LatTake { kTaken, kTakeEpoch, kTakeOrder, kTakeStale, kTakeConfirm, kTakeKinds };
std::atomic<uint64_t> st_lat_take[kTakeKinds], st_lat_lag[5];
uint64_t g_lat_epoch_reported = 0;
// me3_umbra_shapes (ME3 2026-12-22): a test that is no plain box. Its key is a hash of its vertices and indices (top bits 01,
// CentreKey has 11), so an answer is only used for the very same shape; the bounds serve the camera rules.
constexpr uint32_t kShapeMaxVerts = 128, kShapeMaxTris = 192;
enum ShapeKind { kShapeFlat, kShapeTurned, kShapeOther, kShapeFar, kShapeBad, kShapeKinds };
std::atomic<uint64_t> st_shape_kind[kShapeKinds]{}, st_shape_repeat{0}, st_shape_answer[2]{}, st_shape_audit[2][2][2]{};  // [group][answered hidden][count nonzero]
struct ShapeSize {
  uint32_t verts = 0, tris = 0;
  uint64_t count = 0;
};
ShapeSize g_shape_sizes[8];  // UE3's render thread

// Mode 1: the shapes of three frames in a row, twice, with their GPU counts ('[me3-shape]').
uint64_t g_shape_sample[2] = {};  // the first frame of each
bool ShapeSampled(uint64_t frame) {
  for (const uint64_t f : g_shape_sample)
    if (f && frame >= f && frame < f + 3) return true;
  return false;
}

// Mode 1: how many frames after its last test the very same shape is tested again, and the GPU counts, by size
// (8 / 9-79 / 80+ vertices). UE3's render thread.
struct ShapeSeen {
  uint64_t frame = 0;
  uint32_t cls = 0;
};
std::unordered_map<uint64_t, ShapeSeen> g_shape_seen;
uint64_t g_shape_gap[3][6] = {}, g_shape_count[3][2] = {};
void ShapeSeenNow(uint64_t key, uint32_t nverts, uint64_t frame) {
  if (g_shape_seen.size() > 400000) g_shape_seen.clear();
  const uint32_t cls = nverts == 8 ? 0 : nverts < 80 ? 1 : 2;
  ShapeSeen& s = g_shape_seen[key];
  const uint64_t gap = frame - s.frame;
  ++g_shape_gap[cls][!s.frame ? 0 : gap <= 1 ? 1 : gap <= 10 ? 2 : gap <= 60 ? 3 : gap <= 300 ? 4 : 5];
  s = {frame, cls};
}

inline bool IsShapeKey(uint64_t key) { return (key >> 62) == 1; }
inline bool IsGroupKey(uint64_t key) { return (key >> 61) & 1; }  // several boxes in one test
bool ShapeCheck() {
  static const bool on = REXCVAR_GET(me3_umbra_shapes_check);
  return on;
}
// Tests and game draws a frame, A/B target 226 off / on; the 30 frames after a switch are left out.
struct ShapeHalf {
  uint64_t frames = 0, draws = 0, tests = 0;
} g_shape_half[2];
void ShapeHalfFrame(uint32_t tests) {
  static uint64_t last_frame = 0, last_draws = 0, since = 0, pending = 0;
  static bool last_on = false;
  const uint64_t frame = g_sa2_game_frames.load(std::memory_order_relaxed);
  const bool on = banjo::renut_gpu::Me3AbTargetOn(226);
  if (frame != last_frame) {
    const uint64_t draws = g_me2_draws_total.load(std::memory_order_relaxed);
    if (on != last_on) since = frame;
    else if (frame == last_frame + 1 && frame > since + 30) {
      ++g_shape_half[on].frames;
      g_shape_half[on].draws += draws - last_draws;
      g_shape_half[on].tests += pending;
    }
    last_on = on;
    last_frame = frame;
    last_draws = draws;
    pending = 0;
  }
  pending += tests;
}
int32_t ShapeMode() {
  static const int32_t mode = REXCVAR_GET(me3_umbra_shapes);
  return mode;
}

// The key of one box from its 8 corners (the indices are the same for each), and the box around it.
uint64_t BoxShapeKey(const uint8_t* base, uint32_t verts, Me2OcclusionBounds& bounds) {
  uint64_t h = 0x9E3779B97F4A7C15ull;
  for (uint32_t c = 0; c < 3; ++c) {
    bounds.lo[c] = std::numeric_limits<float>::infinity();
    bounds.hi[c] = -std::numeric_limits<float>::infinity();
  }
  for (uint32_t i = 0; i < 24; ++i) {
    const float v = LoadF(base, verts + 4 * i);
    if (!std::isfinite(v) || std::fabs(v) > 4.0e6f) return 0;
    bounds.lo[i % 3] = std::min(bounds.lo[i % 3], v);
    bounds.hi[i % 3] = std::max(bounds.hi[i % 3], v);
    uint32_t w;
    std::memcpy(&w, base + verts + 4 * i, 4);
    h = (h ^ w) * 0xFF51AFD7ED558CCDull;
    h ^= h >> 32;
  }
  for (uint32_t c = 0; c < 3; ++c)
    if (bounds.lo[c] == bounds.hi[c]) {
      bounds.lo[c] -= 1.0f;
      bounds.hi[c] += 1.0f;
    }
  // Umbra moves the corners a little with the camera, so in motion the exact corners never return (measured 2026-12-22):
  // mode 3 knows a box by its centre, as CentreKey does; NearlyContains then compares the sizes.
  if (ShapeMode() == 3) {
    const uint64_t centre = CentreKey(bounds);
    return centre ? (centre & ((uint64_t(1) << 60) - 1)) | (uint64_t(1) << 62) : 0;
  }
  return (h >> 3) | (uint64_t(1) << 62);
}

// Whether 'now' is the counted box, give or take 1 % of its size and one unit a side (and not a much smaller one, which
// would be another object of the same centre).
bool NearlyContains(const Me2OcclusionBounds& counted, const Me2OcclusionBounds& now) {
  if (!counted.Valid() || !now.Valid()) return false;
  for (int c = 0; c < 3; ++c) {
    const float size = counted.hi[c] - counted.lo[c], slack = 1.0f + 0.01f * size;
    if (now.lo[c] < counted.lo[c] - slack || now.hi[c] > counted.hi[c] + slack) return false;
    if (now.hi[c] - now.lo[c] < 0.8f * size - 2.0f) return false;
  }
  return true;
}
// me3_umbra_shapes_check: how far a side of the box moved since the key's counted box, as a share of its size:
// 0 / <0.1 % / <1 % / <5 % / more.
std::atomic<uint64_t> st_shape_shift[5]{};
void ShapeShift(const Me2OcclusionBounds& counted, const Me2OcclusionBounds& now) {
  float most = 0.0f;
  for (int c = 0; c < 3; ++c) {
    const float size = std::max(1.0f, counted.hi[c] - counted.lo[c]);
    most = std::max(most, std::max(std::fabs(now.lo[c] - counted.lo[c]), std::fabs(now.hi[c] - counted.hi[c])) / size);
  }
  st_shape_shift[most == 0.0f ? 0 : most < 0.001f ? 1 : most < 0.01f ? 2 : most < 0.05f ? 3 : 4].fetch_add(1, std::memory_order_relaxed);
}

uint64_t ShapeKey(const uint8_t* base, uint32_t verts, uint32_t nverts, uint32_t indices, uint32_t ntris,
                  Me2OcclusionBounds& bounds) {
  for (ShapeSize& z : g_shape_sizes) {
    if (z.count && (z.verts != nverts || z.tris != ntris)) continue;
    z.verts = nverts;
    z.tris = ntris;
    ++z.count;
    break;
  }
  const auto bad = [](ShapeKind kind) {
    st_shape_kind[kind].fetch_add(1, std::memory_order_relaxed);
    return uint64_t(0);
  };
  const auto ok = [](uint32_t va, uint32_t len) { return va >= 0x10000u && uint64_t(va) + len <= 0xFFFF0000ull; };
  if (nverts < 3 || nverts > kShapeMaxVerts || !ntris || ntris > kShapeMaxTris || !ok(verts, nverts * 12) ||
      !ok(indices, ntris * 12))
    return bad(kShapeBad);
  Me2OcclusionBounds b;
  for (uint32_t c = 0; c < 3; ++c) {
    b.lo[c] = std::numeric_limits<float>::infinity();
    b.hi[c] = -std::numeric_limits<float>::infinity();
  }
  for (uint32_t k = 0; k < nverts; ++k)
    for (uint32_t c = 0; c < 3; ++c) {
      const float v = LoadF(base, verts + 12 * k + 4 * c);
      if (!std::isfinite(v)) return bad(kShapeBad);
      b.lo[c] = std::min(b.lo[c], v);
      b.hi[c] = std::max(b.hi[c], v);
    }
  bool flat = false;
  for (uint32_t c = 0; c < 3; ++c) {
    if (std::max(std::fabs(b.lo[c]), std::fabs(b.hi[c])) > 4.0e6f) return bad(kShapeFar);
    if (b.lo[c] == b.hi[c]) {
      flat = true;
      b.lo[c] -= 1.0f;
      b.hi[c] += 1.0f;
    }
  }
  st_shape_kind[flat ? kShapeFlat : nverts == 8 && ntris == 12 ? kShapeTurned : kShapeOther].fetch_add(
      1, std::memory_order_relaxed);
  uint64_t h = (uint64_t(nverts) << 32 | ntris) * 0x9E3779B97F4A7C15ull;
  const auto mix = [&](uint32_t va, uint32_t words) {  // two words a step ('words' is even or one is left)
    uint32_t i = 0;
    for (; i + 2 <= words; i += 2) {
      uint64_t w;
      std::memcpy(&w, base + va + 4 * i, 8);
      h = (h ^ w) * 0xFF51AFD7ED558CCDull;
      h ^= h >> 32;
    }
    if (i < words) {
      uint32_t w;
      std::memcpy(&w, base + va + 4 * i, 4);
      h = (h ^ w) * 0xFF51AFD7ED558CCDull;
      h ^= h >> 32;
    }
  };
  if (ShapeMode() == 1) {
    const uint64_t frame = g_sa2_game_frames.load(std::memory_order_relaxed);
    if (st_shape_kind[kShapeTurned].load(std::memory_order_relaxed) > 2000) {
      if (!g_shape_sample[0]) g_shape_sample[0] = frame + 1;
      else if (!g_shape_sample[1] && frame > g_shape_sample[0] + 300) g_shape_sample[1] = frame + 1;
    }
    if (ShapeSampled(frame)) {
      std::string s;
      for (uint32_t k = 0; k < std::min(nverts, 8u); ++k)
        s += fmt::format(" ({:.3f} {:.3f} {:.3f})", LoadF(base, verts + 12 * k), LoadF(base, verts + 12 * k + 4), LoadF(base, verts + 12 * k + 8));
      REXLOG_INFO("[me3-shape] frame {} {}v/{}t:{}", frame, nverts, ntris, s);
    }
  }
  bounds = b;
  uint64_t key;
  if (nverts == 8) {
    key = BoxShapeKey(base, verts, bounds);
  } else {
    mix(verts, nverts * 3);
    mix(indices, ntris * 3);
    key = (h >> 3) | (uint64_t(1) << 61) | (uint64_t(1) << 62);
  }
  if (!key) return 0;
  if (ShapeCheck()) ShapeSeenNow(key, nverts, g_sa2_game_frames.load(std::memory_order_relaxed));
  return key;
}

std::atomic<uint64_t> st_member_groups{0}, st_member_hidden{0}, st_member_unknown{0}, st_member_visible{0};
// The boxes of a group test, each with the key it has when tested alone; none when the test is not whole boxes.
ShapeMembers GroupMembers(const uint8_t* base, uint32_t verts, uint32_t nverts, uint32_t indices, uint32_t ntris) {
  if (nverts % 8 || ntris != nverts / 8 * 12) return {};
  const uint32_t n = nverts / 8;
  for (uint32_t t = 0; t < ntris * 3; ++t)  // each box's 36 indices name its own 8 vertices only
    if (LoadBE(base, indices + 4 * t) / 8 != t / 36) return {};
  if (g_shape_member_next + n > kMemberRing) g_shape_member_next = 0;
  const ShapeMembers out{g_shape_member_next, n};
  for (uint32_t b = 0; b < n; ++b) {
    ShapeMember& m = g_shape_members[out.first + b];
    m = {};
    float v[8][3];
    for (uint32_t k = 0; k < 8; ++k)
      for (uint32_t c = 0; c < 3; ++c) v[k][c] = LoadF(base, verts + 96 * b + 12 * k + 4 * c);
    m.bounds = Me2OcclusionBounds::FromCorners(v);
    m.key = CentreKey(m.bounds);
    if (!m.key) m.key = BoxShapeKey(base, verts + 96 * b, m.bounds);
    if (!m.key) return {};
  }
  g_shape_member_next += n;
  return out;
}

void ShapeReport(int64_t seconds) {
  if (!ShapeMode()) return;
  const auto x = [](std::atomic<uint64_t>& a) { return a.exchange(0, std::memory_order_relaxed); };
  std::string sizes;
  static const char* const kClass[3] = {"8", "9-79", "80+"};
  for (uint32_t c = 0; ShapeCheck() && c < 3; ++c) {
    uint64_t* const g = g_shape_gap[c];
    REXLOG_INFO("[me3-shape-gaps] {} vertices: new {}, tested again after 1 / 2-10 / 11-60 / 61-300 / 301+ frames: {} / {} / {} / {} / "
                "{}; GPU count zero {} / nonzero {}; shapes known {}",
                kClass[c], g[0], g[1], g[2], g[3], g[4], g[5], g_shape_count[c][0], g_shape_count[c][1], g_shape_seen.size());
    std::fill(g, g + 6, 0);
    g_shape_count[c][0] = g_shape_count[c][1] = 0;
  }
  for (ShapeSize& z : g_shape_sizes) {
    if (z.count) sizes += fmt::format(" {}v/{}t {}", z.verts, z.tris, z.count);
    z = {};
  }
  if (ShapeCheck()) {
    const auto avg = [](uint64_t a, uint64_t n) { return n ? double(a) / double(n) : 0.0; };
    const ShapeHalf &a = g_shape_half[1], &b = g_shape_half[0];
    REXLOG_INFO("[me3-shape-half] on: {} frames, {:.1f} tests, {:.1f} draws a frame; off: {} frames, {:.1f} tests, {:.1f} draws a frame",
                a.frames, avg(a.tests, a.frames), avg(a.draws, a.frames), b.frames, avg(b.tests, b.frames),
                avg(b.draws, b.frames));
    g_shape_half[0] = g_shape_half[1] = {};
    REXLOG_INFO("[me3-shape-shift] a turned box against its counted one: same {} / <0.1 % {} / <1 % {} / <5 % {} / more {}",
                x(st_shape_shift[0]), x(st_shape_shift[1]), x(st_shape_shift[2]), x(st_shape_shift[3]), x(st_shape_shift[4]));
    REXLOG_INFO("[me3-shape-groups] groups without a 'hidden' of their own {}: hidden by their boxes {} / a box not known hidden {} / "
                "last counted visible {}",
                x(st_member_groups), x(st_member_hidden), x(st_member_unknown), x(st_member_visible));
  }
  REXLOG_INFO("[me3-umbra-shapes] {} s, mode {}: tests that are no plain box: flat {} / turned or uneven {} / other vertex counts {} "
              "/ too far {} / unreadable {}; same shape the frame before {}; answers: hidden {} / visible {}; audit against the "
              "GPU count (hidden->zero / hidden->NONZERO / visible->zero / visible->nonzero): single {} / {} / {} / {}, groups {} / "
              "{} / {} / {}; sizes:{}",
              seconds, ShapeMode(), x(st_shape_kind[kShapeFlat]), x(st_shape_kind[kShapeTurned]),
              x(st_shape_kind[kShapeOther]), x(st_shape_kind[kShapeFar]), x(st_shape_kind[kShapeBad]), x(st_shape_repeat),
              x(st_shape_answer[1]), x(st_shape_answer[0]), x(st_shape_audit[0][1][0]), x(st_shape_audit[0][1][1]),
              x(st_shape_audit[0][0][0]), x(st_shape_audit[0][0][1]), x(st_shape_audit[1][1][0]), x(st_shape_audit[1][1][1]),
              x(st_shape_audit[1][0][0]), x(st_shape_audit[1][0][1]), sizes);
}

// me3_umbra_retest_* / me3_umbra_cpu 2: the skips. Batches compacted / wholly skipped, tests drawn of them; skipped
// tests by kind; occluded nodes re-tested (their box not the counted one); skipped reads answered occluded / visible;
// the skip audit: a key answered occluded by a skipped test, then its next real count zero / NONZERO.
std::atomic<uint64_t> st_skip_batches{0}, st_skip_empty{0}, st_skip_drawn{0}, st_skip_kind[4], st_skip_occ_tested{0},
    st_skip_occ_moved{0}, st_skip_read_occ{0}, st_skip_read_vis{0}, st_skip_unmatched{0}, st_skip_audit[2];
// 2026-12-22 (second pass): how often Umbra re-tests a key it was last told is OCCLUDED (frames since its previous test:
// 0-1 / 2-4 / 5-10 / 11-30 / 31-110 / 111+; Lazarus saw 10-110 and then needed still_frames), and occluded counts
// dropped as too old (the read answered visible). Live half only.
std::atomic<uint64_t> st_lat_gap[6], st_lat_old_occ{0};

// Lazarus (2026-10-29, the Citadel wall): a zero count is weaker evidence than a visible one. Hiding starts only after
// independent fresh zero counts; a positive count always wins at once; a count from another camera epoch is dropped.
LatTake ApplyLatentCount(LatentResult& res, const LatentIssue& issue, uint32_t count, uint64_t now, uint32_t confirm,
                         uint64_t max_age) {
  if (issue.epoch != g_view_history.epoch) return kTakeEpoch;
  if (res.epoch != issue.epoch) {
    const uint64_t issued = res.issued;
    res = LatentResult{};
    res.epoch = issue.epoch;
    res.issued = issued;
  }
  if (issue.frame > now || issue.frame < res.frame || (res.against && issue.frame < res.zero_frame)) return kTakeOrder;
  const bool confirmed_hidden = res.any && res.pixels == 0 && res.frame <= now && now - res.frame <= max_age;
  if (count == 0 && !confirmed_hidden) {
    constexpr uint64_t kFreshFrames = 2;
    if (now - issue.frame > kFreshFrames) {
      res.against = 0;
      return kTakeStale;
    }
    if (!res.against || issue.frame != res.zero_frame) ++res.against;
    res.zero_frame = issue.frame;
    if (res.against < std::max<uint32_t>(2, confirm)) return kTakeConfirm;
  }
  res.frame = issue.frame;
  res.pixels = count;
  res.bounds = issue.bounds;
  res.against = 0;
  res.any = true;
  return kTaken;
}

// ---- me3_umbra_cpu: the CPU depth grid (Lazarus's me2_occlusion_umbra_cpu, source 0, with me2_occlusion_cpu_oldview) ---
// The GPU reduces the frame's first full-size (1280x720 guest) depth resolve to a 128x72 grid of nearest / farthest
// depths (renut draw.cpp OcclusionDepthCaptureLocked, with the view-projection noted here at InitViews); the newest
// finished grid (2-3 frames old) answers a test box projected with the GRID's own camera: occluded when every cell under
// it holds an occluder nearer than the box's nearest point, visible when one does not, undecided when the box is not
// wholly on that frame's screen or crosses its near plane (then the box is drawn and the latent answer decides). ME3
// adds: the grid is used only while the camera is within me3_umbra_cpu_rot / _move of the grid's and in its epoch.
struct CpuGrid {
  std::shared_ptr<const renut::gpu::OcclusionDepthGrid> grid;
  uint32_t tw = 0, th = 0;
  std::vector<float> tile_max;  // per 8x8 cells the farthest occluder depth, 1e30 where a cell has none
  uint64_t usable_frame = ~uint64_t(0);  // the frame the grid may answer in
  float vp_diff = -1.0f;                 // view+0x230 against View x Projection (largest element difference), once
} g_cpu;
std::atomic<uint64_t> st_cpu_tests{0}, st_cpu_occ{0}, st_cpu_vis{0}, st_cpu_near{0}, st_cpu_offscreen{0},
    st_cpu_nogrid{0}, st_cpu_frames{0}, st_cpu_unusable[4], st_cpu_age{0}, st_cpu_grids{0}, st_cpu_cmp[2][2],
    st_cpu_answered[2], st_cpu_test_ns{0};
// The grid's added value: a test the grid found occluded whose read latent answered VISIBLE, by its own GPU count (zero:
// the grid would have hidden it rightly / nonzero: wrongly); grid 'occluded' overruled by a newer positive count.
std::atomic<uint64_t> st_cpu_extra[2], st_cpu_overruled{0};

void Mul4(const float* a, const float* b, float* out) {  // out = a * b (row vectors)
  for (int r = 0; r < 4; ++r)
    for (int c = 0; c < 4; ++c)
      out[r * 4 + c] = a[r * 4 + 0] * b[0 * 4 + c] + a[r * 4 + 1] * b[1 * 4 + c] + a[r * 4 + 2] * b[2 * 4 + c] +
                       a[r * 4 + 3] * b[3 * 4 + c];
}
float OccluderMaxZ() {
  static const float z = std::min(0.9989f, 0.999f - 9.99f / float(std::max(20.0, REXCVAR_GET(me3_umbra_cpu_occluder_max))));
  return z;
}
float GridZ(const float* cell) {  // the cell's farthest point as normalized depth
  static const bool reversed = REXCVAR_GET(me3_umbra_cpu_reversed);
  return reversed ? 1.0f - cell[0] : cell[1];
}

// InitViews (ObserveCamera, the main view, once a frame): this frame's view-projection to Renut's render thread (the
// frame's depth resolve is reduced with it) and whether the newest finished grid may answer this frame's tests.
void CpuNoteView(const uint8_t* base, uint32_t view, uint64_t frame, const Me2OcclusionView& current) {
  if (!CpuMode() || !LatentActive()) return;
  if (!renut::gpu::g_occlusion_depth_on) {
    const int32_t g = REXCVAR_GET(me3_umbra_cpu_grid);
    renut::gpu::g_occlusion_grid_w = g == 2 ? 256 : g == 0 ? 64 : 128;
    renut::gpu::g_occlusion_grid_h = g == 2 ? 144 : g == 0 ? 36 : 72;
    renut::gpu::g_occlusion_capture_resolve = uint32_t(REXCVAR_GET(me3_umbra_cpu_capture));
    renut::gpu::g_occlusion_depth_on = true;
  }
  std::array<float, 16> vp;
  for (int i = 0; i < 16; ++i) vp[i] = LoadF(base, view + 0x230 + 4 * i);  // FSceneView ViewProjection (82AC4760)
  if (g_cpu.vp_diff < 0.0f) {
    float m[16];
    Mul4(current.view, current.projection, m);
    float d = 0.0f;
    for (int i = 0; i < 16; ++i) d = std::max(d, std::fabs(m[i] - vp[i]) / std::max(1.0f, std::fabs(vp[i])));
    g_cpu.vp_diff = d;
    REXLOG_INFO("[me3-umbra-cpu] view +0x230 against View x Projection: largest relative difference {:.6g} (0 = the "
                "camera rules and the grid see the same camera)", d);
  }
  for (float f : vp)
    if (!std::isfinite(f)) return;
  renut::gpu::render_thread::Queue([vp, frame] { renut::gpu::OcclusionDepthViewLocked(vp.data(), frame); });
  st_cpu_frames.fetch_add(1, std::memory_order_relaxed);
  static const uint64_t max_age = uint64_t(REXCVAR_GET(me3_umbra_cpu_max_age));
  static const float rot = float(REXCVAR_GET(me3_umbra_cpu_rot));
  static const float move = float(REXCVAR_GET(me3_umbra_cpu_move));
  auto grid = renut::gpu::OcclusionDepthLatest();
  const LatViewAt* then = grid ? LatViewEntry(grid->frame) : nullptr;
  int why = -1;
  if (!grid || grid->cells.empty() || frame < grid->frame || frame - grid->frame > max_age)
    why = 0;  // none / too old
  else if (!then || then->epoch != g_view_history.epoch)
    why = 1;  // another camera epoch (a cut since)
  else if (!CameraNear(grid->frame, frame, rot, move))
    why = 2;  // the camera moved / turned since
  if (why >= 0) {
    st_cpu_unusable[why].fetch_add(1, std::memory_order_relaxed);
    return;
  }
  if (g_cpu.grid != grid) {
    const uint32_t w = grid->width, h = grid->height;
    g_cpu.tw = (w + 7) / 8;
    g_cpu.th = (h + 7) / 8;
    g_cpu.tile_max.assign(size_t(g_cpu.tw) * g_cpu.th, -1.0f);
    const float zmax = OccluderMaxZ();
    for (uint32_t y = 0; y < h; ++y)
      for (uint32_t x = 0; x < w; ++x) {
        const float z = GridZ(&grid->cells[(size_t(y) * w + x) * 2]);
        float& t = g_cpu.tile_max[size_t(y / 8) * g_cpu.tw + x / 8];
        t = std::max(t, (z > 0.0f && z < zmax) ? z : 1e30f);
      }
    g_cpu.grid = grid;
    st_cpu_grids.fetch_add(1, std::memory_order_relaxed);
  }
  st_cpu_age.fetch_add(frame - grid->frame, std::memory_order_relaxed);
  g_cpu.usable_frame = frame;
}

// Lazarus's CpuTestOldView: the test box's vertices projected with the grid's camera. 7 occluded, 8 visible; undecided:
// 0 no usable grid, 3 the near plane, 4 not wholly on that frame's screen.
uint8_t CpuTest(const uint8_t* base, uint32_t verts, uint32_t nverts, uint64_t frame) {
  if (g_cpu.usable_frame != frame || !g_cpu.grid) {
    st_cpu_nogrid.fetch_add(1, std::memory_order_relaxed);
    return 0;
  }
  st_cpu_tests.fetch_add(1, std::memory_order_relaxed);
  const auto start = std::chrono::steady_clock::now();
  static const float bias = float(REXCVAR_GET(me3_umbra_cpu_bias));
  const auto& grid = g_cpu.grid;
  const float* m = grid->view_projection;
  const uint32_t w = grid->width, h = grid->height;
  float min_x = 1e30f, min_y = 1e30f, max_x = -1e30f, max_y = -1e30f, min_z = 1e30f;
  uint8_t answer = 7;
  for (uint32_t v = 0; v < nverts && answer == 7; ++v) {
    const float p[3] = {LoadF(base, verts + 12 * v), LoadF(base, verts + 12 * v + 4), LoadF(base, verts + 12 * v + 8)};
    const float qx = p[0] * m[0] + p[1] * m[4] + p[2] * m[8] + m[12];
    const float qy = p[0] * m[1] + p[1] * m[5] + p[2] * m[9] + m[13];
    const float qz = p[0] * m[2] + p[1] * m[6] + p[2] * m[10] + m[14];
    const float qw = p[0] * m[3] + p[1] * m[7] + p[2] * m[11] + m[15];
    if (!(qw > 1.0f)) {
      answer = 3;
      break;
    }
    const float iw = 1.0f / qw;
    const float gx = (qx * iw + 1.0f) * 0.5f * float(w), gy = (1.0f - qy * iw) * 0.5f * float(h);
    min_x = std::min(min_x, gx);
    max_x = std::max(max_x, gx);
    min_y = std::min(min_y, gy);
    max_y = std::max(max_y, gy);
    min_z = std::min(min_z, qz * iw);
  }
  if (answer == 7 && !(min_x >= 0.0f && min_y >= 0.0f && max_x < float(w) && max_y < float(h))) answer = 4;
  if (answer == 7) {
    const int x0 = int(min_x), x1 = int(max_x), y0 = int(min_y), y1 = int(max_y);
    bool all = true;  // every tile nearer than the box: the cell loop would answer occluded too
    for (int ty = y0 / 8; all && ty <= y1 / 8; ++ty)
      for (int tx = x0 / 8; tx <= x1 / 8; ++tx)
        if (!(g_cpu.tile_max[size_t(ty) * g_cpu.tw + tx] < min_z - bias)) {
          all = false;
          break;
        }
    if (!all) {
      const float zmax = OccluderMaxZ();
      for (int y = y0; y <= y1 && answer == 7; ++y)
        for (int x = x0; x <= x1; ++x) {
          const float z = GridZ(&grid->cells[(size_t(y) * w + x) * 2]);
          if (!(z > 0.0f && z < zmax) || z >= min_z - bias) {
            answer = 8;
            break;
          }
        }
    }
  }
  switch (answer) {
    case 3: st_cpu_near.fetch_add(1, std::memory_order_relaxed); break;
    case 4: st_cpu_offscreen.fetch_add(1, std::memory_order_relaxed); break;
    case 7: st_cpu_occ.fetch_add(1, std::memory_order_relaxed); break;
    default: st_cpu_vis.fetch_add(1, std::memory_order_relaxed); break;
  }
  st_cpu_test_ns.fetch_add(uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                        std::chrono::steady_clock::now() - start).count()),
                           std::memory_order_relaxed);
  return answer;
}
bool CpuDecided(uint8_t a) { return a == 7 || a == 8; }

// The GPU counts of earlier issues that are ready now (in issue order; never waits).
void LatentCollect(uint64_t frame) {
  static const uint64_t max_age = uint64_t(REXCVAR_GET(me3_umbra_latent_frames));
  static const uint32_t confirm = uint32_t(REXCVAR_GET(me3_umbra_latent_confirm));
  while (!g_lat_pending.empty()) {
    const LatentIssue& i = g_lat_pending.front();
    const Record& r = g_records[i.seq & (kRecords - 1)];
    uint32_t count = 0;
    if (PreviousCount(i.seq, count)) {
      const LatPred& p = g_lat_pred[i.seq & (kLatPred - 1)];
      if (IsShapeKey(i.key) && ShapeCheck())
        if (const auto seen = g_shape_seen.find(i.key); seen != g_shape_seen.end()) ++g_shape_count[seen->second.cls][count != 0];
      if (IsShapeKey(i.key) && ShapeMode() == 1 && ShapeSampled(i.frame))
        REXLOG_INFO("[me3-shape] count frame {}: {} for ({:.3f} {:.3f} {:.3f})", i.frame, count, i.bounds.lo[0], i.bounds.lo[1], i.bounds.lo[2]);
      if (p.seq == i.seq && p.answer)
        (IsShapeKey(i.key) ? st_shape_audit[IsGroupKey(i.key)] : st_lat_audit)[p.answer == 2][count != 0].fetch_add(1, std::memory_order_relaxed);
      if (CpuDecided(i.cpu)) st_cpu_cmp[i.cpu == 7][count != 0].fetch_add(1, std::memory_order_relaxed);
      if (i.cpu == 7 && p.seq == i.seq && p.answer == 1) st_cpu_extra[count != 0].fetch_add(1, std::memory_order_relaxed);
      LatentSlot& ls = LatentClaim(i.key);
      if (ls.skip_occluded && i.frame > ls.skip_occluded) {  // the first real count after an occluded skip
        if (i.frame - ls.skip_occluded <= 8) st_skip_audit[count != 0].fetch_add(1, std::memory_order_relaxed);
        ls.skip_occluded = 0;
      }
      for (uint32_t b = 0; b < i.members.count; ++b) {
        const ShapeMember& m = g_shape_members[i.members.first + b];
        LatentSlot& ms = LatentClaim(m.key);
        if (count == 0) {
          LatentIssue mi = i;
          mi.key = m.key;
          mi.bounds = m.bounds;
          ApplyLatentCount(ms.res, mi, 0, frame, confirm, max_age);
        } else if (ms.res.any && ms.res.pixels == 0 && ms.res.frame <= i.frame) {
          ms.res.any = false;  // one of them shows, not known which: each needs its own zeros again
          ms.res.against = 0;
        }
      }
      const LatTake take = ApplyLatentCount(ls.res, i, count, frame, confirm, max_age);
      st_lat_take[take].fetch_add(1, std::memory_order_relaxed);
      if (take != kTaken) st_lat_held.fetch_add(1, std::memory_order_relaxed);
      const uint64_t lag = frame - i.frame;
      st_lat_lag[lag >= 4 ? 4 : lag].fetch_add(1, std::memory_order_relaxed);
      st_lat_collected.fetch_add(1, std::memory_order_relaxed);
    } else if (frame < i.frame + 8 && r.seq.load(std::memory_order_relaxed) == i.seq &&
               r.state.load(std::memory_order_relaxed) != kBroken &&
               !(r.state.load(std::memory_order_relaxed) == kClosed && r.count.load(std::memory_order_relaxed) == 0)) {
      break;  // not on the GPU yet: the later ones neither
    } else {
      st_lat_dropped.fetch_add(1, std::memory_order_relaxed);
    }
    g_lat_pending.pop_front();
  }
  if (g_lat_pending.size() > 65536) g_lat_pending.clear();
}

// Command 5's batch as planned before the original runs (one batch at a time: UE3's render thread).
struct LatPlan {
  uint32_t query = 0;
  uint64_t key = 0;
  Me2OcclusionBounds bounds;
  uint8_t skip = kSkipNone;
  uint8_t cpu = 0;
  bool dup = false;
  ShapeMembers members{};
};
std::vector<LatPlan> g_plan;
std::vector<uint8_t> g_plan_saved;  // the batch's issue records before the compaction
uint32_t g_plan_recs = 0, g_plan_n = 0, g_plan_impl = 0, g_plan_commander = 0;
uint64_t g_plan_frame = ~uint64_t(0);
bool g_plan_compacted = false, g_plan_main = false;

// Lazarus's retest rules (me2_occlusion_umbra_retest_frames / _occluded) on the key's slot: whether this test may be
// skipped (its read then answers the slot's count). ME3: a visible skip also waits for no zero being confirmed.
uint8_t RetestSkip(LatentSlot& s, uint64_t key, const Me2OcclusionBounds& bounds, uint64_t frame, bool allow) {
  static const uint64_t retest = uint64_t(REXCVAR_GET(me3_umbra_retest_frames));
  static const uint64_t occ = uint64_t(REXCVAR_GET(me3_umbra_retest_occluded));
  LatentResult& res = s.res;
  const bool current = res.any && res.epoch == g_view_history.epoch;
  if (allow && current) {
    const uint64_t phase = retest > 1 ? (frame + ((key * 0x9E3779B97F4A7C15ull) >> 56)) % retest : 0;
    // Lazarus 2026-10-28 23:5x (console: what a door opens on appeared late): a node last counted VISIBLE skips.
    if (retest > 1 && phase != 0 && res.pixels != 0 && !res.against && frame - res.issued < retest)
      return kSkipVisible;
    // Lazarus 2026-11-03 / 11-04: an occluded node, its last test recent, its count fresh, the camera still (~3 degrees,
    // 50 units) and the very box that was counted (an animated character's box moves a little each frame: re-tested).
    if (occ > 1 && res.pixels == 0 && frame - res.issued < occ && frame - res.frame <= occ + 2 &&
        CameraNear(res.frame, frame, 0.05f, 50.0f)) {
      if (res.bounds.Same(bounds)) return kSkipOccluded;
      st_skip_occ_moved.fetch_add(1, std::memory_order_relaxed);
    }
  }
  res.issued = frame;
  if (current && res.pixels == 0) st_skip_occ_tested.fetch_add(1, std::memory_order_relaxed);
  return kSkipNone;
}

// Before command 5: each test keyed (the main view's only), and with me3_umbra_latent 2 (the A/B 208 half on) and
// 'allow_skip', the tests the retest rules or the CPU grid answer taken out of the batch. Returns the tests left.
uint32_t LatentBefore(uint8_t* base, uint32_t commander, uint32_t recs, uint32_t n, bool allow_skip) {
  const uint64_t frame = g_sa2_game_frames.load(std::memory_order_relaxed);
  LatentCollect(frame);
  if (g_lat_queries.size() > 16384) g_lat_queries.clear();
  ++g_lat_batch;
  g_plan.assign(n, LatPlan{});
  g_plan_recs = recs;
  g_plan_n = n;
  g_plan_commander = commander;
  g_plan_frame = frame;
  g_plan_compacted = false;
  // Only the main view's tests get keys (ObserveCamera's choice: the largest view, kept this frame); a scene capture's
  // 'occluded' must not answer the main view's box of the same centre.
  bool main = false;
  const uint32_t view = Readable(commander, 0x58) ? LoadBE(base, commander + 0x50) : 0;
  if (view && g_lat_view_latest == frame && Readable(view, 0x44)) {
    const float area = LoadF(base, view + 0x3C) * LoadF(base, view + 0x40);
    main = std::isfinite(area) && area > 0.0f && area >= 0.5f * g_main_area && IsKeptView(base, view, frame);
  }
  g_plan_main = main;
  const bool live = LatentMode() == 2 && banjo::renut_gpu::Me3UmbraLatentAbOn();
  const bool retest_on = allow_skip && live && banjo::renut_gpu::Me3UmbraRetestAbOn();
  const bool cpu_test = main && CpuMode() && g_cpu.usable_frame == frame;
  const bool cpu_skip = allow_skip && live && CpuMode() == 2 && banjo::renut_gpu::Me3UmbraCpuAbOn();
  // The original reads the holder, its query and the box vertices unchecked (82FF6928, 82B65D68): only a plausibility
  // test here (Readable takes the guest heap's lock: twice a test on the bottleneck thread).
  const auto plausible = [](uint32_t va, uint32_t len) { return va >= 0x10000u && uint64_t(va) + len <= 0xFFFF0000ull; };
  uint32_t skipped = 0;
  if (main && ShapeCheck()) ShapeHalfFrame(n);
  for (uint32_t i = 0; i < n; ++i) {
    LatPlan& p = g_plan[i];
    const uint32_t rec = recs + i * 0x15u;
    const uint32_t holder = LoadBE(base, rec + 1);
    p.query = plausible(holder, 4) ? LoadBE(base, holder) : 0;
    if (!p.query) continue;
    LatQuery& q = g_lat_queries[p.query];  // pooled query objects: a node per object once, then none
    if (q.plan == g_lat_batch) {  // one query object twice in a batch: its reads cannot tell the tests apart
      p.dup = true;
      g_plan[q.plan_idx].dup = true;
    } else {
      q.plan = g_lat_batch;
      q.plan_idx = i;
    }
  }
  for (uint32_t i = 0; i < n; ++i) {
    LatPlan& p = g_plan[i];
    if (!p.query || p.dup) continue;
    const uint32_t rec = recs + i * 0x15u;
    const uint32_t ntris = LoadBE(base, rec + 5), nverts = LoadBE(base, rec + 9), verts = LoadBE(base, rec + 0xD);
    if (nverts == 8 && ntris == 12 && plausible(verts, 96)) {
      float v[8][3];
      for (uint32_t k = 0; k < 8; ++k)
        for (uint32_t c = 0; c < 3; ++c) v[k][c] = LoadF(base, verts + 12 * k + 4 * c);
      p.bounds = Me2OcclusionBounds::FromCorners(v);
    }
    if (!main) continue;
    p.key = CentreKey(p.bounds);
    const bool shape = !p.key && ShapeMode() && banjo::renut_gpu::Me3AbTargetOn(226);
    if (shape) p.key = ShapeKey(base, verts, nverts, LoadBE(base, rec + 0x11), ntris, p.bounds);
    if (!p.key) continue;
    if (shape && ShapeMode() == 3 && IsGroupKey(p.key))
      p.members = GroupMembers(base, verts, nverts, LoadBE(base, rec + 0x11), ntris);
    LatentSlot& s = LatentClaim(p.key);
    if (s.seen && s.seen + 1 == frame) (shape ? st_shape_repeat : st_lat_repeat).fetch_add(1, std::memory_order_relaxed);
    if (live && s.seen && s.res.any && s.res.pixels == 0 && s.res.epoch == g_view_history.epoch) {
      const uint64_t gap = frame - s.seen;
      st_lat_gap[gap <= 1 ? 0 : gap <= 4 ? 1 : gap <= 10 ? 2 : gap <= 30 ? 3 : gap <= 110 ? 4 : 5].fetch_add(
          1, std::memory_order_relaxed);
    }
    s.seen = frame;
    if (shape)
      p.cpu = 0;
    else if (cpu_test)
      p.cpu = CpuTest(base, verts, 8, frame);
    else if (CpuMode())
      st_cpu_nogrid.fetch_add(1, std::memory_order_relaxed);  // a main-view test with no usable grid this frame
    // Grid mode 2 skips only an OCCLUDED answer (a 'visible' one draws the box, so the latent counts stay fresh for
    // when the grid is unusable), and not against a positive count from the grid's frame or later.
    const bool counted_visible = s.res.any && s.res.pixels != 0 && s.res.epoch == g_view_history.epoch &&
                                 g_cpu.grid && s.res.frame >= g_cpu.grid->frame;
    if (cpu_skip && p.cpu == 7 && counted_visible) st_cpu_overruled.fetch_add(1, std::memory_order_relaxed);
    if (cpu_skip && p.cpu == 7 && !counted_visible) {
      p.skip = kSkipCpu;
    } else {
      p.skip = RetestSkip(s, p.key, p.bounds, frame, retest_on && !(shape && ShapeMode() < 2));
    }
    if (p.skip) {
      ++skipped;
      st_skip_kind[p.skip].fetch_add(1, std::memory_order_relaxed);
    }
  }
  if (!skipped) return n;
  // The kept records to the front; the count lowered (restored in LatentAfter, before command 6).
  const uint32_t impl = LoadBE(base, commander + 4);
  g_plan_saved.assign(base + recs, base + recs + size_t(n) * 0x15u);
  uint32_t kept = 0;
  for (uint32_t i = 0; i < n; ++i) {
    if (g_plan[i].skip) continue;
    if (kept != i) std::memcpy(base + recs + kept * 0x15u, g_plan_saved.data() + size_t(i) * 0x15u, 0x15u);
    ++kept;
  }
  *reinterpret_cast<uint32_t*>(base + impl + 0x1B4) = __builtin_bswap32(kept);
  g_plan_impl = impl;
  g_plan_compacted = true;
  st_skip_batches.fetch_add(1, std::memory_order_relaxed);
  st_skip_drawn.fetch_add(kept, std::memory_order_relaxed);
  if (!kept) st_skip_empty.fetch_add(1, std::memory_order_relaxed);
  return kept;
}

// After command 5: the batch put back (records and count) and each test's issue noted for its read and its count.
void LatentAfter(uint8_t* base, uint32_t commander, uint64_t before) {
  const uint64_t frame = g_sa2_game_frames.load(std::memory_order_relaxed);
  if (g_plan_compacted) {
    std::memcpy(base + g_plan_recs, g_plan_saved.data(), size_t(g_plan_n) * 0x15u);
    *reinterpret_cast<uint32_t*>(base + g_plan_impl + 0x1B4) = __builtin_bswap32(g_plan_n);
    g_plan_compacted = false;
  }
  if (commander != g_plan_commander || frame != g_plan_frame) return;  // not the batch planned (never seen)
  g_plan_frame = ~uint64_t(0);                                         // a plan is used once
  const uint64_t epoch = g_view_history.epoch;
  for (uint32_t i = 0; i < g_plan_n; ++i) {
    const LatPlan& p = g_plan[i];
    st_lat_tests.fetch_add(1, std::memory_order_relaxed);
    if (!p.query) {
      st_lat_noissue.fetch_add(1, std::memory_order_relaxed);
      continue;
    }
    const uint64_t seq = LatestIssue(p.query);
    LatQuery& q = g_lat_queries[p.query];
    if (p.dup) {
      st_lat_ambiguous.fetch_add(1, std::memory_order_relaxed);
      q = {g_lat_batch, frame, seq, 0, {}, kSkipNone, 0, g_lat_batch, 0};  // read: 'visible'
      continue;
    }
    if (p.skip) {
      q = {g_lat_batch, frame, seq, p.key, p.bounds, p.skip, p.cpu, g_lat_batch, i, p.members};  // the older issue stays
      st_lat_keyed.fetch_add(1, std::memory_order_relaxed);
      continue;
    }
    if (!seq || seq <= before) {
      st_lat_noissue.fetch_add(1, std::memory_order_relaxed);
      q = LatQuery{};
      q.plan = g_lat_batch;
      continue;
    }
    q = {g_lat_batch, frame, seq, p.key, p.bounds, kSkipNone, 0, g_lat_batch, i, p.members};
    if (!p.key) {
      (g_plan_main ? st_lat_nokey : st_lat_subview).fetch_add(1, std::memory_order_relaxed);
      continue;
    }
    st_lat_keyed.fetch_add(1, std::memory_order_relaxed);
    g_lat_pending.push_back({seq, p.key, frame, epoch, p.bounds, p.cpu, p.members});
  }
}

// Lazarus's LatentAnswer: the newest count of the key, under the camera rules; kVisible when there is none.
uint32_t LatentAnswer(uint64_t key, const Me2OcclusionBounds& current, uint64_t frame) {
  static const uint64_t max_age = uint64_t(REXCVAR_GET(me3_umbra_latent_frames));
  static const uint64_t still_age = uint64_t(REXCVAR_GET(me3_umbra_latent_still_frames));
  static const float still_rot = float(REXCVAR_GET(me3_umbra_latent_still_rot));
  static const float still_move = float(REXCVAR_GET(me3_umbra_latent_still_move));
  static const float rot = float(REXCVAR_GET(me3_umbra_latent_rot));
  static const float move_max = float(REXCVAR_GET(me3_umbra_latent_move));
  static const bool turn = REXCVAR_GET(me3_umbra_latent_turn);
  static const uint64_t turn_age = uint64_t(REXCVAR_GET(me3_umbra_latent_turn_frames));
  LatentSlot* slot = LatentFind(key);
  if (!slot || !slot->res.any || slot->res.epoch != g_view_history.epoch) {
    st_lat_none.fetch_add(1, std::memory_order_relaxed);
    return kVisible;
  }
  const LatentResult& res = slot->res;
  const uint64_t age = frame - res.frame;
  const bool turned = IsShapeKey(key) && !IsGroupKey(key);
  if (turned && ShapeCheck()) ShapeShift(res.bounds, current);
  if (res.pixels == 0 && !(turned && ShapeMode() == 3 ? NearlyContains(res.bounds, current) : res.bounds.Contains(current))) {
    st_lat_bounds.fetch_add(1, std::memory_order_relaxed);  // the zero belongs to another (smaller) volume
    return kVisible;
  }
  // ME3 (2026-12-22): a shape's 'occluded' holds only while the camera stays; no turn rules (a group's box is the box around
  // several, so its leaving the screen says nothing about each). A single one may be older: Umbra re-tests it every ~30 frames.
  if (IsShapeKey(key) && res.pixels == 0) {
    static const uint64_t shape_age = std::max(max_age, uint64_t(REXCVAR_GET(me3_umbra_shapes_age)));
    if (age > (IsGroupKey(key) ? max_age : shape_age) ||
        !(CameraNear(res.frame, frame, 0.05f, 50.0f) ||
          (ShapeMode() == 3 && !IsGroupKey(key) &&
           (age <= max_age ? CameraNear(res.frame, frame, rot, move_max)
                           : CameraNear(res.frame, frame, still_rot, still_move))))) {
      st_lat_old.fetch_add(1, std::memory_order_relaxed);
      return kVisible;
    }
    st_lat_hidden.fetch_add(1, std::memory_order_relaxed);
    return 0;
  }
  // Lazarus (2026-11-04): an old 'occluded' of a box the camera turned away from and back to, the camera in place.
  bool turn_old = false;
  if (age > max_age && res.pixels == 0) {
    float d_rot = 0.0f, d_move = 1e9f;
    if (turn && age <= turn_age && CameraDelta(res.frame, frame, d_rot, d_move) && d_move <= move_max &&
        BoxOnScreenAt(res.bounds, res.frame) && BoxLeftScreenSince(res.bounds, res.frame, frame)) {
      turn_old = true;
      st_lat_turn_old.fetch_add(1, std::memory_order_relaxed);
    }
  }
  if (!turn_old) {
    if (age > max_age) {
      if (!(res.pixels == 0 && age <= still_age && CameraNear(res.frame, frame, still_rot, still_move))) {
        st_lat_old.fetch_add(1, std::memory_order_relaxed);
        if (res.pixels == 0) st_lat_old_occ.fetch_add(1, std::memory_order_relaxed);
        return kVisible;
      }
      st_lat_still.fetch_add(1, std::memory_order_relaxed);
    } else if (res.pixels == 0 && !CameraNear(res.frame, frame, rot, move_max)) {
      // A camera that only turned keeps the answer of a box that was wholly on screen at its count.
      float d_rot = 0.0f, d_move = 1e9f;
      if (turn && CameraDelta(res.frame, frame, d_rot, d_move) && d_move <= move_max &&
          BoxOnScreenAt(res.bounds, res.frame)) {
        st_lat_turn_kept.fetch_add(1, std::memory_order_relaxed);
      } else {
        st_lat_moved.fetch_add(1, std::memory_order_relaxed);
        return kVisible;
      }
    }
  }
  (res.pixels ? st_lat_visible : st_lat_hidden).fetch_add(1, std::memory_order_relaxed);
  if (res.pixels == 0)
    st_lat_age[age <= 2 ? 0 : age <= 5 ? 1 : age <= 10 ? 2 : age <= 20 ? 3 : 4].fetch_add(1, std::memory_order_relaxed);
  return res.pixels;
}

// This frame's test of 'query' (GetData, untagged), or null when it is not of a keyed batch of this frame.
const LatQuery* LatentQuery(uint32_t query) {
  const auto it = g_lat_queries.find(query);
  if (it == g_lat_queries.end()) return nullptr;
  if (it->second.frame != g_sa2_game_frames.load(std::memory_order_relaxed) || LatestIssue(query) != it->second.seq) {
    if (it->second.skip) st_skip_unmatched.fetch_add(1, std::memory_order_relaxed);
    return nullptr;
  }
  return &it->second;
}

// A test's latent answer; a group with no 'hidden' of its own is hidden when each of its boxes is (me3_umbra_shapes 3),
// unless the very same group was last counted visible.
uint32_t TestAnswer(const LatQuery& q, uint64_t frame) {
  const uint32_t own = LatentAnswer(q.key, q.bounds, frame);
  if (own == 0 || !q.members.count) return own;
  st_member_groups.fetch_add(1, std::memory_order_relaxed);
  if (const LatentSlot* s = LatentFind(q.key); s && s->res.any && s->res.pixels && s->res.epoch == g_view_history.epoch) {
    st_member_visible.fetch_add(1, std::memory_order_relaxed);
    return own;
  }
  for (uint32_t b = 0; b < q.members.count; ++b) {
    const ShapeMember& m = g_shape_members[q.members.first + b];
    if (LatentAnswer(m.key, m.bounds, frame) != 0) {
      st_member_unknown.fetch_add(1, std::memory_order_relaxed);
      return own;
    }
  }
  st_member_hidden.fetch_add(1, std::memory_order_relaxed);
  return 0;
}

// The read of a skipped test (no box drawn, the query's issue an older one): the CPU's answer or the slot's count.
uint32_t SkippedAnswer(const LatQuery& q) {
  const uint64_t frame = g_sa2_game_frames.load(std::memory_order_relaxed);
  uint32_t count;
  if (q.skip == kSkipCpu) {
    count = q.cpu == 7 ? 0u : kVisible;
    st_cpu_answered[q.cpu == 7].fetch_add(1, std::memory_order_relaxed);
  } else {
    count = TestAnswer(q, frame);
  }
  if (count == 0) {
    st_skip_read_occ.fetch_add(1, std::memory_order_relaxed);
    if (LatentSlot* s = LatentFind(q.key)) s->skip_occluded = frame;
  } else {
    st_skip_read_vis.fetch_add(1, std::memory_order_relaxed);
  }
  return count;
}

// Umbra's read of a drawn test: the latent answer when the query's issue is one of this frame's keyed batches; false
// otherwise (then the read is answered as before).
bool LatentRead(const LatQuery* q, uint32_t& count) {
  if (!q) {
    st_lat_unmatched.fetch_add(1, std::memory_order_relaxed);
    return false;
  }
  st_lat_reads.fetch_add(1, std::memory_order_relaxed);
  count = q->key ? TestAnswer(*q, q->frame) : kVisible;
  g_lat_pred[q->seq & (kLatPred - 1)] = {q->seq, uint8_t(count == 0 ? 2 : 1)};
  if (IsShapeKey(q->key)) {
    st_shape_answer[count == 0].fetch_add(1, std::memory_order_relaxed);
    if (ShapeMode() < 2) count = kVisible;
  }
  return true;
}

void LatentReport(int64_t seconds) {
  if (!LatentMode()) return;
  ShapeReport(seconds);
  const auto x = [](std::atomic<uint64_t>& a) { return a.exchange(0, std::memory_order_relaxed); };
  uint64_t age[5], audit[2][2], take[kTakeKinds], lag[5];
  for (int i = 0; i < 5; ++i) age[i] = x(st_lat_age[i]);
  for (int i = 0; i < 5; ++i) lag[i] = x(st_lat_lag[i]);
  for (int i = 0; i < kTakeKinds; ++i) take[i] = x(st_lat_take[i]);
  const uint64_t epochs = g_view_history.epoch - g_lat_epoch_reported;
  g_lat_epoch_reported = g_view_history.epoch;
  for (int i = 0; i < 2; ++i)
    for (int j = 0; j < 2; ++j) audit[i][j] = x(st_lat_audit[i][j]);
  REXLOG_INFO("[me3-umbra-latent] {} s, mode {}: tests {} (keyed {}, no box key {}, other views {}, no issue {}, "
              "ambiguous {}; key tested the frame before {}); counts collected {} (not taken {}: camera epoch {} / order {} "
              "/ zero too stale to start {} / awaiting confirm {}; arrived 0/1/2/3/4+ frames after the issue "
              "{}/{}/{}/{}/{}), dropped {}; reads {} (not of a keyed batch {}): occluded {} / visible {} / no count {} / too old {} "
              "/ camera moved {} / other volume {} / turn kept {} / turn old {} / still {}; occluded ages 1-2/3-5/6-10/"
              "11-20/21+ {}/{}/{}/{}/{}; audit against the read's own GPU count: occluded->zero {} / occluded->NONZERO "
              "{} / visible->zero {} / visible->nonzero {}; answered occluded {}, A/B 208 off reads {}, real counts "
              "kept {}; camera epochs this report {} (now {}); slots {}; pending {}",
              seconds, LatentMode(), x(st_lat_tests), x(st_lat_keyed), x(st_lat_nokey), x(st_lat_subview),
              x(st_lat_noissue), x(st_lat_ambiguous), x(st_lat_repeat), x(st_lat_collected), x(st_lat_held),
              take[kTakeEpoch], take[kTakeOrder], take[kTakeStale], take[kTakeConfirm], lag[0], lag[1], lag[2], lag[3],
              lag[4], x(st_lat_dropped), x(st_lat_reads), x(st_lat_unmatched), x(st_lat_hidden), x(st_lat_visible),
              x(st_lat_none), x(st_lat_old), x(st_lat_moved), x(st_lat_bounds), x(st_lat_turn_kept),
              x(st_lat_turn_old), x(st_lat_still), age[0], age[1], age[2], age[3], age[4], audit[1][0], audit[1][1],
              audit[0][0], audit[0][1], x(st_lat_given), x(st_lat_ab_off), x(st_lat_real), epochs, g_view_history.epoch,
              g_lat_used, g_lat_pending.size());
  REXLOG_INFO("[me3-umbra-skip] {} s (retest visible every {} frames, occluded every {}; CPU answers {}): batches "
              "compacted {} (wholly skipped {}), tests drawn of them {}; skipped: visible {} / occluded {} / CPU {}; "
              "occluded nodes re-tested {} (box not the counted one {}); skipped reads answered occluded {} / visible "
              "{} (not matched {}); audit, the first real count after an occluded skip: zero {} / NONZERO {}",
              seconds, REXCVAR_GET(me3_umbra_retest_frames), REXCVAR_GET(me3_umbra_retest_occluded),
              CpuMode() == 2 ? "on" : "off", x(st_skip_batches), x(st_skip_empty), x(st_skip_drawn),
              x(st_skip_kind[kSkipVisible]), x(st_skip_kind[kSkipOccluded]), x(st_skip_kind[kSkipCpu]),
              x(st_skip_occ_tested), x(st_skip_occ_moved), x(st_skip_read_occ), x(st_skip_read_vis),
              x(st_skip_unmatched), x(st_skip_audit[0]), x(st_skip_audit[1]));
  REXLOG_INFO("[me3-umbra-gaps] {} s: keys last counted occluded, re-tested by Umbra after 0-1/2-4/5-10/11-30/31-110/"
              "111+ frames {}/{}/{}/{}/{}/{}; occluded counts dropped as too old (read answered visible) {} (many with "
              "gaps over me3_umbra_latent_frames: try me3_umbra_latent_still_frames = 240, Lazarus's code default)",
              seconds, x(st_lat_gap[0]), x(st_lat_gap[1]), x(st_lat_gap[2]), x(st_lat_gap[3]), x(st_lat_gap[4]),
              x(st_lat_gap[5]), x(st_lat_old_occ));
  if (!CpuMode()) return;
  uint64_t cmp[2][2];
  for (int i = 0; i < 2; ++i)
    for (int j = 0; j < 2; ++j) cmp[i][j] = x(st_cpu_cmp[i][j]);
  const uint64_t frames = x(st_cpu_frames), usable_age = x(st_cpu_age);
  const uint64_t unusable[3] = {x(st_cpu_unusable[0]), x(st_cpu_unusable[1]), x(st_cpu_unusable[2])};
  const uint64_t usable = frames >= unusable[0] + unusable[1] + unusable[2]
                              ? frames - unusable[0] - unusable[1] - unusable[2] : 0;
  // The newest grid's depths (the convention check): nearest / farthest percentiles 0/1/10/50/90/99/100.
  std::string depths = "no grid";
  if (auto grid = renut::gpu::OcclusionDepthLatest(); grid && !grid->cells.empty()) {
    std::vector<float> nearest, farthest;
    for (size_t i = 0; i + 1 < grid->cells.size(); i += 2) {
      nearest.push_back(grid->cells[i]);
      farthest.push_back(grid->cells[i + 1]);
    }
    std::sort(nearest.begin(), nearest.end());
    std::sort(farthest.begin(), farthest.end());
    const auto pct = [](const std::vector<float>& v) {
      const size_t k = v.size();
      return fmt::format("{:.5g}/{:.5g}/{:.5g}/{:.5g}/{:.5g}/{:.5g}/{:.5g}", v[0], v[k / 100], v[k / 10], v[k / 2],
                         v[k * 9 / 10], v[k * 99 / 100], v[k - 1]);
    };
    depths = fmt::format("grid of frame {} {}x{}: nearest {}, farthest {}", grid->frame, grid->width, grid->height,
                         pct(nearest), pct(farthest));
  }
  const uint64_t tests = x(st_cpu_tests);
  REXLOG_INFO("[me3-umbra-cpu] {} s, mode {}: depth captures {} (full-size depth resolves reduced), frames noted {}, "
              "grid usable {} (age {:.1f} frames), not usable: none or too old {} / camera epoch {} / camera moved {}; "
              "new grids {}; tests {} (no usable grid {}): occluded {} / visible {} / near plane {} / not wholly on its "
              "screen {}; {:.0f} us a frame; against the GPU counts: CPU occluded / GPU occluded {}, CPU occluded / "
              "GPU VISIBLE {}, CPU visible / GPU occluded {}, both visible {}; added over latent (CPU occluded, latent "
              "answered visible) by GPU count zero {} / NONZERO {}; CPU occluded overruled by a newer visible count {}; "
              "reads answered occluded {} / visible {}; {}",
              seconds, CpuMode(), renut::gpu::OcclusionDepthCaptures(), frames, usable,
              usable ? double(usable_age) / double(usable) : 0.0, unusable[0], unusable[1], unusable[2],
              x(st_cpu_grids), tests, x(st_cpu_nogrid), x(st_cpu_occ), x(st_cpu_vis), x(st_cpu_near),
              x(st_cpu_offscreen), frames ? double(x(st_cpu_test_ns)) / 1000.0 / double(frames) : 0.0, cmp[1][0],
              cmp[1][1], cmp[0][0], cmp[0][1], x(st_cpu_extra[0]), x(st_cpu_extra[1]), x(st_cpu_overruled),
              x(st_cpu_answered[1]), x(st_cpu_answered[0]), depths);
}

// ---- the report (every me3_occlusion_queries_report_s seconds) -------------------------------------------------------
void MaybeReport() {
  static const int64_t every = REXCVAR_GET(me3_occlusion_queries_report_s);
  if (every <= 0) return;
  static std::atomic<int64_t> last{0};
  static std::atomic<uint64_t> last_frames{0};
  const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                          std::chrono::steady_clock::now().time_since_epoch()).count();
  int64_t prev = last.load(std::memory_order_relaxed);
  if (prev == 0) {
    last.compare_exchange_strong(prev, now);
    return;
  }
  if (now - prev < every || !last.compare_exchange_strong(prev, now)) return;
  const uint64_t frames = g_sa2_game_frames.load(std::memory_order_relaxed);
  const uint64_t frames_in = frames - last_frames.exchange(frames, std::memory_order_relaxed);
  const int pool = g_pool_state.load(std::memory_order_relaxed);
  std::string readers;
  for (int t = 0; t < kTags; ++t) {
    uint64_t o[kOutCount], all = 0;
    for (int k = 0; k < kOutCount; ++k) all += (o[k] = st_tag[t][k].exchange(0, std::memory_order_relaxed));
    const uint64_t waits = st_tag_waits[t].exchange(0, std::memory_order_relaxed);
    const uint64_t wait_us = st_tag_wait_us[t].exchange(0, std::memory_order_relaxed);
    if (!all) continue;
    readers += fmt::format(" {}: {} reads, zero {} / nonzero {} / not ready same frame {} / not ready timed out {} / "
                           "no host draw {} / broken {} / unknown {}, waited {} times {:.1f} ms;",
                           kTagNames[t], all, o[kOutZero], o[kOutNonzero], o[kOutLateSame], o[kOutLate],
                           o[kOutNoDraws], o[kOutBroken], o[kOutUnknown], waits, double(wait_us) / 1000.0);
  }
  uint64_t ready[4], late[kULCount];
  for (int i = 0; i < 4; ++i) ready[i] = st_age_ready[i].exchange(0, std::memory_order_relaxed);
  for (int i = 0; i < kULCount; ++i) late[i] = st_umbra_late[i].exchange(0, std::memory_order_relaxed);
  const auto vv = g_agreement[0][1].exchange(0), vh = g_agreement[0][0].exchange(0);
  const auto iz = g_border[0][0].exchange(0), iv = g_border[0][1].exchange(0);
  const auto rz = g_border[1][0].exchange(0), rv = g_border[1][1].exchange(0);
  if (iz || iv || rz || rv)
    REXLOG_INFO("[me3-raster-border] interior zero {} nonzero {} ring zero {} nonzero {}", iz, iv, rz, rv);
  const auto hh = g_agreement[1][0].exchange(0), hv = g_agreement[1][1].exchange(0);
  if (vv + vh + hh + hv)
    REXLOG_INFO("[me3-raster-audit] matched {} issues: CPU hidden GPU zero {} nonzero {}; CPU visible GPU zero {} nonzero {}",
                vv + vh + hh + hv, hh, hv, vh, vv);
  REXLOG_INFO("[me3-queries] {} s, {} frames: {} queries begun, {} ended, {} host draws in them (pool {}); reads:{} "
              "real answers by age 0/1/2/3+ frames {}/{}/{}/{}; camera cuts {}, 'no pixels' reads answered visible "
              "after a cut {}; InitViews calls {}; umbra same-frame tests counted a frame or more late (diagnostic, "
              "not answered): zero {} / nonzero {} / no host draw {} / broken or reused {} / never ready {} / "
              "dropped {}; late reads answered without a wait from the previous frame: visible {}, shadow hidden {}",
              now - prev, frames_in, st_begun.exchange(0, std::memory_order_relaxed),
              st_ended.exchange(0, std::memory_order_relaxed), st_draws.exchange(0, std::memory_order_relaxed),
              pool == 1 ? "created" : pool == 2 ? "NOT available" : "not made yet",
              readers.empty() ? std::string(" none;") : readers, ready[0], ready[1], ready[2], ready[3],
              st_cuts.exchange(0, std::memory_order_relaxed), st_cut_overrides.exchange(0, std::memory_order_relaxed),
              st_init_views.exchange(0, std::memory_order_relaxed), late[kULZero], late[kULNonzero], late[kULNoDraws],
              late[kULBroken], late[kULNeverReady], late[kULDropped],
              st_nowait_visible.exchange(0, std::memory_order_relaxed),
              st_nowait_shadow.exchange(0, std::memory_order_relaxed));
  // ME3 (2026-12-14, query-wait measurement): where the waited-for queries were, by A/B half.
  std::string halves;
  for (int h = 1; h >= 0; --h) {
    uint64_t n[kWaitWhere], us[kWaitWhere], all_us = 0;
    for (int w = 0; w < kWaitWhere; ++w) {
      n[w] = st_wait_where[h][w].exchange(0, std::memory_order_relaxed);
      all_us += (us[w] = st_wait_where_us[h][w].exchange(0, std::memory_order_relaxed));
    }
    const uint64_t fr = st_half_frames[h].exchange(0, std::memory_order_relaxed);
    if (!fr && !all_us) continue;
    halves += fmt::format("{} {} frames, {:.2f} ms waited a frame: END not recorded yet {} ({:.1f} ms), list not "
                          "submitted {} ({:.1f} ms), on the GPU {} ({:.1f} ms); ",
                          h ? "early submits on:" : "early submits OFF (A/B target 183):", fr,
                          fr ? double(all_us) / 1000.0 / double(fr) : 0.0, n[0], double(us[0]) / 1000.0, n[1],
                          double(us[1]) / 1000.0, n[2], double(us[2]) / 1000.0);
  }
  REXLOG_INFO("[me3-queries-wait] {} s: {}(the wait's start: where the query was)", now - prev, halves);
  const uint64_t nw[3] = {st_nw_visible.exchange(0), st_nw_hidden.exchange(0), st_nw_drawn.exchange(0)};
  if (nw[0] | nw[1] | nw[2])
    REXLOG_INFO("[occlusion-no-wait] {} s, {} frames: late answers: known visible {}, known hidden {}, not known (drawn) {}; "
                "against the count that came: hidden was right {}, WRONG {}; drawn was right {}, for nothing {}; not checked {}",
                now - prev, frames_in, nw[0], nw[1], nw[2], st_nw_check[0][0].exchange(0), st_nw_check[0][1].exchange(0),
                st_nw_check[1][1].exchange(0), st_nw_check[1][0].exchange(0), st_nw_unchecked.exchange(0));
  LatentReport(now - prev);  // ME3 (2026-12-22, me3_umbra_latent)
}

}  // namespace

// ---- hooks --------------------------------------------------------------------------------------------------------
// ME3 (2026-12-13, occlusion queries port): IDirect3DQuery9::Issue(query, flags) [sub_82E81F80; ME2 sub_82A90458,
// matcher 0.97, same query offsets; ME3's body has an extra device+0x2B40 block, irrelevant here: the original always
// runs after this]. BEGIN / END of an occlusion query go to Renut's render thread in draw order.
bool Me3RasterCutWindow() {
  const auto cut = g_cut_frame.load(std::memory_order_relaxed);
  const auto now = g_sa2_game_frames.load(std::memory_order_relaxed);
  return cut && now >= cut && now - cut < uint64_t(CutVisibleFrames());
}

uint64_t Me3QuerySerial() { return g_seq.load(std::memory_order_relaxed); }

// ME3 (2026-12-22, me3_umbra_latent): command 5's hook (me3_occlusion_raster.cpp). Before the original: the batch
// planned and its skipped tests taken out (returns the tests left; only with 'allow_skip': the hook's mode-0 path); after
// it: the batch put back and its issues noted ('before' = Me3QuerySerial() before the original). UE3's render thread.
bool Me3UmbraLatentOn() {
#if SA2_RENUT_RENDERER
  return LatentActive() && banjo::renut_gpu::Active();
#else
  return false;
#endif
}
// Lazarus's "no forced kick" (2026-12-22, second pass): command 6 kicks the command buffer when command 5 counted tests
// ([commander+0x6C]); latent answers never wait for this batch's counts, so with them live the counter is cleared.
bool Me3UmbraLatentLive() {
#if SA2_RENUT_RENDERER
  return LatentMode() == 2 && LatentActive() && banjo::renut_gpu::Active();
#else
  return false;
#endif
}
uint32_t Me3UmbraLatentBefore(uint8_t* base, uint32_t commander, uint32_t recs, uint32_t n, bool allow_skip) {
#if SA2_RENUT_RENDERER
  return Me3UmbraLatentOn() ? LatentBefore(base, commander, recs, n, allow_skip) : n;
#else
  (void)base, (void)commander, (void)recs, (void)allow_skip;
  return n;
#endif
}
void Me3UmbraLatentAfter(uint8_t* base, uint32_t commander, uint64_t before) {
#if SA2_RENUT_RENDERER
  if (LatentMode()) LatentAfter(base, commander, before);  // always: the batch must be put back
#else
  (void)base, (void)commander, (void)before;
#endif
}
void Me3TagPrediction(uint32_t query, uint64_t before, uint8_t prediction, const Me3BoxAudit* box) {
  if (!query) return;
  const uint64_t seq = LatestIssue(query);
  if (seq <= before) return;
  std::lock_guard lock(g_umbra_late_mutex);
  g_prediction[seq % kUmbraLateRing] = {(seq << 1) | (prediction == 2), box ? *box : Me3BoxAudit{}};
}

bool Me3SkipUmbraView() {
#if SA2_RENUT_RENDERER
  return banjo::renut_gpu::Me3UmbraSkipOn() && banjo::renut_gpu::Active() && Enabled();
#else
  return false;
#endif
}

#if SA2_RENUT_RENDERER
namespace {
void InstallQueryHooks() {
  static const bool installed = [] {
    g_occlusion_before_draw = BeforeDraw;
    g_occlusion_after_draw = AfterDraw;
    g_occlusion_kick_wanted = KickWanted;  // ME3 (2026-12-14, me3_occlusion_queries_kick)
    render_thread::SetCarriedOp(CarriedOcclusion);
    return true;
  }();
  (void)installed;
}
uint64_t NewIssue(uint32_t query) {
  const uint64_t seq = g_seq.fetch_add(1, std::memory_order_relaxed) + 1;
  Record& r = g_records[seq & (kRecords - 1)];
  r.state.store(kOpen, std::memory_order_relaxed);
  r.count.store(0, std::memory_order_relaxed);
  r.frame.store(g_sa2_game_frames.load(std::memory_order_relaxed), std::memory_order_relaxed);
  r.seq.store(seq, std::memory_order_release);
  SetLatestIssue(query, seq);
  st_begun.fetch_add(1, std::memory_order_relaxed);
  return seq;
}
}  // namespace
// me3_native_umbra_tests.cpp: a box test's BEGIN and END as one record; its queue item runs *Me3QueryRenderOp() around the
// box. Null: queries off, or not Renut's.
using Me3QueryOp = void (*)(uint64_t end_seq, uint64_t begin_seq);
Me3QueryOp Me3QueryRenderOp() {
  if (!banjo::renut_gpu::Active() || !Enabled()) return nullptr;
  InstallQueryHooks();
  return CarriedOcclusion;
}
uint64_t Me3QueryIssue(uint32_t query) {
  st_ended.fetch_add(1, std::memory_order_relaxed);
  return NewIssue(query);
}
bool Me3QueryCount(uint64_t seq, uint32_t& count) { return PreviousCount(seq, count); }
// ME3 (2026-12-23): for me3_own_visibility.cpp: tests of no guest query, and the camera rules' view history.
uint64_t Me3OwnVisIssue() {
  const uint64_t seq = g_seq.fetch_add(1, std::memory_order_relaxed) + 1;
  Record& r = g_records[seq & (kRecords - 1)];
  r.state.store(kOpen, std::memory_order_relaxed);
  r.count.store(0, std::memory_order_relaxed);
  r.frame.store(g_sa2_game_frames.load(std::memory_order_relaxed), std::memory_order_relaxed);
  r.seq.store(seq, std::memory_order_release);
  return seq;
}
bool Me3OwnVisMainView(const uint8_t* base, uint32_t view) {
  if (!LatentActive() || g_lat_view_latest != g_sa2_game_frames.load(std::memory_order_relaxed)) return false;
  const float area = LoadF(base, view + 0x3C) * LoadF(base, view + 0x40);
  return std::isfinite(area) && area > 0.0f && area >= 0.5f * g_main_area && IsKeptView(base, view, g_lat_view_latest);
}
bool Me3OwnVisCamera(uint64_t then, uint64_t now, float& rot, float& move) {
  const LatViewAt* a = LatViewEntry(then);
  return a && a->epoch == g_view_history.epoch && CameraDelta(then, now, rot, move);
}
bool Me3OwnVisSameShot(uint64_t then, uint64_t now, float& rot, float& move) {
  const LatViewAt* a = LatViewEntry(then);
  return a && a->shot == g_shot && CameraDelta(then, now, rot, move);
}
bool Me3OwnVisOnScreen(const float lo[3], const float hi[3], uint64_t frame) {
  Me2OcclusionBounds b;
  std::copy(lo, lo + 3, b.lo);
  std::copy(hi, hi + 3, b.hi);
  return BoxOnScreenAt(b, frame);
}
#endif

REX_EXTERN(__imp__sub_82E81F80);
REX_HOOK_RAW(sub_82E81F80) {
#if SA2_RENUT_RENDERER
  const uint32_t query = ctx.r3.u32, flags = ctx.r4.u32;
  if (query && (flags & 3) && banjo::renut_gpu::Active() && Enabled() && LoadBE(base, query + 4) == 9) {
    InstallQueryHooks();
    static const bool carry = REXCVAR_GET(me3_occlusion_queries_carry);
    const uint32_t device = LoadBE(base, query);
    if (device && !renut::gpu::IsRecordingCommandBuffer(device)) {
      // A Begin*Vertices draw before the BEGIN / END belongs before it (Umbra's test box: BeginIndexedVertices).
      renut::gpu::FlushDeferredVertices(device);
      if (flags & 2) {
        const uint64_t seq = NewIssue(query);
        if (carry)
          render_thread::CarryBegin(seq);
        else
          render_thread::Queue([seq] { BeginLocked(seq); });
      }
      if (flags & 1) {
        if (const uint64_t seq = LatestIssue(query)) {
          st_ended.fetch_add(1, std::memory_order_relaxed);
          if (carry)
            render_thread::CarryEnd(seq);
          else
            render_thread::Queue([seq] { EndLocked(seq); });
        }
      }
    }
  }
#endif
  __imp__sub_82E81F80(ctx, base);
}

// ME3 (2026-12-13, occlusion queries port): GetData of an occlusion query (r3 query, type +4 = 9; r4 pData), called by
// me3_hooks.cpp's sub_82E82230 hook. True = answered here (count written, S_OK); false = me3_occlusion_queries off or
// Renut not active: me3_hooks.cpp answers with its stub. Never S_FALSE (see the header).
extern "C" bool Me3OcclusionGetData(PPCContext& ctx, uint8_t* base) {
#if SA2_RENUT_RENDERER
  if (!banjo::renut_gpu::Active() || !Enabled()) return false;
  const uint32_t query = ctx.r3.u32, out = ctx.r4.u32;
  const int tag = t_tag;
  static const int32_t wait_us = REXCVAR_GET(me3_occlusion_queries_wait_us);
  int outcome = kOutUnknown;
  uint64_t seq = 0;
  // Umbra's command 6 reads its tests in the call that issued them: never waited for.
  // An unissued query normally returns kVisible. A reused handle can still
  // carry an older zero from the other A/B half. Never consult it for a
  // skipped command 5. Keep the guest command 6 and its refcounts intact.
  const bool skipped = tag == kTagUmbra && Me3UmbraReadSkipped();
  // ME3 (2026-12-22, me3_umbra_retest_* / me3_umbra_cpu 2): a test command 5 skipped (no box drawn): its query's issue
  // is an older one (maybe of another box), so never Answer(): the answer kept for it.
  const LatQuery* latent_query = tag == kTagUmbra && !skipped && LatentMode() ? LatentQuery(query) : nullptr;
  if (latent_query && latent_query->skip) {
    const uint32_t answer = SkippedAnswer(*latent_query);
    if (out) *reinterpret_cast<uint32_t*>(base + out) = __builtin_bswap32(answer);
    ctx.r3.u64 = 0;  // S_OK
    MaybeReport();
    return true;
  }
  uint32_t count = skipped ? kVisible : Answer(query, tag, tag == kTagUmbra ? 0 : wait_us, outcome, seq);
  if (skipped) banjo::renut_gpu::Me3UmbraVisible();
  if (tag == kTagUmbra && outcome == kOutLateSame && seq && !LatentMode()) UmbraLatePush(seq);  // diagnostic, later
  // ME3 (2026-12-22, me3_umbra_latent): Umbra's read answered from earlier frames' counts of the same test box (mode 2,
  // and not in the off half of A/B 208); a real count of this very issue (rare: already on the GPU) is kept.
  if (tag == kTagUmbra && !skipped && LatentMode()) {
    uint32_t latent = kVisible;
    if (!latent_query && !LatentActive()) {
      st_lat_ab_off.fetch_add(1, std::memory_order_relaxed);  // the off half of A/B 208: no batch was planned
    } else if (LatentRead(latent_query, latent) && LatentMode() == 2) {
      if (outcome == kOutZero || outcome == kOutNonzero) {
        st_lat_real.fetch_add(1, std::memory_order_relaxed);
      } else {
        count = latent;
        if (!latent) st_lat_given.fetch_add(1, std::memory_order_relaxed);
      }
    }
  }
  // me3_occlusion_queries_cut_visible_frames: right after a camera cut, UE3's own "no pixels" answers (from the old
  // camera) are visible. Not Umbra's (ME2: tags 1-4 only).
  if (tag != kTagUmbra && count == 0 && CutVisibleFrames() > 0) {
    const uint64_t cut = g_cut_frame.load(std::memory_order_relaxed);
    const uint64_t now = g_sa2_game_frames.load(std::memory_order_relaxed);
    if (cut && now >= cut && now - cut < uint64_t(CutVisibleFrames())) {
      count = kVisible;
      st_cut_overrides.fetch_add(1, std::memory_order_relaxed);
    }
  }
  st_tag[tag][outcome].fetch_add(1, std::memory_order_relaxed);
  if (out) *reinterpret_cast<uint32_t*>(base + out) = __builtin_bswap32(count);
  ctx.r3.u64 = 0;  // S_OK
  MaybeReport();
  return true;
#else
  (void)ctx;
  (void)base;
  return false;
#endif
}

// ME3 (2026-12-13, occlusion queries port): the readers' tags (statistics, and which reads the cut override and the
// wait apply to). ME2's ME2_OCCLUSION_READER.
// 'object' = what the game keeps its own answer by: 82A12140 [[r4]+8] in the view state's history (r3+0x6B0), 82807130 [r4],
// 82A05438 the pair r4, r5 in r3+0x24 (me3_occlusion_no_wait).
#define ME3_OCCLUSION_READER(addr, tag, ...)  \
  REX_EXTERN(__imp__sub_##addr);              \
  REX_HOOK_RAW(sub_##addr) {                  \
    const int saved = t_tag;                  \
    const ObjectKey saved_object = t_object;  \
    t_tag = tag;                              \
    t_object = ObjectKey __VA_ARGS__;         \
    __imp__sub_##addr(ctx, base);             \
    t_tag = saved;                            \
    t_object = saved_object;                  \
  }
ME3_OCCLUSION_READER(82A12140, kTagPrim, {ctx.r3.u32, LoadBE(base, LoadBE(base, ctx.r4.u32) + 8), 0u})    // per-primitive occlusion read (ME2 sub_82696410, tag 2); high
ME3_OCCLUSION_READER(82807130, kTagPrim2, {ctx.r3.u32, LoadBE(base, ctx.r4.u32), 0u})   // ME3's second per-primitive reader (no ME2 counterpart); medium
ME3_OCCLUSION_READER(82A05438, kTagShadow, {ctx.r3.u32, ctx.r4.u32, ctx.r5.u32 ^ 0x80000000u})  // shadow occlusion read (ME2 sub_82696780 + sub_826A7690, tags 3/4); high
#undef ME3_OCCLUSION_READER

// ME3 (2026-12-13, occlusion queries port): InitViews (r3 = FSceneRenderer; ME2 sub_8269B220, which ME2 only counted).
// Before the original: the camera-cut observer (ME2 fed it from its per-view Umbra hook sub_8274AA38; ME3's per-view
// Umbra functions belong to me3_occlusion_raster.cpp, and InitViews runs before the readers, also in levels without
// Umbra), then the report clock.
REX_EXTERN(__imp__sub_82A098C0);
REX_HOOK_RAW(sub_82A098C0) {
#if SA2_RENUT_RENDERER
  if (Enabled()) {
    st_init_views.fetch_add(1, std::memory_order_relaxed);
    // ME3 (2026-12-14): the frame's half for "ms waited a frame" (InitViews runs once a view family: about once a frame)
    if (const uint64_t f = g_sa2_game_frames.load(std::memory_order_relaxed); f != g_half_frame_seen) {
      g_half_frame_seen = f;
      st_half_frames[banjo::renut_gpu::EarlySubmitOn() ? 1 : 0].fetch_add(1, std::memory_order_relaxed);
    }
    ObserveCamera(base, ctx.r3.u32);
    UmbraLateDrain();
    if (LatentActive()) LatentCollect(g_sa2_game_frames.load(std::memory_order_relaxed));  // ME3 (2026-12-22)
    MaybeReport();
  }
#endif
  const bool early = Me3BeginEarlyRaster(base, ctx.r3.u32);
  __imp__sub_82A098C0(ctx, base);
  if (early) Me3EndEarlyRaster();
}
