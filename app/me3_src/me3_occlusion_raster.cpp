// Mass Effect 3 - the CPU occlusion rasterizer for Umbra's occlusion tests (port of ME2's me2_occlusion_raster.cpp,
// me2_occlusion_cpu_source 1).
//
// ME3 (2026-12-13): WHY
//   Umbra (ME3 links UmbraOB 2.3.0) issues a batch of occlusion tests (command 5, sub_82AC4760: Issue BEGIN, a test box,
//   Issue END for each) and reads their counts in the same resolveVisibility call (command 6, sub_82AC4970). Renut's
//   renderer does not count samples, so me3_hooks.cpp answers every GetData "visible" (100000): no occlusion culling. ME2
//   solved the same with a software rasterizer: the static depth draw lists' meshes are drawn on the CPU with the
//   current camera before Umbra's traversal, and each test box is answered from that buffer.
//
// ME3 (2026-12-13): WHAT THE ENGINE HAS (TU6, work/me3_raster_layouts.tsv + me3_raster_notes.md; "medium" rows are
//   checked by the probe below)
//   - Per view (render thread): sub_82FF46B0(r3 = [view+0x488], r4 = the Umbra commander = [0x83AFC914]); commander
//     +0x50 view, +0x58 FScene (= [renderer+0]), +0x68 FSceneRenderer (stored by sub_82AC56D0 on every call).
//   - FScene + DPG * 0xE58 (DPG 1 = world) + {0x08 position-only (links 0x50 bytes), 0x50 opaque depth, 0x98 masked,
//     0xE0 masked blend mode 5 (links 0x58 bytes)}. A list: +0 / +4 an int32 array of set indices (draw order), the
//     links inline at [list+0xC] + index * stride. A link: +0x24 the material flags (policy +0xC; 0x80000000 two-sided),
//     +0xC / +0x10 the elements (12 bytes each, FStaticMesh* at +4).
//   - FStaticMesh: +0 FIndexBuffer*, +4 FVertexFactory*, +0x30 LocalToWorld (row vectors; translation row +0x60,
//     medium), +0x70 WorldToLocal, +0xB0 FirstIndex, +0xB4 NumPrimitives, +0xB8 / +0xBC Min / MaxVertexIndex, +0xC0
//     LODIndex (s8, 0xFF none), +0xD0 flags (bit 31 dynamic data, (>> 25) & 7 type, 0x40000000 reverse culling),
//     +0xE0 / +0xE4 Min / MaxDrawDistanceSquared, +0xE8 FPrimitiveSceneInfo*, +0xF0 Id. Index / vertex buffers and the
//     vertex factory's position streams (+0xD8, 12 bytes each, count +0x198) are as in ME2.
//   - FPrimitiveSceneInfo: +0x10 / +0x14 StaticMeshes (FStaticMesh* array), +0x34 bounds origin, +0x40 box extent,
//     +0x4C sphere radius, +0xB8 LastRenderTime.
//   - FSceneView: +0x230 ViewProjection (world space: Umbra's test boxes are drawn with it, 82AC4760), +0x2F0
//     ViewOrigin, +0x480 LODDistanceFactor, +0xA0 Projection.
//   - Command records ([commander+4] = the Umbra impl): count [impl+0x1B4], base [impl+0x1B8]. Issue records (0x15
//     bytes, packed) at [impl+0x118C] + (base + i) * 0x15: +1 query holder, +5 triangles, +9 vertices, +0xD vertex
//     pointer (float3 BE, world), +0x11 index pointer (u32 BE triples). Result records (0x19 bytes) at [impl+0x1194] +
//     (base + i) * 0x19: +1 the same holder, qword +9 = (count << 1) | wait bit (count 0 = occluded, -1 unanswered).
//
// ME3 (2026-12-13): MODES (me3_occlusion_cpu, read once at start)
//   0 off (default since 2026-12-13): every hook calls the original and does nothing else.
//   1 shadow: the occluders are walked and drawn, every test of command 5 is answered on the CPU and counted
//     (would-be occluded), the originals all run: nothing the game sees changes.
//   2 answer: command 5's original is skipped (no Issue, no box drawn), command 6's original is skipped and each result
//     qword is written (count 0 occluded, 0x100000 visible; no answer = visible). GetData is never called on a query
//     that was not issued (ME3's RHIGetOcclusionQueryResult polls without a cap). Never the default.
//   The probe (me3_occlusion_probe, on) logs what the static analysis could not settle: threads, the LocalToWorld
//   offset, the position format, the result values after command 6, instancing hints.
//
// ME3 (2026-12-13): THREADS
//   Everything (walk, buffer, test answers, statistics) is under one mutex. The per-view hook draws the buffer under it,
//   stamps it with a sequence number and only then opens the "active" window (g_active_seq) for the length of the
//   original sub_82FF46B0 call; a test is answered only when the buffer's stamp is the active one and its
//   view-projection is that of the commander's view. Expected: all of it on the one thread that runs sub_82AC56D0
//   (uncontended mutex); the probe logs the threads.

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/platform.h>
#include <rex/ppc.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>
#include <rex/system/xthread.h>

#include <algorithm>
#include "me3_occlusion_audit.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cmath>
#include <limits>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

// ME3 (2026-12-13): the modes and the probe.
// 2026-12-13 (stage 2a console profile, work/console_runs/s2a_1213): default 1 -> 0. Shadow mode cost ~33 % of UE3's
// render thread (Rasterize 17.9 % + DrawTri 14.4 % self; 15.8 ms a view) to count 22.5 % would-be-occluded tests, and
// the GPU occlusion queries (me3_occlusion_queries.cpp) already cull UE3's draws. Mode 2 only if a later A/B pays.
REXCVAR_DEFINE_BOOL(me3_occlusion_early, false, "ME3/Occlusion", "Start single-view raster jobs at InitViews")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_occlusion_late_lod, false, "ME3/Occlusion", "Check occluder LOD after projected bounds rejection")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_occlusion_worker, false, "ME3/Occlusion", "Rasterize an owned snapshot on a worker, never wait")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_occlusion_geometry_guard, true, "ME3/Occlusion",
                    "Reject unsupported/deformed position streams, instancing, stale buffer bindings and invalid bounds")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_occlusion_cell_conservative, true, "ME3/Occlusion",
                    "Accept occluder cells only when one triangle covers the entire cell")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_occlusion_strict, false, "ME3/Occlusion", "Require current view, static geometry and full depth tiles")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_occlusion_economy, false, "ME3/Occlusion", "Prioritize large simple occluders and reject dense near meshes")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_occlusion_audit, false, "ME3/Occlusion", "Compare shadow predictions to the matching late GPU issue")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(me3_occlusion_cpu, 0, "ME3/Occlusion",
                     "CPU occlusion rasterizer for Umbra's occlusion tests: 0 = off (no work at all), 1 = shadow (draw "
                     "the occluders, answer every test on the CPU and count, change nothing), 2 = answer Umbra from the "
                     "CPU (no test is issued to the GPU). Read at start")
    .range(0, 2)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_occlusion_probe, true, "ME3/Occlusion",
                    "me3_occlusion_cpu 1/2: log the runtime checks of the layouts ('[me3-occlusion-probe]' lines: "
                    "threads, LocalToWorld, vertex format, result values, instancing)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(me3_occlusion_probe_meshes, 64, "ME3/Occlusion",
                     "me3_occlusion_probe: how many meshes (the first extracted) get the LocalToWorld / vertex checks")
    .range(0, 100000)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(me3_occlusion_report_s, 10, "ME3/Occlusion",
                     "me3_occlusion_cpu 1/2: seconds between the '[me3-occlusion]' statistics lines")
    .range(1, 3600)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// ME3 (2026-12-13): the rasterizer's settings (ME2's me2_occlusion_raster_* with ME2's defaults).
REXCVAR_DEFINE_INT32(me3_occlusion_raster_w, 256, "ME3/Occlusion", "The occlusion rasterizer's depth buffer width (pixels)")
    .range(64, 1024)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(me3_occlusion_raster_h, 144, "ME3/Occlusion", "The occlusion rasterizer's depth buffer height (pixels)")
    .range(36, 576)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(me3_occlusion_raster_lists, 3, "ME3/Occlusion",
                     "Which depth draw lists of the world DPG give occluders (bits: 1 position-only +0x08, 2 opaque "
                     "depth +0x50, 4 masked +0x98, 8 masked blend mode 5 +0xE0 - masked materials have holes)")
    .range(1, 15)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(me3_occlusion_raster_tris, 60000, "ME3/Occlusion",
                     "Triangles drawn a view at most (the largest occluders on screen first)")
    .range(1000, 4000000)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_DOUBLE(me3_occlusion_raster_min_px, 24.0, "ME3/Occlusion",
                      "Occluders whose screen rectangle covers fewer pixels (of the rasterizer's buffer) are not drawn")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_DOUBLE(me3_occlusion_raster_min_px_per_tri, 1.0, "ME3/Occlusion",
                      "Occluders with fewer buffer pixels per triangle are not drawn (0 = no limit)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(me3_occlusion_raster_mesh_tris, 32768, "ME3/Occlusion",
                     "Meshes with more triangles are not used as occluders")
    .range(16, 1000000)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(me3_occlusion_raster_mem_mb, 96, "ME3/Occlusion",
                     "Memory for the cached occluder geometry (MB); new meshes beyond it are not used")
    .range(4, 1024)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(me3_occlusion_raster_winding, 1, "ME3/Occlusion",
                     "Back faces: 0 = draw both sides, 1 = cull triangles clockwise on the screen (y down), 2 = cull "
                     "counter-clockwise (ME2's measured value 1; a wrong value only draws back faces: fewer occluded)")
    .range(0, 2)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_occlusion_raster_lod, true, "ME3/Occlusion",
                    "Of a primitive's meshes only the LOD the game draws (its per-primitive LODIndex rule) is an occluder")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_DOUBLE(me3_occlusion_raster_bias, 0.0, "ME3/Occlusion",
                      "A box is occluded only if the occluder's 1/w exceeds the box's 1/w by this fraction")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_INT32(me3_occlusion_raster_walk_full, 30, "ME3/Occlusion",
                     "While the depth draw lists read the same as at the last full walk, the per-mesh checks run only "
                     "every this many walks (0 = every walk)")
    .range(0, 100000)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_occlusion_raster_fast_tests, true, "ME3/Occlusion",
                    "Faster box tests with the same answers (tile-level 'visible'; the rectangle pre-test checks tiles)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(me3_occlusion_raster_front_only, true, "ME3/Occlusion",
                    "me3_occlusion_raster_fast_tests: a closed box (8 vertices, 12 triangles) wholly in front of the "
                    "camera is tested with its front faces only")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_DOUBLE(me3_occlusion_raster_recent_s, 0.25, "ME3/Occlusion",
                      "Only occluders the game rendered within this many seconds of the newest render time among the "
                      "on-screen candidates (their primitive's LastRenderTime +0xB8); 0 = every occluder")
    .range(0.0, 60.0)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace banjo::renut_gpu {
void Me3UmbraBoxes(uint32_t count);
void StartLongLivedThread(void (*fn)(), size_t stack_bytes);
bool Me3RasterWorkerOn();
bool Me3RasterAnswersOn();
bool Me3RasterModeAbOn();
bool Me3RasterEarlyOn();
bool Me3RasterLateLodOn();
}
uint64_t Me3QuerySerial();
bool Me3RasterCutWindow();
// ME3 (2026-12-22, me3_umbra_latent; me3_occlusion_queries.cpp): command 5's batches planned before the original (its
// skipped tests taken out: returns the tests left) and put back / noted after it.
bool Me3UmbraLatentOn();
bool Me3UmbraLatentLive();  // latent answers live this half: command 6's kick counter cleared (no forced kick)
uint32_t Me3UmbraLatentBefore(uint8_t* base, uint32_t commander, uint32_t recs, uint32_t n, bool allow_skip);
void Me3UmbraLatentAfter(uint8_t* base, uint32_t commander, uint64_t before);

bool Me3SkipUmbraView();

