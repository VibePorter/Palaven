#pragma once
#include <array>
#include <cmath>
#include <cstddef>
#include <span>

namespace me3::gaw_candidate {
inline constexpr unsigned kMaxPins=27;
inline constexpr float kMapSize=512.0f;
struct Pin {unsigned slot; float x,y;};
enum class Property { RootVisible, PinVisible, PinX, PinY };

template <typename Setter>
bool Paint(Setter& set, bool permit, bool calibrated, std::span<const Pin> pins) {
  // Hide old panel first; a stale/invalid input must never expose an old pin.
  if (!set(Property::RootVisible,0,0)) return false;
  if (!permit || !calibrated) return true;
  if (pins.size()>kMaxPins) return false;
  std::array<bool,kMaxPins> seen{};
  for (const Pin& pin:pins) {
    if (pin.slot>=kMaxPins || seen[pin.slot] || !std::isfinite(pin.x) || !std::isfinite(pin.y) ||
        pin.x<0 || pin.y<0 || pin.x>kMapSize || pin.y>kMapSize) return false;
    seen[pin.slot]=true;
  }
  for (unsigned i=0;i<kMaxPins;++i)
    if (!set(Property::PinVisible,i,0)) return false;
  for (const Pin& pin:pins) {
    if (!set(Property::PinX,pin.slot,pin.x) || !set(Property::PinY,pin.slot,pin.y) ||
        !set(Property::PinVisible,pin.slot,1)) return false;
  }
  return set(Property::RootVisible,0,1);
}
}
