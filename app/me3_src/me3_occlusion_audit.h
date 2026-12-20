#pragma once
#include <cstdint>

// Snapshot at CPU issue time. Late GPU readback must never dereference guest geometry.
struct Me3BoxAudit {
  uint64_t view = 0;
  float left, top, right, bottom, nearW, ratio;
  uint32_t verts, tris;
  bool interior, ring, worker, early;
  // v41: the occluder that owns the nearest tile under the box (set only when known).
  bool owner_known = false;
  uint8_t owner_list = 0, owner_cull = 0;
  int8_t owner_lod = 0;
  uint32_t owner_mesh = 0, owner_id = 0, owner_psi = 0, owner_tris = 0;
  float owner_lo[3] = {}, owner_hi[3] = {};
};
void Me3TagPrediction(uint32_t query, uint64_t before, uint8_t prediction, const Me3BoxAudit* box = nullptr);