namespace {
// Commands 5 and 6 are synchronous within one resolveVisibility call.
// Latch once per view, even when the A/B period ends between commands.
struct SkipView {
  uint32_t commander = 0;
  bool issued_skip = false;
  bool reading = false;
};
thread_local SkipView t_skip;
struct RestoreSkip {
  SkipView saved = t_skip;
  ~RestoreSkip() { t_skip = saved; }
};

// ---- guest memory (ME3 (2026-12-13): every load byte-safe: Umbra's records are packed and unaligned) -------------
uint32_t L32(const uint8_t* base, uint32_t va) {
  uint32_t v;
  std::memcpy(&v, base + va, 4);
  return __builtin_bswap32(v);
}
uint16_t L16(const uint8_t* base, uint32_t va) {
  uint16_t v;
  std::memcpy(&v, base + va, 2);
  return __builtin_bswap16(v);
}
uint32_t L32le(const uint8_t* base, uint32_t va) {
  uint32_t v;
  std::memcpy(&v, base + va, 4);
  return v;
}
uint16_t L16le(const uint8_t* base, uint32_t va) {
  uint16_t v;
  std::memcpy(&v, base + va, 2);
  return v;
}
uint64_t L64(const uint8_t* base, uint32_t va) {
  uint64_t v;
  std::memcpy(&v, base + va, 8);
  return __builtin_bswap64(v);
}
void S64(uint8_t* base, uint32_t va, uint64_t v) {
  v = __builtin_bswap64(v);
  std::memcpy(base + va, &v, 8);
}
float LF(const uint8_t* base, uint32_t va) {
  const uint32_t b = L32(base, va);
  float f;
  std::memcpy(&f, &b, 4);
  return f;
}
float LFle(const uint8_t* base, uint32_t va) {
  const uint32_t b = L32le(base, va);
  float f;
  std::memcpy(&f, &b, 4);
  return f;
}

// Committed guest bytes [va, va + len) (the heaps' own page table), as ME2.
bool Readable(uint32_t va, uint32_t len) {
  if (va < 0x00010000u || len == 0 || uint64_t(va) + len > 0xFFFF0000ull) return false;
  rex::memory::BaseHeap* heap = REX_KERNEL_MEMORY()->LookupHeap(va);
  return heap && (int(heap->QueryRangeAccess(va, va + len - 1)) & int(rex::memory::PageAccess::kReadOnly)) != 0;
}

bool Strict() {
  static const bool strict = REXCVAR_GET(me3_occlusion_strict);
  return strict;
}
int ConfiguredMode() {
  static const int mode = REXCVAR_GET(me3_occlusion_cpu);
  return mode;
}
// ME3 (2026-12-18, A/B target 207, cvar banjo_renut_ab_target): the mode seen by the hooks. The configured mode, or 0 in
// the "off" half of 207 (the game's own GPU occlusion queries: the true mode0 control). Commands 5 and 6 of one view
// must agree (mode 2 issues nothing, so a mode-0 read of its queries would poll forever): sub_82FF46B0 latches the
// mode for the whole view and every hook inside it reads the latch.
thread_local int t_view_mode = -1;
int Mode() {
  if (t_view_mode >= 0) return t_view_mode;
  const int configured = ConfiguredMode();
  return configured && banjo::renut_gpu::Me3RasterModeAbOn() ? configured : 0;
}
struct ViewModeLatch {
  ViewModeLatch() : saved(t_view_mode) { t_view_mode = -1; t_view_mode = Mode(); }
  ~ViewModeLatch() { t_view_mode = saved; }
  int saved;
};
bool Probe() {
  static const bool probe = REXCVAR_GET(me3_occlusion_probe);
  return probe;
}

// ---- ME3 (2026-12-13): addresses (work/me3_raster_layouts.tsv, me3_umbra_addresses.tsv) -------------------------
constexpr uint32_t kCommanderPtr = 0x83AFC914u;        // the Umbra commander singleton (sub_82AC56D0)
constexpr uint32_t kGIsThreadedRendering = 0x83AFB7A4u;
constexpr uint32_t kInstanceCountGlobal = 0x839B4A34u; // RHIDrawIndexedPrimitive's instance loop count (82B65490)
constexpr uint32_t kDpgStride = 0xE58u, kWorldDpg = 1u;
constexpr uint32_t kSceneSpan = 0xF80u;                // DPG 1's lists end at scene + 0xE58 + 0xE0 + 0x48
constexpr uint32_t kListOffset[4] = {0x08u, 0x50u, 0x98u, 0xE0u};
constexpr uint32_t kLinkStride[4] = {0x50u, 0x58u, 0x58u, 0x58u};
constexpr uint32_t kViewSpan = 0x490u;                 // up to LODDistanceFactor +0x480 (and [view+0x488])
constexpr uint32_t kIssueStride = 0x15u, kResultStride = 0x19u;
constexpr uint32_t kVisibleCount = 0x100000u;          // as ME2's kVisible; Umbra reads the count back as an int32

// ---- the cached occluders ----------------------------------------------------------------------------------------
enum Bad : uint8_t {
  kOk = 0,
  kBadDynamic,   // dynamic vertex / index data (flags bit 31)
  kBadType,      // not a triangle list / strip
  kBadPointers,  // index buffer / vertex factory / D3D objects unreadable
  kBadStream,    // no position stream, stride out of range, odd endian
  kBadRange,     // indices or vertices outside their buffers
  kBadTooBig,    // more triangles than me3_occlusion_raster_mesh_tris
  kBadMemory,    // the geometry cache is full
  kBadValues,    // non-finite or absurd positions
  kBadCount
};
const char* kBadName[kBadCount] = {"ok", "dynamic data", "not a triangle list/strip", "unreadable pointers",
                                   "position stream", "index/vertex range", "too many triangles", "cache full",
                                   "bad positions"};

struct Occluder {
  uint8_t transform[64] = {};
  uint32_t mesh = 0, ib = 0, vf = 0, first = 0, prims = 0;
  uint32_t l2w_bits[3] = {};  // LocalToWorld translation (bits), the change check
  uint64_t seen = 0;          // the last walk its mesh was in a list
  float lo[3] = {}, hi[3] = {};
  float min_d2 = 0.0f, max_d2 = 0.0f;
  std::vector<float> v;       // world-space x, y, z
  std::vector<uint32_t> tri;  // 3 local vertex indices a triangle
  uint32_t mesh_id = 0, flags = 0;
  uint32_t psi = 0;           // its FPrimitiveSceneInfo (0: unreadable)
  uint32_t position_stream = 0, vertex_rhi = 0, vertex_d3d = 0;
  uint32_t vertex_fetch[2] = {}, index_d3d = 0, index_fetch[3] = {};
  uint32_t stride = 0, vend = 0xFFFFFFFFu;  // the position stream read (probe)
  int8_t lod = -1;            // its LODIndex byte (+0xC0) sign-extended as the game compares it
  uint8_t list = 0;
  uint8_t cull = 1;  // 0 both sides, 1 the normal side, 2 the reversed side
  uint8_t bad = kOk;
};
// A position stream being readable is insufficient: opaque-depth entries may
// deform vertices, instanced streams are interpreted by a separate native path,
// and a reused VB/IB handle need not still reference the extracted bytes.
enum GeometryReject { kGeometryOk, kGeometryPolicy, kGeometryFormat, kGeometryInstance,
                      kGeometryBinding, kGeometryBounds, kGeometryCount };
REXCVAR_DEFINE_BOOL(me3_occlusion_bounds_diagnostic, false, "ME3/Occlusion",
                     "Log distinct geometry bounds rejections for shadow investigation");
int GeometryTrusted(const uint8_t* base,const Occluder& o) {
  if(o.list!=0)return kGeometryPolicy; // only the proven no-WPO position-only policy
  if(o.stride!=12 || !Readable(o.vf,0x1C8) || L32(base,o.vf+0x198)!=1 ||
     L32(base,o.vf+0xDC)!=12)return kGeometryFormat;
  // 82B63CC8 uses a different, deferred stream path when VF.InstanceCount >1.
  if(L32(base,o.vf+0x1C4)>1)return kGeometryInstance;
  if(L32(base,o.vf+0xD8)!=o.position_stream || !Readable(o.position_stream,0x18) ||
     L32(base,o.position_stream+0x14)!=o.vertex_rhi || !Readable(o.vertex_rhi,12) ||
     L32(base,o.vertex_rhi+8)!=o.vertex_d3d || !Readable(o.vertex_d3d,32) ||
     L32(base,o.vertex_d3d+0x18)!=o.vertex_fetch[0] ||
     L32(base,o.vertex_d3d+0x1C)!=o.vertex_fetch[1] || !Readable(o.ib,0x18))return kGeometryBinding;
  const auto irhi=L32(base,o.ib+0x14);
  if(!Readable(irhi,12) || L32(base,irhi+8)!=o.index_d3d || !Readable(o.index_d3d,32) ||
     L32(base,o.index_d3d)!=o.index_fetch[0] || L32(base,o.index_d3d+0x18)!=o.index_fetch[1] ||
     L32(base,o.index_d3d+0x1C)!=o.index_fetch[2])return kGeometryBinding;
  if(!Readable(o.psi,0x50))return kGeometryBounds;
  for(int c=0;c<3;++c){
    const float origin=LF(base,o.psi+0x34+4*c),extent=LF(base,o.psi+0x40+4*c);
    const float margin=2.0f+extent*.02f;
    if(!std::isfinite(origin) || !std::isfinite(extent) || extent<0 ||
       !std::isfinite(o.lo[c]) || !std::isfinite(o.hi[c]) || o.lo[c]>o.hi[c] ||
       o.lo[c]<origin-extent-margin || o.hi[c]>origin+extent+margin) {
      if (REXCVAR_GET(me3_occlusion_bounds_diagnostic)) {
        static uint32_t seen[128] = {}; static unsigned count = 0;
        bool found = false; for (unsigned i=0;i<count;++i) found |= seen[i]==o.mesh;
        if (!found && count<128 && Readable(o.mesh,0x70)) {
          seen[count++] = o.mesh;
          REXLOG_INFO("[me3-raster-bounds] mesh {:08X} id {} psi {:08X} list {} flags {:08X} lod {} axis {} world {} {} {} .. {} {} {} origin {} {} {} extent {} {} {} translation {} {} {}",
            o.mesh,o.mesh_id,o.psi,o.list,o.flags,int(o.lod),c,o.lo[0],o.lo[1],o.lo[2],o.hi[0],o.hi[1],o.hi[2],
            LF(base,o.psi+0x34),LF(base,o.psi+0x38),LF(base,o.psi+0x3c),LF(base,o.psi+0x40),LF(base,o.psi+0x44),LF(base,o.psi+0x48),
            LF(base,o.mesh+0x60),LF(base,o.mesh+0x64),LF(base,o.mesh+0x68));
        }
      }
      return kGeometryBounds;
    }
  }
  return kGeometryOk;
}
std::vector<Occluder> g_occ;
std::vector<uint32_t> g_free;
std::unordered_map<uint32_t, uint32_t> g_by_mesh;
uint64_t g_bytes = 0;  // geometry held

// ME3 (2026-12-13): every counter of the report, under g_mutex (reset at each report).
struct Stats {
  uint64_t geometry[kGeometryCount] = {};
  uint64_t early = 0, invalid = 0, unused = 0, lod_checks[2] = {}, lod_views[2] = {};
  uint64_t window_tests[2] = {}, window_ready[2] = {}, window_hidden[2] = {};
  uint64_t async_views = 0, busy = 0, completed = 0, expired = 0, worker_ns = 0, sync_ns = 0, submit_ns = 0, cuts = 0;
  uint64_t ready_tests[2] = {}, all_tests[2] = {}, hidden_tests[2] = {}, rejected = 0;
  uint64_t views = 0, no_view = 0, walk_ns = 0, raster_ns = 0, elements = 0, new_meshes = 0, changed = 0, dropped = 0;
  uint64_t drawn_occ = 0, drawn_tris = 0, budget_cut = 0, small = 0, off = 0, lod_out = 0, lod_unknown = 0;
  uint64_t culled_tris = 0, dense = 0, covered_px = 0, bad[kBadCount] = {}, lists_bad = 0, links_bad = 0;
  uint64_t near_clipped = 0, hidden_occ = 0, walk_skips = 0, not_recent = 0;
  // command 5
  uint64_t issue_calls = 0, tests = 0, test_ns = 0, t_occluded = 0, t_visible = 0, t_offscreen = 0;
  uint64_t t_nobuf = 0, t_near = 0, t_badgeom = 0, t_vp_differs = 0, precise = 0, precise_occ = 0;
  uint64_t tile_accepts = 0, front_only = 0, issue_skipped = 0, inst_samples = 0, inst_over1 = 0;
  // command 6
  uint64_t read_calls = 0, read_skipped = 0, results = 0, hits = 0, misses = 0, older = 0, answered = 0;
  uint64_t res_zero = 0, res_unanswered = 0, res_other = 0, cmp[2][2] = {};  // cmp[cpu occluded][result nonzero]
  uint64_t map_cleared = 0;
} g_st;

struct OccInfo {
  uint32_t mesh = 0, id = 0, psi = 0, tris = 0;
  int8_t lod = 0;
  uint8_t list = 0, cull = 0;
  float lo[3] = {}, hi[3] = {};
};
struct Buffer {
  std::vector<OccInfo> info;       // v41: the occluders drawn into this buffer, in draw order
  std::vector<uint32_t> owner;     // w x h: index into info of the cell's nearest occluder (~0 none)
  std::vector<uint32_t> tile_owner;  // per tile: owner of its farthest (minimum) cell
  uint32_t cur_owner = 0;
  uint64_t culled = 0, clipped = 0, covered = 0;
  uint32_t commander = 0, scene = 0;
  int w = 0, h = 0;
  std::vector<float> corner;  // (w + 1) x (h + 1) samples at pixel corners: nearest occluder 1/w (0 = none)
  bool cell_conservative = false;  // latched per buffer, travels with worker ownership
  std::vector<float> pix;     // w x h: conservative cell depth, or legacy corner resolve
  std::vector<float> tile;    // (w / 8) x (h / 8): the farthest pixel of the tile
  int tw = 0, th = 0;
  float vp[16] = {}, cam[3] = {};
  // ME3 (2026-12-13): the near plane lives with the buffer (ME2 kept it thread_local: a test on another thread than
  // the drawing would have used 10).
  float near_w = 10.0f;
  uint64_t seq = 0;   // the per-view call it was drawn for (0 = never)
  uint32_t view = 0;
};
Buffer g_buf;

// ME3 (2026-12-13): g_mutex guards everything above and below except the atomics.
std::mutex g_mutex;
uint64_t g_seq = 0;                        // per-view calls drawn
bool g_async_view = false;  // latched per view under g_mutex
bool g_early_view = false;
std::atomic<uint64_t> g_active_seq{0};     // the stamp of the buffer the running sub_82FF46B0 call's tests may use
struct AnswerRec {
  uint8_t code;
  uint64_t seq;
  uint32_t auditIndex = 0;
};
std::unordered_map<uint32_t, AnswerRec> g_answers;  // query holder (record +1) -> the CPU answer of its test

void InitBuffer(Buffer& b, int w, int h) {
  b.w = w;
  b.h = h;
  b.cell_conservative = REXCVAR_GET(me3_occlusion_cell_conservative);
  b.corner.assign(size_t(w + 1) * size_t(h + 1), 0.0f);
  b.pix.assign(size_t(w) * size_t(h), 0.0f);
  b.owner.assign(size_t(w) * size_t(h), 0xFFFFFFFFu);
  b.tw = (w + 7) / 8;
  b.th = (h + 7) / 8;
  b.tile.assign(size_t(b.tw) * size_t(b.th), 0.0f);
  b.tile_owner.assign(size_t(b.tw) * size_t(b.th), 0xFFFFFFFFu);
}

void Release(Occluder& o) {
  g_bytes -= o.v.capacity() * sizeof(float) + o.tri.capacity() * sizeof(uint32_t);
  std::vector<float>().swap(o.v);
  std::vector<uint32_t>().swap(o.tri);
}

// ME3 (2026-12-13): ME2's Extract with ME3's FStaticMesh offsets (flags +0xD0, LocalToWorld +0x30, Id +0xF0, draw
// distances +0xE0 / +0xE4, PSI +0xE8, LODIndex +0xC0). The index / vertex buffer and stream reads are ME2's.
uint8_t Extract(const uint8_t* base, Occluder& o, uint32_t mesh) {
  static const uint32_t max_tris = uint32_t(REXCVAR_GET(me3_occlusion_raster_mesh_tris));
  static const uint64_t max_bytes = uint64_t(REXCVAR_GET(me3_occlusion_raster_mem_mb)) << 20;
  const uint32_t flags = L32(base, mesh + 0xD0);
  o.flags = flags;
  o.mesh_id = L32(base, mesh + 0xF0);
  o.min_d2 = LF(base, mesh + 0xE0);
  o.max_d2 = LF(base, mesh + 0xE4);
  o.lod = int8_t(base[mesh + 0xC0]);
  const uint32_t psi = L32(base, mesh + 0xE8);
  o.psi = Readable(psi, 0xC0) ? psi : 0;
  if (flags & 0x80000000u) return kBadDynamic;
  const uint32_t type = (flags >> 25) & 7;
  if (type > 1) return kBadType;
  const uint32_t ibo = L32(base, mesh), vf = L32(base, mesh + 4);
  const uint32_t first = L32(base, mesh + 0xB0), prims = L32(base, mesh + 0xB4);
  const uint32_t minv = L32(base, mesh + 0xB8), maxv = L32(base, mesh + 0xBC);
  if (!prims) return kBadType;
  if (prims > max_tris) return kBadTooBig;
  if (!Readable(ibo, 24) || !Readable(vf, 0x19C)) return kBadPointers;
  const uint32_t ib_rhi = L32(base, ibo + 0x14);
  if (!Readable(ib_rhi, 12)) return kBadPointers;
  const uint32_t d3dib = L32(base, ib_rhi + 8);
  if (!Readable(d3dib, 32)) return kBadPointers;
  const uint32_t common = L32(base, d3dib), iaddr = L32(base, d3dib + 0x18), isize = L32(base, d3dib + 0x1C);
  const bool i32 = (common & 0x80000000u) != 0;
  const uint32_t iend = (common >> 29) & 3;
  const uint32_t npos = L32(base, vf + 0x198);
  if (npos == 0 || npos > 16) return kBadStream;
  const uint32_t vbo = L32(base, vf + 0xD8), stride = L32(base, vf + 0xDC);
  o.stride = stride;
  if (stride < 12 || stride > 512 || (stride & 3)) return kBadStream;
  if (!Readable(vbo, 24)) return kBadPointers;
  const uint32_t vb_rhi = L32(base, vbo + 0x14);
  if (!Readable(vb_rhi, 12)) return kBadPointers;
  const uint32_t d3dvb = L32(base, vb_rhi + 8);
  if (!Readable(d3dvb, 32)) return kBadPointers;
  const uint32_t vaddr = L32(base, d3dvb + 0x18) & ~3u, f1 = L32(base, d3dvb + 0x1C);
  o.position_stream=vbo;o.vertex_rhi=vb_rhi;o.vertex_d3d=d3dvb;
  o.vertex_fetch[0]=L32(base,d3dvb+0x18);o.vertex_fetch[1]=f1;
  o.index_d3d=d3dib;o.index_fetch[0]=common;o.index_fetch[1]=iaddr;o.index_fetch[2]=isize;
  const uint32_t vsize = f1 & 0x03FFFFFCu, vend = f1 & 3;
  o.vend = vend;
  if (vend != 0 && vend != 2) return kBadStream;
  if (i32 ? (iend != 0 && iend != 2) : (iend != 0 && iend != 1)) return kBadStream;
  const uint32_t isz = i32 ? 4 : 2;
  const uint64_t nidx = type == 0 ? uint64_t(prims) * 3 : uint64_t(prims) + 2;
  if ((uint64_t(first) + nidx) * isz > isize || maxv < minv || maxv - minv > 0x100000u ||
      (uint64_t(maxv) * stride + 12) > vsize)
    return kBadRange;
  if (!Readable(iaddr + first * isz, uint32_t(nidx * isz)) ||
      !Readable(vaddr + minv * stride, (maxv - minv) * stride + 12))
    return kBadPointers;
  const uint64_t need = (uint64_t(maxv - minv + 1) * 3 + uint64_t(prims) * 3) * 4;
  if (g_bytes + need > max_bytes) return kBadMemory;

  float m[16];
  for (int i = 0; i < 16; ++i) m[i] = LF(base, mesh + 0x30 + 4 * i);
  // Indices -> local vertices (only those referenced).
  static std::vector<int32_t> remap;
  remap.assign(size_t(maxv - minv + 1), -1);
  std::vector<float> verts;
  std::vector<uint32_t> tris;
  tris.reserve(size_t(prims) * 3);
  auto index_at = [&](uint64_t k) -> uint32_t {
    const uint32_t a = iaddr + uint32_t((first + k) * isz);
    if (i32) return iend ? L32(base, a) : L32le(base, a);
    return iend ? L16(base, a) : L16le(base, a);
  };
  auto local = [&](uint32_t idx, uint32_t& out) -> bool {
    if (idx < minv || idx > maxv) return false;
    int32_t& r = remap[idx - minv];
    if (r < 0) {
      const uint32_t a = vaddr + idx * stride;
      const float x = vend ? LF(base, a) : LFle(base, a);
      const float y = vend ? LF(base, a + 4) : LFle(base, a + 4);
      const float z = vend ? LF(base, a + 8) : LFle(base, a + 8);
      if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) return false;
      r = int32_t(verts.size() / 3);
      verts.push_back(x * m[0] + y * m[4] + z * m[8] + m[12]);
      verts.push_back(x * m[1] + y * m[5] + z * m[9] + m[13]);
      verts.push_back(x * m[2] + y * m[6] + z * m[10] + m[14]);
    }
    out = uint32_t(r);
    return true;
  };
  const uint32_t restart = i32 ? 0xFFFFFFFFu : 0xFFFFu;
  if (type == 0) {
    for (uint32_t t = 0; t < prims; ++t) {
      uint32_t a, b, c;
      if (!local(index_at(uint64_t(t) * 3), a) || !local(index_at(uint64_t(t) * 3 + 1), b) ||
          !local(index_at(uint64_t(t) * 3 + 2), c))
        return kBadRange;
      if (a == b || b == c || a == c) continue;
      tris.push_back(a);
      tris.push_back(b);
      tris.push_back(c);
    }
  } else {
    uint32_t i0 = 0, i1 = 0;
    int have = 0, parity = 0;
    for (uint64_t k = 0; k < nidx; ++k) {
      const uint32_t raw = index_at(k);
      if (raw == restart) {
        have = 0;
        parity = 0;
        continue;
      }
      uint32_t li;
      if (!local(raw, li)) return kBadRange;
      if (have < 2) {
        (have == 0 ? i0 : i1) = li;
        ++have;
        continue;
      }
      if (i0 != i1 && i1 != li && i0 != li) {
        tris.push_back(parity ? i1 : i0);
        tris.push_back(parity ? i0 : i1);
        tris.push_back(li);
      }
      parity ^= 1;
      i0 = i1;
      i1 = li;
    }
  }
  if (tris.empty()) return kBadType;
  float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
  for (size_t i = 0; i < verts.size(); i += 3)
    for (int c = 0; c < 3; ++c) {
      lo[c] = std::min(lo[c], verts[i + c]);
      hi[c] = std::max(hi[c], verts[i + c]);
    }
  for (int c = 0; c < 3; ++c)
    if (!(hi[c] - lo[c] < 2.0e6f) || std::fabs(lo[c]) > 1.0e7f) return kBadValues;
  verts.shrink_to_fit();
  tris.shrink_to_fit();
  o.v = std::move(verts);
  o.tri = std::move(tris);
  g_bytes += o.v.capacity() * sizeof(float) + o.tri.capacity() * sizeof(uint32_t);
  std::memcpy(o.lo, lo, sizeof(lo));
  std::memcpy(o.hi, hi, sizeof(hi));
  o.cull = (flags & 0x40000000u) ? 2 : 1;  // ReverseCulling (SetMeshRenderState sub_829C5A40 XORs it in)
  return kOk;
}

