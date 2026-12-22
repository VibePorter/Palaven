// ME3 (2026-12-22): me3_native_setters.cpp, the per-draw state setters in one short native function each.
#pragma once

#include <cstdint>

#include <rex/hook.h>
#include <rex/ppc.h>

// Each runs the native form and returns true, or changes nothing and returns false (off, or a case it leaves to the
// game's own code, which the caller then runs).
bool Me3NativeRaster(PPCContext& ctx, uint8_t* base);  // sub_82B6CB50
bool Me3NativeStream(PPCContext& ctx, uint8_t* base);  // sub_82B63CC8
// Bytes at constant byte 'at' (4 .. 64 bytes, or whole registers) to the device, as RHISet{Vertex,Pixel}ShaderParameter,
// with me3_constants_skip_same. False: a case left to the game, nothing written. (me3_native_mesh_params.cpp)
bool Me3NativeUpload(uint8_t* base, uint32_t device, bool pixel, uint32_t at, uint32_t bytes, const uint8_t* from);
// The census of me3_native_setters_check for the setters that stay the game's: the device bytes before and after.
extern bool g_me3_setter_check;  // set at the first state call with the check on
struct Me3SetterCensus {
  Me3SetterCensus(int slot, const uint8_t* base, uint32_t offset, uint32_t bytes) : slot(slot), bytes(bytes) {
    if (g_me3_setter_check) [[unlikely]] Before(base, offset);
  }
  ~Me3SetterCensus() {
    if (at) [[unlikely]] After();
  }
  void Before(const uint8_t* base, uint32_t offset);
  void After();
  int slot;
  const uint8_t* at = nullptr;
  uint32_t bytes;
  alignas(16) uint8_t before[1024];
};
enum { kMe3CensusTexture, kMe3CensusVs, kMe3CensusPs, kMe3CensusSlots };
