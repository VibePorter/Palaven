#pragma once
#include <array>
#include <cstdint>

namespace me3::reaper_map {
struct ContinueIdentity {
  uint64_t profile=0;
  std::array<char16_t,96> career{};
  uint32_t slot=0;
  uint8_t type=0;
  bool operator==(const ContinueIdentity&) const=default;
  bool CareerKnown() const { return profile && career.front(); }
  bool CareerDefault() const { return CareerKnown() && type==0 && slot==UINT32_MAX; }
  bool Known() const {
    // The exported post-game file is not a normal Continue target.
    return CareerKnown() && type<=5 && type!=4 && (type!=0 || slot<10000);
  }
  bool SameCareer(const ContinueIdentity& other) const {
    return CareerKnown() && other.CareerKnown() && profile==other.profile && career==other.career;
  }
  void Normalize() {
    // Stock formatter 82D9EA60 uses slot only when type is Manual.
    if(type)slot=0;
  }
};
// TU6 82D9E4D0 compares these saved timestamp fields in this order; no
// filesystem times. A strict comparison preserves its fixed save-type order.
using StockSaveTime=std::array<int32_t,4>;
inline constexpr std::array<uint8_t,4> kStockCareerTypeOrder={2,3,1,0};
constexpr bool BeatsStockCareerBest(const StockSaveTime& candidate,const StockSaveTime& best) {
  return candidate>best;
}
}