// ---- ME3 (2026-12-13): probe of the first meshes (LocalToWorld +0x30, position format) --------------------------
struct MeshProbe {
  uint64_t checked = 0, t_inside = 0, t_near = 0, t_outside = 0, t_nopsi = 0;
  uint64_t ident_ok = 0, ident_bad = 0, col3_ok = 0, col3_bad = 0;
  uint64_t aabb_inside = 0, aabb_outside = 0;
  uint64_t stride12 = 0, stride_other = 0, vend_be = 0, vend_le = 0, vend_other = 0;
  uint64_t inst_words = 0, by_bad[kBadCount] = {};
  uint32_t first_other_stride = 0;
  bool dirty = false;
} g_mp;

void ProbeMesh(const uint8_t* base, const Occluder& o, uint32_t mesh, int ordinal) {
  MeshProbe& p = g_mp;
  p.dirty = true;
  ++p.checked;
  ++p.by_bad[o.bad];
  float l2w[16], w2l[16];
  for (int i = 0; i < 16; ++i) {
    l2w[i] = LF(base, mesh + 0x30 + 4 * i);
    w2l[i] = LF(base, mesh + 0x70 + 4 * i);
  }
  // LocalToWorld x WorldToLocal = identity (row vectors either way round).
  float err = 0.0f;
  for (int r = 0; r < 4; ++r)
    for (int c = 0; c < 4; ++c) {
      float s = 0.0f;
      for (int k = 0; k < 4; ++k) s += l2w[r * 4 + k] * w2l[k * 4 + c];
      const float want = r == c ? 1.0f : 0.0f;
      err = std::max(err, std::isfinite(s) ? std::fabs(s - want) : 1e30f);
    }
  ++(err < 1e-2f ? p.ident_ok : p.ident_bad);
  const bool col3 = std::fabs(l2w[3]) < 1e-4f && std::fabs(l2w[7]) < 1e-4f && std::fabs(l2w[11]) < 1e-4f &&
                    std::fabs(l2w[15] - 1.0f) < 1e-4f;
  ++(col3 ? p.col3_ok : p.col3_bad);
  // The translation (mesh +0x60 = the matrix's row 3) inside the primitive's bounds.
  float org[3] = {}, ext[3] = {}, radius = 0.0f;
  const char* t_where = "no PSI";
  const char* aabb_where = "-";
  if (o.psi) {
    for (int c = 0; c < 3; ++c) {
      org[c] = LF(base, o.psi + 0x34 + 4 * c);
      ext[c] = LF(base, o.psi + 0x40 + 4 * c);
    }
    radius = LF(base, o.psi + 0x4C);
    bool inside = true;
    float d2 = 0.0f;
    for (int c = 0; c < 3; ++c) {
      const float d = std::fabs(l2w[12 + c] - org[c]);
      inside = inside && d <= std::fabs(ext[c]) * 1.01f + 1.0f;
      d2 += d * d;
    }
    const float near_r = std::max(2.0f * std::fabs(radius), 64.0f);
    if (inside) {
      ++p.t_inside;
      t_where = "inside";
    } else if (std::isfinite(d2) && d2 <= near_r * near_r) {
      ++p.t_near;
      t_where = "near";
    } else {
      ++p.t_outside;
      t_where = "OUTSIDE";
    }
    if (o.bad == kOk) {
      bool in = true;
      for (int c = 0; c < 3; ++c) {
        const float m = std::fabs(ext[c]) * 0.02f + 2.0f;
        in = in && o.lo[c] >= org[c] - std::fabs(ext[c]) - m && o.hi[c] <= org[c] + std::fabs(ext[c]) + m;
      }
      ++(in ? p.aabb_inside : p.aabb_outside);
      aabb_where = in ? "inside" : "OUTSIDE";
    }
  } else {
    ++p.t_nopsi;
  }
  if (o.stride == 12) {
    ++p.stride12;
  } else if (o.stride) {
    if (!p.stride_other) p.first_other_stride = o.stride;
    ++p.stride_other;
  }
  if (o.vend == 2) ++p.vend_be;
  else if (o.vend == 0) ++p.vend_le;
  else if (o.vend != 0xFFFFFFFFu) ++p.vend_other;
  // ME3-only instancing streams (SetStreamSource also takes [VF+0x1C0] / [VF+0x1C4]).
  uint32_t i0 = 0, i1 = 0;
  if (o.vf && Readable(o.vf, 0x1C8)) {
    i0 = L32(base, o.vf + 0x1C0);
    i1 = L32(base, o.vf + 0x1C4);
    if (i0 || i1) ++p.inst_words;
  }
  if (ordinal < 8)
    REXLOG_INFO("[me3-occlusion-probe] mesh #{} {:08X} list {} id {} flags {:08X} lod {} draw d2 [{:.4g},{:.4g}) -> {}; "
                "translation ({:.1f},{:.1f},{:.1f}) {} PSI {:08X} bounds ({:.1f},{:.1f},{:.1f}) +- ({:.1f},{:.1f},{:.1f}) "
                "r {:.1f}; L2W x W2L error {:.2g}, column 3 ({:.3g},{:.3g},{:.3g},{:.3g}); stride {} endian {}; world "
                "box ({:.1f},{:.1f},{:.1f})-({:.1f},{:.1f},{:.1f}) {} the bounds; {} tris; VF +0x1C0/+0x1C4 {:08X}/{:08X}",
                ordinal, mesh, o.list, o.mesh_id, o.flags, int(o.lod), o.min_d2, o.max_d2, kBadName[o.bad], l2w[12],
                l2w[13], l2w[14], t_where, o.psi, org[0], org[1], org[2], ext[0], ext[1], ext[2], radius, err, l2w[3],
                l2w[7], l2w[11], l2w[15], o.stride, o.vend, o.lo[0], o.lo[1], o.lo[2], o.hi[0], o.hi[1], o.hi[2],
                aabb_where, o.tri.size() / 3, i0, i1);
}

void Visit(const uint8_t* base, uint32_t mesh, uint32_t policy_flags, uint8_t list, uint64_t walk) {
  if (!Readable(mesh, 0xF4)) return;
  const uint32_t ib = L32(base, mesh), vf = L32(base, mesh + 4);
  const uint32_t first = L32(base, mesh + 0xB0), prims = L32(base, mesh + 0xB4);
  uint32_t t[3];
  for (int c = 0; c < 3; ++c) t[c] = L32(base, mesh + 0x60 + 4 * c);  // ME3 (2026-12-13): translation row +0x60
  auto it = g_by_mesh.find(mesh);
  uint32_t slot;
  if (it != g_by_mesh.end()) {
    slot = it->second;
    Occluder& o = g_occ[slot];
    if (o.ib == ib && o.vf == vf && o.first == first && o.prims == prims && std::memcmp(o.l2w_bits, t, 12) == 0 &&
        (!Strict() || (o.list == list && o.psi == L32(base, mesh + 0xE8) && o.mesh_id == L32(base, mesh + 0xF0) &&
                       o.flags == L32(base, mesh + 0xD0) && !std::memcmp(o.transform, base + mesh + 0x30, 64)))) {
      o.seen = walk;
      return;
    }
    ++g_st.changed;
    Release(o);
  } else {
    if (!g_free.empty()) {
      slot = g_free.back();
      g_free.pop_back();
    } else {
      slot = uint32_t(g_occ.size());
      g_occ.emplace_back();
    }
    g_by_mesh[mesh] = slot;
    ++g_st.new_meshes;
  }
  Occluder& o = g_occ[slot];
  o = Occluder{};
  o.mesh = mesh;
  std::memcpy(o.transform, base + mesh + 0x30, 64);
  o.ib = ib;
  o.vf = vf;
  o.first = first;
  o.prims = prims;
  std::memcpy(o.l2w_bits, t, 12);
  o.seen = walk;
  o.list = list;
  o.bad = Extract(base, o, mesh);
  if (o.bad == kOk && (policy_flags & 0x80000000u)) o.cull = 0;  // two-sided material
  ++g_st.bad[o.bad];
  static const uint64_t probe_n = uint64_t(REXCVAR_GET(me3_occlusion_probe_meshes));
  if (Probe() && g_mp.checked < probe_n) ProbeMesh(base, o, mesh, int(g_mp.checked));
}

// ME3 (2026-12-13): the walk rewritten for ME3's draw lists (inline links, int32 order array, dense 12-byte elements).
// As ME2 the lists are read into a signature first; while it is the last full walk's (and that walk is younger than
// me3_occlusion_raster_walk_full walks) the per-mesh checks and the drop pass are skipped.
struct WalkEntry {
  uint32_t mesh, policy_flags;
  uint8_t list;
};
std::vector<WalkEntry> g_walk_entries;
uint64_t g_walk_sig = 0, g_walk_full = 0, g_walks = 0;

void Walk(const uint8_t* base, uint32_t scene) {
  static const int mask = REXCVAR_GET(me3_occlusion_raster_lists);
  static const uint64_t full_every = uint64_t(REXCVAR_GET(me3_occlusion_raster_walk_full));
  const uint64_t walk = ++g_walks;
  uint64_t sig = 0xCBF29CE484222325ull;
  auto mix = [&sig](uint32_t v) { sig = (sig ^ v) * 0x100000001B3ull; };
  g_walk_entries.clear();
  const uint32_t dpg = scene + kWorldDpg * kDpgStride;
  for (uint8_t li = 0; li < 4; ++li) {
    if (!(mask & (1 << li))) continue;
    const uint32_t list = dpg + kListOffset[li];
    const uint32_t stride = kLinkStride[li];
    const uint32_t order = L32(base, list), num = L32(base, list + 4), links = L32(base, list + 0xC);
    mix(order), mix(num), mix(links);
    if (!num) continue;
    if (num > 200000 || !Readable(order, 4 * num)) {
      ++g_st.lists_bad;
      continue;
    }
    for (uint32_t j = 0; j < num; ++j) {
      const int32_t idx = int32_t(L32(base, order + 4 * j));
      if (idx < 0 || idx > 0x00FFFFFF) {
        ++g_st.links_bad;
        continue;
      }
      const uint32_t link = links + uint32_t(idx) * stride;
      if (!Readable(link, stride)) {
        ++g_st.links_bad;
        continue;
      }
      const uint32_t policy_flags = L32(base, link + 0x24);
      const uint32_t elems = L32(base, link + 0xC), ne = L32(base, link + 0x10);
      mix(uint32_t(idx)), mix(policy_flags), mix(elems), mix(ne);
      if (!ne) continue;
      if (ne > (1u << 20) || !Readable(elems, 12 * ne)) {
        ++g_st.links_bad;
        continue;
      }
      for (uint32_t i = 0; i < ne; ++i) {
        const uint32_t mesh = L32(base, elems + 12 * i + 4);
        mix(mesh);
        if (mesh) g_walk_entries.push_back({mesh, policy_flags, li});
      }
    }
  }
  g_st.elements += g_walk_entries.size();
  if (full_every && sig == g_walk_sig && walk - g_walk_full < full_every) {
    ++g_st.walk_skips;
    return;
  }
  g_walk_sig = sig;
  g_walk_full = walk;
  for (const WalkEntry& e : g_walk_entries) Visit(base, e.mesh, e.policy_flags, e.list, walk);
  // Meshes no longer in any list: their geometry goes (their FStaticMesh may be gone; never read again).
  for (uint32_t s = 0; s < g_occ.size(); ++s) {
    Occluder& o = g_occ[s];
    if (o.mesh && o.seen != walk) {
      g_by_mesh.erase(o.mesh);
      Release(o);
      o = Occluder{};
      g_free.push_back(s);
      ++g_st.dropped;
    }
  }
}

// ---- rasterizer (ME2's) -----------------------------------------------------------------------------------------
// ME3 (2026-12-13): the near plane from the view-projection, both conventions: w where clip z = 0 (-P32 / P22) and
// where clip z = w (P32 / (1 - P22)); the smallest positive one is the near plane (a standard projection gives near /
// far, a reversed-Z one far / near, a reversed infinite one only the second). ME2 took the first only.
float NearOfVp(const float* m, float* cand0, float* cand1) {
  *cand0 = *cand1 = -1.0f;
  int k = 3;
  if (std::fabs(m[7]) > std::fabs(m[k])) k = 7;
  if (std::fabs(m[11]) > std::fabs(m[k])) k = 11;
  if (!(std::fabs(m[k]) > 1e-6f)) return 10.0f;
  const float p22 = m[k - 1] / m[k];
  const float p32 = m[14] - p22 * m[15];
  if (std::fabs(p22) > 1e-6f) *cand0 = -p32 / p22;
  if (std::fabs(1.0f - p22) > 1e-6f) *cand1 = p32 / (1.0f - p22);
  float n = -1.0f;
  for (float c : {*cand0, *cand1})
    if (std::isfinite(c) && c >= 1.0f && c <= 500.0f && (n < 0.0f || c < n)) n = c;
  return n > 0.0f ? n : 10.0f;
}

struct V4 {
  float x, y, z, w;
};
typedef float V4f __attribute__((vector_size(16)));    // 4 floats (SSE / NEON)
typedef int32_t V4i __attribute__((vector_size(16)));  // 4 lane masks (comparisons of V4f)
V4 Xform(const float* m, float x, float y, float z) {
  return {x * m[0] + y * m[4] + z * m[8] + m[12], x * m[1] + y * m[5] + z * m[9] + m[13],
          x * m[2] + y * m[6] + z * m[10] + m[14], x * m[3] + y * m[7] + z * m[11] + m[15]};
}

// Corner samples from different triangles do not prove that the space between
// them is covered. Build an inner coverage bound for each triangle separately.
// A triangle is convex: all four cell corners inside it imply the entire cell
// is inside. Its farthest vertex supplies a lower bound for inverse depth at
// every point of the triangle. Combining these bounds by max remains safe.
void DrawCoveredCells(Buffer& b, const float* p0, const float* p1, const float* p2, int cull) {
  const float* p[3]={p0,p1,p2};
  for(const auto* v:p)
    for(int k=0;k<3;++k)if(!std::isfinite(v[k]))return;
  const double area=(double(p1[0])-p0[0])*(double(p2[1])-p0[1])-
                    (double(p2[0])-p0[0])*(double(p1[1])-p0[1]);
  if(!std::isfinite(area) || std::fabs(area)<1e-6)return;
  if((cull==1 && area>0) || (cull==2 && area<0)){++b.culled;return;}
  const float farthest=std::min({p0[2],p1[2],p2[2]});
  if(!(farthest>0))return;
  const float depth=std::nextafter(farthest,0.0f);
  const double sign=area>0?1.0:-1.0;
  double A[3],B[3],C[3],inset[3];
  for(int k=0;k<3;++k){
    const auto* u=p[(k+1)%3];const auto* v=p[(k+2)%3];
    A[k]=(double(u[1])-v[1])*sign;B[k]=(double(v[0])-u[0])*sign;
    C[k]=(double(u[0])*v[1]-double(u[1])*v[0])*sign;
    // Erode edges by 1/16 of a raster pixel, plus a double arithmetic bound.
    // A conservative miss leaves the object visible; never expand coverage.
    const double error=64.0*std::numeric_limits<double>::epsilon()*
        (std::fabs(A[k])*(b.w+1)+std::fabs(B[k])*(b.h+1)+std::fabs(C[k])+1.0);
    inset[k]=std::min(0.0,A[k])+std::min(0.0,B[k])-
             (1.0/16.0)*(std::fabs(A[k])+std::fabs(B[k]))-error;
  }
  const double bottom=std::min(double(b.h-1),std::floor(double(std::max({p0[1],p1[1],p2[1]}))-1.0));
  const double top=std::max(0.0,std::ceil(double(std::min({p0[1],p1[1],p2[1]}))));
  if(!(top<=bottom))return;
  for(int y=int(top);y<=int(bottom);++y){
    double lo=0.0,hi=b.w-1.0;
    bool empty=false;
    for(int k=0;k<3;++k){
      const double r=B[k]*y+C[k]+inset[k];
      if(A[k]>0)lo=std::max(lo,-r/A[k]);
      else if(A[k]<0)hi=std::min(hi,-r/A[k]);
      else if(r<0)empty=true;
    }
    if(empty || !(lo<=hi))continue;
    const int first=int(std::ceil(lo)),last=int(std::floor(hi));
    float* row=b.pix.data()+size_t(y)*b.w;
    uint32_t* own=b.owner.data()+size_t(y)*b.w;
    for(int x=first;x<=last;++x)if(depth>row[x]){row[x]=depth;own[x]=b.cur_owner;}
  }
}

