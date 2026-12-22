// Mass Effect 3 (2026-12-10): the game-side hooks of the Direct3D functions Renut's renderer hooks as "shared"
// (BANJO_RENUT_HOOK_SHARED in renut_engine/gpu/d3d/hooks: it only defines renut_native_sub_X, the renderer's half).
// As ME2's me2_src/me2_hooks.cpp and the Dunwall tree's dh_hooks.cpp: with the Renut renderer the hook at the game's
// address hands the call to renut_native_sub_X (SA2_RENUT_YIELD_SHARED returns from here), otherwise the original runs.
// Without these the game's own Swap and Draw*Vertices run: draws never reach the renderer and frames never end.
// Addresses: out/d3d/me3_d3d_funcs.toml (TU6 v0.0.6.14, matched against the Dunwall tree's XDK 21076 functions).
#include <atomic>
#include <cstdint>

#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/platform.h>
#include <rex/ppc.h>

#include "renut_engine/gpu/sa2_renut_yield.h"
#include "sa2_capture.h"

extern "C" void Me2LoadShaderConstantBlocks(uint8_t* base, uint32_t device);  // me2_src/me2_constant_blocks.cpp
extern "C" void Me3StateCensusFrame(uint64_t frames, uint64_t draws);       // me3_state_census.cpp (generated)
void Me3GfxSwitchesFrame(uint8_t* base);  // me3_gfx_switches.cpp (2026-12-22)
// ME3 (2026-12-10): draws issued, for me3_state_census's per-draw figures.
static std::atomic<uint64_t> g_me3_draws{0};

#if defined(ME3_MEMORY_TRACE)
void Me3TraceFrame();
#endif
REX_EXTERN(__imp__sub_82E92790);
REX_HOOK_RAW(sub_82E92790) {  // D3DDevice_Swap
#if defined(ME3_MEMORY_TRACE)
  Me3TraceFrame();
#endif
  // 2026-12-12: the census tick goes before the yield: with the Renut renderer SA2_RENUT_YIELD_SHARED returns from
  // here, so a tick after it never ran (run me3_014: no [state-census] line). Its own frame count, for the same reason.
  static std::atomic<uint64_t> census_frames{0};
  Me3StateCensusFrame(census_frames.fetch_add(1, std::memory_order_relaxed) + 1,
                      g_me3_draws.load(std::memory_order_relaxed));
  Me3GfxSwitchesFrame(base);
  SA2_RENUT_YIELD_SHARED(sub_82E92790);
  __imp__sub_82E92790(ctx, base);
  g_sa2_game_frames.fetch_add(1, std::memory_order_relaxed);
}

REX_EXTERN(__imp__sub_82E8B678);
REX_HOOK_RAW(sub_82E8B678) {  // D3DDevice_DrawIndexedVertices
  g_me3_draws.fetch_add(1, std::memory_order_relaxed);
  Me2LoadShaderConstantBlocks(base, ctx.r3.u32);
  SA2_RENUT_YIELD_SHARED(sub_82E8B678);
  __imp__sub_82E8B678(ctx, base);
}

REX_EXTERN(__imp__sub_82E8B260);
REX_HOOK_RAW(sub_82E8B260) {  // D3DDevice_DrawVertices
  g_me3_draws.fetch_add(1, std::memory_order_relaxed);
  Me2LoadShaderConstantBlocks(base, ctx.r3.u32);
  SA2_RENUT_YIELD_SHARED(sub_82E8B260);
  __imp__sub_82E8B260(ctx, base);
}

// IDirect3DQuery9::GetData(query, pData, size, flags) [sub_82E82230; ME2 sub_82A906E0, the same code: type at +4,
// 9 = occlusion; match 0.81, prologue and type test identical]. Renut's renderer draws the query boxes but writes no
// counts, so the game's wait never ends (ME2 2026-10-25: 3.6 fps).
// ME3 (2026-12-13, occlusion queries port): an occlusion query is answered by me3_occlusion_queries.cpp (ME2's real host
// queries: the GPU's count); only with me3_occlusion_queries off does every occlusion query answer "visible" here
// (S_OK, a large pixel count: no occlusion culling, the behaviour before the port).
extern "C" bool Me3OcclusionGetData(PPCContext& ctx, uint8_t* base);  // me3_occlusion_queries.cpp
REX_EXTERN(__imp__sub_82E82230);
REX_HOOK_RAW(sub_82E82230) {
#if SA2_RENUT_RENDERER
  if (banjo::renut_gpu::Active()) {
    const uint32_t query = ctx.r3.u32, out = ctx.r4.u32;
    if (query && __builtin_bswap32(*reinterpret_cast<const uint32_t*>(base + query + 4)) == 9) {
      if (Me3OcclusionGetData(ctx, base))  // ME3 (2026-12-13, occlusion queries port): the real count, S_OK
        return;
      if (out) *reinterpret_cast<uint32_t*>(base + out) = __builtin_bswap32(100000u);
      ctx.r3.u64 = 0;  // S_OK
      return;
    }
  }
#endif
  __imp__sub_82E82230(ctx, base);
}
