#pragma once
#include "me3_reaper_map.h"
#include "me3_gaw_pin_model.h"
#include <array>
#include <cmath>

namespace me3::reaper_map {
struct Projection {
  std::array<gaw_candidate::Pin,gaw_candidate::kMaxPins> pins{};
  size_t size=0;
  bool valid=false;
};
inline Projection ProjectMarkers(const Markers& data) {
  Projection result;
  if (data.size>result.pins.size()) return result;
  // TU6 GetSpawnLocation uses (Pos/1024-0.5)*630, added to GalaxySphere
  // world location (#101). The background (#63) is centered elsewhere.
  // Subtract its actor translation, undo its stock yaw/scale, then project
  // through mesh #798: U=(300-localY)/600, V=(localX+300)/600.
  const double yaw=88.8134765625*0.017453292519943295769;
  const double c=std::cos(yaw),s=std::sin(yaw),span=600.0*0.9964931607246399;
  for(size_t i=0;i<data.size;++i) {
    const auto& m=data.rows[i];
    if (!m.detections || m.x>1024 || m.y>1024) return {};
    const double x=(m.x/1024.0-0.5)*630.0-7.845703125;
    const double y=(m.y/1024.0-0.5)*630.0+0.556640625;
    const double u=0.5+(s*x-c*y)/span, v=0.5+(c*x+s*y)/span;
    if (u<0 || u>1 || v<0 || v>1) return {};
    result.pins[i]={static_cast<unsigned>(i),static_cast<float>(u*512),static_cast<float>(v*512)};
  }
  result.size=data.size;result.valid=true;
  return result;
}
}