// One screen triangle (sx, sy in pixels, y down; iz = 1/w) into the corner samples; cull: 0 none, 1 cull clockwise
// (area > 0 with y down), 2 cull counter-clockwise. (ME2's DrawTri without the trace ids.)
void DrawTri(Buffer& b, const float* p0, const float* p1, const float* p2, int cull) {
  if(b.cell_conservative){DrawCoveredCells(b,p0,p1,p2,cull);return;}
  const float area = (p1[0] - p0[0]) * (p2[1] - p0[1]) - (p2[0] - p0[0]) * (p1[1] - p0[1]);
  if (std::fabs(area) < 1e-6f) return;
  if ((cull == 1 && area > 0.0f) || (cull == 2 && area < 0.0f)) {
    ++b.culled;
    return;
  }
  const int x0 = std::max(0, int(std::ceil(std::min({p0[0], p1[0], p2[0]}))));
  const int x1 = std::min(b.w, int(std::floor(std::max({p0[0], p1[0], p2[0]}))));
  const int y0 = std::max(0, int(std::ceil(std::min({p0[1], p1[1], p2[1]}))));
  const int y1 = std::min(b.h, int(std::floor(std::max({p0[1], p1[1], p2[1]}))));
  if (x1 < x0 || y1 < y0) return;
  auto edge = [](const float* u, const float* v, float& A, float& B, float& C) {
    A = u[1] - v[1];
    B = v[0] - u[0];
    C = u[0] * v[1] - u[1] * v[0];
  };
  float A0, B0, C0, A1, B1, C1, A2, B2, C2;
  edge(p1, p2, A0, B0, C0);  // weight of p0
  edge(p2, p0, A1, B1, C1);  // weight of p1
  edge(p0, p1, A2, B2, C2);  // weight of p2
  const float s = area > 0.0f ? 1.0f : -1.0f;
  A0 *= s, B0 *= s, C0 *= s, A1 *= s, B1 *= s, C1 *= s, A2 *= s, B2 *= s, C2 *= s;
  const float inv = 1.0f / std::fabs(area);
  const float z0 = p0[2] * inv, z1 = p1[2] * inv, z2 = p2[2] * inv;
  const float zA = A0 * z0 + A1 * z1 + A2 * z2, zB = B0 * z0 + B1 * z1 + B2 * z2, zC = C0 * z0 + C1 * z1 + C2 * z2;
  const float A[3] = {A0, A1, A2}, B[3] = {B0, B1, B2}, C[3] = {C0, C1, C2};
  const int stride = b.w + 1;
  float ls[2] = {0.0f, 0.0f}, li[2] = {float(x0), float(x0)};  // left bounds
  float rs[2] = {0.0f, 0.0f}, ri[2] = {float(x1), float(x1)};  // right bounds
  int nl = 0, nr = 0;
  int ry0 = y0, ry1 = y1;
  for (int k = 0; k < 3; ++k) {
    if (A[k] > 0.0f || A[k] < 0.0f) {
      const float ik = 1.0f / A[k];
      const float slope = -B[k] * ik, icpt = -C[k] * ik;
      if (A[k] > 0.0f) {
        if (nl < 2) ls[nl] = slope, li[nl] = icpt, ++nl;
      } else {
        if (nr < 2) rs[nr] = slope, ri[nr] = icpt, ++nr;
      }
    } else {
      if (B[k] > 0.0f) {
        const float t = std::ceil(-C[k] / B[k]);
        if (!(t <= float(y1))) return;
        if (t > float(ry0)) ry0 = int(t);
      } else if (B[k] < 0.0f) {
        const float t = std::floor(-C[k] / B[k]);
        if (!(t >= float(y0))) return;
        if (t < float(ry1)) ry1 = int(t);
      } else if (C[k] < 0.0f) {
        return;
      }
    }
  }
  const float bx0 = float(x0), bx1 = float(x1);
  for (int y = ry0; y <= ry1; ++y) {
    const float fy = float(y);
    const float lo = std::max(std::max(bx0, ls[0] * fy + li[0]), ls[1] * fy + li[1]);
    const float hi = std::min(std::min(bx1, rs[0] * fy + ri[0]), rs[1] * fy + ri[1]);
    if (!(lo <= hi)) continue;
    const int xs = int(std::ceil(lo)), xe = int(std::floor(hi));
    if (xs > xe) continue;
    const float zr = zB * fy + zC;
    float* row = &b.corner[size_t(y) * stride];
    int x = xs;
    if (xe - xs >= 3) {
      const V4f step = {0.0f, 1.0f, 2.0f, 3.0f};
      const V4f za4 = {zA, zA, zA, zA};
      for (; x + 3 <= xe; x += 4) {
        V4f r;
        std::memcpy(&r, row + x, sizeof(r));
        const float z0x = zr + zA * float(x);
        const V4f v = V4f{z0x, z0x, z0x, z0x} + za4 * step;
        r = r > v ? r : v;
        std::memcpy(row + x, &r, sizeof(r));
      }
    }
    for (; x <= xe; ++x) {
      const float v = zr + zA * float(x);
      row[x] = row[x] > v ? row[x] : v;
    }
  }
}

// A clip-space triangle clipped at the near plane, drawn as a fan.
void DrawClipTri(Buffer& b, const V4& v0, const V4& v1, const V4& v2, int cull) {
  const float nw = b.near_w;
  const V4 in[3] = {v0, v1, v2};
  V4 poly[4];
  int n = 0;
  if (v0.w > nw && v1.w > nw && v2.w > nw) {
    poly[0] = v0;
    poly[1] = v1;
    poly[2] = v2;
    n = 3;
  } else {
    ++b.clipped;
    for (int i = 0; i < 3; ++i) {
      const V4& p = in[i];
      const V4& q = in[(i + 1) % 3];
      const bool pin = p.w > nw, qin = q.w > nw;
      if (pin) poly[n++] = p;
      if (pin != qin) {
        const float t = (nw - p.w) / (q.w - p.w);
        poly[n++] = {p.x + (q.x - p.x) * t, p.y + (q.y - p.y) * t, p.z + (q.z - p.z) * t, nw};
      }
    }
    if (n < 3) return;
  }
  float s[4][3];
  for (int i = 0; i < n; ++i) {
    const float iw = 1.0f / poly[i].w;
    s[i][0] = (poly[i].x * iw * 0.5f + 0.5f) * float(b.w);
    s[i][1] = (0.5f - poly[i].y * iw * 0.5f) * float(b.h);
    s[i][2] = iw;
  }
  DrawTri(b, s[0], s[1], s[2], cull);
  if (n == 4) DrawTri(b, s[0], s[2], s[3], cull);
}

void Resolve(Buffer& b) {
  const int stride = b.w + 1;
  uint64_t covered = 0;
  for (int y = 0; y < b.h; ++y)
    for (int x = 0; x < b.w; ++x) {
      const float* r0 = &b.corner[size_t(y) * stride + x];
      const float* r1 = r0 + stride;
      const float v = b.cell_conservative ? b.pix[size_t(y)*b.w+x] :
          std::min(std::min(r0[0], r0[1]), std::min(r1[0], r1[1]));
      b.pix[size_t(y) * b.w + x] = v;
      covered += v > 0.0f;
    }
  for (int ty = 0; ty < b.th; ++ty)
    for (int tx = 0; tx < b.tw; ++tx) {
      float m = 1e30f;
      uint32_t mo = 0xFFFFFFFFu;
      for (int y = ty * 8; y < std::min(b.h, ty * 8 + 8); ++y)
        for (int x = tx * 8; x < std::min(b.w, tx * 8 + 8); ++x) {
          const float v = b.pix[size_t(y) * b.w + x];
          if (v < m) { m = v; mo = b.owner.empty() ? 0xFFFFFFFFu : b.owner[size_t(y) * b.w + x]; }
        }
      b.tile[size_t(ty) * b.tw + tx] = m;
      if (!b.tile_owner.empty()) b.tile_owner[size_t(ty) * b.tw + tx] = mo;
    }
  b.covered = covered;
}

struct Candidate {
  float area;
  uint32_t slot;
  float x0, x1, y0, y1, max_iz;  // the box's screen rectangle and nearest 1/w (max_iz 0: reaches the near plane)
};
struct ScreenVert {
  float x, y, iz;  // contiguous: DrawTri takes &x as float[3]
  uint32_t out;
};

bool HiddenAlready(const Buffer& b, const Candidate& c) {
  if (b.cell_conservative) return false;  // optional occluder pruning only; no corner-only proof
  if (!(c.max_iz > 0.0f)) return false;
  const int sx0 = std::max(0, int(std::floor(c.x0))), sx1 = std::min(b.w, int(std::ceil(c.x1)));
  const int sy0 = std::max(0, int(std::floor(c.y0))), sy1 = std::min(b.h, int(std::ceil(c.y1)));
  if (sx1 < sx0 || sy1 < sy0) return false;
  if ((sx1 - sx0 + 1) * (sy1 - sy0 + 1) > 4096) return false;
  const int stride = b.w + 1;
  for (int y = sy0; y <= sy1; ++y) {
    const float* row = &b.corner[size_t(y) * stride];
    for (int x = sx0; x <= sx1; ++x)
      if (!(row[x] > c.max_iz)) return false;
  }
  return true;
}

// ME3 (2026-12-13): the game's per-primitive LOD rule (sub_82A08D68 + sub_82A0D038): the squared distance from the
// camera to the primitive's bounds box (0 inside) times LODDistanceFactor^2; the first of the primitive's StaticMeshes
// whose [MinDrawDistanceSquared, MaxDrawDistanceSquared) holds it gives the LODIndex (+0xC0, sign-extended); every mesh
// with that LODIndex is drawn; no hit gives -1 (only 0xFF meshes). kLodUnknown: the primitive could not be read.
// Not replicated: the branch of sub_82A0D038 that calls sub_82A09510 for the LODIndex (a LOD transition, taken when
// a view flag is set); the plain LODIndex is used.
constexpr int kLodUnknown = -1000;
std::unordered_map<uint32_t, int> g_lod_cache;  // per Rasterize: PSI -> LOD
int PsiLod(const uint8_t* base, uint32_t psi, const float* cam, float f2) {
  auto it = g_lod_cache.find(psi);
  if (it != g_lod_cache.end()) return it->second;
  int lod = kLodUnknown;
  if (psi && Readable(psi, 0xC0)) {
    float d2 = 0.0f;
    for (int c = 0; c < 3; ++c) {
      const float o = LF(base, psi + 0x34 + 4 * c), e = LF(base, psi + 0x40 + 4 * c);
      const float lo = o - e, hi = o + e;
      const float d = cam[c] < lo ? cam[c] - lo : cam[c] > hi ? cam[c] - hi : 0.0f;
      d2 += d * d;
    }
    d2 *= f2;
    const uint32_t data = L32(base, psi + 0x10), n = L32(base, psi + 0x14);
    if (std::isfinite(d2) && n > 0 && n <= 256 && Readable(data, 4 * n)) {
      lod = -1;
      for (uint32_t i = 0; i < n; ++i) {
        const uint32_t m = L32(base, data + 4 * i);
        if (!Readable(m, 0xE8)) {
          lod = kLodUnknown;
          break;
        }
        if (!(d2 < LF(base, m + 0xE0)) && d2 < LF(base, m + 0xE4)) {
          lod = int(int8_t(base[m + 0xC0]));
          break;
        }
      }
    }
  }
  g_lod_cache.emplace(psi, lod);
  return lod;
}

// Only the producer reads the guest, the scene cache and the cvars. The worker
// receives a bounded, deep copy and has private counters and transform scratch.
struct DrawScratch {
  std::vector<V4> clip;
  std::vector<ScreenVert> sv;
};

void DrawSelected(Buffer& b, const std::vector<Candidate>& cands, const std::vector<Occluder>& meshes,
                  int winding, uint64_t budget, DrawScratch& scratch, Stats& st) {
  uint64_t tris = 0;
  const float* vp = b.vp;
  const float nw = b.near_w, W = float(b.w), H = float(b.h);
  auto& clip = scratch.clip;
  auto& sv = scratch.sv;
  b.culled = b.clipped = 0;
  std::fill(b.corner.begin(), b.corner.end(), 0.0f);
  std::fill(b.pix.begin(), b.pix.end(), 0.0f);
  std::fill(b.owner.begin(), b.owner.end(), 0xFFFFFFFFu);
  b.info.clear();
  for (const Candidate& c : cands) {
    const Occluder& o = meshes[c.slot];
    const uint64_t n = o.tri.size() / 3;
    if (tris + n > budget) {
      ++st.budget_cut;
      continue;
    }
    if (HiddenAlready(b, c)) {
      ++st.hidden_occ;
      continue;
    }
    tris += n;
    ++st.drawn_occ;
    {
      OccInfo oi;
      oi.mesh = o.mesh; oi.id = o.mesh_id; oi.psi = o.psi; oi.tris = uint32_t(n); oi.lod = o.lod; oi.list = o.list; oi.cull = o.cull;
      std::memcpy(oi.lo, o.lo, sizeof(oi.lo)); std::memcpy(oi.hi, o.hi, sizeof(oi.hi));
      b.cur_owner = uint32_t(b.info.size());
      b.info.push_back(oi);
    }
    const size_t nv = o.v.size() / 3;
    clip.resize(nv);
    sv.resize(nv);
    for (size_t i = 0; i < nv; ++i) {
      const V4 p = Xform(vp, o.v[3 * i], o.v[3 * i + 1], o.v[3 * i + 2]);
      clip[i] = p;
      ScreenVert& q = sv[i];
      q.out = uint32_t(p.x < -p.w) | uint32_t(p.x > p.w) << 1 | uint32_t(p.y < -p.w) << 2 |
              uint32_t(p.y > p.w) << 3 | uint32_t(p.w <= nw) << 4;
      if (!(q.out & 16)) {
        const float iw = 1.0f / p.w;
        q.x = (p.x * iw * 0.5f + 0.5f) * W;
        q.y = (0.5f - p.y * iw * 0.5f) * H;
        q.iz = iw;
      }
    }
    int cull = 0;
    if (o.cull && winding) cull = o.cull == 1 ? winding : 3 - winding;
    for (size_t t = 0; t < o.tri.size(); t += 3) {
      const uint32_t ia = o.tri[t], ib = o.tri[t + 1], ic = o.tri[t + 2];
      const uint32_t oa = sv[ia].out, ob = sv[ib].out, oc = sv[ic].out;
      if (oa & ob & oc) continue;  // wholly outside one frustum side, or behind the near plane
      if ((oa | ob | oc) & 16)
        DrawClipTri(b, clip[ia], clip[ib], clip[ic], cull);
      else
        DrawTri(b, &sv[ia].x, &sv[ib].x, &sv[ic].x, cull);
    }
  }
  st.drawn_tris += tris;
  Resolve(b);
  st.culled_tris += b.culled;
  st.near_clipped += b.clipped;
  st.covered_px += b.covered;
}

struct RasterWorker {
  // Idle -> queued -> done -> idle. Only the producer changes done to idle.
  // Never wait on the worker's rasterization or let it publish into g_buf.
  enum State { Idle, Queued, Done };
  std::atomic<State> state{Idle};
  std::mutex wake;
  std::condition_variable cv;
  std::vector<Candidate> selected;
  std::vector<Occluder> meshes;
  Buffer depth;
  DrawScratch scratch;
  Stats stats;
  int winding = 0;
  uint64_t budget = 0, ns = 0;
};

RasterWorker* g_worker = nullptr;
void RunRaster() {
  auto& w = *g_worker;
  for (;;) {
    {
      std::unique_lock lock(w.wake);
      w.cv.wait(lock, [&] { return w.state.load(std::memory_order_acquire) == RasterWorker::Queued; });
    }
    const auto start = std::chrono::steady_clock::now();
    w.stats = {};
    DrawSelected(w.depth, w.selected, w.meshes, w.winding, w.budget, w.scratch, w.stats);
    w.ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
    w.state.store(RasterWorker::Done, std::memory_order_release);
  }
}

// Called under g_mutex. A completion outside its original traversal is discarded.
void CollectRaster(uint64_t active) {
  if (!g_worker || g_worker->state.load(std::memory_order_acquire) != RasterWorker::Done) return;
  auto& w = *g_worker;
  ++g_st.completed;
  g_st.worker_ns += w.ns;
  g_st.drawn_occ += w.stats.drawn_occ;
  g_st.drawn_tris += w.stats.drawn_tris;
  g_st.hidden_occ += w.stats.hidden_occ;
  g_st.culled_tris += w.stats.culled_tris;
  g_st.near_clipped += w.stats.near_clipped;
  g_st.covered_px += w.stats.covered_px;
  if (active && w.depth.seq == active && g_async_view)
    std::swap(g_buf, w.depth);
  else
    ++g_st.expired;
  w.state.store(RasterWorker::Idle, std::memory_order_release);
}

// Draws the cached occluders with view-projection vp into b. Caller holds g_mutex.
void Rasterize(const uint8_t* base, const float* vp, const float cam[3], float lod_factor, Buffer& b) {
  static const uint64_t budget = uint64_t(REXCVAR_GET(me3_occlusion_raster_tris));
  static const float min_px = float(REXCVAR_GET(me3_occlusion_raster_min_px));
  static const float min_ppt = float(REXCVAR_GET(me3_occlusion_raster_min_px_per_tri));
  static const int winding = REXCVAR_GET(me3_occlusion_raster_winding);
  static const bool lod = REXCVAR_GET(me3_occlusion_raster_lod);
  static const float recent_s = float(REXCVAR_GET(me3_occlusion_raster_recent_s));
  static const bool economy = REXCVAR_GET(me3_occlusion_economy);
  static const bool geometry_guard = REXCVAR_GET(me3_occlusion_geometry_guard);
  static const bool defer = REXCVAR_GET(me3_occlusion_late_lod);
  const bool late_lod = defer && banjo::renut_gpu::Me3RasterLateLodOn();
  ++g_st.lod_views[late_lod];
  Stats& st = g_st;
  std::memcpy(b.vp, vp, sizeof(b.vp));
  std::memcpy(b.cam, cam, sizeof(b.cam));
  const float nw = b.near_w;
  static std::vector<Candidate> cands;
  cands.clear();
  g_lod_cache.clear();
  const float W = float(b.w), H = float(b.h);
  const float f2 = lod_factor * lod_factor;
  for (uint32_t s = 0; s < g_occ.size(); ++s) {
    Occluder& o = g_occ[s];
    if (!o.mesh || o.bad != kOk) continue;
    if (economy && o.tri.size() / 3 > budget) { ++st.budget_cut; continue; }
    if (Strict() && (o.list > 1 || !o.psi || !o.cull)) continue;
    const auto correct_lod = [&] {
      ++st.lod_checks[late_lod];
      const int want = PsiLod(base, o.psi, cam, f2);
      if (want == kLodUnknown) {
        // No readable primitive: the mesh's own range against the distance to its own box (ME2's rule).
        ++st.lod_unknown;
        if (Strict()) return false;
        float d2 = 0.0f;
        for (int c = 0; c < 3; ++c) {
          const float d = cam[c] < o.lo[c] ? cam[c] - o.lo[c] : cam[c] > o.hi[c] ? cam[c] - o.hi[c] : 0.0f;
          d2 += d * d;
        }
        d2 *= f2;
        if (d2 < o.min_d2 || !(d2 < o.max_d2)) {
          ++st.lod_out;
          return false;
        }
      } else if (int(o.lod) != want) {
        ++st.lod_out;
        return false;
      }
      return true;
    };
    if (lod && !late_lod && !correct_lod()) continue;
    // Off-screen rejection from the box's centre and half-size first (ME2 me2-nx-deko 2026-11-06).
    {
      const float cx = 0.5f * (o.lo[0] + o.hi[0]), cy = 0.5f * (o.lo[1] + o.hi[1]), cz = 0.5f * (o.lo[2] + o.hi[2]);
      const float ex = 0.5f * (o.hi[0] - o.lo[0]), ey = 0.5f * (o.hi[1] - o.lo[1]), ez = 0.5f * (o.hi[2] - o.lo[2]);
      const auto top = [&](float a, float bb, float c, float d) {
        const float mid = a * cx + bb * cy + c * cz + d;
        const float spread = std::fabs(a) * ex + std::fabs(bb) * ey + std::fabs(c) * ez;
        return mid + spread + 1e-4f * (std::fabs(mid) + spread + 1.0f);
      };
      const float* m = vp;
      if (top(m[0] + m[3], m[4] + m[7], m[8] + m[11], m[12] + m[15]) < 0.0f ||
          top(m[3] - m[0], m[7] - m[4], m[11] - m[8], m[15] - m[12]) < 0.0f ||
          top(m[1] + m[3], m[5] + m[7], m[9] + m[11], m[13] + m[15]) < 0.0f ||
          top(m[3] - m[1], m[7] - m[5], m[11] - m[9], m[15] - m[13]) < 0.0f ||
          top(m[3], m[7], m[11], m[15] - nw) < 0.0f) {
        ++st.off;
        continue;
      }
    }
    int out_l = 0, out_r = 0, out_b = 0, out_t = 0, out_n = 0;
    float mnx = 1e30f, mny = 1e30f, mxx = -1e30f, mxy = -1e30f, max_iz = 0.0f;
    for (int c = 0; c < 8; ++c) {
      const V4 p = Xform(vp, (c & 1) ? o.hi[0] : o.lo[0], (c & 2) ? o.hi[1] : o.lo[1], (c & 4) ? o.hi[2] : o.lo[2]);
      out_l += p.x < -p.w;
      out_r += p.x > p.w;
      out_b += p.y < -p.w;
      out_t += p.y > p.w;
      if (p.w <= nw) {
        ++out_n;
        continue;
      }
      const float iw = 1.0f / p.w;
      const float sx = (p.x * iw * 0.5f + 0.5f) * W, sy = (0.5f - p.y * iw * 0.5f) * H;
      mnx = std::min(mnx, sx);
      mxx = std::max(mxx, sx);
      mny = std::min(mny, sy);
      mxy = std::max(mxy, sy);
      max_iz = std::max(max_iz, iw);
    }
    if (out_l == 8 || out_r == 8 || out_b == 8 || out_t == 8 || out_n == 8) {
      ++st.off;
      continue;
    }
    float area;
    if (out_n) {
      area = W * H;  // reaches the near plane: as large as the screen
      max_iz = 0.0f;
    } else {
      area = (std::min(mxx, W) - std::max(mnx, 0.0f)) * (std::min(mxy, H) - std::max(mny, 0.0f));
      if (!(area >= min_px)) {
        ++st.small;
        continue;
      }
      if (min_ppt > 0.0f && area < min_ppt * float(o.tri.size() / 3)) {
        ++st.dense;
        continue;
      }
    }
    if (economy && out_n && area < min_ppt * float(o.tri.size() / 3)) {
      ++st.dense;
      continue;
    }
    if (lod && late_lod && !correct_lod()) continue;
    if (Strict() && (!Readable(o.mesh, 0xF4) || o.psi != L32(base, o.mesh + 0xE8) ||
                     o.first != L32(base, o.mesh + 0xB0) || o.prims != L32(base, o.mesh + 0xB4) ||
                     o.lod != int8_t(base[o.mesh + 0xC0]) ||
                     o.mesh_id != L32(base, o.mesh + 0xF0) || o.flags != L32(base, o.mesh + 0xD0) ||
                     o.ib != L32(base, o.mesh) || o.vf != L32(base, o.mesh + 4) ||
                     std::memcmp(o.transform, base + o.mesh + 0x30, 64))) continue;
    if(geometry_guard) {
      const int reason=GeometryTrusted(base,o);++st.geometry[reason];
      if(reason!=kGeometryOk)continue;
    }
    if (economy) area /= 32.0f + float(o.tri.size() / 3);
    cands.push_back({area, s, mnx, mxx, mny, mxy, max_iz});
  }
  // ME2 (2026-11-05, an opening door): only candidates the game rendered recently (PSI LastRenderTime, ME3 +0xB8,
  // stamped from the renderer's world time) within recent_s of the newest among them.
  if (recent_s > 0.0f && !cands.empty()) {
    static std::vector<float> lrt;
    static std::vector<uint8_t> known;
    lrt.assign(cands.size(), 0.0f);
    known.assign(cands.size(), 0);
    float newest = -1.0f;
    for (size_t i = 0; i < cands.size(); ++i) {
      const uint32_t psi = g_occ[cands[i].slot].psi;
      if (!psi || !Readable(psi, 0xC0)) continue;
      const float t = LF(base, psi + 0xB8);
      if (std::isfinite(t)) {
        lrt[i] = t;
        known[i] = 1;
        newest = std::max(newest, t);
      }
    }
    if (Strict() && !(newest > 0.0f)) cands.clear();
    if (newest > 0.0f) {
      size_t keep = 0;
      for (size_t i = 0; i < cands.size(); ++i) {
        if ((Strict() && (!known[i] || lrt[i] <= 0)) || (known[i] && newest - lrt[i] > recent_s)) {
          ++st.not_recent;
          continue;
        }
        cands[keep++] = cands[i];
      }
      cands.resize(keep);
    }
  }
  std::sort(cands.begin(), cands.end(), [](const Candidate& a, const Candidate& c) { return a.area > c.area; });
  // Reserve the same candidate set in both A/B halves. In the baseline
  // (no worker configured) retain the original hidden-mesh budget behavior.
  if (g_worker) {
    size_t keep = 0;
    uint64_t used = 0;
    for (const auto& c : cands) {
      const auto n = g_occ[c.slot].tri.size() / 3;
      if (used + n > budget) { ++st.budget_cut; continue; }
      used += n;
      cands[keep++] = c;
    }
    cands.resize(keep);
  }
  if (!g_async_view) {
    static DrawScratch scratch;
    DrawSelected(b, cands, g_occ, winding, budget, scratch, st);
    return;
  }
  auto& w = *g_worker;
  w.selected.clear();
  w.meshes.clear();
  w.winding = winding;
  w.budget = budget;
  for (auto c : cands) {
    const auto& mesh = g_occ[c.slot];
    c.slot = uint32_t(w.meshes.size());
    w.meshes.push_back(mesh);
    w.selected.push_back(c);
  }
  {
    std::lock_guard lock(w.wake);
    w.state.store(RasterWorker::Queued, std::memory_order_release);
  }
  w.cv.notify_one();
}

// ---- the box tests (ME2's Me2RasterTest / PreciseTest, the near plane from the buffer) -----------------------------
struct ScreenV {
  float x, y, iz;
};
bool PreciseTri(const Buffer& b, const ScreenV& p0, const ScreenV& p1, const ScreenV& p2, float bias, bool fast) {
  const float area = (p1.x - p0.x) * (p2.y - p0.y) - (p2.x - p0.x) * (p1.y - p0.y);
  if (std::fabs(area) < 1e-8f) return false;  // edge-on: its neighbours cover it
  const float s = area > 0.0f ? 1.0f : -1.0f;
  float A[3], B[3], C[3];
  const ScreenV* v[3] = {&p0, &p1, &p2};
  for (int k = 0; k < 3; ++k) {
    const ScreenV& u = *v[(k + 1) % 3];
    const ScreenV& w = *v[(k + 2) % 3];
    A[k] = (u.y - w.y) * s;
    B[k] = (w.x - u.x) * s;
    C[k] = (u.x * w.y - u.y * w.x) * s;
  }
  const float inv = 1.0f / area;
  const float dzx = ((p1.iz - p0.iz) * (p2.y - p0.y) - (p2.iz - p0.iz) * (p1.y - p0.y)) * inv;
  const float dzy = ((p2.iz - p0.iz) * (p1.x - p0.x) - (p1.iz - p0.iz) * (p2.x - p0.x)) * inv;
  const float zmax = std::max({p0.iz, p1.iz, p2.iz});
  const float limit_max = zmax * (1.0f + bias);
  const int x0 = std::max(0, int(std::floor(std::min({p0.x, p1.x, p2.x}))));
  const int x1 = std::min(b.w - 1, int(std::floor(std::max({p0.x, p1.x, p2.x}))));
  const int y0 = std::max(0, int(std::floor(std::min({p0.y, p1.y, p2.y}))));
  const int y1 = std::min(b.h - 1, int(std::floor(std::max({p0.y, p1.y, p2.y}))));
  if (x1 < x0 || y1 < y0) return false;
  float ox[3];
  for (int k = 0; k < 3; ++k) ox[k] = std::max(0.0f, A[k]) + std::max(0.0f, B[k]);
  float rA[3];
  for (int k = 0; k < 3; ++k) rA[k] = A[k] != 0.0f ? 1.0f / A[k] : 0.0f;
  const float scale = 1.0f + bias;
  const float zo = std::max(0.0f, dzx) + std::max(0.0f, dzy);
  for (int ty = y0 / 8; ty <= y1 / 8; ++ty)
    for (int tx = x0 / 8; tx <= x1 / 8; ++tx) {
      const float tmin = b.tile[size_t(ty) * b.tw + tx];
      if (tmin > limit_max) continue;
      const int ya = std::max(y0, ty * 8), yb = std::min(y1, ty * 8 + 7);
      const int xa = std::max(x0, tx * 8), xb = std::min(x1, tx * 8 + 7);
      const float zt = std::min(zmax, p0.iz + dzx * (float(dzx > 0.0f ? xb + 1 : xa) - p0.x) +
                                          dzy * (float(dzy > 0.0f ? yb + 1 : ya) - p0.y));
      if (tmin > zt * (1.0f + bias)) continue;
      if (fast) {
        const float X0 = float(tx * 8), X1 = X0 + 8.0f, Y0 = float(ty * 8), Y1 = Y0 + 8.0f;
        bool inside = true;
        for (int k = 0; k < 3 && inside; ++k) {
          const float e = std::min(std::min(A[k] * X0 + B[k] * Y0, A[k] * X1 + B[k] * Y0),
                                   std::min(A[k] * X0 + B[k] * Y1, A[k] * X1 + B[k] * Y1)) + C[k];
          inside = e >= 0.0f;
        }
        if (inside) {
          const float zmin = p0.iz + dzx * ((dzx > 0.0f ? X0 : X1) - p0.x) + dzy * ((dzy > 0.0f ? Y0 : Y1) - p0.y);
          if (!(tmin > zmin * (1.0f + bias))) {
            ++g_st.tile_accepts;
            return true;
          }
        }
      }
      for (int y = ya; y <= yb; ++y) {
        const float fy = float(y);
        float lo = float(xa), hi = float(xb);
        bool empty = false;
        for (int k = 0; k < 3; ++k) {
          const float r = B[k] * fy + C[k] + ox[k];
          if (A[k] > 0.0f)
            lo = std::max(lo, (fast ? -r * rA[k] : -r / A[k]) - 1e-3f);
          else if (A[k] < 0.0f)
            hi = std::min(hi, (fast ? -r * rA[k] : -r / A[k]) + 1e-3f);
          else if (r < 0.0f)
            empty = true;
        }
        if (empty || !(lo <= hi)) continue;
        const int xs = int(std::ceil(lo)), xe = int(std::floor(hi));
        const float* row = &b.pix[size_t(y) * b.w];
        const float zr = p0.iz + dzy * (fy - p0.y) + zo - dzx * p0.x;
        int x = xs;
        if (fast) {
          const V4f zmax4 = {zmax, zmax, zmax, zmax}, scale4 = {scale, scale, scale, scale};
          const V4f dzx4 = {dzx, dzx, dzx, dzx}, zr4 = {zr, zr, zr, zr};
          V4f xf = {float(x), float(x + 1), float(x + 2), float(x + 3)};
          const V4f step4 = {4.0f, 4.0f, 4.0f, 4.0f};
          for (; x + 3 <= xe; x += 4, xf += step4) {
            V4f occ;
            std::memcpy(&occ, row + x, sizeof(occ));
            const V4f zp = zr4 + dzx4 * xf;
            const V4f z = (zp < zmax4 ? zp : zmax4) * scale4;
            const V4i hidden = occ > z;
            uint64_t h[2];
            std::memcpy(h, &hidden, sizeof(h));
            if ((h[0] & h[1]) != ~uint64_t(0)) return true;
          }
        }
        for (; x <= xe; ++x) {
          const float z = std::min(zmax, zr + dzx * float(x));
          if (!(row[x] > z * (1.0f + bias))) return true;
        }
      }
    }
  return false;
}

// The camera position of a view-projection (row vectors): the point with clip x = y = w = 0.
bool CameraOfVp(const float* m, float* c) {
  const float a[3][3] = {{m[0], m[4], m[8]}, {m[1], m[5], m[9]}, {m[3], m[7], m[11]}};
  const float r[3] = {-m[12], -m[13], -m[15]};
  auto det3 = [](const float (&t)[3][3]) {
    return t[0][0] * (t[1][1] * t[2][2] - t[1][2] * t[2][1]) - t[0][1] * (t[1][0] * t[2][2] - t[1][2] * t[2][0]) +
           t[0][2] * (t[1][0] * t[2][1] - t[1][1] * t[2][0]);
  };
  const float det = det3(a);
  if (!(std::fabs(det) > 1e-20f)) return false;
  for (int k = 0; k < 3; ++k) {
    float t[3][3];
    for (int i = 0; i < 3; ++i)
      for (int j = 0; j < 3; ++j) t[i][j] = j == k ? r[i] : a[i][j];
    c[k] = det3(t) / det;
  }
  return std::isfinite(c[0]) && std::isfinite(c[1]) && std::isfinite(c[2]);
}

// Umbra's test triangles drawn conservatively against the buffer: 1 visible, 2 occluded, 4 off the screen, 0 unusable.
uint8_t PreciseTest(const uint8_t* base, const Buffer& b, uint32_t verts_va, uint32_t count, uint32_t idx_va,
                    uint32_t ntris, float bias, bool fast) {
  if (!idx_va || ntris == 0 || ntris > 4096 || count == 0 || count > 4096) return 0;
  const float nw = b.near_w;
  static std::vector<V4> clip;
  clip.resize(count);
  bool in_front = true;
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t a = verts_va + 12 * i;
    clip[i] = Xform(b.vp, LF(base, a), LF(base, a + 4), LF(base, a + 8));
    in_front = in_front && clip[i].w > nw;
  }
  static const bool front_only = REXCVAR_GET(me3_occlusion_raster_front_only);
  uint32_t front_mask = ~0u;
  if (fast && front_only && in_front && count == 8 && ntris == 12) {
    float cam[3], ctr[3] = {}, w[8][3];
    if (CameraOfVp(b.vp, cam)) {
      for (uint32_t i = 0; i < 8; ++i)
        for (int c = 0; c < 3; ++c) {
          w[i][c] = LF(base, verts_va + 12 * i + 4 * c);
          ctr[c] += 0.125f * w[i][c];
        }
      uint32_t mask = 0;
      bool ok = true;
      for (uint32_t t = 0; t < 12 && ok; ++t) {
        uint32_t id[3];
        for (int k = 0; k < 3; ++k) id[k] = L32(base, idx_va + 12 * t + 4 * k);
        if (id[0] >= 8 || id[1] >= 8 || id[2] >= 8) {
          ok = false;
          break;
        }
        const float* p = w[id[0]];
        const float e1[3] = {w[id[1]][0] - p[0], w[id[1]][1] - p[1], w[id[1]][2] - p[2]};
        const float e2[3] = {w[id[2]][0] - p[0], w[id[2]][1] - p[1], w[id[2]][2] - p[2]};
        const float n[3] = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]};
        const float out = n[0] * (p[0] - ctr[0]) + n[1] * (p[1] - ctr[1]) + n[2] * (p[2] - ctr[2]);
        const float see = n[0] * (cam[0] - p[0]) + n[1] * (cam[1] - p[1]) + n[2] * (cam[2] - p[2]);
        if (out == 0.0f || !std::isfinite(out) || !std::isfinite(see) || (out > 0.0f) == (see > 0.0f)) mask |= 1u << t;
      }
      if (ok && mask) {
        front_mask = mask;
        ++g_st.front_only;
      }
    }
  }
  auto screen = [&](const V4& p) -> ScreenV {
    const float iw = 1.0f / p.w;
    return {(p.x * iw * 0.5f + 0.5f) * float(b.w), (0.5f - p.y * iw * 0.5f) * float(b.h), iw};
  };
  bool any = false;
  for (uint32_t t = 0; t < ntris; ++t) {
    if (t < 32 && !(front_mask & (1u << t))) continue;
    uint32_t id[3];
    for (int k = 0; k < 3; ++k) id[k] = L32(base, idx_va + 12 * t + 4 * k);
    if (id[0] >= count || id[1] >= count || id[2] >= count) return 0;
    const V4 in[3] = {clip[id[0]], clip[id[1]], clip[id[2]]};
    if ((in[0].x < -in[0].w && in[1].x < -in[1].w && in[2].x < -in[2].w) ||
        (in[0].x > in[0].w && in[1].x > in[1].w && in[2].x > in[2].w) ||
        (in[0].y < -in[0].w && in[1].y < -in[1].w && in[2].y < -in[2].w) ||
        (in[0].y > in[0].w && in[1].y > in[1].w && in[2].y > in[2].w))
      continue;
    V4 poly[4];
    int n = 0;
    for (int i = 0; i < 3; ++i) {
      const V4& p = in[i];
      const V4& q = in[(i + 1) % 3];
      const bool pin = p.w > nw, qin = q.w > nw;
      if (pin) poly[n++] = p;
      if (pin != qin) {
        const float u = (nw - p.w) / (q.w - p.w);
        poly[n++] = {p.x + (q.x - p.x) * u, p.y + (q.y - p.y) * u, p.z + (q.z - p.z) * u, nw};
      }
    }
    if (n < 3) continue;
    any = true;
    const ScreenV s0 = screen(poly[0]), s1 = screen(poly[1]), s2 = screen(poly[2]);
    if (PreciseTri(b, s0, s1, s2, bias, fast)) return 1;
    if (n == 4 && PreciseTri(b, s0, s2, screen(poly[3]), bias, fast)) return 1;
  }
  return any ? 2 : 4;
}

// ME3 (2026-12-13): one Umbra test (issue record's vertices / triangles) against the buffer. Codes: 1 visible,
// 2 occluded, 3 at the near plane and not decided (visible), 4 off the screen (visible), 5 unreadable geometry
// (undecided: visible). Caller holds g_mutex and has checked the buffer is the active one.
uint8_t RasterTest(const uint8_t* base, const Buffer& b0, uint32_t verts_va, uint32_t count, uint32_t idx_va,
                   uint32_t ntris, Me3BoxAudit* trace) {
  static const float bias = float(REXCVAR_GET(me3_occlusion_raster_bias));
  static const bool fast = REXCVAR_GET(me3_occlusion_raster_fast_tests);
  if (count == 0 || count > 4096 || ntris > 4096 || !Readable(verts_va, count * 12) ||
      (ntris && !Readable(idx_va, ntris * 12)))
    return 5;
  const float nw = b0.near_w;
  float mnx = 1e30f, mny = 1e30f, mxx = -1e30f, mxy = -1e30f, max_iz = 0.0f;
  uint8_t code = 0;
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t a = verts_va + 12 * i;
    const float x = LF(base, a), y = LF(base, a + 4), z = LF(base, a + 8);
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) return 5;
    const V4 p = Xform(b0.vp, x, y, z);
    if (b0.cell_conservative && (!std::isfinite(p.x) || !std::isfinite(p.y) ||
        !std::isfinite(p.z) || !std::isfinite(p.w))) return 5;
    if (p.w <= nw) {
      code = 3;
      break;
    }
    const float iw = 1.0f / p.w;
    const float sx = (p.x * iw * 0.5f + 0.5f) * float(b0.w), sy = (0.5f - p.y * iw * 0.5f) * float(b0.h);
    if (b0.cell_conservative && (!std::isfinite(sx) || !std::isfinite(sy))) return 5;
    mnx = std::min(mnx, sx);
    mxx = std::max(mxx, sx);
    mny = std::min(mny, sy);
    mxy = std::max(mxy, sy);
    max_iz = std::max(max_iz, iw);
  }
  int x0 = 0, x1 = -1, y0 = 0, y1 = -1;
  if (!code) {
    if (b0.cell_conservative) {
      if (mxx <= 0 || mxy <= 0 || mnx >= b0.w || mny >= b0.h) return 4;
      // Clamp while still floating point; far-off finite projections may not
      // fit int even though their clipped screen rectangle is small.
      x0 = int(std::floor(std::max(0.0f,mnx)));
      x1 = int(std::ceil(std::min(float(b0.w),mxx)))-1;
      y0 = int(std::floor(std::max(0.0f,mny)));
      y1 = int(std::ceil(std::min(float(b0.h),mxy)))-1;
    } else {
    x0 = std::max(0, int(std::floor(mnx)));
    x1 = std::min(b0.w - 1, int(std::ceil(mxx)) - 1);
    y0 = std::max(0, int(std::floor(mny)));
    y1 = std::min(b0.h - 1, int(std::ceil(mxy)) - 1);
    }
    if (x1 < x0 || y1 < y0) code = 4;
  }
  if (!code) {
    // The quick rectangle test: every tile under the box's rectangle nearer than the box's nearest corner.
    const float limit = max_iz * (1.0f + bias);
    bool all = true;
    for (int ty = y0 / 8; all && ty <= y1 / 8; ++ty)
      for (int tx = x0 / 8; tx <= x1 / 8; ++tx)
        if (!(b0.tile[size_t(ty) * b0.tw + tx] > limit)) {
          all = false;
          break;
        }
    if (all) {
      code = 2;
      if (trace) {
        float depth = 1e30f;
        const int l = x0 / 8, t = y0 / 8, r = x1 / 8, b = y1 / 8;
        const bool interior = mnx >= 1 && mny >= 1 && mxx <= b0.w - 1 && mxy <= b0.h - 1;
        bool ring = l > 0 && t > 0 && r + 1 < b0.tw && b + 1 < b0.th;
        for (int y = std::max(0, t - 1); y <= std::min(b0.th - 1, b + 1); ++y)
          for (int x = std::max(0, l - 1); x <= std::min(b0.tw - 1, r + 1); ++x) {
            const float d = b0.tile[size_t(y) * b0.tw + x];
            if (x >= l && x <= r && y >= t && y <= b) depth = std::min(depth, d);
            if (!(d > limit)) ring = false;
          }
        *trace = {b0.seq, mnx, mny, mxx, mxy, 1.f / max_iz, depth / max_iz, count, ntris,
                  interior, ring, g_async_view, g_early_view};
        {
          float dmin = 1e30f;
          uint32_t ow = 0xFFFFFFFFu;
          for (int y = t; y <= b; ++y)
            for (int x = l; x <= r; ++x) {
              const size_t ti = size_t(y) * b0.tw + x;
              if (ti < b0.tile.size() && b0.tile[ti] < dmin && ti < b0.tile_owner.size()) { dmin = b0.tile[ti]; ow = b0.tile_owner[ti]; }
            }
          if (ow < b0.info.size()) {
            const OccInfo& oi = b0.info[ow];
            trace->owner_known = true; trace->owner_mesh = oi.mesh; trace->owner_id = oi.id; trace->owner_psi = oi.psi;
            trace->owner_tris = oi.tris; trace->owner_lod = oi.lod; trace->owner_list = oi.list; trace->owner_cull = oi.cull;
            std::memcpy(trace->owner_lo, oi.lo, sizeof(oi.lo)); std::memcpy(trace->owner_hi, oi.hi, sizeof(oi.hi));
          }
        }
      }
    } else if (fast || Strict()) {
      code = 1;
    } else {
      code = 2;
      for (int y = y0; y <= y1 && code == 2; ++y) {
        const float* row = &b0.pix[size_t(y) * b0.w];
        for (int x = x0; x <= x1; ++x)
          if (!(row[x] > limit)) {
            code = 1;
            break;
          }
      }
    }
  }
  // Strict mode accepts only a fully covered tile rectangle, never a partial
  // face test or an ambiguous near-plane intersection.
  if (Strict()) return code;
  // A 'visible' or a box at the near plane gets the per-pixel test with the box's own triangles.
  if (code == 1 || code == 3) {
    const uint8_t p = PreciseTest(base, b0, verts_va, count, idx_va, ntris, bias, fast);
    ++g_st.precise;
    if (p == 2) ++g_st.precise_occ;
    if (p) code = p;
  }
  return code;
}

// ---- ME3 (2026-12-13): thread probe ------------------------------------------------------------------------------
enum Site : int { kSiteDrawScene, kSiteViews, kSitePerView, kSiteCommand, kSiteIssue, kSiteRead, kSiteCount };
const char* kSiteName[kSiteCount] = {"82A0EF90 FDrawSceneCommand::Execute", "82AC56D0 views loop",
                                     "82FF46B0 per-view", "82AC4AF0 command", "82AC4760 cmd 5 issue",
                                     "82AC4970 cmd 6 read"};
struct SiteInfo {
  std::atomic<uint32_t> tid{0};
  std::atomic<uint64_t> calls{0}, changes{0};
  std::atomic<bool> logged{false};
};
SiteInfo g_site[kSiteCount];

uint32_t CurrentTid(std::string* name) {
  rex::system::XThread* t = rex::system::XThread::GetCurrentThread();
  if (!t) {
    if (name) *name = "(no guest thread)";
    return 0;
  }
  if (name) *name = t->thread_name();
  return t->thread_id();
}

uint32_t ThreadedRendering(const uint8_t* base) {
  return base && Readable(kGIsThreadedRendering, 4) ? L32(base, kGIsThreadedRendering) : 0xFFFFFFFFu;
}

void NoteThread(const uint8_t* base, Site s) {
  if (!Probe()) return;
  SiteInfo& si = g_site[s];
  const uint32_t tid = CurrentTid(nullptr);
  si.calls.fetch_add(1, std::memory_order_relaxed);
  const uint32_t prev = si.tid.exchange(tid, std::memory_order_relaxed);
  if (prev && prev != tid) si.changes.fetch_add(1, std::memory_order_relaxed);
  if (!si.logged.exchange(true, std::memory_order_relaxed)) {
    std::string name;
    CurrentTid(&name);
    const uint32_t rt = g_site[kSiteDrawScene].tid.load(std::memory_order_relaxed);
    REXLOG_INFO("[me3-occlusion-probe] first call of {} on thread {:08X} '{}' (82A0EF90's thread {:08X}: {}); "
                "GIsThreadedRendering [0x83AFB7A4] = {}",
                kSiteName[s], tid, name, rt, !rt ? "not seen yet" : rt == tid ? "same" : "DIFFERENT",
                ThreadedRendering(base));
  }
}

// ---- ME3 (2026-12-13): commands -------------------------------------------------------------------------------------
std::atomic<uint64_t> g_cmd_ops[11];             // commands by op (10 = out of range)
std::atomic<uint64_t> g_cmd3_objects{0}, g_cmd3_calls{0};
std::atomic<uint32_t> g_views_renderer{0};       // r3 of the last sub_82AC56D0 call (the probe's scene check)

// The Umbra impl's batch: count, base index, record array; false if unreadable.
bool Batch(const uint8_t* base, uint32_t commander, uint32_t array_off, uint32_t stride, uint32_t& n, uint32_t& recs) {
  if (!Readable(commander, 0x70)) return false;
  const uint32_t impl = L32(base, commander + 4);
  if (!Readable(impl, 0x11A0)) return false;
  const int32_t count = int32_t(L32(base, impl + 0x1B4));
  const uint32_t first = L32(base, impl + 0x1B8);
  if (count <= 0) {
    n = 0;
    recs = 0;
    return true;
  }
  if (count > 100000 || first > 100000) return false;
  recs = L32(base, impl + array_off) + first * stride;
  n = uint32_t(count);
  return Readable(recs, n * stride);
}

// Command 5 (before / instead of the original): every test answered from the buffer (when it is the active one).
void IssueBatch(const uint8_t* base, uint32_t commander, std::vector<Me3BoxAudit>& boxes) {
  const auto t0 = std::chrono::steady_clock::now();
  uint32_t n = 0, recs = 0;
  const bool ok = Batch(base, commander, 0x118C, kIssueStride, n, recs);
  const uint32_t view = Readable(commander, 0x70) ? L32(base, commander + 0x50) : 0;
  float vp[16];
  bool have_vp = view && Readable(view, kViewSpan);
  if (have_vp)
    for (int i = 0; i < 16; ++i) vp[i] = LF(base, view + 0x230 + 4 * i);
  std::lock_guard<std::mutex> lk(g_mutex);
  Stats& st = g_st;
  ++st.issue_calls;
  static const bool audit = ConfiguredMode() == 1 && REXCVAR_GET(me3_occlusion_audit);
  if (Probe() && Readable(kInstanceCountGlobal, 4)) {
    ++st.inst_samples;
    st.inst_over1 += L32(base, kInstanceCountGlobal) > 1;
  }
  if (!ok) {
    ++st.issue_skipped;
    return;
  }
  const uint64_t active = g_active_seq.load(std::memory_order_acquire);
  if (active && g_async_view) CollectRaster(active);
  const bool buf_ok = active != 0 && g_buf.seq == active && have_vp && g_buf.view == view &&
                      g_buf.commander == commander && g_buf.scene == L32(base, commander + 0x58) &&
                      std::memcmp(vp, g_buf.vp, sizeof(vp)) == 0;
  if (g_async_view) {
    st.window_tests[g_early_view] += n;
    if (buf_ok) st.window_ready[g_early_view] += n;
  }
  st.all_tests[g_async_view] += n;
  if (buf_ok) st.ready_tests[g_async_view] += n;
  if (active != 0 && g_buf.seq == active && !buf_ok) ++st.t_vp_differs;
  if (g_answers.size() > 100000) {
    g_answers.clear();
    ++st.map_cleared;
  }
  for (uint32_t i = 0; i < n; ++i) {
    const uint32_t rec = recs + i * kIssueStride;
    const uint32_t holder = L32(base, rec + 1);
    const uint32_t ntris = L32(base, rec + 5), nverts = L32(base, rec + 9);
    const uint32_t verts = L32(base, rec + 0xD), idx = L32(base, rec + 0x11);
    ++st.tests;
    uint8_t code = 0;
    Me3BoxAudit trace{};
    if (buf_ok) code = RasterTest(base, g_buf, verts, nverts, idx, ntris, audit ? &trace : nullptr);
    switch (code) {
      case 0: ++st.t_nobuf; break;
      case 1: ++st.t_visible; break;
      case 2:
        ++st.t_occluded;
        ++st.hidden_tests[g_async_view];
        if (g_async_view) ++st.window_hidden[g_early_view];
        break;
      case 3: ++st.t_near; break;
      case 4: ++st.t_offscreen; break;
      default: ++st.t_badgeom; break;
    }
    if (holder) {
      auto [it, inserted] = g_answers.try_emplace(holder, AnswerRec{code, buf_ok ? active : 0});
      if (inserted && trace.view) {
        boxes.push_back(trace);
        it->second.auditIndex = uint32_t(boxes.size());
      }
      if (!inserted) it->second = {0, 0};  // ambiguous outstanding holder, answer visible
    }
  }
  st.test_ns += uint64_t(
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
}

// Command 6: answer (mode 2, instead of the original) or tally the original's results against the CPU (mode 1).
void ReadBatch(uint8_t* base, uint32_t commander, bool answer) {
  uint32_t n = 0, recs = 0;
  const bool ok = Batch(base, commander, 0x1194, kResultStride, n, recs);
  std::lock_guard<std::mutex> lk(g_mutex);
  Stats& st = g_st;
  ++st.read_calls;
  if (!ok) {
    ++st.read_skipped;  // mode 2: the records stay unanswered (Umbra's own fallback, read as visible)
    return;
  }
  if (answer) {
    static bool kick_logged = false;
    if (!kick_logged && L32(base, commander + 0x6C) != 0) {
      kick_logged = true;
      REXLOG_INFO("[me3-occlusion] mode 2: commander +0x6C (kick count) is {} at command 6 although command 5 issued "
                  "nothing (left as it is)", L32(base, commander + 0x6C));
    }
  }
  const uint64_t active = g_active_seq.load(std::memory_order_acquire);
  bool current = active && active == g_buf.seq && commander == g_buf.commander &&
                 L32(base, commander + 0x50) == g_buf.view && L32(base, commander + 0x58) == g_buf.scene;
  if (current && Strict()) {
    current = !Me3RasterCutWindow() && Readable(g_buf.view, kViewSpan);
    for (int j = 0; current && j < 16; ++j)
      current = LF(base, g_buf.view + 0x230 + 4 * j) == g_buf.vp[j];
  }
  static int others_logged = 0;
  for (uint32_t i = 0; i < n; ++i) {
    const uint32_t rec = recs + i * kResultStride;
    const uint32_t holder = L32(base, rec + 1);
    const uint64_t q = L64(base, rec + 9);
    ++st.results;
    uint8_t code = 0;
    bool hit = false;
    auto it = holder ? g_answers.find(holder) : g_answers.end();
    if (it != g_answers.end()) {
      hit = true;
      code = it->second.code;
      ++st.hits;
      if (it->second.seq && it->second.seq != active) ++st.older;
      if (code == 2 && (!current || it->second.seq != active)) {
        code = 0;
        ++st.rejected;
      }
      g_answers.erase(it);
    } else {
      ++st.misses;
    }
    const bool cpu_occ = hit && code == 2;
    if (answer) {
      const uint64_t count = cpu_occ ? 0u : kVisibleCount;
      S64(base, rec + 9, (count << 1) | (q & 1));
      ++st.answered;
    } else {
      // Umbra's read (sub_82FF6D98): answered = (qword & ~1) != -2; count = int32(qword >> 1).
      const bool unanswered = (q & ~uint64_t(1)) == ~uint64_t(1);
      const int32_t count = int32_t(int64_t(q) >> 1);
      if (unanswered) {
        ++st.res_unanswered;
      } else if (count == 0) {
        ++st.res_zero;
      } else {
        ++st.res_other;
        if (Probe() && others_logged < 4) {
          ++others_logged;
          REXLOG_INFO("[me3-occlusion-probe] cmd 6 result after the original: record {:08X} holder {:08X} qword {:016X} "
                      "(count {}, wait bit {}); CPU answer {}",
                      rec, holder, q, count, q & 1, hit ? int(code) : -1);
        }
      }
      if (hit && !unanswered) ++st.cmp[cpu_occ ? 1 : 0][count != 0 ? 1 : 0];
    }
  }
}

// ---- ME3 (2026-12-13): per view ---------------------------------------------------------------------------------
float g_last_near = -1.0f;
int g_near_logged = 0;
uint32_t g_last_scene = 0;

// Scoped to one InitViews call. Do not retain guest geometry or a prior frame's
// visibility. The commander's fields are not populated until sub_82AC56D0.
struct EarlyView {
  uint64_t seq = 0;
  uint32_t renderer = 0, scene = 0, view = 0, commander = 0;
  uint8_t projection[64] = {}, origin[12] = {};
  uint32_t lod = 0;
};
thread_local EarlyView t_early;

uint64_t PerView(const uint8_t* base, uint32_t commander, EarlyView* early = nullptr) {
  // ME3 (2026-12-13): once, thread-safe (a function-local static's initializer).
  static const bool init = [] {
    const int w = REXCVAR_GET(me3_occlusion_raster_w), h = REXCVAR_GET(me3_occlusion_raster_h);
    std::lock_guard<std::mutex> lk(g_mutex);
    InitBuffer(g_buf, w, h);
    if (REXCVAR_GET(me3_occlusion_worker)) {
      // Renderer-lifetime thread. No guest pointers, no access to the cache.
      g_worker = new RasterWorker;
      InitBuffer(g_worker->depth, w, h);
      banjo::renut_gpu::StartLongLivedThread(RunRaster, 256 * 1024);
      REXLOG_INFO("[me3-raster] worker enabled, strict {}, economy {}, audit {}",
                  Strict(), REXCVAR_GET(me3_occlusion_economy), REXCVAR_GET(me3_occlusion_audit));
    }
    REXLOG_INFO("[me3-raster-coverage] full-cell proof {} (single-triangle coverage, farthest-vertex depth)",
                g_buf.cell_conservative);
    REXLOG_INFO("[me3-occlusion] on: mode {} ({}), {}x{}, lists mask {}, budget {} triangles a view, winding {}, LOD "
                "{}, probe {}",
                Mode(), Mode() == 2 ? "ANSWER Umbra from the CPU" : "shadow: count only", w, h,
                REXCVAR_GET(me3_occlusion_raster_lists), REXCVAR_GET(me3_occlusion_raster_tris),
                REXCVAR_GET(me3_occlusion_raster_winding), REXCVAR_GET(me3_occlusion_raster_lod), Probe());
    return true;
  }();
  (void)init;
  if (!Readable(commander, 0x70)) return 0;
  const uint32_t view = early ? early->view : L32(base, commander + 0x50);
  const uint32_t scene = early ? early->scene : L32(base, commander + 0x58);
  const uint32_t renderer = early ? early->renderer : L32(base, commander + 0x68);
  if (!Readable(view, kViewSpan) || !Readable(scene, kSceneSpan)) {
    std::lock_guard<std::mutex> lk(g_mutex);
    ++g_st.no_view;
    return 0;
  }
  float vp[16], cam[3];
  bool finite = true;
  for (int i = 0; i < 16; ++i) {
    vp[i] = LF(base, view + 0x230 + 4 * i);
    finite = finite && std::isfinite(vp[i]);
  }
  for (int c = 0; c < 3; ++c) cam[c] = LF(base, view + 0x2F0 + 4 * c);
  float lod_factor = LF(base, view + 0x480);
  if (!(lod_factor > 0.01f && lod_factor < 100.0f)) lod_factor = 1.0f;
  std::lock_guard<std::mutex> lk(g_mutex);
  CollectRaster(0);
  g_buf.seq = 0;
  g_early_view = early != nullptr;
  g_async_view = g_worker && (early || banjo::renut_gpu::Me3RasterWorkerOn());
  if (Strict() && Me3RasterCutWindow()) {
    ++g_st.cuts;
    return 0;
  }
  if (g_async_view && g_worker->state.load(std::memory_order_acquire) != RasterWorker::Idle) {
    ++g_st.async_views;
    ++g_st.busy;
    return 0;
  }
  if (!finite || !std::isfinite(cam[0]) || !std::isfinite(cam[1]) || !std::isfinite(cam[2])) {
    ++g_st.no_view;
    return 0;
  }
  if (early) {
    std::memcpy(early->projection, base + view + 0x230, sizeof(early->projection));
    std::memcpy(early->origin, base + view + 0x2F0, sizeof(early->origin));
    early->lod = L32(base, view + 0x480);
  }
  if (Probe() && scene != g_last_scene) {
    // The scene from the commander against [renderer +0] of sub_82AC56D0's r3.
    const uint32_t r = g_views_renderer.load(std::memory_order_relaxed);
    const uint32_t r_scene = Readable(r, 4) ? L32(base, r) : 0;
    REXLOG_INFO("[me3-occlusion-probe] scene {:08X} (was {:08X}): commander {:08X} view {:08X} renderer {:08X}; "
                "sub_82AC56D0 renderer {:08X} [+0] {:08X} ({})",
                scene, g_last_scene, commander, view, renderer, r, r_scene,
                r == renderer && r_scene == scene ? "match" : "MISMATCH");
    g_last_scene = scene;
  }
  float c0 = -1.0f, c1 = -1.0f;
  g_buf.near_w = NearOfVp(vp, &c0, &c1);
  if (Probe() && std::fabs(g_buf.near_w - g_last_near) > 0.01f && g_near_logged < 20) {
    ++g_near_logged;
    g_last_near = g_buf.near_w;
    float vc[3] = {};
    const bool have = CameraOfVp(vp, vc);
    REXLOG_INFO("[me3-occlusion-probe] near plane {:.3f} (w at clip z = 0: {:.4g}, at z = w: {:.4g}); projection "
                "+0xA0 [10] {:.6g} [11] {:.6g} [14] {:.6g} [15] {:.6g}; camera of the view-projection ({:.1f},{:.1f},"
                "{:.1f}){} against ViewOrigin +0x2F0 ({:.1f},{:.1f},{:.1f}); LOD factor {:.3f}",
                g_buf.near_w, c0, c1, LF(base, view + 0xA0 + 40), LF(base, view + 0xA0 + 44),
                LF(base, view + 0xA0 + 56), LF(base, view + 0xA0 + 60), vc[0], vc[1], vc[2], have ? "" : " (singular)",
                cam[0], cam[1], cam[2], lod_factor);
  }
  const auto t0 = std::chrono::steady_clock::now();
  Walk(base, scene);
  const auto t1 = std::chrono::steady_clock::now();
  Buffer& target = g_async_view ? g_worker->depth : g_buf;
  target.near_w = g_buf.near_w;
  target.seq = ++g_seq;
  target.commander = commander;
  target.scene = scene;
  target.view = view;
  Rasterize(base, vp, cam, lod_factor, target);
  const auto t2 = std::chrono::steady_clock::now();
  g_st.walk_ns += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
  const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(t2 - t1).count();
  g_st.raster_ns += elapsed;
  (g_async_view ? g_st.submit_ns : g_st.sync_ns) += elapsed;
  ++g_st.views;
  if (g_async_view) ++g_st.async_views;
  return g_seq;
}

// ---- ME3 (2026-12-13): the report (every me3_occlusion_report_s seconds, from the per-view hook) -----------------
void MaybeReport(const uint8_t* base) {
  static const auto every = std::chrono::seconds(REXCVAR_GET(me3_occlusion_report_s));
  static auto last = std::chrono::steady_clock::now();
  Stats s;
  MeshProbe mp;
  uint64_t usable = 0, tris = 0, by_list[4] = {}, culls[3] = {}, cached = 0, answers = 0;
  double mb = 0.0, secs = 0.0;
  int buf_w = 0, buf_h = 0;
  float near_w = 0.0f;
  {
    std::lock_guard<std::mutex> lk(g_mutex);
    const auto now = std::chrono::steady_clock::now();
    if (now - last < every) return;
    secs = std::chrono::duration<double>(now - last).count();
    last = now;
    buf_w = g_buf.w, buf_h = g_buf.h, near_w = g_buf.near_w;
    s = g_st;
    g_st = Stats{};
    mp = g_mp;
    g_mp.dirty = false;
    for (const Occluder& o : g_occ)
      if (o.mesh && o.bad == kOk) {
        ++usable;
        tris += o.tri.size() / 3;
        ++by_list[o.list & 3];
        ++culls[std::min<uint8_t>(o.cull, 2)];
      }
    cached = g_by_mesh.size();
    answers = g_answers.size();
    mb = double(g_bytes) / 1048576.0;
  }
  if (g_worker) {
    const auto us = [](uint64_t ns, uint64_t n) { return n ? double(ns) / 1000.0 / double(n) : 0.0; };
    const auto submitted = s.async_views - s.busy;
    REXLOG_INFO("[me3-raster] worker submitted {} busy {} completed {} expired {} prepare {:.0f} us draw {:.0f} us "
                "ready {}/{} hidden {}; sync {} views {:.0f} us ready {}/{} hidden {}; rejected {} cut views {}",
                submitted, s.busy, s.completed, s.expired, us(s.submit_ns, submitted), us(s.worker_ns, s.completed),
                s.ready_tests[1], s.all_tests[1], s.hidden_tests[1], s.views - submitted, us(s.sync_ns, s.views - submitted),
                s.ready_tests[0], s.all_tests[0], s.hidden_tests[0], s.rejected, s.cuts);
  }
  if (s.early || s.invalid || s.unused || s.lod_views[1]) {
    REXLOG_INFO("[me3-raster-start] early {} invalid {} unused {} early ready {}/{} hidden {} "
                "normal ready {}/{} hidden {} LOD checks before {}/{} views after {}/{} views",
                s.early, s.invalid, s.unused, s.window_ready[1], s.window_tests[1], s.window_hidden[1],
                s.window_ready[0], s.window_tests[0], s.window_hidden[0], s.lod_checks[0], s.lod_views[0],
                s.lod_checks[1], s.lod_views[1]);
  }
  const double v = s.views ? double(s.views) : 1.0;
  std::string bad;
  for (int i = 1; i < kBadCount; ++i)
    if (s.bad[i]) bad += fmt::format(", {} {}", kBadName[i], s.bad[i]);
  REXLOG_INFO("[me3-occlusion] mode {}: {} views in {:.1f} s ({} without a readable view/scene); occluders {} cached ({} "
              "usable: pos-only {} / opaque {} / masked {} / masked-5 {}; two-sided {}, normal {}, reversed {}; {} "
              "triangles, {:.1f} MB), {} new, {} changed, {} dropped, new not usable:{}; per view: walk {:.0f} us "
              "({} walks without per-mesh checks; {:.0f} list elements; bad lists {} links {}), raster {:.0f} us, {:.0f} "
              "occluders drawn, {:.0f} triangles ({:.0f} back faces culled, {:.0f} near-clipped); left out per view: "
              "LOD {:.0f} (PSI unreadable, own range used {:.0f}), off screen {:.0f}, small {:.0f}, dense {:.0f}, over "
              "budget {:.0f}, already hidden {:.0f}, not rendered recently {:.0f}; {:.1f} % of the pixels covered; "
              "near plane {:.2f}",
              Mode(), s.views, secs, s.no_view, cached, usable, by_list[0], by_list[1], by_list[2], by_list[3], culls[0],
              culls[1], culls[2], tris, mb, s.new_meshes, s.changed, s.dropped, bad.empty() ? " none" : bad.c_str(),
              double(s.walk_ns) / 1000.0 / v, s.walk_skips, double(s.elements) / v, s.lists_bad, s.links_bad,
              double(s.raster_ns) / 1000.0 / v, double(s.drawn_occ) / v, double(s.drawn_tris) / v,
              double(s.culled_tris) / v, double(s.near_clipped) / v, double(s.lod_out) / v, double(s.lod_unknown) / v,
              double(s.off) / v, double(s.small) / v, double(s.dense) / v, double(s.budget_cut) / v,
              double(s.hidden_occ) / v, double(s.not_recent) / v,
              buf_w ? 100.0 * double(s.covered_px) / v / double(buf_w * buf_h) : 0.0, near_w);
  REXLOG_INFO("[me3-raster-geometry] accepted {} rejected policy {} format {} instancing {} binding {} bounds {}",
              s.geometry[kGeometryOk],s.geometry[kGeometryPolicy],s.geometry[kGeometryFormat],
              s.geometry[kGeometryInstance],s.geometry[kGeometryBinding],s.geometry[kGeometryBounds]);
  const double tests = s.tests ? double(s.tests) : 1.0;
  const uint64_t undecided = s.t_nobuf + s.t_near + s.t_badgeom;
  REXLOG_INFO("[me3-occlusion] tests: {} in {} command-5 batches ({:.0f} a view, {:.0f} us a view): would be occluded "
              "{} ({:.1f} %), visible {}, off screen {}, undecided {} ({:.1f} %: no active buffer {}, near plane {}, "
              "unreadable geometry {}); buffer of another view-projection {}; per-pixel tests {} ({} occluded; {} "
              "tile accepts, {} boxes by their front faces); unreadable batches {}",
              s.tests, s.issue_calls, double(s.tests) / v, double(s.test_ns) / 1000.0 / v, s.t_occluded,
              100.0 * double(s.t_occluded) / tests, s.t_visible, s.t_offscreen, undecided,
              100.0 * double(undecided) / tests, s.t_nobuf, s.t_near, s.t_badgeom, s.t_vp_differs, s.precise,
              s.precise_occ, s.tile_accepts, s.front_only, s.issue_skipped);
  uint64_t ops[11];
  std::string op_text;
  for (int i = 0; i < 11; ++i) {
    ops[i] = g_cmd_ops[i].exchange(0, std::memory_order_relaxed);
    if (ops[i]) op_text += fmt::format(" {}:{}", i == 10 ? std::string("other") : std::to_string(i), ops[i]);
  }
  const uint64_t c3o = g_cmd3_objects.exchange(0, std::memory_order_relaxed);
  const uint64_t c3c = g_cmd3_calls.exchange(0, std::memory_order_relaxed);
  REXLOG_INFO("[me3-occlusion] cmd 6: {} records in {} calls ({} unreadable batches); CPU answers found {} (of an older "
              "view {}), not found {}; {} answered Umbra (mode 2); {} answers waiting; results after the original: "
              "count 0 {}, unanswered {}, other {}; CPU occluded / result 0 {}, CPU occluded / result nonzero {}, CPU "
              "visible / result 0 {}, both nonzero {}; cmd 3 visible objects {:.0f} a view ({} batches); commands by "
              "op:{}{}",
              s.results, s.read_calls, s.read_skipped, s.hits, s.older, s.misses, s.answered, answers, s.res_zero,
              s.res_unanswered,
              s.res_other, s.cmp[1][0], s.cmp[1][1], s.cmp[0][0], s.cmp[0][1], double(c3o) / v, c3c,
              op_text.empty() ? " none" : op_text.c_str(), s.map_cleared ? " (answer map overflowed: cleared)" : "");
  if (!Probe()) return;
  std::string th;
  const uint32_t rt = g_site[kSiteDrawScene].tid.load(std::memory_order_relaxed);
  for (int i = 0; i < kSiteCount; ++i) {
    const uint32_t t = g_site[i].tid.load(std::memory_order_relaxed);
    th += fmt::format("; {}: {:08X} ({}) calls {} thread changes {}", kSiteName[i], t,
                      !g_site[i].calls.load(std::memory_order_relaxed) ? "never called"
                      : !rt                                            ? "render thread unknown"
                      : t == rt                                        ? "render thread"
                                                                       : "NOT the render thread",
                      g_site[i].calls.exchange(0, std::memory_order_relaxed),
                      g_site[i].changes.exchange(0, std::memory_order_relaxed));
  }
  REXLOG_INFO("[me3-occlusion-probe] threads: GIsThreadedRendering {}{}; instance-count global [0x839B4A34] > 1 at "
              "{} of {} command-5 batches",
              ThreadedRendering(base), th, s.inst_over1, s.inst_samples);
  if (mp.dirty) {
    std::string bads;
    for (int i = 0; i < kBadCount; ++i)
      if (mp.by_bad[i]) bads += fmt::format(" {} {},", kBadName[i], mp.by_bad[i]);
    REXLOG_INFO("[me3-occlusion-probe] mesh checks ({} meshes so far): translation (+0x60) in the PSI bounds {}, near "
                "them {}, OUTSIDE {}, no PSI {}; LocalToWorld (+0x30) x WorldToLocal (+0x70) = identity {} / not {}; "
                "LocalToWorld column 3 = (0,0,0,1) {} / not {}; extracted world box inside the PSI bounds {} / OUTSIDE "
                "{}; position stride 12: {}, other {} (first other {}); stream endian 2 (BE) {}, 0 {}, other {}; VF "
                "+0x1C0/+0x1C4 (instancing) nonzero {}; extract:{}",
                mp.checked, mp.t_inside, mp.t_near, mp.t_outside, mp.t_nopsi, mp.ident_ok, mp.ident_bad, mp.col3_ok,
                mp.col3_bad, mp.aabb_inside, mp.aabb_outside, mp.stride12, mp.stride_other, mp.first_other_stride,
                mp.vend_be, mp.vend_le, mp.vend_other, mp.inst_words, bads);
  }
}

}  // namespace

// InitViews and resolveVisibility run on the UE3 render thread. A nested
// InitViews cancels any outstanding ticket instead of inheriting it.
void Me3EndEarlyRaster() {
  if (!t_early.seq) return;
  std::lock_guard lock(g_mutex);
  ++g_st.unused;
  t_early.seq = 0;
}

bool Me3BeginEarlyRaster(const uint8_t* base, uint32_t renderer) {
  static const bool enabled = REXCVAR_GET(me3_occlusion_early) && REXCVAR_GET(me3_occlusion_worker);
  if (!enabled || !Mode()) return false;
  Me3EndEarlyRaster();
  if (!Strict() || !banjo::renut_gpu::Me3RasterEarlyOn() || !banjo::renut_gpu::Me3RasterWorkerOn() ||
      (Mode() == 2 && !banjo::renut_gpu::Me3RasterAnswersOn()) || Me3RasterCutWindow() ||
      g_active_seq.load(std::memory_order_acquire) || !Readable(renderer, 0x58) ||
      !L32(base, renderer + 0x4C) || L32(base, renderer + 0x54) != 1 || !Readable(kCommanderPtr, 4))
    return false;
  const uint32_t view = L32(base, renderer + 0x50);
  if (!Readable(view, kViewSpan) || !L32(base, view + 0x488)) return false;
  t_early.renderer = renderer;
  t_early.scene = L32(base, renderer);
  t_early.view = view;
  t_early.commander = L32(base, kCommanderPtr);
  t_early.seq = PerView(base, t_early.commander, &t_early);
  return t_early.seq != 0;
}

namespace {
uint64_t ConsumeEarly(const uint8_t* base, uint32_t commander) {
  auto& e = t_early;
  const uint64_t seq = e.seq;
  e.seq = 0;
  std::lock_guard lock(g_mutex);
  if (seq != g_seq || !g_early_view || !g_async_view || commander != e.commander || Me3RasterCutWindow() ||
      !Readable(commander, 0x70) || e.renderer != L32(base, commander + 0x68) ||
      e.scene != L32(base, commander + 0x58) || e.view != L32(base, commander + 0x50) ||
      !Readable(e.view, kViewSpan) || std::memcmp(e.projection, base + e.view + 0x230, sizeof(e.projection)) ||
      std::memcmp(e.origin, base + e.view + 0x2F0, sizeof(e.origin)) || e.lod != L32(base, e.view + 0x480)) {
    ++g_st.invalid;
    return 0;
  }
  ++g_st.early;
  return seq;
}
}  // namespace

// ---- ME3 (2026-12-13): hooks -------------------------------------------------------------------------------------
// FDrawSceneCommand::Execute (vtable 0x82305DEC slot 1): the render thread when GIsThreadedRendering. Probe only.
REX_EXTERN(__imp__sub_82A0EF90);
REX_HOOK_RAW(sub_82A0EF90) {
  if (Mode()) NoteThread(base, kSiteDrawScene);
  __imp__sub_82A0EF90(ctx, base);
}

// The views loop that calls sub_82FF46B0 per view (r3 = FSceneRenderer). Probe only (its renderer for the scene check).
REX_EXTERN(__imp__sub_82AC56D0);
REX_HOOK_RAW(sub_82AC56D0) {
  if (Mode()) {
    NoteThread(base, kSiteViews);
    g_views_renderer.store(ctx.r3.u32, std::memory_order_relaxed);
  }
  __imp__sub_82AC56D0(ctx, base);
}

// The Umbra commander's interpreter (vtable 0x8231A22C slot 1; r3 commander, r4 op). Counts ops and cmd-3 objects.
REX_EXTERN(__imp__sub_82AC4AF0);
REX_HOOK_RAW(sub_82AC4AF0) {
  if (Mode()) {
    NoteThread(base, kSiteCommand);
    const uint32_t op = ctx.r4.u32;
    g_cmd_ops[op < 10 ? op : 10].fetch_add(1, std::memory_order_relaxed);
    if (op == 3) {
      const uint32_t c = ctx.r3.u32;
      if (Readable(c, 8)) {
        const uint32_t impl = L32(base, c + 4);
        if (Readable(impl + 0x1B4, 4)) {
          const int32_t n = int32_t(L32(base, impl + 0x1B4));
          if (n > 0) g_cmd3_objects.fetch_add(uint64_t(n), std::memory_order_relaxed);
          g_cmd3_calls.fetch_add(1, std::memory_order_relaxed);
        }
      }
    }
  }
  __imp__sub_82AC4AF0(ctx, base);
}

// Per view, render thread (r4 = the commander [0x83AFC914], its +0x50 / +0x58 / +0x68 just set by sub_82AC56D0):
// the occluders walked and drawn with this view's view-projection before Umbra resolves visibility; the buffer is
// active for the tests of this call only.
bool Me3UmbraReadSkipped() { return t_skip.reading; }

// ME3 (2026-12-23): me3_own_visibility.cpp, a count beside this search (off: one test of a flag)
bool Me3OwnVisOn();
bool Me3OwnVisBegin(const uint8_t* base, uint32_t commander);
void Me3OwnVisEnd(PPCContext& ctx, uint8_t* base);
bool Me3OwnVisLiveOn();  // me3_own_visibility: our search instead of this one
bool Me3OwnVisLive(PPCContext& ctx, uint8_t* base);
void Me3OwnVisUmbraRan(const uint8_t* base, uint32_t commander, uint64_t us);

REX_EXTERN(__imp__sub_82FF46B0);
REX_HOOK_RAW(sub_82FF46B0) {
  const bool live = Me3OwnVisLiveOn();
  if (live && !Mode() && Me3OwnVisLive(ctx, base)) return;
  struct OwnVis {
    PPCContext& ctx;
    uint8_t* base;
    const bool on;
    ~OwnVis() {
      if (on) Me3OwnVisEnd(ctx, base);
    }
  } const own_vis{ctx, base, Me3OwnVisOn() && Me3OwnVisBegin(base, ctx.r4.u32)};
  const ViewModeLatch view_mode;  // ME3 (2026-12-18): one mode for the whole view (A/B 207)
  if (!Mode()) {
    RestoreSkip restore;
    t_skip = {Me3SkipUmbraView() ? ctx.r4.u32 : 0u};
    const uint32_t commander = ctx.r4.u32;
    const auto start = live ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    __imp__sub_82FF46B0(ctx, base);
    if (live)
      Me3OwnVisUmbraRan(base, commander, uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count()));
    return;
  }
  NoteThread(base, kSitePerView);
  uint32_t commander = ctx.r4.u32;
  const uint32_t global = Readable(kCommanderPtr, 4) ? L32(base, kCommanderPtr) : 0;
  if (!commander) commander = global;
  if (Probe() && commander != global) {
    static int logged = 0;
    if (logged++ < 4)
      REXLOG_INFO("[me3-occlusion-probe] sub_82FF46B0 r4 {:08X} is not the commander [0x83AFC914] {:08X}", ctx.r4.u32,
                  global);
  }
  // Mode 2 always bypasses guest Issue/GetData. A/B 198 disables work for
  // this entire view and supplies visible answers through the same writer.
  uint64_t seq = 0;
  if (Mode() != 2 || banjo::renut_gpu::Me3RasterAnswersOn())
    seq = t_early.seq ? ConsumeEarly(base, commander) : PerView(base, commander);
  g_active_seq.store(seq, std::memory_order_release);
  __imp__sub_82FF46B0(ctx, base);
  g_active_seq.store(0, std::memory_order_release);
  MaybeReport(base);
}

// Command 5 (r3 = the commander): every test answered on the CPU; the original issues them (mode 1) or not (mode 2:
// no Issue, no test box, no kick count; the depth flush sub_82AC3D10 before it still runs).
REX_EXTERN(__imp__sub_82AC4760);
bool Me3NativeUmbraTests(PPCContext& ctx, uint8_t* base);  // me3_native_umbra_tests.cpp; false: nothing done
REX_HOOK_RAW(sub_82AC4760) {
  const int mode = Mode();
  if (!mode) {
    if (t_skip.commander && t_skip.commander == ctx.r3.u32) {
      uint32_t n = 0, records = 0;
      if (Batch(base, t_skip.commander, 0x118C, kIssueStride, n, records) && n) {
        t_skip.issued_skip = true;
        banjo::renut_gpu::Me3UmbraBoxes(n);
        return;
      }
    }
    // ME3 (2026-12-22, me3_umbra_latent): the batch's tests keyed for latent answers; with me3_umbra_retest_* /
    // me3_umbra_cpu 2 the tests they answer are taken out of the batch for the original (none left: not called, as A/B
    // 190 does) and put back after it, before command 6.
    if (Me3UmbraLatentOn()) {
      const uint32_t commander = ctx.r3.u32;
      const uint64_t before = Me3QuerySerial();
      uint32_t n = 0, records = 0;
      const bool ok = Batch(base, commander, 0x118C, kIssueStride, n, records);
      const uint32_t kept = ok ? Me3UmbraLatentBefore(base, commander, records, n, true) : n;
      if (!ok || n == 0 || (kept && !Me3NativeUmbraTests(ctx, base))) __imp__sub_82AC4760(ctx, base);
      if (ok) Me3UmbraLatentAfter(base, commander, before);
      return;
    }
    if (!Me3NativeUmbraTests(ctx, base)) __imp__sub_82AC4760(ctx, base);
    return;
  }
  NoteThread(base, kSiteIssue);
  std::vector<Me3BoxAudit> boxes;
  IssueBatch(base, ctx.r3.u32, boxes);
  if (mode == 1) {
    static const bool audit = REXCVAR_GET(me3_occlusion_audit);
    const auto before = audit || Me3UmbraLatentOn() ? Me3QuerySerial() : 0;
    const auto commander = ctx.r3.u32;
    bool latent = false;
    if (Me3UmbraLatentOn()) {  // ME3 (2026-12-22, me3_umbra_latent): mode 1 issues the tests too (no skips here)
      uint32_t n = 0, records = 0;
      latent = Batch(base, commander, 0x118C, kIssueStride, n, records);
      if (latent) Me3UmbraLatentBefore(base, commander, records, n, false);
    }
    __imp__sub_82AC4760(ctx, base);
    if (latent) Me3UmbraLatentAfter(base, commander, before);
    if (audit) {
      uint32_t n = 0, records = 0;
      if (!Batch(base, commander, 0x118C, kIssueStride, n, records)) return;
      std::lock_guard lock(g_mutex);
      const uint64_t active = g_active_seq.load(std::memory_order_acquire);
      if (!active || active != g_buf.seq || commander != g_buf.commander) return;
      for (uint32_t i = 0; i < n; ++i) {
        const auto holder = L32(base, records + i * kIssueStride + 1);
        auto it = g_answers.find(holder);
        if (it == g_answers.end() || it->second.seq != active || !Readable(holder, 4)) continue;
        const auto code = it->second.code;
        const auto j = it->second.auditIndex;
        const auto* box = j && j <= boxes.size() && boxes[j - 1].view == active
                              ? &boxes[j - 1] : nullptr;
        if (code == 1 || code == 2) Me3TagPrediction(L32(base, holder), before, code, box);
      }
    }
  }
}

// Command 6 (r3 = the commander): mode 1 runs the original and tallies its results; mode 2 writes the CPU answers and
// never calls the original (GetData on a query that was never issued would poll forever).
REX_EXTERN(__imp__sub_82AC4970);
REX_HOOK_RAW(sub_82AC4970) {
  const int mode = Mode();
  if (!mode) {
    RestoreSkip restore;
    t_skip.reading = t_skip.issued_skip && t_skip.commander == ctx.r3.u32;
    // ME3 (2026-12-22, me3_umbra_latent 2): Lazarus's "no forced kick": the reads never wait for this batch's counts,
    // so command 6's prologue (82AC497C: [commander+0x6C] != 0 -> KickOff) has nothing to hand the GPU early.
    if (Me3UmbraLatentLive() && Readable(ctx.r3.u32, 0x70))
      *reinterpret_cast<uint32_t*>(base + ctx.r3.u32 + 0x6C) = 0;
    __imp__sub_82AC4970(ctx, base);
    return;
  }
  NoteThread(base, kSiteRead);
  const uint32_t commander = ctx.r3.u32;  // ME3 (2026-12-13): r3 before the original (its return value after it)
  if (mode == 1) {
    __imp__sub_82AC4970(ctx, base);
    ReadBatch(base, commander, false);
  } else {
    ReadBatch(base, commander, true);
  }
}
